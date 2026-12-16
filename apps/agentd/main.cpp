// SPDX-License-Identifier: GPL-3.0-or-later
// holonightd - Lightweight daemon for routine maintenance automation.
// Copyright (C) 2026 holonightd contributors

#include "holonightd/Logger.h"
#include "holonightd/agentd/AgentActivity.h"
#include "holonightd/agentd/NotificationBridge.h"
#include "holonightd/agentd/ProviderNormalizer.h"
#include "holonightd/agentd/SessionRegistry.h"
#include "holonightd/agentd/ShellActivationClient.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <memory>
#include <thread>

#ifdef HOLONIGHTD_HAS_SYSTEMD
#include <systemd/sd-bus.h>
#endif

namespace {
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<bool> g_running{true};

struct AppContext {
  holonightd::agent::SessionRegistry registry;
  holonightd::Logger logger{holonightd::LogLevel::Info};
  std::unique_ptr<holonightd::agent::ActivationClient> activation_client;
  std::unique_ptr<holonightd::agent::NotificationBridge> notification_bridge;
};

void signalHandler(int sig) {
  if (sig == SIGINT || sig == SIGTERM) {
    g_running = false;
  }
}

#ifdef HOLONIGHTD_HAS_SYSTEMD
void bindSession(sd_bus* bus, const holonightd::agent::AgentSession& session, bool wait) {
  using Client = holonightd::agent::ShellActivationClient;
  const auto provider = holonightd::agent::providerInfo(session.provider);
  if (!session.activation || provider.icon.empty()) {
    return;
  }
  sd_bus_message* raw = nullptr;
  if (sd_bus_message_new_method_call(bus, &raw, Client::kDestination.data(), Client::kPath.data(),
                                     Client::kInterface.data(), "BindAgentSession") < 0) {
    return;
  }
  std::unique_ptr<sd_bus_message, decltype(&sd_bus_message_unref)> request(raw, sd_bus_message_unref);
  const auto& lineage = session.activation->process_lineage;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  if (sd_bus_message_append(raw, "sss", session.session_id.c_str(), provider.id.c_str(), provider.icon.c_str()) < 0 ||
      sd_bus_message_append_array(raw, 'u', lineage.data(), lineage.size() * sizeof(uint32_t)) < 0 ||
      sd_bus_message_append_basic(raw, 's', session.activation->title_hint.c_str()) < 0) {
    return;
  }
  if (wait) {
    (void)sd_bus_call(bus, raw, 500000, nullptr, nullptr);
  } else {
    sd_bus_message_set_expect_reply(raw, 0);
    (void)sd_bus_send(bus, raw, nullptr);
  }
}

int shellChanged(sd_bus_message* message, void* userdata, sd_bus_error* /*error*/) {
  const char* owner = nullptr;
  if (sd_bus_message_skip(message, "ss") > 0 && sd_bus_message_read_basic(message, 's', &owner) > 0 &&
      ((*owner) != 0)) {
    for (const auto& session : static_cast<AppContext*>(userdata)->registry.listSessions()) {
      bindSession(sd_bus_message_get_bus(message), session, false);
    }
  }
  return 0;
}

int methodRegisterSession(sd_bus_message* msg_ptr, void* userdata, sd_bus_error* /*ret_error*/) {
  const char* provider = nullptr;
  const char* session_id = nullptr;
  const char* cwd = nullptr;
  const char* metadata_json = nullptr;
  uint32_t pid = 0;

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  int ret_code = sd_bus_message_read(msg_ptr, "ssuss", &provider, &session_id, &pid, &cwd, &metadata_json);
  if (ret_code < 0) {
    return ret_code;
  }

  nlohmann::json meta;
  if (metadata_json != nullptr && !std::string_view(metadata_json).empty()) {
    try {
      meta = nlohmann::json::parse(metadata_json);
    } catch (...) {
    }
  }

  auto* ctx = static_cast<AppContext*>(userdata);
  std::string assigned =
      ctx->registry.registerSession(holonightd::agent::providerInfo(provider).id,
                                    session_id != nullptr ? session_id : "", pid, cwd != nullptr ? cwd : "", meta);

  if (auto session = ctx->registry.getSession(assigned)) {
    bindSession(sd_bus_message_get_bus(msg_ptr), *session, true);
  }
  ctx->logger.info("Registered agent session: " + assigned + " (" + (provider != nullptr ? provider : "") + ")");

  sd_bus* bus_ptr = sd_bus_message_get_bus(msg_ptr);
  if (bus_ptr != nullptr) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    sd_bus_emit_signal(bus_ptr, "/org/holonight/AgentActivity1", "org.holonight.AgentActivity1", "SessionAdded", "sss",
                       assigned.c_str(), provider != nullptr ? provider : "", cwd != nullptr ? cwd : "");
  }

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  return sd_bus_reply_method_return(msg_ptr, "s", assigned.c_str());
}

int methodPublishEvent(sd_bus_message* msg_ptr, void* userdata, sd_bus_error* /*ret_error*/) {
  const char* session_id = nullptr;
  const char* provider = nullptr;
  const char* cwd = nullptr;
  const char* event_type = nullptr;
  const char* state_str = nullptr;
  const char* title = nullptr;
  const char* message = nullptr;

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  int ret_code = sd_bus_message_read(msg_ptr, "sssssss", &session_id, &provider, &cwd, &event_type, &state_str, &title,
                                     &message);  // NOLINT(cppcoreguidelines-pro-type-vararg)

  if (ret_code < 0) {
    return ret_code;
  }

  auto* ctx = static_cast<AppContext*>(userdata);

  holonightd::agent::AgentEvent event;
  event.session_id = session_id != nullptr ? session_id : "";
  event.provider = provider != nullptr ? provider : "";
  event.project_path = cwd != nullptr ? cwd : "";
  event.title = title != nullptr ? title : "";
  event.message = message != nullptr ? message : "";

  auto parsed = holonightd::agent::agentStateFromString(state_str != nullptr ? state_str : "");
  if (parsed.has_value()) {
    event.state = *parsed;
  }

  bool is_success = ctx->registry.publishEvent(event);
  auto sess = ctx->registry.getSession(event.session_id);

  if (sess.has_value()) {
    if (ctx->notification_bridge != nullptr) {
      std::uint32_t notif_id = ctx->notification_bridge->sendNotification(*sess, event, sess->notification_id);
      ctx->registry.updateNotificationId(event.session_id, notif_id);
    }

    sd_bus* bus_ptr = sd_bus_message_get_bus(msg_ptr);
    if (bus_ptr != nullptr) {
      std::string state_name = holonightd::agent::toString(event.state);
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
      sd_bus_emit_signal(bus_ptr, "/org/holonight/AgentActivity1", "org.holonight.AgentActivity1", "SessionChanged",
                         "ssss", event.session_id.c_str(), state_name.c_str(), event.title.c_str(),
                         event.message.c_str());

      if (event.state == holonightd::agent::AgentState::WaitingForApproval ||
          event.state == holonightd::agent::AgentState::WaitingForInput) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
        sd_bus_emit_signal(bus_ptr, "/org/holonight/AgentActivity1", "org.holonight.AgentActivity1",
                           "AttentionRequested", "ssss", event.session_id.c_str(), sess->provider.c_str(),
                           event.title.c_str(), event.message.c_str());
      }
    }
  }

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  return sd_bus_reply_method_return(msg_ptr, "b", is_success ? 1 : 0);
}

int methodEndSession(sd_bus_message* msg_ptr, void* userdata, sd_bus_error* /*ret_error*/) {
  const char* session_id = nullptr;
  const char* result = nullptr;

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  int ret_code = sd_bus_message_read(msg_ptr, "ss", &session_id, &result);
  if (ret_code < 0) {
    return ret_code;
  }

  auto* ctx = static_cast<AppContext*>(userdata);
  bool is_success =
      ctx->registry.endSession(session_id != nullptr ? session_id : "", result != nullptr ? result : "Completed");

  ctx->logger.info("Ended agent session: " + std::string(session_id != nullptr ? session_id : ""));

  sd_bus* bus_ptr = sd_bus_message_get_bus(msg_ptr);
  if (bus_ptr != nullptr) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    sd_bus_emit_signal(bus_ptr, "/org/holonight/AgentActivity1", "org.holonight.AgentActivity1", "SessionRemoved", "ss",
                       session_id != nullptr ? session_id : "", result != nullptr ? result : "Completed");
  }

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  return sd_bus_reply_method_return(msg_ptr, "b", is_success ? 1 : 0);
}

int methodActivateSession(sd_bus_message* msg_ptr, void* userdata, sd_bus_error* /*ret_error*/) {
  const char* session_id = nullptr;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  const int result = sd_bus_message_read(msg_ptr, "s", &session_id);
  if (result < 0) {
    return result;
  }
  auto* ctx = static_cast<AppContext*>(userdata);
  const bool accepted =
      ctx->activation_client != nullptr && holonightd::agent::activateSession(ctx->registry, *ctx->activation_client,
                                                                              session_id != nullptr ? session_id : "");
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  return sd_bus_reply_method_return(msg_ptr, "b", accepted ? 1 : 0);
}

// NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
const sd_bus_vtable agent_activity_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("RegisterSession", "ssuss", "s", methodRegisterSession, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("PublishEvent", "sssssss", "b", methodPublishEvent, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("EndSession", "ss", "b", methodEndSession, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ActivateSession", "s", "b", methodActivateSession, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("SessionAdded", "sss", 0),
    SD_BUS_SIGNAL("SessionChanged", "ssss", 0),
    SD_BUS_SIGNAL("SessionRemoved", "ss", 0),
    SD_BUS_SIGNAL("AttentionRequested", "ssss", 0),
    SD_BUS_VTABLE_END,
};
#endif

}  // namespace

int main(int /*argc*/, char** /*argv*/) {
  AppContext context;
  context.logger.info("Starting holonight-agentd (AI Agent Activity Daemon v0.1.0)...");

  std::signal(SIGINT, signalHandler);
  std::signal(SIGTERM, signalHandler);

#ifdef HOLONIGHTD_HAS_SYSTEMD
  sd_bus* bus_ptr = nullptr;
  int ret_code = sd_bus_open_user(&bus_ptr);
  if (ret_code < 0) {
    context.logger.error("Failed to connect to D-Bus user session bus: " + std::string(std::strerror(-ret_code)));
    return 1;
  }
  std::unique_ptr<sd_bus, void (*)(sd_bus*)> bus_guard(bus_ptr, [](sd_bus* b_handle) {
    if (b_handle != nullptr) {
      sd_bus_unref(b_handle);
    }
  });
  context.activation_client = std::make_unique<holonightd::agent::ShellActivationClient>(bus_ptr);
  context.notification_bridge =
      std::make_unique<holonightd::agent::NotificationBridge>(bus_ptr, *context.activation_client);

  ret_code = sd_bus_add_object_vtable(bus_ptr, nullptr, "/org/holonight/AgentActivity1", "org.holonight.AgentActivity1",
                                      static_cast<const sd_bus_vtable*>(agent_activity_vtable), &context);

  if (ret_code < 0) {
    context.logger.error("Failed to register D-Bus vtable: " + std::string(std::strerror(-ret_code)));
    return 1;
  }

  sd_bus_add_match(bus_ptr, nullptr,
                   "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',"
                   "member='NameOwnerChanged',arg0='org.holonight.Shell'",
                   shellChanged, &context);
  ret_code = sd_bus_request_name(bus_ptr, "org.holonight.AgentActivity1", 0);
  if (ret_code < 0) {
    context.logger.warn("Could not request name org.holonight.AgentActivity1 on user bus: " +
                        std::string(std::strerror(-ret_code)));
  } else {
    context.logger.info("Registered D-Bus service org.holonight.AgentActivity1 on user bus");
  }

  auto next_prune = std::chrono::steady_clock::now() + std::chrono::minutes{1};
  while (g_running) {
    ret_code = sd_bus_process(bus_ptr, nullptr);
    if (ret_code < 0) {
      context.logger.error("D-Bus processing error: " + std::string(std::strerror(-ret_code)));
      break;
    }
    if (ret_code > 0) {
      continue;
    }
    if (std::chrono::steady_clock::now() >= next_prune) {
      const auto previous = context.registry.listSessions();
      context.registry.pruneStaleSessions();
      for (const auto& session : previous) {
        if (session.activation && !context.registry.getSession(session.session_id)) {
          // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
          sd_bus_emit_signal(bus_ptr, "/org/holonight/AgentActivity1", "org.holonight.AgentActivity1", "SessionRemoved",
                             "ss", session.session_id.c_str(), "Expired");
        }
      }
      next_prune = std::chrono::steady_clock::now() + std::chrono::minutes{1};
    }
    (void)sd_bus_wait(bus_ptr, 250000);  // 250ms
  }
#else
  context.logger.info("systemd sd-bus disabled. holonight-agentd running in standalone mode");
  auto next_prune = std::chrono::steady_clock::now() + std::chrono::minutes{1};
  while (g_running) {
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    if (std::chrono::steady_clock::now() >= next_prune) {
      context.registry.pruneStaleSessions();
      next_prune = std::chrono::steady_clock::now() + std::chrono::minutes{1};
    }
  }
#endif

  context.logger.info("holonight-agentd daemon shutting down cleanly.");
  return 0;
}
