"""Measure read-only mappings and ordinary reads across an in-place overwrite on Windows."""
import argparse
import csv
import json
import mmap
import os
from pathlib import Path
import subprocess
import sys
import tempfile

SIZE = 4096
OFFSET = 65


def log_end(callbacks):
    if callbacks:
        with callbacks.open("rb") as stream:
            return stream.seek(0, os.SEEK_END)


def reader(path, callbacks):
    operations = []

    def measure(label, read):
        start = log_end(callbacks)
        data = read()
        stop = log_end(callbacks)
        operations.append({"operation": label, "bytes_hex": data.hex(), "log_window": [start, stop]})

    setup_start = log_end(callbacks)
    with path.open("rb", buffering=0) as source:
        identity = os.fstat(source.fileno()).st_ino
        with mmap.mmap(source.fileno(), 0, access=mmap.ACCESS_READ) as view:
            setup_end = log_end(callbacks)
            for attempt in range(5):
                measure("mapped_first" if attempt == 0 else "mapped_repeat",
                        lambda: view[OFFSET:OFFSET + 2])
    with path.open("rb", buffering=0) as source:
        source.seek(OFFSET)
        measure("ordinary_read", lambda: source.read(2))
    return {"pid": os.getpid(), "file_id": identity, "setup_window": [setup_start, setup_end],
            "operations": operations}


def exercise(root, callbacks):
    epochs = []
    with tempfile.TemporaryDirectory(prefix="mapped-read-", dir=root) as directory:
        path = Path(directory) / "probe.bin"
        for mode, token in (("xb", b"BC"), ("r+b", b"XY")):
            content = bytearray(SIZE)
            content[OFFSET:OFFSET + 2] = token
            with path.open(mode, buffering=0) as writer:
                if writer.write(content) != SIZE:
                    raise IOError("short fixture write")
                os.fsync(writer.fileno())
                identity = os.fstat(writer.fileno()).st_ino
            command = [sys.executable, "-B", __file__, "--reader", str(path)]
            if callbacks:
                command.extend(["--callbacks", str(callbacks)])
            observation = json.loads(subprocess.check_output(command, text=True, timeout=15))
            if not identity or observation["file_id"] != identity:
                raise AssertionError("reader and writer opened different files")
            if any(op["bytes_hex"] != token.hex() for op in observation["operations"]):
                raise AssertionError("wrong slice after write: {}".format(observation))
            epochs.append(observation)
    if epochs[0]["file_id"] != epochs[1]["file_id"]:
        raise AssertionError("in-place overwrite changed file identity")
    return {"result": "PASS", "root": str(root), "writer_pid": os.getpid(), "size": SIZE,
            "offset": OFFSET, "length": 2, "epochs": epochs}


def compare(truth, callbacks):
    # Each window is a pair of byte positions in the flushed, append-only TSV.
    reads = []
    writes = []
    target = str(truth["epochs"][0]["file_id"])
    with callbacks.open("rb") as stream:
        header = stream.readline().decode("utf-8-sig").split()
        for line in stream:
            row = dict(zip(header, next(csv.reader([line.decode("utf-8")], delimiter="\t"))))
            if row["file_id"] != target:
                continue
            if row["op"] == "write":
                writes.append(row)
            elif row["op"] == "read":
                reads.append((stream.tell(), row))
    if len(writes) != 2 or any(
            (int(row["offset"]), int(row["length"]), int(row["opener_pid"])) !=
            (0, truth["size"], truth["writer_pid"]) for row in writes
    ) or not all(row["version"] for row in writes) or writes[0]["version"] == writes[1]["version"]:
        raise ValueError("expected two versioned writes to one file")

    observations = []
    for epoch, write in zip(truth["epochs"], writes):
        windows = [("open_and_map", epoch["setup_window"])]
        windows.extend((op["operation"], op["log_window"]) for op in epoch["operations"])
        for label, (start, stop) in windows:
            observed = [row for end, row in reads if start < end <= stop]
            for row in observed:
                if row["version"] != write["version"] or int(row["sequence"]) <= int(write["sequence"]):
                    raise AssertionError("read refers to an unexpected version or sequence")
            matching = [row["sequence"] for row in observed if
                        int(row["opener_pid"]) == epoch["pid"] and row["evidence"] == "opening_process"
                        and int(row["offset"]) <= truth["offset"]
                        and int(row["offset"]) + int(row["length"]) >= truth["offset"] + truth["length"]]
            observations.append({"operation": label, "version": write["version"], "pid": epoch["pid"],
                                 "target_reads": observed, "matching_sequences": matching})
    used = {row["sequence"] for obs in observations for row in obs["target_reads"]}
    return {"result": "MEASURED", "observations": observations,
            "target_reads_outside_windows": [row for _, row in reads if row["sequence"] not in used]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--reader", type=Path)
    mode.add_argument("--root", type=Path)
    mode.add_argument("--compare", type=Path, metavar="TRUTH")
    parser.add_argument("--callbacks", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if args.reader:
        print(json.dumps(reader(args.reader, args.callbacks)))
        return
    if not args.output or (args.compare and not args.callbacks):
        parser.error("supply --output and supply --callbacks for comparison")
    if args.compare:
        report = compare(json.loads(args.compare.read_text(encoding="utf-8")), args.callbacks)
    else:
        report = exercise(Path(os.path.abspath(args.root)), args.callbacks)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(report["result"], args.output)


if __name__ == "__main__":
    main()
