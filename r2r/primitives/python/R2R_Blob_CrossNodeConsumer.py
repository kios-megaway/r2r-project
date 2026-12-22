#!/usr/bin/env python3
"""
Cross-Node Blob Transfer Test - Consumerend
Receives blob data from another node and validates completeness
"""
import json
import time
import os

try:
    import r2r
    from r2r import R2RPrimitiveBase
except ImportError:
    import sys
    sys.path.insert(0, os.path.join(os.path.dirname(__file__), '../python_sdk'))
    import r2r
    from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Blob.CrossNodeConsumer",
    cost=0.2,
    spec={
        "summary": "跨节点Blob消费者：接收并验证来自其他节点的blob数据",
        "args": [
            {"name": "input_port", "type": "string", "default": "weights",
             "summary": "本消费者的输入端口名（经路由表翻译成上游输出端口）"}
        ],
        "inputs": [
            {"name": "weights", "type": "r2r_msgs/msg/Bytes", "method": "rpc", "required": False,
             "summary": "来自上游 producer 的跨节点 blob"}
        ],
        "outputs": [],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Blob_CrossNodeConsumer(R2RPrimitiveBase):
    def execute(self):
        # The node identification is R2R_NODE_UUID (run.sh exported from manifest), NODE_ID is permanently unknown.
        consumer_node = os.environ.get('R2R_NODE_UUID', 'unknown')
        consumer_pid = os.getpid()
        input_port = self.params.get('input_port', 'weights')

        print(f"[CrossNodeConsumer] Running on node={consumer_node}, pid={consumer_pid}, input_port={input_port}")

        # Take blob by port. get_blob_data/meta internal via _blob_routes
        # Enter the local input port name into the upstream output port and enter the blob by the source_port command.
        blob_data = self.get_blob_data(port=input_port)
        meta = self.get_blob_meta(port=input_port)

        if blob_data is None:
            msg = f"端口 '{input_port}' 未取到 blob —— 跨节点传输 FAILED"
            print(f"[CrossNodeConsumer] ❌ {msg}")
            # Evidence of failure to drop a plate. It's easy to cross-check.
            with open('/tmp/r2r_crossnode_consumer.txt', 'w') as f:
                json.dump({'timestamp': time.time(), 'consumer_node': consumer_node,
                           'consumer_pid': consumer_pid, 'input_port': input_port,
                           'blob_received': False}, f, indent=2)
            return self.create_result(False, msg)

        blob_size = len(blob_data)
        source_port = (meta or {}).get('port')
        print(f"[CrossNodeConsumer] 端口 '{input_port}' 取到 blob，size={blob_size}，source_port={source_port!r}")

        result = {
            'timestamp': time.time(),
            'consumer_node': consumer_node,
            'consumer_pid': consumer_pid,
            'input_port': input_port,
            'source_port': source_port,
            'blob_received': True,
            'blob_size': blob_size,
        }

        try:
            parsed = json.loads(blob_data.decode('utf-8'))
            producer_node = parsed.get('producer_node', 'unknown')
            producer_pid = parsed.get('producer_pid', 0)
            item_count = parsed.get('count', 0)
            timestamp = parsed.get('timestamp', 0)
            cross_node = (producer_node != consumer_node)

            print(f"[CrossNodeConsumer] 来自 node={producer_node} pid={producer_pid} items={item_count}")
            print(f"[CrossNodeConsumer]   latency={(time.time() - timestamp)*1000:.2f}ms")
            if cross_node:
                print(f"[CrossNodeConsumer] ✅ 跨节点: {producer_node} → {consumer_node}")
            else:
                print(f"[CrossNodeConsumer] ⚠️  同节点: {producer_node}")

            result.update({
                'producer_node': producer_node,
                'producer_pid': producer_pid,
                'item_count': item_count,
                'cross_node': cross_node,
            })
        except Exception as e:
            print(f"[CrossNodeConsumer] ❌ 解析 blob 失败: {e}")
            result['parse_error'] = str(e)

        marker_file = '/tmp/r2r_crossnode_consumer.txt'
        with open(marker_file, 'w') as f:
            json.dump(result, f, indent=2)
        print(f"[CrossNodeConsumer] 结果写入 {marker_file}")

        ok = result.get('cross_node', False)
        return self.create_result(
            ok,
            f"端口 '{input_port}' 收到 {blob_size} 字节 blob"
            f"（source_port={source_port}, cross_node={result.get('cross_node')}）on {consumer_node}"
        )


# Worker compatibility
UserPrimitive = R2R_Blob_CrossNodeConsumer
