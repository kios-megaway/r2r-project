"""
R2R Primitive: Test.Marker
The function : writes in the execution tag file to verify the actual performance of the task
"""
import time
import json
import os
import sys
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.Marker",
    cost=0.1,
    spec={
        "summary": "写入执行标记文件",
        "args": [
            {"name": "marker_file", "type": "string", "default": "/tmp/r2r_marker.json",
             "summary": "标记文件路径"},
            {"name": "marker_content", "type": "string", "default": "executed",
             "summary": "标记内容"},
            {"name": "sleep", "type": "float", "default": 0.0,
             "summary": "执行前延迟（秒）"}
        ],
        "inputs": [],
        "outputs": [],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_Marker(R2RPrimitiveBase):
    """Tag File Writing Original Language"""

    def execute(self):
        """Execute tag writing"""
        # Fetch parameters from self.params
        marker_file = self.params.get('marker_file', '/tmp/r2r_marker.json')
        marker_content = self.params.get('marker_content', 'executed')
        sleep_sec = self.params.get('sleep', 0)

        print(f"[Marker] Writing to {marker_file}")

        # Optional Delays
        if sleep_sec > 0:
            time.sleep(sleep_sec)

        # Write tags. Plus py_version: When naming a gold standard for environmental route certification - the B side bound py311
        # This is 3.11.x, A, and the default environment is 3.8.x, and the contrast is proof of where the primitive is.
        # Interpretor, silent downgrade (the error of route would also be COMPLETED, just the wrong version).
        marker = {
            "timestamp": time.time(),
            "content": marker_content,
            "pid": os.getpid(),
            "py_version": sys.version.split()[0],
            "node": os.environ.get("R2R_NODE_UUID", "unknown"),
        }

        # Make sure the directory exists.
        directory = os.path.dirname(marker_file)
        if directory and not os.path.exists(directory):
            os.makedirs(directory, exist_ok=True)

        # Writing files
        with open(marker_file, 'w') as f:
            json.dump(marker, f, indent=2)

        print(f"[Marker] Success: {marker_file}")

        return self.create_result(True, f"Marker written to {marker_file}")


# Gender-compatible name of Worker
UserPrimitive = R2R_Test_Marker
