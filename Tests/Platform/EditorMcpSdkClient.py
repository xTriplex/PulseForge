#!/usr/bin/env python3
"""Bridge the PowerShell workflow acceptance to the official MCP Python client."""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import sys
import traceback
from importlib.metadata import version
from pathlib import Path
from typing import Any

from mcp import Client
from mcp.client.stdio import StdioServerParameters


EXPECTED_SDK_VERSION = "2.3.0"
EXPECTED_PROTOCOL_VERSION = "2026-07-28"


def emit(value: dict[str, Any]) -> None:
    sys.stdout.write(json.dumps(value, ensure_ascii=False, separators=(",", ":")) + "\n")
    sys.stdout.flush()


def configure_utf8_stdio() -> None:
    for stream in (sys.stdin, sys.stdout, sys.stderr):
        reconfigure = getattr(stream, "reconfigure", None)
        if reconfigure is not None:
            reconfigure(encoding="utf-8", errors="strict")


def model_to_json(value: Any) -> Any:
    if hasattr(value, "model_dump"):
        return value.model_dump(mode="json", by_alias=True, exclude_none=True)
    return value


async def run(args: argparse.Namespace) -> int:
    installed_version = version("mcp")
    if installed_version != EXPECTED_SDK_VERSION:
        raise RuntimeError(f"Expected official MCP SDK {EXPECTED_SDK_VERSION}, found {installed_version}.")

    server_environment = {
        "PATH": os.environ.get("PATH", ""),
        "PULSEFORGE_USER_DATA_DIR": str(args.user_data.resolve(strict=True)),
        "PULSEFORGE_EDITOR_SETTINGS_DIR": str(args.settings.resolve(strict=True)),
    }
    # The editor's Windows GLFW loader consults this variable when selecting Vulkan.
    if os.environ.get("VULKAN_SDK"):
        server_environment["VULKAN_SDK"] = os.environ["VULKAN_SDK"]

    server = StdioServerParameters(
        command=str(args.proxy.resolve(strict=True)),
        args=["--project", str(args.project.resolve(strict=True)), "--editor", str(args.editor.resolve(strict=True))],
        cwd=str(args.working_directory.resolve(strict=True)),
        env=server_environment,
    )

    async with Client(server, read_timeout_seconds=120.0) as client:
        if client.protocol_version != EXPECTED_PROTOCOL_VERSION:
            raise RuntimeError(
                f"Expected MCP protocol {EXPECTED_PROTOCOL_VERSION}, negotiated {client.protocol_version!r}."
            )
        emit({
            "type": "ready",
            "sdkVersion": installed_version,
            "protocolVersion": client.protocol_version,
            "serverInfo": model_to_json(client.server_info),
        })

        for line in sys.stdin:
            request: dict[str, Any] = {}
            try:
                parsed_request = json.loads(line)
                if not isinstance(parsed_request, dict):
                    raise ValueError("Control request must be a JSON object.")
                request = parsed_request
                request_id = request["id"]
                method = request["method"]
                if method == "tools/list":
                    result = await client.list_tools()
                    emit({"id": request_id, "result": {"tools": [model_to_json(tool) for tool in result.tools]}})
                elif method == "tools/call":
                    name = request["params"]["name"]
                    arguments = request["params"].get("arguments", {})
                    result = await client.call_tool(name, arguments)
                    emit({
                        "id": request_id,
                        "result": {
                            "isError": result.is_error,
                            "structuredContent": model_to_json(result.structured_content),
                            "content": [model_to_json(content) for content in result.content],
                        },
                    })
                else:
                    emit({"id": request_id, "error": {"message": f"Unsupported MCP bridge method: {method}"}})
            except Exception as error:  # Keep protocol failures visible to the acceptance driver.
                emit({"id": request.get("id"), "error": {"message": f"{type(error).__name__}: {error}"}})
        return 0


def main() -> int:
    configure_utf8_stdio()
    parser = argparse.ArgumentParser()
    parser.add_argument("--proxy", required=True, type=Path)
    parser.add_argument("--editor", required=True, type=Path)
    parser.add_argument("--project", required=True, type=Path)
    parser.add_argument("--working-directory", required=True, type=Path)
    parser.add_argument("--user-data", required=True, type=Path)
    parser.add_argument("--settings", required=True, type=Path)
    args = parser.parse_args()

    try:
        return asyncio.run(run(args))
    except Exception as error:
        print(f"Official MCP client startup failed: {type(error).__name__}: {error}", file=sys.stderr)
        traceback.print_exception(error, file=sys.stderr)
        sys.stderr.flush()
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
