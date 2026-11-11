#!/usr/bin/sh
# Thin wrapper around the `release` CMake preset (see CMakePresets.json).
set -e
cmake --preset release
cmake --build --preset release -j "$(nproc)"
