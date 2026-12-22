"""Bounded local configuration reader. YAML for editable files; legacy JSON supported.

Do not use this parser for network goal messages (their protocol remains strict JSON).
"""
import json
from pathlib import Path


def _unique(pairs):
    result = {}
    for key, value in pairs:
        if not isinstance(key, str) or key in result:
            raise ValueError('configuration keys must be unique strings')
        result[key] = value
    return result


def load_config(path, max_bytes=65536):
    path = Path(path).expanduser()
    with path.open('rb') as stream:
        raw = stream.read(max_bytes + 1)
    if len(raw) > max_bytes:
        raise ValueError('configuration exceeds size limit')
    text = raw.decode('utf-8')
    if path.suffix.lower() == '.json':
        def invalid_constant(_):
            raise ValueError('nonfinite configuration value')
        config = json.loads(text, object_pairs_hook=_unique, parse_constant=invalid_constant)
    else:
        import yaml

        class ConfigLoader(yaml.SafeLoader):
            pass

        def mapping(loader, node):
            loader.flatten_mapping(node)
            return _unique([(loader.construct_object(k, deep=True),
                             loader.construct_object(v, deep=True)) for k, v in node.value])

        ConfigLoader.add_constructor(yaml.resolver.BaseResolver.DEFAULT_MAPPING_TAG, mapping)
        config = yaml.load(text, Loader=ConfigLoader)
    if not isinstance(config, dict):
        raise ValueError('configuration must be a mapping')
    return config
