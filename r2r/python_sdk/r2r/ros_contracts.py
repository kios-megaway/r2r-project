"""ROS-independent QoS, interface and timestamp contracts for bridge clients."""
import hashlib
import json
import math
import re
from dataclasses import asdict, dataclass
from pathlib import Path


@dataclass(frozen=True)
class QoS:
    history: str = 'keep_last'
    depth: int = 10
    reliability: str = 'reliable'
    durability: str = 'volatile'
    deadline_ns: int = 0
    lifespan_ns: int = 0
    liveliness: str = 'automatic'
    liveliness_lease_duration_ns: int = 0

    def __post_init__(self):
        enums = {'history': ('keep_last', 'keep_all'),
                 'reliability': ('best_effort', 'reliable'),
                 'durability': ('volatile', 'transient_local'),
                 'liveliness': ('automatic', 'manual_by_topic')}
        for name, choices in enums.items():
            if getattr(self, name) not in choices:
                raise ValueError('invalid qos.' + name)
        if type(self.depth) is not int or not 1 <= self.depth <= 65536:
            raise ValueError('qos.depth must be 1..65536')
        for name in ('deadline_ns', 'lifespan_ns', 'liveliness_lease_duration_ns'):
            value = getattr(self, name)
            if type(value) is not int or not 0 <= value <= 2**63 - 1:
                raise ValueError('qos.' + name + ' must be a nonnegative int64')

    @classmethod
    def parse(cls, value=None):
        if isinstance(value, cls):
            return value
        if value in (None, '', 'default'):
            return cls()
        if value == 'sensor_data':
            return cls(depth=5, reliability='best_effort')
        if not isinstance(value, dict):
            raise ValueError('QoS must be a profile name or object')
        if set(value) - set(cls.__dataclass_fields__):
            raise ValueError('unknown QoS field')
        return cls(**value)

    def to_dict(self):
        return asdict(self)

    def compatible_with(self, requested):
        """Return Request-vs-Offered incompatibilities; zero duration is infinite."""
        requested = self.parse(requested)
        failures = []
        for name, ordering in [('reliability', ('best_effort', 'reliable')),
                               ('durability', ('volatile', 'transient_local')),
                               ('liveliness', ('automatic', 'manual_by_topic'))]:
            if ordering.index(getattr(self, name)) < ordering.index(getattr(requested, name)):
                failures.append(name)
        for name in ('deadline_ns', 'liveliness_lease_duration_ns'):
            offered, wanted = getattr(self, name), getattr(requested, name)
            if wanted and (not offered or offered > wanted):
                failures.append(name)
        return failures


def interface_hash(type_name, roots=None, share_dir_of=None):
    """Hash all request/response or goal/result/feedback structures and references."""
    from .msg import default_registry
    from .msg.registry import TypeRegistry
    if not re.fullmatch(r'[A-Za-z][A-Za-z0-9_]*/(srv|action)/[A-Za-z][A-Za-z0-9_]*', type_name):
        raise ValueError('expected package/srv/Type or package/action/Type')
    package, kind, name = type_name.split('/')
    registry = TypeRegistry()
    roots = list(default_registry().roots if roots is None else roots)
    for root in roots:
        registry.add_root(str(root))
    paths = ([Path(share_dir_of(package)) / kind / (name + '.' + kind)] if share_dir_of else
             [Path(root) / package / kind / (name + '.' + kind) for root in roots])
    definitions = [p.read_text() for p in paths if p.is_file()]
    if not definitions:
        raise ValueError('interface definition not found: ' + type_name)
    signatures = []
    for definition in definitions:
        parts = re.split(r'^\s*---\s*(?:#.*)?$', definition, flags=re.MULTILINE)
        labels = ('Request', 'Response') if kind == 'srv' else ('Goal', 'Result', 'Feedback')
        if len(parts) != len(labels):
            raise ValueError('invalid interface sections: ' + type_name)
        hashes = []
        for label, part in zip(labels, parts):
            msg = package + '/msg/' + name + label
            registry.add_text(package, name + label, part)
            if share_dir_of:
                todo, loaded = [msg], set()
                while todo:
                    current = todo.pop()
                    if current in loaded:
                        continue
                    loaded.add(current)
                    pkg = current.split('/')[0]
                    registry.add_package_dir(pkg, str(Path(share_dir_of(pkg)) / 'msg'))
                    todo.extend(registry.get(current).nested_types())
            hashes.append((label, registry.type_hash(msg)))
        signatures.append(hashlib.sha256(json.dumps(hashes, separators=(',', ':')).encode()).hexdigest())
    if len(set(signatures)) != 1:
        raise ValueError('conflicting interface definitions: ' + type_name)
    return 'R2RI01_' + signatures[0]


@dataclass(frozen=True)
class Stamp:
    nanoseconds: int
    clock_id: str
    epoch: int = 0
    uncertainty_ns: int = 0

    def __post_init__(self):
        if (type(self.nanoseconds) is not int or not self.clock_id or
                type(self.epoch) is not int or self.epoch < 0 or
                type(self.uncertainty_ns) is not int or self.uncertainty_ns < 0):
            raise ValueError('invalid timestamp')


class TimeAligner:
    """Bounded acquisition-time matching, with explicit clock epochs and uncertainty."""
    def __init__(self, channels, tolerance_ns, max_samples=256):
        if (not channels or len(channels) != len(set(channels)) or
                type(tolerance_ns) is not int or tolerance_ns < 0 or
                type(max_samples) is not int or not 1 <= max_samples <= 65536):
            raise ValueError('invalid alignment limits')
        self.samples = {name: [] for name in channels}
        self.tolerance = tolerance_ns
        self.limit = max_samples
        self.domain = None
        self.dropped = 0

    def add(self, channel, stamp, value):
        domain = (stamp.clock_id, stamp.epoch)
        if self.domain is not None and self.domain != domain:
            raise ValueError('incomparable clock domains or epochs; reset explicitly')
        self.domain = domain
        records = self.samples[channel]
        records.append((stamp, value))
        records.sort(key=lambda item: item[0].nanoseconds)
        while len(records) > self.limit:
            records.pop(0)
            self.dropped += 1

    def reset(self):
        for records in self.samples.values():
            records.clear()
        self.domain = None

    def match(self, reference):
        if not self.samples[reference]:
            return None
        stamp, value = self.samples[reference].pop(0)
        result = {reference: {'stamp': stamp, 'value': value, 'delta_ns': 0}}
        for channel, records in self.samples.items():
            if channel == reference:
                continue
            while records and records[0][0].nanoseconds + self.tolerance < stamp.nanoseconds:
                records.pop(0)
                self.dropped += 1
            candidates = [(abs(s.nanoseconds - stamp.nanoseconds), i)
                          for i, (s, _) in enumerate(records)
                          if abs(s.nanoseconds - stamp.nanoseconds) + s.uncertainty_ns + stamp.uncertainty_ns <= self.tolerance]
            if not candidates:
                result[channel] = None
                continue
            _, index = min(candidates)
            other, data = records.pop(index)
            result[channel] = {'stamp': other, 'value': data, 'delta_ns': other.nanoseconds - stamp.nanoseconds}
        return result


def transform_point(point, transform):
    """Apply a TF TransformStamped dictionary, rejecting invalid quaternions."""
    value = transform['transform']
    q = value['rotation']
    x, y, z, w = (float(q[k]) for k in ('x', 'y', 'z', 'w'))
    norm = math.sqrt(x*x + y*y + z*z + w*w)
    if not math.isfinite(norm) or norm < 1e-12 or abs(norm - 1) > 1e-3:
        raise ValueError('invalid transform quaternion')
    x, y, z, w = x/norm, y/norm, z/norm, w/norm
    px, py, pz = (float(point[k]) for k in ('x', 'y', 'z'))
    if not all(math.isfinite(v) for v in (px, py, pz)):
        raise ValueError('invalid point')
    translation = [float(value['translation'][k]) for k in ('x', 'y', 'z')]
    if not all(math.isfinite(v) for v in translation):
        raise ValueError('invalid transform translation')
    tx, ty, tz = 2*(y*pz-z*py), 2*(z*px-x*pz), 2*(x*py-y*px)
    return dict(x=px+w*tx+(y*tz-z*ty)+value['translation']['x'],
                y=py+w*ty+(z*tx-x*tz)+value['translation']['y'],
                z=pz+w*tz+(x*ty-y*tx)+value['translation']['z'])


def transform_stamped_point(message, transform):
    header = message['header']
    if header.get('frame_id') != transform.get('child_frame_id'):
        raise ValueError('point frame does not match transform source')
    stamp = header['stamp']
    nanoseconds = int(stamp['sec'])*1_000_000_000+int(stamp['nanosec'])
    if transform.get('requested_stamp_ns') != nanoseconds or nanoseconds == 0:
        raise ValueError('lookup must use the point acquisition timestamp')
    if message.get('clock_id') not in (None, transform.get('clock_id')) or message.get('clock_epoch') not in (None, transform.get('clock_epoch')):
        raise ValueError('point and transform clocks differ')
    return dict(header=dict(stamp=dict(stamp),frame_id=transform['header']['frame_id']),
                point=transform_point(message['point'], transform),
                clock_id=transform.get('clock_id'),clock_epoch=transform.get('clock_epoch'))
