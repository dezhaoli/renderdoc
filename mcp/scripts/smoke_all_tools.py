# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""End-to-end smoke test for the renderdoc-mcp tools layer.

Calls each tool through the BridgeClient directly (bypassing FastMCP /
stdio) so we can iterate quickly. Assumes:
  - qrenderdoc is already running with --mcp-bridge
  - a capture is loaded
"""

from __future__ import annotations

import json
import sys
import time
from pathlib import Path

# Allow running as a plain script from the repo without `uv sync`.
SRC = Path(__file__).parent.parent / "src"
sys.path.insert(0, str(SRC))

from renderdoc_mcp import server    # noqa: E402

PASSES = 0
FAILS = 0


def truncate(value: object, limit: int = 400) -> str:
    s = json.dumps(value, ensure_ascii=False, default=str)
    return s if len(s) <= limit else s[:limit] + f"... <+{len(s)-limit} chars>"


def run(name: str, fn) -> object:
    global PASSES, FAILS
    t0 = time.time()
    try:
        result = fn()
        dt = (time.time() - t0) * 1000
        print(f"[ OK ] {name} ({dt:.1f}ms): {truncate(result)}")
        PASSES += 1
        return result
    except Exception as e:
        print(f"[FAIL] {name}: {e}")
        FAILS += 1
        return None


print("=== smoke: renderdoc-mcp tool surface ===\n")

status = run("get_capture_status", lambda: server.get_capture_status.fn())
if not status or not status.get("loaded"):
    print("\n[ABORT] no capture loaded; load f1.rdc in qrenderdoc first")
    sys.exit(1)

# action tree
summary = run("get_frame_summary", lambda: server.get_frame_summary.fn())
draws = run(
    "get_draw_calls(only_actions=True, flags=Drawcall)",
    lambda: server.get_draw_calls.fn(only_actions=True, flags_filter=["Drawcall"]),
)
if not draws or not draws.get("actions"):
    print("[ABORT] no draws found in capture")
    sys.exit(2)

# pick first leaf draw
def find_leaf_drawcall(items):
    for a in items:
        if "Drawcall" in (a.get("flags") or []) and not a.get("children"):
            return a
        c = find_leaf_drawcall(a.get("children", []))
        if c:
            return c
    return None

target = find_leaf_drawcall(draws["actions"])
eid = target["event_id"]
print(f"\n--- using draw eventId={eid} name={target['name']!r} ---\n")

run("get_draw_call_details", lambda: server.get_draw_call_details.fn(event_id=eid))
pipe = run("get_pipeline_state", lambda: server.get_pipeline_state.fn(event_id=eid))

# pick a bound shader stage for shader-info
shader_stage = None
shader_rid = None
if pipe and pipe.get("shaders"):
    for stage_name, info in pipe["shaders"].items():
        if info.get("resourceId"):
            shader_stage = stage_name
            shader_rid = info["resourceId"]
            break

if shader_stage:
    run(f"get_shader_info(stage={shader_stage})",
        lambda: server.get_shader_info.fn(event_id=eid, stage=shader_stage))

# search tools
if shader_rid:
    short_name = (
        pipe["shaders"][shader_stage].get("entryPoint", "")
        or shader_rid
    )
    needle = short_name[:5] if short_name else "main"
    run(f"find_draws_by_shader({needle!r})",
        lambda: server.find_draws_by_shader.fn(shader_name=needle))
    run(f"find_draws_by_resource({shader_rid!r})",
        lambda: server.find_draws_by_resource.fn(resource_id=shader_rid))
    # texture-name search hits the same batched scan_draws path; we pass a
    # broad-ish needle so the candidate id set isn't empty on most captures.
    run("find_draws_by_texture('tex')",
        lambda: server.find_draws_by_texture.fn(texture_name="tex"))

# textures / buffers
texs = run("get_texture_info (probe textures list via client)",
           lambda: server.bridge.call("replay.get_textures"))
if texs and texs.get("textures"):
    tex_rid = texs["textures"][0]["resourceId"]
    run(f"get_texture_info({tex_rid!r})",
        lambda: server.get_texture_info.fn(resource_id=tex_rid))
    # tiny mip to keep payload small
    last_mip = texs["textures"][0]["mips"] - 1
    run(f"get_texture_data(mip={last_mip})",
        lambda: {"length": len(server.get_texture_data.fn(
            resource_id=tex_rid, mip=last_mip).get("content_base64", ""))})

bufs = run("get_buffers list", lambda: server.bridge.call("replay.get_buffers"))
if bufs and bufs.get("buffers"):
    buf_rid = bufs["buffers"][0]["resourceId"]
    run(f"get_buffer_contents({buf_rid!r}, len=64)",
        lambda: server.get_buffer_contents.fn(resource_id=buf_rid, length=64))

# timings (may be unsupported on this device)
run("get_action_timings", lambda: server.get_action_timings.fn())

# file ops
run("list_captures(/Users/dezhaoli/Desktop)",
    lambda: {"count": server.list_captures.fn("/Users/dezhaoli/Desktop").get("count")})

print(f"\n=== smoke done: {PASSES} passed, {FAILS} failed ===")
sys.exit(0 if FAILS == 0 else 3)
