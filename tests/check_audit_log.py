"""Validate schema 2/3 event ordering, timing, status and content version evidence."""
import argparse
from collections import Counter
import csv
import json
from pathlib import Path
import re
import sqlite3


def reconcile_with_db(rows, db_path, expected_branch, mount_instance):
    conn = sqlite3.connect(str(db_path))
    try:
        cur = conn.cursor()
        # Query restore events belonging to THIS mount_instance + branch, and derive expected
        # (sequence, file_id, after_version) transitions from file_versions at each restore revision!
        db_restores = cur.execute(
            "SELECT sequence, revision_id FROM events "
            "WHERE branch = ? AND mount_instance = ? AND op = 'restore' AND status = 'SUCCESS';",
            (expected_branch, mount_instance)
        ).fetchall()
        expected_transitions = set()
        for seq, rev_id in db_restores:
            fvs = cur.execute(
                "SELECT file_id, file_revision FROM file_versions "
                "WHERE branch = ? AND workspace_revision = ? AND is_directory = 0;",
                (expected_branch, rev_id)
            ).fetchall()
            for fid, frev in fvs:
                expected_transitions.add((int(seq), int(fid), "v{}".format(int(frev))))

        tsv_transitions = []
        for r in rows:
            if r["op"] == "restore_file":
                tsv_transitions.append((int(r["sequence"]), int(r["file_id"]), r["after_version"]))
        if len(tsv_transitions) != len(set(tsv_transitions)):
            raise ValueError("TSV contains duplicate restore_file transitions for the same restore sequence/file_id")

        tsv_set = set(tsv_transitions)
        missing_in_tsv = sorted(expected_transitions - tsv_set)
        extra_in_tsv = sorted(tsv_set - expected_transitions)
        if missing_in_tsv:
            raise ValueError("DB restore transitions missing from TSV: {}".format(missing_in_tsv))
        if extra_in_tsv:
            raise ValueError("TSV restore_file transitions not matched in DB for mount_instance {}: {}".format(
                mount_instance, extra_in_tsv))
        return {
            "db_restore_events": len(db_restores),
            "expected_restore_transitions": len(expected_transitions),
            "tsv_restore_file_rows": len(tsv_transitions),
        }
    finally:
        conn.close()


def check(callbacks, expected_branch="main", db_path=None):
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
        if row["branch"] != expected_branch or (
                row["status"] != "SUCCESS" and not re.fullmatch(r"0x[0-9A-F]{8}", row["status"])):
            raise ValueError("unexpected branch or status encoding")
        if row["status"] != "SUCCESS" and (row["before_version"] or row["after_version"] or row["sequence"] != "0"):
            raise ValueError("failed or empty request claims a published version")
        if row["after_version"] != row["version"]:
            raise ValueError("legacy and new version fields differ")

    content_rows = [row for row in rows if row["op"] in ("read", "write", "truncate", "resize", "restore_file")]
    versions = {}
    seen_sequences = set()
    for row in sorted(content_rows, key=lambda row: (int(row["sequence"]), int(row["event_sequence"]))):
        core_sequence = int(row["sequence"])
        if core_sequence <= 0:
            raise ValueError("invalid content sequence")
        if row["op"] != "restore_file":
            if core_sequence in seen_sequences:
                raise ValueError("repeated content sequence")
            seen_sequences.add(core_sequence)
        before, after = row["before_version"], row["after_version"]
        if row["op"] == "restore_file":
            if not re.fullmatch(r"v[1-9][0-9]*", after):
                raise ValueError("restore_file lacks after_version")
            if before and not re.fullmatch(r"v[1-9][0-9]*", before):
                raise ValueError("restore_file invalid before_version")
            file_id = row["file_id"]
            if file_id in versions and before and versions[file_id] != before:
                raise ValueError("restore_file version chain contains a gap")
            if file_id in versions and int(after[1:]) <= int(versions[file_id][1:]):
                raise ValueError("restore_file must advance version monotonically")
            versions[file_id] = after
            continue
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
    report = {"result": "PASS", "mount_instance": instance, "branch": expected_branch,
              "events": len(rows), "content_events": len(content_rows),
              "operation_counts": dict(Counter(row["op"] for row in rows)),
              "first_utc_ns": int(rows[0]["utc_time_ns"]), "last_utc_ns": int(rows[-1]["utc_time_ns"]),
              "elapsed_ns": last_elapsed}
    if db_path is not None:
        report["db_reconciliation"] = reconcile_with_db(rows, db_path, expected_branch, instance)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--callbacks", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--branch", default="main")
    parser.add_argument("--db", type=Path, default=None)
    args = parser.parse_args()
    report = check(args.callbacks, expected_branch=args.branch, db_path=args.db)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print("PASS:", report["events"], "events,", report["content_events"], "versioned content operations")


if __name__ == "__main__":
    main()
