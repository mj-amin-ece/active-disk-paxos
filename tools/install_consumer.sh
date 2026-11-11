#!/usr/bin/env bash
# Install the configured build into a scratch prefix, then configure and build
# tests/install/ against it with find_package(commpass). Run the consumer, which
# proves that a program outside the tree links the library, then the plug-in
# proof when liburing is on the host. Each step's output is kept quiet and
# printed only when the step fails.
set -euo pipefail
: "${BUILD_DIR:?the configured build directory}" "${SRC_DIR:?the repository root}"
prefix=$(mktemp -d)
trap 'rm -rf "$prefix"' EXIT
quiet() {
  if ! "$@" > "$prefix/step.log" 2>&1; then
    cat "$prefix/step.log"
    return 1
  fi
}
quiet cmake --install "$BUILD_DIR" --prefix "$prefix"
quiet cmake -S "$SRC_DIR/tests/install" -B "$prefix/build" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$SRC_DIR/toolchain.cmake" -DCMAKE_PREFIX_PATH="$prefix"
quiet cmake --build "$prefix/build"
"$prefix/build/consumer"
# The plug-in proof: the io_uring example backend compiled against the installed package, when liburing is on
# the host. Otherwise the consumer alone is the proof of the install.
if [ -x "$prefix/build/plugin" ]; then
  "$prefix/build/plugin"
else
  echo "commpass plugin: not built (no liburing on this host)"
fi
