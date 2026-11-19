"""Compare Windows root rename and delete semantics on NTFS and WinFsp."""
import argparse
import csv
import json
import os
from pathlib import Path
import tempfile

from windows_concurrency_truth import (
    ACCESS_DENIED, FILE_NOT_FOUND, READ, SHARE_DELETE, SHARE_READ, SHARE_WRITE,
    SHARING_VIOLATION, HeldFile, close_handle, delete, move, open_file,
    ordered_namespace, require,
)

ALL_SHARES = SHARE_READ | SHARE_WRITE | SHARE_DELETE
FILE_EXISTS = 80
ALREADY_EXISTS = 183
DELETE_PENDING = 303


def open_error(path):
    handle, error = open_file(path, READ, ALL_SHARES)
    if handle is not None:
        close_handle(handle)
    return error


def exercise(root):
    source, target = root / "draft.txt", root / "final.txt"
    source.write_bytes(b"ABCD")
    file_id = source.stat().st_ino
    require(file_id != 0, "expected nonzero file ID")

    with HeldFile(source, READ, SHARE_READ | SHARE_WRITE) as holder:
        denied_rename = move(source, target)
        denied_delete = delete(source)
        require(all(code in (ACCESS_DENIED, SHARING_VIOLATION)
                    for code in (denied_rename, denied_delete)),
                "held file without delete sharing must reject rename and delete")
        require(holder.read() == "ABCD" and open_error(target) == FILE_NOT_FOUND,
                "rejected operations changed the namespace or existing content")

    with HeldFile(source, READ, ALL_SHARES) as holder:
        require(move(source, target) == 0, "rename with delete sharing failed")
        require(open_error(source) == FILE_NOT_FOUND and holder.read() == "ABCD",
                "rename should invalidate old name and preserve existing handle")
        require(target.read_bytes() == b"ABCD" and target.stat().st_ino == file_id,
                "rename changed file bytes or file identity")
        holder_pid = holder.opened['pid']
        require(delete(target) == 0, "delete with delete sharing failed")
        pending_error = open_error(target)
        require(pending_error in (FILE_NOT_FOUND, ACCESS_DENIED, DELETE_PENDING),
                "delete-pending file unexpectedly allowed a new open")
        require(holder.read() == "ABCD", "delete should preserve existing handle")
    require(open_error(target) == FILE_NOT_FOUND, "deleted name still opens after holder closes")
    require("draft.txt" not in {p.name for p in root.iterdir()}
            and "final.txt" not in {p.name for p in root.iterdir()},
            "the old or final path was still listed after delete")
    target.write_bytes(b"NEW")
    new_id = target.stat().st_ino
    require(new_id and new_id != file_id, "reusing the path must allocate a new file ID")

    staged = root / "staged.txt"
    staged.write_bytes(b"WXYZ")
    staged_id = staged.stat().st_ino
    collision = move(staged, target)
    require(collision in (FILE_EXISTS, ALREADY_EXISTS), "rename should reject occupied name without replace")
    require(target.stat().st_ino == new_id and target.read_bytes() == b"NEW",
            "failed rename changed the destination")
    require(move(staged, target, replace=True) == 0, "replacement rename failed")
    require(open_error(staged) == FILE_NOT_FOUND and target.stat().st_ino == staged_id
            and target.read_bytes() == b"WXYZ", "replacement changed the wrong entry")
    return {"result": "PASS", "requester_pid": os.getpid(), "shared_holder_pid": holder_pid,
            "original_file_id": file_id, "recreated_file_id": new_id,
            "replacement_file_id": staged_id, "denied_rename": denied_rename,
            "denied_delete": denied_delete, "delete_pending_open_error": pending_error,
            "rename_collision_error": collision,
            "rename_first": ordered_namespace(root, "rename"),
            "delete_first": ordered_namespace(root, "delete")}


def check_callbacks(path, result):
    with path.open(newline="", encoding="utf-8") as stream:
        rows = list(csv.DictReader(stream, delimiter="\t"))
    events = [row for row in rows if row["op"] in ("rename", "delete")]
    first_id = str(result["original_file_id"])
    expected = [
        ("rename", "\\draft.txt", "\\final.txt", first_id, ""),
        ("delete", "\\final.txt", "", first_id, ""),
        ("rename", "\\staged.txt", "\\final.txt", str(result["replacement_file_id"]),
         str(result["recreated_file_id"])),
    ]
    fields = ("op", "old_path", "new_path", "file_id", "replaced_file_id")
    expected += [
        ("rename", "\\rename.src", "\\rename.dst"),
        ("delete", "\\delete.src", ""),
    ]
    actual = [tuple(row[field].lower() for field in fields) for row in events]
    require(actual[:3] == expected[:3] and [row[:3] for row in actual[3:]] == expected[3:],
            "rename/delete callbacks did not match observed paths and IDs")
    sequences = [int(row["sequence"]) for row in events]
    require(all(row["version"] == "v2" for row in events)
            and sequences == sorted(set(sequences)) and sequences[0] > 0,
            "namespace callbacks must carry an existing content version and unique order")
    return events


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--callbacks", type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    if args.callbacks:
        result = exercise(args.root)
        result["namespace_callbacks"] = check_callbacks(args.callbacks, result)
    else:
        with tempfile.TemporaryDirectory(prefix="proj62-namespace-", dir=args.root) as directory:
            result = exercise(Path(directory))
    args.output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print("PASS: rename, delete, held handles, path reuse, replacement and operation order")


if __name__ == "__main__":
    main()
