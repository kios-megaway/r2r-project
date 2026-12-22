# External Interaction Endpoints

[Handbook](../README.md) · [简体中文](../../../developer-guide/tasks/interaction-endpoint.md)

Declare task inputs and outputs to expose a business interface to external applications. Start a session, wait for the declared input endpoint to become ready, then submit a source-tagged event.

The input receipt confirms admission. The resulting business activity has its own lifecycle and result. In the textlab example, the `dialogue` event selects `normalize`; `ACTIVITY_COMPLETED` carries `results.run.text`. The session then continues waiting for input.

Use stable business `event_id` values when retrying one input. Store session identity and event cursors for reconnects. Validate that the receiving source and request contract match the task's declaration. Inspect activity metadata when locating results because activity IDs are generated at runtime.

The [SDK event script](../quick-reference.md#72-external-events-trigger-arbitration-and-a-shared-service) demonstrates readiness, input submission, cursor-based events, result assertions, and explicit cancellation. [Application interfaces](../api/README.md) explains the local SDK and WebSocket transports.
