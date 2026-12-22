"""Simulates only the WS frame to verify that there is a daemon protocol envelope; no network connection is created."""
import asyncio
import json
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from daemon_client import DaemonClient, DaemonError


class Socket:
    def __init__(self, responses):
        self.responses = iter(responses)
        self.sent = []
        self.closed = False

    async def send(self, payload):
        self.sent.append(json.loads(payload))

    async def recv(self):
        return json.dumps(next(self.responses))

    async def close(self):
        self.closed = True


class DaemonClientTests(unittest.IsolatedAsyncioTestCase):
    async def test_request_ids_token_and_unmatched_messages(self):
        socket = Socket([
            {"request_id": "other", "success": False},
            {"request_id": "1", "success": True, "data": {"primitives": []}},
            {"request_id": "2", "success": True, "data": {"summary": {}}},
        ])
        client = DaemonClient("unused", token="test-token")
        client._ws = socket
        self.assertEqual(await client.list_primitives(warm=True), {"primitives": []})
        await client.session_report("s1", include_events=False)
        self.assertEqual(socket.sent[0], {
            "command": "list_primitives", "params": {"warm": True, "__token": "test-token"},
            "request_id": "1",
        })
        self.assertEqual(socket.sent[1]["params"]["session_id"], "s1")
        self.assertFalse(socket.sent[1]["params"]["include_events"])
        self.assertEqual(socket.sent[1]["request_id"], "2")

    async def test_server_error_preserves_structured_data(self):
        client = DaemonClient("unused")
        client._ws = Socket([{"request_id": "1", "success": False,
                              "message": "rejected", "data": {"issues": ["bad plan"]}}])
        with self.assertRaises(DaemonError) as caught:
            await client.inject_plan({"steps": []})
        self.assertEqual(str(caught.exception), "rejected")
        self.assertEqual(caught.exception.data, {"issues": ["bad plan"]})

    async def test_receive_timeout(self):
        class SlowSocket(Socket):
            async def recv(self):
                await asyncio.sleep(10)
        client = DaemonClient("unused", timeout=.001)
        client._ws = SlowSocket([])
        with self.assertRaises(TimeoutError):
            await client.list_nodes()

    async def test_business_pagination_uses_read_only_frozen_source(self):
        pages = [
            {"summary": {"status": "RUNNING"}, "business": {
                "sources": [{"coordinator_step_id": "c"}], "snapshot_bytes": 100,
                "observations": [{"source_seq": 1}], "next_cursor": "cursor-1",
                "from_start": True, "snapshot_complete": False, "issues": []}},
            {"business": {"sources": [{"coordinator_step_id": "c"}], "snapshot_bytes": 100,
                "observations": [{"source_seq": 2}], "next_cursor": None,
                "from_start": False, "snapshot_complete": True, "issues": []}}]
        socket = Socket([{"request_id": str(i+1), "success": True, "data": page} for i,page in enumerate(pages)])
        client = DaemonClient("unused"); client._ws = socket
        result = await client.business_report("s", "c")
        self.assertEqual(len(result["business"]["observations"]), 2)
        self.assertTrue(result["business"]["from_start"])
        self.assertTrue(result["business"]["snapshot_complete"])
        self.assertEqual(result["summary"]["status"], "RUNNING")
        self.assertTrue(all(m["command"] == "session_report" for m in socket.sent))
        self.assertEqual(socket.sent[1]["params"]["business_cursor"], "cursor-1")

    async def test_business_pagination_rejects_changed_source(self):
        pages = []
        for index in range(2):
            pages.append({"request_id": str(index+1), "success": True, "data": {"business": {
                "sources": [], "snapshot_bytes": 100 + index, "observations": [], "next_cursor": "next"}}})
        client = DaemonClient("unused"); client._ws = Socket(pages)
        with self.assertRaises(ValueError): await client.business_report("s", "c")

    async def test_close_and_disconnected_guard(self):
        client = DaemonClient("unused")
        socket = Socket([])
        client._ws = socket
        await client.close()
        self.assertTrue(socket.closed)
        self.assertIsNone(client._ws)
        await client.close()
        with self.assertRaises(RuntimeError):
            await client.list_nodes()


if __name__ == "__main__":
    unittest.main()
