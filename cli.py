#!/usr/bin/env python3
"""Root CLI entrypoint shim delegating to ``offline.cli``."""

from __future__ import annotations

import sys

from offline.cli import main

if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
