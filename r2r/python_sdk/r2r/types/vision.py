"""Legacy computer vision data types."""

from typing import List, Optional
from dataclasses import dataclass, field
from r2r.types.base import DataType
from r2r.types import register_type
import base64


@dataclass
class BoundingBox2D:
    """A bounding box in image coordinates, with the origin at the top left."""
    x_min: float
    y_min: float
    x_max: float
    y_max: float
    confidence: float
    label: str
    track_id: Optional[int] = None

    def to_dict(self):
        return {
            "x_min": self.x_min,
            "y_min": self.y_min,
            "x_max": self.x_max,
            "y_max": self.y_max,
            "confidence": self.confidence,
            "label": self.label,
            "track_id": self.track_id
        }

    @classmethod
    def from_dict(cls, data):
        return cls(
            x_min=data["x_min"],
            y_min=data["y_min"],
            x_max=data["x_max"],
            y_max=data["y_max"],
            confidence=data["confidence"],
            label=data["label"],
            track_id=data.get("track_id")
        )

    @property
    def width(self) -> float:
        """Bounding box width."""
        return self.x_max - self.x_min

    @property
    def height(self) -> float:
        """Bounding box height."""
        return self.y_max - self.y_min

    @property
    def center(self) -> tuple:
        """Bounding box center as (x, y)."""
        return ((self.x_min + self.x_max) / 2, (self.y_min + self.y_max) / 2)

    @property
    def area(self) -> float:
        """Bounding box area."""
        return self.width * self.height


@register_type("Detections2D")
@dataclass
class Detections2D(DataType):
    """Object detections for one image frame."""
    boxes: List[BoundingBox2D]
    image_id: str
    timestamp_us: int = 0
    image_width: Optional[int] = None
    image_height: Optional[int] = None

    def to_dict(self):
        return {
            "boxes": [box.to_dict() for box in self.boxes],
            "image_id": self.image_id,
            "timestamp_us": self.timestamp_us,
            "image_width": self.image_width,
            "image_height": self.image_height
        }

    @classmethod
    def from_dict(cls, data):
        return cls(
            boxes=[BoundingBox2D.from_dict(b) for b in data["boxes"]],
            image_id=data["image_id"],
            timestamp_us=data.get("timestamp_us", 0),
            image_width=data.get("image_width"),
            image_height=data.get("image_height")
        )

    def __len__(self):
        """Return the number of objects."""
        return len(self.boxes)

    def filter_by_confidence(self, threshold: float) -> 'Detections2D':
        """Filter detections by confidence."""
        filtered_boxes = [box for box in self.boxes if box.confidence >= threshold]
        return Detections2D(
            boxes=filtered_boxes,
            image_id=self.image_id,
            timestamp_us=self.timestamp_us,
            image_width=self.image_width,
            image_height=self.image_height
        )


@dataclass
class Track2D:
    """One tracked object."""
    track_id: int
    bbox: BoundingBox2D
    velocity: Optional[tuple] = None  # (vx, vy)
    age: int = 1  # Number of frames to track

    def to_dict(self):
        return {
            "track_id": self.track_id,
            "bbox": self.bbox.to_dict(),
            "velocity": self.velocity,
            "age": self.age
        }

    @classmethod
    def from_dict(cls, data):
        return cls(
            track_id=data["track_id"],
            bbox=BoundingBox2D.from_dict(data["bbox"]),
            velocity=tuple(data["velocity"]) if data.get("velocity") else None,
            age=data.get("age", 1)
        )


@register_type("Tracks2D")
@dataclass
class Tracks2D(DataType):
    """Tracked objects for one image frame."""
    tracks: List[Track2D]
    image_id: str
    timestamp_us: int = 0

    def to_dict(self):
        return {
            "tracks": [track.to_dict() for track in self.tracks],
            "image_id": self.image_id,
            "timestamp_us": self.timestamp_us
        }

    @classmethod
    def from_dict(cls, data):
        return cls(
            tracks=[Track2D.from_dict(t) for t in data["tracks"]],
            image_id=data["image_id"],
            timestamp_us=data.get("timestamp_us", 0)
        )

    def __len__(self):
        """Return the number of objects."""
        return len(self.tracks)

    def get_track(self, track_id: int) -> Optional[Track2D]:
        """Return the track with the supplied ID."""
        for track in self.tracks:
            if track.track_id == track_id:
                return track
        return None


@register_type("Image")
@dataclass
class Image(DataType):
    """Image data with base64 serialization and multiple pixel encodings."""
    width: int
    height: int
    channels: int
    encoding: str  # "rgb8", "bgr8", "mono8", "jpeg", "png"
    data: bytes  # Original pixel data or coded data
    timestamp_us: int = 0

    def to_dict(self):
        return {
            "width": self.width,
            "height": self.height,
            "channels": self.channels,
            "encoding": self.encoding,
            "data": base64.b64encode(self.data).decode('utf-8'),
            "timestamp_us": self.timestamp_us
        }

    @classmethod
    def from_dict(cls, data):
        return cls(
            width=data["width"],
            height=data["height"],
            channels=data["channels"],
            encoding=data["encoding"],
            data=base64.b64decode(data["data"]),
            timestamp_us=data.get("timestamp_us", 0)
        )

    @property
    def shape(self) -> tuple:
        """Image shape as (height, width, channels)."""
        return (self.height, self.width, self.channels)

    def to_numpy(self):
        """Convert to a NumPy array; requires NumPy."""
        import numpy as np
        if self.encoding in ["jpeg", "png"]:
            import cv2
            arr = np.frombuffer(self.data, dtype=np.uint8)
            img = cv2.imdecode(arr, cv2.IMREAD_COLOR)
            return img
        else:
            # Raw pixel data
            arr = np.frombuffer(self.data, dtype=np.uint8)
            return arr.reshape(self.height, self.width, self.channels)

    @classmethod
    def from_numpy(cls, arr, encoding: str = "bgr8", timestamp_us: int = 0):
        """Construct an image from a NumPy array; requires NumPy."""
        import numpy as np
        height, width = arr.shape[:2]
        channels = arr.shape[2] if len(arr.shape) == 3 else 1

        if encoding in ["jpeg", "png"]:
            import cv2
            _, encoded = cv2.imencode(f'.{encoding}', arr)
            data = encoded.tobytes()
        else:
            data = arr.tobytes()

        return cls(
            width=width,
            height=height,
            channels=channels,
            encoding=encoding,
            data=data,
            timestamp_us=timestamp_us
        )


__all__ = [
    'BoundingBox2D',
    'Detections2D',
    'Track2D',
    'Tracks2D',
    'Image',
]
