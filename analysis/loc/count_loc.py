#!/usr/bin/env python3
"""Lines of code behind the paper's implementation-effort table (RQ3).

Every number the paper quotes is the sum of one bucket of one system. Every
item of a bucket is a file, or a named part of a file, with its path and a
note. A reader can so add a bucket back or leave one out and see what moves.
Counted with cloc (code lines: no blanks, no comments).

Buckets, the same on both sides:

- protocol: the protocol's own source, what the paper's table quotes.
- offload: Electrode's eBPF handler, its kernel-side normal case. It is quoted
  together with the protocol since the measured build needs it.
- library: the transport and support code above the platform libraries that
  the binary needs, which is what commpass absorbs on our side. The platform
  libraries are verbs, libbpf/libxdp, libevent, protobuf, memcached and the
  kernel. For the two probes this code sits inside the program and is quoted
  with it.
- harness: benchmark scaffolding (argument parsing, result files, statistics,
  drivers). Never quoted, listed so it can be checked.
- apart: what the original implements and the measured configuration never
  executes. Electrode's view change is such code, and so is the rest of
  uKharon's membership service. Never quoted.
- unused: code the binary links or ships that the measured path never reaches
  (SWARM's key index, Electrode's hash library).

What is taken from Electrode:

- vr/replica.cc as compiled for the measured build: -DTC_BROADCAST,
  -DFAST_QUORUM_PRUNE and -DFAST_REPLY on, FAST_BATCH and PARANOID off.
  Its normal-case methods, its glue to the eBPF handler and the file-level
  code are `protocol`. View change, state transfer and recovery are `apart`.
- vr/client.{cc,h}, vr/replica.h and the message schema vr-proto.proto are
  `protocol`.
- The handler is `offload`.
- Everything the two binaries include from lib/ and common/ is `library`,
  except latency statistics (`harness`). That code is the Speculative Paxos
  transport, configuration, message framing, and the replica and client base
  classes with log and quorum set.

What is taken for the uFD probe. It is the FiDe repository's two-sided RDMA
re-implementation of uKharon's ring detector, which produced the reference
curve:

- rdma/ud_pingpong.c is `protocol`.
- The functions of its helpers (rdma/src, common/net.c) it calls and the
  headers it includes are `library`.
- Argument parsing and result persistence are `harness`.

What is taken for the FiDe probe, the same repository's XDP-timestamped probe:

- xdp/pp_pure.c and the eBPF program xdp/pingpong_pure.c are `protocol`.
- The net.c functions it calls, the XDP loader and the headers are `library`.

What is taken from uKharon, which is not in the paper's table (the uFD probe
produced the curve):

- Its own detector is `protocol`: hb-counter, hb-poller and the modules they
  cannot run without.
- The dory RDMA library it reaches is `library`.
- The rest of the membership service is `apart`.

What is taken from SWARM-ABD:

- The register logic is `protocol`: oops_*, *_maxreg, tspointers, layout. The
  in-place build is a flag in the same files.
- The dory modules it reaches through its includes are `library`.
- main.{cpp,hpp} are `harness`.
- The RACE key index is `unused`.

What is taken from commpass:

- analysis/loc/programs/<name>/ holds pruned copies of the measured examples,
  one per figure line: `protocol`.
- fd_harness.h, vr_harness.h and the ABD driver are `harness`.
- The copies are frozen at the tag paper-2026-09, not built and not counted
  again. At the tag they lived in the examples' clean/ directory, the path
  loc.txt shows.

The framework itself (the paper's table of what commpass is made of) is a
second grid. Every .h/.cpp of include/ and src/ is in exactly one cell of
action category by backend. The categories are generic, communication, time,
routines and registers; the backends are shared, UDP, AF_XDP and RDMA. The
RDMA backend's two files that serve both planes are split by method. The
kernel-side actions with their code generation, which the paper does not
present, are listed apart.

Usage: `python3 analysis/loc/count_loc.py > analysis/loc/loc.txt`.
"""

import dataclasses
import os
import pathlib
import re
import subprocess

REPO = pathlib.Path(__file__).resolve().parents[2]
U = pathlib.Path(
    os.environ.get("LOC_ORIGINALS", pathlib.Path.home() / "projects/usi")
)  # the compared systems, side by side
E, D, K, S = U / "Electrode", U / "det-bypass", U / "ukharon", U / "swarm-kv"
C = REPO / "analysis/loc/programs"  # the frozen copies (README.md there); the examples' clean/ at the tag

BUCKETS = ("protocol", "offload", "library", "harness", "apart", "unused")


@dataclasses.dataclass
class Item:
    system: str
    bucket: str
    path: str  # relative to the system's repository; a bracketed suffix names a part of a file
    lines: int
    note: str = ""


ITEMS: list[Item] = []


def add(system: str, bucket: str, path: "str | pathlib.Path", lines: int, note: str = "") -> None:
    assert bucket in BUCKETS, bucket
    ITEMS.append(Item(system, bucket, str(path), int(lines), note))


# ---------------------------------------------------------------- counting helpers
def cloc_by_file(paths):
    """{path: code lines} for every file in `paths`, one cloc call."""
    paths = [pathlib.Path(p) for p in paths]
    if not paths:
        return {}
    out = subprocess.run(
        ["cloc", "--quiet", "--csv", "--by-file", *map(str, paths)], capture_output=True, text=True, check=False
    ).stdout
    counts = {}
    for line in out.splitlines():
        f = line.split(",")
        if len(f) >= 5 and f[0] and f[0] != "language" and f[1] != "SUM":
            counts[pathlib.Path(f[1]).resolve()] = int(f[4])
    for p in paths:  # a file cloc did not report is a path mix-up, not an empty file
        assert p.resolve() in counts or p.stat().st_size == 0, f"cloc reported nothing for {p}"
    return {p: counts.get(p.resolve(), 0) for p in paths}


def cloc(*paths):
    return sum(cloc_by_file(paths).values())


def code_lines(lines):
    """Code lines of a C/C++ snippet: not blank, not a pure comment line."""
    n, in_block = 0, False
    for source_line in lines:
        s = source_line.strip()
        if in_block:
            if "*/" in s:
                in_block = False
                s = s.split("*/", 1)[1].strip()
            else:
                continue
        if s.startswith("/*"):
            if "*/" not in s:
                in_block = True
                continue
            s = s.split("*/", 1)[1].strip()
        if not s or s.startswith("//"):
            continue
        n += 1
    return n


def c_functions(path):
    """{name: code_lines} for every top-level function definition of a C/C++ file
    (a line at column 0 that ends in '{' or is followed by one, brace-matched)."""
    src = pathlib.Path(path).read_text().split("\n")
    funcs, i = {}, 0
    head = re.compile(r"^[A-Za-z_][\w\s\*&:<>,~]*?\b([A-Za-z_]\w*)\s*\([^;]*$")
    while i < len(src):
        m = head.match(src[i])
        # a preprocessor line is not a head; an initializer (`type x[] = {`) neither; `struct x *f(...)` is
        if m and not src[i].startswith("#") and "=" not in src[i].split("(")[0]:
            name, start, depth, j, opened = m.group(1), i, 0, i, False
            while j < len(src):
                depth += src[j].count("{") - src[j].count("}")
                if "{" in src[j]:
                    opened = True
                if opened and depth == 0:
                    break
                if not opened and src[j].rstrip().endswith(";"):
                    break
                j += 1
            if opened:
                funcs[name] = code_lines(src[start : j + 1])
                i = j + 1
                continue
        i += 1
    return funcs


def called_helpers(program, include_dirs, helpers):
    """{helper file: {function: lines}} for the functions of `helpers` the program references.

    They come from the compiler when it can compile the program here: the
    undefined symbols of its object are exactly what it needs from other
    translation units. Otherwise they come from a name search outside
    preprocessor lines.
    """
    obj = pathlib.Path("/tmp") / (pathlib.Path(program).name + ".o")
    r = subprocess.run(
        ["gcc", "-c", "-std=gnu11", "-w", *[f"-I{d}" for d in include_dirs], "-o", str(obj), str(program)],
        capture_output=True,
        text=True,
        check=False,
    )
    if r.returncode == 0:
        undefined = {
            source_line.split()[-1]
            for source_line in subprocess.run(
                ["nm", "-u", str(obj)], capture_output=True, text=True, check=False
            ).stdout.splitlines()
            if source_line.strip()
        }
        how, uses = "from the compiler", lambda name: name in undefined
    else:
        text = "\n".join(
            source_line
            for source_line in pathlib.Path(program).read_text().split("\n")
            if not source_line.lstrip().startswith("#")
        )
        how, uses = (
            "by name search, gcc could not compile the probe here",
            lambda name: re.search(rf"\b{re.escape(name)}\s*\(", text) is not None,
        )
    return {h: {n: c for n, c in c_functions(h).items() if uses(n)} for h in helpers}, how


def compiled(path, defined, off):
    """The source as the C preprocessor keeps it for the measured build.

    A small unifdef over #ifdef/#ifndef/#if defined(...)/#else/#endif of the
    given macros: `defined` on, `off` off, anything else left as written.
    Returns a temporary copy so cloc and c_functions see only compiled lines.
    """

    def cond(expr):
        expr = expr.strip()
        if expr in off:
            return False
        e = re.sub(r"defined\s*\(?\s*(\w+)\s*\)?", lambda m: str(m.group(1) in defined), expr)
        return bool(eval(e.replace("||", " or ").replace("&&", " and ").replace("!", " not ")))

    out, stack = [], []  # (a branch taken so far, currently active)
    for source_line in pathlib.Path(path).read_text().split("\n"):
        s = source_line.strip()
        if s.startswith("#ifdef"):
            c = s.split()[1] in defined
            stack.append((c, c))
        elif s.startswith("#ifndef"):
            c = s.split()[1] not in defined
            stack.append((c, c))
        elif s.startswith("#if "):
            c = cond(s[4:])
            stack.append((c, c))
        elif s.startswith("#else"):
            taken, _ = stack.pop()
            stack.append((True, not taken))
        elif s.startswith("#endif"):
            stack.pop()
        elif all(active for _, active in stack):
            out.append(source_line)
    tmp = pathlib.Path("/tmp") / f"loc_{pathlib.Path(path).name}"
    tmp.write_text("\n".join(out))
    return tmp


def git_head(path):
    r = subprocess.run(
        ["git", "-C", str(path), "rev-parse", "--short", "HEAD"], capture_output=True, text=True, check=False
    )
    return r.stdout.strip() if r.returncode == 0 else "not a git checkout"


def rel(path, root):
    return str(pathlib.Path(path).resolve().relative_to(pathlib.Path(root).resolve()))


# ---------------------------------------------------------------- Electrode
current = "Electrode"
ELECTRODE_ON = {"TC_BROADCAST", "FAST_QUORUM_PRUNE", "FAST_REPLY", "__cplusplus"}  # ansible/electrode/build.yaml
ELECTRODE_OFF = {"FAST_BATCH", "PARANOID"}
replica_cc = compiled(E / "vr/replica.cc", ELECTRODE_ON, ELECTRODE_OFF)
methods = c_functions(replica_cc)
NORMAL = {
    "VRReplica",
    "~VRReplica",
    "AmLeader",
    "CommitUpTo",
    "SendPrepareOKs",
    "EnterView",
    "SendNullCommit",
    "UpdateClientTable",
    "ResendPrepare",
    "CloseBatch",
    "ReceiveMessage",
    "HandleRequest",
    "HandleUnloggedRequest",
    "HandlePrepare",
    "HandlePrepareOK",
    "HandleCommit",
    "GenerateNonce",
}
VIEW = {
    "StartViewChange",
    "HandleStartViewChange",
    "HandleDoViewChange",
    "HandleStartView",
    "RequestStateTransfer",
    "HandleRequestStateTransfer",
    "HandleStateTransfer",
    "HandleRecovery",
    "HandleRecoveryResponse",
    "SendRecoveryMessages",
}
GLUE = {
    "ModifyKernelState",
    "HandlePrepare_Kernel",
    "request_polling",
    "prepare_polling",
}  # the replica's side of the eBPF handler


def pick(names):
    return {n: c for n, c in methods.items() if n in names or n.split("::")[-1] in names}


def listing(d):
    return ", ".join(f"{n} {c}" for n, c in d.items())


replica_all = cloc(replica_cc)
outside = replica_all - sum(methods.values())
unlisted = {n: c for n, c in methods.items() if n not in NORMAL | VIEW | GLUE}
assert not unlisted, f"replica.cc methods not assigned to a set: {unlisted}"
add(
    current,
    "protocol",
    "vr/replica.cc [normal-case methods, as compiled]",
    sum(pick(NORMAL).values()),
    listing(pick(NORMAL)),
)
add(
    current,
    "protocol",
    "vr/replica.cc [glue to the eBPF handler]",
    sum(pick(GLUE).values()),
    listing(pick(GLUE)) + "; request_polling is FAST_BATCH-only and compiles out",
)
add(current, "protocol", "vr/replica.cc [includes, statics, helpers outside methods]", outside)
add(
    current,
    "apart",
    "vr/replica.cc [view change, state transfer, recovery]",
    sum(pick(VIEW).values()),
    listing(pick(VIEW)),
)
for p, n in cloc_by_file([E / "vr/client.cc", E / "vr/client.h", E / "vr/replica.h", E / "vr/vr-proto.proto"]).items():
    add(current, "protocol", rel(p, E), n, "message schema (protobuf)" if p.suffix == ".proto" else "")
fast_kern = compiled(E / "xdp-handler/fast_kern.c", ELECTRODE_ON, ELECTRODE_OFF)
add(
    current,
    "offload",
    "xdp-handler/fast_kern.c [as compiled]",
    cloc(fast_kern),
    "the eBPF programs: request, prepare, prepare-ok handling, fast reply, quorum pruning, tc broadcast",
)
for p, n in cloc_by_file([E / "xdp-handler/fast_user.c", E / "xdp-handler/fast_common.h"]).items():
    add(
        current,
        "offload",
        rel(p, E),
        n,
        "loads the programs, fills the maps" if p.name == "fast_user.c" else "shared constants and structs",
    )

# everything the replica and client binaries include from lib/ and common/
ELECTRODE_LIB_NOTES = [
    ("transport", "the transport interface and its UDP implementation, inherited from Speculative Paxos"),
    ("configuration", "cluster configuration file parsing"),
    ("message", "protobuf message framing and serialization"),
    ("latency", "benchmark latency statistics"),
    ("common/replica", "replica base class"),
    ("common/client", "client base class"),
    ("common/log", "the replication log"),
    ("common/quorumset", "quorum counting"),
    ("common/request", "request/reply schema (protobuf)"),
    ("assert", "assertions"),
    ("viewstamp", "viewstamp type"),
    ("timeval", "time helpers"),
    ("hash", "hash function declarations"),
]


def electrode_resolve(inc, from_file):
    """An `#include "x"` of Electrode resolves against the repository root (-I.) or the including file's directory."""
    for cand in (E / inc, (E / from_file).parent / inc):
        if cand.exists():
            return rel(cand, E)
    return None


seen, todo, pulled = set(), ["vr/replica.cc", "vr/client.cc", "vr/replica.h", "vr/client.h"], set()
while todo:
    f = todo.pop()
    if f in seen:
        continue
    seen.add(f)
    if f.startswith(("lib/", "common/")):
        pulled.add(f)
    for inc in re.findall(r'#include "([^"]+)"', (E / f).read_text()):
        if inc.endswith(".pb.h"):  # generated from a schema: count the schema instead
            proto = electrode_resolve(inc.replace(".pb.h", ".proto"), f)
            if proto and proto.startswith("common/"):
                pulled.add(proto)
            continue
        r = electrode_resolve(inc, f)
        if r is None:
            continue
        todo.append(r)
        if r.endswith(".h") and (E / (r[:-2] + ".cc")).exists():
            todo.append(r[:-2] + ".cc")
for p, n in sorted(cloc_by_file([E / f for f in sorted(pulled)]).items()):
    f = rel(p, E)
    note = next((d for k, d in ELECTRODE_LIB_NOTES if k in f), "")
    # the log and the quorum set are protocol, not framework: commpass provides
    # neither, and VR-C writes both itself (its log vector and its per-op vote mask)
    if f.startswith(("common/log", "common/quorumset")):
        add(current, "protocol", f, n, note + "; commpass has no equivalent, VR-C writes its own")
    else:
        add(current, "harness" if "latency" in f else "library", f, n, note)
add(
    current,
    "harness",
    "lib/latency-format.proto",
    cloc(E / "lib/latency-format.proto"),
    "schema of the latency statistics",
)
for p, n in cloc_by_file(
    [E / f for f in ("bench/replica.cc", "bench/client.cc", "bench/benchmark.cc", "bench/benchmark.h")]
).items():
    add(current, "harness", rel(p, E), n, "the measured binaries' main(): argument parsing and the load generator")
add(
    current,
    "unused",
    "lib/lookup3.cc",
    cloc(E / "lib/lookup3.cc"),
    "the hash functions lib/hash.h declares: linked through LIB-message, never called by any counted file",
)


# ---------------------------------------------------------------- the FiDe repository: the two probes
def probe(name, prog, include_dir, helpers, headers, harness, protocol_note):
    """A probe of the FiDe repository: the program is `protocol`.

    Of each helper file only the functions the program references count, as
    `library`, and the rest of common/utils.c as `harness`. The headers it
    includes are `library`.
    """
    add(name, "protocol", rel(prog, D), cloc(prog), protocol_note + "; functions: " + listing(c_functions(prog)))
    used, how = called_helpers(prog, [include_dir, D], helpers)
    for h in helpers:
        n = sum(used[h].values())
        if n:
            add(name, "library", rel(h, D) + " [functions called]", n, ", ".join(used[h]) + f" ({how})")
        if h.name == "utils.c":
            add(name, "harness", rel(h, D) + " [functions not called]", cloc(h) - n)
    for p, n in cloc_by_file(headers).items():
        add(name, "library", rel(p, D), n, "header")
    for p, n in cloc_by_file(harness).items():
        add(
            name,
            "harness",
            rel(p, D),
            n,
            "argument parsing"
            if "args" in p.name
            else "result persistence"
            if "persistence" in p.name
            else "utility declarations",
        )


FIDE_HARNESS = [D / "common/persistence.c", D / "common/persistence.h", D / "common/utils.h"]
probe(
    "uFD probe",
    D / "rdma/ud_pingpong.c",
    D / "rdma",
    helpers=[D / "rdma/src/ib_net.c", D / "rdma/src/pingpong.c", D / "common/net.c", D / "common/utils.c"],
    headers=[
        D / "rdma/src/ib_net.h",
        D / "rdma/src/pingpong.h",
        D / "common/common.h",
        D / "common/net.h",
        D / "common/bitset.h",
    ],
    harness=[D / "rdma/src/args.c", D / "rdma/src/args.h", *FIDE_HARNESS],
    protocol_note="verbs plumbing and the ring logic in one file",
)
probe(
    "FiDe probe",
    D / "xdp/pp_pure.c",
    D / "xdp",
    helpers=[D / "xdp/src/xdp-loading.c", D / "common/net.c", D / "common/utils.c"],
    headers=[D / "xdp/src/xdp-loading.h", D / "common/common.h", D / "common/net.h"],
    harness=[D / "xdp/src/args.c", D / "xdp/src/args.h", *FIDE_HARNESS],
    protocol_note="the user-space side",
)
add(
    "FiDe probe",
    "protocol",
    "xdp/pingpong_pure.c",
    cloc(D / "xdp/pingpong_pure.c"),
    "the XDP timestamping program (eBPF C)",
)


# ---------------------------------------------------------------- dory (the RDMA library behind uKharon and SWARM)
def dory_closure(root, seeds, own_prefix):
    """The dory files reachable from `seeds` through <dory/module/path> and relative includes.

    Each library header comes with its .cpp. Files under `own_prefix` (the
    system's own sources) and third-party or test code are excluded. A header
    of the system itself is followed, since the seeds include it, but NOT its
    .cpp. That file is the driver or harness of the system, counted in its own
    bucket, and its includes are not the seeds'.
    """
    own = pathlib.Path(own_prefix).resolve()
    seen, todo, files = set(), [pathlib.Path(s) for s in seeds], set()
    while todo:
        p = todo.pop()
        key = str(p.resolve())
        if key in seen or not p.exists():
            continue
        seen.add(key)
        if not any(p.resolve() == pathlib.Path(s).resolve() for s in seeds):
            files.add(p.resolve())
        txt = p.read_text()
        for inc in re.findall(r"#include <(dory/[^>]+)>", txt):
            parts = inc.split("/", 2)
            if len(parts) == 3:
                todo.append(root / parts[1] / "src" / parts[2])
        for inc in re.findall(r'#include "([^"]+)"', txt):
            todo.append((p.parent / inc).resolve())
        if p.suffix == ".hpp" and p.with_suffix(".cpp").exists() and not str(p.resolve()).startswith(str(own)):
            todo.append(p.with_suffix(".cpp"))
    return sorted(
        f for f in files if "third-party" not in str(f) and "/test/" not in str(f) and not str(f).startswith(str(own))
    )


DORY_NOTES = {
    "conn": "RC/UD connections and queue-pair exchange",
    "ctrl": "device and protection-domain control",
    "memory": "pinned memory",
    "memstore": "address exchange through memcached",
    "shared": "logging, pinning, helpers",
    "special": "process setup",
    "extern": "external library wrappers",
    "rpc": "RPC",
}

# ---------------------------------------------------------------- uKharon's own detector (not in the paper's table)
current = "uKharon (own detector)"
KM = K / "membership/src/internal"
ukh_protocol = [
    KM / "controller/hb-counter/counter.hpp",
    KM / "controller/hb-counter/controller.hpp",
    KM / "controller/hb-poller/poller.hpp",
    KM / "controller/hb-poller/controller.hpp",
    KM / "controller/failure-broadcaster.hpp",
    KM / "rpc/unilateral-connection.hpp",
    KM / "rpc/unilateral-connector.hpp",
    KM / "controller/config.hpp",
    K / "membership/src/default-config.hpp",
]  # every seed includes it; it is where the detector's timings live
for p, n in cloc_by_file(ukh_protocol).items():
    add(
        current,
        "protocol",
        rel(p, K),
        n,
        "the detector" if "hb-" in str(p) else "module the detector cannot run without",
    )
for p, n in cloc_by_file(dory_closure(K, ukh_protocol, K / "membership")).items():
    add(current, "library", rel(p, K), n, DORY_NOTES.get(rel(p, K).split("/")[0], ""))
ukh_rest = [
    f
    for f in (K / "membership/src").rglob("*")
    if f.suffix in (".hpp", ".cpp")
    and "hb-counter" not in str(f)
    and "hb-poller" not in str(f)
    and "benchmark" not in str(f)
    and f not in ukh_protocol
]
add(
    current,
    "apart",
    "membership/src [rest of the membership service]",
    cloc(*ukh_rest),
    "membership, leases, consensus glue",
)

# ---------------------------------------------------------------- SWARM-ABD
current = "SWARM-ABD"
SR = S / "swarm-kv/src"
swarm_protocol = [
    SR / f
    for f in (
        "oops_client.hpp",
        "oops_data_future.hpp",
        "oops_future.hpp",
        "oops_state.hpp",
        "relaxed_maxreg.hpp",
        "unreliable_maxreg.hpp",
        "tspointers.hpp",
        "layout.hpp",
        "base.hpp",
        "lru-cache.hpp",
    )
]
for p, n in cloc_by_file(swarm_protocol).items():
    add(
        current,
        "protocol",
        rel(p, S),
        n,
        "the pointer cache the register state keeps"
        if p.name == "lru-cache.hpp"
        else "shared types"
        if p.name == "base.hpp"
        else "register logic; the in-place build is a flag in the same files",
    )
add(
    current,
    "harness",
    "swarm-kv/src/latency.hpp",
    cloc(SR / "latency.hpp"),
    "latency measurement, instrumented into the register logic",
)
for p, n in cloc_by_file(dory_closure(S, swarm_protocol, SR)).items():
    add(current, "library", rel(p, S), n, DORY_NOTES.get(rel(p, S).split("/")[0], ""))
for p, n in cloc_by_file([SR / "main.cpp", SR / "main.hpp"]).items():
    add(current, "harness", rel(p, S), n, "driver: argument parsing, the YCSB loop, device and connection setup")
for p, n in cloc_by_file(sorted((SR / "race").glob("*.hpp"))).items():
    add(
        current,
        "unused",
        rel(p, S),
        n,
        "RACE key index: locates keys, not on the measured single-key path (address cached after the first access)",
    )

# ---------------------------------------------------------------- commpass (the clean copies)
for sysname, prog, harness in [
    ("VR-C", "vr/c_vr.cpp", "vr_harness.h"),
    ("uFD-C (two-sided)", "ufd_two_sided/c_ufd_two_sided.cpp", "fd_harness.h"),
    ("uFD-C (one-sided read)", "ufd_onesided_read/c_ufd_onesided_read.cpp", "fd_harness.h"),
    ("FiDe-C (one-sided write)", "fide_onesided_write/c_fide_onesided_write.cpp", "fd_harness.h"),
    ("FiDe-C (multicast)", "fide_multicast/c_fide_multicast.cpp", "fd_harness.h"),
    ("ABD-C", "abd/c_abd.h", "abd/c_abd.cpp"),
]:
    add(
        sysname,
        "protocol",
        "analysis/loc/programs/" + prog,
        cloc(C / prog),
        "frozen at the tag paper-2026-09, not built"
        if prog.endswith(".cpp")
        else "the protocol; frozen at the tag, not built",
    )
    add(
        sysname,
        "harness",
        "analysis/loc/programs/" + harness,
        cloc(C / harness),
        "driver" if harness.endswith(".cpp") else "shared benchmark scaffolding",
    )


# ---------------------------------------------------------------- the commpass framework, by action category and backend

# The paper's framework table: what commpass itself is made of. It is split the
# way section 3 splits the actions (generic, communication, time, routines,
# registers) and by backend (shared, UDP, AF_XDP, RDMA). Every .h/.cpp file of
# include/ and src/ falls in exactly one cell. The kernel-side actions and their
# code generation, which the paper does not present, are listed apart.
FW_CATS = ("generic", "communication", "time", "routines", "registers", "kernel-side")
FW_BACKENDS = ("shared", "UDP", "AF_XDP", "RDMA")
FW: list[tuple[str, str, str, int, str]] = []  # (category, backend, path, lines, note)


def fw(cat, backend, path, lines, note=""):
    assert cat in FW_CATS and backend in FW_BACKENDS, (cat, backend)
    FW.append((cat, backend, str(path), int(lines), note))


LIB_FILES = sorted(
    p for d in ("include", "src") for p in (REPO / d).rglob("*") if p.suffix in (".h", ".cpp") and p.is_file()
)
fw_taken = set()


def take(pred):
    """The library files whose repository-relative path satisfies `pred`, each file taken once."""
    out = []
    for p in LIB_FILES:
        if p not in fw_taken and pred(rel(p, REPO)):
            fw_taken.add(p)
            out.append(p)
    return out


def rdma_split(path, one_sided=re.compile(r"one_sided|atomic|passive|word")):
    """Lines of the RDMA backend file that belong to the one-sided plane (its
    methods named by `one_sided`), and the rest (the other methods plus the
    file-level code: includes, members, statics)."""
    src = pathlib.Path(path).read_text().split("\n")
    heads = [
        (i, m.group(1))
        for i, source_line in enumerate(src)
        for m in [
            re.match(r"^\S.*\bBackend::(\w+)\(", source_line)
            or re.match(
                r"^\s*(?:\[\[nodiscard\]\]\s*)?(?:virtual\s+)?(?:static\s+)?[\w:<>]+\s+\**(\w+)\(.*\)\s*(?:const)?\s*(?:override|final)?\s*[{;]?\s*$",
                source_line,
            )
        ]
        if m
    ]
    per = {}
    for k, (i, name) in enumerate(heads):
        end = heads[k + 1][0] if k + 1 < len(heads) else len(src)
        per[name] = per.get(name, 0) + code_lines(src[i:end])
    reg = {n: c for n, c in per.items() if one_sided.search(n)}
    return sum(reg.values()), cloc(path) - sum(reg.values()), reg


RB = "backends/rdma/"
# The tree's layout: the backends under backends/, the register engine under runtime/registers/, the actions
# under runtime/actions/, the timers under runtime/async/, beside the loop, the system configuration and the
# queue rule. The grid has the same five categories and four backends as the paper's table, every file of
# include/ and src/ in one cell.
for p in take(
    lambda r: r.endswith(
        (RB + "read_channel.h", RB + "read_channel.cpp", RB + "context/landing_ring.h", RB + "atomic_order.h")
    )
):
    fw(
        "registers",
        "RDMA",
        rel(p, REPO),
        cloc(p),
        "the one-sided plane: READ channel, the slot ring of in-flight atomics, the atomics' ordering",
    )
for p in take(lambda r: r.endswith((RB + "backend.h", RB + "backend.cpp"))):
    reg, rest, names = rdma_split(p)
    fw(
        "registers",
        "RDMA",
        rel(p, REPO) + " [one-sided plane methods]",
        reg,
        ", ".join(f"{n} {c}" for n, c in names.items()),
    )
    fw(
        "communication",
        "RDMA",
        rel(p, REPO) + " [the rest]",
        rest,
        "two-sided send/receive, multicast, completion polling, file-level code",
    )
for p in take(lambda r: RB in r):
    fw(
        "communication",
        "RDMA",
        rel(p, REPO),
        cloc(p),
        "queue pairs, contexts, completion queues, hardware multicast, the multicast decision",
    )
for p in take(lambda r: "backends/udp/" in r):
    fw("communication", "UDP", rel(p, REPO), cloc(p), "the socket, the multicast group, the queue rule")
for p in take(lambda r: "backends/afxdp/" in r):
    fw(
        "communication",
        "AF_XDP",
        rel(p, REPO),
        cloc(p),
        "socket, UMEM, rings, own Ethernet/IP/UDP headers, the steering rule",
    )
for p in take(
    lambda r: r.endswith(
        (
            "xdp/programs/dispatcher.h",
            "xdp/programs/dispatcher.cpp",
            "xdp/programs/subprogs/socket_redirect.h",
            "xdp/programs/subprogs/socket_redirect.cpp",
        )
    )
):
    fw(
        "communication",
        "AF_XDP",
        rel(p, REPO),
        cloc(p),
        "the eBPF redirect program the socket installs at the driver hook",
    )
for p in take(lambda r: "/runtime/async/" in r):
    fw(
        "time",
        "shared",
        rel(p, REPO),
        cloc(p),
        "cron, timeout, the policies, the timer handles and the wheel the loop runs",
    )
for p in take(lambda r: r.endswith(("runtime/actions/ack.h", "runtime/actions/quorum.h"))):
    fw("routines", "shared", rel(p, REPO), cloc(p), "built on receive: an extra send, the keyed rounds table")
for p in take(lambda r: "/runtime/registers/" in r or r.endswith("backends/one_sided.h")):
    fw(
        "registers",
        "shared",
        rel(p, REPO),
        cloc(p),
        "the register engine over any backend's messages: reply cache, batches, await; the one-sided plane's interface",
    )
COMM_SHARED = (
    "include/net/",
    "src/net/",
    "backends/backend.h",
    "backends/registry.h",
    "src/backends/registry.cpp",
    "backends/multicast_by_port.h",
    "backends/payload_limit.h",
    "backends/port_rule.h",
    "runtime/actions/receive.h",
    "runtime/actions/routine.h",
    "runtime/actions/routine_table.h",
    "meta/lambda.h",
    "meta/payload_tag.h",
    "meta/receive_action.h",
)
for p in take(lambda r: any(k in r for k in COMM_SHARED)):
    fw(
        "communication",
        "shared",
        rel(p, REPO),
        cloc(p),
        "frame, packet and socket types, headers, addresses, the frame filter, the Backend interface and registry, the receive routine and the routine table",
    )
for p in take(
    lambda r: (
        ("/xdp/" in r and "xdp/attach_mode." not in r)
        or r.endswith(("meta/condition.h", "meta/expression.h", "meta/update.h"))
    )
):
    fw(
        "kernel-side",
        "shared",
        rel(p, REPO),
        cloc(p),
        "pure (eBPF) actions and their code generation; the condition/update DSL they compile; the quorum handle",
    )
for p in take(lambda r: True):
    fw(
        "generic",
        "shared",
        rel(p, REPO),
        cloc(p),
        "the Commpass class, the loop, options, the system configuration, logging, cluster and discovery, roles, core placement and isolation, NIC probing and the queue interrupt, buffers, serialization, state",
    )
assert fw_taken == set(LIB_FILES), sorted(rel(p, REPO) for p in set(LIB_FILES) - fw_taken)
assert sum(n for _, _, _, n, _ in FW) == cloc(*LIB_FILES), "the cells do not add up to the library"


def fw_total(cat=None, backend=None):
    return sum(n for c, b, _, n, _ in FW if (cat is None or c == cat) and (backend is None or b == backend))


# ---------------------------------------------------------------- report
def total(system, *buckets):
    return sum(i.lines for i in ITEMS if i.system == system and i.bucket in buckets)


print(
    "# Lines of code behind the paper's table (cloc code lines) -- analysis/loc/count_loc.py, see its docstring for the rule"
)
print()
cloc_version = subprocess.run(["cloc", "--version"], capture_output=True, text=True, check=False).stdout.strip()
print(
    f"commpass {git_head(REPO)}; Electrode {git_head(E)}; det-bypass {git_head(D)}; ukharon {git_head(K)}; swarm-kv {git_head(S)}; cloc {cloc_version}"
)
print()
print("## The paper's table: protocol (with Electrode's offload) as quoted, and with the library the binary carries")
print()
print("| figure | original | protocol | + library | commpass | protocol | ratio | ratio + library |")
print("|---|---|---|---|---|---|---|---|")
PAIRS = [
    ("Fig. 3", "Electrode", "VR-C", "VR-C"),
    ("Fig. 4", "uFD probe", "uFD-C (two-sided)", "uFD-C (RDMA)"),
    ("Fig. 5", "FiDe probe", "FiDe-C (one-sided write)", "FiDe-C (RDMA)"),
    ("Fig. 5", "FiDe probe", "FiDe-C (multicast)", "FiDe-C (RDMA multicast)"),
    ("Figs. 7-8", "SWARM-ABD", "ABD-C", "ABD-C"),
]
for fig, o, c, cname in PAIRS:
    op, ol, cl = total(o, "protocol", "offload"), total(o, "protocol", "offload", "library"), total(c, "protocol")
    print(f"| {fig} | {o} | {op} | {ol} | {cname} | {cl} | {op / cl:.1f}x | {ol / cl:.1f}x |")
print()
print("Other pairings, for the record:")
print()
print("| original | protocol | + library | commpass | protocol | ratio | ratio + library |")
print("|---|---|---|---|---|---|---|")
for o, c in [
    ("uFD probe", "uFD-C (one-sided read)"),
    ("uKharon (own detector)", "uFD-C (two-sided)"),
    ("uKharon (own detector)", "uFD-C (one-sided read)"),
]:
    op, ol, cl = total(o, "protocol", "offload"), total(o, "protocol", "offload", "library"), total(c, "protocol")
    print(f"| {o} | {op} | {ol} | {c} | {cl} | {op / cl:.1f}x | {ol / cl:.1f}x |")
transport_only = sum(
    i.lines for i in ITEMS if i.system == "Electrode" and i.bucket == "library" and "transport" in i.path
)
electrode_t = total("Electrode", "protocol", "offload") + transport_only
print()
print(
    "The paper's table is the `+ library` column (each system with the framework it builds on: SpecPaxos for Electrode, dory for SWARM-ABD; "
    "Commpass is what we build on and is not counted), with the `protocol` column kept as a commented alternative in sec/eval.tex."
)
print(
    f"Electrode with its transport modules only (lib/udptransport, lib/transport, lib/transportcommon: {transport_only}): "
    f"{electrode_t} against VR-C {total('VR-C', 'protocol')}, {electrode_t / total('VR-C', 'protocol'):.1f}x; an earlier draft's choice, kept so its numbers can be traced."
)
# ---- the framework on our side, for the text: the three backends, shared by every protocol
BACKEND_DIRS = (REPO / "include/backends", REPO / "src/backends")
backends = {
    b: cloc(*[p for root in BACKEND_DIRS for p in (root / b).rglob("*") if p.suffix in (".h", ".cpp")])
    for b in ("udp", "afxdp", "rdma")
}
print()
print(
    "Commpass backends, the datapath code every protocol in the table shares (include/backends/<b>, src/backends/<b>): "
    + ", ".join(f"{b} {n}" for b, n in backends.items())
    + f" = {sum(backends.values())}."
)
print()
print(
    "## Commpass: the framework by action category and backend (every .h/.cpp of include/ and src/ in exactly one cell)"
)
print()
print("| category | " + " | ".join(FW_BACKENDS) + " | total |")
print("|---|" + "---|" * (len(FW_BACKENDS) + 1))
for cat in FW_CATS:
    if cat == "kernel-side":
        continue
    print(
        f"| {cat} | "
        + " | ".join(str(fw_total(cat, b)) if fw_total(cat, b) else "" for b in FW_BACKENDS)
        + f" | {fw_total(cat)} |"
    )
print(
    "| total | "
    + " | ".join(str(fw_total(None, b) - fw_total("kernel-side", b)) for b in FW_BACKENDS)
    + f" | {fw_total() - fw_total('kernel-side')} |"
)
print()
print(
    f"Listed apart, not presented in the paper: kernel-side actions and their code generation, {fw_total('kernel-side')} lines. "
    f"Library total {fw_total()}. The AF_XDP cell includes the eBPF redirect program the socket installs; the backend directories alone are the line above."
)
print()
print("## Totals per bucket")
print()
print("| system | " + " | ".join(BUCKETS) + " |")
print("|---|" + "---|" * len(BUCKETS))
for system in dict.fromkeys(i.system for i in ITEMS):
    print(f"| {system} | " + " | ".join(str(total(system, b)) for b in BUCKETS) + " |")
print()
print("## Manifest: every counted line, by system and bucket (paths relative to each repository)")
for system in dict.fromkeys(i.system for i in ITEMS):
    print()
    print(f"### {system}")
    print()
    print("| bucket | lines | path | note |")
    print("|---|---|---|---|")
    for b in BUCKETS:
        for i in [i for i in ITEMS if i.system == system and i.bucket == b]:
            print(f"| {i.bucket} | {i.lines} | `{i.path}` | {i.note} |")
print()
print("### Commpass framework")
print()
print("| category | backend | lines | path | note |")
print("|---|---|---|---|---|")
for cat in FW_CATS:
    for b in FW_BACKENDS:
        for c, bk, path, n, note in FW:
            if c == cat and bk == b:
                print(f"| {c} | {bk} | {n} | `{path}` | {note} |")
