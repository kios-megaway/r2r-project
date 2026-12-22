"""Bounded per-stream IoU tracking and polygon occupancy; no identity recognition."""

from __future__ import annotations
from copy import deepcopy
import uuid
from .contract import scene, digest, identity, number, check, validate_vision_result


def inside(point, polygon):
    x, y = point
    result = False
    for a, b in zip(polygon, polygon[1:] + polygon[:1]):
        ax, ay = a
        bx, by = b
        if (
            abs((bx - ax) * (y - ay) - (by - ay) * (x - ax)) < 1e-9
            and min(ax, bx) - 1e-9 <= x <= max(ax, bx) + 1e-9
            and min(ay, by) - 1e-9 <= y <= max(ay, by) + 1e-9
        ):
            return True
        if (ay > y) != (by > y) and x < (bx - ax) * (y - ay) / (by - ay) + ax:
            result = not result
    return result


def iou(a, b):
    overlap = max(
        0, min(a["x"] + a["width"], b["x"] + b["width"]) - max(a["x"], b["x"])
    ) * max(0, min(a["y"] + a["height"], b["y"] + b["height"]) - max(a["y"], b["y"]))
    return overlap / max(
        a["width"] * a["height"] + b["width"] * b["height"] - overlap, 1e-12
    )


class VisualAnalytics:
    def __init__(self):
        self.streams = {}

    def reset(self, stream_id):
        for key in list(self.streams):
            if key[1] == stream_id:
                del self.streams[key]

    def process(self, algorithm_id, available, detections, analysis):
        check(
            isinstance(analysis, dict)
            and set(analysis) == {"scene", "streamId", "sequence", "sampledAt"},
            "Visual analysis requires scene and stream provenance",
        )
        config = scene(analysis["scene"], available)
        sid = analysis["streamId"]
        sequence = analysis["sequence"]
        stamp = analysis["sampledAt"]
        check(
            identity(sid)
            and type(sequence) is int
            and sequence >= 0
            and number(stamp, 0, 1e12),
            "Invalid visual frame provenance",
        )
        key = (algorithm_id, sid)
        config_hash = digest(config)
        old = self.streams.get(key)
        if old:
            check(
                sequence > old["sequence"] and stamp > old["stamp"],
                "Duplicate/out-of-order visual frame; state unchanged",
            )
        reset = (
            "NEW_STREAM"
            if old is None
            else (
                "CONFIG_CHANGED"
                if old["hash"] != config_hash
                else "FRAME_GAP"
                if stamp - old["stamp"] > config["maxGapSeconds"]
                else None
            )
        )
        if reset:
            check(
                old is not None or len(self.streams) < 64,
                "Visual stream capacity reached; stop unused streams",
            )
            state = {
                "hash": config_hash,
                "tracks": {},
                "regions": {},
                "epoch": uuid.uuid4().hex[:12],
                "next": 0,
            }
        else:
            state = deepcopy(old)
        events = []

        def event(kind, region, track=None):
            events.append(
                {
                    "id": digest([state["epoch"], sid, sequence, region, kind, track])[
                        :32
                    ],
                    "type": kind,
                    "regionId": region,
                    "trackId": track,
                }
            )

        objects = [
            {
                "classId": d["class_id"],
                "label": d["label"],
                "confidence": d["confidence"],
                "box": dict(d["box"]),
                **({"mask": d["mask"]} if "mask" in d else {}),
            }
            for d in detections
        ]
        if config["tracking"]:
            tracks = state["tracks"]
            # Same class, one-to-one greedy IoU; explicitly a lightweight baseline.
            candidates = sorted(
                (
                    (iou(t["box"], o["box"]), tid, i)
                    for tid, t in tracks.items()
                    for i, o in enumerate(objects)
                    if t["classId"] == o["classId"]
                    and stamp - t["stamp"] <= config["maxGapSeconds"]
                ),
                reverse=True,
            )
            assigned = set()
            used = set()
            for score, tid, index in candidates:
                if score < 0.2:
                    break
                if tid in used or index in assigned:
                    continue
                objects[index]["trackId"] = tid
                used.add(tid)
                assigned.add(index)
            for o in objects:
                if "trackId" not in o:
                    state["next"] += 1
                    o["trackId"] = "t_" + state["epoch"] + "_" + str(state["next"])
                tracks[o["trackId"]] = {
                    "box": o["box"],
                    "classId": o["classId"],
                    "stamp": stamp,
                }
            state["tracks"] = {
                k: v
                for k, v in tracks.items()
                if stamp - v["stamp"] <= config["maxGapSeconds"]
            }
            check(len(state["tracks"]) <= 1000, "Tracking capacity exceeded")
        results = []
        for region in config["regions"]:
            rid = region["id"]
            prior = state["regions"].setdefault(
                rid,
                {
                    "targets": {},
                    "entered": 0,
                    "exited": 0,
                    "since": None,
                    "alarming": False,
                },
            )
            current = set()
            dwell = 0.0
            hits = []
            for o in objects:
                b = o["box"]
                point = (
                    b["x"] + b["width"] / 2,
                    b["y"]
                    + b["height"] * (1 if region["anchor"] == "BOTTOM_CENTER" else 0.5),
                )
                belongs = inside(point, region["polygon"])
                tid = o.get("trackId")
                if belongs:
                    hits.append(o)
                if tid:
                    current.add(tid)
                    prev = prior["targets"].get(tid)
                    if belongs:
                        # The first observed presence establishes a baseline, not an entry.
                        if (
                            prev
                            and not prev["inside"]
                            and "CROSSING" in config["features"]
                        ):
                            prior["entered"] += 1
                            event("ENTER", rid, tid)
                        since = prev["since"] if prev and prev["inside"] else stamp
                        elapsed = stamp - since
                        dwell = max(dwell, elapsed)
                        emitted = prev["emitted"] if prev and prev["inside"] else False
                        if (
                            "DWELL" in config["features"]
                            and elapsed >= region["dwellSeconds"]
                            and not emitted
                        ):
                            event("DWELL", rid, tid)
                            emitted = True
                        prior["targets"][tid] = {
                            "inside": True,
                            "since": since,
                            "stamp": stamp,
                            "emitted": emitted,
                        }
                    else:
                        if prev and prev["inside"] and "CROSSING" in config["features"]:
                            prior["exited"] += 1
                            event("EXIT", rid, tid)
                        prior["targets"][tid] = {
                            "inside": False,
                            "since": stamp,
                            "stamp": stamp,
                            "emitted": False,
                        }
            # Missing detections are unknown, not an observed EXIT.
            prior["targets"] = {
                k: v
                for k, v in prior["targets"].items()
                if stamp - v["stamp"] <= config["maxGapSeconds"]
            }
            condition = (
                "COUNT" in config["features"] and len(hits) >= region["countThreshold"]
            ) or ("DWELL" in config["features"] and dwell >= region["dwellSeconds"])
            prior["since"] = (
                (prior["since"] if prior["since"] is not None else stamp)
                if condition
                else None
            )
            alarming = condition and stamp - prior["since"] >= region["holdSeconds"]
            if alarming != prior["alarming"]:
                event("ALARM" if alarming else "RECOVERY", rid)
            prior["alarming"] = bool(alarming)
            results.append(
                {
                    "regionId": rid,
                    "count": len(hits),
                    "entered": prior["entered"],
                    "exited": prior["exited"],
                    "maxDwellSeconds": round(dwell, 3),
                    "conditionMet": bool(condition),
                    "alarming": bool(alarming),
                }
            )
        value = {
            "schemaVersion": "linconav.vision-result.v1",
            "capabilities": available,
            "configSha256": config_hash,
            "streamId": sid,
            "sequence": sequence,
            "sampledAt": stamp,
            "resetReason": reset,
            "objects": objects,
            "regions": results,
            "events": events,
        }
        validate_vision_result(value)
        state.update(sequence=sequence, stamp=stamp)
        self.streams[key] = state
        return value
