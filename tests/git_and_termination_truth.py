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

from version_transition_truth import write_version
from windows_concurrency_truth import (
    WRITE, SHARE_READ, SHARING_VIOLATION, close_handle, open_file,
)
import windows_concurrency_truth


def git_experiment(root, git_dir, commands=None):
    if commands is None:
        commands = []
    environment = {key: value for key, value in os.environ.items()
                   if not key.upper().startswith("GIT_")}
    environment.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull,
                       GIT_TERMINAL_PROMPT="0")

    def git(*args):
        result = subprocess.run(["git", *args], cwd=root, env=environment, text=True,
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

    init = ["init", "-b", "main"]
    if git_dir is not None:
        init += ["--separate-git-dir", str(git_dir)]
    git(*init)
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


def crash_experiment(target, *, existing=False):
    original = b"ABCD"
    initial = write_version(target, "r+b" if existing else "xb", original)

    command = [sys.executable, windows_concurrency_truth.__file__, "--hold",
               str(target), str(WRITE), str(SHARE_READ)]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True) as process:
        try:
            ready = process.stdout.readline()
            if not ready or json.loads(ready) != {"pid": process.pid, "opened": True}:
                raise RuntimeError("holder did not open target")
            allowed_read = target.read_bytes()
            if allowed_read != original:
                raise AssertionError("concurrent reader saw unexpected bytes")
            competing, conflict = open_file(target, WRITE, SHARE_READ)
            if competing is not None:
                close_handle(competing)
            if conflict != SHARING_VIOLATION:
                raise AssertionError("expected sharing violation, got {}".format(conflict))
            started = time.perf_counter_ns()
            process.kill()
            process.wait(timeout=10)
            competing, recovered = open_file(target, WRITE, SHARE_READ)
            elapsed = time.perf_counter_ns() - started
            if competing is None:
                raise OSError("reopen failed: {}".format(recovered))
            close_handle(competing)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=10)

    observed = target.read_bytes()
    if observed != original:
        raise AssertionError("flushed bytes changed after termination")
    subsequent = write_version(target, "r+b", b"WXYZ")
    if target.read_bytes() != b"WXYZ":
        raise AssertionError("could not continue writing")
    return {"controller_pid": os.getpid(), "holder_pid": process.pid, "termination_exit_code": process.returncode,
            "open_before_termination_error": conflict, "reopen_error": recovered,
            "kill_to_reopen_ns": elapsed, "flushed_sha256": hashlib.sha256(observed).hexdigest(),
            "read_while_held": allowed_read.decode("ascii"),
            "read_after_termination": observed.decode("ascii"),
            "subsequent_write": "WXYZ", "writes": [initial, subsequent]}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--termination-only", action="store_true")
    parser.add_argument("--existing-sample", action="store_true",
                        help="overwrite the four-byte sample.bin in the explicitly supplied root")
    parser.add_argument("--git-only", action="store_true")
    parser.add_argument("--mounted-worktree", action="store_true",
                        help="create a new git-worktree directory on the supplied test mount")
    parser.add_argument("--in-tree-git", action="store_true",
                        help="keep .git in the worktree instead of a native side directory")
    args = parser.parse_args()
    if args.git_only and args.termination_only:
        parser.error("choose one workload")
    if (args.mounted_worktree or args.in_tree_git) and not args.git_only:
        parser.error("Git layout flags require --git-only")
    if args.git_only:
        root = Path(os.path.abspath(args.root))
        commands = []
        outcome = {"result": "FAIL", "root": str(root), "commands": commands,
                   "layout": "in-tree" if args.in_tree_git else "separate"}
        try:
            with tempfile.TemporaryDirectory(prefix="proj62-git-metadata-",
                                             dir=args.output.absolute().parent) as metadata:
                git_dir = None if args.in_tree_git else Path(metadata) / "git"
                if args.mounted_worktree:
                    worktree = root / "git-worktree"
                    worktree.mkdir()
                    outcome["git"] = git_experiment(worktree, git_dir, commands)
                else:
                    with tempfile.TemporaryDirectory(prefix="proj62-git-", dir=root) as worktree:
                        outcome["git"] = git_experiment(Path(worktree), git_dir, commands)
            del outcome["git"]["commands"]
            outcome["result"] = "PASS"
        except Exception as error:
            outcome["failure"] = str(error)
            raise
        finally:
            args.output.write_text(json.dumps(outcome, indent=2) + "\n", encoding="utf-8")
        print("PASS: Git commit/switch/rebase/reset/fsck")
        return
    if args.existing_sample and not args.termination_only:
        parser.error("--existing-sample requires --termination-only")
    root = Path(os.path.abspath(args.root)) if args.existing_sample else args.root.resolve(strict=True)
    if args.termination_only:
        if args.existing_sample:
            target = root / "sample.bin"
            if target.stat().st_size != 4:
                parser.error("existing sample.bin must be exactly four bytes")
            data = crash_experiment(target, existing=True)
        else:
            with tempfile.TemporaryDirectory(prefix="proj62-a7-", dir=root) as fixture:
                data = crash_experiment(Path(fixture) / "crash.bin")
        result = {"result": "PASS", "root": str(root), "termination": data}
        args.output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
        print("PASS: shared read, conflicting write open, terminate holder, reopen and overwrite")
        return
    with tempfile.TemporaryDirectory(prefix="proj62-a7-", dir=root) as fixture, \
         tempfile.TemporaryDirectory(prefix="proj62-git-metadata-") as metadata:
        worktree = Path(fixture) / "worktree"
        worktree.mkdir()
        git_data = git_experiment(worktree, Path(metadata) / "git")
        crash_data = crash_experiment(Path(fixture) / "crash.bin")
    result = {"result": "PASS", "root": str(root), "git": git_data, "termination": crash_data}
    args.output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print("PASS: Git commit/switch/rebase/reset/fsck; terminate holder/reopen/write")


if __name__ == "__main__":
    main()
