"""Input and output accessors with automatic serialization."""

from typing import Any, Optional, Dict
import logging

logger = logging.getLogger(__name__)


class InputAccessor:
    """Receive and deserialize values by input port name.

    Example:
        detections = self.inputs["detections"]"""

    def __init__(self, primitive):
        self._primitive = primitive
        self._cache: Dict[str, Any] = {}

    def __getitem__(self, port_name: str) -> Any:
        """Receive and deserialize a port value; return None at the end of the stream."""
        # Check Cache
        if port_name in self._cache:
            return self._cache[port_name]

        # Access to type information
        try:
            data_type = self._primitive._get_input_type(port_name)
        except KeyError as e:
            logger.error(f"Input port '{port_name}' not found in primitive spec")
            raise

        # Get input stream
        try:
            stream = self._primitive.get_input_stream(port_name)
        except Exception as e:
            logger.error(f"Failed to get input stream for port '{port_name}': {e}")
            raise

        # Receiving data
        raw_data = stream.receive()
        if raw_data is None:
            return None

        # Auto-reverse sequence
        parsed_data = self._deserialize(raw_data, data_type, port_name)

        # Cache
        self._cache[port_name] = parsed_data
        return parsed_data

    def _deserialize(self, raw_data: Any, data_type: str, port_name: str) -> Any:
        """Decode raw input using the registered data type for the named port."""
        from r2r.types import TYPE_REGISTRY

        # Type of acquisition class
        type_class = TYPE_REGISTRY.get(data_type)
        if type_class is None:
            logger.warning(
                f"Type '{data_type}' not registered, returning raw data for port '{port_name}'"
            )
            return raw_data

        # Call the type from_dict method
        try:
            if hasattr(type_class, 'from_dict'):
                return type_class.from_dict(raw_data)
            elif hasattr(type_class, 'from_bytes'):
                return type_class.from_bytes(raw_data)
            else:
                logger.warning(
                    f"Type '{data_type}' has no from_dict/from_bytes method, "
                    f"returning raw data for port '{port_name}'"
                )
                return raw_data
        except Exception as e:
            logger.error(
                f"Failed to deserialize data for port '{port_name}' "
                f"with type '{data_type}': {e}"
            )
            raise

    def available(self, port_name: str) -> bool:
        """Return whether input is available; streams without a probe default to True."""
        stream = self._primitive.get_input_stream(port_name)
        if hasattr(stream, 'available'):
            return stream.available()
        return True  # Default assumptions available

    def clear_cache(self):
        """Clear values cached during the current processing iteration.

        Call after each iteration to receive a fresh value on the next access:

            while True:
                data = self.inputs["data"]
                if data is None:
                    break
                process(data)
                self.inputs.clear_cache()"""
        self._cache.clear()


class OutputAccessor:
    """Serialize and send values by output port name.

    Example:
        self.outputs["tracks"] = tracks"""

    def __init__(self, primitive):
        self._primitive = primitive

    def __setitem__(self, port_name: str, data: Any):
        """Serialize a value and send it to the named output port."""
        # Access to type information (for validation)
        try:
            data_type = self._primitive._get_output_type(port_name)
        except KeyError as e:
            logger.error(f"Output port '{port_name}' not found in primitive spec")
            raise

        # AutoSequencing
        serialized_data = self._serialize(data, data_type, port_name)

        # Get Output Stream
        try:
            stream = self._primitive.get_output_stream(port_name)
        except Exception as e:
            logger.error(f"Failed to get output stream for port '{port_name}': {e}")
            raise

        # Send Data
        try:
            stream.send(serialized_data)
        except Exception as e:
            logger.error(f"Failed to send data to port '{port_name}': {e}")
            raise

    def _serialize(self, data: Any, data_type: str, port_name: str) -> Any:
        """Encode an output value using its declared port type."""
        # If the data is already a dictionary, go straight back.
        if isinstance(data, dict):
            return data

        # Call the type to_dict method
        if hasattr(data, 'to_dict'):
            try:
                return data.to_dict()
            except Exception as e:
                logger.error(
                    f"Failed to serialize data for port '{port_name}' "
                    f"with type '{data_type}': {e}"
                )
                raise
        elif hasattr(data, 'to_bytes'):
            try:
                return data.to_bytes()
            except Exception as e:
                logger.error(
                    f"Failed to serialize data for port '{port_name}' "
                    f"with type '{data_type}': {e}"
                )
                raise
        else:
            # Basic type, direct return
            logger.debug(
                f"Data for port '{port_name}' has no to_dict/to_bytes method, "
                f"sending as-is"
            )
            return data


__all__ = ['InputAccessor', 'OutputAccessor']
