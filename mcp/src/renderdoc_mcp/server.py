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


@mcp.tool
def find_draws_by_shader(
    shader_name: str,
    stage: Literal["vertex", "hull", "domain", "geometry", "pixel", "compute"] | None = None,
) -> dict:
    """Find draw calls whose bound shader entry-point or debug name contains `shader_name`."""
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
            # also try the resource debug name
            try:
                rid = stage_info.get("resourceId", "")
                nm = bridge.call("ctx.get_resource_name", {"resource_id": rid}).get("name", "")
                if nm and needle in nm.lower():
                    matches.append({"event_id": eid, "name": a.get("name"),
                                    "match_reason": f"{s} name: '{nm}'"})
                    break
            except BridgeError:
                pass
    return {"matches": matches, "scanned_draws": len(draws), "total_matches": len(matches)}


@mcp.tool
def find_draws_by_texture(texture_name: str) -> dict:
    """Find draw calls that bind a texture whose debug name contains `texture_name`."""
    draws = _get_draw_actions()
    matches: list[dict] = []
    needle = texture_name.lower()

    for a in draws:
        eid = a.get("eventId")
        matched = False
        for s in _SHADER_STAGES:
            try:
                desc = bridge.call("replay.get_used_descriptors",
                                   {"event_id": eid, "stage": s, "category": "all"})
            except BridgeError:
                continue
            for kind in ("readOnly", "readWrite"):
                for d in desc.get(kind, []):
                    rid = (d.get("descriptor") or {}).get("resource")
                    if not rid:
                        continue
                    try:
                        nm = bridge.call("ctx.get_resource_name", {"resource_id": rid}).get("name", "")
                    except BridgeError:
                        nm = ""
                    if nm and needle in nm.lower():
                        matches.append({"event_id": eid, "name": a.get("name"),
                                        "match_reason": f"{s} {kind}: '{nm}'"})
                        matched = True
                        break
                if matched:
                    break
            if matched:
                break
        if matched:
            continue

        # render targets
        summary = bridge.call("replay.get_pipeline_summary", {"event_id": eid})
        for rt in summary.get("renderTargets", []):
            rid = rt.get("resourceId")
            try:
                nm = bridge.call("ctx.get_resource_name", {"resource_id": rid}).get("name", "")
            except BridgeError:
                nm = ""
            if nm and needle in nm.lower():
                matches.append({"event_id": eid, "name": a.get("name"),
                                "match_reason": f"RenderTarget[{rt.get('index')}]: '{nm}'"})
                break

    return {"matches": matches, "scanned_draws": len(draws), "total_matches": len(matches)}


@mcp.tool
def find_draws_by_resource(resource_id: str) -> dict:
    """Find draw calls that reference an exact resource id (e.g. 'ResourceId::12345')."""
    target_num = _extract_numeric_id(resource_id)
    draws = _get_draw_actions()
    matches: list[dict] = []

    for a in draws:
        eid = a.get("eventId")
        reason = None
        summary = bridge.call("replay.get_pipeline_summary", {"event_id": eid})
        # shaders
        for s, info in (summary.get("shaders") or {}).items():
            try:
                if _extract_numeric_id(info.get("resourceId", "")) == target_num:
                    reason = f"{s} shader"
                    break
            except ValueError:
                pass
        # render targets
        if not reason:
            for rt in summary.get("renderTargets", []):
                if _extract_numeric_id(rt.get("resourceId", "")) == target_num:
                    reason = f"RenderTarget[{rt.get('index')}]"
                    break
        # depth target
        if not reason:
            dt = summary.get("depthTarget")
            if dt:
                try:
                    if _extract_numeric_id(dt.get("resource", "")) == target_num:
                        reason = "DepthTarget"
                except ValueError:
                    pass
        # SRV/UAV
        if not reason:
            for s in _SHADER_STAGES:
                try:
                    desc = bridge.call("replay.get_used_descriptors",
                                       {"event_id": eid, "stage": s, "category": "all"})
                except BridgeError:
                    continue
                done = False
                for kind, label in (("readOnly", "SRV"), ("readWrite", "UAV")):
                    for d in desc.get(kind, []):
                        rid = (d.get("descriptor") or {}).get("resource")
                        if not rid:
                            continue
                        try:
                            if _extract_numeric_id(rid) == target_num:
                                reason = f"{s} {label} slot {d.get('index')}"
                                done = True
                                break
                        except ValueError:
                            pass
                    if done:
                        break
                if done:
                    break
        if reason:
            matches.append({"event_id": eid, "name": a.get("name"), "match_reason": reason})

    return {"matches": matches, "scanned_draws": len(draws), "total_matches": len(matches)}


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
    """Shader resource id, entry point, disassembly, constant block / resource binding metadata."""
    refl = bridge.call("replay.get_shader_reflection", {"event_id": event_id, "stage": stage})
    info = {
        "resource_id": refl.get("resourceId"),
        "entry_point": refl.get("entryPoint"),
        "stage": stage,
        "encoding": refl.get("encoding"),
        "constant_buffers": refl.get("constantBlocks", []),
        "resources": [
            *[{**r, "access": "ReadOnly"} for r in refl.get("readOnlyResources", [])],
            *[{**r, "access": "ReadWrite"} for r in refl.get("readWriteResources", [])],
        ],
    }
    try:
        disasm = bridge.call("replay.disassemble_shader", {"event_id": event_id, "stage": stage})
        info["disassembly"] = disasm.get("disassembly", "")
        info["disassembly_target"] = disasm.get("target")
    except BridgeError as e:
        info["disassembly_error"] = str(e)
    return info


# ---------------------------------------------------------------------------
# resource data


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
    mip: int = 0,
    slice: int = 0,
    sample: int = 0,
    depth_slice: int | None = None,
) -> dict:
    """Read texture pixel data. Returns base64-encoded bytes + dimensions at the chosen mip."""
    params: dict = {"resource_id": resource_id, "mip": mip, "slice": slice, "sample": sample}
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
        "data_length": res.get("dataLength"),
        "content_base64": res.get("contentBase64"),
    }


# ---------------------------------------------------------------------------
# entrypoint


def main() -> None:
    mcp.run()


if __name__ == "__main__":
    main()
