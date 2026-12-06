"""Exercise the paginated terminal trace view against a native server."""

import json
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import tempfile
from threading import Thread
import time
import unittest
from unittest.mock import patch
from urllib.parse import urlencode

from test_evolver_lessons_e2e import BINARY, GENERAL_TOKEN, call, server


ENDPOINT = "/v1/trace/history/page"


def entry(task, state="DONE", ts=1760000000123):
    record = {
        "id": task,
        "status": state,
        "session": "history-fixture",
        "ts": ts,
        "input": "not-for-trace-consumers",
        "output": "not-for-trace-consumers",
    }
    if state == "DONE":
        record["spans"] = [{
            "id": task + 1,
            "name": "tool.file_read",
            "status": 1,
            "duration_ms": 8,
            "command": "not-for-trace-consumers",
            "result": "not-for-trace-consumers",
        }]
    return json.dumps(record, separators=(",", ":")).encode()


def get_page(port, after="", limit=100, version=None):
    query = {"after": after, "limit": limit}
    if version is not None:
        query["version"] = version
    return call(port, ENDPOINT + "?" + urlencode(query))


@contextmanager
def recovering_model(workspace):
    actions = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            self.rfile.read(int(self.headers["Content-Length"]))
            if len(actions) == 1:
                (workspace / "fixture-read.txt").write_text("private-fixture-result", encoding="utf-8")
            if len(actions) < 2:
                name, args = "file_read", {"path": "fixture-read.txt"}
            else:
                name, args = "complete_task", {"status": "complete", "requires_tools": False,
                                                "answer": "Observed private-fixture-result"}
            actions.append(name)
            body = json.dumps({"choices": [{"message": {"role": "assistant", "content": "", "tool_calls": [{
                    "id": f"call-{len(actions)}", "type": "function",
                    "function": {"name": name, "arguments": json.dumps(args)},
                }]}, "finish_reason": "tool_calls"}],
                "usage": {"prompt_tokens": 17, "completion_tokens": 7, "total_tokens": 24}}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as model:
        thread = Thread(target=model.serve_forever, daemon=True)
        thread.start()
        try:
            yield f"http://127.0.0.1:{model.server_port}", actions
        finally:
            model.shutdown()
            thread.join()


@unittest.skipUnless(BINARY.is_file(), "build Light Agent or set COA_EVOLVER_TEST_BINARY")
class TraceCursorTest(unittest.TestCase):
    def test_v2_is_opt_in_and_drops_private_span_names_and_text(self):
        with tempfile.TemporaryDirectory(prefix="coa-trace-v2-") as folder:
            state = Path(folder)
            journal = state / "journal" / "tasks.jsonl"
            journal.parent.mkdir()
            finished = json.loads(entry(2))
            finished["spans"] = [
                {"id": 2, "name": "task.run", "status": 1, "tokens_in": 33, "tokens_out": 0},
                {"id": 3, "name": "workflow.step", "status": 1, "step_id": 1},
                {"id": 4, "name": "tool.file_read", "status": -1, "step_id": 1, "parent_id": 3},
                {"id": 5, "name": "tool.private-fixture-result", "status": 1, "step_id": 2, "parent_id": 3,
                 "result": "private-fixture-result", "command": "not-for-trace-consumers", "tokens_in": -5},
            ]
            journal.write_bytes(entry(1) + b"\n" + json.dumps(finished).encode() + b"\n")
            with server(state, enabled=False) as port:
                self.assertEqual(get_page(port, version=3), (400, {"code": "TRACE_CURSOR_INVALID"}))
                self.assertEqual(call(port, ENDPOINT + "?version=2&version=1")[0], 400)
                _, first = get_page(port, limit=1)
                self.assertNotIn("version", first)
                self.assertIn("session", first["records"][0])
                v1, old = get_page(port, after=first["next_cursor"], version=1)
                v2, current = get_page(port, after=first["next_cursor"], version=2)
                self.assertEqual((v1, v2), (200, 200))
                self.assertEqual(current["version"], 2)
                self.assertEqual(old["next_cursor"], current["next_cursor"])
                row = current["records"][0]
                self.assertEqual(set(row), {"id", "status", "spans", "ts"})
                self.assertEqual(row["status"], "DONE")
                self.assertEqual(row["spans"], [
                    {"id": 2, "name": "task.run", "status": 1, "tokens_in": 33, "tokens_out": 0},
                    {"id": 3, "name": "workflow.step", "status": 1, "step_id": 1},
                    {"id": 4, "name": "tool.file_read", "status": -1, "step_id": 1, "parent_id": 3},
                    {"id": 5, "name": "tool.other", "status": 1, "step_id": 2, "parent_id": 3},
                ])
                self.assertNotIn("private-fixture-result", json.dumps(current))
                self.assertNotIn("not-for-trace-consumers", json.dumps(current))
                self.assertNotIn("tokens_in", old["records"][0]["spans"][0])

    def test_native_recovery_keeps_failed_tool_in_successful_task_with_usage(self):
        with tempfile.TemporaryDirectory(prefix="coa-trace-runtime-") as folder:
            state = Path(folder)
            with recovering_model(state) as (origin, actions):
                config = {"auth.key": GENERAL_TOKEN, "llm.provider": "openai",
                          "llm.base_url": origin, "llm.model": "trace-fixture", "llm.api_key": "trace-fixture-token",
                          "reasoning.max_rounds": 5}
                (state / "light-agent.json").write_text(json.dumps(config), encoding="utf-8")
                with patch.dict(os.environ, {"COA_TOOL_PROTOCOL": "native", "LIGHT_AGENT_EVOLVER_RETRY_URL": ""}):
                    with server(state, enabled=False) as port:
                        self.assertEqual(call(port, ENDPOINT + "?version=2", token="wrong")[0], 401)
                        request = {"session": "private-fixture-session", "message": "Read fixture-read.txt with file_read.",
                                   "stream": False, "permission_mode": "auto"}
                        code, created = call(port, "/v1/chat", body=request)
                        self.assertIn(code, (200, 202), created)
                        deadline = time.monotonic() + 15
                        terminal = None
                        while time.monotonic() < deadline:
                            _, page = get_page(port, version=2)
                            terminal = next((row for row in page["records"] if row["id"] == created["id"]), None)
                            if terminal:
                                break
                            time.sleep(0.1)
                        self.assertIsNotNone(terminal)
                        self.assertEqual(terminal["status"], "DONE", terminal)
                        file_reads = [span for span in terminal["spans"] if span["name"] == "tool.file_read"]
                        self.assertEqual([(span["step_id"], span["status"]) for span in file_reads], [(1, -1), (2, 1)])
                        root = next(span for span in terminal["spans"] if span["name"] == "task.run")
                        self.assertEqual((root["tokens_in"], root["tokens_out"]), (len(actions) * 17, len(actions) * 7))
                        self.assertTrue(all(span["duration_ms"] >= 0 for span in terminal["spans"]))
                        packed = json.dumps(terminal)
                        for private in ("fixture-read.txt", "private-fixture-result", "private-fixture-session", "trace-fixture-token"):
                            self.assertNotIn(private, packed)

    def test_page_order_privacy_bounds_and_resume(self):
        with tempfile.TemporaryDirectory(prefix="coa-trace-cursor-") as folder:
            state = Path(folder)
            journal = state / "journal" / "tasks.jsonl"
            journal.parent.mkdir()
            records = [entry(999, "RUNNING")] * 513 + [entry(999)]
            expected = [999, *range(204, -1, -1)]
            records.extend(entry(task) for task in expected[1:])
            journal.write_bytes(b"\n".join(records) + b"\n")
            with server(state, enabled=False) as port:
                self.assertEqual(get_page(port, after="forged"), (400, {"code": "TRACE_CURSOR_INVALID"}))
                self.assertEqual(get_page(port, limit=0), (400, {"code": "TRACE_CURSOR_INVALID"}))
                status, first = get_page(port)
                self.assertEqual(status, 200)
                self.assertEqual(first["records"], [])
                self.assertTrue(first["has_more"])
                cursor = first["next_cursor"]
                actual = []
                while True:
                    status, result = get_page(port, cursor)
                    self.assertEqual(status, 200, result)
                    self.assertNotEqual(cursor, result["next_cursor"])
                    cursor = result["next_cursor"]
                    actual.extend(result["records"])
                    if not result["has_more"]:
                        break
                self.assertEqual([row["id"] for row in actual], expected)
                self.assertTrue(all(len(r["spans"]) == 1 for r in actual))
                self.assertNotIn("not-for-trace-consumers", json.dumps(actual))
                self.assertEqual(actual[0]["spans"][0]["duration_ms"], 8)
                code, legacy = call(port, "/v1/trace/history?task_id=999")
                self.assertEqual(code, 200)
                self.assertIn("command", legacy[-1]["spans"][0])
                with journal.open("ab") as f:
                    f.write(entry(504))
                status, partial = get_page(port, cursor)
                self.assertEqual(status, 200)
                self.assertEqual(partial["next_cursor"], cursor)
                self.assertFalse(partial["has_more"])
                with journal.open("ab") as f:
                    f.write(b"\n{bad data}\n" + entry(505) + b"\n")

            with server(state, enabled=False) as port:
                status, after_restart = get_page(port, cursor)
                self.assertEqual(status, 200, after_restart)
                self.assertEqual([row["id"] for row in after_restart["records"]], [504, 505])
                self.assertEqual(after_restart["skipped_records"], 1)
                latest = after_restart["next_cursor"]
                retained = journal.read_bytes()
                with journal.open("r+b") as f:
                    f.seek(0)
                    f.write(retained.replace(b"1760000000123", b"1760000000124"))
                self.assertEqual(get_page(port, latest),
                                 (409, {"code": "TRACE_CURSOR_EXPIRED", "reason": "changed"}))
                with journal.open("r+b") as f:
                    f.truncate(0)
                self.assertEqual(get_page(port, latest),
                                 (409, {"code": "TRACE_CURSOR_EXPIRED", "reason": "truncated"}))
                journal.rename(journal.with_name("old.jsonl"))
                journal.write_bytes(entry(706) + b"\n")
                self.assertEqual(get_page(port, latest),
                                 (409, {"code": "TRACE_CURSOR_EXPIRED", "reason": "rotated"}))


if __name__ == "__main__":
    unittest.main()
