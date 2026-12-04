"""Verify extracted release files against the bundled SHA-256 manifest."""

import hashlib
from pathlib import Path
import re


def verify_release(root: Path) -> None:
    root = root.resolve()
    manifest = root / "FILES.sha256"
    if not manifest.is_file():
        raise SystemExit("Release manifest not found: FILES.sha256")
    entries = manifest.read_text(encoding="utf-8").splitlines()
    if not entries:
        raise SystemExit("Release manifest is empty: FILES.sha256")

    for line_number, line in enumerate(entries, start=1):
        match = re.fullmatch(r"([0-9a-f]{64})  (.+)", line)
        if not match:
            raise SystemExit(f"Invalid SHA-256 entry on manifest line {line_number}")
        expected_hash, filename = match.groups()
        relative_path = Path(filename)
        path = (root / relative_path).resolve()
        if relative_path.is_absolute() or not path.is_relative_to(root):
            raise SystemExit(f"Invalid release path: {filename}")
        if not path.is_file():
            raise SystemExit(f"Release file is missing: {filename}")
        if hashlib.sha256(path.read_bytes()).hexdigest() != expected_hash:
            raise SystemExit(f"SHA-256 mismatch: {filename}")

    print(f"PASS: verified SHA-256 for all {len(entries)} release files")


if __name__ == "__main__":
    verify_release(Path(__file__).absolute().parents[1])
