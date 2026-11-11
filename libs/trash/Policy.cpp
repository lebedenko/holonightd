// SPDX-License-Identifier: GPL-3.0-or-later
#include "holonightd/Trash.h"

#include <algorithm>
#include <cstdlib>
#include <sstream>
#include <toml++/toml.hpp>

namespace holonightd::trash {
namespace {

bool valid(const Policy& policy) {
  if (policy.retention_days < 1 || policy.retention_days > 365) {
    return false;
  }
  return std::ranges::all_of(policy.nfs_shares, [](const Share& share) {
    return share.mount_point.is_absolute() && share.mount_point.lexically_normal() == share.mount_point &&
           !share.export_source.empty() && !share.mount_point.native().contains('\0') &&
           !share.export_source.contains('\0');
  });
}

}  // namespace

std::filesystem::path policyPath() {
  const auto* config = std::getenv("XDG_CONFIG_HOME");
  if ((config != nullptr) && std::filesystem::path(config).is_absolute()) {
    return std::filesystem::path(config) / "holonight/trash.toml";
  }
  const auto* home = std::getenv("HOME");
  if ((home != nullptr) && std::filesystem::path(home).is_absolute()) {
    return std::filesystem::path(home) / ".config/holonight/trash.toml";
  }
  return {};
}

std::expected<Policy, std::string> readPolicy(const std::filesystem::path& path) {
  try {
    const auto document = toml::parse_file(path.native());
    const auto* enabled = document["enabled"].as_boolean();
    const auto* days = document["retention_days"].as_integer();
    if ((enabled == nullptr) || (days == nullptr) || days->get() < 1 || days->get() > 365) {
      return std::unexpected("Invalid Trash retention settings");
    }
    Policy policy{.enabled = enabled->get(), .retention_days = static_cast<int>(days->get()), .nfs_shares = {}};
    if (document.contains("nfs_shares")) {
      const auto* shares = document["nfs_shares"].as_array();
      if (shares == nullptr) {
        return std::unexpected("Invalid Trash NFS share list");
      }
      for (const auto& node : *shares) {
        const auto* share = node.as_table();
        if ((share == nullptr) || !(*share)["mount_point"].is_string() || !(*share)["export_source"].is_string()) {
          return std::unexpected("Invalid Trash NFS share");
        }
        policy.nfs_shares.push_back({
            .mount_point = (*share)["mount_point"].as_string()->get(),
            .export_source = (*share)["export_source"].as_string()->get(),
        });
      }
    }
    if (!valid(policy)) {
      return std::unexpected("Invalid Trash retention settings");
    }
    return policy;
  } catch (const toml::parse_error& error) {
    return std::unexpected(std::string(error.description()));
  }
}

std::expected<std::string, std::string> serializePolicy(const Policy& policy) {
  if (!valid(policy)) {
    return std::unexpected("Invalid Trash retention settings");
  }
  toml::array shares;
  for (const auto& share : policy.nfs_shares) {
    shares.push_back(toml::table{{"mount_point", share.mount_point.native()}, {"export_source", share.export_source}});
  }
  const toml::table document{
      {"enabled", policy.enabled},
      {"retention_days", policy.retention_days},
      {"nfs_shares", std::move(shares)},
  };
  std::ostringstream output;
  output << document << '\n';
  return output.str();
}

}  // namespace holonightd::trash
