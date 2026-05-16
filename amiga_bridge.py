from __future__ import annotations

import asyncio
import os
import struct
import sys
from typing import Awaitable, Callable, TypedDict


FRAME_OUTPUT = 1
FRAME_EXIT = 2

AMIGA_HOST = os.environ.get("AMIGA_CLI_HOST", "127.0.0.1")
AMIGA_PORT = int(os.environ.get("AMIGA_CLI_PORT", "31337"))

MAX_COMMAND_BYTES = int(os.environ.get("AMIGA_CLI_MAX_COMMAND_BYTES", "1024"))
MAX_FRAME_BYTES = int(os.environ.get("AMIGA_CLI_MAX_FRAME_BYTES", "65536"))
MAX_TRANSCRIPT_BYTES = int(os.environ.get("AMIGA_CLI_MAX_TRANSCRIPT_BYTES", "262144"))


class AmigaCliResult(TypedDict):
    command: str
    return_code: int
    output: str
    truncated: bool


OutputCallback = Callable[[str], Awaitable[None]]


async def read_exact(
    reader: asyncio.StreamReader,
    length: int,
    timeout_seconds: int,
) -> bytes:
    return await asyncio.wait_for(reader.readexactly(length), timeout=timeout_seconds)


async def call_amiga_streaming(
    command: str,
    timeout_seconds: int = 300,
    on_output: OutputCallback | None = None,
) -> AmigaCliResult:
    command = command.strip()
    if not command:
        raise ValueError("Command must not be empty")

    command_bytes = command.encode("latin-1", errors="replace")

    if len(command_bytes) > MAX_COMMAND_BYTES:
        raise ValueError(
            f"Command is too long: {len(command_bytes)} bytes; "
            f"maximum is {MAX_COMMAND_BYTES}"
        )

    reader, writer = await asyncio.wait_for(
        asyncio.open_connection(AMIGA_HOST, AMIGA_PORT),
        timeout=timeout_seconds,
    )

    transcript_parts: list[str] = []
    transcript_bytes = 0
    truncated = False
    return_code: int | None = None

    try:
        writer.write(struct.pack("!I", len(command_bytes)))
        writer.write(command_bytes)
        await asyncio.wait_for(writer.drain(), timeout=timeout_seconds)

        while True:
            header = await read_exact(reader, 8, timeout_seconds)
            frame_type, payload_length = struct.unpack("!II", header)

            if payload_length > MAX_FRAME_BYTES:
                raise RuntimeError(
                    f"Amiga daemon sent an over-large frame: {payload_length} bytes"
                )

            payload = (
                await read_exact(reader, payload_length, timeout_seconds)
                if payload_length
                else b""
            )

            if frame_type == FRAME_OUTPUT:
                text = payload.decode("latin-1", errors="replace")

                if on_output is not None:
                    await on_output(text)

                if transcript_bytes < MAX_TRANSCRIPT_BYTES:
                    remaining = MAX_TRANSCRIPT_BYTES - transcript_bytes
                    stored_payload = payload[:remaining]
                    transcript_parts.append(
                        stored_payload.decode("latin-1", errors="replace")
                    )
                    transcript_bytes += len(stored_payload)

                    if len(payload) > remaining:
                        truncated = True
                else:
                    truncated = True

            elif frame_type == FRAME_EXIT:
                if payload_length != 4:
                    raise RuntimeError("Invalid exit frame length from Amiga daemon")

                return_code = struct.unpack("!i", payload)[0]
                break

            else:
                raise RuntimeError(f"Unknown frame type from Amiga daemon: {frame_type}")

    finally:
        writer.close()
        try:
            await writer.wait_closed()
        except Exception:
            pass

    if return_code is None:
        raise RuntimeError("Amiga daemon closed without sending an exit frame")

    output = "".join(transcript_parts)
    if truncated:
        output += "\n[transcript truncated on host side]\n"

    return {
        "command": command,
        "return_code": return_code,
        "output": output,
        "truncated": truncated,
    }


async def main() -> int:
    command = " ".join(sys.argv[1:]) or "version"

    async def print_chunk(text: str) -> None:
        print(text, end="", flush=True)

    try:
        result = await call_amiga_streaming(
            command,
            timeout_seconds=300,
            on_output=print_chunk,
        )
    except Exception as exc:
        print(f"\nError: {exc}", file=sys.stderr)
        return 1

    print(f"\n[Amiga return code: {result['return_code']}]")
    return 0


if __name__ == "__main__":
    if sys.platform == "win32":
        asyncio.set_event_loop_policy(asyncio.WindowsSelectorEventLoopPolicy())

    raise SystemExit(asyncio.run(main()))
