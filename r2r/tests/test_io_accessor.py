"""IO Accessor Module Test"""

import unittest
import sys
import os

# Add SDK Path
sys.path.insert(0, os.path.join(os.path.dirname(__file__), '../../python_sdk'))

from r2r.types import Detections2D, BoundingBox2D, Image, Tracks2D, Track2D
from r2r.io_accessor import InputAccessor, OutputAccessor


class MockStream:
    """Simulate stream objects"""
    def __init__(self):
        self.data = []
        self.read_index = 0

    def send(self, data):
        self.data.append(data)

    def receive(self):
        if self.read_index >= len(self.data):
            return None
        data = self.data[self.read_index]
        self.read_index += 1
        return data


class MockPrimitive:
    """Simulate the original object"""
    def __init__(self):
        self._input_streams = {}
        self._output_streams = {}
        self._input_spec = [
            {"name": "detections", "type": "Detections2D"},
            {"name": "image", "type": "Image"}
        ]
        self._output_spec = [
            {"name": "tracks", "type": "Tracks2D"},
            {"name": "detections", "type": "Detections2D"}
        ]

    def get_input_stream(self, port_name):
        if port_name not in self._input_streams:
            self._input_streams[port_name] = MockStream()
        return self._input_streams[port_name]

    def get_output_stream(self, port_name):
        if port_name not in self._output_streams:
            self._output_streams[port_name] = MockStream()
        return self._output_streams[port_name]

    def _get_input_type(self, port_name):
        for spec in self._input_spec:
            if spec["name"] == port_name:
                return spec["type"]
        raise KeyError(f"Input port '{port_name}' not found")

    def _get_output_type(self, port_name):
        for spec in self._output_spec:
            if spec["name"] == port_name:
                return spec["type"]
        raise KeyError(f"Output port '{port_name}' not found")


class TestInputAccessor(unittest.TestCase):
    """Test Input Accessor"""

    def setUp(self):
        self.primitive = MockPrimitive()
        self.accessor = InputAccessor(self.primitive)

    def test_basic_receive(self):
        """Test basic receiver function"""
        # Preparing data
        detections = Detections2D(
            boxes=[
                BoundingBox2D(10, 20, 50, 80, 0.9, "person")
            ],
            image_id="frame_001"
        )

        # Release Data
        stream = self.primitive.get_input_stream("detections")
        stream.data.append(detections.to_dict())

        # Incoming with Accessor
        received = self.accessor["detections"]

        # Authentication
        self.assertIsInstance(received, Detections2D)
        self.assertEqual(len(received.boxes), 1)
        self.assertEqual(received.boxes[0].label, "person")
        self.assertEqual(received.image_id, "frame_001")

    def test_cache_behavior(self):
        """Test Cache Behaviour"""
        # Preparing data
        detections = Detections2D(
            boxes=[BoundingBox2D(10, 20, 50, 80, 0.9, "person")],
            image_id="frame_001"
        )

        stream = self.primitive.get_input_stream("detections")
        stream.data.append(detections.to_dict())

        # First visit
        received1 = self.accessor["detections"]
        # Second visit should return cache
        received2 = self.accessor["detections"]

        # Should be the same object (from cache)
        self.assertIs(received1, received2)

        # Clear Cache
        self.accessor.clear_cache()

        # Prepare new data
        detections2 = Detections2D(
            boxes=[BoundingBox2D(100, 200, 150, 280, 0.8, "car")],
            image_id="frame_002"
        )
        stream.data.append(detections2.to_dict())

        # New data should be received after clearing cache
        received3 = self.accessor["detections"]
        self.assertEqual(received3.image_id, "frame_002")
        self.assertEqual(received3.boxes[0].label, "car")

    def test_stream_end(self):
        """Test flow is over."""
        # The current should be returned to None.
        result = self.accessor["detections"]
        self.assertIsNone(result)

    def test_invalid_port(self):
        """Test Invalid Port"""
        with self.assertRaises(KeyError):
            _ = self.accessor["invalid_port"]


class TestOutputAccessor(unittest.TestCase):
    """Test Output Accessor"""

    def setUp(self):
        self.primitive = MockPrimitive()
        self.accessor = OutputAccessor(self.primitive)

    def test_basic_send(self):
        """Test basic send function"""
        # Create Tracking Results
        tracks = Tracks2D(
            tracks=[
                Track2D(
                    track_id=1,
                    bbox=BoundingBox2D(10, 20, 50, 80, 0.9, "person"),
                    age=5
                )
            ],
            image_id="frame_001"
        )

        # Send with Accessor
        self.accessor["tracks"] = tracks

        # Verify data sent to stream
        stream = self.primitive.get_output_stream("tracks")
        self.assertEqual(len(stream.data), 1)

        # Verify Sequencing Correct
        sent_data = stream.data[0]
        self.assertIsInstance(sent_data, dict)
        self.assertEqual(sent_data["image_id"], "frame_001")
        self.assertEqual(len(sent_data["tracks"]), 1)

    def test_send_dict_directly(self):
        """Test to send the dictionary directly"""
        # Send the dictionary directly
        data = {"key": "value", "number": 42}
        self.accessor["tracks"] = data

        # Authentication
        stream = self.primitive.get_output_stream("tracks")
        self.assertEqual(stream.data[0], data)

    def test_invalid_port(self):
        """Test Invalid Port"""
        tracks = Tracks2D(tracks=[], image_id="test")
        with self.assertRaises(KeyError):
            self.accessor["invalid_port"] = tracks


class TestEndToEndFlow(unittest.TestCase):
    """End-to-end data stream testing"""

    def test_detection_to_tracking_flow(self):
        """Test the complete data stream detected for tracking"""
        # Create two primitives: detector and tracker
        detector = MockPrimitive()
        detector._output_spec = [{"name": "detections", "type": "Detections2D"}]

        tracker = MockPrimitive()
        tracker._input_spec = [{"name": "detections", "type": "Detections2D"}]
        tracker._output_spec = [{"name": "tracks", "type": "Tracks2D"}]

        # Create Accessor
        detector_output = OutputAccessor(detector)
        tracker_input = InputAccessor(tracker)
        tracker_output = OutputAccessor(tracker)

        # The 1. detector produces results.
        detections = Detections2D(
            boxes=[
                BoundingBox2D(10, 20, 50, 80, 0.95, "person"),
                BoundingBox2D(100, 50, 150, 120, 0.85, "car")
            ],
            image_id="frame_001"
        )
        detector_output["detections"] = detections

        # 2. Simulation data transfer: copy from detector output stream to tracker input stream
        detector_stream = detector.get_output_stream("detections")
        tracker_stream = tracker.get_input_stream("detections")
        tracker_stream.data = detector_stream.data.copy()

        # 3. tracker receiving test results
        received_detections = tracker_input["detections"]

        # Validate Receiving
        self.assertIsInstance(received_detections, Detections2D)
        self.assertEqual(len(received_detections.boxes), 2)
        self.assertEqual(received_detections.image_id, "frame_001")

        # 4. tracker produces tracking results
        tracks = Tracks2D(
            tracks=[
                Track2D(track_id=1, bbox=received_detections.boxes[0], age=1),
                Track2D(track_id=2, bbox=received_detections.boxes[1], age=1)
            ],
            image_id=received_detections.image_id
        )
        tracker_output["tracks"] = tracks

        # Validate trace results
        output_stream = tracker.get_output_stream("tracks")
        self.assertEqual(len(output_stream.data), 1)

        # Validate Sequencing
        tracks_dict = output_stream.data[0]
        self.assertEqual(len(tracks_dict["tracks"]), 2)
        self.assertEqual(tracks_dict["tracks"][0]["track_id"], 1)


if __name__ == '__main__':
    unittest.main()
