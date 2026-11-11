"""The record parsers (tools/records) against verbatim lines of the programs (records.md)."""

from pathlib import Path

import pytest
from tools.records import atomic, common, dsm, fd, load, vr

ROOT = Path(__file__).resolve().parents[2]


def test_parse_line_keeps_field_order():
    r = common.parse_line("VR-RESULT backend=udp requests=2000 load=1 client_node=3")
    assert r is not None
    assert r.prefix == "VR-RESULT"
    assert r.keys == ("backend", "requests", "load", "client_node")
    assert r.get("requests") == "2000"
    with pytest.raises(KeyError):
        r.get("absent")


def test_shape_is_order_sensitive_and_parse_is_not():
    # A permuted line parses to the same dict but is another shape.
    a = common.parse_line("VR-RESULT backend=udp requests=2000")
    b = common.parse_line("VR-RESULT requests=2000 backend=udp")
    assert a and b and a.as_dict() == b.as_dict()
    assert a.shape() == "VR-RESULT backend= requests="
    assert a.shape() != b.shape()


def test_lines_that_are_not_records_are_none():
    for line in (
        "node1: protocol UDP",
        "Discovery completed; protocol: UDP",
        "Discovery completed; backend: UDP",
        "VR-CLIENT-TIMEOUT: completed 3/100",
        "me: ring index 0/3 succ=1 pred=2 protocol UDP",
        "me: ring index 0/3 succ=1 pred=2 backend UDP",
        "",
        "Received: 7",
    ):
        assert common.parse_line(line) is None, line


def test_records_filters_by_prefix():
    lines = ["FD-CONFIG node=a index=0 n=2", "junk", "FD-FP-COUNT fp=0 elapsed_s=5", "FD-CONFIG node=b index=1 n=2"]
    assert [r.get("node") for r in common.records(lines, "FD-CONFIG")] == ["a", "b"]
    assert common.shapes(lines) == {"FD-CONFIG node= index= n=", "FD-FP-COUNT fp= elapsed_s="}


def test_vr_result_and_client_timeout():
    r = vr.parse_result(
        "VR-RESULT backend=udp requests=2000 load=1 client_node=3 clients=1 retransmit_ms=10 "
        "throughput_ops=1234.5 p50_us=80.1 p99_us=120.2 p999_us=400.3 max_us=900.4 mean_us=85.5"
    )
    assert r and r.backend == "udp" and r.requests == 2000 and r.p99_us == pytest.approx(120.2)
    t = vr.parse_client_timeout("VR-CLIENT-TIMEOUT: completed 3/100")
    assert t and t.completed == 3 and t.requests == 100
    assert vr.parse_result("DSM-RESULT role=w") is None


def test_fd_config_operational_and_probe():
    op = fd.parse(
        "FD-CONFIG node=node1 index=0 n=3 variant=poll hb_ms=100 check_ms=250 isolation=none backend=UDP "
        "t_real_ns=1 t_steady_ns=2"
    )
    assert isinstance(op, fd.Config) and op.variant == "poll" and op.hb_us == 100_000 and op.x_us == 250_000
    assert op.x_name == "check" and op.links is None and op.t_real_ns == 1
    pr = fd.parse(
        "FD-CONFIG node=node1 index=0 n=2 variant=fide_mcast_fp hb_us=1000 timeout_us=5000 links=1 "
        "isolation=none backend=RDMA t_steady_ns=2"
    )
    assert (
        isinstance(pr, fd.Config)
        and pr.x_name == "timeout"
        and pr.x_us == 5000
        and pr.links == 1
        and pr.t_real_ns is None
    )


def test_fd_fp_summary_with_and_without_links():
    ring = fd.parse("FD-FP-SUMMARY variant=fp_poll hb_us=1000 check_us=5000 fp=0 elapsed_s=5.0 fp_per_min=0.0")
    alls = fd.parse(
        "FD-FP-SUMMARY variant=fide_fp_timeout hb_us=50 timeout_us=1000 links=2 fp=3 elapsed_s=20.0 fp_per_min=9.0"
    )
    assert isinstance(ring, fd.FpSummary) and ring.links is None and ring.fp == 0
    assert isinstance(alls, fd.FpSummary) and alls.links == 2 and alls.fp_per_min == pytest.approx(9.0)


def test_fd_suspect_shapes():
    seven = fd.parse(
        "FD-SUSPECT pred=2 name=node3 t_real_ns=1 t_steady_ns=2 last_hb_real_ns=3 last_hb_steady_ns=4 pred_hb=5"
    )
    six = fd.parse("FD-SUSPECT pred=2 name=node3 t_real_ns=1 t_steady_ns=2 last_hb_steady_ns=4 pred_hb=5")
    five = fd.parse("FD-SUSPECT pred=2 name=node3 t_real_ns=1 t_steady_ns=2 last_hb_steady_ns=4")
    pull = fd.parse("FD-SUSPECT pred=2 name=node3 t_real_ns=1 t_steady_ns=2 last_hb_steady_ns=4 pred_hb=5 read_error=1")
    assert all(isinstance(s, fd.Suspect) for s in (seven, six, five, pull))
    assert isinstance(seven, fd.Suspect) and isinstance(six, fd.Suspect)
    assert isinstance(five, fd.Suspect) and isinstance(pull, fd.Suspect)
    assert seven.last_hb_real_ns == 3 and six.last_hb_real_ns is None
    assert five.pred_hb is None and pull.read_error is True and six.read_error is False


def test_fd_gap_hist_data():
    g = fd.parse("FD-GAP-HIST variant=fp_poll links=1 obs_s=5.0 min_us=10 bpd=20 under=0 over=2 data=3:17,4:1")
    assert isinstance(g, fd.GapHist) and g.data == {3: 17, 4: 1} and g.over == 2


def test_fd_other_lines():
    assert isinstance(fd.parse("FD-DEATH-PLANNED t_real_ns=1 t_steady_ns=2"), fd.DeathPlanned)
    assert isinstance(fd.parse("FD-FAILURE-RECV idx=2 name=node3 from=node1 t_real_ns=1 t_steady_ns=2"), fd.FailureRecv)
    probe = fd.parse("FD-PROBE peer=node2 offset_ns=-12 rtt_ns=900")  # verbatim: peer is the node's name
    assert isinstance(probe, fd.Probe) and probe.peer == "node2" and probe.offset_ns == -12
    assert isinstance(fd.parse("FD-FP-COUNT fp=0 elapsed_s=5"), fd.FpCount)
    assert fd.parse("VR-RESULT backend=udp") is None


def test_dsm_result_three_shapes():
    abd = dsm.parse_result(
        "DSM-RESULT role=w node=node1 backend=UDP mode=message ops=2000 fast_reads=0 thr_ops_s=1.5 "
        "p50_us=1 p99_us=2 p999_us=3"
    )
    ycsb = dsm.parse_result(
        "DSM-RESULT role=c node=c01 backend=UDP mode=message member_role=client port=13302 workload=a "
        "registers=1 dist=zipf payload=16 ops=500 warmup=100 gets=250 updates=250 fast_reads=0 "
        "thr_ops_s=1.5 p50_us=1 p99_us=2 p999_us=3 get_p50_us=1 get_p99_us=2 get_p999_us=3 "
        "upd_p50_us=1 upd_p99_us=2 upd_p999_us=3"
    )
    assert abd and abd.role == "w" and abd.ops == 2000 and abd.port is None
    assert ycsb and ycsb.member_role == "client" and ycsb.port == 13302 and ycsb.warmup == 100


def test_dsm_ready_line():
    # The readiness line the killed-replica cell times its kill from.
    assert dsm.parse_ready("DSM-READY node=node4 role=p backend=rdma mode=onesided") == dsm.Ready(
        "node4", "p", "rdma", "onesided"
    )
    assert dsm.parse_ready("DSM-PEERS replicas=4 unreachable=1") is None


def test_dsm_peers_line():
    # Every active node prints how many replicas it ended up marking unreachable.
    assert dsm.parse_peers("DSM-PEERS replicas=4 unreachable=1") == dsm.Peers(4, 1)
    assert dsm.parse_peers("DSM-RESULT role=w") is None


def test_load_result():
    r = load.parse_result(
        "LOAD-RESULT role=c node=node1 backend=UDP mode=message op=read target=one ops=10000 swapped=0 "
        "thr_ops_s=1.5 p50_us=1 p99_us=2 p999_us=3"
    )
    assert r and r.op == "read" and r.target == "one" and r.swapped == 0


def test_atomic_smoke_and_batch():
    assert atomic.parse(
        "ATOMIC-SMOKE unsupported (backend=UDP, one-sided atomics unavailable on this device)"
    ) == atomic.Smoke(kind="unsupported", backend="UDP")
    assert atomic.parse("ATOMIC-SMOKE target idling (atomic_words=4)") == atomic.Smoke(kind="idle", atomic_words=4)
    s = atomic.parse("ATOMIC-SMOKE before=1 after=2 final=3 ok=1")
    assert isinstance(s, atomic.Smoke) and s.kind == "result" and s.ok is True
    b = atomic.parse(
        "ATOMIC-BATCH self_before=1 self_after=2 remote_word0=3 remote_word3=4 written=5 neighbour=6 self_written=7 ok=1"
    )
    assert isinstance(b, atomic.Batch) and b.remote_word_index == 3 and b.remote_word_value == 4


def test_atomic_inflight_line_parses():
    # The line of the four-in-flight phase.
    assert atomic.parse("ATOMIC-INFLIGHT target=b posted=4 completed=4 ok=1") == atomic.Inflight("b", 4, 4, True)
    assert atomic.parse("ATOMIC-INFLIGHT target=node1 posted=4 completed=3 ok=0") == atomic.Inflight(
        "node1", 4, 3, False
    )


def test_records_page_lists_every_family():
    page = (ROOT / "docs/internal/reference/records.md").read_text()
    for prefix in (
        "VR-RESULT",
        "VR-CLIENT-TIMEOUT",
        "DSM-RESULT",
        "LOAD-RESULT",
        "FD-CONFIG",
        "FD-DEATH-PLANNED",
        "FD-SUSPECT",
        "FD-FAILURE-RECV",
        "FD-PROBE",
        "FD-FP-COUNT",
        "FD-FP-SUMMARY",
        "FD-GAP-HIST",
        "ATOMIC-SMOKE",
        "ATOMIC-BATCH",
        "ATOMIC-INFLIGHT",
        "DSM-PEERS",
        "DSM-READY",
        "PRIM-RESULT",
        "PRIM-SKIP",
        "PRIM-DONE",
        "KILL-AT",
    ):
        assert f"`{prefix}" in page, prefix


def test_dsm_result_names_the_rdma_fabric_when_the_program_does():
    # The RDMA rows of the register plays name the link layer of the port, so a table never compares
    # InfiniBand numbers with RoCE ones unawares. A line without the key parses with no fabric.
    roce = dsm.parse_result(
        "DSM-RESULT role=w node=node1 backend=rdma mode=onesided fabric=roce ops=2000 fast_reads=0 thr_ops_s=1.5 "
        "p50_us=1 p99_us=2 p999_us=3"
    )
    assert roce is not None and roce.fabric == "roce"
    plain = dsm.parse_result(
        "DSM-RESULT role=w node=node1 backend=UDP mode=message ops=2000 fast_reads=0 thr_ops_s=1.5 p50_us=1 p99_us=2 p999_us=3"
    )
    assert plain is not None and plain.fabric is None


def test_primitives_result_and_done():
    """The lines of the baseline: one PRIM-RESULT per primitive the initiator timed, a PRIM-SKIP for one it could
    not, PRIM-DONE when it is through."""
    from tools.records import primitives

    r = primitives.parse("PRIM-RESULT primitive=ack backend=RDMA power=balanced n=10000 p50_us=1.84 p99_us=2.91")
    assert r == primitives.Result(primitive="ack", backend="RDMA", power="balanced", n=10000, p50_us=1.84, p99_us=2.91)
    assert primitives.parse("PRIM-SKIP primitive=ack_kernel reason=no-reply") == primitives.Skip(
        primitive="ack_kernel", reason="no-reply"
    )
    assert primitives.parse("PRIM-DONE primitives=7") == primitives.Done(primitives=7)
    assert primitives.parse("DSM-RESULT role=w") is None
