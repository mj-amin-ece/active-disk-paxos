"""The docs speak one vocabulary, the paper's.

No page uses a retired word or links to a renamed page by its old name, and the glossary carries every word of the
vocabulary.
"""

from __future__ import annotations

import re
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
DOCS = REPO / "docs" / "internal"
PAGES = sorted(
    DOCS.rglob("*.md")
)  # the generated exception map included: its prose comes from the census's own sources

# "transport" survives only in the RDMA verbs' own language and in the network layering, or quoted from the paper.
TRANSPORT_ALLOWED = re.compile(
    r"transport headers|\(Unreliable (Connection|Datagram)\) transport|unreliable transports|transport retries|transport flavour|"
    r"RC is the only transport|the transport behind|Both transports build|UD transport|one-sided transport|two-sided transport|"
    r"transport layer|ibverbs transport|paper's \"[^\"]*transport",
    re.I,
)
# "pure" is a retired name of the kernel-side routines, which the paper never says. "A pure function",
# "pure bookkeeping", the frozen `ukharon_pure` binary and the `fp_pure` record fields stay.
PURE_FOR_KERNEL_SIDE = re.compile(
    r"\bpure[ -]?(\(XDP\)\s*)?(actions?|variants?|offload|registration|quorum)\b|\bpure \(XDP\)", re.I
)
# The retired identifiers, which a code span (an API listing a reader copies) must not show either.
# First the retired words, then the names removed from layers 1 to 6. A page naming one describes code that is gone.
# The History admonitions are stripped before the search.
RETIRED_IDENTIFIERS = re.compile(
    r"backends::Transport|\bTransport\b|Discovery completed; protocol|Picked protocol|Using protocol|: protocol <|protocol: <"
    r"|\bgids\(\)|AddressHasher|get_ref\(\)|BufferType::PASSIVE|PASSIVE_BUFFERS|m_discover_rdma|s_isolate_away_names|XDPProgram"
    r"|port_idx\(\)|GID vector|discovery::RoundRun|tot_serialized_size|serialize_all|deserialize_all"
    r"|m_populate_fill_ring|m_insert_afxdp_program|m_outstanding_tx|fill_queue\(\)|completion_queue\(\)|ptr_to_offset|m_deliver\b|m_create_sockaddrin"
    r"|CompletionQueue::destroy|CompletionQueue::raw|QueuePairPtr|DEFAULT_BATCH_SIZE|QueuePair. concept|transparent wrapper"
    r"|queue_idx|data_val|m_reinterpret|m_drain_send_cq|m_complete_send|m_dispatch_recv_completion|m_atomic_qp|m_mgid|passive_buf_start|FNV1A_32_OFFSET_BASIS.*meta"
    r"|MEMORY_BARRIER|async::Timestamp|runtime/async/policy\.h|Loop::m_step|RegisterOptions::poll|milliseconds poll\{1\}"
    r"|Quorum::m_cluster|Engine::m_method"
    r"|m_add_cron|m_add_timeout|m_register_kernel_(receive|quorum|timeout)|m_allocate_state|m_arm_state|m_discard_state|m_state_map_fd|m_state_mapped_size|Commpass::m_(routines|registers|grace)"
    r"|GapHistogram::NB|AtomicRegister::BlobCodec|AtomicRegister::WordCodec"
)
RECORD_NAMES = re.compile(r"DSM-(RESULT|READY|PEERS)|`dsm\.yaml`|dsm\.yaml|dsm_|DSM-\*|abd_|commpass-dsm")


def _prose(text: str) -> str:
    """The page without its history admonitions and fenced code (a record line or a play name may say DSM)."""
    text = re.sub(r"```.*?```", "", text, flags=re.S)
    text = re.sub(r"`[^`]*`", "`code`", text)  # inline code (it may wrap): an identifier or a record name, not prose
    text = re.sub(
        r'"(?:(?!\n\n)[^"]){0,300}"', '"quoted"', text
    )  # a quoted message or paper sentence (it may wrap, never over a blank line), not prose
    return re.sub(r'!!! (note|info|warning) "History".*?(?=\n\S|\Z)', "", text, flags=re.S)


def test_no_page_uses_the_retired_words():
    bad: list[str] = []
    for p in PAGES:
        prose = _prose(p.read_text())
        for m in re.finditer(r"user-space actions?", prose, re.I):
            bad.append(f"{p.relative_to(REPO)}: {m.group(0)}")
        for m in re.finditer(PURE_FOR_KERNEL_SIDE, prose):
            bad.append(f"{p.relative_to(REPO)}: {m.group(0)}")
        for m in re.finditer(r"\bDSM\b", prose):
            around = prose[max(0, m.start() - 12) : m.end() + 12]
            if not RECORD_NAMES.search(around):
                bad.append(f"{p.relative_to(REPO)}: DSM in '{around.strip()}'")
        for m in re.finditer(r"\btransports?\b", prose, re.I):
            around = prose[max(0, m.start() - 40) : m.end() + 20]
            if not TRANSPORT_ALLOWED.search(around):
                bad.append(f"{p.relative_to(REPO)}: transport in '{around.strip()}'")
    assert bad == [], "\n".join(bad[:20])


def test_no_page_links_the_renamed_pages_by_their_old_names():  # Review Focus 3
    old = re.compile(r"(?<![-\w])(async|dsm|actions)\.md")  # not kernel-actions.md
    bad = [
        f"{p.relative_to(REPO)}: {m.group(0)}"
        for p in [*PAGES, REPO / "AGENTS.md", REPO / "mkdocs.yml"]
        for m in old.finditer(p.read_text())
    ]
    assert bad == [], "\n".join(bad[:20])


def test_the_glossary_has_the_papers_words():
    g = (DOCS / "reference" / "glossary.md").read_text()
    entries = set(re.findall(r"^\*\*(.+?)\*\*", g, re.M))
    for term in (
        "Action",
        "Communication primitive",
        "Routine",
        "Timer",
        "Register",
        "Backend",
        "Plane",
        "Replica",
        "Slot",
        "Client",
        "Peer",
        "Message",
        "Frame",
        "Loop",
        "Position",
        "Condition",
        "Update",
        "Member",
        "Policy",
        "Kernel-side (routine)",
        "State",
        "DSL",
        "wid",
        "Landing ring",
        "System configuration",
    ):  # Appendix C's after column
        assert term in entries, term
    for gone in ("Transport", "User-space action"):
        assert gone not in entries, gone


def _code_spans(text: str) -> list[str]:
    """The inline code spans and the fenced blocks of a page, history admonitions removed."""
    text = re.sub(r'!!! (note|info|warning) "History".*?(?=\n\S|\Z)', "", text, flags=re.S)
    return re.findall(r"```.*?```", text, re.S) + re.findall(r"`([^`]+)`", re.sub(r"```.*?```", "", text, flags=re.S))


def test_no_code_span_names_a_retired_identifier():
    """An API listing or a quoted banner a reader copies says the new name."""
    bad = [
        f"{p.relative_to(REPO)}: `{span.strip()[:70]}`"
        for p in PAGES
        for span in _code_spans(p.read_text())
        if RETIRED_IDENTIFIERS.search(span)
    ]
    assert bad == [], "\n".join(bad[:20])


def test_the_system_configuration_page_names_the_multicast_enumerators():
    header = (REPO / "include" / "backends" / "backend.h").read_text()
    body = re.search(r"enum class RdmaMulticast \{([^}]*)\}", header)
    assert body is not None
    enumerators = set(re.findall(r"\b([A-Z][A-Za-z]*)\b", body.group(1)))
    page = (DOCS / "programming-model" / "system-configuration.md").read_text().splitlines()
    row = next(line for line in page if line.startswith("| `rdma_multicast`"))
    assert set(re.findall(r"`([A-Z][A-Za-z]*)`", row)) == enumerators, row


def test_no_example_banner_says_protocol():
    """The examples' banners say "backend"; the record lines never carried the word."""
    bad = [
        f"{p.relative_to(REPO)}: {m.group(0)}"
        for p in sorted((REPO / "examples").glob("*.cpp"))
        for m in re.finditer(r'"[^"\n]*\bprotocol\b[^"\n]*"', p.read_text())
    ]
    assert bad == [], "\n".join(bad)


def test_the_headers_under_the_frame_are_the_transport_headers():
    """The headers under the frame header are the transport headers, not "the backend's own"."""
    bad = [str(p.relative_to(REPO)) for p in PAGES if "backend's own headers" in p.read_text()]
    assert bad == []


def test_a_test_file_a_page_names_carries_its_directory():
    """A `*_test.cpp` a page points at names its directory.

    The directory is `tests/unit/`, `tests/privileged/` or `examples/protocols/tests/`. With it the path check can
    see the file and a reader is not sent to the wrong binary. A bare file name hides both.
    """
    bare = [
        f"{p.relative_to(REPO)}: `{span}`" for p in PAGES for span in re.findall(r"`([^`/]*_test\.cpp)`", p.read_text())
    ]
    assert bare == [], "\n".join(bare)


def test_the_quote_stripper_keeps_unrelated_quotes_apart():
    """A quote never spans a blank line.

    Otherwise two unrelated quote marks (one unpaired) pair across paragraphs and swallow the prose between them,
    retired words included.
    """
    prose = _prose('He said "hello.\n\nDSM is a retired word here.\n\nAnother "word" later.')
    assert "DSM is a retired word" in prose
    assert '"quoted"' in prose and "word" not in prose.replace("retired word", "")


# The older word of the register model, as an identifier, a constant or a word of a comment or a message. The three
# record prefixes keep it: the plays, the parsers and the archived results read them.
RETIRED_IN_CODE = re.compile(r"\bDsm[A-Z]\w*|\bDSM_\w+|\bdsm_test\b|\bDSM\b(?!-(?:RESULT|READY|PEERS|\*))")


def test_the_code_keeps_the_retired_word_only_in_record_names():
    """The library calls its shared-memory model the registers, in its names, its messages and its comments.

    The older word stays in the three record prefixes and in the names of the play, the recipe and the parser.
    """
    bad: list[str] = []
    for top in ("include", "src", "examples", "tests"):
        for path in sorted((REPO / top).rglob("*")):
            if path.suffix not in (".h", ".cpp", ".c") or "golden" in path.parts:
                continue
            for number, line in enumerate(path.read_text(errors="replace").splitlines(), 1):
                if RETIRED_IN_CODE.search(line):
                    bad.append(f"{path.relative_to(REPO)}:{number}: {line.strip()[:90]}")
    assert bad == [], "\n".join(bad[:30])
