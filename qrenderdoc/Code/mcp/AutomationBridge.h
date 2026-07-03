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

// Native automation bridge: exposes a JSON-RPC control channel over a local
// socket (QLocalServer) so an out-of-process MCP server can drive qrenderdoc.
// Designed to be low-invasive: the bridge owns one QLocalServer, registers as
// an ICaptureViewer on the existing CaptureContext, and never touches replay
// state directly. It is created from main() only when RENDERDOC_MCP_BRIDGE is
// set, so default builds are unaffected.

#pragma once

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <functional>
#include "Code/Interface/QRDInterface.h"

class QLocalServer;
class QLocalSocket;
class QJsonObject;
class QJsonValue;
struct IReplayController;

class AutomationBridge : public QObject, public ICaptureViewer
{
  Q_OBJECT
public:
  explicit AutomationBridge(ICaptureContext &ctx, QObject *parent = NULL);
  ~AutomationBridge() override;

  // ICaptureViewer: invoked on UI thread by CaptureContext. We just cache
  // status; the actual reads happen on demand inside command handlers.
  void OnCaptureLoaded() override;
  void OnCaptureClosed() override;
  void OnSelectedEventChanged(uint32_t eventId) override;
  void OnEventChanged(uint32_t eventId) override;

  // Resolved server name, useful for logging / tests.
  QString serverName() const { return m_ServerName; }

private slots:
  void onNewConnection();
  void onClientReadyRead();
  void onClientDisconnected();

private:
  bool startServer();
  void stopServer();

  void drainClient(QLocalSocket *client);
  void dispatch(QLocalSocket *client, const QJsonObject &req);
  void sendResult(QLocalSocket *client, const QJsonValue &id, const QJsonValue &result);
  void sendError(QLocalSocket *client, const QJsonValue &id, int code, const QString &message);
  void writeFrame(QLocalSocket *client, const QByteArray &payload);

  // Command handler signature. All handlers run on the Qt UI thread. Handlers
  // that need replay-thread access use replayInvoke() below, which blocks the
  // UI thread until the callback returns (same pattern as TextureViewer etc.).
  typedef bool (AutomationBridge::*CommandHandler)(const QJsonObject &params, QJsonValue &result,
                                                   int &errCode, QString &errMsg);

  // Marshal a callback to the replay thread and block until it completes.
  // Refuses to run when no capture is loaded and reports a NO_CAPTURE error.
  // Returns true on success, false (with errCode/errMsg populated) otherwise.
  bool replayInvoke(int &errCode, QString &errMsg, std::function<void(IReplayController *)> cb);

  // v0.1 / v0.2 commands (UI-thread only).
  bool cmd_ping(const QJsonObject &params, QJsonValue &result, int &errCode, QString &errMsg);
  bool cmd_get_capabilities(const QJsonObject &params, QJsonValue &result, int &errCode,
                            QString &errMsg);
  bool cmd_get_capture_status(const QJsonObject &params, QJsonValue &result, int &errCode,
                              QString &errMsg);
  bool cmd_list_actions(const QJsonObject &params, QJsonValue &result, int &errCode,
                        QString &errMsg);
  bool cmd_select_event(const QJsonObject &params, QJsonValue &result, int &errCode,
                        QString &errMsg);
  bool cmd_get_pipeline_state(const QJsonObject &params, QJsonValue &result, int &errCode,
                              QString &errMsg);

  // P0 verification command: round-trip a BlockInvoke to the replay thread
  // and surface APIProperties. Equivalent to controller.GetAPIProperties()
  // but exercised through the new threading scaffolding.
  bool cmd_replay_get_api_properties(const QJsonObject &params, QJsonValue &result, int &errCode,
                                     QString &errMsg);

  // P1: atomic-RPC commands that mirror IReplayController one-to-one. The
  // Python MCP layer composes them into the higher-level tools.
  bool cmd_replay_get_root_actions(const QJsonObject &params, QJsonValue &result, int &errCode,
                                   QString &errMsg);
  bool cmd_replay_set_frame_event(const QJsonObject &params, QJsonValue &result, int &errCode,
                                  QString &errMsg);
  bool cmd_ctx_get_action(const QJsonObject &params, QJsonValue &result, int &errCode,
                          QString &errMsg);

  // P2: pipeline / shader / resource introspection.
  bool cmd_replay_get_pipeline_summary(const QJsonObject &params, QJsonValue &result, int &errCode,
                                       QString &errMsg);
  bool cmd_replay_get_used_descriptors(const QJsonObject &params, QJsonValue &result, int &errCode,
                                       QString &errMsg);
  bool cmd_replay_get_shader_reflection(const QJsonObject &params, QJsonValue &result, int &errCode,
                                        QString &errMsg);
  bool cmd_replay_disassemble_shader(const QJsonObject &params, QJsonValue &result, int &errCode,
                                     QString &errMsg);
  bool cmd_replay_get_cbuffer_contents(const QJsonObject &params, QJsonValue &result, int &errCode,
                                       QString &errMsg);
  bool cmd_replay_get_textures(const QJsonObject &params, QJsonValue &result, int &errCode,
                               QString &errMsg);
  bool cmd_replay_get_buffers(const QJsonObject &params, QJsonValue &result, int &errCode,
                              QString &errMsg);

  // P3: large data fetches.
  bool cmd_replay_get_texture_data(const QJsonObject &params, QJsonValue &result, int &errCode,
                                   QString &errMsg);
  bool cmd_replay_get_buffer_data(const QJsonObject &params, QJsonValue &result, int &errCode,
                                  QString &errMsg);

  // P4: counters + GUI / ctx helpers used by Python composer.
  bool cmd_replay_fetch_counters(const QJsonObject &params, QJsonValue &result, int &errCode,
                                 QString &errMsg);
  bool cmd_ctx_get_resource_name(const QJsonObject &params, QJsonValue &result, int &errCode,
                                 QString &errMsg);
  bool cmd_gui_load_capture(const QJsonObject &params, QJsonValue &result, int &errCode,
                            QString &errMsg);

  // P5: batched scan to avoid N round-trips for find_draws_by_*.
  bool cmd_replay_scan_draws(const QJsonObject &params, QJsonValue &result, int &errCode,
                             QString &errMsg);

  // P6: shader edit/replace + pixel debug + pixel history.
  bool cmd_replay_replace_shader_source(const QJsonObject &params, QJsonValue &result, int &errCode,
                                        QString &errMsg);
  bool cmd_replay_revert_shader_replacement(const QJsonObject &params, QJsonValue &result,
                                            int &errCode, QString &errMsg);
  bool cmd_replay_debug_pixel(const QJsonObject &params, QJsonValue &result, int &errCode,
                              QString &errMsg);
  bool cmd_replay_pixel_history(const QJsonObject &params, QJsonValue &result, int &errCode,
                                QString &errMsg);

  // P7: full-frame visual overview. Iterates draw actions, snapshots the
  // bound colour/depth target after each draw, packs all thumbnails into a
  // single grid PNG with the eid burned onto every cell, and emits a sidecar
  // JSON with row-major metadata. Long-running (~minutes for hundreds of
  // draws on remote replay) so callers must bump their RPC timeout.
  bool cmd_replay_get_frame_overview(const QJsonObject &params, QJsonValue &result, int &errCode,
                                     QString &errMsg);

  ICaptureContext &m_Ctx;
  QLocalServer *m_Server = NULL;
  QString m_ServerName;

  // Per-client receive buffer for the LSP-style "Content-Length" framing.
  QHash<QLocalSocket *, QByteArray> m_RxBuffers;
};
