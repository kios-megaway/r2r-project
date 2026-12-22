"""Legacy sensor data types."""

from typing import List, Optional
from dataclasses import dataclass
from r2r.types.base import DataType
from r2r.types import register_type
import base64


@register_type("PointCloud")
@dataclass
class PointCloud(DataType):
    """Three-dimensional points with optional intensity and color information."""
    points: List[List[float]]  # [[x, y, z], [x, y, z], ...]
    timestamp_us: int = 0
    frame_id: str = "lidar"

    # Optional Fields
    intensities: Optional[List[float]] = None  # Strength Value
    colors: Optional[List[List[int]]] = None   # RGB colour [[r,g,b], ...]

    def to_dict(self):
        result = {
            "points": self.points,
            "timestamp_us": self.timestamp_us,
            "frame_id": self.frame_id
        }
        if self.intensities is not None:
            result["intensities"] = self.intensities
        if self.colors is not None:
            result["colors"] = self.colors
        return result

    @classmethod
    def from_dict(cls, data):
        return cls(
            points=data["points"],
            timestamp_us=data.get("timestamp_us", 0),
            frame_id=data.get("frame_id", "lidar"),
            intensities=data.get("intensities"),
            colors=data.get("colors")
        )

    def __len__(self):
        """Return the number of points."""
        return len(self.points)


@register_type("CameraInfo")
@dataclass
class CameraInfo(DataType):
    """Camera calibration, including intrinsics and distortion coefficients."""
    width: int
    height: int

    # 3x3 (fx, 0, cx, 0, fy, cy, 0, 0, 1) Inner Quote Matrix
    K: List[float]  # 9 elements, line priority

    # Degenerative factor [k1, k2, p1, p2, k3]
    D: List[float]

    # Optional projection matrix 3x4
    P: Optional[List[float]] = None

    frame_id: str = "camera"

    def to_dict(self):
        result = {
            "width": self.width,
            "height": self.height,
            "K": self.K,
            "D": self.D,
            "frame_id": self.frame_id
        }
        if self.P is not None:
            result["P"] = self.P
        return result

    @classmethod
    def from_dict(cls, data):
        return cls(
            width=data["width"],
            height=data["height"],
            K=data["K"],
            D=data["D"],
            P=data.get("P"),
            frame_id=data.get("frame_id", "camera")
        )

    @property
    def fx(self) -> float:
        """Focal length along x."""
        return self.K[0]

    @property
    def fy(self) -> float:
        """Focal length along y."""
        return self.K[4]

    @property
    def cx(self) -> float:
        """Principal point x coordinate."""
        return self.K[2]

    @property
    def cy(self) -> float:
        """Principal point y coordinate."""
        return self.K[5]


@register_type("IMU")
@dataclass
class IMU(DataType):
    """Acceleration and angular velocity measurements."""
    # Linear acceleration (m/s→2)
    linear_acceleration: List[float]  # [x, y, z]

    # Angular Speed (rad/s)
    angular_velocity: List[float]  # [x, y, z]

    timestamp_us: int = 0
    frame_id: str = "imu"

    # Optional orientation (four-digit)
    orientation: Optional[List[float]] = None  # [x, y, z, w]

    def to_dict(self):
        result = {
            "linear_acceleration": self.linear_acceleration,
            "angular_velocity": self.angular_velocity,
            "timestamp_us": self.timestamp_us,
            "frame_id": self.frame_id
        }
        if self.orientation is not None:
            result["orientation"] = self.orientation
        return result

    @classmethod
    def from_dict(cls, data):
        return cls(
            linear_acceleration=data["linear_acceleration"],
            angular_velocity=data["angular_velocity"],
            timestamp_us=data.get("timestamp_us", 0),
            frame_id=data.get("frame_id", "imu"),
            orientation=data.get("orientation")
        )


@register_type("LaserScan")
@dataclass
class LaserScan(DataType):
    """A two-dimensional laser scan."""
    ranges: List[float]  # Distance measure (metres)
    angle_min: float     # Start angle (radians)
    angle_max: float     # End angle (radians)
    angle_increment: float  # Angle increment (radians)
    range_min: float     # Minimum effective distance
    range_max: float     # Maximum effective distance
    timestamp_us: int = 0
    frame_id: str = "laser"

    # Optional strength value
    intensities: Optional[List[float]] = None

    def to_dict(self):
        result = {
            "ranges": self.ranges,
            "angle_min": self.angle_min,
            "angle_max": self.angle_max,
            "angle_increment": self.angle_increment,
            "range_min": self.range_min,
            "range_max": self.range_max,
            "timestamp_us": self.timestamp_us,
            "frame_id": self.frame_id
        }
        if self.intensities is not None:
            result["intensities"] = self.intensities
        return result

    @classmethod
    def from_dict(cls, data):
        return cls(
            ranges=data["ranges"],
            angle_min=data["angle_min"],
            angle_max=data["angle_max"],
            angle_increment=data["angle_increment"],
            range_min=data["range_min"],
            range_max=data["range_max"],
            timestamp_us=data.get("timestamp_us", 0),
            frame_id=data.get("frame_id", "laser"),
            intensities=data.get("intensities")
        )


__all__ = [
    'PointCloud',
    'CameraInfo',
    'IMU',
    'LaserScan',
]
