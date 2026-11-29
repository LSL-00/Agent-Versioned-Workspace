"""Deterministic three-session demonstration; these scripts are not real AI agents."""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import time
import urllib.request
import uuid
from urllib.parse import urlsplit

ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--url", default="http://127.0.0.1:8765")
    args = parser.parse_args()
    address = urlsplit(args.url)
    if address.scheme != "http" or address.hostname not in {"127.0.0.1", "localhost"}:
        parser.error("demonstration requires a local dashboard URL")
    base = args.url.rstrip("/")
    with urllib.request.urlopen(base + "/api/config", timeout=10) as response:
        config = json.load(response)
    folder = ROOT / "results" / ("dashboard-demo-" + time.strftime("%Y%m%d-%H%M%S"))
    folder.mkdir(parents=True, exist_ok=True)
    suffix = uuid.uuid4().hex[:8]
    project = Path(config["mount"]) / ("demo-" + suffix)
    cli = ROOT / "build/core-mingw/proj62_core.exe"

    def rpc(op, **fields):
        request = urllib.request.Request(base + "/api/rpc",
            data=json.dumps({"op": op, **fields}).encode(),
            headers={"X-Workspace-Token": config["token"], "Content-Type": "application/json"})
        with urllib.request.urlopen(request, timeout=30) as response:
            result = json.load(response)
        if result.get("status") != "ok":
            raise RuntimeError(result)
        return result

    def run(name, actor, code, expected=0):
        command = [sys.executable, "-B", "-m", "src.cli.proj62c", "session", "run",
                   "--session", "demo-" + name + "-" + suffix, "--actor", actor,
                   "--task", "scripted-dashboard-demo", "--tool", name,
                   "--pipe", config["pipe"], "--core-cli", str(cli),
                   "--events", str(folder / (name + ".jsonl")),
                   "--registration", str(folder / (name + ".registration.json")),
                   "--cwd", str(ROOT), "--", sys.executable, "-B", "-c", code]
        completed = subprocess.run(command, cwd=ROOT, timeout=60)
        if completed.returncode != expected:
            raise RuntimeError(name + " unexpected exit " + str(completed.returncode))

    prefix = "from pathlib import Path; p=Path(" + repr(str(project)) + "); "
    run("user", "user", prefix +
        "p.mkdir(); (p/'calc.py').write_text('def add(a,b):\\n    return a+b\\n')")
    checkpoint = "demo-safe-" + suffix
    rpc("checkpoint", name=checkpoint, request_id=uuid.uuid4().hex)
    run("script-a", "agent", prefix +
        "f=p/'calc.py'; print(f.read_text()); f.write_text('def add(a,b):\\n    return a-b\\n')")
    run("script-b", "agent", prefix +
        "source=(p/'calc.py').read_text(); scope={}; exec(source,scope); assert scope['add'](2,3)==5", expected=1)
    knowledge_id = "demo-test-" + suffix
    rpc("knowledge_record", knowledge_id=knowledge_id,
        session="demo-script-b-" + suffix, summary="脚本测试失败：add(2,3) 与预期不符")
    before = rpc("knowledge_eval", knowledge_id=knowledge_id)
    rpc("restore", target=checkpoint, request_id=uuid.uuid4().hex)
    after = rpc("knowledge_eval", knowledge_id=knowledge_id)
    assert (project / "calc.py").read_text() == "def add(a,b):\n    return a+b\n"
    assert after["state"] == "stale", after
    rpc("fork", source=checkpoint, new_branch="demo-idea-" + suffix, request_id=uuid.uuid4().hex)
    result = {"mode": "deterministic scripts, not real AI agents", "project": str(project),
              "checkpoint": checkpoint, "knowledge_before": before, "knowledge_after": after,
              "verify": rpc("verify")}
    (folder / "result.json").write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print("Demo complete. Refresh the dashboard. Evidence: " + str(folder))


if __name__ == "__main__":
    main()
