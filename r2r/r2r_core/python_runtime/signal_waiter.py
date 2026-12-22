"""
Signal Waiter (Python Version)

Provide efficient signal waiting mechanisms, use condition variables to block waiting, and do not occupy CPU resources.
"""

import threading
import time
from collections import defaultdict, deque
from typing import Dict, List, Tuple, Optional, Any


class TimeoutError(Exception):
    """Waiting for overtime anomaly"""
    pass


class CancelError(Exception):
    """Job cancellation anomaly"""
    pass


class SignalWaiter:
    """Original signal waiter (low resource occupancy, metadata tracking)"""

    def __init__(self):
        self._signal_queue = defaultdict(deque)  # signal_name -> deque([(data, metadata)])
        self._cv = threading.Condition()
        self._cancelled = False
        self._signal_log = []  # Signal history

    def deliver_signal(self, signal_name: str, data: dict, metadata: dict):
        """
        Delivery signal (as called by Worker process)

        Args:
            Signal_name: Signal name
            Data: Signal carried data
            Metadata: Signal metadata (source, route, etc.)
        """
        with self._cv:
            # Record to Queue
            self._signal_queue[signal_name].append((data, metadata))

            # Record to History
            self._signal_log.append({
                'signal_name': signal_name,
                'data': data,
                'metadata': metadata,
                'received_at': time.time()
            })

            # Log Output
            from_step = metadata.get('from_step', 'unknown')
            from_signal = metadata.get('from_signal', 'unknown')
            signal_uuid = metadata.get('signal_uuid', 'unknown')[:8]

            print(f"[SignalWaiter] Received signal '{signal_name}' "
                  f"from {from_step}.{from_signal} (UUID: {signal_uuid})")

            # Wake up the waiters
            self._cv.notify_all()

    def wait_signal(self, signal_name: str, timeout_ms: Optional[int] = None) -> dict:
        """
        Waiting for individual signals (blocking, not occupying CPU)

        Args:
            signal_name: signal name
            timeout_ms: timeout (ms), None indicates unlimited waiting

        Returns:
            {
                Data carried by 'data': {...},        # signal
                'metadata': {...}     # signal metadata
            }

        Raises:
            TimeoutError: Waiting for timeout
            CancelError: aborted
        """
        with self._cv:
            deadline = None
            if timeout_ms is not None:
                deadline = time.time() + timeout_ms / 1000.0

            while True:
                # Check if cancelled
                if self._cancelled:
                    raise CancelError("Task cancelled")

                # Check if the signal has arrived.
                if self._signal_queue[signal_name]:
                    data, metadata = self._signal_queue[signal_name].popleft()
                    return {
                        'data': data,
                        'metadata': metadata
                    }

                # Calculating the remaining waiting time
                if deadline is not None:
                    remaining = deadline - time.time()
                    if remaining <= 0:
                        raise TimeoutError(f"Timeout waiting for signal '{signal_name}'")
                    timeout = remaining
                else:
                    timeout = None

                # Block waiting (release CPU)
                self._cv.wait(timeout)

    def wait_any_signal(self, signal_names: List[str],
                       timeout_ms: Optional[int] = None) -> Tuple[str, dict]:
        """
        Wait for any of the multiple signals (OR)

        Args:
            Signal_names: list of signal names
            Timeout_ms: Timeout (ms)

        Returns:
            (signal_name, {
                'data': {...},
                'metadata': {...}
            })

        Raises:
            TimeoutError: Waiting for timeout
            CancelError: task cancelled.
        """
        with self._cv:
            deadline = None
            if timeout_ms is not None:
                deadline = time.time() + timeout_ms / 1000.0

            while True:
                if self._cancelled:
                    raise CancelError("Task cancelled")

                # Check if any signals have arrived.
                for name in signal_names:
                    if self._signal_queue[name]:
                        data, metadata = self._signal_queue[name].popleft()
                        return (name, {'data': data, 'metadata': metadata})

                # Calculate the remaining time
                if deadline is not None:
                    remaining = deadline - time.time()
                    if remaining <= 0:
                        raise TimeoutError(f"Timeout waiting for any of {signal_names}")
                    timeout = remaining
                else:
                    timeout = None

                self._cv.wait(timeout)

    def wait_all_signals(self, signal_names: List[str],
                        timeout_ms: Optional[int] = None) -> Dict[str, dict]:
        """
        Waiting for all signals to arrive.

        Args:
            Signal_names: list of signal names
            Timeout_ms: Timeout (ms)

        Returns:
            {
                'signal1': {'data': {...}, 'metadata': {...}},
                'signal2': {'data': {...}, 'metadata': {...}}
            }

        Raises:
            TimeoutError: Waiting for timeout
            CancelError: task cancelled.
        """
        with self._cv:
            deadline = None
            if timeout_ms is not None:
                deadline = time.time() + timeout_ms / 1000.0

            collected = {}
            remaining_signals = set(signal_names)

            while remaining_signals:
                if self._cancelled:
                    raise CancelError("Task cancelled")

                # Collecting incoming signals
                for name in list(remaining_signals):
                    if self._signal_queue[name]:
                        data, metadata = self._signal_queue[name].popleft()
                        collected[name] = {'data': data, 'metadata': metadata}
                        remaining_signals.remove(name)

                if not remaining_signals:
                    return collected

                # Calculate the remaining time
                if deadline is not None:
                    remaining_time = deadline - time.time()
                    if remaining_time <= 0:
                        raise TimeoutError(f"Timeout waiting for signals: {remaining_signals}")
                    timeout = remaining_time
                else:
                    timeout = None

                self._cv.wait(timeout)

            return collected

    def get_signal_log(self) -> List[dict]:
        """Get Signal History"""
        with self._cv:
            return list(self._signal_log)

    def cancel(self):
        """Cancel All Waiting"""
        with self._cv:
            self._cancelled = True
            self._cv.notify_all()


# Global single case (one for each Worker process)
_signal_waiter = SignalWaiter()


def get_signal_waiter() -> SignalWaiter:
    """Get global signal waiter"""
    return _signal_waiter


def cleanup_signal_waiter():
    """Clear signal waiter (for testing)"""
    global _signal_waiter
    _signal_waiter = SignalWaiter()
