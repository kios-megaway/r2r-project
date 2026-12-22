"""One result type shared by every public import and invocation path."""


class _Success:
    # Keep Result.success(...) and the legacy result.success boolean together.
    def __get__(self, instance, owner):
        return owner._successful if instance is None else instance._content['success']

    def __set__(self, instance, value):
        instance._content['success'] = value


class PrimitiveResult:
    """Explicit execution outcome; ordinary dictionaries remain business data."""

    success = _Success()

    def __init__(self, success=True, message="OK", data=None):
        self._content = {"success": success, "message": message,
                         "data": {} if data is None else data}

    @property
    def message(self):
        return self._content['message']

    @message.setter
    def message(self, value):
        self._content['message'] = value

    @property
    def data(self):
        return self._content['data']

    @data.setter
    def data(self, value):
        self._content['data'] = value

    def to_dict(self):
        return self._content

    def set_status(self, success):
        self.success = success
        return self

    def set_message(self, message):
        self.message = message
        return self

    def add_data(self, key, value):
        self.data[key] = value
        return self

    @classmethod
    def _successful(cls, message="Success", data=None):
        return cls(success=True, message=message, data=data)

    @classmethod
    def failure(cls, message, data=None):
        return cls(success=False, message=message, data=data)

    @classmethod
    def from_exception(cls, error, context=""):
        return cls.failure(f"{context}: {error}" if context else str(error),
                           data=dict(error_type=type(error).__name__))
