# Amiga MCP CLI Bridge

Run AmigaDOS commands in WinUAE from an MCP client.

## Pieces

- `amigacli_daemon.c` - AmigaOS daemon using `bsdsocket.library`; runs commands and streams output.
- `amiga_bridge.py` - host-side TCP bridge/client.
- `amiga_mcp.py` - MCP server exposing `amiga_cli_stream`.

Do not expose the daemon to an untrusted network. It runs shell commands received over TCP.

## Build

Install VBCC for m68k AmigaOS with VASM/VLINK and AmigaOS headers. Then set your environment so `vc` is on `PATH` and `VBCC` points at the m68k AmigaOS target directory.

Compile:

```sh
vc +aos68k -o=amigacli_daemon amigacli_daemon.c
```

This produces the Amiga executable `amigacli_daemon`.

If using an `amiga-dev` style VBCC package, the `aos68k` config should search VBCC headers before NDK headers:

```text
-I"%VBCC%/include" -I"%VBCC%/ndk/include_h" -I"%VBCC%/netinclude"
```

## Run On AmigaOS

Copy `amigacli_daemon` into the WinUAE Amiga environment and start it from an Amiga Shell:

```text
amigacli_daemon 31337 127.0.0.1
```

Requirements:

- `bsdsocket.library` enabled in WinUAE
- `PIPE:` available

The daemon runs each request through a temporary `T:` script using a real
`C:Execute` CLI process, with stdout connected to `PIPE:` for streaming back to
the host. This keeps Amiga shell features such as multi-line command batches,
redirection, and command piping available while avoiding interactive requesters.

Commands that need an interactive-style shell, such as SAS/C `lmk`, can be
prefixed with `@console`. This mode launches a temporary `NewShell CON:...`
using a generated script, captures that shell's output to a temporary file, and
then streams the captured output back to the host:

```text
@console
cd Work:project/module
lmk
```

## Run The MCP Server

Install Python deps:

```sh
python -m pip install "mcp[cli]"
```

Start the MCP server:

```sh
python amiga_mcp.py
```

Or run it as a separate TCP-accessible MCP service on localhost:

```sh
python amiga_mcp.py --transport streamable-http --host 127.0.0.1 --port 8000
```

The streamable HTTP endpoint is:

```text
http://127.0.0.1:8000/mcp
```

SSE transport is also available:

```sh
python amiga_mcp.py --transport sse --host 127.0.0.1 --port 8000
```

Tool:

```text
amiga_cli_stream(command, timeout_seconds=300)
```

Example commands:

```text
version
dir
list C:
avail
```

## Test Without MCP

```sh
python amiga_bridge.py version
python amiga_bridge.py "dir C:"
```

## Configuration

Environment variables:

| Variable | Default |
| --- | --- |
| `AMIGA_CLI_HOST` | `127.0.0.1` |
| `AMIGA_CLI_PORT` | `31337` |
| `AMIGA_CLI_MAX_COMMAND_BYTES` | `1024` |
| `AMIGA_CLI_MAX_FRAME_BYTES` | `65536` |
| `AMIGA_CLI_MAX_TRANSCRIPT_BYTES` | `262144` |

## Protocol

Request:

```text
uint32_be command_length
command bytes
```

Response frames:

```text
uint32_be frame_type
uint32_be payload_length
payload bytes
```

Frame types:

- `1` output chunk
- `2` signed 32-bit big-endian exit code

Text is encoded as Latin-1.
