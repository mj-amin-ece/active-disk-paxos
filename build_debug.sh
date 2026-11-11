#!/usr/bin/sh
# Thin wrapper around the `debug` CMake preset (see CMakePresets.json).
set -e
cmake --preset debug
cmake --build --preset debug -j "$(nproc)"
