"""Capture the read/overwrite/read ground truth for A/B integration."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from two_process_io import record


def read_slice(stream):
    stream.seek(1)
    data = stream.read(2)
    print(json.dumps(record("read", stream, data, 1)), flush=True)


def reader(path):
    with Path(path).open("rb", buffering=0) as stream:
        read_slice(stream)
        if sys.stdin.readline().strip() != "read":
            raise RuntimeError("missing second read signal")
        read_slice(stream)
        stream.seek(3)
        tail = stream.read(4)
        print(json.dumps(record("read", stream, tail, 3)), flush=True)


def write_version(path, mode, data):
    with path.open(mode, buffering=0) as stream:
        if stream.write(data) != len(data):
            raise OSError("short write")
        os.fsync(stream.fileno())
        return record("write", stream, data, 0)


def verify_transition(root, path, mode):
    initial = write_version(path, mode, b"ABCD")
    command = [sys.executable, str(Path(__file__).resolve()), "--reader", str(path)]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True) as process:
        try:
            old_read = json.loads(process.stdout.readline())
            overwrite = write_version(path, "r+b", b"WXYZ")
            output, _ = process.communicate("read\n", timeout=15)
            if process.returncode != 0:
                raise RuntimeError("reader failed")
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
    new_read, tail_read = map(json.loads, output.splitlines())

    events = [initial, old_read, overwrite, new_read, tail_read]
    if [e["bytes_hex"] for e in events] != ["41424344", "4243", "5758595a", "5859", "5a"]:
        raise AssertionError("unexpected bytes across overwrite or short read")
    if len({(e["volume_id"], e["file_id"]) for e in events}) != 1 or not initial["file_id"]:
        raise AssertionError("in-place overwrite should preserve file identity")
    if initial["pid"] == old_read["pid"] or not (
        old_read["pid"] == new_read["pid"] == tail_read["pid"]
    ):
        raise AssertionError("expected a single independent reader process")
    return {"result": "PASS", "root": str(root), "events": events}


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--reader":
        reader(sys.argv[2])
        return
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument('--existing-sample', action='store_true',
                        help='overwrite a four-byte sample.bin in the explicitly supplied root')
    args = parser.parse_args()
    root = Path(os.path.abspath(args.root)) if args.existing_sample else args.root.resolve(strict=True)
    if args.existing_sample:
        path = root / "sample.bin"
        if path.stat().st_size != 4:
            parser.error("existing sample.bin must be exactly four bytes")
        result = verify_transition(root, path, "r+b")
    else:
        with tempfile.TemporaryDirectory(prefix="proj62-a5-", dir=root) as directory:
            result = verify_transition(root, Path(directory) / "sample.bin", "xb")
    args.output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print("PASS: ABCD -> BC -> WXYZ -> XY; short read returned Z; stable file identity")


if __name__ == "__main__":
    main()
