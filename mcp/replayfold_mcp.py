#!/usr/bin/env python3
"""Cross-platform script entrypoint for ReplayFold MCP server."""

from pathlib import Path
import sys

_MCP_DIR = str(Path(__file__).resolve().parent)
if _MCP_DIR not in sys.path:
    sys.path.insert(0, _MCP_DIR)

from replayfold_mcp.server import main  # noqa: E402

if __name__ == "__main__":
    raise SystemExit(main())
