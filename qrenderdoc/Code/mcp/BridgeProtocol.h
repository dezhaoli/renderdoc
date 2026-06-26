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

// MCP Native Automation Bridge protocol constants. Kept in a single header so
// the Python MCP client and the C++ side stay in sync.

#pragma once

#define RDMCP_BRIDGE_VERSION "0.1.0"

// Environment variable that enables the bridge. The bridge stays disabled
// unless this is set to a non-zero integer when qrenderdoc starts.
#define RDMCP_BRIDGE_ENV "RENDERDOC_MCP_BRIDGE"

// QLocalSocket server name. The actual server name is "<prefix>-<pid>" so that
// multiple qrenderdoc instances can coexist on the same machine.
#define RDMCP_BRIDGE_SOCKET_PREFIX "renderdoc-mcp-bridge"

// Framing uses LSP-style headers: "Content-Length: N\r\n\r\n<json>".
#define RDMCP_BRIDGE_HEADER "Content-Length"

// JSON-RPC error codes (subset of the JSON-RPC 2.0 spec).
#define RDMCP_ERR_PARSE -32700
#define RDMCP_ERR_INVALID_REQUEST -32600
#define RDMCP_ERR_METHOD_NOT_FOUND -32601
#define RDMCP_ERR_INVALID_PARAMS -32602
#define RDMCP_ERR_INTERNAL -32603

// Domain-specific error codes.
#define RDMCP_ERR_NO_CAPTURE -32010
