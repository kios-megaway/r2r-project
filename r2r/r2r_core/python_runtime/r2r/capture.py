"""Offline alignment and bounded download helpers for channel captures."""
import hashlib
import os
from pathlib import Path
import tempfile


def download_capture(call, capture_id, metadata, destination):
    path = Path(destination) if isinstance(destination, (str, os.PathLike)) else None
    temporary = None
    output = destination
    if path is not None:
        if path.exists():
            raise FileExistsError(path)
        fd, temporary = tempfile.mkstemp(prefix='.' + path.name + '.', dir=path.parent)
        output = os.fdopen(fd, 'wb')
    digest, offset = hashlib.sha256(), 0
    try:
        while True:
            page = call('channel_capture', dict(action='download', capture_id=capture_id, offset=offset, limit=131072))
            data = bytes.fromhex(page['data'])
            if page['offset'] != offset or page['next_offset'] != offset + len(data):
                raise ValueError('capture download offset mismatch')
            if page['total_bytes'] != metadata['size_bytes'] or (page['has_more'] and not data):
                raise ValueError('capture download size mismatch')
            remaining = memoryview(data)
            while remaining:
                count = output.write(remaining)
                if not isinstance(count, int) or count <= 0 or count > len(remaining):
                    raise OSError('capture destination did not accept data')
                remaining = remaining[count:]
            digest.update(data)
            offset += len(data)
            if not page['has_more']:
                break
        if offset != metadata['size_bytes'] or digest.hexdigest() != metadata['sha256']:
            raise ValueError('capture export checksum mismatch')
        if path is not None:
            output.flush()
            os.fsync(output.fileno())
            output.close()
            os.link(temporary, path)
        return dict(metadata, downloaded_bytes=offset)
    finally:
        if path is not None:
            output.close()
            if temporary:
                os.unlink(temporary)


def align_records(records, *, reference_channel=0, tolerance_ns=5000000, channel_ids=None):
    """Nearest unused frames on the common collector clock; no interpolation.

    Pass manifest channel indices to keep entirely missing channels explicit.
    Source timestamps never substitute for the common receive clock.
    """
    from bisect import bisect_left
    if not isinstance(tolerance_ns, int) or isinstance(tolerance_ns, bool) or tolerance_ns < 0:
        raise ValueError('tolerance_ns must be a nonnegative integer')
    channels = {channel: [] for channel in (channel_ids or [])}
    for record in records:
        channels.setdefault(record['channel'], []).append(record)
    for items in channels.values():
        items.sort(key=lambda r: (r['received_offset_ns'], r['cursor']))
    indexes = {}
    for channel, items in channels.items():
        count = len(items)
        indexes[channel] = ([r['received_offset_ns'] for r in items], list(range(count + 1)), list(range(count + 1)))

    def find(parents, index):
        root = index
        while parents[root] != root:
            root = parents[root]
        while parents[index] != index:
            parent = parents[index]
            parents[index] = root
            index = parent
        return root

    output = []
    for reference in channels.get(reference_channel, []):
        stamp = reference['received_offset_ns']
        group, deltas = {reference_channel: reference}, {reference_channel: 0}
        for channel, items in channels.items():
            if channel == reference_channel:
                continue
            stamps, following, previous = indexes[channel]
            split = bisect_left(stamps, stamp)
            right = find(following, split)
            left = find(previous, split) - 1
            if left >= 0:
                left = find(following, bisect_left(stamps, stamps[left]))
            candidates = [index for index in (left, right) if 0 <= index < len(items)
                          and abs(stamps[index] - stamp) <= tolerance_ns]
            chosen = min(candidates, key=lambda index: (abs(stamps[index] - stamp), items[index]['cursor']), default=None)
            closest = None if chosen is None else items[chosen]
            group[channel] = closest
            deltas[channel] = None if closest is None else closest['received_offset_ns'] - stamp
            if chosen is not None:
                following[chosen] = find(following, chosen + 1)
                previous[chosen + 1] = find(previous, chosen)
        output.append(dict(received_offset_ns=stamp, frames=group, delta_ns=deltas))
    return output
