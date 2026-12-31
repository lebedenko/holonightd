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

#pragma once

#include "holonightd/ObservationEvent.h"

#include <chrono>
#include <span>
#include <string>
#include <vector>

#ifdef HOLONIGHTD_HAS_SYSTEMD
#include <systemd/sd-bus.h>
#endif

namespace holonightd {

struct SystemdCollectorOptions {
  int flapping_threshold{3};
  int flapping_window_seconds{300};
  std::vector<std::string> ignore_units;
};

struct ScheduledRestart {
  std::string unit;
  std::string cursor;
  std::chrono::system_clock::time_point timestamp;
};

class SystemdCollector {
 public:
  explicit SystemdCollector(SystemdCollectorOptions options = {});

  /// Performs collection scan over systemd via system D-Bus.
  /// Emits ObservationEvents for failed units, flapping restarts, and coredumps.
  /// Records failed checks when supplied, retaining results from independent sources.
  [[nodiscard]] std::vector<ObservationEvent> collect(std::vector<std::string>* failures = nullptr);

  /// Counts distinct scheduled restart records within the configured window.
  [[nodiscard]] std::vector<ObservationEvent> flappingEvents(std::span<const ScheduledRestart> restarts,
                                                             std::chrono::system_clock::time_point now) const;

 private:
  [[nodiscard]] bool isUnitIgnored(const std::string& unit_name) const;

#ifdef HOLONIGHTD_HAS_SYSTEMD
  void collectUnitEvents(sd_bus* bus_ptr, const std::chrono::system_clock::time_point& now,
                         std::vector<ObservationEvent>& events);
  void collectJournalEvents(const std::chrono::system_clock::time_point& now, std::vector<ObservationEvent>& events);
#endif

  SystemdCollectorOptions options_;
};

}  // namespace holonightd
