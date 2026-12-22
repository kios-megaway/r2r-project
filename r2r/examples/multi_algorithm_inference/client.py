#!/usr/bin/env python3
"""Application client for the existing R2R task operations API (Python 3.8+)."""
import argparse
import asyncio
import json
import math
import os
import uuid

import websockets


class DaemonError(RuntimeError):
    pass


class InferenceClient:
    """Serial requests over one WebSocket; caller owns the session lifetime."""
    def __init__(self, url="ws://127.0.0.1:31928", token=None, timeout=10):
        self.url, self.token, self.timeout = url, token, timeout
        self.ws = None
        self.seq = 0
        self.lock = asyncio.Lock()

    async def __aenter__(self):
        self.ws = await websockets.connect(
            self.url, subprotocols=["r2r-protocol"], max_size=4 * 1024 * 1024,
        )
        return self

    async def __aexit__(self, *_):
        await self.ws.close()

    async def call(self, command, params):
        async with self.lock:
            self.seq += 1
            request_id = str(self.seq)
            params = dict(params)
            if self.token:
                params["__token"] = self.token
            async def exchange():
                await self.ws.send(json.dumps(
                    {"command": command, "params": params, "request_id": request_id}, allow_nan=False,
                ))
                while True:
                    response = json.loads(await self.ws.recv())
                    if response.get("request_id") != request_id:
                        continue
                    if not response.get("success"):
                        raise DaemonError("%s: %s" % (command, response.get("message")))
                    return response.get("data", {})
            return await asyncio.wait_for(exchange(), self.timeout)

    async def start(self):
        data = await self.call("start_task", {"task_name": "multi_algorithm_inference"})
        return data["session_id"]

    async def wait_ready(self, session_id, timeout=20):
        deadline = asyncio.get_running_loop().time() + timeout
        while True:
            try:
                state = await self.call("goal_status", {"session_id": session_id})
            except DaemonError as exc:
                # start_task returns before the framework ingress socket exists.
                # This exact response guarantees that no request was sent.
                if "goal service unavailable; no request was sent" not in str(exc):
                    raise
                state = {"state": "INITIALIZING"}
            if state.get("ready") and not state.get("busy"):
                return state
            if state.get("state") == "RECOVERY_REQUIRED":
                raise RuntimeError("service requires a new session: " + json.dumps(state))
            if asyncio.get_running_loop().time() >= deadline:
                raise TimeoutError("service not READY: " + json.dumps(state))
            await asyncio.sleep(.1)

    async def submit(self, session_id, request_id, payload):
        reply = await self.call("submit_goal", {
            "session_id": session_id, "request_id": request_id, "payload": payload,
        })
        if not reply.get("accepted"):
            raise RuntimeError("goal rejected: " + json.dumps(reply))
        return reply

    async def wait_result(self, session_id, request_id, timeout=30):
        deadline = asyncio.get_running_loop().time() + timeout
        while True:
            result = await self.call("goal_status", {
                "session_id": session_id, "request_id": request_id,
            })
            if result.get("terminal"):
                if result["status"] != "COMPLETED":
                    raise RuntimeError("inference failed: " + json.dumps(result, ensure_ascii=False))
                # Request COMPLETED has no inference data in the current runtime.
                # Fetch the recorded, correlated operation result instead.
                return await self._operation_result(session_id, request_id, result)
            if asyncio.get_running_loop().time() >= deadline:
                raise TimeoutError("outcome UNKNOWN; query session=%s request=%s; do not create a new ID"
                                   % (session_id, request_id))
            await asyncio.sleep(.1)

    async def _operation_result(self, session_id, request_id, terminal):
        params = {"session_id": session_id, "include_events": False, "include_business": True,
                  "business_coordinator_step_id": "r2r_task_service", "business_limit": 200}
        cursors = set()
        matched = None
        snapshot = None
        while True:
            page = (await self.call("session_report", params))["business"]
            if page.get("issues"):
                raise RuntimeError("operation observations unavailable: " + json.dumps(page["issues"]))
            identity = (page.get("sources"), page.get("snapshot_bytes"))
            if snapshot is not None and identity != snapshot:
                raise RuntimeError("operation snapshot changed")
            snapshot = identity
            for observation in page["observations"]:
                event = observation["payload"]
                if (event.get("request_id") != request_id or event.get("scope") != "operation"
                        or event.get("status") != "OPERATION_COMPLETED"
                        or any(event.get(k) != terminal.get(k) for k in
                               ("operation_id", "service_id", "instance_id"))):
                    continue
                if event.get("conflict"):
                    raise RuntimeError("conflicting operation outcomes")
                if event.get("disposition") == "applied":
                    matched = event
            cursor = page.get("next_cursor")
            if cursor is None:
                break
            if cursor in cursors or len(cursors) >= 200:
                raise RuntimeError("invalid/excessive operation pagination")
            cursors.add(cursor)
            params["business_cursor"] = cursor
        if matched is None:
            raise RuntimeError("request completed, but no correlated inference result was recorded")
        return matched["data"]

    async def stop(self, session_id):
        return await self.call("cancel", {"session_id": session_id})


async def main(args):
    async with InferenceClient(args.websocket, token=os.environ.get("R2R_DAEMON_TOKEN")) as client:
        session_id = args.session_id or await client.start()
        owned = args.session_id is None
        request_id = args.request_id or uuid.uuid4().hex
        print("session_id=%s request_id=%s" % (session_id, request_id), flush=True)
        try:
            await client.wait_ready(session_id, args.ready_timeout)
            payload = {"action": args.action}
            if args.action == "infer":
                payload.update(
                    algorithm_ids=args.algorithms or ["vibration", "temperature", "pressure"],
                    observation={"schema_version": "r2r.features.v1", "features": {
                        "vibration_rms": args.vibration, "temperature_c": args.temperature,
                        "pressure_bar": args.pressure}},
                    metadata={"site_id": args.site, "route_id": args.route, "sample_id": args.sample},
                )
            await client.submit(session_id, request_id, payload)
            result = await client.wait_result(session_id, request_id, args.operation_timeout)
            print(json.dumps(result, ensure_ascii=False, indent=2))
            if not result.get("ok"):
                raise RuntimeError("inference input rejected; see error in the result")
        finally:
            # Demo-owned sessions are stopped; an attached application's session is retained.
            if owned and not args.keep_running:
                await client.stop(session_id)


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--websocket", default="ws://127.0.0.1:31928")
    parser.add_argument("--session-id", help="reuse an existing session; never automatically stop it")
    parser.add_argument("--request-id", help="stable ID to query/retry after an ambiguous reply")
    parser.add_argument("--keep-running", action="store_true", help="keep a newly started service for later requests")
    parser.add_argument("--action", choices=["infer", "list_algorithms"], default="infer")
    parser.add_argument("--algorithms", nargs="+", help="configured algorithm IDs; omitted = the three sample algorithms")
    parser.add_argument("--site", default="P-042")
    parser.add_argument("--route", default="north-loop")
    parser.add_argument("--sample", default="sample-0001")
    def finite_number(text):
        value = float(text)
        if not math.isfinite(value):
            raise argparse.ArgumentTypeError("value must be finite")
        return value
    parser.add_argument("--vibration", type=finite_number, default=4.2)
    parser.add_argument("--temperature", type=finite_number, default=79.0)
    parser.add_argument("--pressure", type=finite_number, default=5.1)
    parser.add_argument("--ready-timeout", type=float, default=20)
    parser.add_argument("--operation-timeout", type=float, default=30)
    return parser.parse_args()


if __name__ == "__main__":
    asyncio.run(main(parse_args()))
