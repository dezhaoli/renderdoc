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

#include "AutomationBridge.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLocalServer>
#include <QLocalSocket>
#include "BridgeProtocol.h"

AutomationBridge::AutomationBridge(ICaptureContext &ctx, QObject *parent)
    : QObject(parent), m_Ctx(ctx)
{
  m_ServerName =
      QStringLiteral("%1-%2").arg(QStringLiteral(RDMCP_BRIDGE_SOCKET_PREFIX)).arg(QCoreApplication::applicationPid());

  if(!startServer())
  {
    qWarning("MCP bridge: failed to start on '%s'", qPrintable(m_ServerName));
    return;
  }

  // Register so we get capture / event notifications. CaptureContext invokes
  // these on the UI thread.
  m_Ctx.AddCaptureViewer(this);

  qInfo("MCP bridge: listening on QLocalServer '%s'", qPrintable(m_ServerName));
}

AutomationBridge::~AutomationBridge()
{
  // CaptureContext may have already been torn down if ~CaptureContext ran
  // first, but at this point we're still inside main() before
  // RENDERDOC_ShutdownReplay, so ctx is alive. Detach defensively.
  m_Ctx.RemoveCaptureViewer(this);
  stopServer();
}

bool AutomationBridge::startServer()
{
  m_Server = new QLocalServer(this);

  // Allow re-binding if a stale socket file is left behind from a prior crash
  // (Unix only; harmless on Windows named pipes).
  QLocalServer::removeServer(m_ServerName);

  // Restrict to the current user; nobody else on the machine should be able
  // to drive our qrenderdoc instance.
  m_Server->setSocketOptions(QLocalServer::UserAccessOption);

  if(!m_Server->listen(m_ServerName))
  {
    delete m_Server;
    m_Server = NULL;
    return false;
  }

  connect(m_Server, &QLocalServer::newConnection, this, &AutomationBridge::onNewConnection);
  return true;
}

void AutomationBridge::stopServer()
{
  if(!m_Server)
    return;

  // Close every live client first so signal connections don't fire during
  // teardown.
  const QList<QLocalSocket *> clients = m_RxBuffers.keys();
  for(QLocalSocket *c : clients)
  {
    c->disconnect(this);
    c->disconnectFromServer();
    c->deleteLater();
  }
  m_RxBuffers.clear();

  m_Server->close();
  m_Server->deleteLater();
  m_Server = NULL;
}

void AutomationBridge::OnCaptureLoaded()
{
  // No-op for v1. Status is computed on demand inside get_capture_status.
}

void AutomationBridge::OnCaptureClosed()
{
}

void AutomationBridge::OnSelectedEventChanged(uint32_t /*eventId*/)
{
}

void AutomationBridge::OnEventChanged(uint32_t /*eventId*/)
{
}

void AutomationBridge::onNewConnection()
{
  while(m_Server && m_Server->hasPendingConnections())
  {
    QLocalSocket *client = m_Server->nextPendingConnection();
    if(!client)
      continue;

    m_RxBuffers.insert(client, QByteArray());

    connect(client, &QLocalSocket::readyRead, this, &AutomationBridge::onClientReadyRead);
    connect(client, &QLocalSocket::disconnected, this, &AutomationBridge::onClientDisconnected);
  }
}

void AutomationBridge::onClientReadyRead()
{
  QLocalSocket *client = qobject_cast<QLocalSocket *>(sender());
  if(!client)
    return;

  auto it = m_RxBuffers.find(client);
  if(it == m_RxBuffers.end())
    return;

  it.value().append(client->readAll());
  drainClient(client);
}

void AutomationBridge::onClientDisconnected()
{
  QLocalSocket *client = qobject_cast<QLocalSocket *>(sender());
  if(!client)
    return;

  m_RxBuffers.remove(client);
  client->deleteLater();
}

// Parse as many "Content-Length: N\r\n\r\n<body>" frames as we have in the
// buffer, dispatch each, and leave any partial trailing data for the next read.
void AutomationBridge::drainClient(QLocalSocket *client)
{
  while(true)
  {
    auto it = m_RxBuffers.find(client);
    if(it == m_RxBuffers.end())
      return;

    QByteArray &buf = it.value();

    int headerEnd = buf.indexOf("\r\n\r\n");
    if(headerEnd < 0)
      return;    // wait for more header data

    QByteArray headerBlock = buf.left(headerEnd);
    int contentLength = -1;

    // Parse headers, case-insensitive, only Content-Length is required.
    const QList<QByteArray> headerLines = headerBlock.split('\n');
    for(const QByteArray &raw : headerLines)
    {
      QByteArray line = raw.trimmed();
      int colon = line.indexOf(':');
      if(colon <= 0)
        continue;
      QByteArray key = line.left(colon).trimmed().toLower();
      QByteArray val = line.mid(colon + 1).trimmed();
      if(key == QByteArrayLiteral("content-length"))
      {
        bool ok = false;
        contentLength = val.toInt(&ok);
        if(!ok)
          contentLength = -1;
      }
    }

    if(contentLength < 0)
    {
      // Malformed header; drop everything up to and including the header
      // separator so we don't loop forever.
      buf.remove(0, headerEnd + 4);
      sendError(client, QJsonValue(), RDMCP_ERR_PARSE, lit("missing Content-Length"));
      continue;
    }

    int frameStart = headerEnd + 4;
    if(buf.size() - frameStart < contentLength)
      return;    // wait for more body data

    QByteArray body = buf.mid(frameStart, contentLength);
    buf.remove(0, frameStart + contentLength);

    QJsonParseError perr;
    QJsonDocument doc = QJsonDocument::fromJson(body, &perr);
    if(perr.error != QJsonParseError::NoError || !doc.isObject())
    {
      sendError(client, QJsonValue(), RDMCP_ERR_PARSE, perr.errorString());
      continue;
    }

    dispatch(client, doc.object());
  }
}

void AutomationBridge::dispatch(QLocalSocket *client, const QJsonObject &req)
{
  QJsonValue id = req.value(QStringLiteral("id"));
  QString method = req.value(QStringLiteral("method")).toString();
  QJsonObject params = req.value(QStringLiteral("params")).toObject();

  if(method.isEmpty())
  {
    sendError(client, id, RDMCP_ERR_INVALID_REQUEST, lit("missing 'method'"));
    return;
  }

  QJsonValue result;
  int errCode = 0;
  QString errMsg;
  bool ok = false;

  if(method == QStringLiteral("ping"))
    ok = cmd_ping(params, result, errCode, errMsg);
  else if(method == QStringLiteral("get_capabilities"))
    ok = cmd_get_capabilities(params, result, errCode, errMsg);
  else if(method == QStringLiteral("get_capture_status"))
    ok = cmd_get_capture_status(params, result, errCode, errMsg);
  else if(method == QStringLiteral("list_actions"))
    ok = cmd_list_actions(params, result, errCode, errMsg);
  else if(method == QStringLiteral("select_event"))
    ok = cmd_select_event(params, result, errCode, errMsg);
  else if(method == QStringLiteral("get_pipeline_state"))
    ok = cmd_get_pipeline_state(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.get_api_properties"))
    ok = cmd_replay_get_api_properties(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.get_root_actions"))
    ok = cmd_replay_get_root_actions(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.set_frame_event"))
    ok = cmd_replay_set_frame_event(params, result, errCode, errMsg);
  else if(method == QStringLiteral("ctx.get_action"))
    ok = cmd_ctx_get_action(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.get_pipeline_summary"))
    ok = cmd_replay_get_pipeline_summary(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.get_used_descriptors"))
    ok = cmd_replay_get_used_descriptors(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.get_shader_reflection"))
    ok = cmd_replay_get_shader_reflection(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.disassemble_shader"))
    ok = cmd_replay_disassemble_shader(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.get_cbuffer_contents"))
    ok = cmd_replay_get_cbuffer_contents(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.get_textures"))
    ok = cmd_replay_get_textures(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.get_buffers"))
    ok = cmd_replay_get_buffers(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.get_texture_data"))
    ok = cmd_replay_get_texture_data(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.get_buffer_data"))
    ok = cmd_replay_get_buffer_data(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.fetch_counters"))
    ok = cmd_replay_fetch_counters(params, result, errCode, errMsg);
  else if(method == QStringLiteral("ctx.get_resource_name"))
    ok = cmd_ctx_get_resource_name(params, result, errCode, errMsg);
  else if(method == QStringLiteral("gui.load_capture"))
    ok = cmd_gui_load_capture(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.scan_draws"))
    ok = cmd_replay_scan_draws(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.replace_shader_source"))
    ok = cmd_replay_replace_shader_source(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.revert_shader_replacement"))
    ok = cmd_replay_revert_shader_replacement(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.debug_pixel"))
    ok = cmd_replay_debug_pixel(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.pixel_history"))
    ok = cmd_replay_pixel_history(params, result, errCode, errMsg);
  else if(method == QStringLiteral("replay.get_frame_overview"))
    ok = cmd_replay_get_frame_overview(params, result, errCode, errMsg);
  else
  {
    sendError(client, id, RDMCP_ERR_METHOD_NOT_FOUND, lit("unknown method: ") + method);
    return;
  }

  if(ok)
    sendResult(client, id, result);
  else
    sendError(client, id, errCode != 0 ? errCode : RDMCP_ERR_INTERNAL,
              errMsg.isEmpty() ? lit("command failed") : errMsg);
}

void AutomationBridge::sendResult(QLocalSocket *client, const QJsonValue &id, const QJsonValue &result)
{
  QJsonObject resp;
  resp.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
  resp.insert(QStringLiteral("id"), id);
  resp.insert(QStringLiteral("result"), result);
  writeFrame(client, QJsonDocument(resp).toJson(QJsonDocument::Compact));
}

void AutomationBridge::sendError(QLocalSocket *client, const QJsonValue &id, int code,
                                 const QString &message)
{
  QJsonObject err;
  err.insert(QStringLiteral("code"), code);
  err.insert(QStringLiteral("message"), message);

  QJsonObject resp;
  resp.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
  resp.insert(QStringLiteral("id"), id);
  resp.insert(QStringLiteral("error"), err);
  writeFrame(client, QJsonDocument(resp).toJson(QJsonDocument::Compact));
}

void AutomationBridge::writeFrame(QLocalSocket *client, const QByteArray &payload)
{
  if(!client || client->state() != QLocalSocket::ConnectedState)
    return;

  QByteArray header = QByteArrayLiteral("Content-Length: ") + QByteArray::number(payload.size()) +
                      QByteArrayLiteral("\r\n\r\n");
  client->write(header);
  client->write(payload);
  client->flush();
}

bool AutomationBridge::replayInvoke(int &errCode, QString &errMsg,
                                    std::function<void(IReplayController *)> cb)
{
  if(!m_Ctx.IsCaptureLoaded())
  {
    errCode = RDMCP_ERR_NO_CAPTURE;
    errMsg = lit("no capture loaded");
    return false;
  }

  // BlockInvoke synchronously marshals the callback onto the replay thread and
  // waits for it to return. Same pattern as qrenderdoc's own GUI code (e.g.
  // TextureViewer.cpp:700). The UI thread is blocked for the duration; for
  // expensive commands (large GetTextureData / GetBufferData) we accept a
  // brief UI freeze, matching qrenderdoc's existing behaviour.
  m_Ctx.Replay().BlockInvoke(
      [cb = std::move(cb)](IReplayController *c) { cb(c); });

  return true;
}
