"""ROS2 CDR → R2R-line byte conversion (not dependent on rclpy / Zenoh, detectable)

R2R line: R2RM frame or old nudity bytes;
ROS Online: XCDR1 Sequenced Messages (with 4 bytes headers).

The speed path is byte straight: the R2RM frame + CDR LE + no @r2r.blob quotes the payload is the byte on the ROS line;
Inverse equivalence, the ROS CDR directs a layer of R2RM headers. Decoding is only possible if:
  - R2R-side is the JSON encoder frame / the old format nudity byte / with @r2r.blob quote (to pull back the data first)
  - ROS → R2R message with ultra-threshold @r2r.blob fields (to move in the sidewalk)
"""

import collections
import hashlib
import time
import threading

from r2r.msg import frame, port
from r2r.msg.codec import CDR_LE_HEADER, decode_cdr, encode_cdr
from r2r.msg.registry import normalize_type_name


class BridgeDrop(Exception):
    """This message is not forwarded (type does not match / damage / blob pull failed) because of str(e)"""


def blob_paths(registry, type_name, _seen=None):
    """Type of field with @r2r.blob exists (regression). Use to determine whether ROS→R2R needs to be decoded."""
    _seen = _seen or set()
    if type_name in _seen:
        return False
    _seen.add(type_name)
    for f in registry.get(type_name).fields:
        if f.type.is_primitive:
            if f.annotations.get("blob") and f.type.array in ("unbounded", "bounded"):
                return True
        elif blob_paths(registry, f.type.base, _seen):
            return True
    return False


class Converter(object):
    """A two-way converter for mapping (a type)"""

    def __init__(self, type_name, registry, check_mode="strict"):
        self.type_name = normalize_type_name(type_name)[0]
        self.registry = registry
        self.check_mode = check_mode
        self.pt = port.PortType(self.type_name)
        if not self.pt.known:
            raise ValueError("R2R 注册表里没有类型 %s" % type_name)
        self.type_hash = registry.type_hash_bytes(self.type_name)
        self.has_blob = blob_paths(registry, self.type_name)
        self._seq = 0
        self.stats = collections.Counter()

    # ---- R2R → ROS ----
    def r2r_to_ros(self, raw):
        """R2R line byte ROS CDR byte. Do not forward to BridgeDrop."""
        try:
            if self.check_mode == "off":
                hdr, ok, err = frame.parse(raw), True, ""
            else:
                hdr, ok, err = port.check_incoming(self.pt, raw)
            if not ok:
                if self.check_mode == "strict":
                    raise BridgeDrop(err)
                self.stats["type_warn"] += 1
                # A malformed frame must also be rejected in warn mode.
                if hdr is None:
                    raise BridgeDrop(err)
        except frame.FrameError as e:
            raise BridgeDrop("损坏的 R2RM 帧: %s" % e)
        if hdr is None:
            # Old format (JSON text / raw bytes): parsing by map type
            try:
                msg = port.to_message(self.pt, raw)
            except Exception as e:  # noqa: BLE001
                raise BridgeDrop("旧格式数据无法解析为 %s: %s" % (self.type_name, e))
            try:
                out = encode_cdr(self.type_name, msg, self.registry)
            except Exception as e:  # noqa: BLE001
                raise BridgeDrop("旧格式数据不符合 %s: %s" % (self.type_name, e))
            self.stats["legacy"] += 1
            return out
        body = frame.payload(raw, hdr)
        if (hdr.encoding == frame.ENC_CDR and not hdr.blobrefs
                and bytes(body[:4]) == CDR_LE_HEADER
                and normalize_type_name(hdr.type_name)[0] == self.type_name):
            self.stats["passthrough"] += 1
            return bytes(body)
        try:
            msg = port.decode_frame(hdr, raw)  # Includes @r2r.blob extraction and sha256 verification
            out = encode_cdr(self.type_name, msg, self.registry)
        except Exception as e:  # The wrong type frame in noqa: BLE001 - warn mode is blocked here.
            raise BridgeDrop("无法转成 %s: %s" % (self.type_name, e))
        self.stats["reencoded"] += 1
        return out

    # ---- ROS → R2R ----
    def ros_to_r2r(self, cdr):
        """ROS CDR byte →R2RM frame (CDR encoding, with seq/stamp)"""
        seq = self._seq
        self._seq += 1
        limit = port.blob_threshold()
        if self.has_blob and limit and len(cdr) > limit:
            try:
                msg = decode_cdr(self.type_name, cdr, self.registry)
                out = port.encode_for_port(self.pt, msg, self.type_name, seq=seq)
            except Exception as e:  # noqa: BLE001
                raise BridgeDrop("ROS 消息不符合 %s: %s" % (self.type_name, e))
            if frame.parse(out).blobrefs:
                self.stats["blob_out"] += 1
            return out
        if bytes(cdr[:4]) != CDR_LE_HEADER:
            # Large end or other cover: regularize into LE, R2R side only LE
            try:
                cdr = encode_cdr(self.type_name, decode_cdr(self.type_name, cdr, self.registry), self.registry)
            except Exception as e:  # noqa: BLE001
                raise BridgeDrop("无法解析 ROS 数据: %s" % e)
        self.stats["passthrough"] += 1
        return frame.build(self.type_name, cdr, frame.ENC_CDR, self.type_hash, seq)


class EchoGuard(object):
    """Bounded, counted suppression of recently forwarded payloads.

    Content matching cannot distinguish an external identical publication from
    a local echo. Each mark suppresses at most one delivery within the TTL.
    """

    def __init__(self, ttl_s=2.0, max_entries=4096):
        self.ttl = ttl_s
        self.max = max_entries
        self._seen = collections.OrderedDict()
        self._by_digest = {}
        self._serial = 0
        self._lock = threading.Lock()

    @staticmethod
    def _digest(data):
        return hashlib.blake2b(data, digest_size=16).digest()

    def _remove(self, token):
        item = self._seen.pop(token, None)
        if item is not None:
            digest, _ = item
            tokens = self._by_digest[digest]
            tokens.pop(token, None)
            if not tokens:
                del self._by_digest[digest]

    def _expire(self, now):
        while self._seen:
            token, (_, stamp) = next(iter(self._seen.items()))
            if now - stamp <= self.ttl:
                break
            self._remove(token)

    def mark(self, data):
        digest = self._digest(data)
        with self._lock:
            now = time.monotonic()
            self._expire(now)
            self._serial += 1
            token = self._serial
            self._seen[token] = digest, now
            self._by_digest.setdefault(digest, collections.OrderedDict())[token] = None
            while len(self._seen) > self.max:
                self._remove(next(iter(self._seen)))
            return token

    def discard(self, token):
        with self._lock:
            self._remove(token)

    def is_echo(self, data):
        digest = self._digest(data)
        with self._lock:
            self._expire(time.monotonic())
            tokens = self._by_digest.get(digest)
            if not tokens:
                return False
            self._remove(next(iter(tokens)))
            return True
