"""ROS QoS construction and event wiring; imported only by the bridge process."""

def validate_qos(value):
    if value in (None, '', 'default', 'sensor_data'):
        return
    if not isinstance(value, dict):
        raise ValueError('QoS must be a named profile or mapping')
    allowed = {'history', 'depth', 'reliability', 'durability', 'deadline_ns', 'lifespan_ns',
               'liveliness', 'liveliness_lease_duration_ns'}
    if set(value) - allowed:
        raise ValueError('unknown QoS field')
    for key, choices in [('history', ('keep_last', 'keep_all')),
                         ('reliability', ('reliable', 'best_effort')),
                         ('durability', ('volatile', 'transient_local')),
                         ('liveliness', ('automatic', 'manual_by_topic'))]:
        if key in value and value[key] not in choices:
            raise ValueError('invalid qos.' + key)
    depth = value.get('depth', 10)
    if type(depth) is not int or not 1 <= depth <= 65536:
        raise ValueError('qos.depth must be 1..65536')
    for key in ('deadline_ns', 'lifespan_ns', 'liveliness_lease_duration_ns'):
        if key in value and (type(value[key]) is not int or not 0 <= value[key] <= 2**63-1):
            raise ValueError('qos.' + key + ' must be a nonnegative int64')


def make_qos(value):
    from rclpy.qos import (QoSProfile, HistoryPolicy, ReliabilityPolicy, DurabilityPolicy,
                           qos_profile_sensor_data)
    validate_qos(value)
    if value in (None, '', 'default'):
        return QoSProfile(depth=10)
    if value == 'sensor_data':
        return qos_profile_sensor_data
    from rclpy.qos import LivelinessPolicy
    from rclpy.duration import Duration
    result = QoSProfile(history={'keep_last': HistoryPolicy.KEEP_LAST, 'keep_all': HistoryPolicy.KEEP_ALL}[value.get('history', 'keep_last')],
                        depth=value.get('depth', 10),
                        reliability={'reliable': ReliabilityPolicy.RELIABLE, 'best_effort': ReliabilityPolicy.BEST_EFFORT}[value.get('reliability', 'reliable')],
                        durability={'volatile': DurabilityPolicy.VOLATILE, 'transient_local': DurabilityPolicy.TRANSIENT_LOCAL}[value.get('durability', 'volatile')],
                        liveliness={'automatic': LivelinessPolicy.AUTOMATIC, 'manual_by_topic': LivelinessPolicy.MANUAL_BY_TOPIC}[value.get('liveliness', 'automatic')])
    for key in ('deadline_ns', 'lifespan_ns', 'liveliness_lease_duration_ns'):
        if value.get(key):
            setattr(result, key[:-3], Duration(nanoseconds=value[key]))
    return result


def event_callbacks(role, counters):
    try:
        from rclpy.event_handler import PublisherEventCallbacks, SubscriptionEventCallbacks
    except ImportError:
        from rclpy.qos_event import PublisherEventCallbacks, SubscriptionEventCallbacks
    def count(name):
        def observe(info):
            counters[name] += getattr(info, 'total_count_change', 1)
            if name == 'incompatible_qos':
                counters['last_incompatible_policy'] = int(info.last_policy_kind)
            if name == 'liveliness_changed':
                counters['alive_count'] = info.alive_count
                counters['not_alive_count'] = info.not_alive_count
        return observe
    values = dict(deadline=count('deadline_missed'), incompatible_qos=count('incompatible_qos'))
    if role == 'publisher':
        return PublisherEventCallbacks(liveliness=count('liveliness_lost'), **values)
    return SubscriptionEventCallbacks(liveliness=count('liveliness_changed'), message_lost=count('message_lost'), **values)


def peer_compatibility(node, topic, profile, role):
    from rclpy.qos import qos_check_compatible
    peers = node.get_publishers_info_by_topic(topic) if role == 'subscriber' else node.get_subscriptions_info_by_topic(topic)
    result = []
    for peer in peers:
        publisher, subscriber = (peer.qos_profile, profile) if role == 'subscriber' else (profile, peer.qos_profile)
        state = qos_check_compatible(publisher, subscriber)
        result.append(dict(node=peer.node_namespace.rstrip('/')+'/'+peer.node_name,
                           compatibility=state[0].name, reason=state[1]))
    return result


def endpoint_callback_group():
    """Drain active QoS callbacks and reject queued callbacks before entity teardown."""
    import threading
    from rclpy.callback_groups import CallbackGroup
    class EndpointGroup(CallbackGroup):
        def __init__(self):
            super().__init__()
            self.changed = threading.Condition()
            self.active = 0
            self.closed = False

        def can_execute(self, entity):
            with self.changed:
                return not self.closed

        def beginning_execution(self, entity):
            with self.changed:
                if self.closed:
                    return False
                self.active += 1
                return True

        def ending_execution(self, entity):
            with self.changed:
                self.active -= 1
                self.changed.notify_all()

        def retire(self):
            with self.changed:
                self.closed = True
                self.changed.wait_for(lambda: self.active == 0)
    return EndpointGroup()


def request_qos(kind, spec, role):
    """Translate optional request endpoint profiles to the installed ROS API."""
    if 'qos' not in spec:
        return {}
    if kind == 'service':
        return {'qos_profile': make_qos(spec['qos'])}
    names = {'goal': 'goal_service_qos_profile', 'result': 'result_service_qos_profile',
             'cancel': 'cancel_service_qos_profile',
             'feedback': 'feedback_'+('sub' if role == 'client' else 'pub')+'_qos_profile',
             'status': 'status_'+('sub' if role == 'client' else 'pub')+'_qos_profile'}
    return {names[name]: make_qos(profile) for name, profile in spec['qos'].items()}
