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
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QPainter>
#include <QSet>
#include <QTemporaryFile>
#include <QVector>
#include <cmath>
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
  cmds.append(QStringLiteral("replay.replace_shader_source"));
  cmds.append(QStringLiteral("replay.revert_shader_replacement"));
  cmds.append(QStringLiteral("replay.debug_pixel"));
  cmds.append(QStringLiteral("replay.pixel_history"));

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
    // After SetFrameEvent on the replay thread the pipeline data we serialize
    // below is for `eid`, but `m_Ctx.CurEvent()` is the UI-thread cache that
    // only updates via GUIInvoke(SetEventID). Report the event we actually
    // queried so callers can correlate (fallback: UI cache when no eid given).
    obj.insert(QStringLiteral("eventId"), hasEid ? eid : (qint64)m_Ctx.CurEvent());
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

  // encoding: "png" (default, decoded + sRGB-normalised PNG via SaveTexture)
  // or "raw" (untouched bytes from GetTextureData, e.g. ASTC/BCn blocks).
  QString encoding = params.value(QStringLiteral("encoding"))
                         .toString(QStringLiteral("png"))
                         .toLower();
  if(encoding != QStringLiteral("png") && encoding != QStringLiteral("raw"))
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("encoding must be 'png' or 'raw'");
    return false;
  }
  bool wantPng = (encoding == QStringLiteral("png"));

  // Always write to disk - no base64 in the response.
  //   PNG: even a tiny 256x256 atlas becomes ~80KB base64 in the JSON payload,
  //        which pollutes the AI's context. Letting the AI read the file from
  //        disk costs zero conversation tokens.
  //   raw: same story for big ASTC/BCn buffers.
  QString outPath = params.value(QStringLiteral("out_path")).toString();
  if(outPath.isEmpty())
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("out_path is required");
    return false;
  }

  QJsonObject obj;
  bool notFound = false, badMip = false, badSlice = false;
  QString saveErr;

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

    bool is3d = tex->depth > 1;
    uint32_t outDepth = is3d ? mipD : 1;
    if(is3d && hasDepth)
    {
      if(depthSlice < 0 || depthSlice >= (qint64)mipD)
      {
        badSlice = true;
        return;
      }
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
    obj.insert(QStringLiteral("encoding"), encoding);
    obj.insert(QStringLiteral("outPath"), outPath);

    qint64 byteCount = 0;

    if(wantPng)
    {
      // SaveTexture does ASTC/BC decode + sRGB normalisation + PNG encode on
      // the replay side, then writes directly to `outPath`.
      TextureSave save;
      save.resourceId = tex->resourceId;
      save.destType = FileType::PNG;
      save.mip = (int32_t)mip;
      save.slice.sliceIndex = (int32_t)slice;
      save.sample.sampleIndex = (uint32_t)sample;
      if(is3d && hasDepth)
        save.slice.sliceIndex = (int32_t)depthSlice;

      ResultDetails res =
          r->SaveTexture(save, rdcstr(outPath.toUtf8().constData()));
      if(!res.OK())
      {
        saveErr = lit("SaveTexture failed: ") + QString(res.Message());
        return;
      }

      QFileInfo fi(outPath);
      byteCount = fi.size();
    }
    else
    {
      Subresource sub;
      sub.mip = (uint32_t)mip;
      sub.slice = (uint32_t)slice;
      sub.sample = (uint32_t)sample;

      bytebuf data = r->GetTextureData(tex->resourceId, sub);

      int sliceStart = 0, sliceEnd = (int)data.size();
      if(is3d && hasDepth)
      {
        int bytesPerSlice = (int)data.size() / (int)mipD;
        sliceStart = (int)depthSlice * bytesPerSlice;
        sliceEnd = sliceStart + bytesPerSlice;
      }

      QFile f(outPath);
      if(!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
      {
        saveErr = lit("failed to open out_path for writing: ") + f.errorString();
        return;
      }
      qint64 wrote = f.write((const char *)data.data() + sliceStart,
                             sliceEnd - sliceStart);
      f.close();
      if(wrote != sliceEnd - sliceStart)
      {
        saveErr = lit("short write to out_path");
        return;
      }
      byteCount = wrote;
    }

    obj.insert(QStringLiteral("dataLength"), byteCount);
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
  if(!saveErr.isEmpty())
  {
    errCode = RDMCP_ERR_INTERNAL;
    errMsg = saveErr;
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

// ============================================================================
// P6: shader edit/replace + pixel debug + pixel history.
// ============================================================================

namespace
{
// Map a lowercased string to ShaderEncoding. Bridge protocol uses lowercase
// names so the Python layer doesn't have to know about RenderDoc enum casing.
ShaderEncoding parseEncoding(const QString &s, bool &ok)
{
  ok = true;
  QString lo = s.toLower();
  if(lo == lit("glsl")) return ShaderEncoding::GLSL;
  if(lo == lit("hlsl")) return ShaderEncoding::HLSL;
  if(lo == lit("spirv")) return ShaderEncoding::SPIRV;
  if(lo == lit("spirvasm")) return ShaderEncoding::SPIRVAsm;
  if(lo == lit("opengl_spirv") || lo == lit("openglspirv")) return ShaderEncoding::OpenGLSPIRV;
  if(lo == lit("opengl_spirv_asm") || lo == lit("openglspirvasm"))
    return ShaderEncoding::OpenGLSPIRVAsm;
  if(lo == lit("dxbc")) return ShaderEncoding::DXBC;
  if(lo == lit("dxil")) return ShaderEncoding::DXIL;
  if(lo == lit("slang")) return ShaderEncoding::Slang;
  ok = false;
  return ShaderEncoding::Unknown;
}

QJsonValue serializeModificationValue(const ModificationValue &m)
{
  QJsonObject obj;
  // Emit all 4 channels as both float and uint views - lets the client pick
  // whichever interpretation matches the target format.
  QJsonArray colF, colU;
  for(int i = 0; i < 4; i++)
  {
    colF.append(m.col.floatValue[i]);
    colU.append((qint64)m.col.uintValue[i]);
  }
  obj.insert(QStringLiteral("col_float"), colF);
  obj.insert(QStringLiteral("col_uint"), colU);
  obj.insert(QStringLiteral("depth"), m.depth);
  obj.insert(QStringLiteral("stencil"), m.stencil);
  obj.insert(QStringLiteral("valid"), m.IsValid());
  return obj;
}

QJsonValue serializePixelModification(const PixelModification &p)
{
  QJsonObject obj;
  obj.insert(QStringLiteral("eventId"), (qint64)p.eventId);
  obj.insert(QStringLiteral("directShaderWrite"), p.directShaderWrite);
  obj.insert(QStringLiteral("unboundPS"), p.unboundPS);
  obj.insert(QStringLiteral("fragIndex"), (qint64)p.fragIndex);
  obj.insert(QStringLiteral("primitiveID"), (qint64)p.primitiveID);
  obj.insert(QStringLiteral("preMod"), serializeModificationValue(p.preMod));
  obj.insert(QStringLiteral("shaderOut"), serializeModificationValue(p.shaderOut));
  obj.insert(QStringLiteral("postMod"), serializeModificationValue(p.postMod));
  // Cull / clip / discard / test results - flatten the bool fan-out into a
  // single 'eliminated_by' string for AI consumption, but also keep raw flags.
  QJsonArray reasons;
  if(p.sampleMasked) reasons.append(lit("sampleMasked"));
  if(p.backfaceCulled) reasons.append(lit("backfaceCulled"));
  if(p.depthClipped) reasons.append(lit("depthClipped"));
  if(p.depthBoundsFailed) reasons.append(lit("depthBoundsFailed"));
  if(p.viewClipped) reasons.append(lit("viewClipped"));
  if(p.scissorClipped) reasons.append(lit("scissorClipped"));
  if(p.shaderDiscarded) reasons.append(lit("shaderDiscarded"));
  if(p.depthTestFailed) reasons.append(lit("depthTestFailed"));
  if(p.stencilTestFailed) reasons.append(lit("stencilTestFailed"));
  if(p.predicationSkipped) reasons.append(lit("predicationSkipped"));
  obj.insert(QStringLiteral("eliminated_by"), reasons);
  obj.insert(QStringLiteral("passed"), p.Passed());
  return obj;
}
}    // namespace

bool AutomationBridge::cmd_replay_replace_shader_source(const QJsonObject &params,
                                                        QJsonValue &result, int &errCode,
                                                        QString &errMsg)
{
  // Combined build + replace: AI gives us original shader id + source +
  // encoding + entry point + stage, we compile, attach the replacement to the
  // pipeline, and return both the new id (for later revert) and any compile
  // errors. If compile fails we surface errors but DO NOT install any
  // replacement (matching CaptureContext::ApplyShaderEdit's contract).
  quint64 origNum = 0;
  if(!mcp::parseResourceIdNumber(params.value(QStringLiteral("original_shader_id")), origNum,
                                 errCode, errMsg))
    return false;
  QString source;
  if(!mcp::requireString(params, QStringLiteral("source"), source, errCode, errMsg))
    return false;
  QString entry;
  if(!mcp::requireString(params, QStringLiteral("entry_point"), entry, errCode, errMsg))
    return false;
  QString encodingStr;
  if(!mcp::requireString(params, QStringLiteral("encoding"), encodingStr, errCode, errMsg))
    return false;
  QString stageStr;
  if(!mcp::requireString(params, QStringLiteral("stage"), stageStr, errCode, errMsg))
    return false;

  bool encOk = false;
  ShaderEncoding encoding = parseEncoding(encodingStr, encOk);
  if(!encOk)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("invalid encoding: ") + encodingStr +
             lit(" (expected glsl|hlsl|spirv|spirvasm|opengl_spirv|dxbc|dxil|slang)");
    return false;
  }
  bool stageOk = false;
  ShaderStage stage = parseStage(stageStr, stageOk);
  if(!stageOk)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("invalid stage: ") + stageStr;
    return false;
  }

  // Resolve the original ResourceId by walking the resource list, same pattern
  // as ctx_get_resource_name. We need an actual ResourceId object to pass
  // to ReplaceResource - it cannot be fabricated from a uint64.
  if(!m_Ctx.IsCaptureLoaded())
  {
    errCode = RDMCP_ERR_NO_CAPTURE;
    errMsg = lit("no capture loaded");
    return false;
  }
  ResourceId origId;
  const rdcarray<ResourceDescription> &resList = m_Ctx.GetResources();
  for(const ResourceDescription &rd : resList)
  {
    if(mcp::resourceIdMatchesNumber(rd.resourceId, origNum))
    {
      origId = rd.resourceId;
      break;
    }
  }
  if(origId == ResourceId())
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("original_shader_id not found in resource list");
    return false;
  }

  bytebuf src((const byte *)source.toUtf8().constData(), (size_t)source.toUtf8().size());
  rdcstr entryStr(entry.toUtf8().constData(), (size_t)entry.toUtf8().size());

  ResourceId newId;
  rdcstr errs;
  bool encUnsupported = false;

  bool ok = replayInvoke(errCode, errMsg, [&](IReplayController *r) {
    // Pre-check encoding support so we can give a clean error instead of
    // BuildTargetShader's generic "Shader Encoding X is not supported" inside
    // errs (still works, just nicer for AI).
    rdcarray<ShaderEncoding> supported = r->GetTargetShaderEncodings();
    if(supported.indexOf(encoding) == -1)
    {
      encUnsupported = true;
      return;
    }

    ShaderCompileFlags flags;    // default; caller can extend later
    rdcpair<ResourceId, rdcstr> built =
        r->BuildTargetShader(entryStr, encoding, src, flags, stage);
    newId = built.first;
    errs = built.second;

    if(newId != ResourceId())
      r->ReplaceResource(origId, newId);
  });
  if(!ok) return false;

  QJsonObject obj;
  obj.insert(QStringLiteral("originalShaderId"), mcp::jsonResourceId(origId));
  if(encUnsupported)
  {
    QJsonArray supportedJson;
    // Re-query for the user; cheap on the replay thread but we already
    // returned - just list common ones inline so the error is actionable.
    obj.insert(QStringLiteral("ok"), false);
    obj.insert(QStringLiteral("errors"),
               QStringLiteral("encoding '%1' not supported by this driver").arg(encodingStr));
    result = obj;
    return true;
  }
  obj.insert(QStringLiteral("ok"), newId != ResourceId());
  if(newId != ResourceId())
    obj.insert(QStringLiteral("newShaderId"), mcp::jsonResourceId(newId));
  obj.insert(QStringLiteral("errors"), QString(errs));
  obj.insert(QStringLiteral("hint"),
             lit("call replay.revert_shader_replacement with original_shader_id to undo"));
  result = obj;
  return true;
}

bool AutomationBridge::cmd_replay_revert_shader_replacement(const QJsonObject &params,
                                                            QJsonValue &result, int &errCode,
                                                            QString &errMsg)
{
  // Undoes a previous replace_shader_source. RemoveReplacement always runs
  // (restoring the original shader binding); FreeTargetResource only fires
  // when we can resolve the new ResourceId by walking m_Ctx.GetResources().
  //
  // Target shaders produced by BuildTargetShader live in ReplayController's
  // private m_TargetResources set and DO NOT appear in m_Ctx.GetResources(),
  // so the new_shader_id we returned from replace_shader_source will not
  // match here and `freedNewShader` will be false. The compiled binary leaks
  // until the capture closes, which is fine in practice - one shader edit
  // costs ~10s of KB and captures are short-lived. If this becomes a problem
  // we can add a bridge-side map<numeric_id -> ResourceId> in
  // replace_shader_source and look up here.
  quint64 origNum = 0;
  if(!mcp::parseResourceIdNumber(params.value(QStringLiteral("original_shader_id")), origNum,
                                 errCode, errMsg))
    return false;
  bool hasNewId = params.contains(QStringLiteral("new_shader_id"));
  quint64 newNum = 0;
  if(hasNewId)
  {
    if(!mcp::parseResourceIdNumber(params.value(QStringLiteral("new_shader_id")), newNum, errCode,
                                   errMsg))
      return false;
  }

  if(!m_Ctx.IsCaptureLoaded())
  {
    errCode = RDMCP_ERR_NO_CAPTURE;
    errMsg = lit("no capture loaded");
    return false;
  }

  ResourceId origId, newId;
  const rdcarray<ResourceDescription> &resList = m_Ctx.GetResources();
  for(const ResourceDescription &rd : resList)
  {
    if(mcp::resourceIdMatchesNumber(rd.resourceId, origNum))
      origId = rd.resourceId;
    if(hasNewId && mcp::resourceIdMatchesNumber(rd.resourceId, newNum))
      newId = rd.resourceId;
  }
  if(origId == ResourceId())
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("original_shader_id not found");
    return false;
  }

  bool freedNew = false;
  bool ok = replayInvoke(errCode, errMsg, [&](IReplayController *r) {
    r->RemoveReplacement(origId);
    if(newId != ResourceId())
    {
      r->FreeTargetResource(newId);
      freedNew = true;
    }
  });
  if(!ok) return false;

  QJsonObject obj;
  obj.insert(QStringLiteral("ok"), true);
  obj.insert(QStringLiteral("originalShaderId"), mcp::jsonResourceId(origId));
  obj.insert(QStringLiteral("freedNewShader"), freedNew);
  result = obj;
  return true;
}

bool AutomationBridge::cmd_replay_debug_pixel(const QJsonObject &params, QJsonValue &result,
                                              int &errCode, QString &errMsg)
{
  // Runs the shader debugger for a single pixel at (x, y) of the currently
  // bound render target at `event_id`. Capabilities must have
  // APIProps.shaderDebugging == true; we surface the runtime error if not.
  qint64 eid = 0;
  if(!mcp::requireInt(params, QStringLiteral("event_id"), eid, errCode, errMsg))
    return false;
  qint64 x = 0, y = 0;
  if(!mcp::requireInt(params, QStringLiteral("x"), x, errCode, errMsg)) return false;
  if(!mcp::requireInt(params, QStringLiteral("y"), y, errCode, errMsg)) return false;

  DebugPixelInputs inputs;
  if(params.contains(QStringLiteral("sample")))
    inputs.sample = (uint32_t)params.value(QStringLiteral("sample")).toVariant().toLongLong();
  if(params.contains(QStringLiteral("primitive")))
    inputs.primitive = (uint32_t)params.value(QStringLiteral("primitive")).toVariant().toLongLong();
  if(params.contains(QStringLiteral("view")))
    inputs.view = (uint32_t)params.value(QStringLiteral("view")).toVariant().toLongLong();

  QJsonObject obj;
  bool noTrace = false;
  bool notSupported = false;

  bool ok = replayInvoke(errCode, errMsg, [&](IReplayController *r) {
    APIProperties props = r->GetAPIProperties();
    if(!props.shaderDebugging)
    {
      notSupported = true;
      return;
    }
    r->SetFrameEvent((uint32_t)eid, true);

    ShaderDebugTrace *trace = r->DebugPixel((uint32_t)x, (uint32_t)y, inputs);
    if(!trace || trace->debugger == NULL)
    {
      noTrace = true;
      if(trace) r->FreeTrace(trace);
      return;
    }

    obj.insert(QStringLiteral("stage"), ToQStr(trace->stage));
    obj.insert(QStringLiteral("eventId"), (qint64)eid);
    obj.insert(QStringLiteral("x"), (qint64)x);
    obj.insert(QStringLiteral("y"), (qint64)y);

    QJsonArray inputArr;
    for(const ShaderVariable &v : trace->inputs)
      inputArr.append(serializeShaderVariable(v));
    obj.insert(QStringLiteral("inputs"), inputArr);

    QJsonArray cbArr;
    for(const ShaderVariable &v : trace->constantBlocks)
      cbArr.append(serializeShaderVariable(v));
    obj.insert(QStringLiteral("constantBlocks"), cbArr);

    QJsonArray roArr;
    for(const ShaderVariable &v : trace->readOnlyResources)
      roArr.append(serializeShaderVariable(v));
    obj.insert(QStringLiteral("readOnlyResources"), roArr);

    QJsonArray rwArr;
    for(const ShaderVariable &v : trace->readWriteResources)
      rwArr.append(serializeShaderVariable(v));
    obj.insert(QStringLiteral("readWriteResources"), rwArr);

    QJsonArray sampArr;
    for(const ShaderVariable &v : trace->samplers)
      sampArr.append(serializeShaderVariable(v));
    obj.insert(QStringLiteral("samplers"), sampArr);

    // We do NOT step the debugger via ContinueDebug here. The "initial state"
    // (inputs + bound resources + constants) is usually enough for AI to spot
    // wrong uniforms / wrong samplings causing the bad pixel; full instruction
    // stepping would balloon the payload and isn't worth it for v1.
    obj.insert(QStringLiteral("instructionCount"), (qint64)trace->instInfo.size());

    r->FreeTrace(trace);
  });
  if(!ok) return false;
  if(notSupported)
  {
    errCode = RDMCP_ERR_INTERNAL;
    errMsg = lit("shaderDebugging is not supported by this driver / capture");
    return false;
  }
  if(noTrace)
  {
    errCode = RDMCP_ERR_INTERNAL;
    errMsg = lit("DebugPixel returned no valid trace (pixel may not be covered by this draw)");
    return false;
  }
  result = obj;
  return true;
}

bool AutomationBridge::cmd_replay_pixel_history(const QJsonObject &params, QJsonValue &result,
                                                int &errCode, QString &errMsg)
{
  // Walks all events that touched pixel (x, y) of `resource_id`. Requires
  // APIProps.pixelHistory.
  quint64 wanted = 0;
  if(!mcp::parseResourceIdNumber(params.value(QStringLiteral("resource_id")), wanted, errCode,
                                 errMsg))
    return false;
  qint64 x = 0, y = 0;
  if(!mcp::requireInt(params, QStringLiteral("x"), x, errCode, errMsg)) return false;
  if(!mcp::requireInt(params, QStringLiteral("y"), y, errCode, errMsg)) return false;

  // Optional: stop history at this event (default = current). Useful when AI
  // wants "everything up to draw N".
  bool hasEvent = params.contains(QStringLiteral("event_id"));
  qint64 stopEid =
      hasEvent ? params.value(QStringLiteral("event_id")).toVariant().toLongLong() : 0;

  Subresource sub;
  if(params.contains(QStringLiteral("mip")))
    sub.mip = (uint32_t)params.value(QStringLiteral("mip")).toVariant().toLongLong();
  if(params.contains(QStringLiteral("slice")))
    sub.slice = (uint32_t)params.value(QStringLiteral("slice")).toVariant().toLongLong();
  if(params.contains(QStringLiteral("sample")))
    sub.sample = (uint32_t)params.value(QStringLiteral("sample")).toVariant().toLongLong();

  // Optional typeCast for the target view. Most callers can omit.
  CompType typeCast = CompType::Typeless;
  // (Skipping typeCast parsing for v1 - default works for typical color RTs.)

  QJsonArray mods;
  bool notSupported = false;
  bool notFound = false;

  bool ok = replayInvoke(errCode, errMsg, [&](IReplayController *r) {
    APIProperties props = r->GetAPIProperties();
    if(!props.pixelHistory)
    {
      notSupported = true;
      return;
    }
    if(hasEvent) r->SetFrameEvent((uint32_t)stopEid, true);

    // Resolve numeric -> ResourceId. PixelHistory needs a real ResourceId.
    ResourceId tex;
    rdcarray<TextureDescription> texs = r->GetTextures();
    for(const TextureDescription &t : texs)
    {
      if(mcp::resourceIdMatchesNumber(t.resourceId, wanted))
      {
        tex = t.resourceId;
        break;
      }
    }
    if(tex == ResourceId())
    {
      notFound = true;
      return;
    }

    rdcarray<PixelModification> history = r->PixelHistory(tex, (uint32_t)x, (uint32_t)y, sub, typeCast);
    for(const PixelModification &p : history)
      mods.append(serializePixelModification(p));
  });
  if(!ok) return false;
  if(notSupported)
  {
    errCode = RDMCP_ERR_INTERNAL;
    errMsg = lit("pixelHistory is not supported by this driver / capture");
    return false;
  }
  if(notFound)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("texture not found");
    return false;
  }

  QJsonObject obj;
  obj.insert(QStringLiteral("modifications"), mods);
  obj.insert(QStringLiteral("count"), mods.size());
  result = obj;
  return true;
}

// ============================================================================
// P7: full-frame overview - grid of post-draw thumbnails with eid labels.
// ============================================================================

namespace
{
// Recursively collect every action with the Drawcall flag, in eid-ascending
// order. We deliberately skip Clear / Copy / Dispatch / PassBoundary /
// markers because they don't visibly contribute to the colour buffer in a
// way that helps "what is this draw painting?" debugging.
void collectDrawcalls(const rdcarray<ActionDescription> &actions,
                      QVector<const ActionDescription *> &out)
{
  for(const ActionDescription &a : actions)
  {
    if(!!(a.flags & ActionFlags::Drawcall))
      out.append(&a);
    if(!a.children.empty())
      collectDrawcalls(a.children, out);
  }
}
}    // namespace

bool AutomationBridge::cmd_replay_get_frame_overview(const QJsonObject &params, QJsonValue &result,
                                                    int &errCode, QString &errMsg)
{
  // ---- parse params ------------------------------------------------------
  QString outPath = params.value(QStringLiteral("out_path")).toString();
  if(outPath.isEmpty())
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("out_path is required (absolute path for the grid PNG; the "
                 ".json sidecar is written next to it)");
    return false;
  }

  qint64 eidMin = params.contains(QStringLiteral("eid_min"))
                      ? params.value(QStringLiteral("eid_min")).toVariant().toLongLong()
                      : 0;
  qint64 eidMax = params.contains(QStringLiteral("eid_max"))
                      ? params.value(QStringLiteral("eid_max")).toVariant().toLongLong()
                      : -1;
  int stride = params.contains(QStringLiteral("stride"))
                   ? (int)params.value(QStringLiteral("stride")).toVariant().toLongLong()
                   : 1;
  if(stride < 1)
    stride = 1;

  int thumbSize = params.contains(QStringLiteral("thumb_size"))
                      ? (int)params.value(QStringLiteral("thumb_size")).toVariant().toLongLong()
                      : 192;
  if(thumbSize < 64 || thumbSize > 512)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("thumb_size must be between 64 and 512");
    return false;
  }

  QString outputKind = params.value(QStringLiteral("output"))
                           .toString(QStringLiteral("color"))
                           .toLower();
  if(outputKind != lit("color") && outputKind != lit("depth"))
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("output must be 'color' or 'depth'");
    return false;
  }
  bool wantDepth = (outputKind == lit("depth"));

  int maxThumbs = params.contains(QStringLiteral("max_thumbs"))
                      ? (int)params.value(QStringLiteral("max_thumbs")).toVariant().toLongLong()
                      : 500;
  if(maxThumbs < 1)
    maxThumbs = 1;

  // ---- pick draw actions from the UI-thread cache ------------------------
  QVector<const ActionDescription *> allDraws;
  collectDrawcalls(m_Ctx.CurRootActions(), allDraws);

  QVector<uint32_t> targetEids;
  targetEids.reserve(allDraws.size());
  int picked = 0;
  for(int i = 0; i < allDraws.size(); i++)
  {
    uint32_t eid = allDraws[i]->eventId;
    if((qint64)eid < eidMin)
      continue;
    if(eidMax >= 0 && (qint64)eid > eidMax)
      break;
    if((picked % stride) == 0)
    {
      targetEids.append(eid);
      if(targetEids.size() >= maxThumbs)
        break;
    }
    picked++;
  }

  if(targetEids.isEmpty())
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = lit("no draw actions matched the eid_min/eid_max/stride window");
    return false;
  }

  // Cache action lookup so we can fill out per-thumb metadata after the
  // replay-thread work completes (without holding pointers across the
  // BlockInvoke - same actions, same memory in m_Ctx, this is just hygiene).
  QHash<uint32_t, const ActionDescription *> actionByEid;
  for(const ActionDescription *a : allDraws)
    actionByEid.insert(a->eventId, a);

  // ---- replay-thread work: for each eid grab the RT thumbnail ------------
  // Each iteration produces a 32-bit RGBA QImage scaled to thumbSize square.
  // For aspect != 1 we letterbox into the cell so the eid label position is
  // always reliable.
  QVector<QImage> thumbs;
  thumbs.resize(targetEids.size());
  QVector<QJsonObject> entries;
  entries.resize(targetEids.size());

  QString failMsg;

  bool ok = replayInvoke(errCode, errMsg, [&, this](IReplayController *r) {
    for(int i = 0; i < targetEids.size(); i++)
    {
      uint32_t eid = targetEids[i];
      r->SetFrameEvent(eid, true);

      const PipeState &pipe = m_Ctx.CurPipelineState();

      // Pick the texture to snapshot.
      ResourceId snapId;
      int rtCount = 0;
      if(wantDepth)
      {
        Descriptor dt = pipe.GetDepthTarget();
        snapId = dt.resource;
      }
      else
      {
        rdcarray<Descriptor> outs = pipe.GetOutputTargets();
        rtCount = (int)outs.count();
        for(const Descriptor &d : outs)
        {
          if(d.resource != ResourceId())
          {
            snapId = d.resource;
            break;
          }
        }
      }

      QJsonObject entry;
      entry.insert(QStringLiteral("i"), i);
      entry.insert(QStringLiteral("eid"), (qint64)eid);

      const ActionDescription *act = actionByEid.value(eid, nullptr);
      if(act)
      {
        entry.insert(QStringLiteral("name"),
                     QString(act->GetName(m_Ctx.GetStructuredFile())));
        entry.insert(QStringLiteral("indexCount"), (qint64)act->numIndices);
        entry.insert(QStringLiteral("instanceCount"), (qint64)act->numInstances);
      }
      entry.insert(QStringLiteral("rtCount"), rtCount);

      // Shader & pipeline ids - cheap and high-signal for clustering.
      ResourceId ps = pipe.GetShader(ShaderStage::Pixel);
      ResourceId vs = pipe.GetShader(ShaderStage::Vertex);
      if(ps != ResourceId())
        entry.insert(QStringLiteral("ps"), mcp::jsonResourceId(ps));
      if(vs != ResourceId())
        entry.insert(QStringLiteral("vs"), mcp::jsonResourceId(vs));
      ResourceId gp = pipe.GetGraphicsPipelineObject();
      if(gp != ResourceId())
        entry.insert(QStringLiteral("pipeline"), mcp::jsonResourceId(gp));

      // Viewport (index 0; in practice we never need MRT viewport variance
      // for "what does this draw paint" - same width/height across slots).
      Viewport vp0 = pipe.GetViewport(0);
      if(vp0.width > 0.0f && vp0.height > 0.0f)
      {
        QJsonObject vp;
        vp.insert(QStringLiteral("w"), (double)vp0.width);
        vp.insert(QStringLiteral("h"), (double)vp0.height);
        entry.insert(QStringLiteral("viewport"), vp);
      }

      if(snapId == ResourceId())
      {
        // No target bound (rare for a Drawcall, but possible if the user
        // captured a corrupted state). Emit a placeholder grey cell so the
        // grid stays aligned with `entries[i]`.
        QImage placeholder(thumbSize, thumbSize, QImage::Format_RGB32);
        placeholder.fill(QColor(60, 60, 60));
        thumbs[i] = placeholder;
        entry.insert(QStringLiteral("snapResource"), QJsonValue::Null);
        entries[i] = entry;
        continue;
      }

      // Find the texture description so we know the dimensions.
      rdcarray<TextureDescription> texs = r->GetTextures();
      const TextureDescription *tex = NULL;
      for(const TextureDescription &t : texs)
      {
        if(t.resourceId == snapId)
        {
          tex = &t;
          break;
        }
      }
      if(!tex)
      {
        QImage placeholder(thumbSize, thumbSize, QImage::Format_RGB32);
        placeholder.fill(QColor(80, 0, 0));
        thumbs[i] = placeholder;
        entries[i] = entry;
        continue;
      }

      // Save the target as a full-resolution PNG into a temp file, then
      // reload + scale. SaveTexture handles ASTC/BCn decode, sRGB
      // normalisation, alpha handling. For depth we drive blackPoint /
      // whitePoint from GetMinMax so the visible range matches RenderDoc's
      // GUI default rather than a near-black 1.0-far-plane PNG.
      TextureSave save;
      save.resourceId = tex->resourceId;
      save.destType = FileType::PNG;
      save.mip = 0;
      save.slice.sliceIndex = 0;
      save.sample.sampleIndex = 0;

      if(wantDepth)
      {
        Subresource sub;
        sub.mip = 0;
        sub.slice = 0;
        sub.sample = 0;
        rdcpair<PixelValue, PixelValue> mm =
            r->GetMinMax(tex->resourceId, sub, CompType::Typeless);
        float lo = mm.first.floatValue[0];
        float hi = mm.second.floatValue[0];
        if(hi <= lo)
          hi = lo + 1e-4f;
        save.comp.blackPoint = lo;
        save.comp.whitePoint = hi;
        save.channelExtract = 0;    // R channel of depth
        entry.insert(QStringLiteral("depthRange"),
                     QJsonArray{(double)lo, (double)hi});
      }

      QTemporaryFile tmp(QDir::tempPath() + QStringLiteral("/rdmcp_ovw_XXXXXX.png"));
      tmp.setAutoRemove(true);
      if(!tmp.open())
      {
        failMsg = lit("failed to create temp file for eid ") + QString::number(eid);
        return;
      }
      QString tmpPath = tmp.fileName();
      tmp.close();

      ResultDetails res = r->SaveTexture(save, rdcstr(tmpPath.toUtf8().constData()));
      if(!res.OK())
      {
        // Don't abort the whole overview because one draw has an odd RT
        // format - emit a tinted placeholder and keep going.
        QImage placeholder(thumbSize, thumbSize, QImage::Format_RGB32);
        placeholder.fill(QColor(80, 80, 0));
        thumbs[i] = placeholder;
        entry.insert(QStringLiteral("saveError"), QString(res.Message()));
        entries[i] = entry;
        continue;
      }

      QImage full;
      if(!full.load(tmpPath))
      {
        QImage placeholder(thumbSize, thumbSize, QImage::Format_RGB32);
        placeholder.fill(QColor(80, 0, 80));
        thumbs[i] = placeholder;
        entry.insert(QStringLiteral("loadError"), lit("QImage::load failed"));
        entries[i] = entry;
        continue;
      }

      // Letterbox into thumbSize x thumbSize so labels align in the grid.
      QImage scaled = full.scaled(thumbSize, thumbSize, Qt::KeepAspectRatio,
                                  Qt::SmoothTransformation);
      QImage cell(thumbSize, thumbSize, QImage::Format_RGB32);
      cell.fill(QColor(20, 20, 20));
      {
        QPainter p(&cell);
        int dx = (thumbSize - scaled.width()) / 2;
        int dy = (thumbSize - scaled.height()) / 2;
        p.drawImage(dx, dy, scaled);
      }
      thumbs[i] = cell;

      entry.insert(QStringLiteral("snapResource"), mcp::jsonResourceId(snapId));
      entry.insert(QStringLiteral("snapWidth"), (qint64)tex->width);
      entry.insert(QStringLiteral("snapHeight"), (qint64)tex->height);
      entry.insert(QStringLiteral("snapFormat"), QString(tex->format.Name()));
      entries[i] = entry;
    }
  });

  if(!ok)
    return false;
  if(!failMsg.isEmpty())
  {
    errCode = RDMCP_ERR_INTERNAL;
    errMsg = failMsg;
    return false;
  }

  // ---- compose the grid + burn eid labels --------------------------------
  // Aim for a roughly 16:9 grid so the result fits on screen, but cap rows
  // so very large captures don't produce 10k-pixel-tall images that hit
  // image-viewer limits.
  int n = thumbs.size();
  int cols = (int)std::ceil(std::sqrt((double)n * 16.0 / 9.0));
  if(cols < 1)
    cols = 1;
  if(cols > n)
    cols = n;
  int rows = (n + cols - 1) / cols;

  QImage grid(cols * thumbSize, rows * thumbSize, QImage::Format_RGB32);
  grid.fill(QColor(10, 10, 10));

  // Font sized so 5 digits fit comfortably. Use a fixed-width font when
  // available so the AI doesn't misread '1' vs 'l' etc.
  QFont labelFont(QStringLiteral("Menlo"));
  if(!QFont(labelFont).exactMatch())
    labelFont = QFont(QStringLiteral("Monaco"));
  int fontPx = qMax(10, thumbSize / 12);
  labelFont.setPixelSize(fontPx);
  labelFont.setBold(true);

  {
    QPainter p(&grid);
    p.setFont(labelFont);
    for(int i = 0; i < n; i++)
    {
      int row = i / cols;
      int col = i % cols;
      int x = col * thumbSize;
      int y = row * thumbSize;
      p.drawImage(x, y, thumbs[i]);

      // Translucent label badge in the top-left corner.
      uint32_t eid = targetEids[i];
      QString label = QString::number(eid);
      QFontMetrics fm(labelFont);
      int textW = fm.horizontalAdvance(label);
      int textH = fm.height();
      int padX = qMax(2, fontPx / 3);
      int padY = qMax(1, fontPx / 6);
      QRect badge(x + 2, y + 2, textW + 2 * padX, textH + 2 * padY);
      p.fillRect(badge, QColor(0, 0, 0, 180));
      p.setPen(QColor(255, 255, 0));
      p.drawText(badge.adjusted(padX, padY, 0, 0), Qt::AlignLeft | Qt::AlignTop, label);
    }
  }

  if(!grid.save(outPath, "PNG"))
  {
    errCode = RDMCP_ERR_INTERNAL;
    errMsg = lit("failed to write grid PNG to ") + outPath;
    return false;
  }

  // ---- write JSON sidecar ------------------------------------------------
  QString jsonPath = outPath;
  if(jsonPath.endsWith(QStringLiteral(".png"), Qt::CaseInsensitive))
    jsonPath.chop(4);
  jsonPath += QStringLiteral(".json");

  QJsonArray entriesArr;
  for(const QJsonObject &e : entries)
    entriesArr.append(e);

  QJsonObject sidecar;
  sidecar.insert(QStringLiteral("out_path"), outPath);
  sidecar.insert(QStringLiteral("thumb_size"), thumbSize);
  sidecar.insert(QStringLiteral("cols"), cols);
  sidecar.insert(QStringLiteral("rows"), rows);
  sidecar.insert(QStringLiteral("count"), n);
  sidecar.insert(QStringLiteral("output"), outputKind);
  sidecar.insert(QStringLiteral("entries"), entriesArr);

  QFile jf(jsonPath);
  if(!jf.open(QIODevice::WriteOnly | QIODevice::Truncate))
  {
    errCode = RDMCP_ERR_INTERNAL;
    errMsg = lit("failed to write sidecar json to ") + jsonPath;
    return false;
  }
  jf.write(QJsonDocument(sidecar).toJson(QJsonDocument::Compact));
  jf.close();

  // ---- response: tiny, just the paths + grid summary ---------------------
  QJsonObject obj;
  obj.insert(QStringLiteral("outPath"), outPath);
  obj.insert(QStringLiteral("jsonPath"), jsonPath);
  obj.insert(QStringLiteral("thumbSize"), thumbSize);
  obj.insert(QStringLiteral("cols"), cols);
  obj.insert(QStringLiteral("rows"), rows);
  obj.insert(QStringLiteral("count"), n);
  obj.insert(QStringLiteral("output"), outputKind);
  obj.insert(QStringLiteral("totalDrawActions"), (qint64)allDraws.size());
  result = obj;
  return true;
}
