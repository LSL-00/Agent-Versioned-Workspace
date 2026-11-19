"""Check the M1 mount TSV against the application-side transition report."""
import argparse
import csv
import json
from pathlib import Path


def check(truth, callbacks):
    expected = [("write", "41424344", 0, 4), ("read", "4243", 1, 2),
                ("write", "5758595a", 0, 4), ("read", "5859", 1, 2),
                ("read", "5a", 3, 1)]
    if truth.get("result") != "PASS" or [
        (event["operation"], event["bytes_hex"], event["offset"], event["length"])
        for event in truth["events"]
    ] != expected:
        raise ValueError("application report does not match the M1 transition fixture")

    io = [row for row in callbacks if row["op"] in ("read", "write") and int(row["length"])]
    sequences = [int(row["sequence"]) for row in io]
    if 0 in sequences or len(set(sequences)) != len(sequences):
        raise ValueError("callback I/O requires distinct nonzero sequences")
    io.sort(key=lambda row: int(row["sequence"]))
    writers = [row for row in io if row["op"] == "write"]
    if len(writers) != 2 or any(
        int(row["offset"]) != 0 or int(row["length"]) != 4 for row in writers
    ):
        raise ValueError("expected two full writes in a fresh M1 mount log")
    first, second = writers
    file_id = first["file_id"]
    if (file_id == "0" or second["file_id"] != file_id or
            not first["version"] or not second["version"] or first["version"] == second["version"]):
        raise ValueError("both writes must identify the same file and distinct versions")
    first_seq, second_seq = map(int, (first["sequence"], second["sequence"]))

    results = []
    for label, event_index, version, lower, upper in (
        ("before_overwrite", 1, first["version"], first_seq, second_seq),
        ("after_overwrite", 3, second["version"], second_seq, None),
        ("short_read", 4, second["version"], second_seq, None),
    ):
        event = truth["events"][event_index]
        matching = []
        for row in io:
            sequence = int(row["sequence"])
            offset = int(row["offset"])
            end = offset + int(row["length"])
            if (row["op"] == "read" and row["file_id"] == file_id and
                    row["version"] == version and sequence > lower and
                    (upper is None or sequence < upper) and
                    offset <= event["offset"] and end >= event["offset"] + event["length"]):
                matching.append(sequence)
        results.append({"case": label, "actual_bytes_hex": event["bytes_hex"],
                        "expected_version": version, "covering_sequences": matching,
                        "observation": "covered_range" if matching else "no_covering_callback"})
    return {"result": "READY_FOR_REVIEW" if all(r["covering_sequences"] for r in results)
            else "INCOMPLETE_COVERAGE", "file_id": file_id, "write_sequences": [first_seq, second_seq],
            "reads": results}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--truth", type=Path, required=True)
    parser.add_argument("--callbacks", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    with args.callbacks.open(encoding="utf-8-sig", newline="") as stream:
        reader = csv.DictReader(stream, delimiter="\t")
        required = {"op", "file_id", "open_id", "offset", "length", "version", "sequence"}
        if not required.issubset(reader.fieldnames or []):
            parser.error("invalid callback TSV header")
        report = check(json.loads(args.truth.read_text(encoding="utf-8-sig")), list(reader))
    content = json.dumps(report, indent=2) + "\n"
    args.output.write_text(content, encoding="utf-8")
    print(content, end="")
    return 0 if report["result"] == "READY_FOR_REVIEW" else 2


if __name__ == "__main__":
    raise SystemExit(main())
