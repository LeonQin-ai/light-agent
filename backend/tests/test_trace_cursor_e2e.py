"""Exercise the paginated terminal trace view against a native server."""

import json
from pathlib import Path
import tempfile
import unittest
from urllib.parse import urlencode

from test_evolver_lessons_e2e import BINARY, call, server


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


def get_page(port, after="", limit=100):
    return call(port, ENDPOINT + "?" + urlencode({"after": after, "limit": limit}))


@unittest.skipUnless(BINARY.is_file(), "build Light Agent or set COA_EVOLVER_TEST_BINARY")
class TraceCursorTest(unittest.TestCase):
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
