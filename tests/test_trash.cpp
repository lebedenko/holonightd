// SPDX-License-Identifier: GPL-3.0-or-later
#include "holonightd/Trash.h"

#include <algorithm>
#include <barrier>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <future>
#include <gtest/gtest.h>
#include <optional>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
thread_local int publication_error = 0;
thread_local bool create_competitor = false;
}  // namespace

// Interpose only in the test executable to inject faults at the publication boundary.
extern "C" int renameat2(int __oldfd, const char* __old, int __newfd, const char* __new, unsigned int flags) noexcept {
  if (std::string_view(__old) == "payload") {
    if (publication_error != 0) {
      errno = publication_error;
      return -1;
    }
    if (create_competitor) {
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
      const int descriptor = openat(__newfd, __new, O_CREAT | O_EXCL | O_WRONLY, 0600);
      if (descriptor >= 0) {
        close(descriptor);
      }
    }
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  return static_cast<int>(syscall(SYS_renameat2, __oldfd, __old, __newfd, __new, flags));
}

namespace {
namespace fs = std::filesystem;
namespace trash = holonightd::trash;

class TrashTest : public testing::Test {
 protected:
  void SetUp() override {
    if (const auto* old = std::getenv("XDG_DATA_HOME")) {
      previous_ = old;
    }
    auto pattern = (fs::temp_directory_path() / "holonight-trash-XXXXXX").native();
    const auto* directory = mkdtemp(pattern.data());
    ASSERT_NE(directory, nullptr);
    home_ = directory;
    ASSERT_EQ(setenv("XDG_DATA_HOME", directory, 1), 0);
    root_ = home() / "Trash";
    for (const auto& path : {root(), root() / "files", root() / "info"}) {
      ASSERT_EQ(mkdir(path.c_str(), 0700), 0);
    }
  }

  void TearDown() override {
    if (previous_) {
      setenv("XDG_DATA_HOME", previous_->c_str(), 1);
    } else {
      unsetenv("XDG_DATA_HOME");
    }
    if (!home().empty()) {
      fs::remove_all(home());
    }
  }

  void sidecar(const std::string& name, std::string_view path, std::string_view date = "2020-01-02T03:04:05") {
    std::ofstream(root() / "info" / (name + ".trashinfo"))
        << "[Trash Info]\nPath=" << path << "\nDeletionDate=" << date << '\n';
  }

  [[nodiscard]] trash::Scan scanFixture() const {
    auto result = trash::scan();
    std::erase_if(result.entries, [this](const auto& entry) { return entry.location.root != root(); });
    std::erase_if(result.problems, [this](const auto& problem) { return !problem.starts_with(root().native()); });
    return result;
  }

  [[nodiscard]] const fs::path& home() const { return home_; }
  [[nodiscard]] const fs::path& root() const { return root_; }

 private:
  fs::path home_;
  fs::path root_;
  std::optional<std::string> previous_;
};

TEST_F(TrashTest, PolicyRoundTripAndValidation) {
  trash::Policy policy{
      .enabled = true,
      .retention_days = 7,
      .nfs_shares = {{.mount_point = "/mnt/example", .export_source = "server:/export"}},
  };
  const auto serialized = trash::serializePolicy(policy);
  ASSERT_TRUE(serialized);
  const auto path = home() / "trash.toml";
  std::ofstream(path) << *serialized;
  const auto loaded = trash::readPolicy(path);
  ASSERT_TRUE(loaded);
  EXPECT_TRUE(loaded->enabled);
  EXPECT_EQ(loaded->retention_days, 7);
  EXPECT_EQ(loaded->nfs_shares, policy.nfs_shares);
  for (const auto* invalid : {
           "enabled = true\nretention_days = 0",
           "enabled = true\nretention_days = 1.5",
           "enabled = 'true'\nretention_days = 7",
           "enabled = true\nretention_days = 366",
           "enabled = true\nretention_days = 7\nnfs_shares = [false]",
       }) {
    std::ofstream(path) << invalid;
    EXPECT_FALSE(trash::readPolicy(path));
  }
}

TEST_F(TrashTest, ScanReportsMissingAndInvalidPairsAndKeepsSymlinks) {
  ASSERT_EQ(symlink("missing", (root() / "files/link").c_str()), 0);
  sidecar("link", "/tmp/original%20link");
  std::ofstream(root() / "files/orphan") << "orphan";
  sidecar("metadata-only", "/tmp/metadata-only");
  std::ofstream(root() / "files/bad-date") << "bad";
  sidecar("bad-date", "/tmp/bad-date", "2024-02-30T12:00:00");
  std::ofstream(root() / "files/bad-path") << "bad";
  sidecar("bad-path", "/tmp/%00");
  const auto scanned = scanFixture();
  ASSERT_EQ(scanned.entries.size(), 1);
  EXPECT_EQ(scanned.entries[0].original_path, "/tmp/original link");
  EXPECT_EQ(scanned.problems.size(), 4);
  EXPECT_TRUE(trash::remove(scanned.entries[0]));
  EXPECT_FALSE(fs::is_symlink(root() / "files/link"));
  EXPECT_FALSE(fs::exists(root() / "info/link.trashinfo"));
}

TEST_F(TrashTest, MissingParentAndConflictingNamesPreserveEntry) {
  const auto original = home() / "missing/occupied";
  const auto payload = root() / "files/item";
  std::ofstream(payload) << "original";
  sidecar("item", original.native());
  const auto scanned = scanFixture();
  ASSERT_EQ(scanned.entries.size(), 1);
  const auto& entry = scanned.entries.front();
  EXPECT_FALSE(trash::restore(entry));
  EXPECT_TRUE(fs::exists(payload));
  fs::create_directory(original.parent_path());
  std::ofstream(original) << "keep";
  EXPECT_FALSE(trash::restore(entry));
  std::string text;
  std::ifstream(original) >> text;
  EXPECT_EQ(text, "keep");
  EXPECT_TRUE(trash::restore(entry, home() / "new-name"));
  EXPECT_TRUE(fs::exists(home() / "new-name"));
  EXPECT_FALSE(fs::exists(root() / "info/item.trashinfo"));
}

TEST_F(TrashTest, ConcurrentRestoreAndRemovalActOnOneSnapshotOnlyOnce) {
  const auto original = home() / "original";
  std::ofstream(root() / "files/item") << "payload";
  sidecar("item", original.native());
  const auto scanned = scanFixture();
  ASSERT_EQ(scanned.entries.size(), 1);
  const auto& entry = scanned.entries.front();
  std::barrier start(2);
  auto restore = std::async(std::launch::async, [&] {
    start.arrive_and_wait();
    return trash::restore(entry).has_value();
  });
  auto remove = std::async(std::launch::async, [&] {
    start.arrive_and_wait();
    return trash::remove(entry).has_value();
  });
  const bool restored = restore.get();
  EXPECT_NE(restored, remove.get());
  EXPECT_EQ(fs::exists(original), restored);
  EXPECT_FALSE(fs::exists(root() / "files/item"));
  EXPECT_FALSE(fs::exists(root() / "info/item.trashinfo"));
}

TEST_F(TrashTest, StaleSnapshotCannotDeleteReplacement) {
  std::ofstream(root() / "files/item") << "old";
  sidecar("item", (home() / "original").native());
  const auto scanned = scanFixture();
  ASSERT_EQ(scanned.entries.size(), 1);
  fs::rename(root() / "files/item", root() / "files/old");
  std::ofstream(root() / "files/item") << "new";
  EXPECT_FALSE(trash::remove(scanned.entries.front()));
  EXPECT_TRUE(fs::exists(root() / "files/item"));
}

}  // namespace

TEST_F(TrashTest, IsolatedRetentionUsesInjectedClockAndSkipsUnmatchedNfs) {
  if (std::getenv("HOLONIGHT_TRASH_TEST_ISOLATED") == nullptr) {
    GTEST_SKIP() << "Run inside a mount namespace with only disposable Trash locations";
  }
  using namespace std::chrono;
  const auto now = sys_days{year{2025} / January / 10} + hours{12};
  for (const auto& name : {"old", "recent", "future", "invalid", "orphan"}) {
    std::ofstream(root() / "files" / name) << "payload";
  }
  sidecar("old", "/old", "2025-01-01T12:00:00");
  sidecar("recent", "/recent", "2025-01-08T12:00:00");
  sidecar("future", "/future", "2025-02-01T12:00:00");
  sidecar("invalid", "/invalid", "2025-02-30T12:00:00");

  trash::Policy policy{
      .enabled = false,
      .retention_days = 7,
      .nfs_shares = {{.mount_point = "/offline", .export_source = "server:/export"}},
  };
  EXPECT_TRUE(trash::expire(policy, now).empty());
  EXPECT_TRUE(fs::exists(root() / "files/old"));
  policy.enabled = true;
  const auto problems = trash::expire(policy, now);
  EXPECT_TRUE(std::ranges::any_of(problems, [](const auto& message) { return message.starts_with("/offline:"); }));
  EXPECT_FALSE(fs::exists(root() / "files/old"));
  EXPECT_FALSE(fs::exists(root() / "info/old.trashinfo"));
  for (const auto& name : {"recent", "future", "invalid", "orphan"}) {
    EXPECT_TRUE(fs::exists(root() / "files" / name)) << name;
  }
}

TEST_F(TrashTest, CrossMountCopyFailureKeepsTheTrashItem) {
  const auto* destination = std::getenv("HOLONIGHT_TRASH_TEST_OTHER_MOUNT");
  if (destination == nullptr) {
    GTEST_SKIP() << "Supply an isolated writable mount to exercise the cross-mount fallback";
  }
  const fs::path target(destination);
  fs::create_directory(root() / "files/item");
  ASSERT_EQ(mkfifo((root() / "files/item/fifo").c_str(), 0600), 0);
  sidecar("item", "/item");
  const auto scanned = scanFixture();
  ASSERT_EQ(scanned.entries.size(), 1);
  EXPECT_FALSE(trash::restore(scanned.entries.front(), target / "partial"));
  EXPECT_TRUE(fs::is_empty(target));
  EXPECT_TRUE(fs::exists(root() / "files/item/fifo"));
  EXPECT_TRUE(fs::exists(root() / "info/item.trashinfo"));

  std::ofstream(root() / "files/plain") << "keep";
  sidecar("plain", "/plain");
  const auto entries = scanFixture().entries;
  const auto plain = std::ranges::find(entries, std::string("plain"), &trash::Entry::name);
  ASSERT_NE(plain, entries.end());
  publication_error = EOPNOTSUPP;
  const auto unsupported = trash::restore(*plain, target / "unsupported");
  publication_error = 0;
  EXPECT_FALSE(unsupported);
  EXPECT_TRUE(fs::is_empty(target));
  EXPECT_TRUE(fs::exists(root() / "files/plain"));
  EXPECT_TRUE(fs::exists(root() / "info/plain.trashinfo"));

  create_competitor = true;
  const auto race = trash::restore(*plain, target / "race");
  create_competitor = false;
  EXPECT_FALSE(race);
  EXPECT_EQ(fs::file_size(target / "race"), 0U);
  EXPECT_TRUE(fs::exists(root() / "files/plain"));
  EXPECT_TRUE(fs::exists(root() / "info/plain.trashinfo"));
  fs::remove(target / "race");
  EXPECT_TRUE(fs::is_empty(target));
  EXPECT_TRUE(trash::restore(*plain, target / "restored"));
  EXPECT_FALSE(fs::exists(root() / "files/plain"));
  std::string content;
  std::ifstream(target / "restored") >> content;
  EXPECT_EQ(content, "keep");
}
