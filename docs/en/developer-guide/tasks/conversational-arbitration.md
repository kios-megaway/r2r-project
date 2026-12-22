# Conversational Arbitration

[Handbook](../README.md) · [简体中文](../../../developer-guide/tasks/conversational-arbitration.md)

A conversational session coordinates dialogue input, clarification, intent selection, and business activity results. Keep the conversation state separate from a single task-start acknowledgement or one activity's completion.

Use `SessionClient.conversation_status()` and `conversation_snapshot()` for current state, `conversation_events()` for incremental changes, and `conversation_reply()` with a stable `event_id` to submit a reply. If a reply answers a clarification, retain its `clarification_id` so it reaches the intended pending interaction.

Conversation reset and output receipt operations carry explicit identities/revisions. Persist these in the application so a reconnect can resume observation without guessing which input or output was accepted. Read current state before a revision-sensitive mutation.

Use [arbitration](arbitration.md) for scheduling decisions, [interaction endpoints](interaction-endpoint.md) for event admission, and [SDK interfaces](../api/README.md) for connection/error handling. The [external-event example](../quick-reference.md#72-external-events-trigger-arbitration-and-a-shared-service) provides a minimal runnable path.

Declare each arbitrator under `arbitrators.<name>` and select it with `arbiter: <name>` on an intent entry. Use an explicit name even when the task has one arbitrator; the validator rejects boolean values for `arbiter`.

For new tasks, bind the built-in `R2R.Core.ConversationalArbiter@0.1.0` under a named arbitrator and put model configuration in its `params.model`. For example, the following fragments declare a public Prompt input and an explicit beverage entry; the same Task must also declare `arbitrators.reception` and the `robot` service:

```yaml
graph_version: 2
data_sources:
  visitor_speech:
    type: r2r_msgs/msg/Prompt
    external: input
    target: arbitrators.reception
steps:
  - step_id: drink
    arbiter: reception
    slots:
      beverage: {type: string, enum: [water, coffee], required: true}
    service: robot
    request:
      beverage: ${context.intent.slots.beverage}
```

Input payload `{"text": "我想喝咖啡"}` may normalize with default `image_urls: []` and `images: []`. This entry requires only the `beverage` slot: the model should extract `{"beverage": "coffee"}`, and the service receives `{"beverage": "coffee"}`. Missing beverage information should produce clarification before an intent is submitted.

If a third-party Rule's public contract copies all of `event.data` into slots, a Task-only author must declare its actual output fields and map the service request accordingly. Use the [complete text forwarding contract](arbitration.md#public-input-and-slot-contracts), or select an installed implementation whose public contract extracts beverages.

For custom Python arbitrators, prefer `r2r.Arbitrator` and register a complete spec with `arbitration_protocol: r2r.arbitration.v2`. This example matches `visitor_speech` and the declared `beverage` slot; it recognizes two fixed texts. Use the model arbitrator for broader language understanding:

```python
import r2r
from r2r.arbitration import clarify, intent, wait


class DrinkArbiter(r2r.Arbitrator):
    def arbitrate(self, event, context):
        if event.get("source") != "visitor_speech":
            return wait()
        text = event.get("data", {}).get("text", "").strip()
        beverage = {"喝水": "water", "咖啡": "coffee"}.get(text)
        if beverage is None:
            return clarify("drink", {}, "喝水还是咖啡？",
                           ["beverage"], [event["event_id"]])
        return intent("drink", {"beverage": beverage})
```

`{"text": "咖啡"}` should produce `{"beverage": "coffee"}` slots; `{"text": "来点喝的"}` should ask a question. Image defaults remain in the input message. For direct service entries in graph version 2, omitting both `slots` and `request` derives the intent contract and request binding from an object `request_schema`; retain explicit mappings when fields need renaming, constants, or transformation.
