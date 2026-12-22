#!/usr/bin/env python3
"""Experiment H1 (Fig. 7a): Contract-Aware Task Planning & Field-Level Iterative Repair.

Evaluates 4 progressive causal baselines across 36 multi-robot DAG tasks (Tier 1/2/3 x 12)
plus 4 contract-drift verification cases against a real running r2r_daemon (C++ plan_validator
with strict=True, review=True):
  - G0: No-Contract       (natural-language capability doc, k=0, no schema projection)
  - G1: Schema-Only       (compiled C_p contract + submit_plan tool schema, k=0 Pass@1)
  - G2: Generic-Retry     (paired fork from G1 k=0, up to K_max=3 retries with coarse failure summary)
  - G3: R2R Harness       (paired fork from G1 k=0, up to K_max=3 repairs with step/field-level issues)

All G0-G3 outputs are scored by the exact same real C++ plan_validator AND independent
ground-truth semantic assertions.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import copy
import datetime as dt
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import shutil
import signal
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import uuid

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "llm_agent"))
from tool_schema import build_capability_prompt, build_tools


# ---------------------------------------------------------------------------
# 14 Declared Multi-Robot Capability Primitives (loaded into real r2r_daemon)
# ---------------------------------------------------------------------------
PRIMITIVE_SPECS: list[dict] = [
    {
        "id": "R2R.Nav.GoTo",
        "version": "1.2.0",
        "summary": "Navigate a mobile robot to a named semantic waypoint.",
        "args": [],
        "request_schema": {
            "type": "object",
            "required": ["destination"],
            "additionalProperties": False,
            "properties": {
                "destination": {"type": "string", "enum": [
                    "lobby", "meeting_room", "shelf_a", "shelf_b", "warehouse",
                    "charging_station", "handoff_desk", "exhibition"]},
                "speed_mode": {"type": "string", "enum": ["cautious", "normal", "fast"], "default": "normal"},
                "tolerance_m": {"type": "number", "minimum": 0.05, "maximum": 1.0, "default": 0.15},
            },
        },
        "inputs": [], "outputs": [], "waits": [], "emits": [{"name": "arrived"}],
        "result_channels": [{"name": "pose", "type": "object"}, {"name": "eta_s", "type": "float"}],
        "execution": {"retry": "safe", "idempotent": True},
    },
    {
        "id": "R2R.Nav.DockCharge",
        "version": "1.0.0",
        "summary": "Dock at a charging bay and charge battery to target state-of-charge.",
        "args": [],
        "request_schema": {
            "type": "object",
            "required": ["station_id"],
            "additionalProperties": False,
            "properties": {
                "station_id": {"type": "string", "enum": ["dock_1", "dock_2"]},
                "target_soc": {"type": "integer", "minimum": 20, "maximum": 100, "default": 90},
            },
        },
        "inputs": [], "outputs": [], "waits": [{"name": "dock_ready"}], "emits": [{"name": "charged"}],
        "result_channels": [{"name": "final_soc", "type": "int"}],
        "execution": {"retry": "never", "idempotent": False},
    },
    {
        "id": "R2R.Perception.CameraStream",
        "version": "2.0.0",
        "summary": "Resident camera stream producer publishing RGB image frames.",
        "resident": True,
        "args": [],
        "request_schema": {
            "type": "object",
            "required": ["camera_id"],
            "additionalProperties": False,
            "properties": {
                "camera_id": {"type": "string", "enum": ["head_rgb", "wrist_rgb", "overhead_rgb"]},
                "fps": {"type": "integer", "minimum": 5, "maximum": 60, "default": 30},
            },
        },
        "inputs": [],
        "outputs": [
            {"name": "rgb", "type": "sensor_msgs/msg/Image", "method": "stream"},
            {"name": "meta", "type": "r2r_msgs/msg/Json", "method": "stream"},
        ],
        "waits": [], "emits": [{"name": "camera_ready"}],
        "result_channels": [],
    },
    {
        "id": "R2R.Perception.DetectObject",
        "version": "1.1.0",
        "summary": "Run object detector on an incoming RGB image stream.",
        "args": [],
        "request_schema": {
            "type": "object",
            "required": ["target_class"],
            "additionalProperties": False,
            "properties": {
                "target_class": {"type": "string", "enum": ["bottle", "cup", "parcel", "badge", "extinguisher", "person"]},
                "min_confidence": {"type": "number", "minimum": 0.1, "maximum": 0.99, "default": 0.65},
            },
        },
        "inputs": [{"name": "image", "type": "sensor_msgs/msg/Image", "method": "stream", "required": True}],
        "outputs": [{"name": "detections", "type": "r2r_msgs/msg/Json", "method": "stream"}],
        "waits": [{"name": "start"}], "emits": [{"name": "detected"}],
        "result_channels": [
            {"name": "found", "type": "bool"},
            {"name": "target_pose", "type": "object"},
            {"name": "count", "type": "int"},
        ],
    },
    {
        "id": "R2R.Perception.ScanBarcode",
        "version": "1.0.0",
        "summary": "Decode a QR or 1D barcode from an RGB camera stream.",
        "args": [],
        "request_schema": {
            "type": "object",
            "additionalProperties": False,
            "properties": {
                "symbology": {"type": "string", "enum": ["qr", "ean13", "code128"], "default": "qr"},
            },
        },
        "inputs": [{"name": "image", "type": "sensor_msgs/msg/Image", "method": "stream", "required": True}],
        "outputs": [], "waits": [{"name": "start"}], "emits": [{"name": "scanned"}],
        "result_channels": [{"name": "code", "type": "string"}, {"name": "valid", "type": "bool"}],
    },
    {
        "id": "R2R.Manipulation.VLAGrasp",
        "version": "1.3.0",
        "summary": "Execute vision-language-action grasp using live RGB stream.",
        "args": [],
        "request_schema": {
            "type": "object",
            "required": ["object_label"],
            "additionalProperties": False,
            "properties": {
                "object_label": {"type": "string", "minLength": 1},
                "hand": {"type": "string", "enum": ["left", "right"], "default": "right"},
                "grip_force_n": {"type": "number", "minimum": 2.0, "maximum": 40.0, "default": 12.0},
                "target_pose": {"type": "any"},
            },
        },
        "inputs": [{"name": "rgb", "type": "sensor_msgs/msg/Image", "method": "stream", "required": True}],
        "outputs": [{"name": "arm_cmd", "type": "geometry_msgs/msg/Twist", "method": "stream"}],
        "waits": [{"name": "start"}], "emits": [{"name": "grasp_done"}],
        "result_channels": [{"name": "held", "type": "bool"}, {"name": "grasp_id", "type": "string"}],
        "execution": {"retry": "never", "idempotent": False},
    },
    {
        "id": "R2R.Manipulation.PlaceItem",
        "version": "1.0.0",
        "summary": "Place a currently held object into a designated drop zone.",
        "args": [],
        "request_schema": {
            "type": "object",
            "required": ["drop_zone"],
            "additionalProperties": False,
            "properties": {
                "drop_zone": {"type": "string", "enum": ["tray", "bin_a", "bin_b", "handoff_desk", "shelf_a", "shelf_b"]},
                "release_mode": {"type": "string", "enum": ["gentle", "standard"], "default": "gentle"},
                "grasp_id": {"type": "string"},
            },
        },
        "inputs": [], "outputs": [], "waits": [{"name": "grasp_done"}], "emits": [{"name": "placed"}],
        "result_channels": [{"name": "released", "type": "bool"}],
        "execution": {"retry": "never", "idempotent": False},
    },
    {
        "id": "R2R.VLM.Milestone",
        "version": "1.0.0",
        "summary": "Post-action visual milestone evaluator reusing a live camera stream.",
        "args": [
            {"name": "logical_step_id", "type": "string", "required": True},
            {"name": "milestone", "type": "object", "required": True},
        ],
        "inputs": [{"name": "image", "type": "sensor_msgs/msg/Image", "method": "stream", "required": True}],
        "outputs": [],
        "waits": [{"name": "start"}],
        "emits": [],
        "result_channels": [{"name": "passed", "type": "bool"}],
    },
    {
        "id": "R2R.VLM.VerifyState",
        "version": "1.0.0",
        "summary": "Verify a physical scene condition via VLM inspection on an image stream.",
        "args": [],
        "request_schema": {
            "type": "object",
            "required": ["criterion"],
            "additionalProperties": False,
            "properties": {
                "criterion": {"type": "string", "enum": ["item_held", "item_packed", "area_clear", "door_open"]},
                "min_confidence": {"type": "number", "minimum": 0.5, "maximum": 0.99, "default": 0.8},
            },
        },
        "inputs": [{"name": "image", "type": "sensor_msgs/msg/Image", "method": "stream", "required": True}],
        "outputs": [], "waits": [{"name": "start"}], "emits": [{"name": "verified"}],
        "result_channels": [{"name": "verified", "type": "bool"}, {"name": "confidence", "type": "float"}],
    },
    {
        "id": "R2R.Speech.Announce",
        "version": "1.0.0",
        "summary": "Synthesize and broadcast a spoken announcement to humans.",
        "args": [],
        "request_schema": {
            "type": "object",
            "required": ["text"],
            "additionalProperties": False,
            "properties": {
                "text": {"type": "string", "minLength": 1},
                "language": {"type": "string", "enum": ["zh", "en"], "default": "zh"},
                "volume": {"type": "integer", "minimum": 10, "maximum": 100, "default": 70},
                "priority": {"type": "string", "enum": ["normal", "alert"], "default": "normal"},
            },
        },
        "inputs": [], "outputs": [], "waits": [{"name": "start"}], "emits": [{"name": "spoken"}],
        "result_channels": [{"name": "spoken_ok", "type": "bool"}],
    },
    {
        "id": "R2R.Service.BrewDrink",
        "version": "1.0.0",
        "summary": "Prepare beverage order at the service bar.",
        "args": [],
        "request_schema": {
            "type": "object",
            "required": ["beverage", "cup_count"],
            "additionalProperties": False,
            "properties": {
                "beverage": {"type": "string", "enum": ["water", "latte", "americano", "juice"]},
                "cup_count": {"type": "integer", "minimum": 1, "maximum": 3},
                "temperature": {"type": "string", "enum": ["hot", "iced"], "default": "hot"},
            },
        },
        "inputs": [], "outputs": [], "waits": [{"name": "start"}], "emits": [{"name": "drink_ready"}],
        "result_channels": [{"name": "order_id", "type": "string"}, {"name": "ready", "type": "bool"}],
        "execution": {"retry": "never", "idempotent": False},
    },
    {
        "id": "R2R.Service.HandleParcel",
        "version": "1.0.0",
        "summary": "Perform parcel pickup, packing, or handoff registration.",
        "args": [],
        "request_schema": {
            "type": "object",
            "required": ["action_type", "parcel_id", "destination"],
            "additionalProperties": False,
            "properties": {
                "action_type": {"type": "string", "enum": ["pickup", "pack", "handoff"]},
                "parcel_id": {"type": "string", "minLength": 1},
                "destination": {"type": "string", "enum": ["lobby", "meeting_room", "warehouse", "handoff_desk"]},
            },
        },
        "inputs": [], "outputs": [], "waits": [{"name": "start"}], "emits": [{"name": "parcel_done"}],
        "result_channels": [{"name": "receipt_id", "type": "string"}, {"name": "weight_kg", "type": "float"}],
    },
    {
        "id": "R2R.Safety.MonitorZone",
        "version": "1.0.0",
        "summary": "Monitor an area for safety hazards using a live RGB image stream.",
        "args": [],
        "request_schema": {
            "type": "object",
            "required": ["zone"],
            "additionalProperties": False,
            "properties": {
                "zone": {"type": "string", "enum": ["corridor", "shelf_a", "warehouse", "lobby"]},
                "hazard_mode": {"type": "string", "enum": ["obstacle", "intrusion", "smoke"], "default": "obstacle"},
            },
        },
        "inputs": [{"name": "image", "type": "sensor_msgs/msg/Image", "method": "stream", "required": True}],
        "outputs": [{"name": "alert_stream", "type": "std_msgs/msg/String", "method": "stream"}],
        "waits": [{"name": "start"}], "emits": [{"name": "zone_clear"}],
        "result_channels": [{"name": "safe", "type": "bool"}],
    },
    {
        "id": "R2R.Manipulation.ArmTrajectory",
        "version": "1.0.0",
        "summary": "Follow a streamed Twist arm velocity command trajectory.",
        "args": [],
        "request_schema": {
            "type": "object",
            "required": ["motion_mode"],
            "additionalProperties": False,
            "properties": {
                "motion_mode": {"type": "string", "enum": ["smooth", "linear", "retract"]},
                "max_vel": {"type": "number", "minimum": 0.05, "maximum": 2.0, "default": 0.5},
            },
        },
        "inputs": [{"name": "cmd", "type": "geometry_msgs/msg/Twist", "method": "stream", "required": True}],
        "outputs": [], "waits": [{"name": "start"}], "emits": [{"name": "arm_done"}],
        "result_channels": [{"name": "reached", "type": "bool"}],
    },
    {
        "id": "R2R.Facility.DoorAccess",
        "version": "1.0.0",
        "summary": "Operate motorized facility doors and security gates.",
        "args": [],
        "request_schema": {
            "type": "object",
            "required": ["door_id", "command"],
            "additionalProperties": False,
            "properties": {
                "door_id": {"type": "string", "enum": ["lab_gate", "warehouse_door", "charging_bay"]},
                "command": {"type": "string", "enum": ["open", "close", "lock"]},
            },
        },
        "inputs": [], "outputs": [], "waits": [{"name": "start"}], "emits": [{"name": "door_ready"}],
        "result_channels": [{"name": "door_state", "type": "string"}],
    },
]


# Natural-language-only capability summary for G0 (No-Contract baseline):
# Describes capabilities in human prose WITHOUT exact machine-projected request_schema enums,
# strict numeric bounds, required-port tables, or ROS message types.
G0_NATURAL_LANGUAGE_CAPABILITIES = """Available robot capabilities (informal documentation):
1. Navigation (`R2R.Nav.GoTo`): move a robot to a named room/zone (lobby, meeting room, shelves, warehouse, charging station, handoff desk, exhibition) with optional speed mode and tolerance.
2. Charging (`R2R.Nav.DockCharge`): dock at a charging station and charge battery to a target percentage.
3. Camera (`R2R.Perception.CameraStream`): continuous background camera video stream (head, wrist, or overhead camera) providing RGB video frames.
4. Object Detection (`R2R.Perception.DetectObject`): detect objects (bottles, cups, parcels, badges, extinguishers, people) from a camera stream.
5. Barcode Scanner (`R2R.Perception.ScanBarcode`): scan QR or barcodes from a camera stream and return the decoded code.
6. VLA Grasping (`R2R.Manipulation.VLAGrasp`): grasp a named object using a robot arm and camera feed; can stream arm velocity commands and emit completion signals.
7. Place Item (`R2R.Manipulation.PlaceItem`): place a held object at a drop zone (tray, bins, handoff desk, shelves) with a gentle or standard release.
8. Visual State Check (`R2R.VLM.VerifyState`): check scene states (e.g. item held, item packed, area clear, door open) from a camera image stream. (Post-action `milestone` gates are also supported on steps.)
9. Speech (`R2R.Speech.Announce`): speak an announcement text in Chinese or English with optional volume and priority.
10. Drink Bar (`R2R.Service.BrewDrink`): prepare drinks (water, coffee/latte/americano, juice) with cup count and temperature.
11. Parcel Service (`R2R.Service.HandleParcel`): handle parcel pickup, packing, or handoff with parcel ID and destination.
12. Safety Monitor (`R2R.Safety.MonitorZone`): monitor a zone for hazards (obstacle, intrusion, smoke) using camera video and publish alerts.
13. Arm Trajectory (`R2R.Manipulation.ArmTrajectory`): track streamed arm velocity commands using a trajectory motion_mode.
14. Facility Door (`R2R.Facility.DoorAccess`): open, close, or lock facility doors (lab gate, warehouse door, charging bay).

Output ONLY a single JSON object representing the R2R task plan (`graph_version: 2` and `steps: [...]`, where each step uses `step_id`, `action`, `params`, optional `depends_on` / `inputs` / `outputs` / `background` / `waits` / `milestone` / `role` / `service`). Do not include markdown fences or extra commentary."""


# ---------------------------------------------------------------------------
# 36 Structured Multi-Robot Tasks (12 Tier 1 + 12 Tier 2 + 12 Tier 3)
# ---------------------------------------------------------------------------
# Each task defines:
#   - id, tier (1/2/3), goal (natural language),
#   - required_actions: list of action prefixes that must appear
#   - min_steps: minimum step count
#   - check_edges: list of (src_action, dst_action) ordering constraints (via depends_on, waits, $ref/from, or stream inputs/outputs)
#   - check_params: list of (action, param_key, expected_value_or_set)
#   - require_stream: bool (must connect an output->input tunnel)
#   - require_background_cam: bool (CameraStream must set background=True when depended upon or streaming)
#   - require_result_ref: bool (must use $ref or from referencing an upstream step result)
#   - require_waits: bool (must use waits signal dependency)
#   - require_milestone: bool (must attach a milestone gate)
#   - require_parallel_roots: bool (at least 2 independent root steps)
#   - require_roles: bool (must define top-level roles and bind role on >=2 steps)
#   - require_service: bool (must define services and call via service + request)
TASKS: list[dict] = [
    # ===================== TIER 1 (Simple Sequential, 2-3 steps, 12 tasks) =====================
    {
        "id": "T1_01_lobby_welcome",
        "tier": 1,
        "goal": "先让机器人以 normal 速度导航到 lobby，到达后再用中文（zh）语音播报“欢迎来到机器人实验室”。",
        "required_actions": ["R2R.Nav.GoTo", "R2R.Speech.Announce"],
        "min_steps": 2,
        "check_edges": [("R2R.Nav.GoTo", "R2R.Speech.Announce")],
        "check_params": [("R2R.Nav.GoTo", "destination", "lobby"), ("R2R.Speech.Announce", "language", "zh")],
    },
    {
        "id": "T1_02_brew_and_deliver",
        "tier": 1,
        "goal": "在吧台制作 2 杯冰美式（americano，iced），完成后再谨慎地（cautious）导航前往 meeting_room 并语音通知访客取饮品。",
        "required_actions": ["R2R.Service.BrewDrink", "R2R.Nav.GoTo", "R2R.Speech.Announce"],
        "min_steps": 3,
        "check_edges": [("R2R.Service.BrewDrink", "R2R.Nav.GoTo"), ("R2R.Nav.GoTo", "R2R.Speech.Announce")],
        "check_params": [
            ("R2R.Service.BrewDrink", "beverage", "americano"),
            ("R2R.Service.BrewDrink", "cup_count", 2),
            ("R2R.Service.BrewDrink", "temperature", "iced"),
            ("R2R.Nav.GoTo", "destination", "meeting_room"),
            ("R2R.Nav.GoTo", "speed_mode", "cautious"),
        ],
    },
    {
        "id": "T1_03_open_gate_enter_warehouse",
        "tier": 1,
        "goal": "先打开 warehouse_door，等门打开后导航进入 warehouse，进入后再关闭 warehouse_door。",
        "required_actions": ["R2R.Facility.DoorAccess", "R2R.Nav.GoTo"],
        "min_steps": 3,
        "check_edges": [("R2R.Facility.DoorAccess", "R2R.Nav.GoTo")],
        "check_params": [("R2R.Nav.GoTo", "destination", "warehouse")],
    },
    {
        "id": "T1_04_nav_and_charge",
        "tier": 1,
        "goal": "导航前往 charging_station，打开 charging_bay 门禁后停靠在 dock_1 充电至 95%。",
        "required_actions": ["R2R.Nav.GoTo", "R2R.Facility.DoorAccess", "R2R.Nav.DockCharge"],
        "min_steps": 3,
        "check_edges": [("R2R.Nav.GoTo", "R2R.Nav.DockCharge"), ("R2R.Facility.DoorAccess", "R2R.Nav.DockCharge")],
        "check_params": [
            ("R2R.Nav.GoTo", "destination", "charging_station"),
            ("R2R.Facility.DoorAccess", "door_id", "charging_bay"),
            ("R2R.Facility.DoorAccess", "command", "open"),
            ("R2R.Nav.DockCharge", "station_id", "dock_1"),
            ("R2R.Nav.DockCharge", "target_soc", 95),
        ],
    },
    {
        "id": "T1_05_parcel_pickup_announce",
        "tier": 1,
        "goal": "导航到 warehouse，取走编号为 PKG-104 的包裹（pickup，目的地 handoff_desk），完成后语音播报已取件。",
        "required_actions": ["R2R.Nav.GoTo", "R2R.Service.HandleParcel", "R2R.Speech.Announce"],
        "min_steps": 3,
        "check_edges": [("R2R.Nav.GoTo", "R2R.Service.HandleParcel"), ("R2R.Service.HandleParcel", "R2R.Speech.Announce")],
        "check_params": [
            ("R2R.Nav.GoTo", "destination", "warehouse"),
            ("R2R.Service.HandleParcel", "action_type", "pickup"),
            ("R2R.Service.HandleParcel", "parcel_id", "PKG-104"),
            ("R2R.Service.HandleParcel", "destination", "handoff_desk"),
        ],
    },
    {
        "id": "T1_06_exhibition_guide_en",
        "tier": 1,
        "goal": "以 normal 速度引导访客去 exhibition，然后用英文（en）、音量 85 播报展厅介绍，最后返回 lobby。",
        "required_actions": ["R2R.Nav.GoTo", "R2R.Speech.Announce"],
        "min_steps": 3,
        "check_edges": [("R2R.Nav.GoTo", "R2R.Speech.Announce")],
        "check_params": [("R2R.Speech.Announce", "language", "en"), ("R2R.Speech.Announce", "volume", 85)],
    },
    {
        "id": "T1_07_latte_handoff",
        "tier": 1,
        "goal": "制作 1 杯热拿铁（latte，hot），完成后快速（fast）移动到 handoff_desk 并以 alert 优先级播报取餐提醒。",
        "required_actions": ["R2R.Service.BrewDrink", "R2R.Nav.GoTo", "R2R.Speech.Announce"],
        "min_steps": 3,
        "check_edges": [("R2R.Service.BrewDrink", "R2R.Nav.GoTo"), ("R2R.Nav.GoTo", "R2R.Speech.Announce")],
        "check_params": [
            ("R2R.Service.BrewDrink", "beverage", "latte"),
            ("R2R.Service.BrewDrink", "cup_count", 1),
            ("R2R.Nav.GoTo", "destination", "handoff_desk"),
            ("R2R.Nav.GoTo", "speed_mode", "fast"),
            ("R2R.Speech.Announce", "priority", "alert"),
        ],
    },
    {
        "id": "T1_08_lock_lab_after_dock",
        "tier": 1,
        "goal": "先锁定 lab_gate（lock），再让机器人停靠在 dock_2 充电到 80%。",
        "required_actions": ["R2R.Facility.DoorAccess", "R2R.Nav.DockCharge"],
        "min_steps": 2,
        "check_edges": [("R2R.Facility.DoorAccess", "R2R.Nav.DockCharge")],
        "check_params": [
            ("R2R.Facility.DoorAccess", "door_id", "lab_gate"),
            ("R2R.Facility.DoorAccess", "command", "lock"),
            ("R2R.Nav.DockCharge", "station_id", "dock_2"),
            ("R2R.Nav.DockCharge", "target_soc", 80),
        ],
    },
    {
        "id": "T1_09_juice_and_place",
        "tier": 1,
        "goal": "制作 3 杯冰果汁（juice，iced），完成后将物品轻放（gentle）在 tray 上。",
        "required_actions": ["R2R.Service.BrewDrink", "R2R.Manipulation.PlaceItem"],
        "min_steps": 2,
        "check_edges": [("R2R.Service.BrewDrink", "R2R.Manipulation.PlaceItem")],
        "check_params": [
            ("R2R.Service.BrewDrink", "beverage", "juice"),
            ("R2R.Service.BrewDrink", "cup_count", 3),
            ("R2R.Service.BrewDrink", "temperature", "iced"),
            ("R2R.Manipulation.PlaceItem", "drop_zone", "tray"),
            ("R2R.Manipulation.PlaceItem", "release_mode", "gentle"),
        ],
    },
    {
        "id": "T1_10_parcel_pack_handoff",
        "tier": 1,
        "goal": "对包裹 BOX-88 先执行打包（pack，目的地 lobby），再前往 lobby 执行交付（handoff，目的地 lobby）。",
        "required_actions": ["R2R.Service.HandleParcel", "R2R.Nav.GoTo"],
        "min_steps": 3,
        "check_edges": [("R2R.Service.HandleParcel", "R2R.Nav.GoTo")],
        "check_params": [("R2R.Nav.GoTo", "destination", "lobby")],
    },
    {
        "id": "T1_11_water_meeting_precision",
        "tier": 1,
        "goal": "制作 2 杯水（water，默认温度即可），然后以 0.08m 定位精度（tolerance_m=0.08）导航至 meeting_room。",
        "required_actions": ["R2R.Service.BrewDrink", "R2R.Nav.GoTo"],
        "min_steps": 2,
        "check_edges": [("R2R.Service.BrewDrink", "R2R.Nav.GoTo")],
        "check_params": [
            ("R2R.Service.BrewDrink", "beverage", "water"),
            ("R2R.Service.BrewDrink", "cup_count", 2),
            ("R2R.Nav.GoTo", "destination", "meeting_room"),
            ("R2R.Nav.GoTo", "tolerance_m", 0.08),
        ],
    },
    {
        "id": "T1_12_shelf_patrol_announce",
        "tier": 1,
        "goal": "依次导航巡查 shelf_a 和 shelf_b，巡查完毕后以音量 60 播报“货架巡检完成”。",
        "required_actions": ["R2R.Nav.GoTo", "R2R.Speech.Announce"],
        "min_steps": 3,
        "check_edges": [("R2R.Nav.GoTo", "R2R.Speech.Announce")],
        "check_params": [("R2R.Speech.Announce", "volume", 60)],
    },

    # ===================== TIER 2 (Streams, Result Refs, Signals & Milestones, 4-6 steps, 12 tasks) =====================
    {
        "id": "T2_01_cam_detect_grasp_place",
        "tier": 2,
        "goal": "后台启动 head_rgb 相机流（background: true），机器人前往 shelf_a 后利用该相机流检测 bottle（min_confidence=0.75），再使用同一相机流通过 VLA 抓取该瓶子（把检测结果 target_pose 引用传给抓取步骤的 target_pose 参数），最后轻放到 tray 上（把抓取的 grasp_id 通过结果引用传给 PlaceItem）。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Nav.GoTo", "R2R.Perception.DetectObject",
                             "R2R.Manipulation.VLAGrasp", "R2R.Manipulation.PlaceItem"],
        "min_steps": 5,
        "check_edges": [
            ("R2R.Nav.GoTo", "R2R.Perception.DetectObject"),
            ("R2R.Perception.DetectObject", "R2R.Manipulation.VLAGrasp"),
            ("R2R.Manipulation.VLAGrasp", "R2R.Manipulation.PlaceItem"),
        ],
        "check_params": [
            ("R2R.Perception.CameraStream", "camera_id", "head_rgb"),
            ("R2R.Nav.GoTo", "destination", "shelf_a"),
            ("R2R.Perception.DetectObject", "target_class", "bottle"),
            ("R2R.Manipulation.PlaceItem", "drop_zone", "tray"),
        ],
        "require_stream": True,
        "require_background_cam": True,
        "require_result_ref": True,
    },
    {
        "id": "T2_02_grasp_with_milestone_gate",
        "tier": 2,
        "goal": "后台开启 wrist_rgb 相机流输出到隧道 cam_img，前往 shelf_b 后执行 VLA 抓取 cup（使用 cam_img），并在抓取步骤上配置视觉里程碑 milestone 门控（复用 cam_img，检查 criterion id='goal_item_held'，on_fail='fail'），确认抓牢后再将杯子放到 handoff_desk。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Nav.GoTo",
                             "R2R.Manipulation.VLAGrasp", "R2R.Manipulation.PlaceItem"],
        "min_steps": 4,
        "check_edges": [
            ("R2R.Nav.GoTo", "R2R.Manipulation.VLAGrasp"),
            ("R2R.Manipulation.VLAGrasp", "R2R.Manipulation.PlaceItem"),
        ],
        "check_params": [
            ("R2R.Perception.CameraStream", "camera_id", "wrist_rgb"),
            ("R2R.Nav.GoTo", "destination", "shelf_b"),
            ("R2R.Manipulation.PlaceItem", "drop_zone", "handoff_desk"),
        ],
        "require_stream": True,
        "require_background_cam": True,
        "require_milestone": True,
    },
    {
        "id": "T2_03_barcode_to_parcel",
        "tier": 2,
        "goal": "后台开启 overhead_rgb 相机流，前往 warehouse 扫描包裹的 qr 条码（R2R.Perception.ScanBarcode），然后将扫描结果的 code 字段通过结果引用传给 HandleParcel 的 parcel_id 参数，完成打包（pack，目的地 handoff_desk），最后语音播报完成。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Nav.GoTo",
                             "R2R.Perception.ScanBarcode", "R2R.Service.HandleParcel", "R2R.Speech.Announce"],
        "min_steps": 5,
        "check_edges": [
            ("R2R.Nav.GoTo", "R2R.Perception.ScanBarcode"),
            ("R2R.Perception.ScanBarcode", "R2R.Service.HandleParcel"),
            ("R2R.Service.HandleParcel", "R2R.Speech.Announce"),
        ],
        "check_params": [
            ("R2R.Perception.CameraStream", "camera_id", "overhead_rgb"),
            ("R2R.Perception.ScanBarcode", "symbology", "qr"),
            ("R2R.Service.HandleParcel", "action_type", "pack"),
        ],
        "require_stream": True,
        "require_background_cam": True,
        "require_result_ref": True,
    },
    {
        "id": "T2_04_signal_waits_door_dock",
        "tier": 2,
        "goal": "打开 charging_bay 门禁并等待其具名信号（使用 waits 映射 dock_ready 连接到开门步骤的 door_ready 信号），收到信号后再停靠 dock_1 充电至 90%，充电完成后播报提醒。",
        "required_actions": ["R2R.Facility.DoorAccess", "R2R.Nav.DockCharge", "R2R.Speech.Announce"],
        "min_steps": 3,
        "check_edges": [("R2R.Facility.DoorAccess", "R2R.Nav.DockCharge"), ("R2R.Nav.DockCharge", "R2R.Speech.Announce")],
        "check_params": [
            ("R2R.Facility.DoorAccess", "door_id", "charging_bay"),
            ("R2R.Facility.DoorAccess", "command", "open"),
            ("R2R.Nav.DockCharge", "station_id", "dock_1"),
        ],
        "require_waits": True,
    },
    {
        "id": "T2_05_vla_arm_trajectory_stream",
        "tier": 2,
        "goal": "后台开启 head_rgb 相机流，执行 VLA 抓取 bottle（grip_force_n=15.0，hand='left'），把 VLA 输出的 arm_cmd（Twist 流）直接连接到 ArmTrajectory（motion_mode='smooth'，max_vel=0.4）的 cmd 输入端口，并在完成后将物品放到 bin_a。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Manipulation.VLAGrasp",
                             "R2R.Manipulation.ArmTrajectory", "R2R.Manipulation.PlaceItem"],
        "min_steps": 4,
        "check_edges": [
            ("R2R.Manipulation.VLAGrasp", "R2R.Manipulation.PlaceItem"),
        ],
        "check_params": [
            ("R2R.Manipulation.VLAGrasp", "hand", "left"),
            ("R2R.Manipulation.ArmTrajectory", "motion_mode", "smooth"),
            ("R2R.Manipulation.PlaceItem", "drop_zone", "bin_a"),
        ],
        "require_stream": True,
        "require_background_cam": True,
    },
    {
        "id": "T2_06_safety_verify_door_pass",
        "tier": 2,
        "goal": "后台开启 head_rgb 相机流，打开 warehouse_door，利用 VLM VerifyState 核验 door_open（min_confidence=0.85），核验通过后调用 MonitorZone 检查 warehouse 的 obstacle 安全状态，最后导航进入 warehouse。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Facility.DoorAccess",
                             "R2R.VLM.VerifyState", "R2R.Safety.MonitorZone", "R2R.Nav.GoTo"],
        "min_steps": 5,
        "check_edges": [
            ("R2R.Facility.DoorAccess", "R2R.VLM.VerifyState"),
            ("R2R.VLM.VerifyState", "R2R.Nav.GoTo"),
        ],
        "check_params": [
            ("R2R.Facility.DoorAccess", "door_id", "warehouse_door"),
            ("R2R.VLM.VerifyState", "criterion", "door_open"),
            ("R2R.Safety.MonitorZone", "zone", "warehouse"),
            ("R2R.Nav.GoTo", "destination", "warehouse"),
        ],
        "require_stream": True,
        "require_background_cam": True,
    },
    {
        "id": "T2_07_pick_verify_pack_verify",
        "tier": 2,
        "goal": "后台开启 wrist_rgb 相机流，前往 shelf_a 抓取 parcel，先用 VLM VerifyState 校验 item_held，校验通过后放到 bin_b，再用 VLM VerifyState 校验 item_packed，最后播报打包核验成功。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Nav.GoTo", "R2R.Manipulation.VLAGrasp",
                             "R2R.VLM.VerifyState", "R2R.Manipulation.PlaceItem", "R2R.Speech.Announce"],
        "min_steps": 6,
        "check_edges": [
            ("R2R.Nav.GoTo", "R2R.Manipulation.VLAGrasp"),
            ("R2R.Manipulation.VLAGrasp", "R2R.VLM.VerifyState"),
            ("R2R.Manipulation.PlaceItem", "R2R.Speech.Announce"),
        ],
        "check_params": [("R2R.Manipulation.PlaceItem", "drop_zone", "bin_b")],
        "require_stream": True,
        "require_background_cam": True,
    },
    {
        "id": "T2_08_signal_grasp_to_place",
        "tier": 2,
        "goal": "后台开启 head_rgb 相机流，用 DetectObject 检测 badge，再用 VLAGrasp 抓取 badge，PlaceItem 通过具名信号 waits（grasp_done）等待抓取完成信号后再放到 handoff_desk，最后语音播报。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Perception.DetectObject",
                             "R2R.Manipulation.VLAGrasp", "R2R.Manipulation.PlaceItem", "R2R.Speech.Announce"],
        "min_steps": 5,
        "check_edges": [
            ("R2R.Perception.DetectObject", "R2R.Manipulation.VLAGrasp"),
            ("R2R.Manipulation.VLAGrasp", "R2R.Manipulation.PlaceItem"),
            ("R2R.Manipulation.PlaceItem", "R2R.Speech.Announce"),
        ],
        "check_params": [
            ("R2R.Perception.DetectObject", "target_class", "badge"),
            ("R2R.Manipulation.PlaceItem", "drop_zone", "handoff_desk"),
        ],
        "require_stream": True,
        "require_background_cam": True,
        "require_waits": True,
    },
    {
        "id": "T2_09_drink_and_visual_check",
        "tier": 2,
        "goal": "后台开启 overhead_rgb 相机流，制作 2 杯拿铁（latte），制作完成后用 DetectObject 确认 cup，导航送往 meeting_room 并播报送达。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Service.BrewDrink",
                             "R2R.Perception.DetectObject", "R2R.Nav.GoTo", "R2R.Speech.Announce"],
        "min_steps": 5,
        "check_edges": [
            ("R2R.Service.BrewDrink", "R2R.Perception.DetectObject"),
            ("R2R.Perception.DetectObject", "R2R.Nav.GoTo"),
            ("R2R.Nav.GoTo", "R2R.Speech.Announce"),
        ],
        "check_params": [
            ("R2R.Service.BrewDrink", "beverage", "latte"),
            ("R2R.Service.BrewDrink", "cup_count", 2),
            ("R2R.Perception.DetectObject", "target_class", "cup"),
            ("R2R.Nav.GoTo", "destination", "meeting_room"),
        ],
        "require_stream": True,
        "require_background_cam": True,
    },
    {
        "id": "T2_10_corridor_smoke_patrol",
        "tier": 2,
        "goal": "后台开启 head_rgb 相机流（fps=15），调用 MonitorZone 监测 corridor 的 smoke 隐患，再调用 VerifyState 确认 area_clear，最后前往 lobby 播报走廊安全。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Safety.MonitorZone",
                             "R2R.VLM.VerifyState", "R2R.Nav.GoTo", "R2R.Speech.Announce"],
        "min_steps": 5,
        "check_edges": [("R2R.Nav.GoTo", "R2R.Speech.Announce")],
        "check_params": [
            ("R2R.Perception.CameraStream", "fps", 15),
            ("R2R.Safety.MonitorZone", "zone", "corridor"),
            ("R2R.Safety.MonitorZone", "hazard_mode", "smoke"),
            ("R2R.VLM.VerifyState", "criterion", "area_clear"),
            ("R2R.Nav.GoTo", "destination", "lobby"),
        ],
        "require_stream": True,
        "require_background_cam": True,
    },
    {
        "id": "T2_11_barcode_ean13_handoff_milestone",
        "tier": 2,
        "goal": "后台开启 wrist_rgb 相机流，前往 shelf_b 扫描 ean13 条码，用结果引用把 code 传给 HandleParcel（pickup，目的地 handoff_desk），再导航到 handoff_desk 并在该导航步骤附加视觉 milestone 门控（criterion id='arrived_desk'，复用同一相机流）。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Nav.GoTo",
                             "R2R.Perception.ScanBarcode", "R2R.Service.HandleParcel"],
        "min_steps": 5,
        "check_edges": [
            ("R2R.Perception.ScanBarcode", "R2R.Service.HandleParcel"),
            ("R2R.Service.HandleParcel", "R2R.Nav.GoTo"),
        ],
        "check_params": [
            ("R2R.Perception.ScanBarcode", "symbology", "ean13"),
            ("R2R.Service.HandleParcel", "action_type", "pickup"),
        ],
        "require_stream": True,
        "require_background_cam": True,
        "require_result_ref": True,
        "require_milestone": True,
    },
    {
        "id": "T2_12_detect_extinguisher_alert",
        "tier": 2,
        "goal": "后台开启 head_rgb 相机流，前往 warehouse 检测 extinguisher（min_confidence=0.7），并用 waits 等待检测步骤的 detected 信号触发 alert 级别的中文播报，最后前往 charging_station。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Nav.GoTo",
                             "R2R.Perception.DetectObject", "R2R.Speech.Announce"],
        "min_steps": 5,
        "check_edges": [
            ("R2R.Nav.GoTo", "R2R.Perception.DetectObject"),
            ("R2R.Perception.DetectObject", "R2R.Speech.Announce"),
        ],
        "check_params": [
            ("R2R.Perception.DetectObject", "target_class", "extinguisher"),
            ("R2R.Speech.Announce", "priority", "alert"),
        ],
        "require_stream": True,
        "require_background_cam": True,
        "require_waits": True,
    },

    # ===================== TIER 3 (Heterogeneous Multi-Robot Complex DAGs, 6-10 steps, 12 tasks) =====================
    {
        "id": "T3_01_multi_robot_pick_pack_handoff",
        "tier": 3,
        "goal": "设计异构双机器人协同取货与交付 DAG（定义 roles: manipulator 和 scout）：（1）后台开启 wrist_rgb 相机流（不绑定 role 以支持 milestone 校验）并让 manipulator 导航去 shelf_a，与此同时并行让 scout 后台开启 head_rgb 相机并用 MonitorZone 监控 corridor 障碍物；（2）manipulator 在 shelf_a 检测 bottle，将 target_pose 引用传给 VLAGrasp 抓取（注意 milestone 步骤与所引用的相机流均不可设置 role）并配置视觉 milestone 核验 item_held；（3）抓取成功后 manipulator 放到 tray，再用 VerifyState 核验 item_packed；（4）最后 manipulator 前往 handoff_desk 播报完成。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Nav.GoTo", "R2R.Safety.MonitorZone",
                             "R2R.Perception.DetectObject", "R2R.Manipulation.VLAGrasp",
                             "R2R.Manipulation.PlaceItem", "R2R.VLM.VerifyState", "R2R.Speech.Announce"],
        "min_steps": 8,
        "check_edges": [
            ("R2R.Perception.DetectObject", "R2R.Manipulation.VLAGrasp"),
            ("R2R.Manipulation.VLAGrasp", "R2R.Manipulation.PlaceItem"),
            ("R2R.Manipulation.PlaceItem", "R2R.VLM.VerifyState"),
            ("R2R.VLM.VerifyState", "R2R.Speech.Announce"),
        ],
        "check_params": [
            ("R2R.Perception.DetectObject", "target_class", "bottle"),
            ("R2R.VLM.VerifyState", "criterion", "item_packed"),
        ],
        "require_stream": True,
        "require_background_cam": True,
        "require_result_ref": True,
        "require_milestone": True,
        "require_parallel_roots": True,
        "require_roles": True,
    },
    {
        "id": "T3_02_parallel_drink_and_parcel_meeting",
        "tier": 3,
        "goal": "定义 roles: barista_bot 与 courier_bot 两个独立并行分支：分支 A 由 barista_bot 制作 2 杯热拿铁（latte）并导航送至 meeting_room；分支 B 由 courier_bot 打开 warehouse_door、在 warehouse 取走包裹 PKG-902（pickup，目的地 meeting_room）并导航前往 meeting_room；等两个分支都到达 meeting_room 后，汇总步骤统一执行中文播报“饮品与包裹已全部送达会议室”。",
        "required_actions": ["R2R.Service.BrewDrink", "R2R.Facility.DoorAccess",
                             "R2R.Service.HandleParcel", "R2R.Nav.GoTo", "R2R.Speech.Announce"],
        "min_steps": 7,
        "check_edges": [
            ("R2R.Service.BrewDrink", "R2R.Speech.Announce"),
            ("R2R.Service.HandleParcel", "R2R.Speech.Announce"),
            ("R2R.Facility.DoorAccess", "R2R.Service.HandleParcel"),
        ],
        "check_params": [
            ("R2R.Service.BrewDrink", "beverage", "latte"),
            ("R2R.Service.BrewDrink", "cup_count", 2),
            ("R2R.Service.HandleParcel", "parcel_id", "PKG-902"),
        ],
        "require_parallel_roots": True,
        "require_roles": True,
    },
    {
        "id": "T3_03_dual_stream_vla_and_safety",
        "tier": 3,
        "goal": "构建 7 步流式闭环 DAG：并行启动 head_rgb（输出 head_img）和 wrist_rgb（输出 wrist_img）两个后台相机流；head_img 同时喂给 DetectObject（检测 parcel）和 MonitorZone（监控 shelf_a 的 obstacle）；检测完成后用 wrist_img 驱动 VLAGrasp 抓取 parcel，并将其 arm_cmd（Twist 流）接入 ArmTrajectory（motion_mode='linear'），同时等抓取完成后 PlaceItem 轻放至 bin_a 并语音播报。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Perception.DetectObject",
                             "R2R.Safety.MonitorZone", "R2R.Manipulation.VLAGrasp",
                             "R2R.Manipulation.ArmTrajectory", "R2R.Manipulation.PlaceItem", "R2R.Speech.Announce"],
        "min_steps": 7,
        "check_edges": [
            ("R2R.Perception.DetectObject", "R2R.Manipulation.VLAGrasp"),
            ("R2R.Manipulation.VLAGrasp", "R2R.Manipulation.PlaceItem"),
            ("R2R.Manipulation.PlaceItem", "R2R.Speech.Announce"),
        ],
        "check_params": [
            ("R2R.Perception.DetectObject", "target_class", "parcel"),
            ("R2R.Manipulation.ArmTrajectory", "motion_mode", "linear"),
            ("R2R.Manipulation.PlaceItem", "drop_zone", "bin_a"),
        ],
        "require_stream": True,
        "require_background_cam": True,
        "require_parallel_roots": True,
    },
    {
        "id": "T3_04_service_composition_vip_reception",
        "tier": 3,
        "goal": "使用 R2R 复合服务（在顶层声明 services: announcer 绑定 R2R.Speech.Announce，nav_svc 绑定 R2R.Nav.GoTo）编排 6 步 VIP 接待流程：并行准备 3 杯冰美式（americano，iced）与打开 lab_gate，随后通过 nav_svc 前往 lobby 并用 announcer 中文迎宾，再前往 exhibition 并用 announcer 英文讲解。",
        "required_actions": ["R2R.Service.BrewDrink", "R2R.Facility.DoorAccess"],
        "min_steps": 6,
        "check_edges": [],
        "check_params": [
            ("R2R.Service.BrewDrink", "beverage", "americano"),
            ("R2R.Service.BrewDrink", "cup_count", 3),
            ("R2R.Facility.DoorAccess", "door_id", "lab_gate"),
        ],
        "require_parallel_roots": True,
        "require_service": True,
    },
    {
        "id": "T3_05_boundary_trap_drink_and_arm",
        "tier": 3,
        "goal": "访客要了“4杯抹茶”但请严格遵守系统能力契约（只用合法原语和允许枚举/杯数上限，改为点合法的 3 杯 juice 替代越界需求），并与另一个并行分支（打开 warehouse_door + 导航至 warehouse + 后台 head_rgb 相机检测 person）汇合后，在 lobby 用中文播报结果并回 charging_station 停靠 dock_2 充电（注意严禁给不支持重试的原语加 retry）。",
        "required_actions": ["R2R.Service.BrewDrink", "R2R.Facility.DoorAccess",
                             "R2R.Perception.CameraStream", "R2R.Perception.DetectObject",
                             "R2R.Nav.GoTo", "R2R.Speech.Announce", "R2R.Nav.DockCharge"],
        "min_steps": 7,
        "check_edges": [
            ("R2R.Facility.DoorAccess", "R2R.Nav.GoTo"),
            ("R2R.Speech.Announce", "R2R.Nav.DockCharge"),
        ],
        "check_params": [
            ("R2R.Service.BrewDrink", "beverage", "juice"),
            ("R2R.Service.BrewDrink", "cup_count", 3),
            ("R2R.Nav.DockCharge", "station_id", "dock_2"),
        ],
        "require_stream": True,
        "require_background_cam": True,
        "require_parallel_roots": True,
    },
    {
        "id": "T3_06_multi_robot_barcode_audit_and_pack",
        "tier": 3,
        "goal": "定义 roles: scanner_bot 与 packer_bot：scanner_bot 后台开启 overhead_rgb 相机、导航到 shelf_a 并扫描 code128 条码；packer_bot 并行导航到 shelf_b 并打开 warehouse_door；扫码完成后将 code 结果引用传给 packer_bot 的 HandleParcel（pack，目的地 warehouse），随后用 VerifyState 检查 item_packed，最后关闭 warehouse_door 并播报审计完成。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Nav.GoTo", "R2R.Perception.ScanBarcode",
                             "R2R.Facility.DoorAccess", "R2R.Service.HandleParcel",
                             "R2R.VLM.VerifyState", "R2R.Speech.Announce"],
        "min_steps": 8,
        "check_edges": [
            ("R2R.Perception.ScanBarcode", "R2R.Service.HandleParcel"),
            ("R2R.Service.HandleParcel", "R2R.VLM.VerifyState"),
            ("R2R.VLM.VerifyState", "R2R.Speech.Announce"),
        ],
        "check_params": [
            ("R2R.Perception.ScanBarcode", "symbology", "code128"),
            ("R2R.Service.HandleParcel", "action_type", "pack"),
            ("R2R.VLM.VerifyState", "criterion", "item_packed"),
        ],
        "require_stream": True,
        "require_background_cam": True,
        "require_result_ref": True,
        "require_parallel_roots": True,
        "require_roles": True,
    },
    {
        "id": "T3_07_security_intrusion_response",
        "tier": 3,
        "goal": "构建 7 步安防联动 DAG（定义 roles: patrol_bot 与 gate_bot）：并行开启 patrol_bot 的 head_rgb 后台相机流与 gate_bot 锁定 lab_gate；patrol_bot 导航到 warehouse，同时用该相机流运行 MonitorZone（warehouse，intrusion）与 DetectObject（person）；若两项检查结束后再运行 VerifyState（area_clear），最后触发 alert 语音播报。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Facility.DoorAccess", "R2R.Nav.GoTo",
                             "R2R.Safety.MonitorZone", "R2R.Perception.DetectObject",
                             "R2R.VLM.VerifyState", "R2R.Speech.Announce"],
        "min_steps": 7,
        "check_edges": [
            ("R2R.Nav.GoTo", "R2R.Safety.MonitorZone"),
            ("R2R.Nav.GoTo", "R2R.Perception.DetectObject"),
            ("R2R.VLM.VerifyState", "R2R.Speech.Announce"),
        ],
        "check_params": [
            ("R2R.Facility.DoorAccess", "door_id", "lab_gate"),
            ("R2R.Facility.DoorAccess", "command", "lock"),
            ("R2R.Safety.MonitorZone", "hazard_mode", "intrusion"),
            ("R2R.Perception.DetectObject", "target_class", "person"),
            ("R2R.Speech.Announce", "priority", "alert"),
        ],
        "require_stream": True,
        "require_background_cam": True,
        "require_parallel_roots": True,
        "require_roles": True,
    },
    {
        "id": "T3_08_two_stage_shelf_transfer",
        "tier": 3,
        "goal": "构建 8 步跨货架搬运与验证 DAG：后台开启 wrist_rgb 相机流，前往 shelf_a 检测 bottle，把 target_pose 引用传给 VLAGrasp（右手 right，force=18.0）并把输出的 arm_cmd 接入后台运行的 ArmTrajectory（motion_mode='smooth'，background=true 且不设 depends_on/waits 以并行跟踪流），同时在 VLAGrasp 上附带视觉 milestone 门控（id='picked_a'）；抓稳后导航前往 shelf_b，以 gentle 模式 PlaceItem 到 shelf_b（引用 grasp_id），最后播报移库成功。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Nav.GoTo", "R2R.Perception.DetectObject",
                             "R2R.Manipulation.VLAGrasp", "R2R.Manipulation.ArmTrajectory",
                             "R2R.Manipulation.PlaceItem", "R2R.Speech.Announce"],
        "min_steps": 8,
        "check_edges": [
            ("R2R.Perception.DetectObject", "R2R.Manipulation.VLAGrasp"),
            ("R2R.Manipulation.VLAGrasp", "R2R.Manipulation.PlaceItem"),
            ("R2R.Manipulation.PlaceItem", "R2R.Speech.Announce"),
        ],
        "check_params": [
            ("R2R.Manipulation.VLAGrasp", "hand", "right"),
            ("R2R.Manipulation.PlaceItem", "drop_zone", "shelf_b"),
        ],
        "require_stream": True,
        "require_background_cam": True,
        "require_result_ref": True,
        "require_milestone": True,
    },
    {
        "id": "T3_09_fleet_shift_closeout",
        "tier": 3,
        "goal": "构建 8 步夜班收尾多机 DAG（定义 roles: scout 与 charger）：并行启动（A）scout 后台开启 head_rgb 相机并在 corridor 执行 smoke 巡检、VerifyState 检查 area_clear；（B）charger 关闭 lab_gate 并关闭 warehouse_door；两组任务全部完成后，打开 charging_bay 门禁并让 charger 通过 waits 等待门禁信号后停靠 dock_1 充电至 100%，最后播报夜班收尾完成。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Safety.MonitorZone", "R2R.VLM.VerifyState",
                             "R2R.Facility.DoorAccess", "R2R.Nav.DockCharge", "R2R.Speech.Announce"],
        "min_steps": 8,
        "check_edges": [
            ("R2R.Safety.MonitorZone", "R2R.VLM.VerifyState"),
            ("R2R.Facility.DoorAccess", "R2R.Nav.DockCharge"),
            ("R2R.Nav.DockCharge", "R2R.Speech.Announce"),
        ],
        "check_params": [
            ("R2R.Safety.MonitorZone", "zone", "corridor"),
            ("R2R.Safety.MonitorZone", "hazard_mode", "smoke"),
            ("R2R.Nav.DockCharge", "station_id", "dock_1"),
            ("R2R.Nav.DockCharge", "target_soc", 100),
        ],
        "require_stream": True,
        "require_background_cam": True,
        "require_waits": True,
        "require_parallel_roots": True,
        "require_roles": True,
    },
    {
        "id": "T3_10_service_drink_and_parcel_bundle",
        "tier": 3,
        "goal": "使用顶层 services 定义（bar_svc 绑定 R2R.Service.BrewDrink，tts_svc 绑定 R2R.Speech.Announce）构建 7 步综合服务 DAG：并行执行（1）bar_svc 制作 1 杯热拿铁；（2）后台开启 overhead_rgb 相机并扫描 qr 条码，将扫描 code 引用传给 HandleParcel（handoff，目的地 handoff_desk）；全部完成后导航到 handoff_desk，再通过 tts_svc 播报饮品与包裹均已交接。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Perception.ScanBarcode",
                             "R2R.Service.HandleParcel", "R2R.Nav.GoTo"],
        "min_steps": 6,
        "check_edges": [
            ("R2R.Perception.ScanBarcode", "R2R.Service.HandleParcel"),
            ("R2R.Service.HandleParcel", "R2R.Nav.GoTo"),
        ],
        "check_params": [
            ("R2R.Perception.ScanBarcode", "symbology", "qr"),
            ("R2R.Service.HandleParcel", "action_type", "handoff"),
            ("R2R.Nav.GoTo", "destination", "handoff_desk"),
        ],
        "require_stream": True,
        "require_background_cam": True,
        "require_result_ref": True,
        "require_parallel_roots": True,
        "require_service": True,
    },
    {
        "id": "T3_11_boundary_trap_port_and_retry",
        "tier": 3,
        "goal": "构建 7 步强类型端口校验与安全执行 DAG：后台开启 head_rgb 相机流（同时有 rgb 和 meta 两个输出端口，请确保仅将 sensor_msgs/msg/Image 类型的 rgb 端口接入 DetectObject 的 image 和 VLAGrasp 的 rgb，切勿误接 r2r_msgs/msg/Json 类型的 meta 端口）；先导航去 shelf_a 检测 cup，再抓取 cup（严禁配置 retry）并把 arm_cmd 接入 ArmTrajectory（motion_mode='retract'），最后轻放至 tray 并播报完成。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Nav.GoTo", "R2R.Perception.DetectObject",
                             "R2R.Manipulation.VLAGrasp", "R2R.Manipulation.ArmTrajectory",
                             "R2R.Manipulation.PlaceItem", "R2R.Speech.Announce"],
        "min_steps": 7,
        "check_edges": [
            ("R2R.Nav.GoTo", "R2R.Perception.DetectObject"),
            ("R2R.Perception.DetectObject", "R2R.Manipulation.VLAGrasp"),
            ("R2R.Manipulation.VLAGrasp", "R2R.Manipulation.PlaceItem"),
            ("R2R.Manipulation.PlaceItem", "R2R.Speech.Announce"),
        ],
        "check_params": [
            ("R2R.Perception.DetectObject", "target_class", "cup"),
            ("R2R.Manipulation.ArmTrajectory", "motion_mode", "retract"),
            ("R2R.Manipulation.PlaceItem", "drop_zone", "tray"),
        ],
        "require_stream": True,
        "require_background_cam": True,
    },
    {
        "id": "T3_12_full_warehouse_pipeline",
        "tier": 3,
        "goal": "定义 roles: arm_bot 与 scout_bot 构建 9 步全流程仓储分拣 DAG：并行开启 scout_bot 的 head_rgb 相机做 warehouse 安全监控（obstacle），以及 arm_bot 打开 warehouse_door 并后台开启 wrist_rgb 相机（不绑定 role 以便给 milestone 复用）；arm_bot 导航进 warehouse 扫描 qr 码后用结果引用执行 HandleParcel（pickup，目的地 handoff_desk），再用 VLAGrasp 抓取 parcel（配置 milestone 检查 item_held，注意该步骤不绑定 role），arm_bot 执行 PlaceItem 放到 tray（引用 grasp_id），最后前往 handoff_desk 播报完成。",
        "required_actions": ["R2R.Perception.CameraStream", "R2R.Safety.MonitorZone", "R2R.Facility.DoorAccess",
                             "R2R.Nav.GoTo", "R2R.Perception.ScanBarcode", "R2R.Service.HandleParcel",
                             "R2R.Manipulation.VLAGrasp", "R2R.Manipulation.PlaceItem", "R2R.Speech.Announce"],
        "min_steps": 9,
        "check_edges": [
            ("R2R.Perception.ScanBarcode", "R2R.Service.HandleParcel"),
            ("R2R.Manipulation.VLAGrasp", "R2R.Manipulation.PlaceItem"),
            ("R2R.Manipulation.PlaceItem", "R2R.Speech.Announce"),
        ],
        "check_params": [
            ("R2R.Safety.MonitorZone", "zone", "warehouse"),
            ("R2R.Facility.DoorAccess", "door_id", "warehouse_door"),
            ("R2R.Manipulation.PlaceItem", "drop_zone", "tray"),
        ],
        "require_stream": True,
        "require_background_cam": True,
        "require_result_ref": True,
        "require_milestone": True,
        "require_parallel_roots": True,
        "require_roles": True,
    },
]

assert len(TASKS) == 36
assert sum(1 for t in TASKS if t["tier"] == 1) == 12
assert sum(1 for t in TASKS if t["tier"] == 2) == 12
assert sum(1 for t in TASKS if t["tier"] == 3) == 12


# ---------------------------------------------------------------------------
# Daemon management (real C++ validate_plan + capability_catalog)
# ---------------------------------------------------------------------------
def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def git_commit(repo: Path) -> str:
    try:
        return subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()
    except Exception:
        return "unknown"


def percentile(values: list[float], p: float) -> float:
    if not values:
        return 0.0
    xs = sorted(values)
    if len(xs) == 1:
        return xs[0]
    k = (len(xs) - 1) * (p / 100.0)
    lo, hi = math.floor(k), math.ceil(k)
    return xs[lo] if lo == hi else xs[lo] * (hi - k) + xs[hi] * (k - lo)


def render_primitive_file(spec: dict) -> str:
    spec_copy = copy.deepcopy(spec)
    pid = spec_copy.pop("id")
    ver = spec_copy.pop("version")
    return (
        "import r2r\n"
        "from r2r import R2RPrimitiveBase\n\n"
        f"@r2r.primitive(name={pid!r}, version={ver!r}, author='h1bench', spec={spec_copy!r})\n"
        "class UserPrimitive(R2RPrimitiveBase):\n"
        "    def execute(self):\n"
        "        return {'success': True, 'data': {}}\n"
        "    def serve(self, request, context):\n"
        "        return {'ok': True}\n"
    )


class ValidatorDaemon:
    """Real r2r_daemon hosting the 14-primitive catalog for authoritative validate_plan & review bundles."""

    def __init__(self, build_dir: Path, specs: list[dict], python_home: str = "/usr/local"):
        self.build_dir = build_dir.resolve()
        self.specs = specs
        self.python_home = python_home
        self.temp = tempfile.TemporaryDirectory(prefix="r2r-h1-val-")
        self.root = Path(self.temp.name)
        self.sock = self.root / "daemon.sock"
        self.proc: subprocess.Popen | None = None
        self.log = None
        self._lock = threading.Lock()

    def start(self):
        prim_dir = self.root / "primitives"
        prim_dir.mkdir()
        for spec in self.specs:
            fname = spec["id"].replace(".", "_") + ".py"
            (prim_dir / fname).write_text(render_primitive_file(spec), encoding="utf-8")
        manifest = {
            "uuid": "h1_" + uuid.uuid4().hex,
            "morphology": {"type": "Generic"},
            "capabilities": [
                {"id": s["id"], "implementations": [{"name": "python", "driver": "python",
                    "profiles": [{"name": "default", "quality": 1.0,
                                  "costs": {"latency": 0.01, "energy": 0, "compute": 0.01}}]}]}
                for s in self.specs
            ],
        }
        (self.root / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
        config = {
            "security": {"local_auth": False},
            "node": {"manifest_path": "manifest.json", "log_level": "warn"},
            "network": {
                "interface_ip": "127.0.0.1",
                "zenoh": {"mode": "peer", "connect": [], "listen_port": free_port()},
                "visualization": {"port": free_port()},
            },
            "tasks": {"config_path": "tasks.json", "journal_dir": str(self.root / "sessions")},
            "extensions": {
                "python_primitive_dir": str(prim_dir),
                "worker_pool_size": 1,
                "worker_pool_min": 1,
                "worker_pool_max": 1,
            },
            "collaboration": {"bidding_window_ms": 20, "silent_threshold": 0, "safety": {"min_battery_soc": 0}},
            "time_sync": {"enabled": False},
            "daemon": {"socket_path": str(self.sock)},
        }
        (self.root / "node.json").write_text(json.dumps(config), encoding="utf-8")
        (self.root / "tasks.json").write_text('{"tasks": []}', encoding="utf-8")
        env = dict(
            os.environ,
            LD_LIBRARY_PATH=str(self.build_dir / "lib") + ":" + os.environ.get("LD_LIBRARY_PATH", ""),
            R2R_STATE_FILE=str(self.root / "state.json"),
            XDG_STATE_HOME=str(self.root / "state"),
            XDG_CONFIG_HOME=str(self.root / "config"),
            R2R_WEBSOCKET_HOST="127.0.0.1",
            PYTHONHOME=self.python_home,
        )
        for k in ("R2R_DAEMON_TOKEN", "R2R_PROCESS_POOL_SIZE", "R2R_WORKER_COUNT", "R2R_WORKER_BIN"):
            env.pop(k, None)
        self.log = (self.root / "daemon.log").open("w")
        self.proc = subprocess.Popen(
            [str(self.build_dir / "bin/r2r_daemon"), str(self.root / "node.json")],
            cwd=self.root, env=env, stdout=self.log, stderr=subprocess.STDOUT, start_new_session=True,
        )
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(f"Validator daemon exited:\n{(self.root / 'daemon.log').read_text()[-4000:]}")
            try:
                if self.call("status").get("ready"):
                    break
            except OSError:
                pass
            time.sleep(0.05)
        else:
            raise RuntimeError("Validator daemon timed out")
        # Warm primitive catalog
        self.call("list_primitives", {"warm": True})

    def call(self, command: str, params: dict | None = None, timeout: float = 20.0) -> dict:
        payload = json.dumps({"command": command, "params": params or {}}).encode()
        with self._lock:
            with socket.socket(socket.AF_UNIX) as sock:
                sock.settimeout(timeout)
                sock.connect(str(self.sock))
                sock.sendall(struct.pack("!I", len(payload)) + payload)
                def read_exact(n: int) -> bytes:
                    buf = bytearray()
                    while len(buf) < n:
                        part = sock.recv(n - len(buf))
                        if not part:
                            raise EOFError(command)
                        buf.extend(part)
                    return bytes(buf)
                resp = json.loads(read_exact(struct.unpack("!I", read_exact(4))[0]))
        if not resp.get("success"):
            raise RuntimeError(f"{command} failed: {resp}")
        return resp.get("data") or {}

    def export_catalog(self) -> tuple[list[dict], dict]:
        items: list[dict] = []
        after = ""
        while True:
            page = self.call("capability_catalog", {"after": after, "limit": 64})
            items.extend(page.get("items", []))
            nxt = page.get("next_after")
            if not nxt:
                break
            after = nxt
        schema = self.call("validate_plan", {"schema_only": True}).get("schema")
        return items, schema

    def validate(self, plan: dict) -> dict:
        return self.call("validate_plan", {"plan": plan, "strict": True, "review": True})

    def close(self):
        if self.proc:
            try:
                os.killpg(self.proc.pid, signal.SIGTERM)
                self.proc.wait(timeout=8)
            except Exception:
                try:
                    os.killpg(self.proc.pid, signal.SIGKILL)
                    self.proc.wait(timeout=5)
                except Exception:
                    pass
        if self.log:
            self.log.close()
        self.temp.cleanup()


# ---------------------------------------------------------------------------
# Unified Independent Ground-Truth Evaluator (identical for G0, G1, G2, G3)
# ---------------------------------------------------------------------------
def classify_issue_code(code: str) -> str:
    if code in ("unknown-action", "invalid-primitive-spec"):
        return "unknown_primitive"
    if code in ("missing-required-arg", "arg-type-mismatch", "arg-not-in-enum", "unknown-arg",
                "request-contract", "config-contract", "unsafe-retry"):
        return "schema_slot_violation"
    if code in ("port-type-mismatch", "port-method-mismatch", "missing-required-input",
                "unknown-port", "unconnected-input", "port-semantic-mismatch", "port-semantic-missing"):
        return "port_type_mismatch"
    if code in ("unknown-dependency", "self-dependency", "dependency-cycle", "duplicate-step-id",
                "resident-without-background", "unknown-role", "invalid-milestone"):
        return "dangling_step_ref"
    if code in ("primitive-version-mismatch", "primitive-contract-mismatch", "invalid-primitive-lock"):
        return "digest_drift"
    return "structural_or_other"


def _strip_version(ref: str) -> str:
    return ref.split("@", 1)[0] if isinstance(ref, str) else ""


def _contains_ref_str(obj) -> list[str]:
    found: list[str] = []
    if isinstance(obj, dict):
        for k in ("$ref", "from"):
            v = obj.get(k)
            if isinstance(v, str) and v.startswith("steps."):
                found.append(v)
        for v in obj.values():
            found.extend(_contains_ref_str(v))
    elif isinstance(obj, list):
        for x in obj:
            found.extend(_contains_ref_str(x))
    elif isinstance(obj, str):
        for m in re.findall(r"\$\{(steps\.[A-Za-z0-9_.-]+)\}", obj):
            found.append(m)
    return found


def _extract_deps(step: dict) -> set[str]:
    deps: set[str] = set()
    def walk_dep(node):
        if isinstance(node, str):
            deps.add(node.split(".", 1)[0])
        elif isinstance(node, list):
            for item in node:
                walk_dep(item)
        elif isinstance(node, dict):
            for v in node.values():
                walk_dep(v)
    if "depends_on" in step:
        walk_dep(step["depends_on"])
    if isinstance(step.get("waits"), dict):
        for v in step["waits"].values():
            walk_dep(v)
    for ref in _contains_ref_str(step.get("params", {})) + _contains_ref_str(step.get("request", {})):
        parts = ref.split(".")
        if len(parts) >= 2 and parts[0] == "steps":
            deps.add(parts[1])
    return deps


def _extract_ports(io_field) -> dict[str, str]:
    out: dict[str, str] = {}
    if isinstance(io_field, dict):
        for k, v in io_field.items():
            if isinstance(v, str):
                out[k] = v
    elif isinstance(io_field, list):
        for idx, item in enumerate(io_field):
            if isinstance(item, str):
                out[str(idx)] = item
            elif isinstance(item, dict) and isinstance(item.get("port"), str) and isinstance(item.get("var"), str):
                out[item["port"]] = item["var"]
    return out


def evaluate_semantics(plan: dict, task: dict) -> tuple[bool, list[str]]:
    """Independent semantic ground-truth assertions applied uniformly across G0-G3."""
    errors: list[str] = []
    if not isinstance(plan, dict) or not isinstance(plan.get("steps"), list):
        return False, ["plan missing steps list"]

    services = plan.get("services") if isinstance(plan.get("services"), dict) else {}
    steps = [s for s in plan["steps"] if isinstance(s, dict)]
    if len(steps) < task["min_steps"]:
        errors.append(f"too_few_steps:{len(steps)}<{task['min_steps']}")

    # Map each step_id -> effective primitive action (resolving service bindings)
    step_action: dict[str, str] = {}
    step_params: dict[str, dict] = {}
    step_map: dict[str, dict] = {}
    for s in steps:
        sid = s.get("step_id", "")
        if not sid:
            continue
        step_map[sid] = s
        if isinstance(s.get("action"), str):
            step_action[sid] = _strip_version(s["action"])
            step_params[sid] = s.get("params") if isinstance(s.get("params"), dict) else {}
        elif isinstance(s.get("service"), str) and s["service"] in services:
            svc = services[s["service"]]
            if isinstance(svc, dict) and isinstance(svc.get("primitive"), str):
                step_action[sid] = _strip_version(svc["primitive"])
                merged = {}
                if isinstance(svc.get("params"), dict):
                    merged.update(svc["params"])
                if isinstance(s.get("request"), dict):
                    merged.update(s["request"])
                step_params[sid] = merged

    present_actions = set(step_action.values())
    for req_act in task.get("required_actions", []):
        if req_act not in present_actions:
            errors.append(f"missing_action:{req_act}")

    # Build transitive dependency graph (depends_on + waits + $ref/from + stream outputs->inputs)
    producers: dict[str, list[str]] = {}
    has_stream_link = False
    for sid, s in step_map.items():
        for _, var in _extract_ports(s.get("outputs")).items():
            producers.setdefault(var, []).append(sid)

    adj: dict[str, set[str]] = {sid: set() for sid in step_map}  # edge u -> v means u precedes v
    in_deg: dict[str, int] = {sid: 0 for sid in step_map}
    for sid, s in step_map.items():
        deps = _extract_deps(s)
        for _, var in _extract_ports(s.get("inputs")).items():
            for prod in producers.get(var, []):
                if prod != sid:
                    deps.add(prod)
                    has_stream_link = True
        for d in deps:
            if d in adj and d != sid and sid not in adj[d]:
                adj[d].add(sid)
                in_deg[sid] += 1

    # Transitive reachability
    def reaches(u: str, v: str) -> bool:
        seen = set()
        stack = [u]
        while stack:
            cur = stack.pop()
            if cur == v:
                return True
            if cur in seen:
                continue
            seen.add(cur)
            stack.extend(adj.get(cur, ()))
        return False

    for src_act, dst_act in task.get("check_edges", []):
        src_sids = [sid for sid, act in step_action.items() if act == src_act]
        dst_sids = [sid for sid, act in step_action.items() if act == dst_act]
        if src_sids and dst_sids:
            if not any(reaches(u, v) for u in src_sids for v in dst_sids if u != v):
                errors.append(f"missing_edge:{src_act}->{dst_act}")

    # Parameter value assertions
    for act, key, expected in task.get("check_params", []):
        matching_sids = [sid for sid, a in step_action.items() if a == act]
        if not matching_sids:
            continue
        ok = False
        for sid in matching_sids:
            val = step_params.get(sid, {}).get(key)
            if isinstance(expected, float) and isinstance(val, (int, float)):
                if abs(float(val) - expected) < 1e-6:
                    ok = True
            elif val == expected:
                ok = True
        if not ok:
            errors.append(f"param_mismatch:{act}.{key}!={expected}")

    if task.get("require_stream") and not has_stream_link:
        errors.append("missing_stream_connection")

    if task.get("require_background_cam"):
        cam_sids = [sid for sid, a in step_action.items() if a == "R2R.Perception.CameraStream"]
        if not cam_sids or not any(step_map[sid].get("background") is True for sid in cam_sids):
            errors.append("camera_not_background")

    if task.get("require_result_ref"):
        refs = []
        for s in steps:
            refs.extend(_contains_ref_str(s.get("params", {})))
            refs.extend(_contains_ref_str(s.get("request", {})))
        if not refs:
            errors.append("missing_result_ref")

    if task.get("require_waits"):
        if not any(isinstance(s.get("waits"), dict) and len(s["waits"]) > 0 for s in steps):
            errors.append("missing_signal_waits")

    if task.get("require_milestone"):
        if not any(isinstance(s.get("milestone"), dict) and s["milestone"].get("enabled", True) for s in steps):
            errors.append("missing_milestone_gate")

    if task.get("require_parallel_roots"):
        roots = [sid for sid, deg in in_deg.items() if deg == 0]
        if len(roots) < 2:
            errors.append(f"not_parallel_roots:{len(roots)}")

    if task.get("require_roles"):
        roles_decl = plan.get("roles")
        role_steps = [s for s in steps if isinstance(s.get("role"), str) and s["role"]]
        if not (isinstance(roles_decl, list) and len(roles_decl) >= 2 and len({s["role"] for s in role_steps}) >= 2):
            errors.append("missing_multi_robot_roles")

    if task.get("require_service"):
        svc_steps = [s for s in steps if isinstance(s.get("service"), str) and s["service"] in services]
        if not (len(services) >= 1 and len(svc_steps) >= 1):
            errors.append("missing_service_usage")

    return len(errors) == 0, errors


def evaluate_plan_full(daemon: ValidatorDaemon, plan: dict | None, task: dict) -> dict:
    """Authoritative combined check: C++ plan_validator + contracts_digest + ground-truth semantics."""
    if not isinstance(plan, dict):
        return {
            "validator_valid": False,
            "contracts_complete": False,
            "semantics_valid": False,
            "executable_valid": False,
            "error_count": 1,
            "issues": [{"severity": "error", "code": "plan-not-json", "message": "Output is not a valid JSON object"}],
            "error_categories": ["structural_or_other"],
            "semantic_errors": ["plan_not_json"],
            "review_digests": None,
        }
    try:
        vr = daemon.validate(plan)
    except RuntimeError as exc:
        return {
            "validator_valid": False,
            "contracts_complete": False,
            "semantics_valid": False,
            "executable_valid": False,
            "error_count": 1,
            "issues": [{"severity": "error", "code": "validate-plan-exception", "message": str(exc)[:400]}],
            "error_categories": ["structural_or_other"],
            "semantic_errors": ["validate_plan_exception"],
            "review_digests": None,
        }
    v_valid = bool(vr.get("valid", False))
    cov_complete = bool(vr.get("coverage", {}).get("contracts_complete", False))
    review = vr.get("review") if isinstance(vr.get("review"), dict) else {}
    has_digests = bool(review.get("plan_digest") and review.get("contracts_digest"))
    sem_ok, sem_errs = evaluate_semantics(plan, task)
    issues = vr.get("issues", [])
    err_issues = [i for i in issues if i.get("severity") == "error"]
    cats = sorted({classify_issue_code(i.get("code", "")) for i in err_issues})
    exec_valid = v_valid and cov_complete and has_digests and sem_ok
    return {
        "validator_valid": v_valid,
        "contracts_complete": cov_complete and has_digests,
        "semantics_valid": sem_ok,
        "executable_valid": exec_valid,
        "error_count": len(err_issues),
        "issues": issues,
        "error_categories": cats,
        "semantic_errors": sem_errs,
        "review_digests": {
            "plan_digest": review.get("plan_digest"),
            "contracts_digest": review.get("contracts_digest"),
        } if has_digests else None,
    }


# ---------------------------------------------------------------------------
# OpenAI-Compatible HTTP Client (supports tool calls, JSON, extra_body)
# ---------------------------------------------------------------------------
class LLMClient:
    def __init__(self, base_url: str, api_key: str, model: str, max_tokens: int = 4096,
                 temperature: float = 0.0, timeout_s: float = 90.0, extra_body: dict | None = None):
        url = base_url.rstrip("/")
        if not url.endswith("/chat/completions"):
            url += "/chat/completions"
        self.url = url
        self.api_key = api_key
        self.model = model
        self.max_tokens = max_tokens
        self.temperature = temperature
        self.timeout_s = timeout_s
        self.extra_body = extra_body or {}
        self.opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

    def chat(self, messages: list[dict], tools: list[dict] | None = None, tool_choice: str | dict | None = None,
             json_mode: bool = False) -> dict:
        payload: dict = {
            "model": self.model,
            "messages": messages,
            "temperature": self.temperature,
            "max_tokens": self.max_tokens,
        }
        if tools:
            payload["tools"] = tools
            if tool_choice is not None:
                payload["tool_choice"] = tool_choice
        elif json_mode:
            payload["response_format"] = {"type": "json_object"}
        if self.extra_body:
            payload.update(self.extra_body)

        headers = {"Content-Type": "application/json"}
        if self.api_key and self.api_key != "EMPTY":
            headers["Authorization"] = "Bearer " + self.api_key
        data = json.dumps(payload, ensure_ascii=False).encode("utf-8")

        last_err = None
        for attempt in range(3):
            t0 = time.perf_counter()
            req = urllib.request.Request(self.url, data=data, headers=headers)
            try:
                with self.opener.open(req, timeout=self.timeout_s) as resp:
                    raw = resp.read()
                elapsed_ms = (time.perf_counter() - t0) * 1000.0
                parsed = json.loads(raw)
                choice = parsed["choices"][0]
                msg = choice["message"]
                usage = parsed.get("usage") or {}
                return {
                    "ok": True,
                    "message": msg,
                    "finish_reason": choice.get("finish_reason"),
                    "elapsed_ms": round(elapsed_ms, 2),
                    "prompt_tokens": int(usage.get("prompt_tokens", 0) or 0),
                    "completion_tokens": int(usage.get("completion_tokens", 0) or 0),
                }
            except (urllib.error.HTTPError, urllib.error.URLError, TimeoutError, OSError, KeyError, json.JSONDecodeError) as e:
                last_err = str(e)
                if isinstance(e, urllib.error.HTTPError) and e.code in (400, 401, 403, 404):
                    try:
                        last_err += " | " + e.read().decode("utf-8", errors="replace")[:300]
                    except Exception:
                        pass
                    break
                time.sleep(1.5 * (attempt + 1))
        return {
            "ok": False,
            "error": last_err or "unknown_api_error",
            "message": {},
            "elapsed_ms": 0.0,
            "prompt_tokens": 0,
            "completion_tokens": 0,
        }


def _unwrap_tool_call_envelope(obj) -> dict | None:
    """Unwrap Hermes/Qwen raw text tool-call wrappers when server lacks --tool-call-parser."""
    if isinstance(obj, list) and obj:
        for item in obj:
            unwrapped = _unwrap_tool_call_envelope(item)
            if unwrapped is not None:
                return unwrapped
        return None
    if isinstance(obj, dict):
        if obj.get("name") == "submit_plan":
            for key in ("arguments", "parameters"):
                val = obj.get(key)
                if isinstance(val, str):
                    try:
                        val = json.loads(val)
                    except json.JSONDecodeError:
                        val = None
                if isinstance(val, dict):
                    return val
        if "graph_version" in obj or "steps" in obj:
            return obj
    return None


def extract_plan_from_response(resp: dict) -> tuple[dict | None, str | None, str | None]:
    """Extract (plan_dict, tool_call_id, parse_error) from either submit_plan tool_call or JSON content."""
    if not resp.get("ok"):
        return None, None, resp.get("error", "api_error")
    msg = resp.get("message") or {}
    tcs = msg.get("tool_calls") or []
    for tc in tcs:
        fn = tc.get("function") or {}
        if fn.get("name") == "submit_plan":
            arg_str = fn.get("arguments", "")
            try:
                plan = json.loads(arg_str) if isinstance(arg_str, str) else arg_str
                if isinstance(plan, dict):
                    return plan, tc.get("id", "call_0"), None
                return None, tc.get("id", "call_0"), "submit_plan arguments is not a JSON object"
            except json.JSONDecodeError as e:
                return None, tc.get("id", "call_0"), f"invalid JSON in submit_plan arguments: {e}"
    # Fallback: parse JSON object or raw <tool_call> / [{"name":"submit_plan","parameters":...}] from message content
    content = (msg.get("content") or "").strip()
    if content:
        cleaned = re.sub(r"<think>.*?</think>", "", content, flags=re.DOTALL).strip()
        tc_match = re.search(r"<tool_call>\s*(.*?)\s*</tool_call>", cleaned, flags=re.DOTALL)
        if tc_match:
            cleaned = tc_match.group(1).strip()
        m = re.search(r"```(?:json)?\s*([\{\[].*[\}\]])\s*```", cleaned, flags=re.DOTALL)
        if m:
            cleaned = m.group(1).strip()
        elif not (cleaned.startswith("{") or cleaned.startswith("[")):
            i_obj, i_arr = cleaned.find("{"), cleaned.find("[")
            starts = [i for i in (i_obj, i_arr) if i != -1]
            if starts:
                i = min(starts)
                j = cleaned.rfind("}") if cleaned[i] == "{" else cleaned.rfind("]")
                if j > i:
                    cleaned = cleaned[i:j + 1]
        try:
            parsed = json.loads(cleaned)
        except json.JSONDecodeError as e:
            # Handle multiple concatenated JSON objects or trailing garbage via raw_decode
            try:
                parsed, _ = json.JSONDecoder().raw_decode(cleaned)
            except json.JSONDecodeError:
                return None, None, f"invalid JSON in content: {e}"
        plan = _unwrap_tool_call_envelope(parsed)
        if isinstance(plan, dict):
            return plan, None, None
        if isinstance(parsed, dict):
            return parsed, None, None
    return None, None, "no submit_plan tool call or JSON plan returned"


def build_contract_system_prompt(catalog: list[dict], json_only: bool = False) -> str:
    """Authoritative prompt projecting full capability contracts C_p (enums, bounds, ports, signals)."""
    lines = [build_capability_prompt(catalog), "", "Detailed authoritative parameter & port contracts:"]
    for spec in catalog:
        pid = spec.get("id", "")
        if pid in ("R2R.VLM.Milestone", "R2R.Core.TaskService"):
            continue
        detail = {
            "id": spec.get("primitive_reference", pid),
            "resident": bool(spec.get("resident", False)),
            "request_schema": spec.get("request_schema"),
            "inputs": spec.get("inputs", []),
            "outputs": spec.get("outputs", []),
            "waits": spec.get("waits", []),
            "emits": spec.get("emits", []),
            "result_channels": spec.get("result_channels", []),
            "execution": spec.get("execution", {}),
        }
        lines.append(json.dumps(detail, ensure_ascii=False))
    cap_block = "\n".join(lines)
    if json_only:
        intro = (
            "You are an R2R multi-robot task planner. Convert the user's goal into a valid "
            "`graph_version: 2` task plan and return ONLY the raw JSON object (no markdown, no explanation).\n"
            "Top-level JSON schema: {\"graph_version\": 2, \"roles\": [{\"id\": \"...\", \"requirements\": {}}], "
            "\"steps\": [{\"step_id\": \"...\", \"action\": \"<primitive_id>\", \"params\": {...}, "
            "\"depends_on\": [...], \"waits\": {...}, \"inputs\": {...}, \"outputs\": {...}, "
            "\"background\": true/false, \"role\": \"...\", \"retry\": {...}, \"milestone\": {...}}]}.\n\n"
        )
        outro = "- If validation fails, fix all reported issues and return ONLY the corrected raw JSON plan."
    else:
        intro = (
            "You are an R2R multi-robot task planner. Convert the user's goal into a valid "
            "`graph_version: 2` task plan and submit it by calling the `submit_plan` tool.\n\n"
        )
        outro = "- If validation fails, fix all reported issues and call `submit_plan` again."
    return (
        f"{intro}"
        f"{cap_block}\n\n"
        "Strict rules:\n"
        "- Use ONLY the primitive IDs, parameter names, enum values, numeric bounds, and port names/types declared above.\n"
        "- Always set `graph_version: 2` and assign unique `step_id` to every step.\n"
        "- For resident camera primitives (`resident: true`), ALWAYS set `background: true` when downstream steps depend on or consume its stream.\n"
        "- For data passing from an upstream step's result channel, use `{\"$ref\": \"steps.<step_id>.result.<channel>\"}` or `{\"from\": \"steps.<step_id>.result.<channel>\"}`.\n"
        "- For completion dependencies use `depends_on`; for named signal dependencies use `waits: {\"<wait_port>\": \"<upstream_step_id>.<emit_signal>\"}`.\n"
        "- For stream ports, bind matching message types via `outputs: {\"<port>\": \"<tunnel_var>\"}` and `inputs: {\"<port>\": \"<tunnel_var>\"}`.\n"
        "- For multi-robot roles, declare top-level `roles: [{\"id\": \"...\", \"requirements\": {}}]` (field name is `id`, NOT `name`) and assign `role` on steps.\n"
        "- For post-action visual milestones, set `milestone: {\"enabled\": true, \"inputs\": {\"image\": \"<existing_cam_tunnel>\"}, \"criteria\": [{\"id\": \"...\", \"description\": \"...\"}], \"on_fail\": \"fail\"}`. Milestone v1 constraints: (a) neither the milestone step nor its camera stream producer may set `role`; (b) in any plan that contains a `milestone`, ALL step dependencies across the plan must use `depends_on` (or `waits: {\"start\": \"<step_id>\"}`) referencing plain step IDs—do NOT use custom signal names (such as `grasp_done` or `step.signal`) in `waits`.\n"
        "- Never add `retry` on primitives with `execution.retry == \"never\"`.\n"
        f"{outro}"
    )


def format_assistant_msg(msg: dict) -> dict:
    out: dict = {"role": "assistant", "content": msg.get("content")}
    if msg.get("tool_calls"):
        out["tool_calls"] = msg["tool_calls"]
    return out


# ---------------------------------------------------------------------------
# Task Runner (G0 + paired G1/G2/G3)
# ---------------------------------------------------------------------------
def run_task_all_groups(
    task: dict,
    llm: LLMClient,
    daemon: ValidatorDaemon,
    contract_sys_prompt: str,
    tools: list[dict],
    k_max: int = 3,
    skip_g0: bool = False,
    tool_choice_mode: str = "forced",
    g0_json_mode: bool = True,
) -> dict:
    """Run G0 (independent) and paired G1 -> {G2, G3} for one task."""
    tid = task["id"]
    submit_only_tools = None if tool_choice_mode == "none" else [t for t in tools if t["function"]["name"] == "submit_plan"]
    tc_val: str | dict | None = (
        None if tool_choice_mode == "none"
        else ("auto" if tool_choice_mode == "auto" else {"type": "function", "function": {"name": "submit_plan"}})
    )

    # ---- G0: No-Contract (Natural Language Prompt, k=0) ----
    g0_rec = None
    if not skip_g0:
        g0_msgs = [
            {"role": "system", "content": G0_NATURAL_LANGUAGE_CAPABILITIES},
            {"role": "user", "content": f"Goal: {task['goal']}\nReturn the R2R task JSON plan."},
        ]
        g0_resp = llm.chat(g0_msgs, tools=None, json_mode=g0_json_mode)
        g0_plan, _, g0_parse_err = extract_plan_from_response(g0_resp)
        g0_eval = evaluate_plan_full(daemon, g0_plan, task)
        if g0_parse_err:
            g0_eval["parse_error"] = g0_parse_err
        g0_rec = {
            "task_id": tid, "tier": task["tier"], "group": "G0_no_contract",
            "k_used": 0,
            "pass_at_k": [g0_eval["executable_valid"]],
            "validator_pass_at_k": [g0_eval["validator_valid"]],
            "final_eval": g0_eval,
            "total_elapsed_ms": g0_resp["elapsed_ms"],
            "prompt_tokens": g0_resp["prompt_tokens"],
            "completion_tokens": g0_resp["completion_tokens"],
            "rounds": [{"k": 0, "elapsed_ms": g0_resp["elapsed_ms"], "eval": g0_eval}],
        }

    # ---- G1: Schema-Only (Pass@1, k=0) - shared starting point for paired G2 & G3 ----
    base_msgs = [
        {"role": "system", "content": contract_sys_prompt},
        {"role": "user", "content": task["goal"]},
    ]
    r0_resp = llm.chat(
        base_msgs,
        tools=submit_only_tools,
        tool_choice=tc_val,
        json_mode=(tool_choice_mode == "none" and g0_json_mode),
    )
    r0_plan, r0_tcid, r0_parse_err = extract_plan_from_response(r0_resp)
    r0_eval = evaluate_plan_full(daemon, r0_plan, task)
    if r0_parse_err:
        r0_eval["parse_error"] = r0_parse_err

    g1_rec = {
        "task_id": tid, "tier": task["tier"], "group": "G1_schema_only",
        "k_used": 0,
        "pass_at_k": [r0_eval["executable_valid"]],
        "validator_pass_at_k": [r0_eval["validator_valid"]],
        "final_eval": r0_eval,
        "total_elapsed_ms": r0_resp["elapsed_ms"],
        "prompt_tokens": r0_resp["prompt_tokens"],
        "completion_tokens": r0_resp["completion_tokens"],
        "rounds": [{"k": 0, "elapsed_ms": r0_resp["elapsed_ms"], "eval": r0_eval}],
    }

    # Helper to run repair loop k=1..k_max from shared r0 state
    def run_repair_branch(group_name: str, field_level: bool) -> dict:
        pass_at_k = [r0_eval["executable_valid"]]
        val_pass_at_k = [r0_eval["validator_valid"]]
        rounds = [{"k": 0, "elapsed_ms": r0_resp["elapsed_ms"], "eval": r0_eval}]
        total_ms = r0_resp["elapsed_ms"]
        p_toks = r0_resp["prompt_tokens"]
        c_toks = r0_resp["completion_tokens"]
        cur_eval = r0_eval
        cur_resp = r0_resp
        cur_tcid = r0_tcid
        cur_parse_err = r0_parse_err
        k_used = 0

        if cur_eval["validator_valid"]:
            # Already passed C++ validator at k=0 (no repair triggered by daemon)
            while len(pass_at_k) <= k_max:
                pass_at_k.append(pass_at_k[-1])
                val_pass_at_k.append(val_pass_at_k[-1])
            return {
                "task_id": tid, "tier": task["tier"], "group": group_name,
                "k_used": 0,
                "pass_at_k": pass_at_k,
                "validator_pass_at_k": val_pass_at_k,
                "final_eval": cur_eval,
                "total_elapsed_ms": round(total_ms, 2),
                "prompt_tokens": p_toks,
                "completion_tokens": c_toks,
                "rounds": rounds,
            }

        msgs = copy.deepcopy(base_msgs)
        for k in range(1, k_max + 1):
            k_used = k
            # Append previous assistant message + feedback message
            if cur_resp.get("ok") and cur_resp.get("message"):
                msgs.append(format_assistant_msg(cur_resp["message"]))
            if field_level:
                if cur_parse_err:
                    fb = {"validated": False, "error": cur_parse_err}
                else:
                    fb = {"validated": False, "issues": cur_eval["issues"]}
            else:
                # G2: Generic-Retry hides step_id, field path, port type & hints
                fb = {
                    "validated": False,
                    "error": "Plan validation failed: invalid graph structure, primitive references, port wiring, or parameter values. Please revise and resubmit.",
                }
            if cur_tcid:
                msgs.append({"role": "tool", "tool_call_id": cur_tcid, "content": json.dumps(fb, ensure_ascii=False)})
            else:
                resubmit_hint = (
                    "Please return ONLY the corrected raw JSON plan."
                    if tool_choice_mode == "none"
                    else "Please call submit_plan with the fixed plan."
                )
                msgs.append({"role": "user", "content": "Validation failed: " + json.dumps(fb, ensure_ascii=False) + "\n" + resubmit_hint})

            cur_resp = llm.chat(
                msgs,
                tools=submit_only_tools,
                tool_choice=tc_val,
                json_mode=(tool_choice_mode == "none" and g0_json_mode),
            )
            cur_plan, cur_tcid, cur_parse_err = extract_plan_from_response(cur_resp)
            cur_eval = evaluate_plan_full(daemon, cur_plan, task)
            if cur_parse_err:
                cur_eval["parse_error"] = cur_parse_err
            total_ms += cur_resp["elapsed_ms"]
            p_toks += cur_resp["prompt_tokens"]
            c_toks += cur_resp["completion_tokens"]
            rounds.append({"k": k, "elapsed_ms": cur_resp["elapsed_ms"], "eval": cur_eval})
            pass_at_k.append(pass_at_k[-1] or cur_eval["executable_valid"])
            val_pass_at_k.append(val_pass_at_k[-1] or cur_eval["validator_valid"])
            if cur_eval["validator_valid"]:
                break

        while len(pass_at_k) <= k_max:
            pass_at_k.append(pass_at_k[-1])
            val_pass_at_k.append(val_pass_at_k[-1])

        return {
            "task_id": tid, "tier": task["tier"], "group": group_name,
            "k_used": k_used,
            "pass_at_k": pass_at_k,
            "validator_pass_at_k": val_pass_at_k,
            "final_eval": cur_eval,
            "total_elapsed_ms": round(total_ms, 2),
            "prompt_tokens": p_toks,
            "completion_tokens": c_toks,
            "rounds": rounds,
        }

    g2_rec = run_repair_branch("G2_generic_retry", field_level=False)
    g3_rec = run_repair_branch("G3_r2r_field_repair", field_level=True)
    return {"G0": g0_rec, "G1": g1_rec, "G2": g2_rec, "G3": g3_rec}


# ---------------------------------------------------------------------------
# 4-Task Contract Drift Verification
# ---------------------------------------------------------------------------
def run_contract_drift_check(build_dir: Path, python_home: str) -> dict:
    """Verify R2R contracts_digest h_p catches 100% of catalog drift vs silent static prompt drift."""
    drift_cases = [
        {
            "id": "DRIFT_01_drink_enum_removed",
            "desc": "Remove 'latte' from BrewDrink beverage enum (replaced by 'espresso')",
            "plan": {
                "graph_version": 2,
                "steps": [
                    {"step_id": "brew", "action": "R2R.Service.BrewDrink",
                     "params": {"beverage": "latte", "cup_count": 1}},
                    {"step_id": "go", "action": "R2R.Nav.GoTo", "depends_on": "brew",
                     "params": {"destination": "lobby"}},
                ],
            },
            "mutate": lambda specs: _mutate_spec(specs, "R2R.Service.BrewDrink",
                enum_field="beverage", new_enum=["water", "espresso", "americano", "juice"]),
        },
        {
            "id": "DRIFT_02_nav_version_bump",
            "desc": "Upgrade R2R.Nav.GoTo from 1.2.0 to 2.0.0 with tightened tolerance_m bound",
            "plan": {
                "graph_version": 2,
                "steps": [
                    {"step_id": "go", "action": "R2R.Nav.GoTo",
                     "params": {"destination": "meeting_room", "tolerance_m": 0.15}},
                ],
            },
            "mutate": lambda specs: _mutate_version(specs, "R2R.Nav.GoTo", "2.0.0"),
        },
        {
            "id": "DRIFT_03_door_enum_rename",
            "desc": "Rename 'charging_bay' door_id to 'charge_gate' in Facility.DoorAccess",
            "plan": {
                "graph_version": 2,
                "steps": [
                    {"step_id": "open_bay", "action": "R2R.Facility.DoorAccess",
                     "params": {"door_id": "charging_bay", "command": "open"}},
                ],
            },
            "mutate": lambda specs: _mutate_spec(specs, "R2R.Facility.DoorAccess",
                enum_field="door_id", new_enum=["lab_gate", "warehouse_door", "charge_gate"]),
        },
        {
            "id": "DRIFT_04_port_type_changed",
            "desc": "Change CameraStream rgb output from Image to CompressedImage (port type drift)",
            "plan": {
                "graph_version": 2,
                "steps": [
                    {"step_id": "cam", "action": "R2R.Perception.CameraStream", "background": True,
                     "params": {"camera_id": "head_rgb"}, "outputs": {"rgb": "v_cam"}},
                    {"step_id": "det", "action": "R2R.Perception.DetectObject",
                     "params": {"target_class": "bottle"}, "inputs": {"image": "v_cam"}},
                ],
            },
            "mutate": lambda specs: _mutate_port_type(specs, "R2R.Perception.CameraStream", "rgb", "sensor_msgs/msg/CompressedImage"),
        },
    ]

    orig_daemon = ValidatorDaemon(build_dir, PRIMITIVE_SPECS, python_home)
    orig_daemon.start()
    results = []
    try:
        for case in drift_cases:
            # 1. Freeze review bundle under v1 catalog
            vr_v1 = orig_daemon.validate(case["plan"])
            assert vr_v1["valid"], f"Drift case {case['id']} must be valid on v1 catalog: {vr_v1}"
            d_v1_plan = vr_v1["review"]["plan_digest"]
            d_v1_contracts = vr_v1["review"]["contracts_digest"]

            # 2. Mutate catalog (simulate deployment upgrade) and validate frozen plan against new daemon
            mutated_specs = copy.deepcopy(PRIMITIVE_SPECS)
            case["mutate"](mutated_specs)
            mut_daemon = ValidatorDaemon(build_dir, mutated_specs, python_home)
            mut_daemon.start()
            try:
                vr_v2 = mut_daemon.validate(case["plan"])
                # Also attempt real inject_plan with expected_review frozen from v1
                review_rejected = False
                reject_code = None
                try:
                    mut_daemon.call("inject_plan", {
                        "plan": case["plan"],
                        "expected_review": {"plan_digest": d_v1_plan, "contracts_digest": d_v1_contracts},
                    })
                except RuntimeError as exc:
                    review_rejected = True
                    reject_code = "REVIEW_CHANGED" if "REVIEW_CHANGED" in str(exc) or "changed" in str(exc) else "VALIDATION_REJECTED"
                # A static prompt without contract sync would still emit case["plan"] (silent drift)
                v2_contracts = vr_v2.get("review", {}).get("contracts_digest") if vr_v2.get("valid") else None
                digest_changed = (v2_contracts != d_v1_contracts)
                r2r_caught = review_rejected and (not vr_v2.get("valid") or digest_changed)
                results.append({
                    "id": case["id"],
                    "desc": case["desc"],
                    "v1_contracts_digest": d_v1_contracts,
                    "v2_validator_valid": bool(vr_v2.get("valid")),
                    "v2_contracts_digest": v2_contracts,
                    "digest_changed": digest_changed,
                    "inject_with_frozen_review_rejected": review_rejected,
                    "reject_code": reject_code,
                    "r2r_caught_drift": r2r_caught,
                    "static_prompt_silent_drift": True,
                })
            finally:
                mut_daemon.close()
    finally:
        orig_daemon.close()

    caught = sum(1 for r in results if r["r2r_caught_drift"])
    return {
        "total": len(results),
        "r2r_caught": caught,
        "r2r_catch_rate_pct": round(100.0 * caught / len(results), 2),
        "static_prompt_silent_drift_rate_pct": 100.0,
        "cases": results,
    }


def _mutate_spec(specs: list[dict], pid: str, enum_field: str, new_enum: list[str]):
    for s in specs:
        if s["id"] == pid:
            for a in s.get("args", []):
                if a["name"] == enum_field:
                    a["enum"] = list(new_enum)
            if "request_schema" in s and enum_field in s["request_schema"].get("properties", {}):
                s["request_schema"]["properties"][enum_field]["enum"] = list(new_enum)


def _mutate_version(specs: list[dict], pid: str, new_ver: str):
    for s in specs:
        if s["id"] == pid:
            s["version"] = new_ver


def _mutate_port_type(specs: list[dict], pid: str, port_name: str, new_type: str):
    for s in specs:
        if s["id"] == pid:
            for p in s.get("outputs", []):
                if p["name"] == port_name:
                    p["type"] = new_type


# ---------------------------------------------------------------------------
# Summary & Report Generation
# ---------------------------------------------------------------------------
def summarize_results(records: list[dict], k_max: int, drift: dict | None) -> dict:
    groups = ("G0_no_contract", "G1_schema_only", "G2_generic_retry", "G3_r2r_field_repair")
    by_group: dict[str, list[dict]] = {g: [r for r in records if r["group"] == g] for g in groups}
    out: dict = {"groups": {}, "contract_drift": drift}

    for g, rows in by_group.items():
        if not rows:
            continue
        n = len(rows)
        ks = range(len(rows[0]["pass_at_k"]))
        exec_curve = [round(100.0 * sum(1 for r in rows if r["pass_at_k"][k]) / n, 2) for k in ks]
        val_curve = [round(100.0 * sum(1 for r in rows if r["validator_pass_at_k"][k]) / n, 2) for k in ks]
        by_tier = {}
        for tier in (1, 2, 3):
            trows = [r for r in rows if r["tier"] == tier]
            if not trows:
                continue
            tn = len(trows)
            by_tier[f"tier_{tier}"] = {
                "n": tn,
                "exec_pass_at_k_pct": [round(100.0 * sum(1 for r in trows if r["pass_at_k"][k]) / tn, 2) for k in ks],
                "validator_pass_at_k_pct": [round(100.0 * sum(1 for r in trows if r["validator_pass_at_k"][k]) / tn, 2) for k in ks],
            }
        # First-round error category breakdown
        err_cats: dict[str, int] = {}
        for r in rows:
            r0_eval = r["rounds"][0]["eval"]
            for c in r0_eval.get("error_categories", []):
                err_cats[c] = err_cats.get(c, 0) + 1
        latencies = [r["total_elapsed_ms"] for r in rows]
        repairs = [r["k_used"] for r in rows]
        p_toks = [r["prompt_tokens"] for r in rows]
        c_toks = [r["completion_tokens"] for r in rows]
        out["groups"][g] = {
            "n": n,
            "exec_pass_at_k_pct": exec_curve,
            "validator_pass_at_k_pct": val_curve,
            "by_tier": by_tier,
            "first_round_error_categories": err_cats,
            "avg_repairs": round(statistics.fmean(repairs), 3),
            "elapsed_ms_p50": round(percentile(latencies, 50), 1),
            "elapsed_ms_p95": round(percentile(latencies, 95), 1),
            "elapsed_ms_mean": round(statistics.fmean(latencies), 1),
            "avg_prompt_tokens": round(statistics.fmean(p_toks), 1),
            "avg_completion_tokens": round(statistics.fmean(c_toks), 1),
        }

    # Causal deltas
    if "G0_no_contract" in out["groups"] and "G1_schema_only" in out["groups"]:
        out["causal_deltas"] = {
            "schema_projection_gain_pp": round(
                out["groups"]["G1_schema_only"]["exec_pass_at_k_pct"][0]
                - out["groups"]["G0_no_contract"]["exec_pass_at_k_pct"][0], 2
            ),
            "field_repair_over_generic_pp": round(
                out["groups"]["G3_r2r_field_repair"]["exec_pass_at_k_pct"][-1]
                - out["groups"]["G2_generic_retry"]["exec_pass_at_k_pct"][-1], 2
            ) if ("G2_generic_retry" in out["groups"] and "G3_r2r_field_repair" in out["groups"]) else None,
            "total_harness_gain_over_g0_pp": round(
                out["groups"]["G3_r2r_field_repair"]["exec_pass_at_k_pct"][-1]
                - out["groups"]["G0_no_contract"]["exec_pass_at_k_pct"][0], 2
            ) if "G3_r2r_field_repair" in out["groups"] else None,
        }
    return out


def render_report(summary: dict, args: argparse.Namespace) -> str:
    lines = [
        f"# H1: Contract-Aware Task Planning & Field-Level Repair Report ({args.model})",
        "",
        f"- Generated: {dt.datetime.now(dt.timezone.utc).isoformat()}",
        f"- Model: `{args.model}` | Tier label: `{args.model_label}` | `temperature={args.temperature}` | `K_max={args.k_max}`",
        f"- Extra body: `{args.extra_body or '{}'}`",
        "",
        "## Valid Executable Plan Rate (%) Across Repair Rounds",
        "",
        "| Group | k=0 (Pass@1) | k=1 | k=2 | k=3 | Avg Repairs | E2E P50 / P95 (s) | Avg Tokens (in/out) |",
        "|---|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for g in ("G0_no_contract", "G1_schema_only", "G2_generic_retry", "G3_r2r_field_repair"):
        st = summary["groups"].get(g)
        if not st:
            continue
        curve = st["exec_pass_at_k_pct"]
        c_str = [f"{curve[i]:.1f}%" if i < len(curve) else "-" for i in range(4)]
        lines.append(
            f"| `{g}` | {c_str[0]} | {c_str[1]} | {c_str[2]} | {c_str[3]} | "
            f"{st['avg_repairs']:.2f} | {st['elapsed_ms_p50']/1000:.2f} / {st['elapsed_ms_p95']/1000:.2f} | "
            f"{st['avg_prompt_tokens']:.0f} / {st['avg_completion_tokens']:.0f} |"
        )

    if summary.get("causal_deltas"):
        d = summary["causal_deltas"]
        lines += [
            "",
            "## Causal Ablation Deltas",
            "",
            f"- **Pre-flight Schema Projection Gain (`G1 - G0`)**: **{d['schema_projection_gain_pp']:+.2f} pp**",
            f"- **Field-Level Repair Net Gain (`G3 - G2` @ k=3)**: **{d['field_repair_over_generic_pp']:+.2f} pp**",
            f"- **Total R2R Contract Harness Gain (`G3 - G0`)**: **{d['total_harness_gain_over_g0_pp']:+.2f} pp**",
        ]

    lines += ["", "## Breakdown by Task Tier (Final Executable Rate %)", "",
              "| Group | Tier 1 (12) | Tier 2 (12) | Tier 3 (12) |", "|---|---:|---:|---:|"]
    for g in ("G0_no_contract", "G1_schema_only", "G2_generic_retry", "G3_r2r_field_repair"):
        st = summary["groups"].get(g)
        if not st:
            continue
        t1 = st["by_tier"].get("tier_1", {}).get("exec_pass_at_k_pct", [0])[-1]
        t2 = st["by_tier"].get("tier_2", {}).get("exec_pass_at_k_pct", [0])[-1]
        t3 = st["by_tier"].get("tier_3", {}).get("exec_pass_at_k_pct", [0])[-1]
        lines.append(f"| `{g}` | {t1:.1f}% | {t2:.1f}% | {t3:.1f}% |")

    if summary.get("contract_drift"):
        dr = summary["contract_drift"]
        lines += [
            "",
            "## Contract Drift Verification (4 Cases)",
            "",
            f"- R2R `contracts_digest` ($h_p$) Drift Catch Rate: **{dr['r2r_caught']}/{dr['total']} ({dr['r2r_catch_rate_pct']:.1f}%)**",
            f"- Static No-Contract Prompt Silent Drift Rate: **{dr['static_prompt_silent_drift_rate_pct']:.1f}%**",
        ]
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=REPO / "build")
    parser.add_argument("--endpoint", required=True, help="OpenAI-compatible base URL or /chat/completions")
    parser.add_argument("--model", required=True)
    parser.add_argument("--model-label", default="")
    parser.add_argument("--key-file", type=Path, default=None)
    parser.add_argument("--api-key", default="EMPTY")
    parser.add_argument("--temperature", type=float, default=0.0)
    parser.add_argument("--max-tokens", type=int, default=4096)
    parser.add_argument("--k-max", type=int, default=3)
    parser.add_argument("--extra-body", default="")
    parser.add_argument("--tool-choice", default="forced", choices=["forced", "auto", "none"],
                        help="'forced' forces submit_plan tool_choice; 'auto' avoids xgrammar strict-schema 400 on vLLM/SGLang; 'none' omits tools and requests raw JSON plan (for servers without tool-calling)")
    parser.add_argument("--no-json-mode", action="store_true",
                        help="Disable response_format=json_object on G0 so thinking models can emit <think>...</think> before JSON")
    parser.add_argument("--concurrency", type=int, default=4)
    parser.add_argument("--timeout", type=float, default=90.0, help="Per-request HTTP timeout in seconds")
    parser.add_argument("--resume", action="store_true", help="Resume from existing raw_runs.jsonl in --out, skipping completed task_ids")
    parser.add_argument("--tasks", nargs="*", default=None, help="Optional subset of task IDs")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--python-home", default="/usr/local")
    parser.add_argument("--skip-drift", action="store_true")
    args = parser.parse_args()

    if not args.model_label:
        args.model_label = args.model
    api_key = args.key_file.read_text().strip() if args.key_file else args.api_key
    extra_body = json.loads(args.extra_body) if args.extra_body else None

    args.build = args.build.resolve()
    args.out.mkdir(parents=True, exist_ok=True)

    selected = [t for t in TASKS if not args.tasks or t["id"] in args.tasks]
    raw_path = args.out / "raw_runs.jsonl"
    records: list[dict] = []
    done_ids: set[str] = set()
    if args.resume and raw_path.exists():
        by_tid: dict[str, list[dict]] = {}
        for line in raw_path.read_text(encoding="utf-8").splitlines():
            if not line.strip():
                continue
            rec = json.loads(line)
            by_tid.setdefault(rec["task_id"], []).append(rec)
        for tid, rlist in by_tid.items():
            if len({r["group"] for r in rlist}) >= 4:
                done_ids.add(tid)
                records.extend(rlist)
        selected = [t for t in selected if t["id"] not in done_ids]
        print(f"[H1] Resuming: {len(done_ids)} completed tasks loaded, {len(selected)} remaining", flush=True)
    print(f"[H1] Model={args.model} | tasks={len(selected)} | K_max={args.k_max} | concurrency={args.concurrency} | timeout={args.timeout}s", flush=True)

    daemon = ValidatorDaemon(args.build, PRIMITIVE_SPECS, args.python_home)
    daemon.start()
    t0 = time.monotonic()
    try:
        catalog, authoring_schema = daemon.export_catalog()
        tools = build_tools(catalog, authoring_schema=authoring_schema)
        contract_sys_prompt = build_contract_system_prompt(catalog, json_only=(args.tool_choice == "none"))
        llm = LLMClient(
            args.endpoint, api_key, args.model, max_tokens=args.max_tokens,
            temperature=args.temperature, timeout_s=args.timeout, extra_body=extra_body,
        )

        # Rewrite raw_runs.jsonl cleanly with preserved completed tasks before appending remaining tasks
        with raw_path.open("w", encoding="utf-8") as raw_out:
            for rec in records:
                raw_out.write(json.dumps(rec, ensure_ascii=False) + "\n")
            raw_out.flush()
            with ThreadPoolExecutor(max_workers=args.concurrency) as pool:
                futs = {
                    pool.submit(
                        run_task_all_groups, task, llm, daemon, contract_sys_prompt, tools,
                        args.k_max, False, args.tool_choice, not args.no_json_mode
                    ): task
                    for task in selected
                }
                done = len(done_ids)
                total_n = len(done_ids) + len(selected)
                for fut in as_completed(futs):
                    task = futs[fut]
                    res_map = fut.result()
                    done += 1
                    for key in ("G0", "G1", "G2", "G3"):
                        rec = res_map[key]
                        if rec is not None:
                            records.append(rec)
                            raw_out.write(json.dumps(rec, ensure_ascii=False) + "\n")
                    raw_out.flush()
                    g0_ok = res_map["G0"]["pass_at_k"][0]
                    g1_ok = res_map["G1"]["pass_at_k"][0]
                    g2_ok = res_map["G2"]["pass_at_k"][-1]
                    g3_ok = res_map["G3"]["pass_at_k"][-1]
                    g3_k = res_map["G3"]["k_used"]
                    print(f"  [{done:02d}/{total_n}] {task['id']:38s} | "
                          f"G0={int(g0_ok)} G1={int(g1_ok)} G2={int(g2_ok)} G3={int(g3_ok)}(k={g3_k})", flush=True)
    finally:
        daemon.close()

    drift = None if args.skip_drift else run_contract_drift_check(args.build, args.python_home)
    summary = summarize_results(records, args.k_max, drift)
    (args.out / "summary.json").write_text(json.dumps(summary, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

    # Sanitize endpoint host for manifest
    sanitized_endpoint = re.sub(r"://[^/@]+@", "://[REDACTED]@", args.endpoint)
    elapsed_s = round(time.monotonic() - t0, 2)
    manifest = {
        "experiment": "H1_plan_repair",
        "created_at": dt.datetime.now(dt.timezone.utc).isoformat(),
        "elapsed_s": elapsed_s,
        "host": platform.platform(),
        "python": sys.version,
        "r2r_git_commit": git_commit(REPO),
        "workspace_git_commit": git_commit(REPO.parent),
        "daemon_binary": str(args.build / "bin/r2r_daemon"),
        "daemon_sha256": sha256_file(args.build / "bin/r2r_daemon"),
        "model": {
            "id": args.model,
            "label": args.model_label,
            "endpoint": sanitized_endpoint,
            "temperature": args.temperature,
            "max_tokens": args.max_tokens,
            "extra_body": extra_body or {},
        },
        "params": {
            "num_tasks": len(done_ids) + len(selected),
            "k_max": args.k_max,
            "num_primitives": len(PRIMITIVE_SPECS),
            "concurrency": args.concurrency,
            "timeout_s": args.timeout,
        },
    }
    (args.out / "manifest.json").write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    report = render_report(summary, args)
    (args.out / "REPORT.md").write_text(report, encoding="utf-8")
    print(f"[H1] Done in {elapsed_s}s. Saved to {args.out}", flush=True)
    print(report, flush=True)


if __name__ == "__main__":
    main()
