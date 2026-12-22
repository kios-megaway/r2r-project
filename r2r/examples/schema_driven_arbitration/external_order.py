"""Submit one button order and query its event-triggered result."""
import argparse
import json
import os
import time
import uuid
from r2r import InteractionClient


def submit_order(client, beverage, *, message_id=None, timeout=20):
    message_id = message_id or uuid.uuid4().hex
    baseline = client.read("order_receipts")
    cursor = baseline["next_cursor"]
    admission = client.write(
        "drink_orders", {"data": beverage},
        type="std_msgs/msg/String", message_id=message_id,
    )
    print("输入接纳回执：", json.dumps(admission, ensure_ascii=False))
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        page = client.read("order_receipts", after=cursor)
        if page.get("truncated"):
            raise RuntimeError("输出缓存发生覆盖，不能根据缺失记录判断业务结果；请查询调用状态。")
        cursor = page["next_cursor"]
        for message in page["messages"]:
            result = message["data"]
            return result
        time.sleep(0.1)
    raise TimeoutError("等待订单回执超时；请查询调用状态，不要换一个 message_id 自动重试。")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("beverage", choices=("water", "coffee"))
    parser.add_argument("--message-id", help="同一次输入重试时复用该编号")
    args = parser.parse_args()
    client = InteractionClient(
        os.environ.get("R2R_AGENT_URL", "http://127.0.0.1:8766/v1/agents/frontdesk"),
        token=os.environ["R2R_APP_TOKEN"],
    )
    result = submit_order(client, args.beverage, message_id=args.message_id)
    print("模拟订单结果：", json.dumps(result, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
