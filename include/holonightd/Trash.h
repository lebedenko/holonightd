// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>
#include <expected>
#include <filesystem>
#include <string>
#include <vector>

namespace holonightd::trash {

struct Share {
  std::filesystem::path mount_point;
  std::string export_source;
  bool operator==(const Share&) const = default;
};

struct Policy {
  bool enabled = false;
  int retention_days = 7;
  std::vector<Share> nfs_shares;
};

std::filesystem::path policyPath();
std::expected<Policy, std::string> readPolicy(const std::filesystem::path& path);
std::expected<std::string, std::string> serializePolicy(const Policy& policy);

struct Location {
  std::filesystem::path root;
  std::filesystem::path mount_point;
  unsigned long long mount_id = 0;
};

struct Entry {
  Location location;
  std::string name;
  std::filesystem::path original_path;
  std::chrono::sys_seconds deleted_at;
  unsigned long long payload_inode = 0;
  unsigned long long info_inode = 0;
  std::chrono::nanoseconds payload_changed{};
  std::chrono::nanoseconds info_changed{};
};

struct Scan {
  std::vector<Entry> entries;
  std::vector<std::string> problems;
};

// A null policy discovers active Trash locations for interactive use.
Scan scan(const Policy* policy = nullptr);
std::expected<void, std::string> remove(const Entry& entry);
/// Publishes without overwriting. Cross-mount copies are staged privately and synced before publication.
/// A cleanup error after publication can leave both the restored item and its Trash entry.
std::expected<void, std::string> restore(const Entry& entry, const std::filesystem::path& destination = {});
std::vector<Share> activeNfsShares();
std::vector<std::string> expire(const Policy& policy, std::chrono::system_clock::time_point now);

}  // namespace holonightd::trash
