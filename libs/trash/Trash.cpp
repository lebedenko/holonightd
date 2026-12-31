// SPDX-License-Identifier: GPL-3.0-or-later
#include "holonightd/Trash.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace holonightd::trash {
namespace {

namespace fs = std::filesystem;
constexpr auto info_suffix = ".trashinfo";
constexpr int directory_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

class Fd {
 public:
  explicit Fd(int value = -1) : value_(value) {}
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;
  Fd(Fd&& other) noexcept : value_(std::exchange(other.value_, -1)) {}
  Fd& operator=(Fd&& other) noexcept {
    std::swap(value_, other.value_);
    return *this;
  }
  ~Fd() {
    if (value_ >= 0) {
      close(value_);
    }
  }
  [[nodiscard]] int get() const { return value_; }

 private:
  int value_;
};

Fd openAt(int parent, const char* name, int flags, mode_t mode = 0) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  return Fd(openat(parent, name, flags, mode));
}

std::string errorText() { return std::strerror(errno); }

struct Mount {
  Share share;
  unsigned long long mount_id;
  std::string type;
};

std::string unescapeMountField(const std::string& field) {
  std::string result;
  for (std::size_t i = 0; i < field.size(); ++i) {
    if (field[i] == '\\' && i + 3 < field.size()) {
      result += static_cast<char>(((field[i + 1] - '0') * 64) + ((field[i + 2] - '0') * 8) + field[i + 3] - '0');
      i += 3;
    } else {
      result += field[i];
    }
  }
  return result;
}

std::vector<Mount> mounts() {
  std::ifstream input("/proc/self/mountinfo");
  std::vector<Mount> result;
  for (std::string line; std::getline(input, line);) {
    std::istringstream row(line);
    std::string unused;
    std::string mount_point;
    std::string type;
    std::string source;
    unsigned long long mount_id = 0;
    if (!(row >> mount_id >> unused >> unused >> unused >> mount_point)) {
      continue;
    }
    while (row >> unused && unused != "-") {
    }
    if (row >> type >> source) {
      result.push_back({
          .share = {.mount_point = unescapeMountField(mount_point), .export_source = unescapeMountField(source)},
          .mount_id = mount_id,
          .type = type,
      });
    }
  }
  return result;
}

bool nfs(const Mount& mount) { return mount.type == "nfs" || mount.type == "nfs4"; }

bool systemMount(const Mount& mount) {
  const auto& point = mount.share.mount_point.native();
  return point == "/boot" || point.starts_with("/boot/") || point == "/efi" || point.starts_with("/efi/") ||
         point == "/run/credentials" || point.starts_with("/run/credentials/") || point == "/run/user" ||
         point.starts_with("/run/user/") || point == "/var/lib/docker" || point.starts_with("/var/lib/docker/");
}

bool local(const Mount& mount) {
  // Only classify block-backed mounts and explicitly local virtual filesystems as local.
  return mount.share.export_source.starts_with("/dev/") || mount.type == "tmpfs" || mount.type == "overlay" ||
         mount.type == "ramfs" || mount.type == "zfs";
}

std::optional<struct statx> statAt(int descriptor, const char* name, int flags = 0) {
  struct statx info{};
  if (statx(descriptor, name, flags | AT_NO_AUTOMOUNT | AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS | STATX_MNT_ID, &info) !=
      0) {
    return std::nullopt;
  }
  if ((info.stx_mask & STATX_MNT_ID) == 0U) {
    errno = EOPNOTSUPP;
    return std::nullopt;
  }
  return info;
}

std::expected<Fd, std::error_code> openPath(const fs::path& path, const std::vector<Mount>& table) {
  if (!path.is_absolute()) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  constexpr int path_flags = O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
  auto current = openAt(AT_FDCWD, "/", path_flags);
  for (const auto& component : path.relative_path()) {
    if (component.empty() || component == ".") {
      continue;
    }
    if (component == "..") {
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    // O_PATH opens an untriggered automount as the autofs directory itself.
    auto next = openAt(current.get(), component.c_str(), path_flags);
    if (next.get() < 0) {
      return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    const auto info = statAt(next.get(), "", AT_EMPTY_PATH);
    if (!info) {
      return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    const auto mount = std::ranges::find(table, info->stx_mnt_id, &Mount::mount_id);
    if (mount == table.end() || mount->type == "autofs") {
      return std::unexpected(std::make_error_code(std::errc::no_such_device));
    }
    current = std::move(next);
  }
  return current;
}

bool privateDirectory(const struct statx& info) {
  return S_ISDIR(info.stx_mode) && info.stx_uid == getuid() && (info.stx_mode & 05777) == 0700;
}

struct OpenTrash {
  Fd root;
  Fd files;
  Fd info;
};

std::expected<Fd, std::string> privateChild(int parent, const char* name, unsigned long long mount_id) {
  const auto before = statAt(parent, name);
  if (!before || before->stx_mnt_id != mount_id || !privateDirectory(*before)) {
    return std::unexpected(std::string("Invalid Trash directory ") + name);
  }
  auto descriptor = openAt(parent, name, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  const auto after = statAt(descriptor.get(), "", AT_EMPTY_PATH);
  if (!after || after->stx_mnt_id != mount_id || after->stx_ino != before->stx_ino || !privateDirectory(*after)) {
    return std::unexpected(std::string("Cannot open Trash directory ") + name);
  }
  return descriptor;
}

std::expected<OpenTrash, std::string> openTrash(Fd root, unsigned long long mount_id) {
  const auto info = statAt(root.get(), "", AT_EMPTY_PATH);
  if (!info || info->stx_mnt_id != mount_id || !privateDirectory(*info)) {
    return std::unexpected("Invalid Trash root");
  }
  auto files = privateChild(root.get(), "files", mount_id);
  auto metadata = privateChild(root.get(), "info", mount_id);
  if (!files || !metadata) {
    return std::unexpected(files ? metadata.error() : files.error());
  }
  return OpenTrash{.root = std::move(root), .files = std::move(*files), .info = std::move(*metadata)};
}

std::expected<std::vector<std::string>, std::string> names(int descriptor) {
  // fdopendir takes ownership of the descriptor.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  const int copy = openat(descriptor, ".", directory_flags);
  if (copy < 0) {
    return std::unexpected(errorText());
  }
  const auto close_listing = [](DIR* directory) { closedir(directory); };
  std::unique_ptr<DIR, decltype(close_listing)> listing(fdopendir(copy), close_listing);
  if (!listing) {
    const auto error = errorText();
    close(copy);
    return std::unexpected(error);
  }
  std::vector<std::string> result;
  while (true) {
    errno = 0;
    const auto* item = readdir(listing.get());
    if (item == nullptr) {
      if (errno != 0) {
        return std::unexpected(errorText());
      }
      return result;
    }
    const std::string name(&item->d_name[0]);
    if (name != "." && name != "..") {
      result.push_back(name);
    }
  }
}

std::optional<std::string> decodePath(std::string_view value) {
  std::string path;
  constexpr std::string_view hex = "0123456789abcdef";
  const auto digit = [hex](char character) {
    if (character >= 'A' && character <= 'F') {
      character = static_cast<char>(character - 'A' + 'a');
    }
    return hex.find(character);
  };
  for (std::size_t i = 0; i < value.size(); ++i) {
    if (value[i] != '%') {
      path += value[i];
      continue;
    }
    if (value.size() - i < 3) {
      return std::nullopt;
    }
    const auto high = digit(value[i + 1]);
    const auto low = digit(value[i + 2]);
    if (high == std::string_view::npos || low == std::string_view::npos) {
      return std::nullopt;
    }
    path += static_cast<char>((high * 16) + low);
    i += 2;
  }
  if (path.empty() || path.contains('\0')) {
    return std::nullopt;
  }
  return path;
}

std::optional<std::chrono::sys_seconds> deletionTime(const std::string& value) {
  std::tm date{};
  std::istringstream input(value);
  input >> std::get_time(&date, "%Y-%m-%dT%H:%M:%S");
  if (input.fail() || value.size() != 19) {
    return std::nullopt;
  }
  date.tm_isdst = -1;
  const auto time = std::mktime(&date);
  std::ostringstream roundtrip;
  roundtrip << std::put_time(&date, "%Y-%m-%dT%H:%M:%S");
  if (roundtrip.str() != value) {
    return std::nullopt;
  }
  return std::chrono::sys_seconds(std::chrono::seconds(time));
}

auto changed(const struct statx& info) {
  return std::chrono::seconds(info.stx_ctime.tv_sec) + std::chrono::nanoseconds(info.stx_ctime.tv_nsec);
}

std::optional<std::pair<fs::path, std::chrono::sys_seconds>> parseMetadata(const std::string& contents) {
  std::istringstream input(contents);
  std::string line;
  if (!std::getline(input, line) || line != "[Trash Info]") {
    return std::nullopt;
  }
  std::optional<std::string> path;
  std::optional<std::chrono::sys_seconds> date;
  while (std::getline(input, line) && !line.starts_with('[')) {
    if (line.starts_with("Path=") && !path) {
      path = decodePath(std::string_view(line).substr(5));
      if (!path) {
        return std::nullopt;
      }
    } else if (line.starts_with("DeletionDate=") && !date) {
      date = deletionTime(line.substr(13));
      if (!date) {
        return std::nullopt;
      }
    }
  }
  if (!path || !date) {
    return std::nullopt;
  }
  return std::pair{fs::path(*path), *date};
}

std::optional<Entry> readEntry(const OpenTrash& trash, const Location& location, const std::string& name) {
  const auto payload = statAt(trash.files.get(), name.c_str());
  const auto sidecar = name + info_suffix;
  const auto before = statAt(trash.info.get(), sidecar.c_str());
  if (!before || !S_ISREG(before->stx_mode) || before->stx_mnt_id != location.mount_id) {
    return std::nullopt;
  }
  auto metadata = openAt(trash.info.get(), sidecar.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  const auto info = statAt(metadata.get(), "", AT_EMPTY_PATH);
  if (!payload || !info || !S_ISREG(info->stx_mode) || info->stx_uid != getuid() || info->stx_ino != before->stx_ino ||
      payload->stx_mnt_id != location.mount_id || info->stx_mnt_id != location.mount_id) {
    return std::nullopt;
  }
  constexpr std::size_t max_metadata_size = 64 * 1024;
  std::string contents;
  std::array<char, 4096> buffer{};
  while (true) {
    const auto count = read(metadata.get(), buffer.data(), buffer.size());
    if (count < 0) {
      return std::nullopt;
    }
    if (count == 0) {
      break;
    }
    contents.append(buffer.data(), static_cast<std::size_t>(count));
    if (contents.size() > max_metadata_size) {
      return std::nullopt;
    }
  }
  const auto parsed = parseMetadata(contents);
  if (!parsed) {
    return std::nullopt;
  }
  auto [original, date] = *parsed;
  if (original.filename().empty() || original.filename() == "." ||
      std::ranges::find(original, fs::path("..")) != original.end()) {
    return std::nullopt;
  }
  if (!original.is_absolute()) {
    if (location.mount_point.empty()) {
      return std::nullopt;
    }
    original = location.mount_point / original;
  }
  return Entry{
      .location = location,
      .name = name,
      .original_path = original,
      .deleted_at = date,
      .payload_inode = payload->stx_ino,
      .info_inode = info->stx_ino,
      .payload_changed = changed(*payload),
      .info_changed = changed(*info),
  };
}

void scanRoot(int parent, const char* child, const Location& location, Scan& result) {
  if (!statAt(parent, child) && errno == ENOENT) {
    return;
  }
  auto root = privateChild(parent, child, location.mount_id);
  if (!root) {
    result.problems.push_back(location.root.native() + ": " + root.error());
    return;
  }
  auto trash = openTrash(std::move(*root), location.mount_id);
  if (!trash) {
    result.problems.push_back(location.root.native() + ": " + trash.error());
    return;
  }
  const auto files = names(trash->files.get());
  const auto info = names(trash->info.get());
  if (!files || !info) {
    result.problems.push_back(location.root.native() + ": " + (files ? info.error() : files.error()));
    return;
  }
  std::set<std::string> entries(files->begin(), files->end());
  for (const auto& name : *info) {
    if (name.ends_with(info_suffix)) {
      entries.insert(name.substr(0, name.size() - std::strlen(info_suffix)));
    }
  }
  for (const auto& name : entries) {
    if (!name.empty() && name != "." && name != "..") {
      if (auto entry = readEntry(*trash, location, name)) {
        result.entries.push_back(std::move(*entry));
        continue;
      }
    }
    result.problems.push_back((location.root / name).native() + ": missing or invalid Trash entry");
  }
}

std::expected<void, std::string> removePayload(int parent, const std::string& name, unsigned long long mount_id) {
  const auto before = statAt(parent, name.c_str());
  if (!before || before->stx_mnt_id != mount_id) {
    return std::unexpected("Payload unavailable or on a different mount");
  }
  const bool directory = S_ISDIR(before->stx_mode);
  if (directory) {
    auto descriptor = openAt(parent, name.c_str(), directory_flags);
    const auto after = statAt(descriptor.get(), "", AT_EMPTY_PATH);
    if (!after || after->stx_ino != before->stx_ino || after->stx_mnt_id != mount_id) {
      return std::unexpected("Payload directory changed");
    }
    const auto children = names(descriptor.get());
    if (!children) {
      return std::unexpected(children.error());
    }
    for (const auto& child : *children) {
      if (auto result = removePayload(descriptor.get(), child, mount_id); !result) {
        return result;
      }
    }
  }
  const auto current = statAt(parent, name.c_str());
  if (!current || current->stx_ino != before->stx_ino || current->stx_mnt_id != mount_id) {
    return std::unexpected("Payload changed during removal");
  }
  if (unlinkat(parent, name.c_str(), directory ? AT_REMOVEDIR : 0) != 0) {
    return std::unexpected(errorText());
  }
  return {};
}

bool allowed(const Mount& mount, const Policy* policy) {
  if (policy == nullptr) {
    return true;
  }
  return nfs(mount) ? std::ranges::find(policy->nfs_shares, mount.share) != policy->nfs_shares.end() : local(mount);
}

fs::path dataHome() {
  const auto* data = std::getenv("XDG_DATA_HOME");
  if (data != nullptr && fs::path(data).is_absolute()) {
    return data;
  }
  const auto* home = std::getenv("HOME");
  if (home != nullptr && fs::path(home).is_absolute()) {
    return fs::path(home) / ".local/share";
  }
  return {};
}

void scanHome(const std::vector<Mount>& table, const Policy* policy, Scan& result) {
  const auto path = dataHome();
  if (path.empty()) {
    return;
  }
  for (const auto& mount : table) {
    const auto relative = path.lexically_relative(mount.share.mount_point);
    if (nfs(mount) && !relative.empty() && *relative.begin() != ".." && !allowed(mount, policy)) {
      return;
    }
  }
  const auto directory = openPath(path, table);
  if (!directory) {
    if (directory.error() != std::errc::no_such_file_or_directory) {
      result.problems.push_back(path.native() + ": " + directory.error().message());
    }
    return;
  }
  const auto info = statAt(directory->get(), "", AT_EMPTY_PATH);
  if (!info) {
    result.problems.push_back(path.native() + ": " + errorText());
    return;
  }
  const auto mount = std::ranges::find(table, info->stx_mnt_id, &Mount::mount_id);
  if (mount != table.end() && allowed(*mount, policy)) {
    scanRoot(directory->get(), "Trash", {.root = path / "Trash", .mount_point = {}, .mount_id = mount->mount_id},
             result);
  }
}

void scanMount(const Mount& mount, const std::vector<Mount>& table, const std::string& uid, Scan& result) {
  const auto& point = mount.share.mount_point;
  const auto directory = openPath(point, table);
  const auto info = directory ? statAt(directory->get(), "", AT_EMPTY_PATH) : std::nullopt;
  if (!info || info->stx_mnt_id != mount.mount_id) {
    result.problems.push_back(point.native() + ": mount unavailable or changed");
    return;
  }
  const auto fallback = ".Trash-" + uid;
  scanRoot(directory->get(), fallback.c_str(),
           {.root = point / fallback, .mount_point = point, .mount_id = mount.mount_id}, result);
  const auto shared = statAt(directory->get(), ".Trash");
  if (!shared && errno == ENOENT) {
    return;
  }
  const auto sticky = [](const struct statx& stat) { return S_ISDIR(stat.stx_mode) && (stat.stx_mode & S_ISVTX) != 0; };
  const auto shared_path = point / ".Trash";
  if (!shared || shared->stx_mnt_id != mount.mount_id || !sticky(*shared)) {
    result.problems.push_back(shared_path.native() + ": invalid or unreadable shared Trash");
    return;
  }
  const auto shared_dir = openAt(directory->get(), ".Trash", O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  const auto opened = statAt(shared_dir.get(), "", AT_EMPTY_PATH);
  if (!opened || opened->stx_mnt_id != mount.mount_id || opened->stx_ino != shared->stx_ino || !sticky(*opened)) {
    result.problems.push_back(shared_path.native() + ": cannot open shared Trash");
    return;
  }
  scanRoot(shared_dir.get(), uid.c_str(), {.root = shared_path / uid, .mount_point = point, .mount_id = mount.mount_id},
           result);
}

}  // namespace

Scan scan(const Policy* policy) {
  Scan result;
  const auto table = mounts();
  if (table.empty()) {
    result.problems.emplace_back("Cannot read the mount table");
    return result;
  }
  scanHome(table, policy, result);
  if (policy != nullptr) {
    for (const auto& share : policy->nfs_shares) {
      if (std::ranges::none_of(table, [&share](const Mount& mount) { return nfs(mount) && mount.share == share; })) {
        result.problems.push_back(share.mount_point.native() + ": configured NFS export is offline or has changed");
      }
    }
  }
  const auto uid = std::to_string(getuid());
  for (const auto& mount : table) {
    if (!systemMount(mount) && allowed(mount, policy) &&
        (local(mount) || nfs(mount) || mount.type == "cifs" || mount.type == "smb3" || mount.type == "fuseblk" ||
         mount.type == "fuse.sshfs" || mount.type == "virtiofs")) {
      scanMount(mount, table, uid, result);
    }
  }
  return result;
}

std::vector<Share> activeNfsShares() {
  std::vector<Share> result;
  for (const auto& mount : mounts()) {
    if (nfs(mount)) {
      result.push_back(mount.share);
    }
  }
  return result;
}

namespace {
struct LockedEntry {
  OpenTrash trash;
  Fd lock;
};

std::expected<LockedEntry, std::string> lockEntry(const Entry& entry) {
  if (entry.name.empty() || entry.name == "." || entry.name == ".." || entry.name.contains('/') ||
      entry.name.contains('\0')) {
    return std::unexpected("Invalid payload name");
  }
  auto root = openPath(entry.location.root, mounts());
  if (!root) {
    return std::unexpected(root.error().message());
  }
  auto trash = openTrash(std::move(*root), entry.location.mount_id);
  if (!trash) {
    return std::unexpected(trash.error());
  }
  // Lock an ordinary file so Linux NFS can implement flock as a server-side lock.
  auto lock =
      openAt(trash->root.get(), ".holonight.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
  const auto lock_info = statAt(lock.get(), "", AT_EMPTY_PATH);
  if (!lock_info || !S_ISREG(lock_info->stx_mode) || lock_info->stx_uid != getuid() ||
      lock_info->stx_mnt_id != entry.location.mount_id || flock(lock.get(), LOCK_EX) != 0) {
    return std::unexpected("Cannot lock Trash");
  }
  const auto current = readEntry(*trash, entry.location, entry.name);
  if (!current || current->payload_inode != entry.payload_inode || current->info_inode != entry.info_inode ||
      current->payload_changed != entry.payload_changed || current->info_changed != entry.info_changed ||
      current->deleted_at != entry.deleted_at || current->original_path != entry.original_path) {
    return std::unexpected("Trash entry changed");
  }
  return LockedEntry{.trash = std::move(*trash), .lock = std::move(lock)};
}

std::expected<void, std::string> removeMetadata(const Entry& entry, const OpenTrash& trash) {
  if (unlinkat(trash.info.get(), (entry.name + info_suffix).c_str(), 0) != 0) {
    return std::unexpected(errorText());
  }
  return {};
}

std::expected<void, std::string> copyPayload(int source_fd, const std::string& source, int destination_fd,
                                             const std::string& destination, unsigned long long mount_id,
                                             std::optional<struct statx> copy_root = std::nullopt);

std::expected<void, std::string> copyDirectory(int source_fd, const std::string& source, int destination_fd,
                                               const std::string& destination, const struct statx& info,
                                               std::optional<struct statx> copy_root) {
  const auto mount_id = info.stx_mnt_id;
  auto from = openAt(source_fd, source.c_str(), directory_flags);
  const auto opened = statAt(from.get(), "", AT_EMPTY_PATH);
  if (!opened || opened->stx_ino != info.stx_ino || opened->stx_mnt_id != mount_id) {
    return std::unexpected("Payload directory changed");
  }
  if (mkdirat(destination_fd, destination.c_str(), 0700) != 0) {
    return std::unexpected(errorText());
  }
  auto output = openAt(destination_fd, destination.c_str(), directory_flags);
  if (output.get() < 0) {
    return std::unexpected(errorText());
  }
  if (!copy_root) {
    copy_root = statAt(output.get(), "", AT_EMPTY_PATH);
    if (!copy_root) {
      return std::unexpected("Cannot validate the copied directory");
    }
  }
  const auto children = names(from.get());
  if (!children) {
    return std::unexpected(children.error());
  }
  for (const auto& child : *children) {
    if (auto copied = copyPayload(from.get(), child, output.get(), child, mount_id, copy_root); !copied) {
      return copied;
    }
  }
  if (fchmod(output.get(), info.stx_mode & 0777) != 0 || fsync(output.get()) != 0) {
    return std::unexpected(errorText());
  }
  return {};
}

std::expected<void, std::string> copySymlink(int source_fd, const std::string& source, int destination_fd,
                                             const std::string& destination) {
  std::string target(4096, '\0');
  const auto size = readlinkat(source_fd, source.c_str(), target.data(), target.size());
  if (size < 0 || static_cast<std::size_t>(size) == target.size()) {
    return std::unexpected("Cannot read payload symlink");
  }
  target.resize(static_cast<std::size_t>(size));
  if (symlinkat(target.c_str(), destination_fd, destination.c_str()) != 0) {
    return std::unexpected(errorText());
  }
  return {};
}

std::expected<void, std::string> copyRegularFile(int source_fd, const std::string& source, int destination_fd,
                                                 const std::string& destination, const struct statx& info) {
  auto from = openAt(source_fd, source.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  const auto opened = statAt(from.get(), "", AT_EMPTY_PATH);
  if (!opened || opened->stx_ino != info.stx_ino || opened->stx_mnt_id != info.stx_mnt_id ||
      !S_ISREG(opened->stx_mode)) {
    return std::unexpected("Payload changed");
  }
  auto output = openAt(destination_fd, destination.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (output.get() < 0) {
    return std::unexpected(errorText());
  }
  std::array<char, 65536> buffer{};
  while (true) {
    const auto count = read(from.get(), buffer.data(), buffer.size());
    if (count == 0) {
      break;
    }
    if (count < 0) {
      return std::unexpected(errorText());
    }
    for (ssize_t offset = 0; offset < count;) {
      const auto remaining =
          std::span(buffer).first(static_cast<std::size_t>(count)).subspan(static_cast<std::size_t>(offset));
      const auto written = write(output.get(), remaining.data(), remaining.size());
      if (written <= 0) {
        return std::unexpected(errorText());
      }
      offset += written;
    }
  }
  if (fchmod(output.get(), info.stx_mode & 0777) != 0 || fsync(output.get()) != 0) {
    return std::unexpected(errorText());
  }
  return {};
}
std::expected<void, std::string> copyPayload(int source_fd, const std::string& source, int destination_fd,
                                             const std::string& destination, unsigned long long mount_id,
                                             std::optional<struct statx> copy_root) {
  const auto info = statAt(source_fd, source.c_str());
  if (!info || info->stx_mnt_id != mount_id) {
    return std::unexpected("Payload unavailable or on a different mount");
  }
  if (copy_root && info->stx_dev_major == copy_root->stx_dev_major && info->stx_dev_minor == copy_root->stx_dev_minor &&
      info->stx_ino == copy_root->stx_ino) {
    return std::unexpected("The destination is inside the Trash payload");
  }
  if (S_ISDIR(info->stx_mode)) {
    return copyDirectory(source_fd, source, destination_fd, destination, *info, copy_root);
  }
  if (S_ISLNK(info->stx_mode)) {
    return copySymlink(source_fd, source, destination_fd, destination);
  }
  if (S_ISREG(info->stx_mode)) {
    return copyRegularFile(source_fd, source, destination_fd, destination, *info);
  }
  return std::unexpected("Unsupported payload type for copy");
}

std::expected<void, std::string> publishCopy(const Entry& entry, int source, int parent, const std::string& filename) {
  // Keep the staging directory private even when the destination parent is shared.
  std::uint64_t suffix{};
  if (getrandom(&suffix, sizeof(suffix), 0) != sizeof(suffix)) {
    return std::unexpected("Cannot generate staging name");
  }
  const auto staging = ".holonight-restore-" + std::to_string(suffix);
  if (staging == filename || mkdirat(parent, staging.c_str(), 0700) != 0) {
    return std::unexpected("Cannot create restore staging directory");
  }
  const auto stage = openAt(parent, staging.c_str(), directory_flags);
  const auto info = statAt(stage.get(), "", AT_EMPTY_PATH);
  if (!info || !privateDirectory(*info)) {
    if (unlinkat(parent, staging.c_str(), AT_REMOVEDIR) != 0) {
      return std::unexpected("Cannot validate or remove restore staging directory: " + errorText());
    }
    return std::unexpected("Cannot validate restore staging directory");
  }

  const auto cleanup = [&](std::string error) -> std::expected<void, std::string> {
    if (auto removed = removePayload(parent, staging, info->stx_mnt_id); !removed) {
      error += "; staging cleanup failed: " + removed.error();
    }
    return std::unexpected(error);
  };
  constexpr auto kPayload = "payload";
  if (auto copied = copyPayload(source, entry.name, stage.get(), kPayload, entry.location.mount_id); !copied) {
    return cleanup("Restore copy failed: " + copied.error());
  }
  if (fsync(stage.get()) != 0) {
    return cleanup("Could not sync staged copy: " + errorText());
  }
  if (renameat2(stage.get(), kPayload, parent, filename.c_str(), RENAME_NOREPLACE) != 0) {
    return cleanup("Could not publish restore: " + errorText());
  }
  if (unlinkat(parent, staging.c_str(), AT_REMOVEDIR) != 0) {
    return std::unexpected("Published restore, but staging cleanup failed: " + errorText());
  }
  if (fsync(parent) != 0) {
    return std::unexpected("Published restore, but destination sync failed: " + errorText());
  }
  return {};
}

}  // namespace

std::expected<void, std::string> remove(const Entry& entry) {
  auto locked = lockEntry(entry);
  if (!locked) {
    return std::unexpected(locked.error());
  }
  if (auto result = removePayload(locked->trash.files.get(), entry.name, entry.location.mount_id); !result) {
    return result;
  }
  return removeMetadata(entry, locked->trash);
}

std::expected<void, std::string> restore(const Entry& entry, const fs::path& destination) {
  const auto path = destination.empty() ? entry.original_path : destination;
  const auto filename = path.filename().native();
  if (!path.is_absolute() || filename.empty() || filename == "." || filename == ".." || path.native().contains('\0')) {
    return std::unexpected("Choose an existing folder and a file name");
  }
  auto locked = lockEntry(entry);
  if (!locked) {
    return std::unexpected(locked.error());
  }
  auto parent = openAt(AT_FDCWD, path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (parent.get() < 0) {
    return std::unexpected(errorText());
  }
  const auto trash_root = statAt(locked->trash.root.get(), "", AT_EMPTY_PATH);
  auto ancestor = openAt(parent.get(), ".", directory_flags);
  for (;;) {
    const auto here = statAt(ancestor.get(), "", AT_EMPTY_PATH);
    if (!here || !trash_root) {
      return std::unexpected("Cannot validate the restore destination");
    }
    if (here->stx_dev_major == trash_root->stx_dev_major && here->stx_dev_minor == trash_root->stx_dev_minor &&
        here->stx_ino == trash_root->stx_ino) {
      return std::unexpected("Choose a restore destination outside this Trash");
    }
    auto above = openAt(ancestor.get(), "..", directory_flags);
    const auto previous = statAt(above.get(), "", AT_EMPTY_PATH);
    if (!previous) {
      return std::unexpected("Cannot validate the restore destination");
    }
    if (previous->stx_mnt_id == here->stx_mnt_id && previous->stx_ino == here->stx_ino) {
      break;
    }
    ancestor = std::move(above);
  }
  const auto source = locked->trash.files.get();
  if (renameat2(source, entry.name.c_str(), parent.get(), filename.c_str(), RENAME_NOREPLACE) == 0) {
    if (auto metadata = removeMetadata(entry, locked->trash); !metadata) {
      return std::unexpected("Restored payload, but metadata cleanup failed: " + metadata.error());
    }
    return {};
  }
  if (errno != EXDEV) {
    return std::unexpected(errorText());
  }

  if (auto published = publishCopy(entry, source, parent.get(), filename); !published) {
    return published;
  }
  if (auto removed = removePayload(source, entry.name, entry.location.mount_id); !removed) {
    return std::unexpected("Restored the copy, but could not remove the Trash payload: " + removed.error());
  }
  if (auto metadata = removeMetadata(entry, locked->trash); !metadata) {
    return std::unexpected("Published restore, but metadata cleanup failed: " + metadata.error());
  }
  return {};
}

std::vector<std::string> expire(const Policy& policy, std::chrono::system_clock::time_point now) {
  if (!policy.enabled || policy.retention_days < 1 || policy.retention_days > 365) {
    return {};
  }
  auto result = scan(&policy);
  const auto cutoff = std::chrono::floor<std::chrono::seconds>(now) - std::chrono::days(policy.retention_days);
  for (const auto& entry : result.entries) {
    if (entry.deleted_at <= cutoff) {
      if (const auto removed = remove(entry); !removed) {
        result.problems.push_back((entry.location.root / entry.name).native() + ": " + removed.error());
      }
    }
  }
  return result.problems;
}

}  // namespace holonightd::trash
