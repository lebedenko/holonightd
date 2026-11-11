// SPDX-License-Identifier: GPL-3.0-or-later
#include "holonightd/Trash.h"

#include <iostream>

int main() {
  namespace trash = holonightd::trash;
  const auto path = trash::policyPath();
  std::error_code error;
  if (path.empty() || (!std::filesystem::exists(path, error) && !error)) {
    return 0;
  }
  const auto policy = trash::readPolicy(path);
  if (!policy) {
    std::cerr << "Trash cleanup skipped: " << policy.error() << '\n';
    return 0;
  }
  for (const auto& problem : trash::expire(*policy, std::chrono::system_clock::now())) {
    std::cerr << problem << '\n';
  }
}
