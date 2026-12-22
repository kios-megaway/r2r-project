"""Legacy robot data types."""

from typing import List, Optional
from dataclasses import dataclass
from r2r.types.base import DataType
from r2r.types import register_type


@register_type("JointState")
@dataclass
class JointState(DataType):
    """Joint positions, velocities, and efforts."""
    joint_names: List[str]
    positions: List[float]      # Joint position (rad or m)
    velocities: Optional[List[float]] = None  # Joint speed
    efforts: Optional[List[float]] = None     # / force of joint power.
    timestamp_us: int = 0

    def to_dict(self):
        result = {
            "joint_names": self.joint_names,
            "positions": self.positions,
            "timestamp_us": self.timestamp_us
        }
        if self.velocities is not None:
            result["velocities"] = self.velocities
        if self.efforts is not None:
            result["efforts"] = self.efforts
        return result

    @classmethod
    def from_dict(cls, data):
        return cls(
            joint_names=data["joint_names"],
            positions=data["positions"],
            velocities=data.get("velocities"),
            efforts=data.get("efforts"),
            timestamp_us=data.get("timestamp_us", 0)
        )

    def __len__(self):
        """Return the number of elements."""
        return len(self.joint_names)


@register_type("JointCommand")
@dataclass
class JointCommand(DataType):
    """Joint control commands for a robot."""
    joint_names: List[str]
    positions: Optional[List[float]] = None   # Target position
    velocities: Optional[List[float]] = None  # Target speed
    efforts: Optional[List[float]] = None     # Target force.
    timestamp_us: int = 0

    def to_dict(self):
        result = {
            "joint_names": self.joint_names,
            "timestamp_us": self.timestamp_us
        }
        if self.positions is not None:
            result["positions"] = self.positions
        if self.velocities is not None:
            result["velocities"] = self.velocities
        if self.efforts is not None:
            result["efforts"] = self.efforts
        return result

    @classmethod
    def from_dict(cls, data):
        return cls(
            joint_names=data["joint_names"],
            positions=data.get("positions"),
            velocities=data.get("velocities"),
            efforts=data.get("efforts"),
            timestamp_us=data.get("timestamp_us", 0)
        )


@register_type("Pose")
@dataclass
class Pose(DataType):
    """Position and quaternion orientation."""
    position: List[float]  # [x, y, z]
    orientation: List[float]  # Four dollars [x, y, z, w]
    frame_id: str = "world"
    timestamp_us: int = 0

    def to_dict(self):
        return {
            "position": self.position,
            "orientation": self.orientation,
            "frame_id": self.frame_id,
            "timestamp_us": self.timestamp_us
        }

    @classmethod
    def from_dict(cls, data):
        return cls(
            position=data["position"],
            orientation=data["orientation"],
            frame_id=data.get("frame_id", "world"),
            timestamp_us=data.get("timestamp_us", 0)
        )

    @property
    def x(self) -> float:
        return self.position[0]

    @property
    def y(self) -> float:
        return self.position[1]

    @property
    def z(self) -> float:
        return self.position[2]


@register_type("Twist")
@dataclass
class Twist(DataType):
    """Linear and angular velocity."""
    linear: List[float]  # [vx, vy, vz] m/s
    angular: List[float]  # [wx, wy, wz] rad/s
    frame_id: str = "base_link"
    timestamp_us: int = 0

    def to_dict(self):
        return {
            "linear": self.linear,
            "angular": self.angular,
            "frame_id": self.frame_id,
            "timestamp_us": self.timestamp_us
        }

    @classmethod
    def from_dict(cls, data):
        return cls(
            linear=data["linear"],
            angular=data["angular"],
            frame_id=data.get("frame_id", "base_link"),
            timestamp_us=data.get("timestamp_us", 0)
        )


@register_type("Path")
@dataclass
class Path(DataType):
    """A sequence of poses."""
    poses: List[Pose]
    frame_id: str = "world"
    timestamp_us: int = 0

    def to_dict(self):
        return {
            "poses": [pose.to_dict() for pose in self.poses],
            "frame_id": self.frame_id,
            "timestamp_us": self.timestamp_us
        }

    @classmethod
    def from_dict(cls, data):
        return cls(
            poses=[Pose.from_dict(p) for p in data["poses"]],
            frame_id=data.get("frame_id", "world"),
            timestamp_us=data.get("timestamp_us", 0)
        )

    def __len__(self):
        """Return the number of elements."""
        return len(self.poses)


__all__ = [
    'JointState',
    'JointCommand',
    'Pose',
    'Twist',
    'Path',
]
