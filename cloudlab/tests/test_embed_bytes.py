"""cmake/embed_bytes.cmake writes the bytes of a file as a C++ array (the ELF of the XDP probe).

An empty input is a configure error, not a zero-length array that would load nothing."""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "cmake" / "embed_bytes.cmake"

pytestmark = pytest.mark.skipif(shutil.which("cmake") is None, reason="cmake is not installed")


def embed(source: Path, output: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["cmake", f"-DINPUT={source}", f"-DOUTPUT={output}", "-DSYMBOL=BYTES", "-P", str(SCRIPT)],
        capture_output=True,
        text=True,
        check=False,
    )


def test_an_empty_input_is_a_configure_error(tmp_path: Path):
    source = tmp_path / "empty.o"
    source.write_bytes(b"")
    run = embed(source, tmp_path / "out.h")
    assert run.returncode != 0
    assert "is empty: nothing to embed" in " ".join(run.stderr.split()), run.stderr  # cmake wraps its messages
    assert not (tmp_path / "out.h").exists()


def test_three_bytes_become_an_array_of_three(tmp_path: Path):
    source = tmp_path / "probe.o"
    source.write_bytes(b"\x7fEL")
    output = tmp_path / "out.h"
    run = embed(source, output)
    assert run.returncode == 0, run.stderr
    text = output.read_text()
    assert "std::array<std::uint8_t, 3> BYTES" in text and "0x7f,0x45,0x4c," in text
