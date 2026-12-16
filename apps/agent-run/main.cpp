// SPDX-License-Identifier: GPL-3.0-or-later
// holonightd - Lightweight daemon for routine maintenance automation.
// Copyright (C) 2026 holonightd contributors

#include "holonightd/agentd/AgentActivity.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <nlohmann/json.hpp>
#include <regex>
#include <span>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#ifdef HOLONIGHTD_HAS_SYSTEMD
#include <systemd/sd-bus.h>
#endif

namespace {

void setTerminalTitle(const std::string& provider, const std::string& project_name) {
  // OSC 0 escape sequence to set window title
  std::cout << "\033]0;" << provider << " · " << project_name << "\007" << std::flush;
}

void restoreTerminalTitle(const std::string& project_name) {
  std::cout << "\033]0;" << project_name << "\007" << std::flush;
}

std::string getCwd() {
  std::error_code err_code;
  auto path_obj = std::filesystem::current_path(err_code);
  if (err_code) {
    return ".";
  }
  return path_obj.string();
}

std::string getProjectName(const std::string& cwd) {
  std::filesystem::path path_obj(cwd);
  if (path_obj.has_filename()) {
    return path_obj.filename().string();
  }
  return cwd;
}

bool hasCodexHooks() {
  const char* home = std::getenv("HOME");
  const char* custom = std::getenv("CODEX_HOME");
  if ((custom == nullptr) && (home == nullptr)) {
    return false;
  }
  const auto dir = (custom != nullptr) ? std::filesystem::path(custom) : std::filesystem::path(home) / ".codex";
  std::ifstream file(dir / "hooks.json");
  if (!file) {
    return false;
  }
  const auto config = nlohmann::json::parse(file, nullptr, false);
  if (!config.contains("hooks")) {
    return false;
  }
  for (const auto* event : {"Stop", "PermissionRequest"}) {
    if (!config["hooks"].contains(event)) {
      return false;
    }
    bool found = false;
    for (const auto& group : config["hooks"][event]) {
      if (!group.contains("hooks")) {
        continue;
      }
      for (const auto& hook : group["hooks"]) {
        if (!hook.contains("command") || !hook["command"].is_string()) {
          continue;
        }
        const auto command = hook["command"].get<std::string>();
        found |= command.contains("HOLONIGHT_CODEX_NOTIFICATIONS") &&
                 command.contains("holonight-agent-event --provider codex");
      }
    }
    if (!found) {
      return false;
    }
  }
  return true;
}

bool ownsNotifications(std::span<char*> args) {
  static const std::regex subcommand(
      "agents|exec|e|review|login|logout|mcp|mcp-server|plugin|app-server|remote-control|completion|update|doctor|"
      "sandbox|debug|queue|archive|delete|migrate-rollouts|migrate-nfs-db|unarchive|exec-server|features|help|cloud|"
      "apply|a");
  static const std::regex override_config(R"((?:-c=?|--config=)?\s*tui\s*(?:\.\s*notifications)?\s*=.*)");
  for (const auto* value : args.subspan(2)) {
    const std::string_view arg(value);
    if (arg == "--") {
      break;
    }
    if (arg == "--help" || arg == "-h" || arg == "-V" || arg == "--version" || std::regex_match(value, subcommand) ||
        std::regex_match(value, override_config)) {
      return false;
    }
  }
  const auto* path = std::getenv("PATH");
  if (path == nullptr || !hasCodexHooks()) {
    return false;
  }
  std::istringstream dirs(path);
  std::string dir;
  while (std::getline(dirs, dir, ':')) {
    if (access((std::filesystem::path(dir) / "holonight-agent-event").c_str(), X_OK) == 0) {
      return true;
    }
  }
  return false;
}

[[noreturn]] void executeAgent(std::span<char*> args, const std::string& session_id, bool own) {
  if (setenv("HOLONIGHT_AGENT_SESSION_ID", session_id.c_str(), 1) != 0) {
    std::perror("setenv failed");
    _exit(1);
  }
  // Child process: execute agent command
  std::vector<char*> exec_args;
  exec_args.push_back(args[1]);
  std::string option = "-c";
  std::string config = "tui.notifications=false";
  unsetenv("HOLONIGHT_CODEX_NOTIFICATIONS");
  if (own && setenv("HOLONIGHT_CODEX_NOTIFICATIONS", "1", 1) == 0) {
    exec_args.push_back(option.data());
    exec_args.push_back(config.data());
  }
  for (std::size_t i = 2; i < args.size(); ++i) {
    exec_args.push_back(args[i]);
  }
  exec_args.push_back(nullptr);

  execvp(exec_args[0], exec_args.data());
  std::perror("execvp failed");
  _exit(127);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::cerr << "Usage: hn-agent-run <agent_command> [args...]\n";
    return 1;
  }

  std::span<char*> args(argv, static_cast<std::size_t>(argc));
  std::string provider = holonightd::agent::providerInfo(args[1]).id;
  bool registered = false;
  std::string cwd = getCwd();
  std::string project_name = getProjectName(cwd);
  auto pid = static_cast<uint32_t>(getpid());
  std::string session_id = provider + "-" + std::to_string(pid);
  nlohmann::json metadata = nlohmann::json::object();
  const auto title = project_name + " [" + session_id + "]";
  metadata["terminal_title"] = provider + " · " + title;
  const std::string metadata_json = metadata.dump();

  setTerminalTitle(provider, title);

#ifdef HOLONIGHTD_HAS_SYSTEMD
  sd_bus* bus_ptr = nullptr;
  if (sd_bus_open_user(&bus_ptr) >= 0) {
    std::unique_ptr<sd_bus, void (*)(sd_bus*)> bus_guard(bus_ptr, [](sd_bus* b_handle) {
      if (b_handle != nullptr) {
        sd_bus_unref(b_handle);
      }
    });

    sd_bus_set_method_call_timeout(bus_ptr, 1'500'000);
    sd_bus_message* reply_ptr = nullptr;
    sd_bus_error bus_error{};

    const int status =
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
        sd_bus_call_method(bus_ptr, "org.holonight.AgentActivity1", "/org/holonight/AgentActivity1",
                           "org.holonight.AgentActivity1", "RegisterSession", &bus_error, &reply_ptr, "ssuss",
                           provider.c_str(), session_id.c_str(), pid, cwd.c_str(), metadata_json.c_str());
    if (reply_ptr != nullptr) {
      const char* assigned = nullptr;
      registered = status >= 0 && sd_bus_message_has_signature(reply_ptr, "s") > 0 &&
                   sd_bus_message_read_basic(reply_ptr, 's', &assigned) > 0 && (assigned != nullptr) &&
                   session_id == assigned;
      sd_bus_message_unref(reply_ptr);
    }
    sd_bus_error_free(&bus_error);
  }
#endif

  setTerminalTitle(args[1], project_name);
  if (!registered) {
    std::cerr << "holonight-agentd registration failed, keeping native notifications\n";
  }
  const bool own = registered && provider == "codex" && ownsNotifications(args);
  pid_t child_pid = fork();
  if (child_pid < 0) {
    std::perror("fork failed");
    restoreTerminalTitle(project_name);
    return 1;
  }
  if (child_pid == 0) {
    executeAgent(args, session_id, own);
  }

  int exit_status = 0;
  pid_t wait_result = waitpid(child_pid, &exit_status, 0);
  while (wait_result < 0 && errno == EINTR) {
    wait_result = waitpid(child_pid, &exit_status, 0);
  }
  if (wait_result < 0) {
    std::perror("waitpid failed");
    restoreTerminalTitle(project_name);
    return 1;
  }

#ifdef HOLONIGHTD_HAS_SYSTEMD
  if (registered && sd_bus_open_user(&bus_ptr) >= 0) {
    std::unique_ptr<sd_bus, void (*)(sd_bus*)> bus_guard(bus_ptr, [](sd_bus* b_handle) {
      if (b_handle != nullptr) {
        sd_bus_unref(b_handle);
      }
    });

    sd_bus_set_method_call_timeout(bus_ptr, 1'500'000);
    sd_bus_message* reply_ptr = nullptr;
    sd_bus_error bus_error{};

    std::string result = (WIFEXITED(exit_status) && WEXITSTATUS(exit_status) == 0) ? "Completed" : "Failed";
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    sd_bus_call_method(bus_ptr, "org.holonight.AgentActivity1", "/org/holonight/AgentActivity1",
                       "org.holonight.AgentActivity1", "EndSession", &bus_error, &reply_ptr, "ss", session_id.c_str(),
                       result.c_str());
    if (reply_ptr != nullptr) {
      sd_bus_message_unref(reply_ptr);
    }
    sd_bus_error_free(&bus_error);
  }
#endif

  restoreTerminalTitle(project_name);
  return WIFEXITED(exit_status) ? WEXITSTATUS(exit_status) : 128 + WTERMSIG(exit_status);
}
