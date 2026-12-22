"""Type system module testing"""

import unittest
import sys
import os

# Add SDK Path
sdk_path = os.path.join(os.path.dirname(__file__), '../python_sdk')
if os.path.exists(sdk_path):
    sys.path.insert(0, sdk_path)
else:
    # Alternative Path
    sdk_path = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', 'python_sdk'))
    if os.path.exists(sdk_path):
        sys.path.insert(0, sdk_path)

from r2r.types import (
    TYPE_REGISTRY,
    BoundingBox2D,
    Detections2D,
    Tracks2D,
    Track2D,
    Image,
    PointCloud,
    CameraInfo,
    IMU,
    JointState,
    Pose,
    Twist,
    JSON,
    String,
)


class TestTypeRegistry(unittest.TestCase):
    """Type of test registration form"""

    def test_types_registered(self):
        """Verify that all types are registered"""
        expected_types = [
            "Detections2D",
            "Tracks2D",
            "Image",
            "PointCloud",
            "CameraInfo",
            "IMU",
            "JointState",
            "Pose",
            "Twist",
            "JSON",
            "String",
        ]
        for type_name in expected_types:
            self.assertIn(type_name, TYPE_REGISTRY, f"Type {type_name} not registered")


class TestBoundingBox2D(unittest.TestCase):
    """Test the 2D boundary frame"""

    def setUp(self):
        self.bbox = BoundingBox2D(
            x_min=10.0,
            y_min=20.0,
            x_max=50.0,
            y_max=80.0,
            confidence=0.95,
            label="person",
            track_id=42
        )

    def test_properties(self):
        """Test Properties Calculation"""
        self.assertEqual(self.bbox.width, 40.0)
        self.assertEqual(self.bbox.height, 60.0)
        self.assertEqual(self.bbox.center, (30.0, 50.0))
        self.assertEqual(self.bbox.area, 2400.0)

    def test_serialization(self):
        """Test Sequencing"""
        data = self.bbox.to_dict()
        self.assertEqual(data["x_min"], 10.0)
        self.assertEqual(data["label"], "person")
        self.assertEqual(data["track_id"], 42)

    def test_deserialization(self):
        """Test inverse sequence"""
        data = self.bbox.to_dict()
        bbox2 = BoundingBox2D.from_dict(data)
        self.assertEqual(bbox2, self.bbox)


class TestDetections2D(unittest.TestCase):
    """Test 2D test results."""

    def setUp(self):
        self.boxes = [
            BoundingBox2D(10, 20, 50, 80, 0.95, "person"),
            BoundingBox2D(100, 50, 150, 120, 0.85, "car"),
            BoundingBox2D(200, 30, 250, 90, 0.75, "dog"),
        ]
        self.detections = Detections2D(
            boxes=self.boxes,
            image_id="frame_001",
            timestamp_us=1234567890,
            image_width=640,
            image_height=480
        )

    def test_length(self):
        """Test Length"""
        self.assertEqual(len(self.detections), 3)

    def test_filter_by_confidence(self):
        """Test confidence filter"""
        filtered = self.detections.filter_by_confidence(0.8)
        self.assertEqual(len(filtered), 2)
        self.assertEqual(filtered.boxes[0].label, "person")
        self.assertEqual(filtered.boxes[1].label, "car")

    def test_serialization(self):
        """Test Serialization and Inverse Sequenceization"""
        data = self.detections.to_dict()

        # Authentication Structure
        self.assertEqual(len(data["boxes"]), 3)
        self.assertEqual(data["image_id"], "frame_001")
        self.assertEqual(data["timestamp_us"], 1234567890)

        # Inverse Serialization
        detections2 = Detections2D.from_dict(data)
        self.assertEqual(len(detections2), 3)
        self.assertEqual(detections2.image_id, "frame_001")
        self.assertEqual(detections2.boxes[0].label, "person")


class TestTracks2D(unittest.TestCase):
    """Test 2D tracking results."""

    def setUp(self):
        tracks = [
            Track2D(
                track_id=1,
                bbox=BoundingBox2D(10, 20, 50, 80, 0.95, "person"),
                velocity=(2.5, 1.0),
                age=10
            ),
            Track2D(
                track_id=2,
                bbox=BoundingBox2D(100, 50, 150, 120, 0.85, "car"),
                velocity=(5.0, 0.0),
                age=5
            ),
        ]
        self.tracks = Tracks2D(
            tracks=tracks,
            image_id="frame_001",
            timestamp_us=1234567890
        )

    def test_length(self):
        """Test Length"""
        self.assertEqual(len(self.tracks), 2)

    def test_get_track(self):
        """Test to access track on ID"""
        track = self.tracks.get_track(1)
        self.assertIsNotNone(track)
        self.assertEqual(track.bbox.label, "person")
        self.assertEqual(track.age, 10)

        # Nonexistent ID
        track = self.tracks.get_track(999)
        self.assertIsNone(track)

    def test_serialization(self):
        """Test Serialization and Inverse Sequenceization"""
        data = self.tracks.to_dict()
        tracks2 = Tracks2D.from_dict(data)

        self.assertEqual(len(tracks2), 2)
        self.assertEqual(tracks2.tracks[0].track_id, 1)
        self.assertEqual(tracks2.tracks[0].velocity, (2.5, 1.0))


class TestImage(unittest.TestCase):
    """Test Image Data"""

    def test_serialization(self):
        """Test Serialization and Inverse Sequenceization"""
        # Create Simple Images
        data = b'\x00\x01\x02\x03' * 100
        img = Image(
            width=10,
            height=10,
            channels=3,
            encoding="rgb8",
            data=data,
            timestamp_us=1234567890
        )

        # Serialized
        img_dict = img.to_dict()
        self.assertEqual(img_dict["width"], 10)
        self.assertEqual(img_dict["encoding"], "rgb8")
        self.assertIn("data", img_dict)

        # Inverse Serialization
        img2 = Image.from_dict(img_dict)
        self.assertEqual(img2.width, 10)
        self.assertEqual(img2.height, 10)
        self.assertEqual(img2.channels, 3)
        self.assertEqual(img2.data, data)

    def test_shape_property(self):
        """Test shape Properties"""
        img = Image(
            width=640,
            height=480,
            channels=3,
            encoding="rgb8",
            data=b''
        )
        self.assertEqual(img.shape, (480, 640, 3))


class TestPointCloud(unittest.TestCase):
    """Test point cloud data"""

    def test_basic(self):
        """Test Basic Functions"""
        points = [[1.0, 2.0, 3.0], [4.0, 5.0, 6.0], [7.0, 8.0, 9.0]]
        intensities = [100.0, 150.0, 200.0]

        pc = PointCloud(
            points=points,
            intensities=intensities,
            timestamp_us=1234567890,
            frame_id="lidar"
        )

        self.assertEqual(len(pc), 3)
        self.assertEqual(pc.points[0], [1.0, 2.0, 3.0])

    def test_serialization(self):
        """Test Sequencing"""
        points = [[1.0, 2.0, 3.0], [4.0, 5.0, 6.0]]
        pc = PointCloud(points=points)

        data = pc.to_dict()
        pc2 = PointCloud.from_dict(data)

        self.assertEqual(len(pc2), 2)
        self.assertEqual(pc2.points[1], [4.0, 5.0, 6.0])


class TestCameraInfo(unittest.TestCase):
    """Test camera tagging information"""

    def test_properties(self):
        """Test Properties"""
        K = [
            525.0, 0.0, 320.0,
            0.0, 525.0, 240.0,
            0.0, 0.0, 1.0
        ]
        D = [0.1, -0.2, 0.01, 0.02, 0.05]

        cam_info = CameraInfo(
            width=640,
            height=480,
            K=K,
            D=D
        )

        self.assertEqual(cam_info.fx, 525.0)
        self.assertEqual(cam_info.fy, 525.0)
        self.assertEqual(cam_info.cx, 320.0)
        self.assertEqual(cam_info.cy, 240.0)

    def test_serialization(self):
        """Test Sequencing"""
        K = [525.0, 0.0, 320.0, 0.0, 525.0, 240.0, 0.0, 0.0, 1.0]
        D = [0.1, -0.2, 0.01, 0.02, 0.05]

        cam_info = CameraInfo(width=640, height=480, K=K, D=D)
        data = cam_info.to_dict()
        cam_info2 = CameraInfo.from_dict(data)

        self.assertEqual(cam_info2.fx, 525.0)
        self.assertEqual(cam_info2.width, 640)


class TestJointState(unittest.TestCase):
    """Test joint status"""

    def test_basic(self):
        """Test Basic Functions"""
        js = JointState(
            joint_names=["joint1", "joint2", "joint3"],
            positions=[0.1, 0.2, 0.3],
            velocities=[1.0, 2.0, 3.0],
            timestamp_us=1234567890
        )

        self.assertEqual(len(js), 3)
        self.assertEqual(js.joint_names[0], "joint1")

    def test_serialization(self):
        """Test Sequencing"""
        js = JointState(
            joint_names=["j1", "j2"],
            positions=[0.1, 0.2]
        )

        data = js.to_dict()
        js2 = JointState.from_dict(data)

        self.assertEqual(len(js2), 2)
        self.assertEqual(js2.positions[1], 0.2)


class TestPose(unittest.TestCase):
    """Test position"""

    def test_properties(self):
        """Test Properties"""
        pose = Pose(
            position=[1.0, 2.0, 3.0],
            orientation=[0.0, 0.0, 0.0, 1.0],
            frame_id="world"
        )

        self.assertEqual(pose.x, 1.0)
        self.assertEqual(pose.y, 2.0)
        self.assertEqual(pose.z, 3.0)

    def test_serialization(self):
        """Test Sequencing"""
        pose = Pose(
            position=[1.0, 2.0, 3.0],
            orientation=[0.0, 0.0, 0.0, 1.0]
        )

        data = pose.to_dict()
        pose2 = Pose.from_dict(data)

        self.assertEqual(pose2.x, 1.0)
        self.assertEqual(pose2.orientation, [0.0, 0.0, 0.0, 1.0])


class TestBasicTypes(unittest.TestCase):
    """Test Base Type"""

    def test_json_type(self):
        """Test JSON Type"""
        json_data = JSON(data={"key": "value", "number": 42})
        data = json_data.to_dict()
        json_data2 = JSON.from_dict(data)
        self.assertEqual(json_data2.data["key"], "value")

    def test_string_type(self):
        """Test String Type"""
        s = String(value="hello")
        data = s.to_dict()
        s2 = String.from_dict(data)
        self.assertEqual(str(s2), "hello")


if __name__ == '__main__':
    unittest.main()
