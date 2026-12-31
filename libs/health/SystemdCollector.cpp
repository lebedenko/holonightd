// SPDX-License-Identifier: GPL-3.0-or-later
// holonightd - Lightweight daemon for routine maintenance automation.
// Copyright (C) 2026 holonightd contributors
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

#include "holonightd/SystemdCollector.h"

// NOLINTBEGIN
#include <nlohmann/json.hpp>
// NOLINTEND

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>

#ifdef HOLONIGHTD_HAS_SYSTEMD
#include <systemd/sd-bus.h>
#include <systemd/sd-journal.h>
#include <systemd/sd-messages.h>
#endif

namespace holonightd {

namespace {
using nlohmann::json;

#ifdef HOLONIGHTD_HAS_SYSTEMD
struct BusDeleter {
  void operator()(sd_bus* bus_handle) const { sd_bus_unref(bus_handle); }
};

struct MessageDeleter {
  void operator()(sd_bus_message* msg_handle) const { sd_bus_message_unref(msg_handle); }
};

std::string journalField(sd_journal* journal, const char* key) {
  const void* data = nullptr;
  size_t length = 0;
  const int result = sd_journal_get_data(journal, key, &data, &length);
  if (result == -ENOENT) {
    return {};
  }
  if (result < 0) {
    throw std::runtime_error(std::string("Cannot read journal field ") + key);
  }
  const std::string_view value{static_cast<const char*>(data), length};
  return std::string{value.substr(value.find('=') + 1)};
}

struct JournalDeleter {
  void operator()(sd_journal* journal_handle) const { sd_journal_close(journal_handle); }
};
#endif
}  // namespace

SystemdCollector::SystemdCollector(SystemdCollectorOptions options) : options_{std::move(options)} {
  if (options_.flapping_threshold <= 0) {
    std::cerr << "warning: flapping_threshold must be positive; falling back to default 3\n";
    options_.flapping_threshold = 3;
  }
  if (options_.flapping_window_seconds <= 0) {
    std::cerr << "warning: flapping_window_seconds must be positive; falling back to default 300\n";
    options_.flapping_window_seconds = 300;
  }
}

bool SystemdCollector::isUnitIgnored(const std::string& unit_name) const {
  return std::ranges::any_of(options_.ignore_units, [&](const std::string& ignored) { return unit_name == ignored; });
}

std::vector<ObservationEvent> SystemdCollector::flappingEvents(std::span<const ScheduledRestart> restarts,
                                                               std::chrono::system_clock::time_point now) const {
  const auto cutoff = now - std::chrono::seconds{options_.flapping_window_seconds};
  std::map<std::string, std::set<std::string>> jobs;
  for (const auto& restart : restarts) {
    if (restart.timestamp >= cutoff && restart.timestamp <= now && !isUnitIgnored(restart.unit)) {
      jobs[restart.unit].insert(restart.cursor);
    }
  }
  std::vector<ObservationEvent> events;
  for (const auto& [unit, cursors] : jobs) {
    if (cursors.size() < static_cast<size_t>(options_.flapping_threshold)) {
      continue;
    }
    ObservationEvent event;
    event.timestamp = now;
    event.source = "systemd";
    event.category = "systemd.unit";
    event.subject = unit;
    event.severity = Severity::Warning;
    event.signal = "unit_flapping";
    event.value = std::to_string(cursors.size());
    event.attributes_json =
        json{{"restart_count", cursors.size()}, {"flapping_window_seconds", options_.flapping_window_seconds}}.dump();
    events.push_back(std::move(event));
  }
  return events;
}

std::vector<ObservationEvent> SystemdCollector::collect(std::vector<std::string>* failures) {
  std::vector<ObservationEvent> events;
  const auto report = [&](const std::string& error) {
    if (failures != nullptr) {
      failures->push_back("SystemdCollector: " + error);
    } else {
      std::clog << error << '\n';
    }
  };
#ifndef HOLONIGHTD_HAS_SYSTEMD
  report("Systemd support unavailable");
#else
  const auto now = std::chrono::system_clock::now();
  try {
    sd_bus* bus_raw = nullptr;
    const int ret_open = sd_bus_open_system(&bus_raw);
    if (ret_open < 0) {
      throw std::runtime_error(std::string("D-Bus: ") + std::strerror(-ret_open));
    }
    std::unique_ptr<sd_bus, BusDeleter> bus{bus_raw};
    collectUnitEvents(bus.get(), now, events);
  } catch (const std::exception& error) {
    report(error.what());
  }
  try {
    collectJournalEvents(now, events);
  } catch (const std::exception& error) {
    report(error.what());
  }
#endif
  return events;
}

#ifdef HOLONIGHTD_HAS_SYSTEMD
void SystemdCollector::collectUnitEvents(sd_bus* bus_ptr, const std::chrono::system_clock::time_point& now,
                                         std::vector<ObservationEvent>& events) {
  sd_bus_error error{};
  sd_bus_message* reply_raw = nullptr;

  const int ret_call = sd_bus_call_method(  // NOLINT(cppcoreguidelines-pro-type-vararg)
      bus_ptr, "org.freedesktop.systemd1", "/org/freedesktop/systemd1", "org.freedesktop.systemd1.Manager", "ListUnits",
      &error, &reply_raw, "");

  if (ret_call < 0) {
    const std::string message = error.message != nullptr ? error.message : std::strerror(-ret_call);
    sd_bus_error_free(&error);
    throw std::runtime_error("ListUnits: " + message);
  }
  sd_bus_error_free(&error);

  std::unique_ptr<sd_bus_message, MessageDeleter> reply{reply_raw};

  if (sd_bus_message_enter_container(reply.get(), 'a', "(ssssssouso)") < 0) {
    throw std::runtime_error("Invalid ListUnits response");
  }

  int status = 0;
  while ((status = sd_bus_message_enter_container(reply.get(), 'r', "ssssssouso")) > 0) {
    const char* unit_name = nullptr;
    const char* description = nullptr;
    const char* load_state = nullptr;
    const char* active_state = nullptr;
    const char* sub_state = nullptr;
    const char* followed = nullptr;
    const char* unit_path = nullptr;
    std::uint32_t job_id = 0;
    const char* job_type = nullptr;
    const char* job_path = nullptr;

    const int ret_read = sd_bus_message_read(  // NOLINT(cppcoreguidelines-pro-type-vararg)
        reply.get(), "ssssssouso", &unit_name, &description, &load_state, &active_state, &sub_state, &followed,
        &unit_path, &job_id, &job_type, &job_path);

    if (ret_read <= 0 || unit_name == nullptr) {
      throw std::runtime_error("Invalid ListUnits record");
    }
    {
      const std::string name{unit_name};
      const std::string active{active_state != nullptr ? active_state : ""};
      const std::string sub{sub_state != nullptr ? sub_state : ""};
      const std::string load{load_state != nullptr ? load_state : ""};

      if (!isUnitIgnored(name) && active == "failed") {
        ObservationEvent event;
        event.timestamp = now;
        event.source = "systemd";
        event.category = "systemd.unit";
        event.subject = name;
        event.severity = Severity::Error;
        event.signal = "unit_failed";
        event.value = "failed";

        const json attr = {
            {"active_state", active},
            {"sub_state", sub},
            {"load_state", load},
        };
        event.attributes_json = attr.dump();
        events.push_back(std::move(event));
      }
    }

    if (sd_bus_message_exit_container(reply.get()) < 0) {
      throw std::runtime_error("Invalid ListUnits record");
    }
  }

  if (status < 0 || sd_bus_message_exit_container(reply.get()) < 0) {
    throw std::runtime_error("Incomplete ListUnits response");
  }
}

void SystemdCollector::collectJournalEvents(const std::chrono::system_clock::time_point& now,
                                            std::vector<ObservationEvent>& events) {
  sd_journal* journal_raw = nullptr;
  const int ret_journal = sd_journal_open(&journal_raw, SD_JOURNAL_LOCAL_ONLY);
  if (ret_journal < 0 || journal_raw == nullptr) {
    throw std::runtime_error("Cannot open system journal");
  }
  std::unique_ptr<sd_journal, JournalDeleter> journal{journal_raw};

  constexpr auto kRestart = SD_MESSAGE_UNIT_RESTART_SCHEDULED_STR;
  if (sd_journal_add_match(journal.get(), "MESSAGE_ID=" SD_MESSAGE_UNIT_RESTART_SCHEDULED_STR, 0) < 0 ||
      sd_journal_add_match(journal.get(), "MESSAGE_ID=fc2e22bc6e6f47b9b90e653896802e39", 0) < 0) {
    throw std::runtime_error("Cannot filter system journal");
  }

  const auto cutoff_us = std::chrono::duration_cast<std::chrono::microseconds>(
                             (now - std::chrono::seconds{options_.flapping_window_seconds}).time_since_epoch())
                             .count();
  if (sd_journal_seek_realtime_usec(journal.get(), static_cast<uint64_t>(cutoff_us)) < 0) {
    throw std::runtime_error("Cannot seek system journal");
  }
  std::vector<ScheduledRestart> restarts;
  int status = 0;
  while ((status = sd_journal_next(journal.get())) > 0) {
    if (journalField(journal.get(), "MESSAGE_ID") == kRestart) {
      auto unit = journalField(journal.get(), "UNIT");
      if (unit.empty()) {
        unit = journalField(journal.get(), "USER_UNIT");
      }
      uint64_t timestamp = 0;
      char* cursor = nullptr;
      if (unit.empty() || sd_journal_get_realtime_usec(journal.get(), &timestamp) < 0 ||
          sd_journal_get_cursor(journal.get(), &cursor) < 0) {
        throw std::runtime_error("Incomplete restart record in system journal");
      }
      const std::unique_ptr<char, decltype(&std::free)> owned_cursor{cursor, std::free};
      restarts.push_back({
          .unit = std::move(unit),
          .cursor = cursor,
          .timestamp = std::chrono::system_clock::time_point{std::chrono::microseconds{timestamp}},
      });
      continue;
    }
    const auto exe = journalField(journal.get(), "COREDUMP_EXE");
    const auto unit = journalField(journal.get(), "COREDUMP_UNIT");
    const auto exe_name = exe.empty() ? "unknown" : exe;
    const auto unit_name = unit.empty() ? "unknown" : unit;
    const std::string subject = (unit_name != "unknown" && !unit_name.empty()) ? unit_name : exe_name;

    if (!isUnitIgnored(subject)) {
      ObservationEvent cd_event;
      cd_event.timestamp = now;
      cd_event.source = "systemd";
      cd_event.category = "systemd.coredump";
      cd_event.subject = subject;
      cd_event.severity = Severity::Error;
      cd_event.signal = "coredump";
      cd_event.value = exe_name;

      const json cd_attr = {
          {"executable", exe_name},
          {"unit", unit_name},
      };
      cd_event.attributes_json = cd_attr.dump();
      events.push_back(std::move(cd_event));
    }
  }
  if (status < 0) {
    throw std::runtime_error("Incomplete system journal scan");
  }
  auto flapping = flappingEvents(restarts, now);
  events.insert(events.end(), std::make_move_iterator(flapping.begin()), std::make_move_iterator(flapping.end()));
}
#endif

}  // namespace holonightd
