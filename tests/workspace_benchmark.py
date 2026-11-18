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


def sample(root, count, size, sync):
    payload = (bytes(range(256)) * ((size + 255) // 256))[:size]
    with tempfile.TemporaryDirectory(prefix="proj62-bench-", dir=root) as directory:
        files = [Path(directory) / ("file-{:05}.bin".format(i)) for i in range(count)]
        start = time.perf_counter_ns()
        for path in files:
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
    return {"write_ns": writing_done - start, "read_verify_ns": end - writing_done,
            "total_ns": end - start, "bytes_each_direction": count * size}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--baseline", type=Path, required=True)
    parser.add_argument("--mount", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--files", type=int, default=1000)
    parser.add_argument("--size", type=int, default=4096)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--sync", action="store_true")
    args = parser.parse_args()
    if args.files < 1 or args.size < 1 or args.repeats < 3:
        parser.error("files and size must be positive; repeats must be at least 3")
    roots = [("baseline", args.baseline.resolve(strict=True))]
    if args.mount:
        mount = args.mount.resolve(strict=True)
        if mount == roots[0][1]:
            parser.error("mount and baseline must be different")
        roots.append(("mount", mount))
    for _, root in roots:
        sample(root, args.files, args.size, args.sync)
    raw, by_group = [], defaultdict(list)
    for run in range(args.repeats):
        order = roots if run % 2 == 0 else list(reversed(roots))
        for label, root in order:
            result = sample(root, args.files, args.size, args.sync)
            raw.append(dict(result, run=run + 1, group=label))
            by_group[label].append(result["total_ns"])
    summary = {label: {"median_total_ns": statistics.median(values),
                       "min_total_ns": min(values), "max_total_ns": max(values)}
               for label, values in by_group.items()}
    report = {"platform": platform.platform(), "python": platform.python_version(),
              "roots": {label: str(root) for label, root in roots},
              "parameters": {"file_count": args.files, "file_bytes": args.size,
                             "repeats": args.repeats, "sync_each": args.sync,
                             "warmup_per_group": 1},
              "raw": raw, "summary": summary}
    if "mount" in summary:
        report["mount_overhead_ratio"] = (
            summary["mount"]["median_total_ns"] / summary["baseline"]["median_total_ns"] - 1
        )
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    main()
