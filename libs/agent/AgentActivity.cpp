// SPDX-License-Identifier: GPL-3.0-or-later
// holonightd - Lightweight daemon for routine maintenance automation.
// Copyright (C) 2026 holonightd contributors

#include "holonightd/agentd/AgentActivity.h"

#include "holonightd/agentd/SessionRegistry.h"
#include "holonightd/agentd/ShellActivationClient.h"

#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>

namespace holonightd::agent {

Provider providerInfo(std::string_view executable) {
  const auto command = std::filesystem::path(executable).filename().string();
  struct Entry {
    std::string_view id, alias, name, asset, theme;
  };
  static constexpr std::array entries{
      Entry{
          .id = "claude",
          .alias = "claude-code",
          .name = "Claude Code",
          .asset = "claude-code.svg",
          .theme = "claude",
      },
      Entry{.id = "codex", .alias = "codex", .name = "Codex", .asset = "codex.svg", .theme = "codex"},
      Entry{.id = "kiro", .alias = "kiro-cli", .name = "Kiro CLI", .asset = "kiro.svg", .theme = "kiro"},
      Entry{
          .id = "antigravity",
          .alias = "agy",
          .name = "Antigravity",
          .asset = "antigravity.svg",
          .theme = "google-antigravity",
      },
  };
  for (const auto& entry : entries) {
    if (command != entry.id && command != entry.alias) {
      continue;
    }
    Provider info{.id = std::string(entry.id), .name = std::string(entry.name), .icon = std::string(entry.theme)};
    std::error_code error;
    if (const auto* home = std::getenv("HOME")) {
      for (const auto* ext : {".png", ".svg", ".jpg"}) {
        auto file = std::filesystem::path(home) / ".local/share/icons/holonight" / (info.id + ext);
        if (std::filesystem::is_regular_file(file, error)) {
          info.icon = file.string();
          return info;
        }
      }
    }
    const auto binary = std::filesystem::read_symlink("/proc/self/exe", error);
    for (const auto& dir : {
             binary.parent_path().parent_path() / "share/holonight/agentd",
             std::filesystem::path(HOLONIGHT_AGENT_ASSET_DIR),
         }) {
      if (std::filesystem::is_regular_file(dir / entry.asset, error)) {
        info.icon = (dir / entry.asset).string();
        break;
      }
    }
    return info;
  }
  return {.id = command, .name = command.empty() ? "Agent" : command, .icon = {}};
}

std::string toString(AgentState state) {
  switch (state) {
    case AgentState::Starting:
      return "Starting";
    case AgentState::Working:
      return "Working";
    case AgentState::WaitingForApproval:
      return "WaitingForApproval";
    case AgentState::WaitingForInput:
      return "WaitingForInput";
    case AgentState::Completed:
      return "Completed";
    case AgentState::Failed:
      return "Failed";
    case AgentState::Cancelled:
      return "Cancelled";
  }
  return "Working";
}

std::optional<AgentState> agentStateFromString(const std::string& str) {
  if (str == "Starting" || str == "starting") {
    return AgentState::Starting;
  }
  if (str == "Working" || str == "working") {
    return AgentState::Working;
  }
  if (str == "WaitingForApproval" || str == "waiting_for_approval" || str == "permission_prompt" ||
      str == "PermissionRequest" || str == "PreToolUse") {
    return AgentState::WaitingForApproval;
  }
  if (str == "WaitingForInput" || str == "waiting_for_input" || str == "idle_prompt") {
    return AgentState::WaitingForInput;
  }
  if (str == "Completed" || str == "completed" || str == "stop" || str == "Stop") {
    return AgentState::Completed;
  }
  if (str == "Failed" || str == "failed" || str == "error") {
    return AgentState::Failed;
  }
  if (str == "Cancelled" || str == "cancelled") {
    return AgentState::Cancelled;
  }
  return std::nullopt;
}

nlohmann::json AgentEvent::toJson() const {
  return nlohmann::json{
      {"provider", provider},       {"session_id", session_id},     {"project_path", project_path},
      {"terminal_id", terminal_id}, {"state", toString(state)},     {"title", title},
      {"message", message},         {"timestamp_ms", timestamp_ms}, {"metadata", metadata},
  };
}

AgentEvent AgentEvent::fromJson(const nlohmann::json& json_obj) {
  AgentEvent event;
  if (json_obj.contains("provider") && json_obj["provider"].is_string()) {
    event.provider = json_obj["provider"].get<std::string>();
  }
  if (json_obj.contains("session_id") && json_obj["session_id"].is_string()) {
    event.session_id = json_obj["session_id"].get<std::string>();
  }
  if (json_obj.contains("project_path") && json_obj["project_path"].is_string()) {
    event.project_path = json_obj["project_path"].get<std::string>();
  }
  if (json_obj.contains("terminal_id") && json_obj["terminal_id"].is_string()) {
    event.terminal_id = json_obj["terminal_id"].get<std::string>();
  }
  if (json_obj.contains("state") && json_obj["state"].is_string()) {
    auto parsed_state = agentStateFromString(json_obj["state"].get<std::string>());
    if (parsed_state.has_value()) {
      event.state = *parsed_state;
    }
  }
  if (json_obj.contains("title") && json_obj["title"].is_string()) {
    event.title = json_obj["title"].get<std::string>();
  }
  if (json_obj.contains("message") && json_obj["message"].is_string()) {
    event.message = json_obj["message"].get<std::string>();
  }
  if (json_obj.contains("timestamp_ms") && json_obj["timestamp_ms"].is_number_unsigned()) {
    event.timestamp_ms = json_obj["timestamp_ms"].get<std::uint64_t>();
  }
  if (json_obj.contains("metadata") && json_obj["metadata"].is_object()) {
    event.metadata = json_obj["metadata"];
  }
  return event;
}

bool activateSession(const SessionRegistry& registry, ActivationClient& client, const std::string& session_id) {
  const auto session = registry.getSession(session_id);
  if (!session.has_value() || !session->activation.has_value() || !session->activation->valid()) {
    return false;
  }
  return client.activate(*session->activation).accepted;
}

}  // namespace holonightd::agent
