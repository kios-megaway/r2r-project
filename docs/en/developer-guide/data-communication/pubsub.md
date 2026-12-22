# Publish/Subscribe and Shared Input

[Handbook](../README.md) · [简体中文](../../../developer-guide/data-communication/pubsub.md)

Use shared input when several activities need observations from the same producer. Define whether consumers receive events, the latest snapshot, or another supported consumption policy. This is an application data-lifetime decision, separate from reusing a service owner.

Fan-out changes transport and backpressure behavior. Check whether consumers independently track progress, how dropped/late messages are treated, and how a consumer that starts later obtains a valid observation. Keep event IDs and timestamps where business correlation requires them.

Declare data sources and bindings in the task and inspect the running topology. See [task data configuration](task-configuration.md), [transport selection](transport-layers.md), and [arbitration](../tasks/arbitration.md) for event-driven consumers.
