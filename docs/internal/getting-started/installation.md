# Installation

!!! info "Source of truth"
    [`CMakeLists.txt`](https://github.com/swystems/commpass/blob/main/CMakeLists.txt)
    (the `find_package` and `pkg_check_modules` calls),
    [`toolchain.cmake`](https://github.com/swystems/commpass/blob/main/toolchain.cmake)
    (the compiler),
    [`CMakePresets.json`](https://github.com/swystems/commpass/blob/main/CMakePresets.json)
    (the generator),
    [`examples/backends/CMakeLists.txt`](https://github.com/swystems/commpass/blob/main/examples/backends/CMakeLists.txt)
    (liburing),
    [`tests/CMakeLists.txt`](https://github.com/swystems/commpass/blob/main/tests/CMakeLists.txt)
    (Google Test),
    [`ansible/commpass/prepare.yaml`](https://github.com/swystems/commpass/blob/main/ansible/commpass/prepare.yaml)
    (the play that installs the packages on a fresh node).

## Required toolchain

| Tool or library | Version | What needs it |
|---|---|---|
| `g++-13` | 13.x | `toolchain.cmake` pins `/usr/bin/g++-13`, for the C++23 features the library uses. |
| `cmake` | 3.24 or later | The minimum that `CMakeLists.txt` and `CMakePresets.json` declare. |
| `ninja` | any | The generator of every preset in `CMakePresets.json`. |
| `pkg-config` | any | The build finds libbpf, libxdp, libibverbs and libcgroup through it. |
| `clang` | with the BPF target | The build compiles the BPF programs under `src/xdp/` with it. At run time it is optional (below). |
| `libfmt` | any | Logging and the format strings of the DSL. |
| `libbpf` | any | Loading and attaching the XDP programs, and their maps. |
| `libxdp` | any | The AF_XDP sockets and their UMEM (`xdp/xsk.h`). |
| `libibverbs` | any | The RDMA backend. |
| `libcgroup` | any | CPU isolation through cgroups. See [CPU & isolation](../internals/isolation.md). |
| `liburing` | optional | The io_uring example backend, built when `pkg-config` finds the library. |
| `mold` | optional | The build links with it when it is installed, except under the `tsan` preset. |
| `doxygen` | optional | `just doxygen` renders the API reference from the headers' doc blocks. See [Browse the docs](local-docs.md#the-api-reference-from-the-headers). |
| Google Test | 1.14.0 | CMake fetches it at configure time. There is nothing to install. |

At run time `clang` compiles the program of a kernel-side routine when the routine is registered.
The object is kept in a store, and a later registration of the same program needs no compiler.
A node without `clang` runs every backend and every user-space routine.
It is refused the first kernel-side routine whose program is not in the store: `ConfigError` (`compiler-missing`).
[XDP code generation](../internals/xdp-codegen.md) describes the compiler and the store.

The formatters, the lint and the checks need more tools.
[Build & test → Lint and format](build-and-test.md#lint-and-format) says what each hook runs.

## Distro packages

=== "Ubuntu 24.04"

    ```sh
    sudo apt install g++-13 cmake ninja-build pkg-config clang gcc-multilib mold \
                     libfmt-dev libbpf-dev libxdp-dev libibverbs-dev libcgroup-dev liburing-dev
    # The hooks and the checks (optional):
    sudo apt install clang-tidy clang-format python3-clang python3-pytest just pipx
    pipx install pre-commit
    ```

    Ubuntu 24.04 is the release the provisioning play and the GitHub workflow install on.
    The play refuses an older release, which has no `g++-13` package in `main`.

=== "Arch"

    ```sh
    sudo pacman -S cmake ninja pkgconf clang mold fmt libbpf libxdp rdma-core libcgroup liburing
    # The hooks and the checks (optional):
    sudo pacman -S pre-commit just python-pytest
    ```

    `g++-13` is not in the official repositories.
    The AUR package `gcc13` installs `/usr/bin/g++-13`.
    `rdma-core` provides libibverbs, and `clang` brings the Python binding the comment check needs.

!!! warning "g++-13 path"
    [`toolchain.cmake`](https://github.com/swystems/commpass/blob/main/toolchain.cmake)
    sets the compiler to `/usr/bin/g++-13`.
    On a host that installs the compiler elsewhere, link it at that path.
    Do not commit another path without asking a maintainer: the pin is intentional.

## Kernel features

The library does not read the configuration of the kernel.
It probes at run time what each backend needs, and the registry chooses among the backends every node supports.

| Feature | What needs it | How it is checked |
|---|---|---|
| The XDP and EXT program types | The kernel-side routines and the AF_XDP backend. | `LocalSystem::is_xdp_supported` probes them through libbpf. |
| The `XSKMAP` map type | The AF_XDP backend. | `LocalSystem::is_af_xdp_supported` probes it through libbpf. |
| An RDMA device behind the interface | The RDMA backend. | `ibv_devices` lists the devices of the host. |
| The kernel UAPI headers and the libbpf headers | A kernel-side routine that `clang` compiles at run time. | `ls /usr/include/linux/bpf.h /usr/include/bpf/bpf_helpers.h` |
| `CAP_NET_ADMIN` with `CAP_BPF` or `CAP_SYS_ADMIN`, which root has | Attaching an XDP program: the kernel-side routines and the AF_XDP backend. | `capsh --print` |

A process without those capabilities runs over UDP or RDMA.
The UDP backend needs only sockets, so every node supports it.

## CPU isolation prerequisites (optional)

[CPU isolation](../internals/isolation.md) is off by default: `SystemConfiguration::isolation_level` is `NONE`, and nothing below applies.
A program turns it on with `BALANCED` or `HIGH_PERFORMANCE`, in `Options::system` or through `config_options()` before `run()`.
The process then needs root:

- It creates a cgroup under `/sys/fs/cgroup/` and narrows the cpuset of `user.slice`.
- It places the interrupt of the configured queue when the configuration names one queue.
- Under `HIGH_PERFORMANCE` it also narrows `system.slice`, `init.scope` and `machine.slice` when the host has it, and moves the NIC's other interrupt vectors off the cores.

A core reserved at boot with `isolcpus=` is left alone by default: `kernel_isolated_cores` is `IGNORE`.
`PREFER` takes such a core first for the thread of the loop, and `REQUIRE` refuses to run without one.
See [Kernel-isolated cores](../internals/isolation.md#kernel-isolated-cores).

## Test environment (optional)

[`vm/`](https://github.com/swystems/commpass/tree/main/vm) holds a Vagrant cluster of four Ubuntu 24.04 nodes.
The play that provisions it is the one that prepares a CloudLab node, so the two share one package list.
See [Test VM](test-vm.md).

## Using the installed library

The build exports a CMake package, so a program outside the tree links the library with `find_package`.

```sh
./build_release.sh
cmake --install build/release --prefix /opt/commpass   # lib/libcommpass.a
```

The prefix receives the archive under `lib/`, the headers under `include/commpass/` and the package files under `lib/cmake/commpass/`.
The `release` and `profile` presets give `libcommpass.a`.
The `debug` preset and the three sanitizer presets are Debug builds and give `libcommpassd.a`: the `d` comes from `CMAKE_DEBUG_POSTFIX`.
The whole CMake file of a consumer:

```cmake
cmake_minimum_required(VERSION 3.24)
project(my_protocol LANGUAGES CXX)
find_package(commpass CONFIG REQUIRED)        # -DCMAKE_PREFIX_PATH=/opt/commpass
add_executable(my_protocol main.cpp)
target_link_libraries(my_protocol PRIVATE commpass::commpass)
```

`commpass::commpass` carries its dependencies: `fmt::fmt` and the pkg-config targets of libbpf, libxdp, libibverbs and libcgroup.
The package config finds them again, so a consumer needs `pkg-config` too.
The target also carries the installed include directory, so `#include "commpass.h"` resolves as it does in the tree.
`tests/install/` is such a consumer, and the test `install_consumer` builds and runs it against a scratch install.
See [Build & test → The out-of-tree consumer](build-and-test.md#the-out-of-tree-consumer).

## Next

Build the library and run the smallest example: [Quick start](quick-start.md).
