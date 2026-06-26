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
