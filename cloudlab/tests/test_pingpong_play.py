"""The pinning of the ping-pong play.

`pin_core` empty leaves the process to the scheduler, a core number pins it, `last` pins it to the host's last core."""

from pathlib import Path

PLAY = Path(__file__).resolve().parents[2] / "ansible" / "commpass" / "pingpong.yaml"


def test_the_play_pins_the_process_when_asked():
    text = PLAY.read_text()
    assert "pin_core:" in text and "taskset -c" in text
    assert "nproc" in text, "`last` resolves to the host's last core"
