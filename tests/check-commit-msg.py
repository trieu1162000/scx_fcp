#!/usr/bin/env python3
"""Commit-message gate used by .githooks/commit-msg."""
import subprocess
import sys
from pathlib import Path

here = Path(__file__).resolve().parent
if len(sys.argv) != 2:
    print("usage: check-commit-msg.py <message-file>", file=sys.stderr)
    raise SystemExit(2)
raise SystemExit(
    subprocess.call(
        [sys.executable, str(here / "check-public.py"), "--message-file", sys.argv[1]]
    )
)
