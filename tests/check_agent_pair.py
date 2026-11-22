"""Validate two overlapping Codex sessions in a shared mounted workspace."""
import argparse
import json
from pathlib import Path

from agent_repair_truth import agent_test, analyze_callbacks


def check(run):
    members = []
    groups = []
    for label in ("alpha", "beta"):
        folder = run / label
        truth = json.loads((folder / "application-truth.json").read_text(encoding="utf-8"))
        registration = json.loads((folder / "registration.json").read_text(encoding="utf-8"))
        events = [json.loads(line) for line in (folder / "agent.jsonl").read_text(encoding="utf-8").splitlines()]
        coverage = analyze_callbacks(run / "callbacks.tsv", truth["initial_file_id"],
                                     truth["repaired_file_id"], truth["log_window"], registration,
                                     agent_test(events))
        if truth["result"] != "PASS" or coverage != truth["coverage"] or not all(coverage.values()):
            raise AssertionError("incomplete repair evidence for " + label)
        groups.append({item["pid"] for item in registration["job_notifications"] if item["kind"] == "new_process"})
        members.append({"session": label, "root_pid": registration["root"]["pid"],
                        "file_id": truth["initial_file_id"], "test_pid": truth["agent_test"]["pid"],
                        "started_ns": registration["started_ns"], "finished_ns": registration["finished_ns"],
                        "source_write_pids": sorted({int(row["opener_pid"]) for row in coverage["agent_source_writes"]}),
                        "before_version": coverage["agent_initial_reads"][0]["version"],
                        "after_version": coverage["test_source_reads"][-1]["version"]})
    overlap = min(m["finished_ns"] for m in members) - max(m["started_ns"] for m in members)
    if overlap <= 0 or groups[0] & groups[1] or members[0]["file_id"] == members[1]["file_id"]:
        raise AssertionError("sessions did not overlap or their process/file identities collided")
    return {"result": "PASS", "sessions": members, "overlap_ns": overlap,
            "scope": "two real Codex sessions, distinct fixture files, one shared mount"}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--run", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    report = check(args.run)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print("PASS: two overlapping real Codex sessions; disjoint job evidence; both repairs tested")


if __name__ == "__main__":
    main()
