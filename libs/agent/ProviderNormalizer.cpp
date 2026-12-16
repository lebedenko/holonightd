// SPDX-License-Identifier: GPL-3.0-or-later
// holonightd - Lightweight daemon for routine maintenance automation.
// Copyright (C) 2026 holonightd contributors

#include "holonightd/agentd/ProviderNormalizer.h"

#include <chrono>
#include <regex>

namespace holonightd::agent {

namespace {

std::uint64_t currentTimestampMs() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
          .count());
}

void extractJsonStringField(const nlohmann::json& json_obj, const char* key, std::string& target) {
  if (json_obj.contains(key) && json_obj[key].is_string()) {
    target = json_obj[key].get<std::string>();
  }
}

}  // namespace

AgentEvent ClaudeNormalizer::normalize(std::string_view raw_json_or_text, std::string_view default_session_id) const {
  AgentEvent event;
  event.provider = "claude";
  event.session_id = std::string(default_session_id);
  event.timestamp_ms = currentTimestampMs();

  try {
    auto parsed_json = nlohmann::json::parse(raw_json_or_text);

    extractJsonStringField(parsed_json, "session_id", event.session_id);
    extractJsonStringField(parsed_json, "cwd", event.project_path);
    extractJsonStringField(parsed_json, "title", event.title);
    extractJsonStringField(parsed_json, "message", event.message);
    if (event.message.empty()) {
      extractJsonStringField(parsed_json, "assistant_response", event.message);
    }

    std::string ntype;
    extractJsonStringField(parsed_json, "hook_event_name", ntype);
    if (ntype.empty() || ntype == "Notification") {
      extractJsonStringField(parsed_json, "notification_type", ntype);
    }
    if (ntype.empty()) {
      extractJsonStringField(parsed_json, "event", ntype);
    }

    if (ntype == "permission_prompt" || ntype == "PermissionPrompt") {
      event.recognized = true;
      event.state = AgentState::WaitingForApproval;
      if (event.title.empty()) {
        event.title = "Permission needed";
      }
    } else if (ntype == "idle_prompt" || ntype == "IdlePrompt") {
      event.recognized = true;
      event.state = AgentState::WaitingForInput;
      if (event.title.empty()) {
        event.title = "Waiting for input";
      }
    } else if (ntype == "completed" || ntype == "stop" || ntype == "Stop" || ntype == "AgentTurnComplete") {
      event.recognized = true;
      event.state = AgentState::Completed;
      if (event.title.empty()) {
        event.title = "Task completed";
      }
    }
    event.metadata = parsed_json;

  } catch (const nlohmann::json::exception&) {
    event.title = "Claude Code Notification";
    event.message = std::string(raw_json_or_text);
    event.state = AgentState::Working;
  }

  return event;
}

std::string preview(std::string_view message) {
  constexpr size_t limit = 200;
  std::string result;
  size_t count = 0;
  size_t last = 0;
  bool space = false;
  for (const char character : message) {
    const auto byte = static_cast<unsigned char>(character);
    if (byte <= 32) {
      space = !result.empty();
      continue;
    }
    if ((byte & 0xc0U) != 0x80U) {
      if (count + (space ? 2U : 1U) > limit) {
        if (count == limit) {
          result.resize(last);
        }
        return result + "…";
      }
      if (space) {
        result += ' ';
        ++count;
        space = false;
      }
      last = result.size();
      ++count;
    }
    result += character;
  }
  return result;
}

void formatCodexEvent(AgentEvent& event) {
  if (event.state == AgentState::WaitingForApproval) {
    std::string tool;
    extractJsonStringField(event.metadata, "tool_name", tool);
    static const std::regex name("[a-zA-Z0-9_.:-]{1,96}");
    event.title = "Approval required";
    event.message =
        std::regex_match(tool, name) ? "Codex needs permission to use " + tool + "." : "Codex needs permission.";
  } else if (event.state == AgentState::Completed) {
    event.title = "Completed";
    event.message.clear();
    extractJsonStringField(event.metadata, "message", event.message);
    extractJsonStringField(event.metadata, "last_assistant_message", event.message);
    // Bound regex work even for large answers and pasted logs.
    auto text = event.message.substr(0, 4096);
    if (text.size() < event.message.size()) {
      auto end = text.size();
      while ((static_cast<unsigned char>(event.message[end]) & 0xc0U) == 0x80U) {
        --end;
      }
      text.resize(end);
    }
    static const std::regex links(R"(!?\[([^\]\n]+)\]\([^\)\n]*\))");
    static const std::regex markup(R"((^|\n)[ \t]*(#{1,6}|>|[-+*]|[0-9]+\.)[ \t]+|```[\w-]*|`|\*\*|__|~~)");
    static const std::regex emphasis(R"((^|\s)[*_]([^*_\n]+)[*_](?=\s|[.,!?]|$))");
    text = std::regex_replace(text, links, "$1");
    text = std::regex_replace(text, markup, " ");
    event.message = preview(std::regex_replace(text, emphasis, "$1$2"));
  }
}

AgentEvent CodexNormalizer::normalize(std::string_view raw_json_or_text, std::string_view default_session_id) const {
  AgentEvent event;
  event.provider = "codex";
  event.session_id = std::string(default_session_id);
  event.timestamp_ms = currentTimestampMs();
  event.metadata = nlohmann::json::parse(raw_json_or_text, nullptr, false);
  extractJsonStringField(event.metadata, "session_id", event.session_id);
  extractJsonStringField(event.metadata, "cwd", event.project_path);
  extractJsonStringField(event.metadata, "message", event.message);
  std::string name;
  extractJsonStringField(event.metadata, "event", name);
  extractJsonStringField(event.metadata, "hook_event_name", name);
  if (name == "approval" || name == "pre_tool_use") {
    name = "PermissionRequest";
  }
  if (name == "start") {
    name = "Working";
  }
  if (const auto state = agentStateFromString(name)) {
    event.recognized = true;
    event.state = *state;
  }
  formatCodexEvent(event);
  return event;
}

AgentEvent KiroNormalizer::normalize(std::string_view raw_json_or_text, std::string_view default_session_id) const {
  AgentEvent event;
  event.provider = "kiro";
  event.session_id = std::string(default_session_id);
  event.timestamp_ms = currentTimestampMs();

  try {
    auto parsed_json = nlohmann::json::parse(raw_json_or_text);

    extractJsonStringField(parsed_json, "session_id", event.session_id);
    extractJsonStringField(parsed_json, "cwd", event.project_path);

    std::string trig;
    extractJsonStringField(parsed_json, "hook_event_name", trig);
    if (trig.empty()) {
      extractJsonStringField(parsed_json, "trigger", trig);
    }

    if (trig == "AgentTurnComplete" || trig == "stop" || trig == "Stop" || trig == "completed") {
      event.recognized = true;
      event.state = AgentState::Completed;
      event.title = "Task completed";
    } else if (trig == "ApprovalRequired" || trig == "permission_prompt") {
      event.recognized = true;
      event.state = AgentState::WaitingForApproval;
      event.title = "Approval required";
    }

    extractJsonStringField(parsed_json, "message", event.message);
    if (event.message.empty()) {
      extractJsonStringField(parsed_json, "assistant_response", event.message);
    }
    event.metadata = parsed_json;

  } catch (const nlohmann::json::exception&) {
    event.title = "Kiro CLI Notification";
    event.message = std::string(raw_json_or_text);
    event.state = AgentState::Working;
  }

  return event;
}

AgentEvent AntigravityNormalizer::normalize(std::string_view raw_json_or_text,
                                            std::string_view default_session_id) const {
  AgentEvent event;
  event.provider = "antigravity";
  event.session_id = std::string(default_session_id);
  event.timestamp_ms = currentTimestampMs();

  try {
    auto parsed_json = nlohmann::json::parse(raw_json_or_text);

    extractJsonStringField(parsed_json, "session_id", event.session_id);
    if (event.session_id.empty()) {
      extractJsonStringField(parsed_json, "conversationId", event.session_id);
    }
    extractJsonStringField(parsed_json, "cwd", event.project_path);

    if (parsed_json.contains("state") && parsed_json["state"].is_string()) {
      auto parsed = agentStateFromString(parsed_json["state"].get<std::string>());
      if (parsed.has_value()) {
        event.recognized = true;
        event.state = *parsed;
      }
    }
    extractJsonStringField(parsed_json, "title", event.title);
    extractJsonStringField(parsed_json, "message", event.message);
    event.metadata = parsed_json;
  } catch (const nlohmann::json::exception&) {
    event.title = "Antigravity Notification";
    event.message = std::string(raw_json_or_text);
    event.state = AgentState::Working;
  }

  return event;
}

AgentEvent NormalizerFactory::normalize(std::string_view provider, std::string_view raw_json_or_text,
                                        std::string_view default_session_id) {
  const auto info = providerInfo(provider);
  provider = info.id;
  if (provider == "claude") {
    return ClaudeNormalizer{}.normalize(raw_json_or_text, default_session_id);
  }
  if (provider == "codex") {
    return CodexNormalizer{}.normalize(raw_json_or_text, default_session_id);
  }
  if (provider == "kiro") {
    return KiroNormalizer{}.normalize(raw_json_or_text, default_session_id);
  }
  if (provider == "antigravity") {
    return AntigravityNormalizer{}.normalize(raw_json_or_text, default_session_id);
  }
  // Generic fallback normalizer
  return AntigravityNormalizer{}.normalize(raw_json_or_text, default_session_id);
}

}  // namespace holonightd::agent
