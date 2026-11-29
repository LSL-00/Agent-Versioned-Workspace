"""Own a persistent mount for the lifetime of the local dashboard."""
import argparse
import os
from pathlib import Path
import subprocess
import time
import uuid
import winreg

from src.dashboard.server import DashboardServer, Workspace

ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path, default=ROOT / "results/live-workspace")
    parser.add_argument("--drive", default="W:")
    parser.add_argument("--branch", default="main")
    parser.add_argument("--port", type=int, default=8765)
    args = parser.parse_args()
    if len(args.drive) != 2 or not args.drive[0].isalpha() or args.drive[1] != ":":
        parser.error("drive must be a drive letter, for example W:")
    if Path(args.drive + "\\").exists():
        parser.error("drive is occupied; choose another --drive")
    args.directory = args.directory.resolve()
    args.directory.mkdir(parents=True, exist_ok=True)
    cli = ROOT / "build/core-mingw/proj62_core.exe"
    mount = ROOT / "build/windows-fs/proj62_mount.exe"
    if not cli.is_file() or not mount.is_file():
        parser.error("build the core and Windows filesystem first")
    pipe = "proj62-dashboard-" + uuid.uuid4().hex
    workspace = Workspace(cli, pipe, args.drive + "\\")
    # Reserve the HTTP port before starting the mount.
    server = DashboardServer(("127.0.0.1", args.port), workspace)
    env = os.environ.copy()
    for key in (r"SOFTWARE\WOW6432Node\WinFsp", r"SOFTWARE\WinFsp"):
        try:
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, key) as handle:
                install = winreg.QueryValueEx(handle, "InstallDir")[0]
                env["PATH"] = str(Path(install) / "bin") + os.pathsep + env["PATH"]
                break
        except OSError:
            continue
    stamp = time.strftime("%Y%m%d-%H%M%S")
    log = args.directory / ("callbacks-" + stamp + ".tsv")
    process = None
    try:
        with (args.directory / ("mount-" + stamp + ".log")).open("w", encoding="utf-8") as output:
            process = subprocess.Popen([
                str(mount), args.drive, str(log), "--db", str(args.directory / "workspace.db"),
                "--branch", args.branch, "--pipe", pipe,
            ], stdin=subprocess.PIPE, stdout=output, stderr=subprocess.STDOUT, env=env)
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline:
                if process.poll() is not None:
                    raise RuntimeError("mount exited; inspect " + str(output.name))
                if Path(args.drive + "\\").exists():
                    try:
                        if workspace.call("status").get("status") == "ok":
                            break
                    except (OSError, RuntimeError, subprocess.TimeoutExpired):
                        pass
                time.sleep(0.1)
            else:
                raise TimeoutError("mount did not become ready")
            print("Dashboard: http://127.0.0.1:" + str(server.server_port), flush=True)
            print("Workspace: " + args.drive + "\\", flush=True)
            print("Database: " + str(args.directory / "workspace.db"), flush=True)
            print("Ctrl+C stops dashboard and unmounts; database is retained.", flush=True)
            server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
        if process and process.poll() is None:
            try:
                process.communicate(input=b"\n", timeout=10)
            except (OSError, subprocess.TimeoutExpired):
                process.kill()
                process.wait(timeout=5)


if __name__ == "__main__":
    main()
