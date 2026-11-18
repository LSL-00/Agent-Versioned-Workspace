"""Run two independent Windows processes against an existing workspace root."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def record(operation, stream, data, offset):
    info = os.fstat(stream.fileno())
    return {
        "operation": operation,
        "pid": os.getpid(),
        "file_id": info.st_ino,
        "volume_id": info.st_dev,
        "offset": offset,
        "length": len(data),
        "bytes_hex": data.hex(),
        "sha256": hashlib.sha256(data).hexdigest(),
        "time_ns": time.time_ns(),
    }


def child(role, path):
    if role == "writer":
        with path.open("xb", buffering=0) as stream:
            data = b"ABCD"
            if stream.write(data) != len(data):
                raise OSError("short write")
            os.fsync(stream.fileno())
            output = record("write", stream, data, 0)
            print(json.dumps(output), flush=True)
            if sys.stdin.readline().strip() != "close":
                raise RuntimeError("missing close signal")
    else:
        with path.open("rb", buffering=0) as stream:
            stream.seek(1)
            data = stream.read(2)
            print(json.dumps(record("read", stream, data, 1)), flush=True)


def run(root):
    with tempfile.TemporaryDirectory(prefix="proj62-a3-", dir=root) as directory:
        path = Path(directory) / "sample.bin"
        command = [sys.executable, str(Path(__file__).resolve())]
        with subprocess.Popen(
            command + ["--child", "writer", str(path)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
        ) as writer:
            try:
                write = json.loads(writer.stdout.readline())
                read = json.loads(subprocess.check_output(
                    command + ["--child", "reader", str(path)], text=True, timeout=15,
                ))
            finally:
                if writer.poll() is None:
                    try:
                        writer.stdin.write("close\n")
                        writer.stdin.flush()
                        writer.wait(timeout=5)
                    except BrokenPipeError:
                        writer.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        writer.kill()
                        writer.wait()

        if writer.returncode != 0:
            raise RuntimeError("writer process failed")
        if write["pid"] == read["pid"]:
            raise AssertionError("writer and reader must be different processes")
        if not write["file_id"] or (
            write["volume_id"], write["file_id"]
        ) != (read["volume_id"], read["file_id"]):
            raise AssertionError("both opens must resolve to the same nonzero file identity")
        if (write["bytes_hex"], read["offset"], read["bytes_hex"]) != ("41424344", 1, "4243"):
            raise AssertionError("expected writer ABCD and reader BC at offset 1")
        return {"result": "PASS", "root": str(root), "events": [write, read]}


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "--child":
        child(sys.argv[2], Path(sys.argv[3]))
        return
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    output = json.dumps(run(args.root.resolve(strict=True)), indent=2) + "\n"
    print(output, end="")
    if args.output:
        args.output.write_text(output, encoding="utf-8")


if __name__ == "__main__":
    main()
