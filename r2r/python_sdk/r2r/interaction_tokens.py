"""Local, owner-only credential storage for the interaction gateway."""
import json
import os
from pathlib import Path
import re
import secrets
import stat
import tempfile


def token_path(state_path):
    if str(state_path) == ':memory:':
        raise ValueError('CLI token lookup requires persistent gateway state')
    return Path(str(state_path) + '.tokens.json')


def read_tokens(path):
    try:
        fd = os.open(str(path), os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    except FileNotFoundError:
        return {}
    with os.fdopen(fd, 'rb') as stream:
        info = os.fstat(stream.fileno())
        if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid()
                or info.st_mode & 0o077 or info.st_nlink != 1):
            raise ValueError('interaction token file must be an owner-only regular file')
        raw = stream.read(65537)
    if len(raw) > 65536:
        raise ValueError('interaction token file too large')
    from .model_arbitration import strict_json
    data = strict_json(raw)
    if not isinstance(data, dict) or data.get('schema_version') != 'r2r.interaction.tokens.v1':
        raise ValueError('invalid interaction token file')
    tokens = data.get('tokens')
    if not isinstance(tokens, dict):
        raise ValueError('invalid interaction tokens')
    validate_tokens(tokens)
    return tokens


def validate_tokens(tokens):
    if len(tokens) > 128 or any(not isinstance(p, str) or not re.fullmatch(r'[A-Za-z0-9_-]{1,80}', p)
                              for p in tokens):
        raise ValueError('invalid interaction principals')
    if any(not isinstance(t, str) or not 24 <= len(t) <= 1024 or not t.isascii()
           or any(ord(c) <= 32 or ord(c) >= 127 for c in t) for t in tokens.values()):
        raise ValueError('interaction tokens must contain 24..1024 printable non-space ASCII characters')
    if len(set(tokens.values())) != len(tokens):
        raise ValueError('interaction tokens must be distinct')


def provision_tokens(config, path):
    """Call only while owning the gateway state lock; active credentials are persisted."""
    variables = config.get('client_token_env', {})
    clients = config.get('clients', [])
    if not isinstance(variables, dict) or not isinstance(clients, list) or len(set(clients)) != len(clients):
        raise ValueError('clients must be unique names; client_token_env must be an object')
    if set(clients) & set(variables):
        raise ValueError('a principal cannot use both generated and environment tokens')
    previous = read_tokens(path)
    tokens = {name: previous.get(name) or secrets.token_urlsafe(32) for name in clients}
    for principal, variable in variables.items():
        if not isinstance(variable, str) or not re.fullmatch(r'[A-Za-z_][A-Za-z0-9_]*', variable):
            raise ValueError('invalid client token environment variable')
        value = os.environ.get(variable)
        if not value:
            raise ValueError('client token environment variable unavailable')
        tokens[principal] = value
    validate_tokens(tokens)
    if not tokens:
        raise ValueError('at least one interaction client is required')
    raw = json.dumps({'schema_version': 'r2r.interaction.tokens.v1', 'tokens': tokens}).encode()
    if len(raw) > 65536:
        raise ValueError('interaction token file too large')
    fd, temporary = tempfile.mkstemp(prefix='.interaction-tokens-', dir=str(path.parent))
    try:
        with os.fdopen(fd, 'wb') as stream:
            stream.write(raw); stream.flush(); os.fsync(stream.fileno())
        os.replace(temporary, path)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)
    return tokens
