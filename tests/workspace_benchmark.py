"""Repeat a checked small-file workload on NTFS and optionally a mounted workspace."""
import argparse
from collections import defaultdict
import json
import os
from pathlib import Path
import platform
import statistics
import tempfile
import time


def sample(root, count, size, sync, split=False):
    payload = (bytes(range(256)) * ((size + 255) // 256))[:size]
    with tempfile.TemporaryDirectory(prefix="proj62-bench-", dir=root) as directory:
        files = [Path(directory) / ("file-{:05}.bin".format(i)) for i in range(count)]
        clock = time.perf_counter_ns
        create_ns = data_write_ns = close_ns = 0
        start = clock()
        for path in files:
            if split:
                opening = clock()
                stream = path.open("xb", buffering=0)
                opened = clock()
                try:
                    stream.write(payload)
                    if sync:
                        os.fsync(stream.fileno())
                    written = clock()
                finally:
                    stream.close()
                closed = clock()
                create_ns += opened - opening
                data_write_ns += written - opened
                close_ns += closed - written
            else:
                with path.open("xb") as stream:
                    stream.write(payload)
                    if sync:
                        stream.flush()
                        os.fsync(stream.fileno())
        writing_done = time.perf_counter_ns()
        for path in files:
            if path.read_bytes() != payload:
                raise AssertionError("unexpected file data: {}".format(path.name))
        end = time.perf_counter_ns()
    result = {"write_ns": writing_done - start, "read_verify_ns": end - writing_done,
              "total_ns": end - start, "bytes_each_direction": count * size}
    if split:
        result.update(create_ns=create_ns, data_write_ns=data_write_ns, close_ns=close_ns)
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--baseline", type=Path, required=True)
    parser.add_argument("--mount", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--files", type=int, default=1000)
    parser.add_argument("--size", type=int, default=4096)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--sync", action="store_true")
    parser.add_argument("--split-write", action="store_true")
    parser.add_argument("--mount-logging", choices=("on", "off"))
    args = parser.parse_args()
    if args.files < 1 or args.size < 1 or args.repeats < 3:
        parser.error("files and size must be positive; repeats must be at least 3")
    baseline = Path(os.path.abspath(args.baseline))
    if not baseline.is_dir():
        parser.error("baseline must be an existing directory")
    roots = [("baseline", baseline)]
    if args.mount:
        # Keep the DOS path for synthetic volumes without a Win32 final path.
        mount = Path(os.path.abspath(args.mount))
        if not mount.is_dir():
            parser.error("mount must be an existing directory")
        if mount == baseline:
            parser.error("mount and baseline must be different")
        roots.append(("mount", mount))
    for _, root in roots:
        sample(root, args.files, args.size, args.sync, args.split_write)
    raw, by_group = [], defaultdict(list)
    for run in range(args.repeats):
        order = roots if run % 2 == 0 else list(reversed(roots))
        for label, root in order:
            result = sample(root, args.files, args.size, args.sync, args.split_write)
            raw.append(dict(result, run=run + 1, group=label))
            by_group[label].append(result)
    summary = {}
    for label, rows in by_group.items():
        total = [row["total_ns"] for row in rows]
        summary[label] = {
            "median_total_ns": statistics.median(total),
            "median_write_ns": statistics.median(row["write_ns"] for row in rows),
            "median_read_verify_ns": statistics.median(row["read_verify_ns"] for row in rows),
            "min_total_ns": min(total),
            "max_total_ns": max(total),
        }
        if args.split_write:
            summary[label].update({f"median_{phase}": statistics.median(row[phase] for row in rows)
                                   for phase in ("create_ns", "data_write_ns", "close_ns")})
    report = {"platform": platform.platform(), "python": platform.python_version(),
              "roots": {label: str(root) for label, root in roots},
              "parameters": {"file_count": args.files, "file_bytes": args.size,
                             "repeats": args.repeats, "sync_each": args.sync,
                             "warmup_per_group": 1, "split_write": args.split_write,
                             "mount_logging": args.mount_logging},
              "raw": raw, "summary": summary}
    if "mount" in summary:
        report["mount_overhead_ratio"] = (
            summary["mount"]["median_total_ns"] / summary["baseline"]["median_total_ns"] - 1
        )
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    main()
