from __future__ import annotations

import argparse
import asyncio
import sys

from mcp.server.fastmcp import Context, FastMCP

from amiga_bridge import AmigaCliResult, call_amiga_streaming


mcp = FastMCP("WinUAE Amiga Workbench CLI")
_amiga_command_lock = asyncio.Lock()


def split_log_chunks(text: str, size: int = 800) -> list[str]:
    if not text:
        return []

    chunks: list[str] = []
    start = 0

    while start < len(text):
        chunks.append(text[start : start + size])
        start += size

    return chunks


@mcp.tool()
async def amiga_cli_stream(
    command: str,
    ctx: Context,
    timeout_seconds: int = 300,
) -> AmigaCliResult:
    """
    Run one non-interactive AmigaDOS command and stream output as MCP log
    notifications while also returning the final transcript.

    Examples:
      command="version"
      command="dir"
      command="list C:"
      command="avail"
    """
    if timeout_seconds < 1 or timeout_seconds > 3600:
        raise ValueError("timeout_seconds must be between 1 and 3600")

    bytes_seen = 0

    async def notify_output(text: str) -> None:
        nonlocal bytes_seen

        bytes_seen += len(text.encode("latin-1", errors="replace"))

        for part in split_log_chunks(text):
            # This is the live console output path for MCP clients that show logs.
            await ctx.info(part)

        # Some clients show progress more visibly than logs.
        await ctx.report_progress(
            progress=float(bytes_seen),
            total=None,
            message=f"{bytes_seen} bytes received from Amiga CLI",
        )

    if _amiga_command_lock.locked():
        await ctx.info("Waiting for the Amiga CLI daemon to finish the active command")

    async with _amiga_command_lock:
        await ctx.info(f"Running Amiga command: {command}")

        try:
            result = await call_amiga_streaming(
                command,
                timeout_seconds=timeout_seconds,
                on_output=notify_output,
            )
        except Exception as exc:
            await ctx.info(f"Amiga command failed: {exc}")
            raise

    await ctx.info(f"Amiga command exited with return code {result['return_code']}")
    return result


@mcp.tool()
async def amiga_daemon_shutdown(ctx: Context, timeout_seconds: int = 300) -> AmigaCliResult:
    """
    Ask the Amiga-side daemon to shut down cleanly.
    """
    if timeout_seconds < 1 or timeout_seconds > 300:
        raise ValueError("timeout_seconds must be between 1 and 300")

    async with _amiga_command_lock:
        await ctx.info("Requesting Amiga CLI daemon shutdown")
        result = await call_amiga_streaming(
            "__mcp_daemon_shutdown__",
            timeout_seconds=timeout_seconds,
            on_output=ctx.info,
        )

    await ctx.info(f"Amiga daemon shutdown request exited with return code {result['return_code']}")
    return result


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Run the Amiga MCP server.")
    parser.add_argument(
        "--transport",
        choices=("stdio", "sse", "streamable-http"),
        default="stdio",
        help="MCP transport to use. Default: stdio.",
    )
    parser.add_argument(
        "--host",
        default="127.0.0.1",
        help="Host for sse or streamable-http transports. Default: 127.0.0.1.",
    )
    parser.add_argument(
        "--port",
        type=int,
        default=8000,
        help="Port for sse or streamable-http transports. Default: 8000.",
    )
    parser.add_argument(
        "--mount-path",
        default=None,
        help="Optional mount path for the sse transport.",
    )
    return parser.parse_args()


if __name__ == "__main__":
    if sys.platform == "win32":
        asyncio.set_event_loop_policy(asyncio.WindowsSelectorEventLoopPolicy())

    args = parse_args()
    mcp.settings.host = args.host
    mcp.settings.port = args.port
    mcp.run(transport=args.transport, mount_path=args.mount_path)
