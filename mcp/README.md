# renderdoc-mcp

MCP (Model Context Protocol) server that surfaces RenderDoc capture-analysis
tools to AI agents.

This server is the **client side** of the Native Automation Bridge that lives
in this fork's `qrenderdoc` (see `qrenderdoc/Code/mcp/`). It talks JSON-RPC
over a local Unix socket / Windows named pipe — no file IPC, no extension
sandbox, no GIL gymnastics. The bridge in qrenderdoc must be running for any
tool to work; see "Launching" below.

Compared to the older [`RenderDocMCP`](https://github.com/dezhaoli/RenderDocMCP)
which loaded a Python extension *inside* the RenderDoc process, this version:

- runs in its own Python process under any modern interpreter (3.10+)
- gets direct, atomic access to `IReplayController` / `CaptureContext` /
  `PipeState` instead of bumping against the in-process Python's stdlib-only
  module set
- requires the matching fork of qrenderdoc (this repo, `mcp-bridge` branch)
  built with the bridge enabled

## Launching

1. Build qrenderdoc with the bridge code (already in this fork):
   ```
   d-renderdoc build --platform macos --config Debug
   ```
2. Start it with the bridge listening:
   ```
   d-renderdoc start --mcp-bridge
   ```
3. In the qrenderdoc UI, connect any remote replay host you need and open
   a `.rdc`. The MCP server attaches to the running qrenderdoc — it never
   spawns one.
4. Wire it into your AI client:
   ```jsonc
   {
     "mcpServers": {
       "renderdoc-fork": {
         "command": "uv",
         "args": [
           "run", "--project",
           "/path/to/renderdoc/mcp", "renderdoc-mcp"
         ]
       }
     }
   }
   ```

The Python server discovers the bridge socket automatically as
`$TMPDIR/renderdoc-mcp-bridge-<pid>` (matching what `QLocalServer` actually
creates on macOS / Linux — Qt uses `QDir::tempPath()`, not `/tmp`).

## Architecture

```
AI client (Claude / CodeBuddy / ...)
   │ stdio MCP
   ▼
renderdoc-mcp (this package)                 ← Python, high-level tools
   │ JSON-RPC over QLocalSocket
   ▼
qrenderdoc bridge (Code/mcp/AutomationBridge) ← C++, atomic commands
   │ BlockInvoke / direct ctx access
   ▼
IReplayController / CaptureContext / PipeState
```

The high-level tools (`get_frame_summary`, `find_draws_by_*`, etc.) are
composed in Python out of the atomic bridge commands. Adding a new tool
typically does not require recompiling qrenderdoc.
