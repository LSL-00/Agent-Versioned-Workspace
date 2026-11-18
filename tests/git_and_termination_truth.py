"""Exercise Git coexistence and process-termination behavior on a Windows root."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from windows_concurrency_truth import WRITE, SHARE_READ, close_handle, open_file
import windows_concurrency_truth


def git_experiment(root, git_dir):
    commands = []

    def git(*args):
        result = subprocess.run(["git", *args], cwd=root, text=True,
                                capture_output=True, timeout=30)
        commands.append({"args": list(args), "exit_code": result.returncode,
                         "stdout": result.stdout.strip(), "stderr": result.stderr.strip()})
        if result.returncode:
            raise RuntimeError("git {} failed: {}".format(args, result.stderr))
        return result.stdout.strip()

    def put(name, content):
        (root / name).write_bytes(content)

    def commit(name, content, message):
        put(name, content)
        git("add", "--", name)
        git("commit", "-m", message)
        return git("rev-parse", "HEAD")

    def check(condition, message):
        if not condition:
            raise AssertionError(message)

    git("init", "-b", "main", "--separate-git-dir", str(git_dir))
    git("config", "user.name", "proj62 test")
    git("config", "user.email", "proj62@example.invalid")
    git("config", "core.autocrlf", "false")
    git("config", "commit.gpgsign", "false")
    base = commit("base.txt", b"base\n", "base")
    git("switch", "-c", "feature")
    feature = commit("feature.txt", b"feature\n", "feature")
    git("switch", "main")
    check(not (root / "feature.txt").exists(), "switch did not remove feature file")
    main = commit("main.txt", b"main\n", "main")
    git("switch", "feature")
    git("rebase", "main")
    rebased = git("rev-parse", "HEAD")
    check(rebased != feature and git("rev-parse", "HEAD^") == main, "unexpected rebase parent")
    check((root / "feature.txt").read_bytes() == b"feature\n" and
          (root / "main.txt").read_bytes() == b"main\n", "unexpected rebased tree")
    git("reset", "--hard", "main")
    check(git("rev-parse", "HEAD") == main and not (root / "feature.txt").exists(),
          "reset did not restore main tree")
    check(git("status", "--porcelain") == "", "worktree/index should be clean")
    git("fsck", "--full")
    return {"base": base, "feature_before_rebase": feature, "main": main,
            "rebased": rebased, "commands": commands}


def crash_experiment(root):
    target = root / "crash.bin"
    original = b"ABCD"
    with target.open("xb") as stream:
        stream.write(original)
        stream.flush()
        os.fsync(stream.fileno())

    command = [sys.executable, windows_concurrency_truth.__file__, "--hold",
               str(target), str(WRITE), str(SHARE_READ)]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True) as process:
        if not json.loads(process.stdout.readline())["opened"]:
            raise RuntimeError("holder did not open target")
        competing, conflict = open_file(target, WRITE, SHARE_READ)
        if competing is not None:
            close_handle(competing)
        if conflict != 32:
            raise AssertionError("expected competing open to fail before termination")
        started = time.perf_counter_ns()
        process.kill()
        process.wait(timeout=10)
        competing, recovered = open_file(target, WRITE, SHARE_READ)
        if competing is None:
            raise OSError("reopen failed: {}".format(recovered))
        close_handle(competing)
        elapsed = time.perf_counter_ns() - started

    observed = target.read_bytes()
    if observed != original:
        raise AssertionError("flushed bytes changed after termination")
    target.write_bytes(b"WXYZ")
    if target.read_bytes() != b"WXYZ":
        raise AssertionError("could not continue writing")
    return {"holder_pid": process.pid, "termination_exit_code": process.returncode,
            "open_before_termination_error": conflict, "reopen_error": recovered,
            "kill_to_reopen_ns": elapsed, "flushed_sha256": hashlib.sha256(observed).hexdigest(),
            "subsequent_write": "WXYZ"}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    root = args.root.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="proj62-a7-", dir=root) as fixture, \
         tempfile.TemporaryDirectory(prefix="proj62-git-metadata-") as metadata:
        worktree = Path(fixture) / "worktree"
        worktree.mkdir()
        git_data = git_experiment(worktree, Path(metadata) / "git")
        crash_data = crash_experiment(Path(fixture))
    result = {"result": "PASS", "root": str(root), "git": git_data, "termination": crash_data}
    args.output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print("PASS: Git commit/switch/rebase/reset/fsck; terminate holder/reopen/write")


if __name__ == "__main__":
    main()
