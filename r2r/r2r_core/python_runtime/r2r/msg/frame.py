"""Build and parse R2RM frames containing message metadata and payload bytes.

parse() returns None for legacy unframed bytes. Recognizable but damaged R2RM
frames raise FrameError."""

import collections
import struct
import time

MAGIC = b"R2RM"
VERSION = 1
VERSION_BLOBREF = 2
ENC_CDR, ENC_JSON, ENC_RAW = 1, 2, 3
ENCODINGS = {"cdr": ENC_CDR, "json": ENC_JSON, "raw": ENC_RAW}
ENCODING_NAMES = {v: k for k, v in ENCODINGS.items()}
FLAG_STAMP = 1
FLAG_BLOBREF = 2
ZERO_HASH = b"\x00" * 32


class FrameError(ValueError):
    pass


# path: Field path (e.g. "data", "audio.data"); key: Zenoh key by blob end of production
BlobRefEntry = collections.namedtuple("BlobRefEntry", "path size sha256 key")


class FrameHeader(object):
    __slots__ = ("encoding", "type_hash", "type_name", "seq", "stamp_ns", "payload_offset", "blobrefs")

    def __init__(self, encoding, type_hash, type_name, seq=None, stamp_ns=None, payload_offset=0, blobrefs=()):
        self.encoding = encoding
        self.type_hash = type_hash
        self.type_name = type_name
        self.seq = seq
        self.stamp_ns = stamp_ns
        self.payload_offset = payload_offset
        self.blobrefs = tuple(blobrefs)

    @property
    def encoding_name(self):
        return ENCODING_NAMES.get(self.encoding, "unknown")

    @property
    def has_hash(self):
        return self.type_hash != ZERO_HASH

    def __repr__(self):
        return "FrameHeader(%s, %s, seq=%s)" % (self.type_name, self.encoding_name, self.seq)


def build(type_name, payload, encoding=ENC_CDR, type_hash=None, seq=None, stamp_ns=None, blobrefs=None):
    """Build a frame; optional seq/stamp and blob references extend its header."""
    name = type_name.encode("utf-8")
    if len(name) > 0xFFFF:
        raise FrameError("type_name 过长")
    h = type_hash or ZERO_HASH
    if len(h) != 32:
        raise FrameError("type_hash 必须 32 字节")
    flags = (FLAG_STAMP if seq is not None else 0) | (FLAG_BLOBREF if blobrefs else 0)
    head = bytearray(MAGIC)
    head += struct.pack("<BBH", VERSION_BLOBREF if blobrefs else VERSION, encoding, flags)
    head += h
    head += struct.pack("<H", len(name))
    head += name
    head += b"\x00" * ((-len(head)) % 8)
    if flags & FLAG_STAMP:
        head += struct.pack("<Qq", seq, stamp_ns if stamp_ns is not None else time.time_ns())
    if blobrefs:
        head += struct.pack("<H", len(blobrefs))
        for r in blobrefs:
            path, key = r.path.encode("utf-8"), r.key.encode("utf-8")
            if len(r.sha256) != 32:
                raise FrameError("blobref sha256 必须 32 字节")
            head += struct.pack("<H", len(path)) + path
            head += struct.pack("<Q", r.size) + r.sha256
            head += struct.pack("<H", len(key)) + key
        head += b"\x00" * ((-len(head)) % 8)
    return bytes(head) + bytes(payload)


def parse(data):
    """Parse a frame header; return None for legacy bytes and raise FrameError for damaged frames."""
    mv = memoryview(data)
    if len(mv) < 4 or bytes(mv[:4]) != MAGIC:
        return None
    if len(mv) < 42:
        raise FrameError("R2RM 帧头被截断")
    ver, enc, flags = struct.unpack_from("<BBH", mv, 4)
    if ver not in (VERSION, VERSION_BLOBREF):
        raise FrameError("不支持的 R2RM 版本 %d" % ver)
    h = bytes(mv[8:40])
    (n,) = struct.unpack_from("<H", mv, 40)
    off = 42 + n
    if len(mv) < off:
        raise FrameError("R2RM 类型名被截断")
    name = bytes(mv[42:off]).decode("utf-8")
    off += (-off) % 8
    seq = stamp = None
    if flags & FLAG_STAMP:
        if len(mv) < off + 16:
            raise FrameError("R2RM seq/stamp 被截断")
        seq, stamp = struct.unpack_from("<Qq", mv, off)
        off += 16
    refs = []
    if flags & FLAG_BLOBREF:
        try:
            (n,) = struct.unpack_from("<H", mv, off)
            off += 2
            for _ in range(n):
                (lp,) = struct.unpack_from("<H", mv, off)
                path = bytes(mv[off + 2:off + 2 + lp]).decode("utf-8")
                off += 2 + lp
                size, sha = struct.unpack_from("<Q", mv, off)[0], bytes(mv[off + 8:off + 40])
                off += 40
                (lk,) = struct.unpack_from("<H", mv, off)
                key = bytes(mv[off + 2:off + 2 + lk]).decode("utf-8")
                off += 2 + lk
                if len(sha) != 32 or len(key) != lk:
                    raise FrameError("R2RM blob 引用表被截断")
                refs.append(BlobRefEntry(path, size, sha, key))
        except struct.error:
            raise FrameError("R2RM blob 引用表被截断")
        off += (-off) % 8
    if off > len(mv):
        raise FrameError("R2RM 帧被截断")
    return FrameHeader(enc, h, name, seq, stamp, off, refs)


def payload(data, header):
    return memoryview(data)[header.payload_offset:]
