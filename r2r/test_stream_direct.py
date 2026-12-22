#!/usr/bin/env python3
"""Direct WebSocket test for Stream communication"""
import websocket
import json
import time

def run_task_via_websocket(task_name):
    """Execute task via WebSocket daemon connection"""
    ws_url = "ws://localhost:8080"

    try:
        ws = websocket.create_connection(ws_url, timeout=5)
        print(f"✓ Connected to daemon at {ws_url}")

        # Send run command
        cmd = {
            "command": "run",
            "task_name": task_name,
            "timeout": 60000
        }
        ws.send(json.dumps(cmd))
        print(f"✓ Sent run command for task: {task_name}")

        # Wait for response
        start = time.time()
        while time.time() - start < 65:
            try:
                result = ws.recv()
                print(f"✓ Received: {result}")
                resp = json.loads(result)
                if resp.get("status") in ["completed", "failed", "error"]:
                    ws.close()
                    return resp
            except websocket.WebSocketTimeoutException:
                continue
            except Exception as e:
                print(f"✗ Error receiving: {e}")
                break

        ws.close()
        return {"status": "timeout", "message": "Task execution timeout"}

    except Exception as e:
        print(f"✗ Connection error: {e}")
        return {"status": "error", "message": str(e)}

if __name__ == "__main__":
    print("=" * 60)
    print("Testing Stream Communication via WebSocket")
    print("=" * 60)

    result = run_task_via_websocket("comm_test_5_stream")
    print("\nFinal Result:")
    print(json.dumps(result, indent=2))
