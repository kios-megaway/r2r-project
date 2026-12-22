"""Asynchronous client for the daemon WebSocket management protocol.

A persistent connection carries request IDs and returns each response data field.
The agent reuses it for catalog queries, validation and session monitoring.
"""
from __future__ import annotations

import asyncio
import itertools
import json
import uuid
import copy
import re
from typing import TYPE_CHECKING, Any, Optional

if TYPE_CHECKING:
    import websockets


class DaemonError(RuntimeError):
    """A daemon response with success=false, preserving its message and data."""

    def __init__(self, message: str, data: Optional[dict] = None):
        super().__init__(message)
        self.data = data or {}


class DaemonClient:
    """A daemon WS connection. Use `async with DaemonClient(url) as c:` to manage the life cycle."""

    def __init__(self, url: str, token: Optional[str] = None, timeout: float = 30.0):
        self._url = url
        self._token = token
        self._timeout = timeout
        self._ws: Optional[websockets.WebSocketClientProtocol] = None
        self._req_id_gen = itertools.count(1)
        self._call_lock = asyncio.Lock()

    async def __aenter__(self) -> "DaemonClient":
        await self.connect()
        return self

    async def __aexit__(self, *exc) -> None:
        await self.close()

    async def connect(self) -> None:
        # Offline planning tests do not require the installation of transtask dependencies; they are loaded only when a genuine connection is made.
        import websockets

        # subprotocol name corresponds to websocket_server.cpp; mismatches do not affect pure JSON text frames
        # Communications (libwebsockets service provider does not compulsorily verify subprotocol), but more standardized over time.
        self._ws = await websockets.connect(self._url, subprotocols=["r2r-protocol"], max_size=4 * 1024 * 1024)

    async def close(self) -> None:
        if self._ws is not None:
            await self._ws.close()
            self._ws = None

    async def network_status(self):
        """Return cached network probe and file throughput measurements."""
        return await self.call("network_status")

    async def resource_snapshot(self, *, session_id="", step_id="", node_uid="", offset=0, limit=256):
        """Read on-demand process resources without enabling task debugging."""
        return await self.call("resource_snapshot", dict(session_id=session_id, step_id=step_id, node_uid=node_uid, offset=offset, limit=limit))

    async def channel_capture(self, action, **params):
        """Bounded capture lifecycle over WS; mutations are never replayed."""
        if action not in {'channels', 'start', 'list', 'status', 'stop', 'read', 'data', 'export', 'download', 'delete'}:
            raise ValueError('unsupported capture action')
        return await self.call('channel_capture', dict(params, action=action))

    async def call(self, command: str, params: Optional[dict] = None) -> dict:
        # One receiver per socket: callers may wait on several goal handles safely.
        async with self._call_lock:
            return await self._call(command, params)

    async def _call(self, command: str, params: Optional[dict] = None) -> dict:
        """Issues a command to return the responding data field. Failed to throw Damon Error (message/data readable)."""
        if self._ws is None:
            raise RuntimeError("未连接，先 await connect() 或用 async with")

        req_id = str(next(self._req_id_gen))
        payload: dict[str, Any] = {"command": command, "params": copy.deepcopy(params) if params is not None else {}}
        if self._token:
            payload["params"]["__token"] = self._token
        payload["request_id"] = req_id

        await self._ws.send(json.dumps(payload))

        # The service may send messages that do not match the request_id (not under the current agreement, but leave a line of defense.
        # Same as cli_ws_client.cpp: only matches the response of request_id, and the rest is discarded).
        deadline = asyncio.get_event_loop().time() + self._timeout
        while True:
            remaining = deadline - asyncio.get_event_loop().time()
            if remaining <= 0:
                raise TimeoutError(f"命令 '{command}' 超时（{self._timeout}s）")
            try:
                raw = await asyncio.wait_for(self._ws.recv(), timeout=remaining)
            except asyncio.TimeoutError as e:
                # Python 3.10's asyncio.TimeoutError does not yet have an alias for the TimeoutError.
                raise TimeoutError(f"命令 '{command}' 超时（{self._timeout}s）") from e
            resp = json.loads(raw)
            if resp.get("request_id") != req_id:
                continue
            if not resp.get("success", False):
                raise DaemonError(resp.get("message", "未知错误"), resp.get("data"))
            return resp.get("data", {})

    # Command required for ---- Planning Level: All 1:1 maps with daemon command, zero new protocol ----

    async def list_primitives(self, warm: bool = False) -> dict:
        return await self.call("list_primitives", {"warm": warm})

    async def capability_catalog(self, **params):
        return await self.call('capability_catalog', params)

    async def session_trace(self, session_id, *, after=0, limit=100, include_data=False, through=None):
        params = dict(session_id=session_id, after=after, limit=limit, include_data=include_data)
        if through is not None:
            params['through'] = through
        return await self.call('session_trace', params)

    async def describe_primitive(self, primitive_id: str) -> dict:
        value = await self.call("describe_primitive", {"primitive_id": primitive_id})
        return {key: item for key, item in value.items() if key != "is_final"}

    async def task_schema(self) -> dict:
        return (await self.call("validate_plan", {"schema_only": True}))["schema"]

    async def validate_plan(self, plan: dict, *, strict: bool = False, review: bool = False) -> dict:
        return await self.call("validate_plan", {"plan": plan, "strict": strict, "review": review})

    async def inject_plan(self, plan: dict, *, expected_review: Optional[dict] = None) -> dict:
        params = {"plan": plan}
        if expected_review is not None:
            params["expected_review"] = expected_review
        return await self.call("inject_plan", params)

    async def list_sessions(self, limit: int = 20) -> dict:
        return await self.call("list_sessions", {"limit": limit})

    async def session_report(self, session_id: str, include_events: bool = True) -> dict:
        return await self.call(
            "session_report", {"session_id": session_id, "include_events": include_events}
        )

    async def business_report(self, session_id: str, coordinator_step_id: str) -> dict:
        """Collect one frozen, bounded source prefix; never dispatch or retry work."""
        params = {"session_id": session_id, "include_events": False,
                  "include_business": True, "business_coordinator_step_id": coordinator_step_id,
                  "business_limit": 200}
        result = await self.call("session_report", params)
        business = result["business"]
        records = list(business["observations"])
        cursors = set()
        total = len(json.dumps(business).encode())
        while business.get("next_cursor") is not None:
            cursor = business["next_cursor"]
            if cursor in cursors or len(cursors) >= 200:
                raise ValueError("invalid or excessive business pagination")
            cursors.add(cursor)
            params["business_cursor"] = cursor
            page = (await self.call("session_report", params))["business"]
            if page.get("sources") != business.get("sources") or page.get("snapshot_bytes") != business.get("snapshot_bytes"):
                raise ValueError("business source changed during pagination")
            total += len(json.dumps(page).encode())
            if total > 40 * 1024 * 1024 or len(records) + len(page["observations"]) > 20000:
                raise ValueError("business snapshot exceeds limits")
            records.extend(page["observations"])
            business = page
        result["business"].update(business)
        result["business"].update(observations=records, from_start=True)
        return result

    async def start_task(self, task_name: Optional[str] = None, *, plan: Optional[dict] = None):
        if (task_name is None) == (plan is None):
            raise ValueError("provide exactly one of task_name or plan")
        context_id = "goal_start_" + uuid.uuid4().hex
        params = {"context_id": context_id}
        params.update({"plan": plan} if plan is not None else {"task_name": task_name})
        try:
            response = await self.call("start_task", params)
        except DaemonError:
            raise
        except Exception as exc:
            raise TaskStartUnknown(context_id) from exc
        return TaskHandle(self, response["session_id"])

    def task(self, session_id: str):
        """Reattach to an existing task without starting another instance."""
        return TaskHandle(self, session_id)

    async def list_nodes(self, group: Optional[str] = None) -> dict:
        params = {"group": group} if group else {}
        return await self.call("list_nodes", params)

    async def cancel(self) -> dict:
        return await self.call("cancel", {})


class TaskStartUnknown(RuntimeError):
    def __init__(self, context_id):
        super().__init__("task start response lost; discover session by context_id, do not start again")
        self.context_id = context_id


class GoalSubmissionUnknown(RuntimeError):
    def __init__(self, request):
        super().__init__("goal admission/outcome unknown; query or explicitly resubmit this SAME request handle")
        self.request = request


class GoalRejected(RuntimeError):
    def __init__(self, response):
        super().__init__("goal rejected: " + response.get("code", "UNKNOWN"))
        self.response = response


def _goal_id(value):
    if not isinstance(value, str) or not re.fullmatch(r'[A-Za-z0-9_-]{1,128}', value):
        raise ValueError("invalid goal/session identifier")
    return value


class TaskHandle:
    def __init__(self, client, session_id):
        self.client = client
        self.session_id = _goal_id(session_id)

    async def status(self):
        return await self.client.call("goal_status", {"session_id": self.session_id})

    async def wait_ready(self, timeout_s=30):
        deadline = asyncio.get_running_loop().time() + timeout_s
        while asyncio.get_running_loop().time() < deadline:
            try:
                state = await self.status()
            except DaemonError as exc:
                if str(exc).startswith("unauthorized"):
                    raise
                await asyncio.sleep(.1)
                continue
            if state.get("state") == "RECOVERY_REQUIRED":
                raise GoalRejected({"code": "RECOVERY_REQUIRED"})
            if state.get("ready") and not state.get("busy"):
                return state
            await asyncio.sleep(.1)
        raise TimeoutError("task not READY; no goal was submitted")

    async def submit_goal(self, payload, request_id=None):
        request = self.goal(payload, request_id)
        await request.submit()
        return request

    def goal(self, payload, request_id=None):
        """Create handle before any network operation; save its ID for reconnection."""
        return GoalRequest(self, "goal_" + uuid.uuid4().hex if request_id is None else request_id, payload)

    async def result(self, request_id):
        return await self.client.call("goal_status", {"session_id": self.session_id,
                                      "request_id": _goal_id(request_id)})


class GoalRequest:
    TERMINAL = {"COMPLETED", "FAILED", "CANCELLED", "UNKNOWN"}

    def __init__(self, task, request_id, payload):
        self.task = task
        self.request_id = _goal_id(request_id)
        raw = json.dumps(payload, ensure_ascii=False, allow_nan=False)
        if len(raw.encode()) > 32768:
            raise ValueError("goal payload exceeds 32 KiB")
        self._payload = json.loads(raw)
        self.admission = None

    async def submit(self):
        try:
            response = await self.task.client.call("submit_goal", {
                "session_id": self.task.session_id, "request_id": self.request_id,
                "payload": self._payload})
        except Exception as exc:
            # Includes IPC failures returned as daemon errors: action may have started.
            raise GoalSubmissionUnknown(self) from exc
        if not response.get("accepted"):
            raise GoalRejected(response)
        self.admission = response
        return self

    async def status(self):
        return await self.task.result(self.request_id)

    async def wait(self, timeout_s=60):
        deadline = asyncio.get_running_loop().time() + timeout_s
        while asyncio.get_running_loop().time() < deadline:
            result = await self.status()
            if result.get("status") in self.TERMINAL:
                return result
            if result.get("status") == "NOT_FOUND":
                raise GoalSubmissionUnknown(self)
            await asyncio.sleep(.1)
        raise TimeoutError("goal observation timed out; no cancellation or resubmission was performed")
