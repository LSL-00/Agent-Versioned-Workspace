"""Validate schema 2/3 event ordering, timing, status and content version evidence."""
import argparse
from collections import Counter
import csv
import json
from pathlib import Path
import re


def check(callbacks):
    with callbacks.open(encoding="utf-8-sig", newline="") as stream:
        rows = list(csv.DictReader(stream, delimiter="\t"))
    if not rows:
        raise ValueError("empty audit log")
    instance = rows[0]["mount_instance"]
    last_elapsed = -1
    for sequence, row in enumerate(rows, 1):
        if row["schema_version"] not in ("2", "3") or row["mount_instance"] != instance:
            raise ValueError("unexpected schema or mount instance")
        if int(row["event_sequence"]) != sequence:
            raise ValueError("missing, duplicate or unordered event sequence")
        elapsed = int(row["elapsed_ns"])
        if elapsed < 0 or elapsed < last_elapsed or int(row["utc_time_ns"]) < 1577836800000000000:
            raise ValueError("invalid elapsed or UTC time")
        last_elapsed = elapsed
        if row["branch"] != "main" or (
                row["status"] != "SUCCESS" and not re.fullmatch(r"0x[0-9A-F]{8}", row["status"])):
            raise ValueError("unexpected branch or status encoding")
        if row["status"] != "SUCCESS" and (row["before_version"] or row["after_version"] or row["sequence"] != "0"):
            raise ValueError("failed or empty request claims a published version")
        if row["after_version"] != row["version"]:
            raise ValueError("legacy and new version fields differ")

    content_rows = [row for row in rows if row["op"] in ("read", "write", "truncate", "resize")]
    versions = {}
    seen_sequences = set()
    for row in sorted(content_rows, key=lambda row: int(row["sequence"])):
        core_sequence = int(row["sequence"])
        if core_sequence <= 0 or core_sequence in seen_sequences:
            raise ValueError("invalid or repeated content sequence")
        seen_sequences.add(core_sequence)
        before, after = row["before_version"], row["after_version"]
        if not re.fullmatch(r"v[1-9][0-9]*", before) or not re.fullmatch(r"v[1-9][0-9]*", after):
            raise ValueError("content event lacks version evidence")
        file_id = row["file_id"]
        if file_id in versions and versions[file_id] != before:
            raise ValueError("version chain contains a gap")
        if row["op"] == "read":
            if before != after:
                raise ValueError("read unexpectedly changes content version")
        elif int(after[1:]) != int(before[1:]) + 1:
            raise ValueError("write or truncate must advance its version once")
        versions[file_id] = after
    return {"result": "PASS", "mount_instance": instance, "events": len(rows),
            "content_events": len(content_rows), "operation_counts": dict(Counter(row["op"] for row in rows)),
            "first_utc_ns": int(rows[0]["utc_time_ns"]), "last_utc_ns": int(rows[-1]["utc_time_ns"]),
            "elapsed_ns": last_elapsed}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--callbacks", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    report = check(args.callbacks)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print("PASS:", report["events"], "events,", report["content_events"], "versioned content operations")


if __name__ == "__main__":
    main()
