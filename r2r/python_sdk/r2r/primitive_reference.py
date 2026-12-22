"""Stable primitive identities and exact release references."""
import re

_VERSION = re.compile(r'[A-Za-z0-9][A-Za-z0-9._+\-]{0,127}\Z')


def split_reference(reference):
    if not isinstance(reference, str):
        raise ValueError('primitive reference must be a string')
    identity, separator, version = reference.partition('@')
    if separator and not _VERSION.fullmatch(version):
        raise ValueError('invalid primitive version reference')
    return identity, version if separator else None
