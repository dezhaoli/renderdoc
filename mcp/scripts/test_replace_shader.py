# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""Standalone test for replace_shader_source + revert_shader_replacement.

Kept out of smoke_all_tools.py because a wrong replace call (wrong RT
output type, bad GLSL, ...) will drop the remote adb replay link with
"Connection lost to remote server", forcing the user to close the
capture and reload it before any other tool works again.

Run after smoke_all_tools.py passes. Assumes f1.rdc-style Vulkan capture
with a pixel shader bound at eid=64 writing to a R32G32_FLOAT target.
Tune EID / GLSL for other captures.
"""

from __future__ import annotations

import sys
import time
from pathlib import Path

SRC = Path(__file__).parent.parent / "src"
sys.path.insert(0, str(SRC))

from renderdoc_mcp import server    # noqa: E402

EID = 64
GLSL_SRC = """#version 450
layout(location=0) out vec2 OUT;
void main() { OUT = vec2(1.0, 0.5); }
"""


def main() -> int:
    status = server.bridge.call("get_capture_status")
    assert status.get("loaded"), "load a capture first"
    assert status.get("remote", {}).get("connected", True), \
        "remote disconnected; close + reopen capture in qrenderdoc"

    # UI-thread selection so reflection / replace can read the right pipe state.
    server.bridge.call("select_event", {"event_id": EID})
    time.sleep(0.5)

    refl = server.bridge.call(
        "replay.get_shader_reflection", {"event_id": EID, "stage": "pixel"}
    )
    orig = refl["resourceId"]
    entry = refl["entryPoint"]
    print(f"target pixel shader: {orig} entry={entry}")

    rep = server.replace_shader_source.fn(
        original_shader_id=orig,
        source=GLSL_SRC,
        entry_point=entry,
        stage="pixel",
        encoding="glsl",
    )
    print("replace ->", rep)
    if not rep.get("ok"):
        print("[FAIL] replace failed; check errors. If 'Unrecoverable error', "
              "the remote was dropped and capture must be reloaded.")
        return 1

    rev = server.revert_shader_replacement.fn(
        original_shader_id=orig,
        new_shader_id=rep.get("newShaderId"),
    )
    print("revert  ->", rev)
    if not rev.get("ok"):
        print("[FAIL] revert failed")
        return 2

    # Sanity: remote still alive afterwards.
    final = server.bridge.call("get_capture_status")
    assert final.get("remote", {}).get("connected", True), \
        "remote dropped after replace — investigate"
    print("[ OK ] replace + revert round-trip clean")
    return 0


if __name__ == "__main__":
    sys.exit(main())
