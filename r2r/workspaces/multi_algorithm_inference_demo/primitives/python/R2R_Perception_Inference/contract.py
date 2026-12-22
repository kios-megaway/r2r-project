"""Bounded, stdlib-only visual capability and scene contract. Vendored in backend/R2R."""

from __future__ import annotations
import hashlib
import json
import math
import re

FEATURES = {"COUNT", "CROSSING", "DWELL"}


def check(condition, message):
    if not condition:
        raise ValueError(message)


def number(value, low, high):
    return type(value) in (float, int) and math.isfinite(value) and low <= value <= high


def identity(value):
    return (
        isinstance(value, str)
        and re.fullmatch(r"[A-Za-z0-9_-]{1,64}", value) is not None
    )


def digest(value):
    return hashlib.sha256(
        json.dumps(
            value, sort_keys=True, separators=(",", ":"), allow_nan=False
        ).encode()
    ).hexdigest()


def capabilities(value):
    check(
        isinstance(value, dict) and set(value) == {"mode", "tracking", "features"},
        "Invalid visual capability fields",
    )
    check(
        value["mode"] in ("DETECT", "INSTANCE_SEGMENT"),
        "Unsupported visual model adapter",
    )
    check(type(value["tracking"]) is bool, "tracking must be boolean")
    features = value["features"]
    check(
        isinstance(features, list)
        and len(features) <= 3
        and all(type(x) is str and x in FEATURES for x in features)
        and len(set(features)) == len(features),
        "Unsupported/duplicate visual features",
    )
    check(
        not ({"CROSSING", "DWELL"} & set(features)) or value["tracking"],
        "CROSSING/DWELL require tracking",
    )
    return value


def cross(a, b, c):
    return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])


def polygon(points):
    check(
        isinstance(points, list) and 3 <= len(points) <= 32,
        "A region needs 3..32 vertices",
    )
    check(
        all(
            isinstance(p, list) and len(p) == 2 and all(number(v, 0, 1) for v in p)
            for p in points
        ),
        "Region coordinates must be normalized",
    )
    check(len({tuple(p) for p in points}) == len(points), "Duplicate region vertex")
    area = sum(
        a[0] * b[1] - b[0] * a[1] for a, b in zip(points, points[1:] + points[:1])
    )
    check(abs(area) > 1e-7, "Region area must be positive")
    edges = list(zip(points, points[1:] + points[:1]))
    for i, (a, b) in enumerate(edges):
        for j, (c, d) in enumerate(edges):
            if j <= i or j == i + 1 or (i == 0 and j == len(edges) - 1):
                continue
            # Conservative: reject intersections and nonadjacent collinear touches.
            check(
                not (
                    cross(a, b, c) * cross(a, b, d) <= 0
                    and cross(c, d, a) * cross(c, d, b) <= 0
                    and max(min(a[0], b[0]), min(c[0], d[0]))
                    <= min(max(a[0], b[0]), max(c[0], d[0]))
                    and max(min(a[1], b[1]), min(c[1], d[1]))
                    <= min(max(a[1], b[1]), max(c[1], d[1]))
                ),
                "Region must not self-intersect",
            )
    return points


def scene(value, available=None):
    check(
        isinstance(value, dict)
        and set(value)
        == {"schemaVersion", "tracking", "features", "regions", "maxGapSeconds"},
        "Invalid visual scene fields",
    )
    check(
        value["schemaVersion"] == "linconav.vision-scene.v1",
        "Unsupported visual scene schema",
    )
    capabilities(
        {
            "mode": (available or {}).get("mode", "DETECT"),
            "tracking": value["tracking"],
            "features": value["features"],
        }
    )
    check(number(value["maxGapSeconds"], 0.1, 30), "Frame gap must be 0.1..30 seconds")
    if available is not None:
        capabilities(available)
        check(
            not value["tracking"] or available["tracking"],
            "Package does not support tracking",
        )
        check(
            set(value["features"]) <= set(available["features"]),
            "Package does not support requested features",
        )
    regions = value["regions"]
    check(
        isinstance(regions, list) and len(regions) <= 4, "At most four visual regions"
    )
    seen = set()
    for r in regions:
        check(
            isinstance(r, dict)
            and set(r)
            == {
                "id",
                "name",
                "polygon",
                "anchor",
                "countThreshold",
                "holdSeconds",
                "dwellSeconds",
            },
            "Invalid region fields",
        )
        check(identity(r["id"]) and r["id"] not in seen, "Invalid/duplicate region id")
        seen.add(r["id"])
        check(
            isinstance(r["name"], str) and 1 <= len(r["name"]) <= 60,
            "Invalid region name",
        )
        polygon(r["polygon"])
        check(r["anchor"] in ("BOTTOM_CENTER", "CENTER"), "Unsupported region anchor")
        check(
            type(r["countThreshold"]) is int and 1 <= r["countThreshold"] <= 100,
            "Count threshold must be 1..100",
        )
        check(
            number(r["holdSeconds"], 0, 3600) and number(r["dwellSeconds"], 0.1, 86400),
            "Invalid region duration",
        )
    check(not value["features"] or regions, "Region features require a region")
    return value


def validate_vision_result(value):
    check(
        isinstance(value, dict)
        and set(value)
        == {
            "schemaVersion",
            "capabilities",
            "configSha256",
            "streamId",
            "sequence",
            "sampledAt",
            "resetReason",
            "objects",
            "regions",
            "events",
        },
        "Invalid vision result fields",
    )
    check(
        value["schemaVersion"] == "linconav.vision-result.v1",
        "Unsupported vision result schema",
    )
    capabilities(value["capabilities"])
    check(
        isinstance(value["configSha256"], str)
        and re.fullmatch(r"[a-f0-9]{64}", value["configSha256"]),
        "Invalid scene digest",
    )
    check(
        identity(value["streamId"])
        and type(value["sequence"]) is int
        and value["sequence"] >= 0
        and number(value["sampledAt"], 0, 1e12),
        "Invalid stream provenance",
    )
    check(
        value["resetReason"] in (None, "NEW_STREAM", "FRAME_GAP", "CONFIG_CHANGED"),
        "Invalid reset reason",
    )
    check(
        isinstance(value["objects"], list) and len(value["objects"]) <= 100,
        "Too many objects",
    )
    for o in value["objects"]:
        check(
            isinstance(o, dict)
            and set(o) <= {"classId", "label", "confidence", "box", "trackId", "mask"}
            and {"classId", "label", "confidence", "box"} <= set(o),
            "Invalid object fields",
        )
        check(
            type(o["classId"]) is int
            and o["classId"] >= 0
            and isinstance(o["label"], str)
            and 1 <= len(o["label"]) <= 100
            and number(o["confidence"], 0, 1),
            "Invalid object identity",
        )
        b = o["box"]
        check(
            isinstance(b, dict)
            and set(b) == {"x", "y", "width", "height"}
            and all(number(x, 0, 1) for x in b.values())
            and b["width"] > 0
            and b["height"] > 0
            and b["x"] + b["width"] <= 1
            and b["y"] + b["height"] <= 1,
            "Invalid object box",
        )
        check("trackId" not in o or identity(o["trackId"]), "Invalid track id")
        if "mask" in o:
            m = o["mask"]
            check(
                isinstance(m, dict)
                and set(m) == {"encoding", "width", "height", "counts"}
                and m["encoding"] == "RLE"
                and m["width"] == 32
                and m["height"] == 32,
                "Invalid mask encoding",
            )
            check(
                isinstance(m["counts"], list)
                and 1 <= len(m["counts"]) <= 1025
                and all(type(n) is int and 0 <= n <= 1024 for n in m["counts"])
                and sum(m["counts"]) == 1024,
                "Invalid mask runs",
            )
    track_ids = [o["trackId"] for o in value["objects"] if "trackId" in o]
    check(len(track_ids) == len(set(track_ids)), "Duplicate track ids")
    check(
        all(
            ("mask" in o) == (value["capabilities"]["mode"] == "INSTANCE_SEGMENT")
            for o in value["objects"]
        ),
        "Mask does not match selected adapter",
    )
    check(
        isinstance(value["regions"], list) and len(value["regions"]) <= 4,
        "Too many regions",
    )
    for r in value["regions"]:
        check(
            isinstance(r, dict)
            and set(r)
            == {
                "regionId",
                "count",
                "entered",
                "exited",
                "maxDwellSeconds",
                "conditionMet",
                "alarming",
            }
            and identity(r["regionId"]),
            "Invalid region result",
        )
        check(
            all(
                type(r[k]) is int and 0 <= r[k] <= 1e9
                for k in ("count", "entered", "exited")
            )
            and number(r["maxDwellSeconds"], 0, 1e9)
            and type(r["conditionMet"]) is bool
            and type(r["alarming"]) is bool,
            "Invalid region metrics",
        )
    region_ids = [r["regionId"] for r in value["regions"]]
    check(len(region_ids) == len(set(region_ids)), "Duplicate region result")
    check(
        all(r["count"] <= len(value["objects"]) for r in value["regions"]),
        "Region count exceeds detected objects",
    )
    check(
        isinstance(value["events"], list) and len(value["events"]) <= 200,
        "Too many events",
    )
    for e in value["events"]:
        check(
            isinstance(e, dict)
            and set(e) == {"id", "type", "regionId", "trackId"}
            and identity(e["id"])
            and identity(e["regionId"])
            and (e["trackId"] is None or identity(e["trackId"]))
            and e["type"] in ("ENTER", "EXIT", "DWELL", "ALARM", "RECOVERY"),
            "Invalid visual event",
        )
    check(
        len({e["id"] for e in value["events"]}) == len(value["events"]),
        "Duplicate event ids",
    )
    check(
        all(e["regionId"] in region_ids for e in value["events"]),
        "Event references unknown region",
    )
    check(
        all(
            e["type"] not in ("ENTER", "EXIT")
            or "CROSSING" in value["capabilities"]["features"]
            for e in value["events"]
        ),
        "Crossing event not enabled by package",
    )
    check(
        all(
            e["type"] != "DWELL" or "DWELL" in value["capabilities"]["features"]
            for e in value["events"]
        ),
        "Dwell event not enabled by package",
    )
    check(
        len(json.dumps(value, separators=(",", ":"), allow_nan=False).encode())
        <= 48000,
        "Visual result exceeds transport budget",
    )
    return value


def runtime_capabilities():
    import platform

    return {
        "primitiveId": "R2R.Perception.Inference",
        "primitiveVersion": "0.3.0",
        "r2rApi": "0.3.0",
        "architecture": platform.machine(),
        "modes": ["DETECT", "INSTANCE_SEGMENT"],
        "tracking": True,
        "features": ["COUNT", "CROSSING", "DWELL"],
    }
