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

#include "BridgeJson.h"

#include <QJsonObject>
#include <QJsonValue>
#include "Code/Interface/QRDInterface.h"
#include "BridgeProtocol.h"

namespace mcp
{
QJsonValue jsonResourceId(ResourceId id)
{
  // Match the format the existing RenderDocMCP / qrenderdoc UI use:
  // "ResourceId::<n>". rdcstr's ToStr(ResourceId) does exactly that.
  return QJsonValue(QString(ToQStr(id)));
}

bool parseResourceIdNumber(const QJsonValue &v, quint64 &out, int &errCode, QString &errMsg)
{
  bool ok = false;
  quint64 n = 0;

  if(v.isDouble())
  {
    n = v.toVariant().toULongLong(&ok);
  }
  else if(v.isString())
  {
    QString s = v.toString();
    int sep = s.lastIndexOf(QStringLiteral("::"));
    QString numPart = (sep >= 0) ? s.mid(sep + 2) : s;
    n = numPart.toULongLong(&ok);
  }

  if(!ok)
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = QStringLiteral("invalid resource_id: expected 'ResourceId::<n>' or '<n>'");
    return false;
  }

  out = n;
  return true;
}

bool resourceIdMatchesNumber(ResourceId id, quint64 wanted)
{
  // ResourceId's numeric handle is only reachable via stringification.
  QString s = ToQStr(id);
  int sep = s.lastIndexOf(QStringLiteral("::"));
  QString numPart = (sep >= 0) ? s.mid(sep + 2) : s;
  bool ok = false;
  quint64 n = numPart.toULongLong(&ok);
  return ok && n == wanted;
}

bool requireInt(const QJsonObject &params, const QString &key, qint64 &out, int &errCode,
                QString &errMsg)
{
  if(!params.contains(key))
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = QStringLiteral("missing required parameter '%1'").arg(key);
    return false;
  }
  QJsonValue v = params.value(key);
  if(!v.isDouble())
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = QStringLiteral("parameter '%1' must be an integer").arg(key);
    return false;
  }
  out = v.toVariant().toLongLong();
  return true;
}

bool requireString(const QJsonObject &params, const QString &key, QString &out, int &errCode,
                   QString &errMsg)
{
  if(!params.contains(key))
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = QStringLiteral("missing required parameter '%1'").arg(key);
    return false;
  }
  QJsonValue v = params.value(key);
  if(!v.isString())
  {
    errCode = RDMCP_ERR_INVALID_PARAMS;
    errMsg = QStringLiteral("parameter '%1' must be a string").arg(key);
    return false;
  }
  out = v.toString();
  return true;
}

}    // namespace mcp
