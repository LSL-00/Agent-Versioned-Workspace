"""Exercise nested directories and a subprocess toolchain on a real workspace."""
import argparse
import csv
import ctypes as C
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from root_namespace_truth import ALL_SHARES
from windows_concurrency_truth import (
    FILE_NOT_FOUND, INVALID_HANDLE, WRITE, api, close_handle, create_file, move, require,
)
from ctypes import wintypes as W

CREATE_NEW = 1
FILE_ATTRIBUTE_NORMAL = 0x80
PATH_NOT_FOUND = 3
DIRECTORY_ERROR = 267
DIRECTORY_NOT_EMPTY = 145
remove_directory = api("RemoveDirectoryW", W.BOOL, W.LPCWSTR)


def rename_tree(project, source, destination_parent):
    child = source / "deep"
    child.mkdir()
    (child / "data.txt").write_bytes(b"nested data")
    sibling = project / "src-other"
    sibling.mkdir()
    identities = {name: (source / name).stat().st_ino
                  for name in (".", "calc.py", "deep", "deep/data.txt")}

    destination = destination_parent / "relocated"
    inside_error = move(source, child / "loop")
    existing_error = move(source, sibling)
    require(inside_error and existing_error and not (child / "loop").exists()
            and list(sibling.iterdir()) == [], "invalid directory rename unexpectedly changed paths")
    require(move(source, destination) == 0, "cross-directory subtree rename failed")
    require(not source.exists() and sibling.is_dir(), "rename changed a sibling or retained the old path")
    require(sorted(os.listdir(destination)) == ["calc.py", "deep"],
            "renamed directory listing is incorrect")
    for name, identity in identities.items():
        require((destination / name).stat().st_ino == identity, "rename changed identity: " + name)
    require((destination / "deep" / "data.txt").read_bytes() == b"nested data",
            "rename changed descendant bytes")

    renamed = destination.with_name("Relocated")
    require(move(destination, renamed) == 0, "case-only rename failed")
    require(os.listdir(destination_parent) == ["Relocated"] and
            renamed.stat().st_ino == identities["."], "case-only rename changed identity or spelling")
    return {"ids": identities, "inside_error": inside_error, "existing_error": existing_error}


def run(root):
    project = root / "Project"
    source = project / "src"
    tests = project / "tests"
    source.mkdir(parents=True)
    tests.mkdir()
    module = source / "calc.py"
    example = tests / "calc.py"
    module.write_bytes(b"def add(x, y):\n    return x + y\n")
    example.write_bytes(b"separate file\n")
    test = tests / "test_calc.py"
    test.write_bytes(
        b"import sys\nfrom pathlib import Path\nimport unittest\n"
        b"sys.path.insert(0, str(Path(__file__).parent.parent / 'src'))\n"
        b"from calc import add\n"
        b"class AddTest(unittest.TestCase):\n"
        b"    def test_sum(self):\n        self.assertEqual(add(2, 3), 5)\n"
        b"if __name__ == '__main__':\n    unittest.main()\n"
    )
    module_id = module.stat().st_ino
    example_id = example.stat().st_ino
    require(module_id and example_id and example_id != module_id, "duplicate file identity")
    require((root / "PROJECT" / "SRC" / "CALC.PY").stat().st_ino == module_id,
            "case-insensitive path lookup changed file identity")
    require(sorted(os.listdir(project)) == ["src", "tests"], "project listing leaked descendants")
    require(os.listdir(source) == ["calc.py"], "source listing included siblings or descendants")
    require(sorted(os.listdir(tests)) == ["calc.py", "test_calc.py"], "test listing mismatch")
    require(example.read_bytes() == b"separate file\n", "same leaf name selected wrong file")
    invalid_parent_errors = []
    for bad in (project / "missing" / "file.txt", module / "file.txt"):
        handle = create_file(str(bad), WRITE, ALL_SHARES, None, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, None)
        if handle != INVALID_HANDLE:
            close_handle(handle)
            raise AssertionError("created a file below an invalid parent")
        error = C.get_last_error()
        require(error in (FILE_NOT_FOUND, PATH_NOT_FOUND, DIRECTORY_ERROR),
                "unexpected invalid parent error: {}".format(error))
        invalid_parent_errors.append(error)

    command = [sys.executable, "-B", str(test)]
    process = subprocess.Popen(command, cwd=project, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, text=True)
    with process:
        try:
            stdout, stderr = process.communicate(timeout=15)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate()
            raise
    require(process.returncode == 0 and "Ran 1 test" in stderr,
            "subprocess unit test failed: {}\n{}".format(stdout, stderr))
    moved = source / "moved.txt"
    example.rename(moved)
    moved_id = moved.stat().st_ino
    require(moved_id == example_id and not example.exists() and moved.read_bytes() == b"separate file\n",
            "move across sibling directories failed")
    moved.unlink()
    require(not moved.exists() and module.stat().st_ino == module_id, "nested deletion failed")

    require(not remove_directory(str(source)) and C.get_last_error() == DIRECTORY_NOT_EMPTY,
            "rmdir must reject a directory containing a file")
    empty = project / "empty"
    empty.mkdir()
    empty_id = empty.stat().st_ino
    empty.rmdir()
    require(not empty.exists(), "removed directory is still visible")
    empty.mkdir()
    require(empty.stat().st_ino != empty_id, "recreated directory has the old identity")

    renamed = rename_tree(project, source, empty)
    listing = project / "many-files"
    listing.mkdir()
    expected = {"entry-{:03d}-{}.txt".format(i, "x" * 100) for i in range(150)}
    for name in sorted(expected, reverse=True):
        with (listing / name).open("xb"):
            pass
    names = os.listdir(listing)
    require(len(names) == len(expected) and set(names) == expected,
            "large directory listing omitted or duplicated files")
    return {"result": "PASS", "invalid_parent_errors": invalid_parent_errors, "listing_entries": len(names), "project_id": project.stat().st_ino,
            "source_directory_id": renamed["ids"]["."], "tests_directory_id": tests.stat().st_ino,
            "directory_rename": renamed,
            "module_id": module_id, "moved_id": moved_id,
            "test_script_id": test.stat().st_ino, "python_pid": process.pid,
            "python_exit_code": process.returncode, "python_stderr": stderr}


def compare(data, callbacks):
    with callbacks.open(newline="", encoding="utf-8") as stream:
        rows = list(csv.DictReader(stream, delimiter="\t"))
    for field in ("project_id", "source_directory_id", "tests_directory_id"):
        require(any(row["op"] == "create" and row["file_id"] == str(data[field]) for row in rows),
                "missing directory create callback")
    reads = [row for row in rows if row["op"] == "read" and
             row["opener_pid"] == str(data["python_pid"]) and row["file_id"] in
             (str(data["module_id"]), str(data["test_script_id"]))]
    require({row["file_id"] for row in reads} ==
            {str(data["module_id"]), str(data["test_script_id"])},
            "Python callback did not cover both the module and test script")
    renames = [row for row in rows if row["op"] == "rename" and
               row["file_id"] == str(data["source_directory_id"])]
    destinations = [row["new_path"].rsplit("\\", 1) for row in renames]
    require([(parent.lower(), name) for parent, name in destinations] == [
        ("\\project\\empty", "relocated"), ("\\project\\empty", "Relocated"),
    ], "directory rename callbacks disagree with the application")
    data["directory_rename"]["callbacks"] = renames
    data["python_reads"] = reads


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--callbacks", type=Path)
    args = parser.parse_args()
    if args.callbacks:
        data = run(args.root)
        compare(data, args.callbacks)
    else:
        with tempfile.TemporaryDirectory(prefix="proj62-tree-", dir=args.root) as directory:
            data = run(Path(directory))
    args.output.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    print("PASS: nested files, directory listing, subtree rename and Python unittest")


if __name__ == "__main__":
    main()
