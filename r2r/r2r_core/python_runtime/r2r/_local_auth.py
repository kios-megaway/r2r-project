"""Discover credentials for a same-user local Daemon connection."""
import os
from pathlib import Path
import stat


def local_token_path(socket_path):
    base = os.environ.get('XDG_CONFIG_HOME')
    if not base:
        home = os.environ.get('HOME')
        base = str(Path(home) / '.config') if home else '/tmp'
    tag = str(socket_path).translate(str.maketrans('/@:.', '____'))
    return Path(base) / 'r2r' / ('token_' + tag)


def load_local_token(socket_path):
    token = os.environ.get('R2R_LOCAL_TOKEN')
    if token:
        return token
    path = os.environ.get('R2R_LOCAL_TOKEN_FILE') or local_token_path(socket_path)
    try:
        fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK)
    except OSError:
        return None
    try:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or info.st_mode & 0o077:
            return None
        raw = os.read(fd, 4097)
        if len(raw) > 4096:
            return None
        return raw.decode('utf-8').splitlines()[0] if raw else None
    except (OSError, UnicodeError):
        return None
    finally:
        os.close(fd)
