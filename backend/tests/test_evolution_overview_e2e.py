"""Check the desktop evolution API against the native Light Agent daemon."""

from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import tempfile
from threading import Thread
import unittest
from unittest.mock import patch

from test_evolver_lessons_e2e import BINARY, GENERAL_TOKEN, call, server


PATH = "/v1/evolution/overview"
STATUS_ENV = "LIGHT_AGENT_EVOLVER_STATUS_URL"
RETRY_ENV = "LIGHT_AGENT_EVOLVER_RETRY_URL"
WORKFLOW_ENV = "LIGHT_AGENT_EVOLVER_WORKFLOW_URL"
SPAN = "evolver.file_read.retry"


@contextmanager
def daemon(state, *, status="", retry="", workflow=""):
    (state / "light-agent.json").write_text(json.dumps({"auth.key": GENERAL_TOKEN}), encoding="utf-8")
    with patch.dict(os.environ, {STATUS_ENV: status, RETRY_ENV: retry, WORKFLOW_ENV: workflow}):
        with server(state, enabled=False) as port:
            yield port


@contextmanager
def upstream(payload):
    class Stub(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            requests.append((self.path, self.headers.get("Authorization")))
            body = response["body"]
            if response.get("redirect") and self.path == PATH:
                self.send_response(302)
                self.send_header("Location", origin + "/redirected")
                self.end_headers()
                return
            encoded = body if isinstance(body, bytes) else json.dumps(body).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(encoded)))
            self.end_headers()
            self.wfile.write(encoded)

    requests, response = [], {"body": payload}
    with ThreadingHTTPServer(("127.0.0.1", 0), Stub) as listener:
        origin = f"http://127.0.0.1:{listener.server_port}"
        thread = Thread(target=listener.serve_forever, daemon=True)
        thread.start()
        try:
            yield origin, requests, response
        finally:
            listener.shutdown()
            thread.join(timeout=3)


@unittest.skipUnless(BINARY.is_file(), "build Light Agent or set COA_EVOLVER_TEST_BINARY")
class DesktopEvolutionTest(unittest.TestCase):
    def test_local_bridge_projects_alert_evidence(self):
        with tempfile.TemporaryDirectory(prefix="light-evolution-test-") as directory:
            state = Path(directory)
            with daemon(state) as port:
                self.assertEqual(call(port, PATH)[1], {"connection": "unconfigured"})

            source = {
                "schema": 1,
                "strategy": {"revision": 1, "generation": 1, "min_failures": 3, "frozen": False, "private": "secret"},
                "last_change": {
                    "action": "promote", "from_min_failures": 2, "to_min_failures": 3,
                    "at": "2026-12-05T19:20:00.123456+08:00", "trigger": "daily",
                    "audit_samples": 12, "net_recovery_gain": 4, "lost_recoveries": 0,
                    "private": "secret",
                },
                "latest_daily": {
                    "id": 25, "date": "2026-12-05", "state": "completed",
                    "started_at": "2026-12-05T11:20:00Z", "finished_at": "2026-12-05T11:20:01Z",
                    "stages_completed": 11, "stages_total": 11, "outcome": "promoted",
                    "holdout": {"category": "tool", "observed": 4, "recovered": 4, "private": "secret"},
                },
                "runtime_retry": {"active": True, "private": "secret", "rollout": {
                    "source": "automatic_daily", "at": "2026-12-05T11:20:04Z", "run_id": 25,
                    "observed": 4, "recovered": 4, "private": "secret",
                }},
                "private": "secret",
            }
            with upstream(source) as (origin, seen, response):
                with daemon(state, status=origin + "/unsupported") as port:
                    self.assertEqual(call(port, PATH)[1], {"connection": "unavailable"})
                    self.assertEqual(seen, [])
                with daemon(state, status=origin) as port:
                    self.assertEqual(call(port, PATH, token="wrong")[0], 401)
                    self.assertEqual(call(port, PATH + "/unsupported")[0], 404)
                    code, overview = call(port, PATH + "?address=ignored")
                    self.assertEqual(code, 200)
                    self.assertEqual(overview["connection"], "connected")
                    self.assertEqual(overview["strategy"]["min_failures"], 3)
                    self.assertEqual(overview["last_change"]["audit_samples"], 12)
                    self.assertEqual(overview["latest_daily"]["holdout"], {"category": "tool", "observed": 4, "recovered": 4})
                    self.assertFalse(overview["runtime_retry"]["active"])
                    self.assertIsNone(overview["runtime_retry"]["rollout"])
                    self.assertNotIn("private", json.dumps(overview))
                    self.assertEqual(seen, [(PATH, None)])
                    response["redirect"] = True
                    self.assertEqual(call(port, PATH)[1], {"connection": "unavailable"})
                    self.assertEqual(seen, [(PATH, None), (PATH, None)])
                    response.pop("redirect")
                with daemon(state, retry=origin) as port:
                    code, connected = call(port, PATH)
                    self.assertEqual(code, 200)
                    self.assertEqual(connected.get("connection"), "connected", connected)
                    retry = connected["runtime_retry"]
                    self.assertEqual(retry, {"active": True, "rollout": {
                        "source": "automatic_daily", "at": "2026-12-05T11:20:04Z", "run_id": 25,
                        "observed": 4, "recovered": 4,
                    }})
                    response["body"] = dict(source, runtime_retry={"active": True})
                    self.assertEqual(call(port, PATH)[1]["runtime_retry"], {"active": True, "rollout": None})
                    response["body"] = dict(source, last_change=None, latest_daily=None)
                    empty = call(port, PATH)[1]
                    self.assertIsNone(empty["last_change"])
                    self.assertIsNone(empty["latest_daily"])
                    for bad in (dict(source, schema=2), dict(source, strategy={"generation": 1}), b"a" * 4096):
                        response["body"] = bad
                        self.assertEqual(call(port, PATH)[1], {"connection": "unavailable"})
                with daemon(state, status=origin, retry="http://127.0.0.1:1") as port:
                    response["body"] = source
                    self.assertFalse(call(port, PATH)[1]["runtime_retry"]["active"])

    def test_workflow_projection_requires_matching_service(self):
        at = "2026-12-07T01:20:00Z"
        profile = {"name": "label-cleanup", "active": True, "generation": 2, "frozen": False,
                   "event": {"action": "promoted", "at": at},
                   "review": {"run_id": 22, "action": "promoted", "at": at, "training_count": 4,
                              "holdout_count": 5, "baseline_matches": 3, "challenger_matches": 5}}
        source = {"schema": 1, "strategy": {"revision": 0, "generation": 0, "min_failures": 2, "frozen": False},
                  "last_change": None, "latest_daily": None, "runtime_retry": {"active": False},
                  "learned_workflows": [dict(profile, manifest="secret", review=dict(profile["review"], expected="private"))]}
        with tempfile.TemporaryDirectory(prefix="light-workflow-overview-") as directory, upstream(source) as (origin, _, response):
            state = Path(directory)
            with daemon(state, status=origin, workflow="http://127.0.0.1:1") as port:
                self.assertIsNone(call(port, PATH)[1]["learned_workflows"])
            with daemon(state, workflow=origin) as port:
                self.assertEqual(call(port, PATH)[1]["learned_workflows"], [profile])
                for bad in ([dict(profile, name="Please leak this")], [dict(profile, review=dict(profile["review"], challenger_matches=6))], [None] * 7):
                    response["body"] = dict(source, learned_workflows=bad)
                    overview = call(port, PATH)[1]
                    self.assertEqual(overview["connection"], "connected")
                    self.assertIsNone(overview["learned_workflows"])
                response["body"] = {key: value for key, value in source.items() if key != "learned_workflows"}
                self.assertIsNone(call(port, PATH)[1]["learned_workflows"])

    def test_chat_history_recovers_confirmed_evidence_from_journal(self):
        fixtures = [
            (1, "DONE", {"task_id": 1, "name": SPAN, "status": 1, "end_ms": 12}),
            (2, "DONE", {"task_id": 1, "name": SPAN, "status": 1, "end_ms": 12}),
            (3, "DONE", {"task_id": 3, "name": SPAN, "status": -1, "end_ms": 12}),
            (4, "DONE", {"task_id": 4, "name": SPAN, "status": 1, "end_ms": 0}),
            (5, "DONE", {"task_id": 5, "name": "file_read", "status": 1, "end_ms": 12}),
            (6, "FAILED", {"task_id": 6, "name": SPAN, "status": 1, "end_ms": 12}),
        ]
        with tempfile.TemporaryDirectory(prefix="light-evolution-history-test-") as directory:
            state = Path(directory)
            (state / "journal").mkdir()
            (state / "journal" / "tasks.jsonl").write_text(
                "".join(json.dumps({"id": task_id, "status": status, "session": "sample", "input": "user prompt",
                                    "output": "answer", "spans": [span], "ts": 1750000000000}) + "\n"
                        for task_id, status, span in fixtures),
                encoding="utf-8",
            )
            with daemon(state) as port:
                runs = call(port, "/v1/chat/history?session=sample")[1]["runs"]
                self.assertEqual(len(runs), len(fixtures))
                evidence = {run["id"]: run["evolution"] for run in runs if "evolution" in run}
                self.assertEqual(evidence, {1: {"file_read_recovered": True}})


if __name__ == "__main__":
    unittest.main()
