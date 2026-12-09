#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
task build:release
stage=$(mktemp -d "$PWD/build/stage.XXXXXX")
DESTDIR="$stage" cmake --install build/release
python3 scripts/ci/check_install.py "$stage" /usr

local_prefix="$HOME/.local"
cmake --preset release -B build/release-local -DCMAKE_INSTALL_PREFIX="$local_prefix"
cmake --build build/release-local
local_stage=$(mktemp -d "$PWD/build/stage-local.XXXXXX")
DESTDIR="$local_stage" cmake --install build/release-local
python3 scripts/ci/check_install.py "$local_stage" "$local_prefix" --local
