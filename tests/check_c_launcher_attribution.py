"""Compare C launcher registrations and truth with A's callback evidence."""

from __future__ import annotations

import argparse
from collections import Counter
import json
from pathlib import Path

from check_cross_session_attribution import target_rows


def compare(truth: dict[str, object], callbacks: Path) -> dict[str, object]:
    expected = truth["events"]
    registrations = truth["registrations"]
    rows = []
    for _, row in target_rows(callbacks, expected[0]["file_id"]):
        if row["op"] in {"read", "write"} and row["evidence"] == "opening_process":
            rows.append(row)

    matches = []
    used_event_sequences: set[str] = set()
    for event in expected:
        session = "beta" if event["step"] == "beta_write" else "alpha"
        process = registrations[session]["command_process"]
        identity_candidates = [
            row
            for row in rows
            if row["op"] == event["operation"]
            and int(row["opener_pid"]) == process["pid"]
            and row.get("opener_created_filetime") == process["created_filetime"]
            and int(row["offset"]) == event["offset"]
            and int(row["length"]) == event["length"]
        ]
        # A single registered process can perform the same range operation more than once.
        # Both sides use the Windows system clock, so choose the unique callback closest to
        # the application's post-operation observation instead of declaring every such pair
        # ambiguous. Keep a generous bound and never reuse one callback for two truth events.
        timed = [
            (abs(int(row["utc_time_ns"]) - int(event["time_ns"])), row)
            for row in identity_candidates
            if row["event_sequence"] not in used_event_sequences
        ]
        timed = [item for item in timed if item[0] <= 5_000_000_000]
        candidates = []
        time_delta_ns = None
        if timed:
            time_delta_ns = min(delta for delta, _ in timed)
            candidates = [row for delta, row in timed if delta == time_delta_ns]
            if len(candidates) == 1:
                used_event_sequences.add(candidates[0]["event_sequence"])
        matches.append(
            {
                "step": event["step"],
                "session": session,
                "expected_pid": process["pid"],
                "candidate_sequences": [item["sequence"] for item in candidates],
                "identity_candidate_sequences": [item["sequence"] for item in identity_candidates],
                "time_delta_ns": time_delta_ns,
                "outcome": "correct" if len(candidates) == 1 else ("missed" if not candidates else "ambiguous"),
            }
        )
    counts = Counter(item["outcome"] for item in matches)
    return {
        "schema": "proj62.c-attribution-report/v1",
        "result": "PASS" if counts["correct"] == len(matches) else "FAIL",
        "denominator": len(matches),
        "correct": counts["correct"],
        "missed": counts["missed"],
        "ambiguous": counts["ambiguous"],
        "accuracy": counts["correct"] / len(matches) if matches else None,
        "matches": matches,
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--truth", type=Path, required=True)
    parser.add_argument("--callbacks", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    truth = json.loads(args.truth.read_text(encoding="utf-8"))
    report = compare(truth, args.callbacks)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    raise SystemExit(0 if report["result"] == "PASS" else 2)


if __name__ == "__main__":
    main()
