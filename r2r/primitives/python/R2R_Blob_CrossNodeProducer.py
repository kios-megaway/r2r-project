#!/usr/bin/env python3
"""
Cross-Node Blob Transfer Test - Producerend
Generate blob data and transmit it through Zenoh to another node.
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
    name="R2R.Blob.CrossNodeProducer",
    cost=0.3,
    spec={
        "summary": "跨节点Blob生产者：生成大块数据并标记来源节点",
        "args": [
            {"name": "count", "type": "integer", "default": 10,
             "summary": "生成数据项数量"},
            {"name": "size_kb", "type": "integer", "default": 64,
             "summary": "Blob大小（KB）"}
        ],
        "inputs": [],
        "outputs": [
            {"name": "blob_data", "type": "r2r_msgs/msg/Bytes", "method": "rpc", "required": False,
             "summary": "产出的跨节点 blob，绑定到 blob_data 端口"}
        ],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Blob_CrossNodeProducer(R2RPrimitiveBase):
    def execute(self):
        count = self.params.get('count', 10)
        size_kb = self.params.get('size_kb', 64)

        print(f"[CrossNodeProducer] Creating blob with {count} items, ~{size_kb}KB")

        # Generate large test data
        # Node identification is derived from R2R_NODE_UUID (coded by run.sh from manifest), not NODE_ID.
        # The error-reading variable is constant to 'unknown', resulting in the downstream cross_node determination that it is never valid.
        data = {
            'producer_node': os.environ.get('R2R_NODE_UUID', 'unknown'),
            'producer_pid': os.getpid(),
            'timestamp': time.time(),
            'count': count,
            'items': [f"blob_item_{i}" for i in range(count)],
            # Fill to the specified size
            'padding': 'x' * (size_kb * 1024 - 500)  # Preserve metadata space
        }

        blob_data = json.dumps(data).encode('utf-8')
        print(f"[CrossNodeProducer] Blob size: {len(blob_data)} bytes")

        # Add returns to blob, bound to the blob_data output port (lower markup is abandoned, port transfer is only supported)
        success = self.add_return_blob(blob_data, name="crossnode_blob", port="blob_data")
        print(f"[CrossNodeProducer] add_return_blob(port='blob_data') returned: {success}")

        # Writing Execute Tags
        marker_file = '/tmp/r2r_crossnode_producer.txt'
        with open(marker_file, 'w') as f:
            json.dump({
                'timestamp': time.time(),
                'node': data['producer_node'],
                'pid': os.getpid(),
                'blob_size': len(blob_data),
                'count': count
            }, f, indent=2)

        print(f"[CrossNodeProducer] Marker written to {marker_file}")

        return self.create_result(
            True,
            f"Produced {len(blob_data)} bytes blob from node {data['producer_node']}"
        )


# Worker compatibility
UserPrimitive = R2R_Blob_CrossNodeProducer
