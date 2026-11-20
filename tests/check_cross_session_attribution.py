"""Score A3 callback attribution using launch evidence and an independent operation trace."""
import argparse
from collections import Counter, defaultdict
import csv
import json
from pathlib import Path
import re


def process_labels(registration):
    candidates = defaultdict(set)
    candidates[registration["user"]["pid"]].add(("user", "python", "registered_process"))
    for actor, session in registration["sessions"].items():
        jobs = Counter(item["pid"] for item in session["job_notifications"] if item["kind"] == "new_process")
        root = session["root"]["pid"]
        python = session["python"]["pid"]
        if jobs[root] != 1:
            continue
        if jobs[python] == 1:
            candidates[python].add((actor, "python", "registered_process_and_job"))
        for event in session.get("git_trace", []):
            if event.get("event") == "cmd_name" and event.get("name") == "hash-object":
                match = re.search(r"-P([0-9a-fA-F]+)$", event.get("sid", ""))
                if match:
                    pid = int(match.group(1), 16)
                    if jobs[pid] == 1:
                        candidates[pid].add((actor, "git", "job_and_git_trace2"))
    return {pid: labels.pop() for pid, labels in candidates.items() if len(labels) == 1}


def target_rows(callbacks, file_id):
    observations = []
    with callbacks.open("rb") as stream:
        fields = stream.readline().decode("utf-8-sig").strip().split("\t")
        for line in stream:
            row = dict(zip(fields, next(csv.reader([line.decode("utf-8")], delimiter="\t"))))
            if int(row["file_id"]) == file_id:
                observations.append((stream.tell(), row))
    return observations


def rate(numerator, denominator):
    return {"numerator": numerator, "denominator": denominator,
            "value": numerator / denominator if denominator else None}


def compare(truth, registration, observations):
    if truth["result"] != "PASS":
        raise ValueError("successful application ground truth required")
    labels = process_labels(registration)
    opens = {(row["open_id"], row["opener_pid"]) for _, row in observations
             if row["op"] in ("open", "create") and row["evidence"] == "opening_process"}
    io = [(end, row) for end, row in observations if row["op"] in ("read", "write") and int(row["length"])]
    sequences = [int(row["sequence"]) for _, row in io]
    if sequences != sorted(set(sequences)) or 0 in sequences:
        raise ValueError("target reads and writes need distinct ordered sequence numbers")

    matches = []
    used = set()
    version = None
    for event in truth["events"]:
        start, stop = event["log_window"]
        rows = [row for end, row in io if start < end <= stop
                and row["op"] == event["operation"]
                and (int(row["offset"]), int(row["length"])) == (event["offset"], event["length"])]
        row = rows[0] if len(rows) == 1 else None
        actor, tool, evidence = None, None, "unknown"
        if row:
            used.add(row["sequence"])
            if (row["open_id"], row["opener_pid"]) in opens and row["evidence"] == "opening_process":
                actor, tool, evidence = labels.get(int(row["opener_pid"]), (None, None, "unknown"))
        expected_actor = event["actor"]
        if not row:
            outcome = "ambiguous" if rows else "missed"
        elif expected_actor is None:
            outcome = "negative_unknown" if actor is None else "false_positive"
        elif actor is None:
            outcome = "unknown"
        else:
            outcome = "correct" if (actor, tool) == (expected_actor, event["tool"]) else "wrong"

        version_matches = None
        if event["operation"] == "write":
            next_version = row["version"] if row else None
            version_matches = bool(next_version and next_version != version)
            version = next_version
        elif row and version:
            version_matches = row["version"] == version
        matches.append({"step": event["step"], "expected_actor": expected_actor, "expected_tool": event["tool"],
                        "actor": actor, "tool": tool, "evidence": evidence, "outcome": outcome,
                        "expected_version": version, "version_matches": version_matches,
                        "candidate_sequences": [item["sequence"] for item in rows], "callback": row})

    counts = Counter(item["outcome"] for item in matches)
    positives = sum(event["actor"] is not None for event in truth["events"])
    negatives = len(matches) - positives
    positive_misses = sum(item["outcome"] == "missed" and item["expected_actor"] is not None for item in matches)
    extras = [row for _, row in io if row["sequence"] not in used]
    first = next(item["callback"] for item in matches if item["step"] == "alpha_first")
    again = next(item["callback"] for item in matches if item["step"] == "alpha_again")
    same_alpha_open = bool(first and again and first["open_id"] == again["open_id"])
    complete = (counts["correct"] == positives and counts["negative_unknown"] == negatives
                and all(item["version_matches"] for item in matches) and same_alpha_open and not extras)
    return {"result": "MATCH" if complete else "GAPS_OBSERVED", "matches": matches,
            "counts": dict(counts), "accuracy": rate(counts["correct"], positives),
            "miss_rate": rate(positive_misses, positives),
            "false_positive_rate": rate(counts["false_positive"], negatives),
            "same_alpha_open": same_alpha_open, "extra_target_callbacks": extras}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("truth", "registration", "callbacks", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    truth = json.loads(args.truth.read_text(encoding="utf-8"))
    record = json.loads(args.registration.read_text(encoding="utf-8"))
    report = compare(truth, record, target_rows(args.callbacks, truth["events"][0]["file_id"]))
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(report["result"], report["counts"], args.output)
    return 0 if report["result"] == "MATCH" else 2


if __name__ == "__main__":
    raise SystemExit(main())
