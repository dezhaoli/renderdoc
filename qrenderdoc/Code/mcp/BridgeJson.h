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

// JSON serialization helpers shared by all MCP bridge command handlers. Keeps
// boilerplate (ResourceId stringification, enum-name lookups, error paths) out
// of the command implementations.

#pragma once

#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include "Code/QRDUtils.h"

// Forward decl from renderdoc API.
struct ResourceId;
struct rdcstr;

namespace mcp
{
// Stringise a ResourceId in the canonical "ResourceId::<n>" form that the
// existing RenderDocMCP Python client already parses.
QJsonValue jsonResourceId(ResourceId id);

// Parse "ResourceId::<n>" or plain "<n>" into a raw numeric id. We don't
// construct a ResourceId from a uint64 here because ResourceId's id field is
// private (RenderDoc deliberately prevents external fabrication). Command
// handlers that need to address a specific resource must compare this
// numeric id against the stringification of resources they enumerate (i.e.
// GetTextures() / GetBuffers() and compare via jsonResourceId(...).toString()
// or directly via the uint64 inside ToStr).
bool parseResourceIdNumber(const QJsonValue &v, quint64 &out, int &errCode, QString &errMsg);

// True when a ResourceId's textual form matches the requested numeric id.
// Centralised here so every "find by resource_id" command behaves identically.
bool resourceIdMatchesNumber(ResourceId id, quint64 wanted);

// Stringise any DoStringise<T> specialisation, e.g. GraphicsAPI / ShaderStage
// / TextureType / ResourceFormat. Equivalent to ToQStr(value) but returns a
// QJsonValue so callers don't need to cast.
template <typename T>
inline QJsonValue jsonEnum(const T &value)
{
  return QJsonValue(ToQStr(value));
}

// Convenient param extraction: pull a required int/uint/string, fill errCode
// and errMsg if missing/wrong-type, and return false. Caller short-circuits.
bool requireInt(const QJsonObject &params, const QString &key, qint64 &out, int &errCode,
                QString &errMsg);
bool requireString(const QJsonObject &params, const QString &key, QString &out, int &errCode,
                   QString &errMsg);

}    // namespace mcp
