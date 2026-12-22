#!/usr/bin/env python3
"""
New architecture end-to-end test script

Test complete data stream: Imagesource - > Datact - > Track
Validate automatic sequenced / backsequencing function
"""

import sys
import os
import time

# Add SDK Path
sdk_path = os.path.join(os.path.dirname(__file__), '../python_sdk')
if os.path.exists(sdk_path):
    sys.path.insert(0, sdk_path)

from r2r.types import Image, Detections2D, BoundingBox2D, Tracks2D, Track2D


class MockStream:
    """Simulate stream objects for testing"""
    def __init__(self):
        self.data = []
        self.read_index = 0

    def send(self, data):
        self.data.append(data)
        print(f"  📤 Sent data: {type(data).__name__}")

    def receive(self):
        if self.read_index >= len(self.data):
            return None
        data = self.data[self.read_index]
        self.read_index += 1
        print(f"  📥 Received data: {type(data).__name__}")
        return data


def simulate_image_source(output_stream, num_frames=3):
    """Simulate Image Source"""
    print("\n" + "="*60)
    print("步骤1: 图像源生成测试图像")
    print("="*60)

    for i in range(num_frames):
        # Generate simple test images
        data = bytes([i % 256] * (640 * 480 * 3))
        image = Image(
            width=640,
            height=480,
            channels=3,
            encoding="rgb8",
            data=data,
            timestamp_us=int(time.time() * 1e6)
        )

        print(f"\n生成图像 {i+1}/{num_frames}:")
        print(f"  尺寸: {image.width}x{image.height}")
        print(f"  编码: {image.encoding}")

        output_stream.send(image.to_dict())

    print(f"\n✅ 图像源完成: 生成了 {num_frames} 帧")


def simulate_detector(input_stream, output_stream):
    """Simulation detector"""
    print("\n" + "="*60)
    print("步骤2: 目标检测")
    print("="*60)

    frame_count = 0
    while True:
        # Receive Images
        image_dict = input_stream.receive()
        if image_dict is None:
            break

        # Inverse Serialization
        image = Image.from_dict(image_dict)
        print(f"\n处理图像 {frame_count+1}:")
        print(f"  输入尺寸: {image.width}x{image.height}")

        # Simulate detection, generate random frames
        import random
        num_boxes = random.randint(2, 5)
        boxes = []
        for j in range(num_boxes):
            box = BoundingBox2D(
                x_min=random.uniform(0, 500),
                y_min=random.uniform(0, 400),
                x_max=random.uniform(100, 600),
                y_max=random.uniform(100, 480),
                confidence=random.uniform(0.6, 0.99),
                label=random.choice(["person", "car", "dog"])
            )
            boxes.append(box)

        detections = Detections2D(
            boxes=boxes,
            image_id=f"frame_{frame_count:04d}",
            timestamp_us=image.timestamp_us,
            image_width=image.width,
            image_height=image.height
        )

        print(f"  检测到 {len(detections.boxes)} 个目标:")
        for box in detections.boxes:
            print(f"    - {box.label} (置信度: {box.confidence:.2f})")

        # Serialized and sent
        output_stream.send(detections.to_dict())
        frame_count += 1

    print(f"\n✅ 检测器完成: 处理了 {frame_count} 帧")


def simulate_tracker(input_stream, output_stream):
    """Simulator Tracker"""
    print("\n" + "="*60)
    print("步骤3: 目标跟踪")
    print("="*60)

    frame_count = 0
    next_track_id = 1

    while True:
        # Receive test results
        detections_dict = input_stream.receive()
        if detections_dict is None:
            break

        # Inverse Serialization
        detections = Detections2D.from_dict(detections_dict)
        print(f"\n处理检测结果 {frame_count+1}:")
        print(f"  输入检测数: {len(detections.boxes)}")

        # Simple tracking: allocation of ID for each test
        tracks = []
        for box in detections.boxes:
            track = Track2D(
                track_id=next_track_id,
                bbox=box,
                velocity=(0.0, 0.0),
                age=1
            )
            tracks.append(track)
            next_track_id += 1

        tracking_result = Tracks2D(
            tracks=tracks,
            image_id=detections.image_id,
            timestamp_us=detections.timestamp_us
        )

        print(f"  跟踪目标数: {len(tracking_result.tracks)}")
        for track in tracking_result.tracks:
            print(f"    - Track ID {track.track_id}: {track.bbox.label}")

        # Serialized and sent
        output_stream.send(tracking_result.to_dict())
        frame_count += 1

    print(f"\n✅ 跟踪器完成: 处理了 {frame_count} 帧")


def verify_results(final_stream):
    """Validate final result"""
    print("\n" + "="*60)
    print("验证结果")
    print("="*60)

    # Read all trace results
    all_tracks = []
    for tracks_dict in final_stream.data:
        tracks = Tracks2D.from_dict(tracks_dict)
        all_tracks.append(tracks)

    print(f"\n收到 {len(all_tracks)} 个跟踪结果:")
    for i, tracks in enumerate(all_tracks):
        print(f"  帧 {i+1}: {len(tracks.tracks)} 个跟踪目标")

    # Authentication
    assert len(all_tracks) > 0, "没有收到跟踪结果"
    assert all(len(t.tracks) > 0 for t in all_tracks), "某些帧没有跟踪目标"

    print("\n✅ 验证通过: 所有数据正确传递和处理")


def main():
    """Main test process"""
    print("🚀 开始新架构端到端测试")
    print("测试数据流: ImageSource -> Detector -> Tracker")

    try:
        # Create simulation stream
        image_stream = MockStream()
        detection_stream = MockStream()
        tracking_stream = MockStream()

        # Step 1: Image Source
        simulate_image_source(image_stream, num_frames=3)

        # Step 2: Tester
        simulate_detector(image_stream, detection_stream)

        # Step 3: Tracker
        simulate_tracker(detection_stream, tracking_stream)

        # Validation Results
        verify_results(tracking_stream)

        print("\n" + "="*60)
        print("🎉 测试成功! 新架构端到端测试通过")
        print("="*60)
        print("\n总结:")
        print(f"  - 类型系统: ✅ 正常工作")
        print(f"  - 自动序列化: ✅ 正常工作")
        print(f"  - 自动反序列化: ✅ 正常工作")
        print(f"  - 数据流传递: ✅ 正常工作")

        return 0

    except Exception as e:
        print(f"\n❌ 测试失败: {e}")
        import traceback
        traceback.print_exc()
        return 1


if __name__ == "__main__":
    sys.exit(main())
