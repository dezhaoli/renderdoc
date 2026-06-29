/******************************************************************************
 * The MIT License (MIT)
 *
 * Copyright (c) 2026 RenderDoc MCP Bridge contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 ******************************************************************************/

// Command handlers for the MCP automation bridge. All handlers run on the Qt
// UI thread and read CaptureContext-cached state directly (no BlockInvoke);
// large data / replay-thread work is deferred to a later milestone.

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QSet>
#include <QVector>
#include "Code/Interface/RemoteHost.h"
#include "Code/QRDUtils.h"
#include "AutomationBridge.h"
#include "BridgeJson.h"
#include "BridgeProtocol.h"

namespace
{
// Walk the action tree depth-first and emit a flat list of {eventId, name,
// depth, drawIndex, hasChildren}. Names come from ActionDescription::GetName
// which falls back to the structured-data chunk name when there's no custom
// label.
void flattenActions(const rdcarray<ActionDescription> &actions, const SDFile &sdfile, int depth,
                    QJsonArray &out)
{
  for(const ActionDescription &a : actions)
  {
    QJsonObject obj;
    obj.insert(QStringLiteral("eventId"), (qint64)a.eventId);
    // rdcstr → QString via its implicit operator QString(); ToQStr would
    // require a StringConverter<rdcstr> specialization that isn't linked in.
    obj.insert(QStringLiteral("name"), QString(a.GetName(sdfile)));
    obj.insert(QStringLiteral("depth"), depth);
    obj.insert(QStringLiteral("drawIndex"), (qint64)a.drawIndex);
    obj.insert(QStringLiteral("flags"), (qint64)(uint32_t)a.flags);
    obj.insert(QStringLiteral("hasChildren"), !a.children.empty());
    out.append(obj);

    if(!a.children.empty())
      flattenActions(a.children, sdfile, depth + 1, out);
  }
}

// Best-effort summary of one shader stage: bound shader resource and entry
// point. Returns an empty object when nothing is bound at that stage.
QJsonObject shaderSummary(const PipeState &pipe, ShaderStage stage)
{
  ResourceId sid = pipe.GetShader(stage);
  if(sid == ResourceId())
    return QJsonObject();

  QJsonObject obj;
  obj.insert(QStringLiteral("resourceId"), ToQStr(sid));
  obj.insert(QStringLiteral("entryPoint"), QString(pipe.GetShaderEntryPoint(stage)));
  return obj;
}
}    // namespace

bool AutomationBridge::cmd_ping(const QJsonObject & /*params*/, QJsonValue &result,
                                int & /*errCode*/, QString & /*errMsg*/)
{
  QJsonObject obj;
  obj.insert(QStringLiteral("pong"), true);
  obj.insert(QStringLiteral("version"), QStringLiteral(RDMCP_BRIDGE_VERSION));
  obj.insert(QStringLiteral("pid"), (qint64)QCoreApplication::applicationPid());
  result = obj;
  return true;
}

bool AutomationBridge::cmd_get_capabilities(const QJsonObject & /*params*/, QJsonValue &result,
                                            int & /*errCode*/, QString & /*errMsg*/)
{
  QJsonArray cmds;
  cmds.append(QStringLiteral("ping"));
  cmds.append(QStringLiteral("get_capabilities"));
  cmds.append(QStringLiteral("get_capture_status"));
  cmds.append(QStringLiteral("list_actions"));
  cmds.append(QStringLiteral("select_event"));
  cmds.append(QStringLiteral("get_pipeline_state"));
  cmds.append(QStringLiteral("replay.get_api_properties"));
  cmds.append(QStringLiteral("replay.get_root_actions"));
  cmds.append(QStringLiteral("replay.set_frame_event"));
  cmds.append(QStringLiteral("ctx.get_action"));
  cmds.append(QStringLiteral("replay.get_pipeline_summary"));
  cmds.append(QStringLiteral("replay.get_used_descriptors"));
  cmds.append(QStringLiteral("replay.get_shader_reflection"));
  cmds.append(QStringLiteral("replay.disassemble_shader"));
  cmds.append(QStringLiteral("replay.get_cbuffer_contents"));
  cmds.append(QStringLiteral("replay.get_textures"));
  cmds.append(QStringLiteral("replay.get_buffers"));
  cmds.append(QStringLiteral("replay.get_texture_data"));
  cmds.append(QStringLiteral("replay.get_buffer_data"));
  cmds.append(QStringLiteral("replay.fetch_counters"));
  cmds.append(QStringLiteral("ctx.get_resource_name"));
  cmds.append(QStringLiteral("gui.load_capture"));
  cmds.append(QStringLiteral("replay.scan_draws"));

  QJsonObject obj;
  obj.insert(QStringLiteral("version"), QStringLiteral(RDMCP_BRIDGE_VERSION));
  obj.insert(QStringLiteral("commands"), cmds);
  result = obj;
  return true;
}

bool AutomationBridge::cmd_get_capture_status(const QJsonObject & /*params*/, QJsonValue &result,
                                              int & /*errCode*/, QString & /*errMsg*/)
{
  QJsonObject obj;
  obj.insert(QStringLiteral("loaded"), m_Ctx.IsCaptureLoaded());
  obj.insert(QStringLiteral("loading"), m_Ctx.IsCaptureLoading());
  obj.insert(QStringLiteral("local"), m_Ctx.IsCaptureLocal());
  obj.insert(QStringLiteral("temporary"), m_Ctx.IsCaptureTemporary());

  // Remote replay context, independent of whether a capture is currently
  // loaded. Lets the client tell apart "local replay" from "remote replay"
  // and report which host is in use (e.g. an adb:SERIAL android device).
  QJsonObject remote;
  RemoteHost cur = m_Ctx.Replay().CurrentRemote();
  const bool connected = cur.IsValid() && cur.IsConnected();
  remote.insert(QStringLiteral("connected"), connected);
  if(cur.IsValid())
  {
    remote.insert(QStringLiteral("hostname"), QString(cur.Hostname()));
    remote.insert(QStringLiteral("name"), QString(cur.Name()));
    remote.insert(QStringLiteral("serverRunning"), cur.IsServerRunning());
    remote.insert(QStringLiteral("busy"), cur.IsBusy());
    remote.insert(QStringLiteral("versionMismatch"), cur.IsVersionMismatch());
  }
  obj.insert(QStringLiteral("remote"), remote);

  if(m_Ctx.IsCaptureLoaded())
  {
    obj.insert(QStringLiteral("file"), QString(m_Ctx.GetCaptureFilename()));
    obj.insert(QStringLiteral("eventId"), (qint64)m_Ctx.CurEvent());
    obj.insert(QStringLiteral("selectedEventId"), (qint64)m_Ctx.CurSelectedEvent());

    const APIProperties &api = m_Ctx.APIProps();
    obj.insert(QStringLiteral("api"), ToQStr(api.pipelineType));
    obj.insert(QStringLiteral("localRenderer"), ToQStr(api.localRenderer));

    const FrameDescription &fi = m_Ctx.FrameInfo();
    obj.insert(QStringLiteral("frameNumber"), (qint64)fi.frameNumber);
  }

  result = obj;
  return true;
}

bool AutomationBridge::cmd_list_actions(const QJsonObject & /*params*/, QJsonValue &result,
                                        int &errCode, QString &errMsg)
{
  if(!m_Ctx.IsCaptureLoaded())
  {
    errCode = RDMCP_ERR_NO_CAPTURE;
    errMsg = lit("no capture loaded");
    return false;
  }

  QJsonArray arr;
  flattenActions(m_Ctx.CurRootActions(), m_Ctx.GetStructuredFile(), 0, arr);

  QJsonObject obj;
  obj.insert(QStringLiteral("actions"), arr);
  obj.insert(QStringLiteral("count"), arr.size());
  result = obj;
  return true;
}

bool AutomationBridge::cmd_select_event(const QJsonObject &params, QJsonValue &result, int &errCode,
                                        QString &errMsg)
{
  if(!m_Ctx.IsCaptureLoaded())
  {
    errCode = RDMCP_ERR_NO_CAPTURE;
    errMsg = lit("no capture loaded");
    return false;
  }

  if(!params.contains(QStringLiteral("event_id")))
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("missing 'event_id'");
    return false;
  }

  uint32_t eid = (uint32_t)params.value(QStringLiteral("event_id")).toVariant().toLongLong();

  // We're already on the UI thread (Qt event loop dispatched onClientReadyRead
  // here), so SetEventID can be called directly. force=true to also propagate
  // when the requested event matches the current one.
  m_Ctx.SetEventID({}, eid, eid, true);

  QJsonObject obj;
  obj.insert(QStringLiteral("ok"), true);
  obj.insert(QStringLiteral("eventId"), (qint64)m_Ctx.CurEvent());
  obj.insert(QStringLiteral("selectedEventId"), (qint64)m_Ctx.CurSelectedEvent());
  result = obj;
  return true;
}

bool AutomationBridge::cmd_get_pipeline_state(const QJsonObject & /*params*/, QJsonValue &result,
                                              int &errCode, QString &errMsg)
{
  if(!m_Ctx.IsCaptureLoaded())
  {
    errCode = RDMCP_ERR_NO_CAPTURE;
    errMsg = lit("no capture loaded");
    return false;
  }

  const PipeState &pipe = m_Ctx.CurPipelineState();
  const APIProperties &api = m_Ctx.APIProps();

  QJsonObject obj;
  obj.insert(QStringLiteral("api"), ToQStr(api.pipelineType));
  obj.insert(QStringLiteral("eventId"), (qint64)m_Ctx.CurEvent());
  obj.insert(QStringLiteral("pipelineObject"), ToQStr(pipe.GetGraphicsPipelineObject()));

  QJsonObject stages;
  stages.insert(QStringLiteral("vertex"), shaderSummary(pipe, ShaderStage::Vertex));
  stages.insert(QStringLiteral("hull"), shaderSummary(pipe, ShaderStage::Hull));
  stages.insert(QStringLiteral("domain"), shaderSummary(pipe, ShaderStage::Domain));
  stages.insert(QStringLiteral("geometry"), shaderSummary(pipe, ShaderStage::Geometry));
  stages.insert(QStringLiteral("pixel"), shaderSummary(pipe, ShaderStage::Pixel));
  stages.insert(QStringLiteral("compute"), shaderSummary(pipe, ShaderStage::Compute));
  obj.insert(QStringLiteral("shaders"), stages);

  result = obj;
  return true;
}

bool AutomationBridge::cmd_replay_get_api_properties(const QJsonObject & /*params*/,
                                                     QJsonValue &result, int &errCode,
                                                     QString &errMsg)
{
  // P0 verification command: prove the BlockInvoke scaffolding works
  // end-to-end. Equivalent to ctx.APIProps() (UI cache) but deliberately goes
  // through the replay thread so the threading hop is exercised.
  QJsonObject obj;

  bool ok = replayInvoke(errCode, errMsg, [&obj](IReplayController *r) {
    APIProperties p = r->GetAPIProperties();
    obj.insert(QStringLiteral("pipelineType"), ToQStr(p.pipelineType));
    obj.insert(QStringLiteral("localRenderer"), ToQStr(p.localRenderer));
    obj.insert(QStringLiteral("vendor"), ToQStr(p.vendor));
    obj.insert(QStringLiteral("remoteReplay"), p.remoteReplay);
    obj.insert(QStringLiteral("degraded"), p.degraded);
    obj.insert(QStringLiteral("shaderDebugging"), p.shaderDebugging);
    obj.insert(QStringLiteral("pixelHistory"), p.pixelHistory);
    obj.insert(QStringLiteral("rgpCapture"), p.rgpCapture);
  });

  if(!ok)
    return false;

  result = obj;
  return true;
}

namespace
{
// Stringify ActionFlags as a list of set-bit names. Mirrors the existing
// RenderDocMCP Python Serializers.serialize_flags so downstream code doesn't
// need to change behaviour.
QJsonArray actionFlagsToArray(ActionFlags f)
{
  QJsonArray arr;
  struct Entry
  {
    ActionFlags bit;
    const char *name;
  };
  static const Entry kEntries[] = {
      {ActionFlags::Clear, "Clear"},
      {ActionFlags::Drawcall, "Drawcall"},
      {ActionFlags::Dispatch, "Dispatch"},
      {ActionFlags::MeshDispatch, "MeshDispatch"},
      {ActionFlags::CmdList, "CmdList"},
      {ActionFlags::SetMarker, "SetMarker"},
      {ActionFlags::PushMarker, "PushMarker"},
      {ActionFlags::PopMarker, "PopMarker"},
      {ActionFlags::Present, "Present"},
      {ActionFlags::MultiAction, "MultiAction"},
      {ActionFlags::Copy, "Copy"},
      {ActionFlags::Resolve, "Resolve"},
      {ActionFlags::GenMips, "GenMips"},
      {ActionFlags::PassBoundary, "PassBoundary"},
      {ActionFlags::DispatchRay, "DispatchRay"},
      {ActionFlags::BuildAccStruct, "BuildAccStruct"},
      {ActionFlags::Indexed, "Indexed"},
      {ActionFlags::Instanced, "Instanced"},
      {ActionFlags::Auto, "Auto"},
      {ActionFlags::Indirect, "Indirect"},
      {ActionFlags::ClearColor, "ClearColor"},
      {ActionFlags::ClearDepthStencil, "ClearDepthStencil"},
      {ActionFlags::BeginPass, "BeginPass"},
      {ActionFlags::EndPass, "EndPass"},
      {ActionFlags::CommandBufferBoundary, "CommandBufferBoundary"},
  };
  for(const Entry &e : kEntries)
  {
    if(bool(f & e.bit))
      arr.append(QString::fromUtf8(e.name));
  }
  return arr;
}

// Common action serialiser. Used by replay.get_root_actions (recursive) and
// ctx.get_action (single, no children expansion needed unless requested).
QJsonObject serializeAction(const ActionDescription &a, const SDFile &sdfile, bool recurse)
{
  QJsonObject obj;
  obj.insert(QStringLiteral("eventId"), (qint64)a.eventId);
  obj.insert(QStringLiteral("actionId"), (qint64)a.actionId);
  obj.insert(QStringLiteral("name"), QString(a.GetName(sdfile)));
  obj.insert(QStringLiteral("flags"), actionFlagsToArray(a.flags));
  obj.insert(QStringLiteral("numIndices"), (qint64)a.numIndices);
  obj.insert(QStringLiteral("numInstances"), (qint64)a.numInstances);
  obj.insert(QStringLiteral("baseVertex"), (qint64)a.baseVertex);
  obj.insert(QStringLiteral("vertexOffset"), (qint64)a.vertexOffset);
  obj.insert(QStringLiteral("indexOffset"), (qint64)a.indexOffset);
  obj.insert(QStringLiteral("instanceOffset"), (qint64)a.instanceOffset);
  obj.insert(QStringLiteral("drawIndex"), (qint64)a.drawIndex);

  // Outputs - only emit non-null entries to keep payloads small for the
  // typical case (most actions only write to RT0).
  QJsonArray outputs;
  for(int i = 0; i < (int)a.outputs.count(); i++)
  {
    if(a.outputs[i] != ResourceId())
    {
      QJsonObject o;
      o.insert(QStringLiteral("index"), i);
      o.insert(QStringLiteral("resourceId"), mcp::jsonResourceId(a.outputs[i]));
      outputs.append(o);
    }
  }
  obj.insert(QStringLiteral("outputs"), outputs);

  if(a.depthOut != ResourceId())
    obj.insert(QStringLiteral("depthOut"), mcp::jsonResourceId(a.depthOut));

  if(recurse && !a.children.empty())
  {
    QJsonArray children;
    for(const ActionDescription &c : a.children)
      children.append(serializeAction(c, sdfile, true));
    obj.insert(QStringLiteral("children"), children);
  }
  else
  {
    // Always emit hasChildren so clients can decide whether to recurse via
    // ctx.get_action(eid) later.
    obj.insert(QStringLiteral("hasChildren"), !a.children.empty());
  }

  return obj;
}
}    // namespace

bool AutomationBridge::cmd_replay_get_root_actions(const QJsonObject & /*params*/,
                                                   QJsonValue &result, int &errCode,
                                                   QString &errMsg)
{
  // Returns the full root action tree. Filtering / flattening is left to the
  // Python MCP layer (mirrors RenderDocMCP Serializers.serialize_actions).
  QJsonArray arr;

  bool ok = replayInvoke(errCode, errMsg, [&arr, this](IReplayController *r) {
    const rdcarray<ActionDescription> &roots = r->GetRootActions();
    const SDFile &sdfile = m_Ctx.GetStructuredFile();
    for(const ActionDescription &a : roots)
      arr.append(serializeAction(a, sdfile, true));
  });

  if(!ok)
    return false;

  QJsonObject obj;
  obj.insert(QStringLiteral("actions"), arr);
  obj.insert(QStringLiteral("count"), arr.size());
  result = obj;
  return true;
}

bool AutomationBridge::cmd_replay_set_frame_event(const QJsonObject &params, QJsonValue &result,
                                                  int &errCode, QString &errMsg)
{
  qint64 eid = 0;
  if(!mcp::requireInt(params, QStringLiteral("event_id"), eid, errCode, errMsg))
    return false;

  // 'force' defaults to false to match IReplayController::SetFrameEvent's
  // common GUI usage (force=true is for cases like re-loading a capture).
  bool force = params.value(QStringLiteral("force")).toBool(false);

  bool ok = replayInvoke(errCode, errMsg, [eid, force](IReplayController *r) {
    r->SetFrameEvent((uint32_t)eid, force);
  });
  if(!ok)
    return false;

  QJsonObject obj;
  obj.insert(QStringLiteral("ok"), true);
  obj.insert(QStringLiteral("eventId"), eid);
  result = obj;
  return true;
}

bool AutomationBridge::cmd_ctx_get_action(const QJsonObject &params, QJsonValue &result,
                                          int &errCode, QString &errMsg)
{
  if(!m_Ctx.IsCaptureLoaded())
  {
    errCode = RDMCP_ERR_NO_CAPTURE;
    errMsg = lit("no capture loaded");
    return false;
  }

  qint64 eid = 0;
  if(!mcp::requireInt(params, QStringLiteral("event_id"), eid, errCode, errMsg))
    return false;

  // ctx.GetAction is a UI-thread synchronous lookup, no replay invoke needed.
  const ActionDescription *a = m_Ctx.GetAction((uint32_t)eid);
  if(!a)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = QStringLiteral("no action at event_id=%1").arg(eid);
    return false;
  }

  result = serializeAction(*a, m_Ctx.GetStructuredFile(), false);
  return true;
}

// ============================================================================
// P2: pipeline / shader / resource introspection
// ============================================================================

namespace
{
QJsonValue serializeDescriptor(const Descriptor &d)
{
  QJsonObject obj;
  obj.insert(QStringLiteral("type"), ToQStr(d.type));
  obj.insert(QStringLiteral("resource"), mcp::jsonResourceId(d.resource));
  if(d.view != ResourceId())
    obj.insert(QStringLiteral("view"), mcp::jsonResourceId(d.view));
  if(d.format.type != ResourceFormatType::Undefined)
    obj.insert(QStringLiteral("format"), QString(d.format.Name()));
  if(d.byteOffset != 0)
    obj.insert(QStringLiteral("byteOffset"), (qint64)d.byteOffset);
  if(d.byteSize != 0)
    obj.insert(QStringLiteral("byteSize"), (qint64)d.byteSize);
  if(d.firstMip != 0)
    obj.insert(QStringLiteral("firstMip"), d.firstMip);
  if(d.numMips != 1)
    obj.insert(QStringLiteral("numMips"), d.numMips);
  if(d.firstSlice != 0)
    obj.insert(QStringLiteral("firstSlice"), d.firstSlice);
  if(d.numSlices != 1)
    obj.insert(QStringLiteral("numSlices"), d.numSlices);
  if(d.textureType != TextureType::Unknown)
    obj.insert(QStringLiteral("textureType"), ToQStr(d.textureType));
  return obj;
}

QJsonValue serializeSamplerDescriptor(const SamplerDescriptor &s)
{
  QJsonObject obj;
  obj.insert(QStringLiteral("object"), mcp::jsonResourceId(s.object));
  obj.insert(QStringLiteral("addressU"), ToQStr(s.addressU));
  obj.insert(QStringLiteral("addressV"), ToQStr(s.addressV));
  obj.insert(QStringLiteral("addressW"), ToQStr(s.addressW));
  obj.insert(QStringLiteral("filter"), ToQStr(s.filter));
  obj.insert(QStringLiteral("compareFunction"), ToQStr(s.compareFunction));
  obj.insert(QStringLiteral("maxAnisotropy"), s.maxAnisotropy);
  obj.insert(QStringLiteral("minLOD"), s.minLOD);
  obj.insert(QStringLiteral("maxLOD"), s.maxLOD);
  obj.insert(QStringLiteral("mipBias"), s.mipBias);
  return obj;
}

QJsonValue serializeUsedDescriptor(const UsedDescriptor &u, bool isSampler)
{
  QJsonObject obj;
  obj.insert(QStringLiteral("stage"), ToQStr(u.access.stage));
  obj.insert(QStringLiteral("type"), ToQStr(u.access.type));
  obj.insert(QStringLiteral("index"), (qint64)u.access.index);
  obj.insert(QStringLiteral("arrayElement"), (qint64)u.access.arrayElement);
  if(isSampler)
    obj.insert(QStringLiteral("sampler"), serializeSamplerDescriptor(u.sampler));
  else
    obj.insert(QStringLiteral("descriptor"), serializeDescriptor(u.descriptor));
  return obj;
}

ShaderStage parseStage(const QString &s, bool &ok)
{
  ok = true;
  QString lo = s.toLower();
  if(lo == lit("vertex")) return ShaderStage::Vertex;
  if(lo == lit("hull")) return ShaderStage::Hull;
  if(lo == lit("domain")) return ShaderStage::Domain;
  if(lo == lit("geometry")) return ShaderStage::Geometry;
  if(lo == lit("pixel") || lo == lit("fragment")) return ShaderStage::Pixel;
  if(lo == lit("compute")) return ShaderStage::Compute;
  ok = false;
  return ShaderStage::Vertex;
}

QJsonValue serializeShaderResource(const ShaderResource &r)
{
  QJsonObject obj;
  obj.insert(QStringLiteral("name"), QString(r.name));
  obj.insert(QStringLiteral("descriptorType"), ToQStr(r.descriptorType));
  obj.insert(QStringLiteral("fixedBindNumber"), (qint64)r.fixedBindNumber);
  obj.insert(QStringLiteral("fixedBindSetOrSpace"), (qint64)r.fixedBindSetOrSpace);
  obj.insert(QStringLiteral("bindArraySize"), (qint64)r.bindArraySize);
  obj.insert(QStringLiteral("isReadOnly"), r.isReadOnly);
  obj.insert(QStringLiteral("isTexture"), r.isTexture);
  return obj;
}

QJsonValue serializeConstantBlock(const ConstantBlock &cb)
{
  QJsonObject obj;
  obj.insert(QStringLiteral("name"), QString(cb.name));
  obj.insert(QStringLiteral("fixedBindNumber"), (qint64)cb.fixedBindNumber);
  obj.insert(QStringLiteral("fixedBindSetOrSpace"), (qint64)cb.fixedBindSetOrSpace);
  obj.insert(QStringLiteral("bindArraySize"), (qint64)cb.bindArraySize);
  obj.insert(QStringLiteral("byteSize"), (qint64)cb.byteSize);
  obj.insert(QStringLiteral("variableCount"), (qint64)cb.variables.size());
  return obj;
}

QJsonValue serializeShaderVariable(const ShaderVariable &v)
{
  QJsonObject obj;
  obj.insert(QStringLiteral("name"), QString(v.name));
  obj.insert(QStringLiteral("type"), ToQStr(v.type));
  obj.insert(QStringLiteral("rows"), v.rows);
  obj.insert(QStringLiteral("columns"), v.columns);

  QJsonArray vals;
  int count = qMin((int)(v.rows * v.columns), 16);
  if(v.type == VarType::Float)
  {
    for(int i = 0; i < count; i++)
      vals.append(v.value.f32v[i]);
  }
  else if(v.type == VarType::SInt || v.type == VarType::SShort || v.type == VarType::SByte ||
          v.type == VarType::SLong)
  {
    for(int i = 0; i < count; i++)
      vals.append((qint64)v.value.s32v[i]);
  }
  else if(v.type == VarType::UInt || v.type == VarType::UShort || v.type == VarType::UByte ||
          v.type == VarType::ULong)
  {
    for(int i = 0; i < count; i++)
      vals.append((qint64)v.value.u32v[i]);
  }
  if(!vals.isEmpty())
    obj.insert(QStringLiteral("value"), vals);

  if(!v.members.empty())
  {
    QJsonArray members;
    for(const ShaderVariable &m : v.members)
      members.append(serializeShaderVariable(m));
    obj.insert(QStringLiteral("members"), members);
  }
  return obj;
}

QJsonValue serializeTextureDescription(const TextureDescription &t)
{
  QJsonObject obj;
  obj.insert(QStringLiteral("resourceId"), mcp::jsonResourceId(t.resourceId));
  obj.insert(QStringLiteral("type"), ToQStr(t.type));
  obj.insert(QStringLiteral("format"), QString(t.format.Name()));
  obj.insert(QStringLiteral("dimension"), (qint64)t.dimension);
  obj.insert(QStringLiteral("width"), (qint64)t.width);
  obj.insert(QStringLiteral("height"), (qint64)t.height);
  obj.insert(QStringLiteral("depth"), (qint64)t.depth);
  obj.insert(QStringLiteral("arraysize"), (qint64)t.arraysize);
  obj.insert(QStringLiteral("mips"), (qint64)t.mips);
  obj.insert(QStringLiteral("msSamp"), (qint64)t.msSamp);
  obj.insert(QStringLiteral("byteSize"), (qint64)t.byteSize);
  obj.insert(QStringLiteral("cubemap"), t.cubemap);
  obj.insert(QStringLiteral("creationFlags"), (qint64)(uint32_t)t.creationFlags);
  return obj;
}

QJsonValue serializeBufferDescription(const BufferDescription &b)
{
  QJsonObject obj;
  obj.insert(QStringLiteral("resourceId"), mcp::jsonResourceId(b.resourceId));
  obj.insert(QStringLiteral("length"), (qint64)b.length);
  obj.insert(QStringLiteral("creationFlags"), (qint64)(uint32_t)b.creationFlags);
  return obj;
}
}    // namespace

bool AutomationBridge::cmd_replay_get_pipeline_summary(const QJsonObject &params,
                                                       QJsonValue &result, int &errCode,
                                                       QString &errMsg)
{
  bool hasEid = params.contains(QStringLiteral("event_id"));
  qint64 eid = hasEid ? params.value(QStringLiteral("event_id")).toVariant().toLongLong() : 0;

  QJsonObject obj;
  bool ok = replayInvoke(errCode, errMsg, [&obj, hasEid, eid, this](IReplayController *r) {
    if(hasEid)
      r->SetFrameEvent((uint32_t)eid, true);

    APIProperties props = r->GetAPIProperties();
    const PipeState &pipe = m_Ctx.CurPipelineState();

    obj.insert(QStringLiteral("api"), ToQStr(props.pipelineType));
    obj.insert(QStringLiteral("eventId"), (qint64)m_Ctx.CurEvent());
    obj.insert(QStringLiteral("graphicsPipeline"),
               mcp::jsonResourceId(pipe.GetGraphicsPipelineObject()));
    obj.insert(QStringLiteral("computePipeline"),
               mcp::jsonResourceId(pipe.GetComputePipelineObject()));
    obj.insert(QStringLiteral("topology"), ToQStr(pipe.GetPrimitiveTopology()));

    QJsonObject shaders;
    const ShaderStage kStages[] = {ShaderStage::Vertex,   ShaderStage::Hull,
                                   ShaderStage::Domain,   ShaderStage::Geometry,
                                   ShaderStage::Pixel,    ShaderStage::Compute};
    const char *kStageNames[] = {"vertex", "hull", "domain", "geometry", "pixel", "compute"};
    for(size_t i = 0; i < sizeof(kStages) / sizeof(kStages[0]); i++)
    {
      ResourceId sid = pipe.GetShader(kStages[i]);
      if(sid != ResourceId())
      {
        QJsonObject s;
        s.insert(QStringLiteral("resourceId"), mcp::jsonResourceId(sid));
        s.insert(QStringLiteral("entryPoint"), QString(pipe.GetShaderEntryPoint(kStages[i])));
        shaders.insert(QString::fromLatin1(kStageNames[i]), s);
      }
    }
    obj.insert(QStringLiteral("shaders"), shaders);

    QJsonArray rts;
    rdcarray<Descriptor> outputs = pipe.GetOutputTargets();
    for(int i = 0; i < outputs.count(); i++)
    {
      if(outputs[i].resource != ResourceId())
      {
        QJsonObject o;
        o.insert(QStringLiteral("index"), i);
        o.insert(QStringLiteral("resourceId"), mcp::jsonResourceId(outputs[i].resource));
        if(outputs[i].format.type != ResourceFormatType::Undefined)
          o.insert(QStringLiteral("format"), QString(outputs[i].format.Name()));
        rts.append(o);
      }
    }
    obj.insert(QStringLiteral("renderTargets"), rts);

    Descriptor depth = pipe.GetDepthTarget();
    if(depth.resource != ResourceId())
      obj.insert(QStringLiteral("depthTarget"), serializeDescriptor(depth));

    QJsonArray viewports;
    for(uint32_t i = 0; i < 16; i++)
    {
      Viewport v = pipe.GetViewport(i);
      QJsonObject vp;
      vp.insert(QStringLiteral("index"), (qint64)i);
      vp.insert(QStringLiteral("x"), v.x);
      vp.insert(QStringLiteral("y"), v.y);
      vp.insert(QStringLiteral("width"), v.width);
      vp.insert(QStringLiteral("height"), v.height);
      vp.insert(QStringLiteral("minDepth"), v.minDepth);
      vp.insert(QStringLiteral("maxDepth"), v.maxDepth);
      vp.insert(QStringLiteral("enabled"), v.enabled);
      viewports.append(vp);
      if(!v.enabled)
        break;
    }
    obj.insert(QStringLiteral("viewports"), viewports);
  });
  if(!ok) return false;
  result = obj;
  return true;
}

bool AutomationBridge::cmd_replay_get_used_descriptors(const QJsonObject &params,
                                                       QJsonValue &result, int &errCode,
                                                       QString &errMsg)
{
  bool hasEid = params.contains(QStringLiteral("event_id"));
  qint64 eid = hasEid ? params.value(QStringLiteral("event_id")).toVariant().toLongLong() : 0;

  QString stageStr;
  if(!mcp::requireString(params, QStringLiteral("stage"), stageStr, errCode, errMsg))
    return false;
  bool stageOk = false;
  ShaderStage stage = parseStage(stageStr, stageOk);
  if(!stageOk)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("invalid stage: ") + stageStr;
    return false;
  }
  QString category = params.value(QStringLiteral("category")).toString(QStringLiteral("all"));
  bool onlyUsed = params.value(QStringLiteral("only_used")).toBool(false);

  QJsonArray ro, rw, samplers, cbufs;
  bool ok = replayInvoke(errCode, errMsg, [&](IReplayController *r) {
    if(hasEid)
      r->SetFrameEvent((uint32_t)eid, true);
    const PipeState &pipe = m_Ctx.CurPipelineState();
    if(category == lit("all") || category == lit("read_only") || category == lit("ro"))
      for(const UsedDescriptor &u : pipe.GetReadOnlyResources(stage, onlyUsed))
        ro.append(serializeUsedDescriptor(u, false));
    if(category == lit("all") || category == lit("read_write") || category == lit("rw"))
      for(const UsedDescriptor &u : pipe.GetReadWriteResources(stage, onlyUsed))
        rw.append(serializeUsedDescriptor(u, false));
    if(category == lit("all") || category == lit("samplers"))
      for(const UsedDescriptor &u : pipe.GetSamplers(stage, onlyUsed))
        samplers.append(serializeUsedDescriptor(u, true));
    if(category == lit("all") || category == lit("constant_blocks") || category == lit("cb"))
      for(const UsedDescriptor &u : pipe.GetConstantBlocks(stage, onlyUsed))
        cbufs.append(serializeUsedDescriptor(u, false));
  });
  if(!ok) return false;
  QJsonObject obj;
  obj.insert(QStringLiteral("readOnly"), ro);
  obj.insert(QStringLiteral("readWrite"), rw);
  obj.insert(QStringLiteral("samplers"), samplers);
  obj.insert(QStringLiteral("constantBlocks"), cbufs);
  result = obj;
  return true;
}

bool AutomationBridge::cmd_replay_get_shader_reflection(const QJsonObject &params,
                                                        QJsonValue &result, int &errCode,
                                                        QString &errMsg)
{
  bool hasEid = params.contains(QStringLiteral("event_id"));
  qint64 eid = hasEid ? params.value(QStringLiteral("event_id")).toVariant().toLongLong() : 0;
  QString stageStr;
  if(!mcp::requireString(params, QStringLiteral("stage"), stageStr, errCode, errMsg))
    return false;
  bool stageOk = false;
  ShaderStage stage = parseStage(stageStr, stageOk);
  if(!stageOk)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("invalid stage: ") + stageStr;
    return false;
  }

  QJsonObject obj;
  bool found = false;
  bool ok = replayInvoke(errCode, errMsg, [&](IReplayController *r) {
    if(hasEid)
      r->SetFrameEvent((uint32_t)eid, true);
    const PipeState &pipe = m_Ctx.CurPipelineState();
    const ShaderReflection *refl = pipe.GetShaderReflection(stage);
    if(!refl) return;
    found = true;
    obj.insert(QStringLiteral("resourceId"), mcp::jsonResourceId(refl->resourceId));
    obj.insert(QStringLiteral("entryPoint"), QString(refl->entryPoint));
    obj.insert(QStringLiteral("stage"), ToQStr(refl->stage));
    obj.insert(QStringLiteral("encoding"), ToQStr(refl->encoding));
    QJsonArray a;
    for(const ShaderResource &res : refl->readOnlyResources)
      a.append(serializeShaderResource(res));
    obj.insert(QStringLiteral("readOnlyResources"), a);
    QJsonArray b;
    for(const ShaderResource &res : refl->readWriteResources)
      b.append(serializeShaderResource(res));
    obj.insert(QStringLiteral("readWriteResources"), b);
    QJsonArray c;
    for(const ConstantBlock &cb : refl->constantBlocks)
      c.append(serializeConstantBlock(cb));
    obj.insert(QStringLiteral("constantBlocks"), c);
    QJsonArray samps;
    for(const ShaderSampler &s : refl->samplers)
    {
      QJsonObject sj;
      sj.insert(QStringLiteral("name"), QString(s.name));
      sj.insert(QStringLiteral("fixedBindNumber"), (qint64)s.fixedBindNumber);
      sj.insert(QStringLiteral("fixedBindSetOrSpace"), (qint64)s.fixedBindSetOrSpace);
      sj.insert(QStringLiteral("bindArraySize"), (qint64)s.bindArraySize);
      samps.append(sj);
    }
    obj.insert(QStringLiteral("samplers"), samps);
    if(refl->dispatchThreadsDimension[0] != 0)
    {
      QJsonArray dt;
      dt.append((qint64)refl->dispatchThreadsDimension[0]);
      dt.append((qint64)refl->dispatchThreadsDimension[1]);
      dt.append((qint64)refl->dispatchThreadsDimension[2]);
      obj.insert(QStringLiteral("dispatchThreadsDimension"), dt);
    }
  });
  if(!ok) return false;
  if(!found)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = QStringLiteral("no shader bound at stage '%1'").arg(stageStr);
    return false;
  }
  result = obj;
  return true;
}

bool AutomationBridge::cmd_replay_disassemble_shader(const QJsonObject &params, QJsonValue &result,
                                                     int &errCode, QString &errMsg)
{
  bool hasEid = params.contains(QStringLiteral("event_id"));
  qint64 eid = hasEid ? params.value(QStringLiteral("event_id")).toVariant().toLongLong() : 0;
  QString stageStr;
  if(!mcp::requireString(params, QStringLiteral("stage"), stageStr, errCode, errMsg))
    return false;
  bool stageOk = false;
  ShaderStage stage = parseStage(stageStr, stageOk);
  if(!stageOk)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("invalid stage: ") + stageStr;
    return false;
  }
  QString targetReq = params.value(QStringLiteral("target")).toString();

  QJsonObject obj;
  bool reflMissing = false, noTargets = false;
  bool ok = replayInvoke(errCode, errMsg, [&](IReplayController *r) {
    if(hasEid)
      r->SetFrameEvent((uint32_t)eid, true);
    const PipeState &pipe = m_Ctx.CurPipelineState();
    const ShaderReflection *refl = pipe.GetShaderReflection(stage);
    if(!refl) { reflMissing = true; return; }
    rdcarray<rdcstr> targets = r->GetDisassemblyTargets(true);
    if(targets.empty()) { noTargets = true; return; }
    rdcstr useTarget = targets[0];
    QJsonArray ta;
    for(const rdcstr &t : targets)
      ta.append(QString(t));
    if(!targetReq.isEmpty())
    {
      for(const rdcstr &t : targets)
      {
        if(QString(t).contains(targetReq, Qt::CaseInsensitive))
        {
          useTarget = t;
          break;
        }
      }
    }
    rdcstr disasm = r->DisassembleShader(pipe.GetGraphicsPipelineObject(), refl, useTarget);
    obj.insert(QStringLiteral("target"), QString(useTarget));
    obj.insert(QStringLiteral("targets"), ta);
    obj.insert(QStringLiteral("disassembly"), QString(disasm));
  });
  if(!ok) return false;
  if(reflMissing)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = QStringLiteral("no shader bound at stage '%1'").arg(stageStr);
    return false;
  }
  if(noTargets)
  {
    errCode = RDMCP_ERR_INTERNAL;
    errMsg = lit("no disassembly targets available");
    return false;
  }
  result = obj;
  return true;
}

bool AutomationBridge::cmd_replay_get_cbuffer_contents(const QJsonObject &params,
                                                       QJsonValue &result, int &errCode,
                                                       QString &errMsg)
{
  bool hasEid = params.contains(QStringLiteral("event_id"));
  qint64 eid = hasEid ? params.value(QStringLiteral("event_id")).toVariant().toLongLong() : 0;
  QString stageStr;
  if(!mcp::requireString(params, QStringLiteral("stage"), stageStr, errCode, errMsg))
    return false;
  bool stageOk = false;
  ShaderStage stage = parseStage(stageStr, stageOk);
  if(!stageOk)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("invalid stage: ") + stageStr;
    return false;
  }
  qint64 idx = 0;
  if(!mcp::requireInt(params, QStringLiteral("cbuffer_index"), idx, errCode, errMsg))
    return false;
  qint64 arrIdx = params.value(QStringLiteral("array_index")).toVariant().toLongLong();

  QJsonArray variables;
  bool reflMissing = false, noBuf = false;
  bool ok = replayInvoke(errCode, errMsg, [&](IReplayController *r) {
    if(hasEid)
      r->SetFrameEvent((uint32_t)eid, true);
    const PipeState &pipe = m_Ctx.CurPipelineState();
    const ShaderReflection *refl = pipe.GetShaderReflection(stage);
    if(!refl || idx < 0 || idx >= (qint64)refl->constantBlocks.size())
    {
      reflMissing = true;
      return;
    }
    UsedDescriptor cb = pipe.GetConstantBlock(stage, (uint32_t)idx, (uint32_t)arrIdx);
    if(cb.descriptor.resource == ResourceId()) { noBuf = true; return; }
    rdcarray<ShaderVariable> vars = r->GetCBufferVariableContents(
        pipe.GetGraphicsPipelineObject(), refl->resourceId, stage, refl->entryPoint, (uint32_t)idx,
        cb.descriptor.resource, cb.descriptor.byteOffset, cb.descriptor.byteSize);
    for(const ShaderVariable &v : vars)
      variables.append(serializeShaderVariable(v));
  });
  if(!ok) return false;
  if(reflMissing)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("no reflection or invalid cbuffer_index");
    return false;
  }
  if(noBuf)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("no constant buffer bound at that slot");
    return false;
  }
  QJsonObject obj;
  obj.insert(QStringLiteral("variables"), variables);
  result = obj;
  return true;
}

bool AutomationBridge::cmd_replay_get_textures(const QJsonObject & /*p*/, QJsonValue &result,
                                               int &errCode, QString &errMsg)
{
  QJsonArray arr;
  bool ok = replayInvoke(errCode, errMsg, [&arr](IReplayController *r) {
    for(const TextureDescription &t : r->GetTextures())
      arr.append(serializeTextureDescription(t));
  });
  if(!ok) return false;
  QJsonObject obj;
  obj.insert(QStringLiteral("textures"), arr);
  obj.insert(QStringLiteral("count"), arr.size());
  result = obj;
  return true;
}

bool AutomationBridge::cmd_replay_get_buffers(const QJsonObject & /*p*/, QJsonValue &result,
                                              int &errCode, QString &errMsg)
{
  QJsonArray arr;
  bool ok = replayInvoke(errCode, errMsg, [&arr](IReplayController *r) {
    for(const BufferDescription &b : r->GetBuffers())
      arr.append(serializeBufferDescription(b));
  });
  if(!ok) return false;
  QJsonObject obj;
  obj.insert(QStringLiteral("buffers"), arr);
  obj.insert(QStringLiteral("count"), arr.size());
  result = obj;
  return true;
}

// ============================================================================
// P3: large data fetches (texture / buffer raw bytes, base64 inline).
// ============================================================================

bool AutomationBridge::cmd_replay_get_texture_data(const QJsonObject &params, QJsonValue &result,
                                                   int &errCode, QString &errMsg)
{
  quint64 wanted = 0;
  if(!mcp::parseResourceIdNumber(params.value(QStringLiteral("resource_id")), wanted, errCode,
                                 errMsg))
    return false;
  qint64 mip = params.value(QStringLiteral("mip")).toVariant().toLongLong();
  qint64 slice = params.value(QStringLiteral("slice")).toVariant().toLongLong();
  qint64 sample = params.value(QStringLiteral("sample")).toVariant().toLongLong();
  bool hasDepth = params.contains(QStringLiteral("depth_slice"));
  qint64 depthSlice = hasDepth ? params.value(QStringLiteral("depth_slice")).toVariant().toLongLong() : 0;

  QJsonObject obj;
  bool notFound = false, badMip = false, badSlice = false;

  bool ok = replayInvoke(errCode, errMsg, [&](IReplayController *r) {
    rdcarray<TextureDescription> texs = r->GetTextures();
    const TextureDescription *tex = NULL;
    for(const TextureDescription &t : texs)
    {
      if(mcp::resourceIdMatchesNumber(t.resourceId, wanted))
      {
        tex = &t;
        break;
      }
    }
    if(!tex) { notFound = true; return; }
    if(mip < 0 || mip >= (qint64)tex->mips) { badMip = true; return; }

    uint32_t maxSlices = tex->arraysize;
    if(tex->cubemap) maxSlices = tex->arraysize * 6;
    if(slice < 0 || (maxSlices > 1 && slice >= (qint64)maxSlices)) { badSlice = true; return; }

    uint32_t mipW = qMax(1u, tex->width >> (uint32_t)mip);
    uint32_t mipH = qMax(1u, tex->height >> (uint32_t)mip);
    uint32_t mipD = qMax(1u, tex->depth >> (uint32_t)mip);

    Subresource sub;
    sub.mip = (uint32_t)mip;
    sub.slice = (uint32_t)slice;
    sub.sample = (uint32_t)sample;

    bytebuf data = r->GetTextureData(tex->resourceId, sub);

    bool is3d = tex->depth > 1;
    uint32_t outDepth = is3d ? mipD : 1;
    int sliceStart = 0, sliceEnd = (int)data.size();
    if(is3d && hasDepth)
    {
      if(depthSlice < 0 || depthSlice >= (qint64)mipD)
      {
        badSlice = true;
        return;
      }
      int bytesPerSlice = (int)data.size() / (int)mipD;
      sliceStart = (int)depthSlice * bytesPerSlice;
      sliceEnd = sliceStart + bytesPerSlice;
      outDepth = 1;
    }

    obj.insert(QStringLiteral("resourceId"), mcp::jsonResourceId(tex->resourceId));
    obj.insert(QStringLiteral("width"), (qint64)mipW);
    obj.insert(QStringLiteral("height"), (qint64)mipH);
    obj.insert(QStringLiteral("depth"), (qint64)outDepth);
    obj.insert(QStringLiteral("mip"), mip);
    obj.insert(QStringLiteral("slice"), slice);
    obj.insert(QStringLiteral("sample"), sample);
    if(hasDepth) obj.insert(QStringLiteral("depthSlice"), depthSlice);
    obj.insert(QStringLiteral("format"), QString(tex->format.Name()));
    obj.insert(QStringLiteral("is3d"), is3d);
    obj.insert(QStringLiteral("dataLength"), (qint64)(sliceEnd - sliceStart));

    QByteArray ba((const char *)data.data() + sliceStart, sliceEnd - sliceStart);
    obj.insert(QStringLiteral("contentBase64"), QString::fromLatin1(ba.toBase64()));
  });

  if(!ok) return false;
  if(notFound)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("texture not found");
    return false;
  }
  if(badMip)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("invalid mip");
    return false;
  }
  if(badSlice)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("invalid slice / depth_slice");
    return false;
  }
  result = obj;
  return true;
}

bool AutomationBridge::cmd_replay_get_buffer_data(const QJsonObject &params, QJsonValue &result,
                                                  int &errCode, QString &errMsg)
{
  quint64 wanted = 0;
  if(!mcp::parseResourceIdNumber(params.value(QStringLiteral("resource_id")), wanted, errCode,
                                 errMsg))
    return false;
  qint64 offset = params.value(QStringLiteral("offset")).toVariant().toLongLong();
  qint64 length = params.value(QStringLiteral("length")).toVariant().toLongLong();

  QJsonObject obj;
  bool notFound = false;

  bool ok = replayInvoke(errCode, errMsg, [&](IReplayController *r) {
    const BufferDescription *buf = NULL;
    rdcarray<BufferDescription> bufs = r->GetBuffers();
    for(const BufferDescription &b : bufs)
    {
      if(mcp::resourceIdMatchesNumber(b.resourceId, wanted))
      {
        buf = &b;
        break;
      }
    }
    if(!buf) { notFound = true; return; }

    uint64_t actualLen = length > 0 ? (uint64_t)length : buf->length;
    bytebuf data = r->GetBufferData(buf->resourceId, (uint64_t)offset, actualLen);

    obj.insert(QStringLiteral("resourceId"), mcp::jsonResourceId(buf->resourceId));
    obj.insert(QStringLiteral("length"), (qint64)data.size());
    obj.insert(QStringLiteral("totalSize"), (qint64)buf->length);
    obj.insert(QStringLiteral("offset"), offset);
    QByteArray ba((const char *)data.data(), (int)data.size());
    obj.insert(QStringLiteral("contentBase64"), QString::fromLatin1(ba.toBase64()));
  });
  if(!ok) return false;
  if(notFound)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("buffer not found");
    return false;
  }
  result = obj;
  return true;
}

// ============================================================================
// P4: counters / ctx / GUI helpers
// ============================================================================

bool AutomationBridge::cmd_replay_fetch_counters(const QJsonObject &params, QJsonValue &result,
                                                 int &errCode, QString &errMsg)
{
  // Default to EventGPUDuration which is what RenderDocMCP's get_action_timings
  // needs. Counters are passed by name string; this matches what RenderDoc's
  // Python API uses.
  QJsonArray reqCounters = params.value(QStringLiteral("counters")).toArray();

  QJsonObject obj;
  bool ok = replayInvoke(errCode, errMsg, [&](IReplayController *r) {
    rdcarray<GPUCounter> available = r->EnumerateCounters();

    rdcarray<GPUCounter> request;
    if(reqCounters.isEmpty())
    {
      // Default: EventGPUDuration if available.
      for(GPUCounter c : available)
      {
        if(c == GPUCounter::EventGPUDuration)
        {
          request.push_back(c);
          break;
        }
      }
    }
    else
    {
      for(const QJsonValue &v : reqCounters)
      {
        QString name = v.toString();
        // Match by stringified enum name (e.g. "EventGPUDuration").
        for(GPUCounter c : available)
        {
          if(QString(ToQStr(c)) == name)
          {
            request.push_back(c);
            break;
          }
        }
      }
    }

    QJsonArray avail;
    for(GPUCounter c : available)
      avail.append(QString(ToQStr(c)));
    obj.insert(QStringLiteral("availableCounters"), avail);

    if(request.empty())
    {
      obj.insert(QStringLiteral("results"), QJsonArray());
      return;
    }

    QJsonArray descs;
    for(GPUCounter c : request)
    {
      CounterDescription d = r->DescribeCounter(c);
      QJsonObject dj;
      dj.insert(QStringLiteral("counter"), QString(ToQStr(c)));
      dj.insert(QStringLiteral("name"), QString(d.name));
      dj.insert(QStringLiteral("unit"), ToQStr(d.unit));
      dj.insert(QStringLiteral("resultType"), ToQStr(d.resultType));
      descs.append(dj);
    }
    obj.insert(QStringLiteral("descriptions"), descs);

    rdcarray<CounterResult> results = r->FetchCounters(request);
    QJsonArray out;
    for(const CounterResult &res : results)
    {
      QJsonObject rj;
      rj.insert(QStringLiteral("eventId"), (qint64)res.eventId);
      rj.insert(QStringLiteral("counter"), (qint64)(uint32_t)res.counter);
      // Counter values are union-typed; emit double (most common for durations).
      rj.insert(QStringLiteral("value"), res.value.d);
      out.append(rj);
    }
    obj.insert(QStringLiteral("results"), out);
  });
  if(!ok) return false;
  result = obj;
  return true;
}

bool AutomationBridge::cmd_ctx_get_resource_name(const QJsonObject &params, QJsonValue &result,
                                                 int &errCode, QString &errMsg)
{
  if(!m_Ctx.IsCaptureLoaded())
  {
    errCode = RDMCP_ERR_NO_CAPTURE;
    errMsg = lit("no capture loaded");
    return false;
  }
  quint64 wanted = 0;
  if(!mcp::parseResourceIdNumber(params.value(QStringLiteral("resource_id")), wanted, errCode,
                                 errMsg))
    return false;

  // Walk the resource list to find a matching id. ResourceId cannot be
  // synthesised from a uint64, so we round-trip via the textual form.
  const rdcarray<ResourceDescription> &resList = m_Ctx.GetResources();
  for(const ResourceDescription &rd : resList)
  {
    if(mcp::resourceIdMatchesNumber(rd.resourceId, wanted))
    {
      QJsonObject obj;
      obj.insert(QStringLiteral("resourceId"), mcp::jsonResourceId(rd.resourceId));
      obj.insert(QStringLiteral("name"), QString(m_Ctx.GetResourceName(rd.resourceId)));
      obj.insert(QStringLiteral("autoGenerated"),
                 m_Ctx.IsAutogeneratedName(rd.resourceId));
      obj.insert(QStringLiteral("type"), ToQStr(rd.type));
      result = obj;
      return true;
    }
  }
  errCode = RDMCP_ERR_INVALID_PARAMS;
  errMsg = lit("resource not found");
  return false;
}

bool AutomationBridge::cmd_gui_load_capture(const QJsonObject &params, QJsonValue &result,
                                            int &errCode, QString &errMsg)
{
  QString path;
  if(!mcp::requireString(params, QStringLiteral("path"), path, errCode, errMsg))
    return false;

  // ctx.LoadCapture is a UI-thread operation; this bridge command runs on the
  // UI thread already (Qt event loop dispatches socket readyRead), so we can
  // call it directly. The actual replay setup happens asynchronously after
  // return; the client should poll get_capture_status.
  ReplayOptions opts;
  m_Ctx.LoadCapture(rdcstr(path.toUtf8().constData()), opts,
                    rdcstr(path.toUtf8().constData()), false, true);

  QJsonObject obj;
  obj.insert(QStringLiteral("ok"), true);
  obj.insert(QStringLiteral("path"), path);
  obj.insert(QStringLiteral("hint"), QStringLiteral("loading is asynchronous; poll get_capture_status"));
  result = obj;
  return true;
}

// ---------------------------------------------------------------------------
// P5: batched draw scan.
//
// One BlockInvoke for all event ids in `event_ids[]`, runs SetFrameEvent +
// pipeline introspection per draw inside the replay thread. Replaces the
// O(N) round-trip pattern in Python find_draws_by_* (each round-trip costs
// ~600ms on a remote-replay setup, vs ~5ms in-process).
//
// `probe` selector:
//   { kind: "resource_id",   value:  "ResourceId::<n>" | <n> }
//   { kind: "resource_name", needle: "<substr>", case_insensitive?: bool }
//   { kind: "shader_name",   needle: "<substr>", stages?: ["pixel", ...] }
//
// For resource_name we resolve the candidate ResourceId set on the UI thread
// once (walking m_Ctx.GetResources()), so the replay-thread lambda only
// compares numeric ids.

namespace
{
// Extract the trailing numeric id from "ResourceId::<n>". Mirrors
// mcp::resourceIdMatchesNumber but returns the value so we can stick ids
// into a set.
quint64 resourceIdToNumber(ResourceId id)
{
  QString s = ToQStr(id);
  int sep = s.lastIndexOf(QStringLiteral("::"));
  QString numPart = (sep >= 0) ? s.mid(sep + 2) : s;
  bool ok = false;
  return numPart.toULongLong(&ok);
}

// Check a probed pipeline at the current event and append a match record
// into `matches` if anything binds. Only the first reason per draw is kept.
// All ShaderStage lookups go through the cached PipeState the bridge owns
// (m_Ctx.CurPipelineState()), which is what the GUI itself uses.
struct ScanProbe
{
  enum Kind
  {
    ByResourceId,
    ByResourceName,
  };
  Kind kind;
  // For ByResourceId / ByResourceName: target numeric resource id set.
  // ByResourceName pre-resolves all resources whose name contains needle.
  QSet<quint64> targetIds;
  // Stages filter (empty == all common stages).
  QVector<ShaderStage> stages;
};
}    // namespace

bool AutomationBridge::cmd_replay_scan_draws(const QJsonObject &params, QJsonValue &result,
                                             int &errCode, QString &errMsg)
{
  if(!params.contains(QStringLiteral("event_ids")) ||
     !params.value(QStringLiteral("event_ids")).isArray())
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("missing required parameter 'event_ids' (array)");
    return false;
  }
  if(!params.contains(QStringLiteral("probe")) ||
     !params.value(QStringLiteral("probe")).isObject())
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("missing required parameter 'probe' (object)");
    return false;
  }

  QJsonArray eidsJson = params.value(QStringLiteral("event_ids")).toArray();
  std::vector<uint32_t> eids;
  eids.reserve((size_t)eidsJson.size());
  for(const QJsonValue &v : eidsJson)
    eids.push_back((uint32_t)v.toVariant().toLongLong());

  QJsonObject probeObj = params.value(QStringLiteral("probe")).toObject();
  QString kindStr = probeObj.value(QStringLiteral("kind")).toString();

  ScanProbe probe;
  // default stage list (common in Python find_draws_by_*)
  const ShaderStage kAllStages[] = {ShaderStage::Vertex,   ShaderStage::Hull,
                                    ShaderStage::Domain,   ShaderStage::Geometry,
                                    ShaderStage::Pixel,    ShaderStage::Compute};

  // stages filter (optional)
  if(probeObj.contains(QStringLiteral("stages")) &&
     probeObj.value(QStringLiteral("stages")).isArray())
  {
    for(const QJsonValue &v : probeObj.value(QStringLiteral("stages")).toArray())
    {
      bool ok = false;
      ShaderStage st = parseStage(v.toString(), ok);
      if(ok) probe.stages.append(st);
    }
  }
  if(probe.stages.isEmpty())
  {
    for(ShaderStage st : kAllStages)
      probe.stages.append(st);
  }

  if(kindStr == lit("resource_id"))
  {
    probe.kind = ScanProbe::ByResourceId;
    quint64 wanted = 0;
    if(!mcp::parseResourceIdNumber(probeObj.value(QStringLiteral("value")), wanted, errCode,
                                   errMsg))
      return false;
    probe.targetIds.insert(wanted);
  }
  else if(kindStr == lit("resource_name"))
  {
    probe.kind = ScanProbe::ByResourceName;
    QString needle = probeObj.value(QStringLiteral("needle")).toString();
    if(needle.isEmpty())
    {
      errCode = RDMCP_ERR_INVALID_PARAMS;
      errMsg = lit("'needle' is required for resource_name probe");
      return false;
    }
    bool ci = probeObj.value(QStringLiteral("case_insensitive")).toBool(true);
    QString needleCmp = ci ? needle.toLower() : needle;
    // Resolve candidate set on the UI thread (m_Ctx is not safe to query
    // from the replay thread).
    const rdcarray<ResourceDescription> &resList = m_Ctx.GetResources();
    for(const ResourceDescription &rd : resList)
    {
      QString nm = QString(m_Ctx.GetResourceName(rd.resourceId));
      QString nmCmp = ci ? nm.toLower() : nm;
      if(nmCmp.contains(needleCmp))
        probe.targetIds.insert(resourceIdToNumber(rd.resourceId));
    }
    if(probe.targetIds.isEmpty())
    {
      QJsonObject obj;
      obj.insert(QStringLiteral("matches"), QJsonArray());
      obj.insert(QStringLiteral("scanned"), 0);
      obj.insert(QStringLiteral("note"), lit("no resource matched needle"));
      result = obj;
      return true;
    }
  }
  else
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("invalid probe.kind: ") + kindStr +
             lit(" (expected resource_id|resource_name; shader_name was removed");
    errMsg += lit(" - it gains only ~1.14x in remote replay since SetFrameEvent dominates over RPC)");
    return false;
  }

  QJsonArray matches;
  uint32_t scanned = 0;

  bool ok = replayInvoke(errCode, errMsg, [&, this](IReplayController *r) {
    const char *kStageNames[] = {"vertex", "hull",  "domain",
                                 "geometry", "pixel", "compute"};
    auto stageName = [&](ShaderStage st) -> const char * {
      switch(st)
      {
        case ShaderStage::Vertex: return kStageNames[0];
        case ShaderStage::Hull: return kStageNames[1];
        case ShaderStage::Domain: return kStageNames[2];
        case ShaderStage::Geometry: return kStageNames[3];
        case ShaderStage::Pixel: return kStageNames[4];
        case ShaderStage::Compute: return kStageNames[5];
        default: return "unknown";
      }
    };

    for(uint32_t eid : eids)
    {
      r->SetFrameEvent(eid, true);
      scanned++;
      const PipeState &pipe = m_Ctx.CurPipelineState();
      QString reason;

      // Both ByResourceId and ByResourceName end up matching against a numeric
      // resource id set; the only difference is how `targetIds` was populated.
      // shaders
      for(ShaderStage st : probe.stages)
      {
        ResourceId sid = pipe.GetShader(st);
        if(sid != ResourceId() &&
           probe.targetIds.contains(resourceIdToNumber(sid)))
        {
          reason = QStringLiteral("%1 shader").arg(QString::fromLatin1(stageName(st)));
          break;
        }
      }
      // render targets
      if(reason.isEmpty())
      {
        rdcarray<Descriptor> outs = pipe.GetOutputTargets();
        for(int i = 0; i < outs.count(); i++)
        {
          if(outs[i].resource != ResourceId() &&
             probe.targetIds.contains(resourceIdToNumber(outs[i].resource)))
          {
            reason = QStringLiteral("RenderTarget[%1]").arg(i);
            break;
          }
        }
      }
      // depth target
      if(reason.isEmpty())
      {
        Descriptor depth = pipe.GetDepthTarget();
        if(depth.resource != ResourceId() &&
           probe.targetIds.contains(resourceIdToNumber(depth.resource)))
          reason = lit("DepthTarget");
      }
      // SRV / UAV across stages
      if(reason.isEmpty())
      {
        for(ShaderStage st : probe.stages)
        {
          for(const UsedDescriptor &u : pipe.GetReadOnlyResources(st, false))
          {
            if(u.descriptor.resource != ResourceId() &&
               probe.targetIds.contains(resourceIdToNumber(u.descriptor.resource)))
            {
              reason = QStringLiteral("%1 SRV").arg(QString::fromLatin1(stageName(st)));
              break;
            }
          }
          if(!reason.isEmpty()) break;
          for(const UsedDescriptor &u : pipe.GetReadWriteResources(st, false))
          {
            if(u.descriptor.resource != ResourceId() &&
               probe.targetIds.contains(resourceIdToNumber(u.descriptor.resource)))
            {
              reason = QStringLiteral("%1 UAV").arg(QString::fromLatin1(stageName(st)));
              break;
            }
          }
          if(!reason.isEmpty()) break;
        }
      }

      if(!reason.isEmpty())
      {
        QJsonObject m;
        m.insert(QStringLiteral("event_id"), (qint64)eid);
        m.insert(QStringLiteral("reason"), reason);
        matches.append(m);
      }
    }
  });
  if(!ok) return false;

  QJsonObject obj;
  obj.insert(QStringLiteral("matches"), matches);
  obj.insert(QStringLiteral("scanned"), (qint64)scanned);
  result = obj;
  return true;
}
