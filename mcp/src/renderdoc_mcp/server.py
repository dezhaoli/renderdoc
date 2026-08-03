"""RenderDoc MCP Server - high-level tools composed over the Native Bridge.

Tool surface intentionally matches the legacy RenderDocMCP (16 tools) so
existing prompts / agents keep working. Implementations rebuild the same
shapes from atomic bridge commands (`replay.*`, `ctx.*`, `gui.*`).
"""

from __future__ import annotations

import base64
import datetime
import os
import re
import tempfile
from typing import Literal

from fastmcp import FastMCP

from .bridge_client import BridgeClient, BridgeError

mcp = FastMCP(name="RenderDoc MCP Server (Native Bridge)")
bridge = BridgeClient()


# ---------------------------------------------------------------------------
# helpers


def _extract_numeric_id(rid_str: str) -> int:
    """'ResourceId::123' or '123' -> 123."""
    m = re.search(r"(\d+)\s*$", rid_str)
    if not m:
        raise ValueError(f"invalid resource id: {rid_str!r}")
    return int(m.group(1))


def _slug(text: str) -> str:
    s = re.sub(r"[^a-z0-9]+", "-", text.lower()).strip("-")
    return s or "unknown"


def _shader_text_extension(target: str, encoding: str | None) -> str:
    t = (target or "").lower()
    e = (encoding or "").lower()
    if "glsl" in t or "gles" in t:
        return ".glsl"
    if "hlsl" in t:
        return ".hlsl"
    if "msl" in t or "metal" in t:
        return ".metal"
    if "spir-v" in t or "spirv" in t:
        return ".spvasm"
    if "dxbc" in t:
        return ".dxbc.txt"
    if "dxil" in t:
        return ".dxil.txt"
    if e == "glsl":
        return ".glsl"
    if e == "hlsl":
        return ".hlsl"
    if e in {"spirv", "opengl_spirv", "spirvasm"}:
        return ".spvasm"
    if e == "dxbc":
        return ".dxbc.txt"
    if e == "dxil":
        return ".dxil.txt"
    return ".txt"


def _is_glsl_target(target: str | None) -> bool:
    t = (target or "").lower()
    return "glsl" in t or "gles" in t


def _is_spirv_target(target: str | None) -> bool:
    t = (target or "").lower()
    return "spir-v" in t or "spirv" in t


def _shader_text_format(target: str, encoding: str | None) -> str:
    t = (target or "").lower()
    e = (encoding or "").lower()
    if "glsl" in t or "gles" in t:
        return "glsl"
    if "spir-v" in t or "spirv" in t:
        return "spirv"
    if "hlsl" in t:
        return "hlsl"
    if "msl" in t or "metal" in t:
        return "msl"
    if "dxbc" in t:
        return "dxbc"
    if "dxil" in t:
        return "dxil"
    if e in {"opengl_spirv", "spirv", "spirvasm"}:
        return "spirv"
    if e:
        return e
    return "unknown"


def _dump_shader_text(
    event_id: int,
    stage: str,
    target: str,
    encoding: str | None,
    text: str,
) -> tuple[str, str]:
    base_dir = os.path.join(tempfile.gettempdir(), "renderdoc-mcp", "shader-dumps")
    os.makedirs(base_dir, exist_ok=True)

    ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    stem = f"shader_e{event_id}_{_slug(stage)}_{_slug(target)}_{ts}"
    out_path = os.path.join(base_dir, stem + _shader_text_extension(target, encoding))

    with open(out_path, "w", encoding="utf-8") as f:
        f.write(text)

    return out_path, _shader_text_format(target, encoding)


def _flatten_actions(roots: list[dict]) -> list[dict]:
    """Depth-first flatten; each action keeps its own `children` key intact."""
    flat: list[dict] = []

    def walk(items: list[dict]) -> None:
        for it in items:
            flat.append(it)
            walk(it.get("children", []))

    walk(roots)
    return flat


_ACTION_NON_MARKER_FLAGS = {"PushMarker", "PopMarker", "SetMarker"}


def _is_marker(action: dict) -> bool:
    flags = action.get("flags") or []
    return any(f in _ACTION_NON_MARKER_FLAGS for f in flags)


def _filter_actions(
    items: list[dict],
    *,
    include_children: bool,
    marker_filter: str | None,
    exclude_markers: list[str] | None,
    event_id_min: int | None,
    event_id_max: int | None,
    only_actions: bool,
    flags_filter: list[str] | None,
    _in_matching_marker: bool = False,
) -> list[dict]:
    """Mirror of the legacy Serializers.serialize_actions filtering semantics."""
    out: list[dict] = []
    flags_set = set(flags_filter) if flags_filter else None

    for action in items:
        name = action.get("name", "")
        flags = action.get("flags") or []
        eid = action.get("eventId", 0)
        is_marker = _is_marker(action)
        is_push = "PushMarker" in flags

        if exclude_markers and is_marker:
            if any(ex in name for ex in exclude_markers):
                continue

        in_matching = _in_matching_marker
        if marker_filter and is_push and marker_filter in name:
            in_matching = True

        in_range = True
        if not is_marker:
            if event_id_min is not None and eid < event_id_min:
                in_range = False
            if event_id_max is not None and eid > event_id_max:
                in_range = False

        if only_actions and is_marker:
            if include_children:
                kids = _filter_actions(
                    action.get("children", []),
                    include_children=include_children,
                    marker_filter=marker_filter,
                    exclude_markers=exclude_markers,
                    event_id_min=event_id_min,
                    event_id_max=event_id_max,
                    only_actions=only_actions,
                    flags_filter=flags_filter,
                    _in_matching_marker=in_matching,
                )
                out.extend(kids)
            continue

        if flags_set and not is_marker:
            if not any(f in flags_set for f in flags):
                continue

        passes_marker = (not marker_filter) or in_matching

        children_out: list[dict] = []
        if include_children and action.get("children"):
            children_out = _filter_actions(
                action.get("children", []),
                include_children=include_children,
                marker_filter=marker_filter,
                exclude_markers=exclude_markers,
                event_id_min=event_id_min,
                event_id_max=event_id_max,
                only_actions=only_actions,
                flags_filter=flags_filter,
                _in_matching_marker=in_matching,
            )

        if is_marker:
            include = bool(children_out) and passes_marker
        else:
            include = in_range and passes_marker

        if include:
            item = {
                "event_id": eid,
                "action_id": action.get("actionId", 0),
                "name": name,
                "flags": flags,
                "num_indices": action.get("numIndices", 0),
                "num_instances": action.get("numInstances", 0),
            }
            if children_out:
                item["children"] = children_out
            out.append(item)

    return out


# ---------------------------------------------------------------------------
# capture-status / capture-management


@mcp.tool
def get_capture_status() -> dict:
    """Check if a capture is currently loaded in RenderDoc, and report API + remote info."""
    return bridge.call("get_capture_status")


@mcp.tool
def list_captures(directory: str) -> dict:
    """List all RenderDoc capture files (.rdc) in `directory`. Pure local FS, doesn't touch the bridge."""
    if not os.path.isdir(directory):
        raise ValueError(f"directory not found: {directory}")
    captures = []
    for name in os.listdir(directory):
        if not name.lower().endswith(".rdc"):
            continue
        path = os.path.join(directory, name)
        if not os.path.isfile(path):
            continue
        st = os.stat(path)
        captures.append(
            {
                "filename": name,
                "path": path,
                "size_bytes": st.st_size,
                "modified_time": datetime.datetime.fromtimestamp(st.st_mtime).isoformat(),
            }
        )
    captures.sort(key=lambda x: x["modified_time"], reverse=True)
    return {"directory": directory, "count": len(captures), "captures": captures}


@mcp.tool
def open_capture(capture_path: str) -> dict:
    """Open a .rdc in the running qrenderdoc. Loading is async; poll get_capture_status afterwards."""
    if not os.path.isfile(capture_path):
        raise ValueError(f"capture file not found: {capture_path}")
    if not capture_path.lower().endswith(".rdc"):
        raise ValueError(f"expected .rdc: {capture_path}")
    return bridge.call("gui.load_capture", {"path": capture_path})


# ---------------------------------------------------------------------------
# draw-call / action tools


@mcp.tool
def get_draw_calls(
    include_children: bool = True,
    marker_filter: str | None = None,
    exclude_markers: list[str] | None = None,
    event_id_min: int | None = None,
    event_id_max: int | None = None,
    only_actions: bool = False,
    flags_filter: list[str] | None = None,
) -> dict:
    """Get the action tree with optional filtering. See README for semantics."""
    roots = bridge.call("replay.get_root_actions")["actions"]
    actions = _filter_actions(
        roots,
        include_children=include_children,
        marker_filter=marker_filter,
        exclude_markers=exclude_markers,
        event_id_min=event_id_min,
        event_id_max=event_id_max,
        only_actions=only_actions,
        flags_filter=flags_filter,
    )
    return {"actions": actions}


@mcp.tool
def get_frame_summary() -> dict:
    """Frame-level stats: per-flag action counts, top-level markers, resource counts."""
    roots = bridge.call("replay.get_root_actions")["actions"]
    flat = _flatten_actions(roots)
    stats = {"draw_calls": 0, "dispatches": 0, "clears": 0, "copies": 0, "presents": 0, "markers": 0}
    for a in flat:
        fl = a.get("flags") or []
        if "Drawcall" in fl:
            stats["draw_calls"] += 1
        if "Dispatch" in fl:
            stats["dispatches"] += 1
        if "Clear" in fl:
            stats["clears"] += 1
        if "Copy" in fl:
            stats["copies"] += 1
        if "Present" in fl:
            stats["presents"] += 1
        if "PushMarker" in fl or "SetMarker" in fl:
            stats["markers"] += 1

    def count_kids(node: dict) -> int:
        c = 0
        for k in node.get("children", []):
            c += 1 + count_kids(k)
        return c

    top_markers = [
        {"name": a.get("name"), "event_id": a.get("eventId"), "child_count": count_kids(a)}
        for a in roots
        if "PushMarker" in (a.get("flags") or [])
    ]

    api_props = bridge.call("replay.get_api_properties")
    textures = bridge.call("replay.get_textures")
    buffers = bridge.call("replay.get_buffers")

    return {
        "api": api_props.get("pipelineType"),
        "total_actions": len(flat),
        "statistics": stats,
        "top_level_markers": top_markers,
        "resource_counts": {
            "textures": textures.get("count", 0),
            "buffers": buffers.get("count", 0),
        },
    }


@mcp.tool
def get_draw_call_details(event_id: int) -> dict:
    """Detailed view of a single action: indices, instances, outputs, depth target."""
    bridge.call("replay.set_frame_event", {"event_id": event_id, "force": True})
    a = bridge.call("ctx.get_action", {"event_id": event_id})
    return {
        "event_id": a.get("eventId"),
        "action_id": a.get("actionId"),
        "name": a.get("name"),
        "flags": a.get("flags"),
        "num_indices": a.get("numIndices"),
        "num_instances": a.get("numInstances"),
        "base_vertex": a.get("baseVertex"),
        "vertex_offset": a.get("vertexOffset"),
        "instance_offset": a.get("instanceOffset"),
        "index_offset": a.get("indexOffset"),
        "outputs": a.get("outputs", []),
        "depth_output": a.get("depthOut"),
    }


@mcp.tool
def get_action_timings(
    event_ids: list[int] | None = None,
    marker_filter: str | None = None,
    exclude_markers: list[str] | None = None,
) -> dict:
    """GPU timing per action via EventGPUDuration counter."""
    counters = bridge.call("replay.fetch_counters", {"counters": ["EventGPUDuration"]})
    descs = counters.get("descriptions") or []
    if not descs:
        return {"available": False, "error": "EventGPUDuration counter not supported on this capture"}

    timing_map = {r["eventId"]: r["value"] for r in counters.get("results", [])}
    roots = bridge.call("replay.get_root_actions")["actions"]

    timings: list[dict] = []
    total_ms = 0.0

    def walk(items: list[dict], markers: list[str]) -> None:
        nonlocal total_ms
        for action in items:
            cur_markers = list(markers)
            flags = action.get("flags") or []
            if "PushMarker" in flags or "SetMarker" in flags:
                cur_markers.append(action.get("name", ""))

            skip = False
            if marker_filter:
                if marker_filter.lower() not in "/".join(cur_markers).lower():
                    skip = True
            if exclude_markers and not skip:
                for ex in exclude_markers:
                    if any(ex.lower() in m.lower() for m in cur_markers):
                        skip = True
                        break

            if not skip:
                eid = action.get("eventId")
                include = True if event_ids is None else (eid in event_ids)
                if include and eid in timing_map:
                    sec = float(timing_map[eid])
                    ms = sec * 1000.0
                    timings.append(
                        {
                            "event_id": eid,
                            "name": action.get("name"),
                            "duration_seconds": sec,
                            "duration_ms": ms,
                        }
                    )
                    total_ms += ms
            walk(action.get("children", []), cur_markers)

    walk(roots, [])
    timings.sort(key=lambda x: x["event_id"])
    return {
        "available": True,
        "unit": descs[0].get("unit"),
        "timings": timings,
        "total_duration_ms": total_ms,
        "count": len(timings),
    }


# ---------------------------------------------------------------------------
# search


_SHADER_STAGES = ["vertex", "hull", "domain", "geometry", "pixel", "compute"]


def _get_draw_actions() -> list[dict]:
    """All draw / dispatch actions, flat."""
    roots = bridge.call("replay.get_root_actions")["actions"]
    out: list[dict] = []
    for a in _flatten_actions(roots):
        fl = a.get("flags") or []
        if "Drawcall" in fl or "Dispatch" in fl:
            out.append(a)
    return out


def _scan_draws(probe: dict, draws: list[dict]) -> dict:
    """One-shot batched draw scan. Sends all event ids in a single
    `replay.scan_draws` RPC so the replay thread loops without UI hops."""
    eids = [a.get("eventId") for a in draws]
    by_eid = {a.get("eventId"): a for a in draws}
    res = bridge.call("replay.scan_draws", {"event_ids": eids, "probe": probe})
    matches = []
    for m in res.get("matches", []):
        eid = m.get("event_id")
        a = by_eid.get(eid, {})
        matches.append({
            "event_id": eid,
            "name": a.get("name"),
            "match_reason": m.get("reason"),
        })
    return {"matches": matches, "scanned_draws": res.get("scanned", len(eids)),
            "total_matches": len(matches)}


@mcp.tool
def find_draws_by_shader(
    shader_name: str,
    stage: Literal["vertex", "hull", "domain", "geometry", "pixel", "compute"] | None = None,
) -> dict:
    """Find draw calls whose bound shader entry-point contains `shader_name`.

    Not batched: each draw already costs 1 SetFrameEvent which dominates over
    the RPC overhead on remote replay (~80ms seek vs ~5ms RPC). Measured 1.14x
    delta on a 236-draw capture wasn't worth a dedicated C++ probe — see
    wiki/mcp-integration-plan.md "P5: scan_draws" section.
    """
    stages = [stage] if stage else _SHADER_STAGES
    draws = _get_draw_actions()
    matches: list[dict] = []
    needle = shader_name.lower()

    for a in draws:
        eid = a.get("eventId")
        summary = bridge.call("replay.get_pipeline_summary", {"event_id": eid})
        shaders = summary.get("shaders", {})
        for s in stages:
            stage_info = shaders.get(s)
            if not stage_info:
                continue
            ep = stage_info.get("entryPoint", "")
            if needle in ep.lower():
                matches.append({"event_id": eid, "name": a.get("name"),
                                "match_reason": f"{s} entry_point: '{ep}'"})
                break
    return {"matches": matches, "scanned_draws": len(draws), "total_matches": len(matches)}


@mcp.tool
def capture_has_debug_names(probe_count: int = 10) -> dict:
    """REQUIRED PRE-CHECK before using `find_draws_by_texture`.

    Samples up to `probe_count` resources and reports whether their names
    came from the engine (`vkSetDebugUtilsObjectName` / `SetName` /
    `glObjectLabel`) or are auto-generated by RenderDoc (e.g.
    `"2D Image 32033"`).

    If `has_debug_names=false`, `find_draws_by_texture` is useless on this
    capture and you must use a different strategy (refer to routing guides):
      - walk markers via `get_draw_calls(only_actions=False)` to find the
        pass containing your target (e.g. "UI Pass", "Avatar Pass")
      - `select_event(eid)` + `get_pipeline_state(eid)` to inspect bound
        textures by resource id, then `find_draws_by_resource(id)` to
        cross-reference other draws using the same texture
      - ask the user where the draw of interest happens

    Returns: `{has_debug_names: bool, probed: int, named: int, samples: [...]}`.
    Call this ONCE per capture, not before every search.
    """
    texs = bridge.call("replay.get_textures").get("textures", [])
    samples: list[dict] = []
    named = 0
    for t in texs[:probe_count]:
        rid = t.get("resourceId")
        if not rid:
            continue
        try:
            info = bridge.call("ctx.get_resource_name", {"resource_id": rid})
        except BridgeError:
            continue
        is_auto = info.get("autoGenerated", True)
        samples.append({
            "resource_id": rid,
            "name": info.get("name"),
            "autoGenerated": is_auto,
        })
        if not is_auto:
            named += 1
    probed = len(samples)
    return {
        "has_debug_names": named > 0,
        "probed": probed,
        "named": named,
        "samples": samples,
        "hint": (
            "find_draws_by_texture works — use it" if named > 0
            else "find_draws_by_texture will return empty matches on this "
                 "capture; use marker walk + get_pipeline_state instead"
        ),
    }


@mcp.tool
def find_draws_by_texture(texture_name: str) -> dict:
    """Find draw calls that bind any resource whose engine-provided debug name
    contains `texture_name`.

    PREREQUISITE: call `capture_has_debug_names()` ONCE first. If it returns
    `has_debug_names=false`, DO NOT call this tool — it will always return
    zero matches and waste a full draw-scan (~20s on remote replay). Use
    marker-based navigation (`get_draw_calls`) + `get_pipeline_state` + 
    `find_draws_by_resource(id)` instead.

    Only works on captures whose engine called vkSetDebugUtilsObjectName /
    ID3D11Resource::SetName / glObjectLabel at resource creation. Unity
    Release builds typically strip these names; Editor builds keep them.
    """
    draws = _get_draw_actions()
    probe = {"kind": "resource_name", "needle": texture_name, "case_insensitive": True}
    return _scan_draws(probe, draws)


@mcp.tool
def find_draws_by_resource(resource_id: str) -> dict:
    """Find draw calls that reference an exact resource id (e.g. 'ResourceId::12345').

    Use this when you already have a specific resource id from
    `get_pipeline_state` / `get_shader_info` and want to find all OTHER
    draws using the same resource. This is the reliable cross-reference
    tool when debug names are unavailable.
    """
    draws = _get_draw_actions()
    probe = {"kind": "resource_id", "value": resource_id}
    return _scan_draws(probe, draws)


# ---------------------------------------------------------------------------
# pipeline / shader


@mcp.tool
def get_pipeline_state(event_id: int) -> dict:
    """Full pipeline summary at an event: shaders, descriptors, render targets, viewports."""
    summary = bridge.call("replay.get_pipeline_summary", {"event_id": event_id})

    # Expand each stage with its descriptors so the LLM gets one rich payload.
    stages_detail = {}
    for stage_name in summary.get("shaders", {}).keys():
        try:
            desc = bridge.call(
                "replay.get_used_descriptors",
                {"event_id": event_id, "stage": stage_name, "category": "all"},
            )
            stages_detail[stage_name] = {
                **summary["shaders"][stage_name],
                "resources": desc.get("readOnly", []),
                "uavs": desc.get("readWrite", []),
                "samplers": desc.get("samplers", []),
                "constant_buffers": desc.get("constantBlocks", []),
            }
        except BridgeError as e:
            stages_detail[stage_name] = {**summary["shaders"][stage_name], "error": str(e)}

    summary["shaders"] = stages_detail
    return summary


@mcp.tool
def get_shader_info(
    event_id: int,
    stage: Literal["vertex", "hull", "domain", "geometry", "pixel", "compute"],
) -> dict:
    """Get shader text as a file path (token-safe), with minimal metadata.

    Strategy:
      1) try GLES/OpenGL GLSL targets first (`gles`/`opengl`/`glsl`/`spirv-cross`),
      2) fallback to SPIR-V (`spir-v`/`spirv`),
      3) otherwise keep the first successful disassembly target.

    Returns only what downstream editing needs: `resource_id`, `entry_point`,
    `out_path`, `format`.
    """
    refl = bridge.call("replay.get_shader_reflection", {"event_id": event_id, "stage": stage})
    info = {
        "resource_id": refl.get("resourceId"),
        "entry_point": refl.get("entryPoint"),
    }

    try:
        chosen = _disassemble_shader_with_fallback(event_id, stage)
        chosen_target = chosen.get("target", "")
        text = chosen.get("disassembly", "")
        out_path, shader_format = _dump_shader_text(
            event_id=event_id,
            stage=stage,
            target=chosen_target or "unknown",
            encoding=refl.get("encoding"),
            text=text,
        )

        info["out_path"] = out_path
        info["format"] = shader_format
    except BridgeError as e:
        info["disassembly_error"] = str(e)

    return info


# ---------------------------------------------------------------------------
# resource data


@mcp.tool
def get_constant_buffer_contents(
    event_id: int,
    stage: Literal["vertex", "hull", "domain", "geometry", "pixel", "compute"],
    cbuffer_index: int,
    array_index: int = 0,
) -> dict:
    """Read the live values of a constant / uniform buffer bound at `event_id`.

    Use this when you want concrete values (e.g. `viewProj` matrix, `lightDir`,
    `exposure`) instead of just the layout you get from `get_shader_info`.

    Discovery flow:
      1. `get_pipeline_state(event_id)` -> see `shaders.<stage>.constant_buffers`
         list to know which cbuffers are bound.
      2. Use the corresponding `cbuffer_index` (slot index) from that list.
      3. Call this tool with that index.

    `array_index` is only relevant for shader-side arrays of constant blocks
    (rare; defaults to 0). Variables come back as a nested tree matching the
    shader struct, with concrete values for floats / ints / uints.
    """
    res = bridge.call(
        "replay.get_cbuffer_contents",
        {
            "event_id": event_id,
            "stage": stage,
            "cbuffer_index": cbuffer_index,
            "array_index": array_index,
        },
    )
    return {
        "event_id": event_id,
        "stage": stage,
        "cbuffer_index": cbuffer_index,
        "array_index": array_index,
        "variables": res.get("variables", []),
    }


@mcp.tool
def get_buffer_contents(resource_id: str, offset: int = 0, length: int = 0) -> dict:
    """Read `length` bytes from `offset` in a buffer resource. base64-encoded."""
    res = bridge.call(
        "replay.get_buffer_data",
        {"resource_id": resource_id, "offset": offset, "length": length},
    )
    return {
        "resource_id": res.get("resourceId"),
        "length": res.get("length"),
        "total_size": res.get("totalSize"),
        "offset": res.get("offset"),
        "content_base64": res.get("contentBase64"),
    }


@mcp.tool
def get_texture_info(resource_id: str) -> dict:
    """Metadata about a texture: dimensions, format, mips, samples."""
    target = _extract_numeric_id(resource_id)
    texs = bridge.call("replay.get_textures")["textures"]
    for t in texs:
        try:
            if _extract_numeric_id(t["resourceId"]) == target:
                return {
                    "resource_id": t["resourceId"],
                    "width": t["width"],
                    "height": t["height"],
                    "depth": t["depth"],
                    "array_size": t["arraysize"],
                    "mip_levels": t["mips"],
                    "format": t["format"],
                    "dimension": t["type"],
                    "msaa_samples": t["msSamp"],
                    "byte_size": t["byteSize"],
                }
        except (KeyError, ValueError):
            continue
    raise ValueError(f"texture not found: {resource_id}")


@mcp.tool
def get_texture_data(
    resource_id: str,
    out_path: str,
    mip: int = 0,
    slice: int = 0,
    sample: int = 0,
    depth_slice: int | None = None,
    raw: bool = False,
) -> dict:
    """Save texture pixel data to `out_path` on disk. No base64 in the response.

    By default writes a PNG (ASTC/BC decoded + sRGB-normalised by the replay
    backend). The AI should then `read_file(out_path)` to look at the image.

    Set `raw=True` to dump the untouched bytes from `GetTextureData`
    (e.g. ASTC/BCn blocks for out-of-band decoding). The on-disk file will
    contain compressed bytes, NOT a viewable image.

    `out_path` must be an absolute path the qrenderdoc process can write to
    (typically inside the workspace tmp directory). Returns metadata only:
    `width`, `height`, `format` (source GPU format), `data_length`,
    `encoding`, and the `out_path` we wrote to.
    """
    params: dict = {
        "resource_id": resource_id,
        "out_path": out_path,
        "mip": mip,
        "slice": slice,
        "sample": sample,
        "encoding": "raw" if raw else "png",
    }
    if depth_slice is not None:
        params["depth_slice"] = depth_slice
    res = bridge.call("replay.get_texture_data", params)
    return {
        "resource_id": res.get("resourceId"),
        "width": res.get("width"),
        "height": res.get("height"),
        "depth": res.get("depth"),
        "mip": res.get("mip"),
        "slice": res.get("slice"),
        "sample": res.get("sample"),
        "depth_slice": res.get("depthSlice"),
        "format": res.get("format"),
        "is_3d": res.get("is3d"),
        "encoding": res.get("encoding"),
        "out_path": res.get("outPath"),
        "data_length": res.get("dataLength"),
    }


# ---------------------------------------------------------------------------
# shader edit/replace + pixel debug + pixel history


@mcp.tool
def replace_shader_source(
    original_shader_id: str,
    source: str,
    entry_point: str,
    stage: Literal["vertex", "hull", "domain", "geometry", "pixel", "compute"],
    encoding: Literal[
        "glsl", "hlsl", "spirv", "spirvasm", "opengl_spirv", "dxbc", "dxil", "slang"
    ] = "glsl",
) -> dict:
    """Compile `source` and hot-swap it in for `original_shader_id` in the
    running replay.

    !!! DANGER on remote replay (adb / network) !!!
      A mismatched call (wrong RT output channel count, bad GLSL, wrong stage)
      will permanently drop the remote replay connection on most drivers and
      RenderDoc will require a FULL RESTART (closing the capture is not enough
      and reconnecting from the GUI does not work). Follow the workflow below
      strictly.

    Required workflow:
      1. `select_event(target_event_id)` so the UI cache is on the draw whose
         shader you want to edit.
      2. `get_pipeline_state(target_event_id)` -> read `renderTargets[0].format`.
         The shader output type MUST match the RT channel count exactly:
         R32G32_FLOAT -> `vec2`, R8G8B8A8_UNORM/R*RGBA* -> `vec4`,
         single-channel -> `float`, etc.
      3. `get_shader_info(target_event_id, stage)` -> read the shader text from
         returned `out_path` as the starting source.
      4. Edit and call this tool with the same `entry_point` as reported by
         `get_shader_info`. If `ok=false`, read `errors`; if `ok=true`, all
         subsequent replays use the patched shader.
      5. To see the effect: re-fetch RT data via `get_texture_data` on the
         bound RT, or `select_event` + `get_pipeline_state` to inspect.
      6. When done call `revert_shader_replacement` with both ids.

    `encoding` must be supported by the driver (most Vulkan captures take
    `glsl` / `spirv`; HLSL works on D3D11/12). Returns `new_shader_id` on
    success so you can pass it back into revert for clean cleanup.
    """
    return bridge.call(
        "replay.replace_shader_source",
        {
            "original_shader_id": original_shader_id,
            "source": source,
            "entry_point": entry_point,
            "encoding": encoding,
            "stage": stage,
        },
    )


@mcp.tool
def revert_shader_replacement(
    original_shader_id: str, new_shader_id: str | None = None
) -> dict:
    """Undo a previous `replace_shader_source` call.

    Pass the same `original_shader_id` you replaced. If you also pass the
    `new_shader_id` you got back from the replace call, the compiled shader
    binary is freed; otherwise it lingers until the capture is closed (which
    cleans everything up anyway).
    """
    params: dict = {"original_shader_id": original_shader_id}
    if new_shader_id is not None:
        params["new_shader_id"] = new_shader_id
    return bridge.call("replay.revert_shader_replacement", params)


@mcp.tool
def debug_pixel(
    event_id: int,
    x: int,
    y: int,
    sample: int | None = None,
    primitive: int | None = None,
    view: int | None = None,
) -> dict:
    """Run the shader debugger for pixel (x, y) at `event_id`.

    Returns the *initial* debug state: input attributes, constant block values,
    bound resource bindpoints, sampler bindpoints. Enough to spot the common
    bugs (wrong uniform, wrong vertex interpolation, wrong texture binding)
    without needing to step through every instruction.

    Requires the driver to support shader debugging (`shaderDebugging` in
    `get_capture_status().api_properties` would be true; on remote replay
    this depends on the target device's driver).

    Optional inputs (all default to "any"):
      - `sample`: which multisample sample to debug (only relevant for MSAA RT)
      - `primitive`: which primitive index, if multiple primitives cover (x,y)
      - `view`: which multiview/layered view
    """
    params: dict = {"event_id": event_id, "x": x, "y": y}
    if sample is not None:
        params["sample"] = sample
    if primitive is not None:
        params["primitive"] = primitive
    if view is not None:
        params["view"] = view
    return bridge.call("replay.debug_pixel", params)


@mcp.tool
def pixel_history(
    resource_id: str,
    x: int,
    y: int,
    event_id: int | None = None,
    mip: int = 0,
    slice: int = 0,
    sample: int = 0,
) -> dict:
    """Trace every event that touched pixel (x, y) of `resource_id` up to
    `event_id` (or the current event).

    Each entry tells you whether the fragment passed depth/stencil/scissor/
    discard, and what the texel value was before/during/after the write. This
    is the bread-and-butter "why is my pixel this color" tool.

    Requires `pixelHistory` capability from the driver. Typical use:
      1. From `get_pipeline_state(some_event_id)` find a render target id.
      2. Call this with that target id + screen coords.
      3. Walk the returned `modifications` array - the last entry with
         `passed=true` is the event that wrote the final pixel color.
    """
    params: dict = {"resource_id": resource_id, "x": x, "y": y,
                    "mip": mip, "slice": slice, "sample": sample}
    if event_id is not None:
        params["event_id"] = event_id
    return bridge.call("replay.pixel_history", params)


@mcp.tool
def get_frame_overview(
    out_path: str,
    eid_min: int = 0,
    eid_max: int = -1,
    stride: int = 1,
    thumb_size: int = 192,
    output: str = "color",
    max_thumbs: int = 500,
) -> dict:
    """Generate a 'film-strip' visualisation of the whole frame: for every
    Drawcall action in the requested range, snapshot what the bound colour
    (or depth) target looks like *after* that draw, scale to `thumb_size`,
    burn the eid on top, and pack everything into one grid PNG. A sidecar
    JSON next to the PNG holds per-thumbnail metadata (eid, name, shader
    ids, viewport, etc.) in row-major order matching the grid.

    Use this when you need to answer "which draw is painting X?" without
    inspecting hundreds of draws one by one: read the PNG, find the cell
    where X first appears, the burned-in eid on that cell is your answer.

    Args:
      out_path:   absolute path for the grid PNG. The JSON sidecar is
                  written with the same basename and `.json` extension.
      eid_min:    inclusive lower bound on eids to include.
      eid_max:    inclusive upper bound on eids. `-1` (default) means no
                  upper bound (run to end of frame).
      stride:     keep every Nth Drawcall (1 = keep all). Use a larger
                  stride for a quick coarse pass over giant frames, then
                  narrow with eid_min/eid_max.
      thumb_size: pixel size of each (square) cell. 192 is the sweet spot
                  for burned-in eid legibility; 128 is denser but the
                  numerals get hard to read; 256 is overkill.
      output:     "color" (default, shows draw output as you'd see it in
                  the Texture Viewer) or "depth" (snapshots the depth
                  target, auto-remapped via GetMinMax so the near/far
                  range fills 0-255 instead of being all-white).
      max_thumbs: safety cap. Bigger frames will be truncated rather than
                  hang for half an hour on remote replay.

    NOTE: this command is SLOW (~80ms SetFrameEvent + ~50ms SaveTexture per
    draw on adb remote replay -> minutes for a full frame). The Python
    client bumps its socket timeout to 600s when calling it. Tighten the
    range or raise stride if you don't need every draw.

    Returns a tiny metadata dict (paths + grid shape + counts), no image
    bytes. Read the PNG / JSON from disk after the call returns.
    """
    params: dict = {
        "out_path": out_path,
        "eid_min": eid_min,
        "eid_max": eid_max,
        "stride": stride,
        "thumb_size": thumb_size,
        "output": output,
        "max_thumbs": max_thumbs,
    }
    # Long-running: SetFrameEvent + SaveTexture per draw on adb remote
    # replay can easily run for minutes. Disable the per-call socket
    # timeout entirely for this one tool.
    res = bridge.call("replay.get_frame_overview", params, timeout=0)
    return {
        "out_path": res.get("outPath"),
        "json_path": res.get("jsonPath"),
        "thumb_size": res.get("thumbSize"),
        "cols": res.get("cols"),
        "rows": res.get("rows"),
        "count": res.get("count"),
        "output": res.get("output"),
        "total_draw_actions": res.get("totalDrawActions"),
    }


# ---------------------------------------------------------------------------
# entrypoint


def main() -> None:
    mcp.run()


if __name__ == "__main__":
    main()
