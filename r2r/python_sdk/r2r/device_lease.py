"""Node-local advisory leases, held for the entire hardware owner's lifetime."""
import hashlib
import os
from pathlib import Path
import tempfile


class DeviceLease:
    def __init__(self, device_id):
        import fcntl
        if not isinstance(device_id, str) or not device_id.strip() or len(device_id) > 512:
            raise ValueError('device_id must be a nonempty stable device identifier')
        self.device_id = device_id
        root = Path(tempfile.gettempdir()) / ('r2r-device-leases-' + str(os.getuid()))
        root.mkdir(mode=0o700, parents=True, exist_ok=True)
        path = root / (hashlib.sha256(device_id.encode()).hexdigest() + '.lock')
        self.fd = os.open(path, os.O_CREAT | os.O_RDWR | os.O_CLOEXEC | os.O_NOFOLLOW, 0o600)
        try:
            fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            os.close(self.fd)
            self.fd = None
            raise RuntimeError('device already owned: ' + device_id) from None

    def close(self):
        if self.fd is not None:
            os.close(self.fd)
            self.fd = None
        # Never unlink the lock inode: another process may already hold it.
