"""Exercise authenticated Evolver imports against the native Memory OS."""

import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time
import unittest
from contextlib import contextmanager
from urllib.error import HTTPError
from urllib.request import Request, urlopen


BACKEND = Path(__file__).resolve().parents[1]
BINARY = Path(os.environ.get("COA_EVOLVER_TEST_BINARY", BACKEND / "build" /
    ("light-agent.exe" if os.name == "nt" else "light-agent")))
PRODUCER_TOKEN = "dedicated-evolver-lesson-transport-token"
GENERAL_TOKEN = "general-light-agent-fixture-api-key"
ENDPOINT = "/v1/memory/evolution-lessons"
REVOKE = ENDPOINT + "/revoke"


def call(port, path, *, token=GENERAL_TOKEN, body=None):
    request = Request(
        f"http://127.0.0.1:{port}{path}",
        data=body if isinstance(body, bytes) else (json.dumps(body).encode() if body is not None else None),
        headers={"Authorization": f"Bearer {token}", "Content-Type": "application/json"},
    )
    try:
        response = urlopen(request, timeout=3)
    except HTTPError as error:
        response = error
    with response:
        return response.status, json.load(response)


@contextmanager
def server(state, *, enabled, producer_token=PRODUCER_TOKEN, source="test-evolver"):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    env = dict(os.environ)
    env.pop("COA_EVOLVER_LESSON_TOKEN", None)
    env["COA_EVOLVER_LESSON_SOURCE"] = source
    if enabled:
        env["COA_EVOLVER_LESSON_TOKEN"] = producer_token
    log = state / "evolver-test.log"
    with log.open("wb") as output:
        process = subprocess.Popen(
            [str(BINARY.resolve()), "--state", str(state), "--workspace", str(state), "serve", str(port)],
            stdout=output, stderr=output, env=env,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
        )
        try:
            for _ in range(100):
                if process.poll() is not None:
                    break
                try:
                    if call(port, "/v1/scheduler")[0] == 200:
                        yield port
                        return
                except OSError:
                    time.sleep(0.05)
            raise RuntimeError(log.read_text(encoding="utf-8", errors="replace"))
        finally:
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=5)


@unittest.skipUnless(BINARY.is_file(), "build Light Agent or set COA_EVOLVER_TEST_BINARY")
class EvolverLessonsTest(unittest.TestCase):
    def test_revocation_is_authenticated_idempotent_and_durable(self):
        lesson = {
            "run_id": "73", "category": "timeout", "source_traces": ["trace-a", "trace-b"],
            "historical_result": {"category": "timeout", "observed": 4, "recovered": 4},
        }
        retire = {"run_id": lesson["run_id"]}
        def send(port, path, body):
            return call(port, path, token=PRODUCER_TOKEN, body=body)

        with tempfile.TemporaryDirectory(prefix="coa-evolver-revoke-") as directory:
            state = Path(directory)
            (state / "light-agent.json").write_text(json.dumps({"auth.key": GENERAL_TOKEN}), encoding="utf-8")
            records = state / "memory" / "records"
            with server(state, enabled=False) as port:
                self.assertEqual(send(port, REVOKE, retire)[0], 404)
            with server(state, enabled=True) as port:
                self.assertEqual(call(port, REVOKE, body=retire)[0], 401)
                for bad in (b'{"run_id":"73\\u0000"}', {"run_id": 73}, {"run_id": "073"},
                            {"run_id": "73", "unknown": True}):
                    self.assertEqual(send(port, REVOKE, bad)[0], 400)
                code, stored = send(port, ENDPOINT, lesson)
                self.assertEqual(code, 200, stored)
                record = records / (stored["record_id"] + ".md")
                original = record.read_text(encoding="utf-8").split("\n---\n", 1)[1]
                retired = {"ok": True, "record_id": stored["record_id"], "deprecated": True, "duplicate": False}
                self.assertEqual(send(port, REVOKE, retire), (200, retired))
                header, content = record.read_text(encoding="utf-8").split("\n---\n", 1)
                self.assertIn("status: deprecated", header)
                self.assertIn("version: 2", header)
                self.assertEqual(content, original)
                repeated = dict(retired, duplicate=True)
                self.assertEqual(send(port, REVOKE, retire), (200, repeated))
                self.assertEqual(send(port, ENDPOINT, lesson), (200, repeated))
                code, advanced = send(port, REVOKE, {"run_id": "74"})
                self.assertEqual(code, 200, advanced)
                self.assertTrue(advanced["deprecated"])
                self.assertFalse(advanced["duplicate"])
            with server(state, enabled=True, source="other-producer") as port:
                code, other = send(port, ENDPOINT, lesson)
                self.assertEqual(code, 200, other)
                self.assertNotEqual(other["record_id"], stored["record_id"])
                self.assertIn("status: verified", (records / (other["record_id"] + ".md")).read_text(encoding="utf-8"))
            with server(state, enabled=True) as port:
                self.assertEqual(send(port, REVOKE, retire), (200, repeated))
                self.assertEqual(send(port, ENDPOINT, dict(lesson, run_id="74")), (200, dict(advanced, duplicate=True)))
            self.assertIn("status: deprecated", (records / (advanced["record_id"] + ".md")).read_text(encoding="utf-8"))

    def test_native_import_is_authorized_idempotent_and_durable(self):
        lesson = {
            "run_id": "27",
            "category": "timeout",
            "source_traces": ["trace-b", "trace-a"],
            "historical_result": {"category": "timeout", "observed": 5, "recovered": 4},
        }
        with tempfile.TemporaryDirectory(prefix="coa-evolver-test-") as folder:
            state = Path(folder)
            (state / "light-agent.json").write_text(json.dumps({"auth.key": GENERAL_TOKEN}), encoding="utf-8")
            with server(state, enabled=False) as port:
                self.assertEqual(call(port, ENDPOINT, token=PRODUCER_TOKEN, body=lesson)[0], 404)
            with server(state, enabled=True, producer_token=GENERAL_TOKEN) as port:
                self.assertEqual(call(port, ENDPOINT, body=lesson)[0], 404)

            def send(port, data):
                return call(port, ENDPOINT, token=PRODUCER_TOKEN, body=data)

            with server(state, enabled=True) as port:
                self.assertEqual(call(port, ENDPOINT, body=lesson)[0], 401)
                self.assertEqual(send(port, dict(lesson, source_traces=["duplicate", "duplicate"]))[0], 400)
                self.assertEqual(send(port, dict(lesson, run_id=27))[0], 400)
                qualified = dict(lesson["historical_result"], recovered=2)
                self.assertEqual(send(port, dict(lesson, historical_result=qualified))[0], 400)
                ambiguous = json.dumps(lesson).replace('"trace-a"', '"trace-a\\u0000"').encode()
                self.assertEqual(send(port, ambiguous)[0], 400)

                # A disk error cannot make a subsequent submission look stored.
                records = state / "memory" / "records"
                backup = records.with_name("records-backup")
                records.rename(backup)
                try:
                    records.write_text("block writes", encoding="utf-8")
                    self.assertEqual(send(port, lesson)[0], 503)
                finally:
                    if records.is_file():
                        records.unlink()
                    backup.rename(records)
                code, inserted = send(port, lesson)
                self.assertEqual(code, 200, inserted)
                self.assertFalse(inserted["duplicate"])
                record = records / (inserted["record_id"] + ".md")
                header, content = record.read_text(encoding="utf-8").split("\n---\n", 1)
                self.assertIn("type: semantic", header)
                self.assertIn("status: verified", header)
                self.assertIn("4 of 5 recovered", content)
                metadata = json.loads(content.split("\n\n", 1)[1])
                self.assertEqual(metadata["source"], "test-evolver")
                self.assertEqual(metadata["source_traces"], ["trace-a", "trace-b"])

                self.assertEqual(send(port, dict(lesson, source_traces=["trace-a", "trace-b"])),
                                 (200, dict(inserted, duplicate=True)))
                self.assertEqual(send(port, dict(lesson, source_traces=["trace-c", "trace-b"]))[0], 409)
                self.assertEqual(list(records.glob("mem_evolver_*.md")), [record])

            with server(state, enabled=True) as port:
                self.assertEqual(send(port, lesson), (200, dict(inserted, duplicate=True)))


if __name__ == "__main__":
    unittest.main()
