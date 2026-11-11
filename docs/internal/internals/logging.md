# Logging

!!! info "Source of truth"
    [`include/utils/logger.h`](https://github.com/swystems/commpass/blob/main/include/utils/logger.h),
    [`src/utils/logger.cpp`](https://github.com/swystems/commpass/blob/main/src/utils/logger.cpp)
    (the five coloured prefixes, formatted once).

The library ships a small singleton logger with five levels and a colour
per level. It carries the library's own lines: discovery, backend setup,
eBPF compilation, the counters at exit. A program may use it too, though
most programs already have a logger.

## Levels

```cpp
enum class LogLevel { DEBUG, INFO, WARNING, ERROR, CRITICAL };
```

The levels are in increasing order of severity. The logger drops every
message strictly below the level in force.

The process starts at `Logger::DEFAULT_LEVEL`, which is `WARNING` in every
build. A warning is the library saying it decided something on the user's
behalf, such as a backend fallback or a clamped buffer. A program's output
must not change with its build type. A program sets the level it
wants through [`Commpass::Options::log_level`](../api.md#init) or
`set_level`; `examples/ack_kernel.cpp` asks for `INFO` to see the library's
progress lines.

At `WARNING` a program sees the library's decisions and a few more lines.
Those are the clamped socket buffers of an unprivileged UDP run ("run
privileged") and the register engine's warnings. Also a foreign READ
completion on RDMA, and the cgroup restores of an isolated run.

| Level      | Default colour  | Style |
|------------|-----------------|-------|
| `DEBUG`    | gray            | bold  |
| `INFO`     | cornflower blue | plain |
| `WARNING`  | yellow          | plain |
| `ERROR`    | red             | plain |
| `CRITICAL` | red             | bold  |

## Set the level

The level can be set at `Commpass::init` time through the `Options` struct:

```cpp
auto instance = Commpass::init(
    "eth0",
    peers,
    Commpass::Options{ .log_level = LogLevel::INFO });
```

Or directly on the singleton:

```cpp
commpass::Logger::get().set_level(commpass::LogLevel::DEBUG);
```

`level()` reads the level in force. Use it, not `DEFAULT_LEVEL`, when you
lower the level for a scope and want to put it back. `DEFAULT_LEVEL` is only
where the process starts. `Commpass::init` re-applies `Options::log_level`
over it, and any code may have called `set_level` since.

```cpp
const auto previous = commpass::Logger::get().level();
commpass::Logger::get().set_level(commpass::LogLevel::WARNING);
// ...
commpass::Logger::get().set_level(previous);
```

## Emit a message

The singleton lives at `commpass::Logger::get()`. The convenience methods
mirror the level names and take fmt format strings:

```cpp
auto &log = commpass::Logger::get();
log.debug("created state of size {} bytes", size);
log.info("backend chosen: {}", backends::to_string(method));
log.warning("falling back to {} after retry", method);
log.error("eBPF verifier rejected program: {}", err);
log.critical("unrecoverable: {}", reason);
```

The output format is `[LEVEL] message`, with the level token coloured.

For a call whose level is a template argument, use `log<>`:

```cpp
log.log<LogLevel::INFO>("hello {}", name);
```

## Hex dumps

For debugging packet content there is a typed hex dump:

```cpp
log.hexdump<LogLevel::DEBUG>(buf.data(), buf.size());
```

The format is sixteen bytes per line: the offset in hex, the byte values,
and an ASCII gutter with non-printable bytes shown as `.`. The level gates it
like the regular calls.

## Threading

There is one logger per process, shared by every `Commpass` instance. The
level is an atomic: `set_level` is a release store and the checks on the hot
path are relaxed loads. Two instances' `init`s may overlap and a program may
change the level from its own thread. The last writer wins, and a line
already past its check prints at the level it saw.

The output itself is not synchronised: several threads writing at once can
interleave their lines. The routines and the timers run on the loop thread
inside [`Commpass::run`](../programming-model/lifecycle.md#run), so the
library's own lines never race each other. A program logging from its own
threads interleaves with them. For ordered output, wrap the call in a mutex
of your own, or pre-format and `fmt::print` directly. See
[Concurrency model → Logger](concurrency.md#logger).

## The counters at exit

Two lines close a run. `Commpass::run` logs the backend's counters at
`WARNING` when any is non-zero, at `DEBUG` otherwise. The counters are the
sends dropped, the send completions failed and the receive errors. Also the
peers marked unreachable, the TX wake-ups refused and the fill ring wake-ups
sent. `WARNING` is the process's default level, so a run that dropped frames
says so.

The AF_XDP socket's destructor logs the kernel's `XDP_STATISTICS` for the
socket. Those are the frames dropped, the invalid descriptors, the RX ring
found full, and the fill and TX rings found empty. The line adds the
socket's own wake-up counts and the backend's foreign and straggler counts.
The line is at `WARNING` when the
kernel dropped frames, found the fill ring empty or refused a TX wake-up, at
`DEBUG` otherwise. A straggler or a foreign frame is a normal start-up event:
it is in the text, not in the level. A frame the kernel dropped is what a
lost echo looks like from the receiver, and the examples run at `WARNING`.

## stdout is the program's; libbpf's output is the logger's

`Commpass::global_setup`, run once per process by the first `init`, leaves
stdout as the program had it. A program whose record lines are read live, or
that may be killed before exit, asks for line buffering itself with
`std::setvbuf(stdout, nullptr, _IOLBF, 0)`. Every program under `examples/`
does so as the first statement of `main`.

The same setup routes libbpf's output to the logger at `DEBUG`, each line
prefixed `libbpf: `. With the level at `DEBUG` the verifier's words are in
the log, right before the library's own typed error.

## When not to use it

- For high-volume per-packet tracing: even a `DEBUG`-level call costs the
  format pass. Gate it explicitly with `if constexpr` or a toggle of your
  own.
- Inside a kernel-side routine: there is no user-space `fmt` there. Use
  shared `State` fields for anything the kernel side needs to expose.
