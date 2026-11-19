"""Compare independent process truth with file opener evidence from a fresh mount."""
import argparse
import csv
import json
import re
from pathlib import Path


def git_job_member(session, launch_pid):
    members = {event["pid"] for event in session.get("job_notifications", [])
               if event["kind"] == "new_process"}
    if not {session["shell_pid"], launch_pid}.issubset(members):
        return None
    matches = set()
    for event in session.get("git_trace", []):
        if event.get("event") == "cmd_name" and event.get("name") == "hash-object":
            match = re.search(r"-P([0-9a-fA-F]+)$", event.get("sid", ""))
            if match:
                pid = int(match.group(1), 16)
                if pid in members:
                    matches.add(pid)
    return next(iter(matches)) if len(matches) == 1 else None

def compare(truth, rows):
    if truth.get("result") != "PASS":
        raise ValueError("missing successful application truth")
    sample_rows = [row for row in rows if row["file_id"] == "1"]
    opens = {(row["opener_pid"], row["open_id"]) for row in sample_rows
             if row["op"] == "open" and row["evidence"] == "opening_process"}
    results = []
    for session in truth["sessions"]:
        for tool in session["tools"]:
            launch = tool["pid"]
            worker = git_job_member(session, launch) if tool["tool"] == "git" else None
            pid = str(worker if worker is not None else launch)
            reads = [row for row in sample_rows if row["op"] == "read" and
                     (pid, row["open_id"]) in opens and row["opener_pid"] == pid and
                     row["evidence"] == "opening_process"]
            results.append({
                "session": session["session"], "tool": tool["tool"], "launch_pid": launch,
                "matched_process_pid": int(pid),
                "identity_evidence": "job_membership_and_git_trace" if worker is not None else "launch_pid",
                "matched_open_ids": sorted(handle for opener, handle in opens if opener == pid),
                "reads": [dict({key: int(row[key]) for key in ("offset", "length", "sequence")},
                               version=row["version"]) for row in reads],
            })
    known = {item["matched_process_pid"] for item in results}
    other = [{"opener_pid": int(row["opener_pid"]), "open_id": int(row["open_id"]),
              "offset": int(row["offset"]), "length": int(row["length"]),
              "version": row["version"], "sequence": int(row["sequence"])}
             for row in sample_rows if row["op"] == "read" and int(row["opener_pid"]) not in known]
    direct = sum(any(opener == str(item["launch_pid"]) for opener, _ in opens)
                 for item in results)
    for item in results:
        expected = [(1, 2), (1, 2)] if item["tool"] == "python" else [(0, 4)]
        ranges = [(read["offset"], read["length"]) for read in item["reads"]]
        item["expected_read_ranges_match"] = ranges == expected and all(
            read["version"] for read in item["reads"]
        )
    matched = sum(bool(item["matched_open_ids"]) for item in results)
    complete = matched == len(results) and not other and all(
        item["expected_read_ranges_match"] for item in results
    )
    return {"result": "MATCHED_OBSERVED_READS" if complete else "INCOMPLETE_MATCH",
            "direct_launch_matches": direct, "matched_tools": matched, "total_tools": len(results),
            "tools": results, "reads_from_other_pids": other}


def main():
    parser = argparse.ArgumentParser()
    for name in ("truth", "callbacks", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    truth = json.loads(args.truth.read_text(encoding="utf-8-sig"))
    with args.callbacks.open(encoding="utf-8-sig", newline="") as stream:
        result = compare(truth, list(csv.DictReader(stream, delimiter="\t")))
    output = json.dumps(result, indent=2) + "\n"
    args.output.write_text(output, encoding="utf-8")
    print(output, end="")
    return 0 if result["result"] == "MATCHED_OBSERVED_READS" else 2


if __name__ == "__main__":
    raise SystemExit(main())
