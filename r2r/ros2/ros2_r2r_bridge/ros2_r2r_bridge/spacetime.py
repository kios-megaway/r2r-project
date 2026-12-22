"""ROS clock and TF lookup facade. Timeouts use a steady clock."""
import threading
import time
import os
import uuid

from .ledger import ProtocolError


class SpaceTime:
    def __init__(self, node, options):
        self.node = node
        self.options = options
        self.lock = threading.Lock()
        self.epoch = int(uuid.uuid4().hex[:12],16)
        self.last = None
        self.buffer = self.listener = None
        config = options.get('time') or {}
        self.clock_id = config.get('clock_id', 'ros:'+os.getenv('ROS_DOMAIN_ID','0')) if isinstance(config, dict) else 'ros:'+os.getenv('ROS_DOMAIN_ID','0')
        self.uncertainty_ns = config.get('uncertainty_ns') if isinstance(config,dict) else None
        if isinstance(config,dict) and 'epoch' in config:
            self.epoch = config['epoch']
        if options.get('tf'):
            import tf2_ros
            from rclpy.duration import Duration
            tf = options['tf'] if isinstance(options['tf'], dict) else {}
            self.buffer = tf2_ros.Buffer(cache_time=Duration(seconds=float(tf.get('cache_s', 10))), node=node)
            self.listener = tf2_ros.TransformListener(self.buffer, node, spin_thread=False)
        if options.get('time') or options.get('tf'):
            from rclpy.clock import JumpThreshold
            from rclpy.duration import Duration
            self.jump_handle = node.get_clock().create_jump_callback(
                JumpThreshold(min_forward=None, min_backward=Duration(nanoseconds=-1), on_clock_change=True),
                post_callback=self._jump)

    def _jump(self, jump):
        with self.lock:
            self.epoch += 1
            self.last = None
        if self.buffer:
            self.buffer.clear()

    def clock(self):
        now = self.node.get_clock().now().nanoseconds
        with self.lock:
            if self.last is not None and now < self.last:
                self.epoch += 1
            self.last = now
            return dict(nanoseconds=now, clock_id=self.clock_id, epoch=self.epoch,
                        simulated=bool(self.node.get_parameter('use_sim_time').value),
                        initialized=now != 0, uncertainty_ns=self.uncertainty_ns,
                        nanoseconds_decimal=str(now),epoch_decimal=str(self.epoch))

    def stamp(self, message):
        header = message.get('header') if isinstance(message, dict) else None
        if not isinstance(header, dict) or not isinstance(header.get('stamp'), dict):
            return None
        stamp = header['stamp']
        if (type(stamp.get('sec')) is not int or not -(2**31) <= stamp['sec'] < 2**31 or
                type(stamp.get('nanosec')) is not int or not 0 <= stamp['nanosec'] < 1_000_000_000):
            raise ProtocolError('INVALID_TIME', 'invalid acquisition timestamp')
        state = self.clock()
        return dict(nanoseconds=int(stamp['sec'])*1_000_000_000+int(stamp['nanosec']),
                    clock_id=state['clock_id'], epoch=state['epoch'], uncertainty_ns=self.uncertainty_ns,
                    nanoseconds_decimal=str(int(stamp['sec'])*1_000_000_000+int(stamp['nanosec'])),
                    frame_id=header.get('frame_id', ''), source='header')

    def validate(self, message, policy):
        stamp = self.stamp(message)
        if not policy:
            return stamp
        if stamp is None or stamp['nanoseconds'] <= 0:
            raise ProtocolError('MISSING_STAMP','message requires an acquisition timestamp')
        if policy.get('frame_id') not in (None, stamp['frame_id']):
            raise ProtocolError('FRAME_MISMATCH','message coordinate frame differs from mapping')
        state = self.clock()
        if policy.get('clock_id') not in (None, state['clock_id']):
            raise ProtocolError('CLOCK_MISMATCH','message time base differs from mapping')
        if 'max_age_ns' in policy or 'future_tolerance_ns' in policy:
            uncertainty = state['uncertainty_ns']
            if uncertainty is None:
                raise ProtocolError('CLOCK_UNCERTAIN','source-age checks require a declared clock uncertainty')
            age = state['nanoseconds']-stamp['nanoseconds']
            if 'max_age_ns' in policy and age+uncertainty > policy['max_age_ns']:
                raise ProtocolError('EXPIRED','source data exceeds maximum age')
            if -age+uncertainty > policy.get('future_tolerance_ns',0):
                raise ProtocolError('FUTURE_STAMP','source data is ahead of the accepted clock interval')
        return stamp

    def lookup(self, request):
        if self.buffer is None:
            raise ProtocolError('UNAVAILABLE', 'TF support is not enabled')
        from rclpy.time import Time
        from rclpy.duration import Duration
        from rclpy.clock import ClockType
        from rosidl_runtime_py.convert import message_to_ordereddict
        target, source = request['target_frame'], request['source_frame']
        for value in (target, source):
            if not isinstance(value, str) or not value or value.startswith('/') or len(value) > 256 or any(c.isspace() for c in value):
                raise ProtocolError('INVALID_FRAME', 'expected a nonempty relative TF frame')
        ns, timeout = request.get('stamp_ns', 0), request.get('timeout_ms', 100)
        if type(ns) is not int or not 0 <= ns <= 2**63-1 or type(timeout) is not int or not 0 <= timeout <= 1000:
            raise ProtocolError('INVALID_TIME', 'invalid transform time or timeout')
        state = self.clock()
        if request.get('clock_id') not in (None, state['clock_id']) or request.get('clock_epoch') not in (None, state['epoch']):
            raise ProtocolError('CLOCK_MISMATCH', 'transform belongs to another clock domain or epoch')
        deadline = time.monotonic() + timeout / 1000
        while True:
            try:
                transform = self.buffer.lookup_transform(target, source, Time(nanoseconds=ns, clock_type=ClockType.ROS_TIME))
                break
            except Exception as error:
                if time.monotonic() >= deadline:
                    raise ProtocolError('TRANSFORM_UNAVAILABLE', str(error)) from error
                time.sleep(min(.005, max(0, deadline-time.monotonic())))
        after = self.clock()
        if after['epoch'] != state['epoch']:
            raise ProtocolError('CLOCK_JUMP', 'clock changed during transform lookup')
        return dict(message_to_ordereddict(transform), clock_id=state['clock_id'], clock_epoch=state['epoch'],
                    requested_stamp_ns=ns, latest=ns == 0)

    def close(self):
        if self.listener:
            self.listener.unregister()
