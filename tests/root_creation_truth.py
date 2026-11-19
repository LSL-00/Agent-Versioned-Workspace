"""Check root file creation, enumeration and reopen on a fresh WinFsp mount."""
import argparse
import csv
import json
import os
from pathlib import Path

from two_process_io import record
from version_transition_truth import write_version


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def read(path, expected):
    with path.open("rb", buffering=0) as stream:
        data = stream.read()
        require(data == expected, "unexpected bytes in {}".format(path))
        return record("read", stream, data, 0)


def run(root, callbacks):
    draft_path = root / "draft.txt"
    other_path = root / "\u7b14\u8bb0.txt"
    payload = b"print('draft')\n"
    first = write_version(draft_path, "xb", payload)
    try:
        with (root / "DRAFT.TXT").open("xb"):
            raise AssertionError("duplicate creation unexpectedly succeeded")
    except FileExistsError:
        pass

    reopened = read(root / "DRAFT.TXT", payload)
    second = write_version(other_path, "xb", b"notes")
    require(read(other_path, b"notes")["file_id"] == second["file_id"],
            "second file ID changed")
    names = sorted(os.listdir(root))
    require(set(names) == {draft_path.name, other_path.name, "sample.bin"},
            "unexpected directory contents: {}".format(names))

    suffix = b"# end\n"
    write_version(draft_path, "ab", suffix)
    appended = read(draft_path, payload + suffix)
    write_version(draft_path, "wb", b"done\n")
    overwritten = read(draft_path, b"done\n")
    draft_id = first["file_id"]
    require(draft_id and second["file_id"] and draft_id != second["file_id"],
            "new files must have distinct IDs")
    require(all(event["file_id"] == draft_id for event in (reopened, appended, overwritten)),
            "draft file ID changed across opens")

    with callbacks.open(newline="", encoding="utf-8") as stream:
        rows = list(csv.DictReader(stream, delimiter="\t"))
    creates = [row for row in rows if row["op"] == "create"]
    require({(row["file_id"], row["opener_pid"]) for row in creates}
            == {(str(draft_id), str(os.getpid())), (str(second["file_id"]), str(os.getpid()))}
            and len(creates) == 2, "creation callback IDs or PID mismatch")
    changes = [row for row in rows if row["file_id"] == str(draft_id)
               and row["op"] in ("write", "truncate")]
    require([(row["op"], row["offset"], row["length"], row["version"]) for row in changes] ==
            [("write", "0", str(len(payload)), "v2"),
             ("write", str(len(payload)), str(len(suffix)), "v3"),
             ("truncate", "0", "0", "v4"),
             ("write", "0", "5", "v5")], "draft callback changes mismatch")
    return {"result": "PASS", "entries": names, "writes": [first, second],
            "reads": [reopened, appended, overwritten], "creation_callbacks": creates,
            "draft_change_callbacks": changes}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--callbacks", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = run(args.root, args.callbacks)
    args.output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print("PASS: root create, reopen, list, duplicate rejection, append and truncate")


if __name__ == "__main__":
    main()
