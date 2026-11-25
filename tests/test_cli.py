from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


class CliTests(unittest.TestCase):
    def test_session_registration_precedes_finish(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            events = Path(temp) / "events.jsonl"
            completed = subprocess.run(
                [
                    sys.executable,
                    "-m",
                    "src.cli.proj62c",
                    "session",
                    "run",
                    "--session",
                    "alpha",
                    "--actor",
                    "agent",
                    "--events",
                    str(events),
                    "--",
                    sys.executable,
                    "-c",
                    "print('child-ok')",
                ],
                cwd=ROOT,
                check=False,
            )
            self.assertEqual(completed.returncode, 0)
            records = [json.loads(line) for line in events.read_text(encoding="utf-8").splitlines()]
            self.assertEqual([item["kind"] for item in records], ["session_registered", "session_finished"])
            self.assertEqual(records[0]["session_id"], "alpha")
            self.assertEqual(records[1]["exit_code"], 0)

    def test_child_exit_code_is_forwarded(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            completed = subprocess.run(
                [
                    sys.executable,
                    "-m",
                    "src.cli.proj62c",
                    "session",
                    "run",
                    "--session",
                    "beta",
                    "--actor",
                    "agent",
                    "--events",
                    str(Path(temp) / "events.jsonl"),
                    "--",
                    sys.executable,
                    "-c",
                    "raise SystemExit(7)",
                ],
                cwd=ROOT,
                check=False,
            )
            self.assertEqual(completed.returncode, 7)

    def test_registration_contains_process_instance_and_job_members(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            registration = Path(temp) / "registration.json"
            completed = subprocess.run(
                [
                    sys.executable,
                    "-m",
                    "src.cli.proj62c",
                    "session",
                    "run",
                    "--session",
                    "gamma",
                    "--actor",
                    "agent",
                    "--events",
                    str(Path(temp) / "events.jsonl"),
                    "--registration",
                    str(registration),
                    "--",
                    sys.executable,
                    "-c",
                    "print('registered')",
                ],
                cwd=ROOT,
                check=False,
            )
            self.assertEqual(completed.returncode, 0)
            record = json.loads(registration.read_text(encoding="utf-8"))
            self.assertEqual(record["schema"], "proj62.session-registration/v1")
            self.assertTrue(record["root"]["created_filetime"].isdigit())
            self.assertTrue(record["root"]["executable"])
            self.assertTrue(record["command_process"]["created_filetime"].isdigit())
            self.assertEqual(Path(record["command_process"]["executable"]), Path(sys.executable))
            members = [item for item in record["job_notifications"] if item["kind"] == "new_process"]
            self.assertIn(record["root"]["pid"], [item["pid"] for item in members])
            self.assertIn(record["command_process"]["pid"], [item["pid"] for item in members])



if __name__ == "__main__":
    unittest.main()
