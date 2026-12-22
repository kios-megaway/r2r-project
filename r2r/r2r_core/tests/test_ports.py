"""Allocate distinct test listeners outside Linux's automatic client port range."""
from pathlib import Path
import random
import socket
import sys

_ALLOCATED = set()
_RANDOM = random.SystemRandom()


def port():
    # Workers open client connections between fixture allocation and Daemon bind.
    # Keeping listeners outside the auto-bind range avoids that local race.
    candidates = None
    if sys.platform.startswith('linux'):
        try:
            first, last = map(int, Path('/proc/sys/net/ipv4/ip_local_port_range').read_text().split())
            if first > 10000:
                candidates = (10000, first - 1)
            elif last < 65535:
                candidates = (max(10000, last + 1), 65535)
        except (OSError, ValueError):
            pass
    for _ in range(256):
        requested = _RANDOM.randint(*candidates) if candidates is not None else 0
        with socket.socket() as listener:
            try:
                listener.bind(('127.0.0.1', requested))
            except OSError:
                continue
            selected = listener.getsockname()[1]
        if selected not in _ALLOCATED:
            _ALLOCATED.add(selected)
            return selected
    raise RuntimeError('Cannot allocate an unused test listener port')
