"""Compare explicit endpoint profiles with the installed RMW compatibility rules."""
import pytest

pytest.importorskip('rclpy')
from rclpy.qos import QoSCompatibility, qos_check_compatible
from r2r.ros_contracts import QoS
from ros2_r2r_bridge.qos import make_qos


@pytest.mark.parametrize('offered,requested', [
    ({'reliability':'best_effort'}, {'reliability':'reliable'}),
    ({'reliability':'reliable'}, {'reliability':'best_effort'}),
    ({'durability':'volatile'}, {'durability':'transient_local'}),
    ({'durability':'transient_local'}, {'durability':'volatile'}),
    ({'deadline_ns':10_000_000}, {'deadline_ns':20_000_000}),
    ({'deadline_ns':20_000_000}, {'deadline_ns':10_000_000}),
    ({'liveliness':'automatic'}, {'liveliness':'manual_by_topic'}),
    ({'liveliness':'manual_by_topic'}, {'liveliness':'automatic'}),
    ({'liveliness_lease_duration_ns':10_000_000}, {'liveliness_lease_duration_ns':20_000_000}),
    ({'liveliness_lease_duration_ns':20_000_000}, {'liveliness_lease_duration_ns':10_000_000}),
    ({'history':'keep_last','depth':1}, {'history':'keep_all','depth':100}),
    ({'lifespan_ns':10_000_000}, {'lifespan_ns':20_000_000}),
])
def test_sdk_matches_rmw_request_offered_rules(offered,requested):
    result, reason = qos_check_compatible(make_qos(offered),make_qos(requested))
    assert bool(QoS.parse(offered).compatible_with(requested)) == (result == QoSCompatibility.ERROR), reason


def test_service_and_action_endpoint_profiles_keep_ros_roles():
    from rclpy.qos import DurabilityPolicy,ReliabilityPolicy
    from ros2_r2r_bridge.qos import request_qos
    assert request_qos('action',{},'client')=={}
    service=request_qos('service',{'qos':{'depth':4}},'client')
    assert service['qos_profile'].depth==4
    profiles={'qos':{'goal':{'deadline_ns':100000000},'result':{},'cancel':{},
                     'feedback':{'reliability':'best_effort'},'status':{'durability':'transient_local','depth':1}}}
    client=request_qos('action',profiles,'client')
    server=request_qos('action',profiles,'server')
    assert len(client)==len(server)==5
    assert client['goal_service_qos_profile'].deadline.nanoseconds==100000000
    assert client['feedback_sub_qos_profile'].reliability==ReliabilityPolicy.BEST_EFFORT
    assert server['status_pub_qos_profile'].durability==DurabilityPolicy.TRANSIENT_LOCAL
    assert server['status_pub_qos_profile'].depth==1
