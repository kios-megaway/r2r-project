"""Send plain text; the runtime owns dialogue and execution state."""
import json
import os
from r2r import InteractionClient


def main():
    client = InteractionClient(
        os.environ.get("R2R_AGENT_URL", "http://127.0.0.1:8766/v1/agents/frontdesk"),
        token=os.environ["R2R_APP_TOKEN"],
    )
    print("输入文字；/status 查询状态；/outputs 查看输出；/quit 退出。")
    while True:
        try:
            text = input("> ").strip()
        except (EOFError, KeyboardInterrupt):
            break
        if text == "/quit":
            break
        if text == "/status":
            result = client.status()
        elif text == "/outputs":
            result = client.read("reply")
        elif text:
            result = client.write("dialogue", {"text": text}, type="r2r_msgs/msg/Prompt")
        else:
            continue
        print(json.dumps(result, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
