#!/usr/bin/env python3
"""Exp#5: render PDFs from the current experiment summary."""
from pathlib import Path
import sys
sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from plot_common import main

if __name__ == '__main__':
    sys.exit(main(5))
