# commpass

A C++23 framework for distributed-coordination algorithms over UDP, AF_XDP and RDMA.
A protocol registers its routines and timers on one class, `commpass::Commpass`.
The library chooses the backend for the cluster and can run a routine in the kernel as an XDP program.

## Quick start

```sh
./build_debug.sh               # configure and build the debug preset (./build_release.sh for -O3)
ctest --preset debug           # run the tests; the privileged ones skip without root
./build/debug/examples/cron    # the smallest example: one node, no root
cmake --install build/debug --prefix <dir>   # lib/libcommpassd.a and the package: find_package(commpass CONFIG)
```

The prerequisites and a longer walk-through are in
[`docs/internal/getting-started/`](docs/internal/getting-started/index.md).

## Documentation

The developer documentation is a MkDocs site under `docs/internal/`.
To browse it, from the repository root:

```sh
pip install -r docs/internal/requirements.txt
mkdocs serve             # http://127.0.0.1:8000/
```

The entry points:

- [`docs/internal/index.md`](docs/internal/index.md): the overview and where to start.
- [`docs/internal/api.md`](docs/internal/api.md): the reference of the `Commpass` class.
- [`docs/internal/examples.md`](docs/internal/examples.md): every example with its command line.
- [`AGENTS.md`](AGENTS.md): the operating guide for coding agents, with the map from each topic to its page.
