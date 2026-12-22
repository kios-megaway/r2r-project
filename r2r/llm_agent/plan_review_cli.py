"""Generate, inspect and execute task reviews through the daemon WebSocket API."""
import argparse
import asyncio
import json
import os
from pathlib import Path

from agent_loop import AgentLoop, AgentLoopConfig
from daemon_client import DaemonClient


def inspect_bundle(bundle):
    review = bundle["validation"]["review"]
    print("Review:", bundle["review_digest"])
    print("Plan:", review["plan_digest"])
    print("Contracts:", review["contracts_digest"])
    for step in review.get("steps", []):
        print(step.get("path", ""), step.get("step_id", ""),
              step.get("primitive_reference", step.get("service", step.get("kind", ""))))
        for field in ("params", "request", "context", "depends_on", "waits", "data_dependencies",
                      "role", "requirements", "target", "instance_owner", "model_binding", "result_schema"):
            if field in step:
                print(" ", field + ":", json.dumps(step[field], ensure_ascii=False))


async def run(args):
    if args.command == "inspect":
        inspect_bundle(json.loads(Path(args.review).read_text()))
        return 0
    token = Path(args.token_file).read_text().strip() if args.token_file else os.environ.get("R2R_LOCAL_TOKEN")
    async with DaemonClient(args.url, token=token) as daemon:
        if args.command == "draft":
            from openai import OpenAI
            config = AgentLoopConfig(model=args.model, openai_base_url=args.model_url,
                                     openai_api_key=os.environ.get("OPENAI_API_KEY", "not-needed"), review_path=args.output)
            model = OpenAI(base_url=config.openai_base_url, api_key=config.openai_api_key)
            result = await AgentLoop(config, daemon, model).run(args.goal)
            if result.outcome.get("status") != "REVIEW_REQUIRED":
                print(json.dumps(result.outcome, ensure_ascii=False, indent=2))
                return 1
            inspect_bundle(result.outcome["review_bundle"])
            print("Saved:", args.output)
            return 0
        bundle = json.loads(Path(args.review).read_text())
        result = await AgentLoop(AgentLoopConfig(), daemon, None).approve_and_execute(
            bundle, approved_digest=args.approve)
        print(json.dumps(result, ensure_ascii=False, indent=2))
        return 0 if result.get("status") == "COMPLETED" else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--url", default="ws://127.0.0.1:30928")
    parser.add_argument("--token-file", help="Local management token file; alternatively use R2R_LOCAL_TOKEN")
    commands = parser.add_subparsers(dest="command", required=True)
    draft = commands.add_parser("draft", help="Generate a validated draft without dispatching it")
    draft.add_argument("goal")
    draft.add_argument("--model", required=True)
    draft.add_argument("--model-url", default="http://127.0.0.1:8000/v1")
    draft.add_argument("--output", required=True)
    inspect = commands.add_parser("inspect", help="Read the steps and digests from a review bundle")
    inspect.add_argument("review")
    execute = commands.add_parser("execute", help="Execute the reviewed content after explicit approval")
    execute.add_argument("review")
    execute.add_argument("--approve", required=True, help="review_digest copied after human review")
    args = parser.parse_args()
    try:
        return asyncio.run(run(args))
    except (ValueError, OSError, RuntimeError) as error:
        parser.exit(1, str(error) + "\n")


if __name__ == "__main__":
    raise SystemExit(main())
