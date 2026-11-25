"""Deterministic fixture worker, not claimed to be a real coding Agent."""

from pathlib import Path


target = Path("parser.py")
before = target.read_text(encoding="utf-8")
needle = "return left - right"
if needle not in before:
    raise SystemExit("expected defect not found")
target.write_text(before.replace(needle, "return left + right"), encoding="utf-8")
