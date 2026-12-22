# Event-Driven Arbitration

[Handbook](../README.md) · [简体中文](../../../developer-guide/tasks/arbitration.md)

An arbitration primitive receives an event and context and returns a v2 decision. The scheduler validates and applies the decision against declared intent entries and current activities.

```python
def arbitrate(self, event, context):
    # dialogue is the task's declared external input source.
    if event.get("source") == "dialogue":
        text = event.get("data", {}).get("text", "")
        if text.strip():
            return {"decision": {"kind": "intent", "intent": "normalize",
                                 "slots": {"text": text}}}
    return {"decision": {"kind": "wait", "reason": "no_change"}}
```

Declare `arbitration_protocol: r2r.arbitration.v2` in the complete primitive spec. Bind the primitive in `arbitrators.main.primitive`; an entry with `arbiter: main` belongs to that arbiter. The intent selects an entry, while slots supplies validated business fields.

## Public input and slot contracts

Public messages and intent slots have separate contracts. `r2r_msgs/msg/Prompt` declares `text`, `image_urls`, and `images`, so normalization may automatically add both empty arrays even when a client submits only text. The installed primitive's public behavior determines which fields it forwards into slots.

If an installed Rule's contract explicitly copies all of `event.data` into slots and the author can edit only the Task, declare all received fields on the entry, then map business parameters according to the service request contract. This fragment uses the quick reference's installed `textlab` primitive. Bind `main` to the selected Rule, which must return the `normalize` intent:

```yaml
graph_version: 2
data_sources:
  dialogue:
    type: r2r_msgs/msg/Prompt
    external: input
    target: arbitrators.main
services:
  normalizer:
    primitive: R2R.Acme.Normalize__acme
steps:
  - step_id: normalize
    arbiter: main
    slots:
      text: {type: string, required: true}
      image_urls: {type: array}
      images: {type: array}
    service: normalizer
    request:
      text: ${context.intent.slots.text}
```

Merge this fragment into a Task that already declares `arbitrators.main`. When input payload `{"text": "  coffee  "}` normalizes to `{"text": "  coffee  ", "images": [], "image_urls": []}`, copied slots satisfy this entry contract. The service receives only `{"text": "  coffee  "}` and should return `text: coffee`. Text is required; both image arrays are accepted without being sent to the text service. If the entry declared only `text`, the forwarded image fields would be rejected as unknown slots rather than silently discarded.

Alternatively, select a rule whose public contract constructs slots from the intent's declared fields. If it returns only `{"text": ...}`, the entry can declare only `slots.text`. Authors who also implement such a primitive should prefer `r2r.Arbitrator`; its v2 method can be:

```python
import r2r
from r2r.arbitration import intent, wait


class TextArbiter(r2r.Arbitrator):
    def arbitrate(self, event, context):
        if event.get("source") == "dialogue":
            text = event.get("data", {}).get("text", "")
            if text.strip():
                return intent("normalize", {"text": text})
        return wait()
```

This method selects only the declared `text` field. The same Prompt should produce `{"decision": {"kind": "intent", "intent": "normalize", "slots": {"text": "  coffee  "}}}`; empty text and lifecycle events return a wait decision. Registration still requires a complete spec with `arbitration_protocol: r2r.arbitration.v2`. Task authors can select an installed implementation with this documented behavior.

For graph version 2 direct service entries, the handler's request schema can supply the intent input contract when explicit slots/request mappings are omitted. Preserve explicit mappings when the task transforms names or sources.

An activity can finish while the arbitration session remains `RUNNING` for later events. Wait for input readiness before submitting, retain the input event ID across retries, and correlate completion with the intended activity. The [complete example](../quick-reference.md#72-external-events-trigger-arbitration-and-a-shared-service) checks an activity result and then cancels the session.

When actions can be interrupted, implement cooperative cancellation and controller stop evidence before resumption/switching. Read [conversation handling](conversational-arbitration.md) for clarification and [interaction endpoints](interaction-endpoint.md) for input admission.

Declare each arbitrator under `arbitrators.<name>` and select it with `arbiter: <name>` on an intent entry. Use an explicit name even when the task has one arbitrator; the validator rejects boolean values for `arbiter`.
