""".. deprecated:: 0.6.0
   Current port types use ROS-style .msg definitions from r2r.msg. This module
   supports legacy primitives; new code can import sensor_msgs from r2r.msg."""
import time
from typing import Dict, Any, List, Optional
from dataclasses import dataclass, asdict, field

# ============================================================================
# Basic category
# ============================================================================

class DataFormat:
    """Base class for legacy data formats."""

    def to_dict(self) -> Dict[str, Any]:
        """Serialize as a dictionary and add a timestamp."""
        result = self._to_dict_impl()
        # Automatically add timestamp_us (if not)
        if 'timestamp_us' not in result or result['timestamp_us'] is None:
            result['timestamp_us'] = int(time.time() * 1e6)
        return result

    def _to_dict_impl(self) -> Dict[str, Any]:
        """Implement format-specific dictionary conversion in subclasses."""
        return asdict(self)

    def _get_format_name(self) -> str:
        """Return the snake_case format name."""
        name = self.__class__.__name__
        # CamelCase -> snake_case
        result = []
        for i, c in enumerate(name):
            if c.isupper() and i > 0:
                result.append('_')
            result.append(c.lower())
        return ''.join(result)

    @classmethod
    def from_dict(cls, data: Dict[str, Any]):
        """Construct an instance from a dictionary."""
        # Remove type field
        data = data.copy()
        data.pop('type', None)
        return cls(**data)

# ============================================================================
# Sensor Data Format
# ============================================================================

@dataclass
class GPS(DataFormat):
    """GPS position data."""
    latitude: float
    longitude: float
    altitude: Optional[float] = None
    accuracy: Optional[float] = None
    timestamp_us: Optional[int] = None
    satellite_count: Optional[int] = None

@dataclass
class IMU(DataFormat):
    """Inertial measurement data."""
    @dataclass
    class Vector3:
        x: float
        y: float
        z: float

    accel: Vector3
    gyro: Vector3
    magnetometer: Optional[Vector3] = None
    timestamp_us: Optional[int] = None
    imu_id: Optional[str] = None

    def _to_dict_impl(self) -> Dict[str, Any]:
        result = {
            'accel': asdict(self.accel),
            'gyro': asdict(self.gyro),
            'timestamp_us': self.timestamp_us
        }
        if self.magnetometer:
            result['magnetometer'] = asdict(self.magnetometer)
        if self.imu_id:
            result['imu_id'] = self.imu_id
        return result

@dataclass
class Image(DataFormat):
    """Image data."""
    data: bytes
    width: int
    height: int
    format: str = "jpeg"
    timestamp_us: Optional[int] = None
    camera_id: Optional[str] = None

    def _to_dict_impl(self) -> Dict[str, Any]:
        # data is bytes. Can't be serialized directly to JSON.
        # Keep it as it is. The actual transtask is handled by Worker.
        result = {
            'data': self.data,
            'width': self.width,
            'height': self.height,
            'format': self.format,
            'timestamp_us': self.timestamp_us
        }
        if self.camera_id:
            result['camera_id'] = self.camera_id
        return result

# ============================================================================
# Perception Results Format
# ============================================================================

@dataclass
class BoundingBox2D:
    """A two-dimensional bounding box."""
    x_min: float
    y_min: float
    x_max: float
    y_max: float
    label: str
    confidence: float
    track_id: Optional[int] = None

@dataclass
class Detections2D(DataFormat):
    """Two-dimensional object detections."""
    boxes: List[BoundingBox2D]
    image_id: Optional[str] = None
    timestamp_us: Optional[int] = None
    model_name: Optional[str] = None

    def _to_dict_impl(self) -> Dict[str, Any]:
        result = {
            'boxes': [asdict(box) for box in self.boxes],
            'timestamp_us': self.timestamp_us
        }
        if self.image_id:
            result['image_id'] = self.image_id
        if self.model_name:
            result['model_name'] = self.model_name
        return result

@dataclass
class Position3D:
    """A three-dimensional position."""
    x: float
    y: float
    z: float

@dataclass
class Size3D:
    """Three-dimensional dimensions."""
    length: float
    width: float
    height: float

@dataclass
class BoundingBox3D:
    """A three-dimensional bounding box."""
    center: Position3D
    size: Size3D
    rotation_yaw: float
    label: str
    confidence: float
    track_id: Optional[int] = None

@dataclass
class Detections3D(DataFormat):
    """Three-dimensional object detections."""
    boxes: List[BoundingBox3D]
    coordinate_frame: str = "world"
    timestamp_us: Optional[int] = None

    def _to_dict_impl(self) -> Dict[str, Any]:
        return {
            'boxes': [
                {
                    'center': asdict(box.center),
                    'size': asdict(box.size),
                    'rotation_yaw': box.rotation_yaw,
                    'label': box.label,
                    'confidence': box.confidence,
                    'track_id': box.track_id
                }
                for box in self.boxes
            ],
            'coordinate_frame': self.coordinate_frame,
            'timestamp_us': self.timestamp_us
        }

# ============================================================================
# Robot State Format
# ============================================================================

@dataclass
class JointState(DataFormat):
    """Joint position, velocity, and effort."""
    joint_names: List[str]
    positions: List[float]
    velocities: Optional[List[float]] = None
    efforts: Optional[List[float]] = None
    timestamp_us: Optional[int] = None
    robot_id: Optional[str] = None

@dataclass
class JointCommand(DataFormat):
    """Joint control command."""
    joint_names: List[str]
    target_positions: Optional[List[float]] = None
    target_velocities: Optional[List[float]] = None
    target_efforts: Optional[List[float]] = None
    mode: str = "position"
    timestamp_us: Optional[int] = None
    command_id: Optional[str] = None

@dataclass
class GripperState(DataFormat):
    """Gripper state."""
    position: float  # 0-1
    force: Optional[float] = None
    is_grasping: Optional[bool] = None
    timestamp_us: Optional[int] = None
    gripper_id: Optional[str] = None

@dataclass
class GripperCommand(DataFormat):
    """Gripper control command."""
    target_position: float  # 0-1
    max_force: Optional[float] = None
    speed: float = 0.5
    timestamp_us: Optional[int] = None
    command_id: Optional[str] = None

@dataclass
class Orientation:
    """Orientation expressed as Euler angles or a quaternion."""
    # Cape Ori.
    roll: Optional[float] = None
    pitch: Optional[float] = None
    yaw: Optional[float] = None
    # Four dollars
    w: Optional[float] = None
    x: Optional[float] = None
    y: Optional[float] = None
    z: Optional[float] = None

@dataclass
class EndEffectorPose(DataFormat):
    """End-effector position and orientation."""
    position: Position3D
    orientation: Orientation
    coordinate_frame: str = "world"
    timestamp_us: Optional[int] = None
    robot_id: Optional[str] = None

    def _to_dict_impl(self) -> Dict[str, Any]:
        result = {
            'position': asdict(self.position),
            'orientation': asdict(self.orientation),
            'coordinate_frame': self.coordinate_frame,
            'timestamp_us': self.timestamp_us
        }
        if self.robot_id:
            result['robot_id'] = self.robot_id
        return result

@dataclass
class Waypoint:
    """One waypoint in a trajectory."""
    time_ms: int
    position: Position3D
    velocity: Optional[Position3D] = None

@dataclass
class Trajectory(DataFormat):
    """A motion trajectory."""
    waypoints: List[Waypoint]
    total_duration_ms: int
    trajectory_id: Optional[str] = None

    def _to_dict_impl(self) -> Dict[str, Any]:
        return {
            'waypoints': [
                {
                    'time_ms': wp.time_ms,
                    'position': asdict(wp.position),
                    'velocity': asdict(wp.velocity) if wp.velocity else None
                }
                for wp in self.waypoints
            ],
            'total_duration_ms': self.total_duration_ms,
            'trajectory_id': self.trajectory_id
        }

@dataclass
class VelocityCommand(DataFormat):
    """Velocity control command."""
    linear: Position3D
    angular: Position3D
    timestamp_us: Optional[int] = None

    def _to_dict_impl(self) -> Dict[str, Any]:
        return {
            'linear': asdict(self.linear),
            'angular': asdict(self.angular),
            'timestamp_us': self.timestamp_us
        }

# ============================================================================
# Navigation Format
# ============================================================================

@dataclass
class Position2D:
    """A two-dimensional position."""
    x: float
    y: float

@dataclass
class Pose2D:
    """A two-dimensional pose."""
    x: float
    y: float
    theta: float

@dataclass
class NavGoal(DataFormat):
    """Navigation goal."""
    target: Pose2D
    tolerance: float = 0.1
    goal_id: str = ""
    timestamp_us: Optional[int] = None

    def _to_dict_impl(self) -> Dict[str, Any]:
        return {
            'target': asdict(self.target),
            'tolerance': self.tolerance,
            'goal_id': self.goal_id,
            'timestamp_us': self.timestamp_us
        }

@dataclass
class Path(DataFormat):
    """Navigation path."""
    poses: List[Pose2D]
    path_id: Optional[str] = None
    coordinate_frame: str = "world"
    timestamp_us: Optional[int] = None

    def _to_dict_impl(self) -> Dict[str, Any]:
        return {
            'poses': [asdict(pose) for pose in self.poses],
            'path_id': self.path_id,
            'coordinate_frame': self.coordinate_frame,
            'timestamp_us': self.timestamp_us
        }

@dataclass
class Obstacle(DataFormat):
    """Obstacle description."""
    obstacle_id: str
    position: Position2D
    size: Size3D
    velocity: Optional[Position2D] = None
    timestamp_us: Optional[int] = None

    def _to_dict_impl(self) -> Dict[str, Any]:
        result = {
            'obstacle_id': self.obstacle_id,
            'position': asdict(self.position),
            'size': asdict(self.size),
            'timestamp_us': self.timestamp_us
        }
        if self.velocity:
            result['velocity'] = asdict(self.velocity)
        return result

# ============================================================================
# Tasks and collaboration formats
# ============================================================================

@dataclass
class Task(DataFormat):
    """Task description."""
    task_id: str
    description: str
    priority: int = 5
    required_capabilities: Optional[List[str]] = None
    preconditions: Optional[List[str]] = None
    postconditions: Optional[List[str]] = None

@dataclass
class TaskStatus(DataFormat):
    """Task status."""
    task_id: str
    status: str  # pending/running/succeeded/failed/cancelled
    progress: Optional[float] = None
    current_step: Optional[str] = None
    error_message: Optional[str] = None
    timestamp_us: Optional[int] = None
    executor_id: Optional[str] = None

@dataclass
class TaskResult(DataFormat):
    """Task result."""
    task_id: str
    success: bool
    result_data: Optional[Dict[str, Any]] = None
    execution_time_ms: Optional[float] = None
    error_message: Optional[str] = None
    timestamp_us: Optional[int] = None

@dataclass
class CollaborationRequest(DataFormat):
    """Collaboration request."""
    request_id: str
    requester_id: str
    requested_capability: str
    task_description: str
    timeout_ms: int = 30000
    timestamp_us: Optional[int] = None

@dataclass
class CollaborationResponse(DataFormat):
    """Collaboration response."""
    request_id: str
    responder_id: str
    accepted: bool
    estimated_completion_time_ms: Optional[int] = None
    rejection_reason: Optional[str] = None
    timestamp_us: Optional[int] = None

# ============================================================================
# Position Format
# ============================================================================

@dataclass
class Twist:
    """Linear and angular velocity."""
    linear: Position3D
    angular: Position3D

@dataclass
class Pose3D:
    """A three-dimensional pose."""
    position: Position3D
    orientation: Orientation

@dataclass
class Odometry(DataFormat):
    """Odometry data."""
    pose: Pose3D
    twist: Twist
    coordinate_frame: str = "odom"
    timestamp_us: Optional[int] = None

    def _to_dict_impl(self) -> Dict[str, Any]:
        return {
            'pose': {
                'position': asdict(self.pose.position),
                'orientation': asdict(self.pose.orientation)
            },
            'twist': {
                'linear': asdict(self.twist.linear),
                'angular': asdict(self.twist.angular)
            },
            'coordinate_frame': self.coordinate_frame,
            'timestamp_us': self.timestamp_us
        }

@dataclass
class PoseEstimate(DataFormat):
    """Estimated pose."""
    position: Position3D
    orientation: Orientation
    covariance: Optional[List[float]] = None  # 6x6 Matrix Extension
    coordinate_frame: str = "map"
    timestamp_us: Optional[int] = None

    def _to_dict_impl(self) -> Dict[str, Any]:
        result = {
            'position': asdict(self.position),
            'orientation': asdict(self.orientation),
            'coordinate_frame': self.coordinate_frame,
            'timestamp_us': self.timestamp_us
        }
        if self.covariance:
            result['covariance'] = self.covariance
        return result

# ============================================================================
# Object & Capture Format
# ============================================================================

@dataclass
class ObjectState(DataFormat):
    """Object state."""
    object_id: str
    label: str
    pose: Pose3D
    is_grasped: bool = False
    timestamp_us: Optional[int] = None

    def _to_dict_impl(self) -> Dict[str, Any]:
        return {
            'object_id': self.object_id,
            'label': self.label,
            'pose': {
                'position': asdict(self.pose.position),
                'orientation': asdict(self.pose.orientation)
            },
            'is_grasped': self.is_grasped,
            'timestamp_us': self.timestamp_us
        }

@dataclass
class GraspPose(DataFormat):
    """Grasp pose."""
    grasp_id: str
    object_id: str
    pose: Pose3D
    gripper_width: Optional[float] = None
    quality_score: Optional[float] = None
    timestamp_us: Optional[int] = None

    def _to_dict_impl(self) -> Dict[str, Any]:
        result = {
            'grasp_id': self.grasp_id,
            'object_id': self.object_id,
            'pose': {
                'position': asdict(self.pose.position),
                'orientation': asdict(self.pose.orientation)
            },
            'timestamp_us': self.timestamp_us
        }
        if self.gripper_width is not None:
            result['gripper_width'] = self.gripper_width
        if self.quality_score is not None:
            result['quality_score'] = self.quality_score
        return result

# ============================================================================
# Diagnostic format
# ============================================================================

@dataclass
class ErrorReport(DataFormat):
    """Error report."""
    error_id: str
    severity: str  # critical/error/warning/info
    component: str
    message: str
    stack_trace: Optional[str] = None
    context: Optional[Dict[str, Any]] = None
    timestamp_us: Optional[int] = None

@dataclass
class Warning(DataFormat):
    """Warning details."""
    warning_id: str
    component: str
    message: str
    suggested_action: Optional[str] = None
    timestamp_us: Optional[int] = None

@dataclass
class PerformanceMetrics(DataFormat):
    """Performance measurements."""
    component: str
    cpu_usage: Optional[float] = None
    memory_usage_mb: Optional[float] = None
    latency_ms: Optional[float] = None
    throughput: Optional[float] = None
    custom_metrics: Optional[Dict[str, Any]] = None
    timestamp_us: Optional[int] = None

# ============================================================================
# Reference Type
# ============================================================================

@dataclass
class FileRef(DataFormat):
    """File reference."""
    path: str
    format: Optional[str] = None
    size_bytes: Optional[int] = None
    checksum: Optional[str] = None

@dataclass
class TopicRef(DataFormat):
    """Topic reference."""
    topic: str
    data_type: str

@dataclass
class SHMRef(DataFormat):
    """Shared memory reference."""
    shm_key: str
    data_type: str
    size_bytes: int
    owner_node: Optional[str] = None
