# ROS 2 Integration

[Handbook](../README.md) · [简体中文](../../../developer-guide/data-communication/ros2-bridge.md)

The ROS 2 bridge connects supported ROS message/service interfaces with R2R data ports. Use compatible registered message definitions and match the bridge build to the target ROS distribution, Python ABI, and runtime architecture.

Describe topic/service direction, message type, namespace, units, coordinate frame, and timestamp convention before wiring the task. Start with one producer/consumer pair, verify serialization and observed data, then add fan-out or cross-node placement.

Bridge setup and deployment options are supplied in the packaged `bridge/`, `ros2/`, and message materials. Their source README files provide the exact supported build procedure. Test discovery, reconnects, cancellation, and cleanup in the actual ROS environment.

Continue with [port types](port-types.md), [task bindings](task-configuration.md), and [target acceptance](../deployment.md).
