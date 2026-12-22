"""Validate outgoing stream payloads against their declared port types.

Registered structured types must parse the payload through ``from_dict``.
Passthrough types and names absent from TYPE_REGISTRY accept any payload,
which lets applications exchange custom types across SDK versions.

Validation uses the declared type's parser. Serialized payloads need no
embedded type discriminator; for example, Image.to_dict() omits "type".
"""

import json

from r2r.types import TYPE_REGISTRY


# These types accept payloads without structural validation.
PASSTHROUGH_TYPES = {"", "string", "bytes", "JSON", "Custom", "any"}


def validate_payload(type_name, payload_bytes):
    """Return ``(ok, error)`` for a payload and its declared port type.

    ``payload_bytes`` accepts bytes, bytearray, or JSON text. A successful
    validation returns an empty error string.
    """
    # Passthrough types impose no structural constraints.
    if type_name in PASSTHROUGH_TYPES:
        return True, ""

    # Allow custom types that this SDK has not registered.
    cls = TYPE_REGISTRY.get(type_name)
    if cls is None:
        return True, ""

    # Registered types must decode as JSON and pass from_dict().
    try:
        if isinstance(payload_bytes, (bytes, bytearray)):
            text = bytes(payload_bytes).decode("utf-8")
        else:
            text = payload_bytes
        obj = json.loads(text)
    except Exception as e:
        return False, "payload 不是合法 JSON（%s 端口要求 %s）: %s" % (
            type_name, type_name, e)

    try:
        cls.from_dict(obj)
    except Exception as e:
        return False, "payload 不符合 %s 格式: %s" % (type_name, e)

    return True, ""


__all__ = ["PASSTHROUGH_TYPES", "validate_payload"]
