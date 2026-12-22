"""Example: Enter the value of the port in preference to the parameter."""
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Math.Add",
    cost=0.05,
    spec={
        "summary": "加法运算",
        "args": [
            {"name": "a", "type": "float", "default": 0.0,
             "summary": "加数a"},
            {"name": "b", "type": "float", "default": 0.0,
             "summary": "加数b"}
        ],
        "inputs": [
            {
                "name": "input_a",
                "summary": "可选的流式输入a",
                "type": "std_msgs/msg/Float64",
                "required": False
            },
            {
                "name": "input_b",
                "summary": "可选的流式输入b",
                "type": "std_msgs/msg/Float64",
                "required": False
            }
        ],
        "outputs": [
            {
                "name": "result",
                "summary": "计算结果",
                "type": "std_msgs/msg/Float64",
                "required": False
            }
        ],
        "result_channels": [{"name": "sum", "type": "float"}],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Math_Add(R2RPrimitiveBase):
    def execute(self):
        a = self.params.get('a', 0.0)
        b = self.params.get('b', 0.0)

        if hasattr(self, 'inputs') and 'input_a' in self.inputs:
            input_a = self.inputs.get('input_a')
            if input_a is not None:
                a = input_a

        if hasattr(self, 'inputs') and 'input_b' in self.inputs:
            input_b = self.inputs.get('input_b')
            if input_b is not None:
                b = input_b

        print(f"[Math.Add] Calculating: {a} + {b}")

        try:
            a = float(a)
            b = float(b)
            result = a + b

            print(f"[Math.Add] Result: {result}")

            if hasattr(self, 'outputs') and 'result' in self.outputs:
                self.outputs['result'] = result

            reply = self.create_result(True, f"{a} + {b} = {result}")
            reply.data = {"sum": result}
            return reply

        except (ValueError, TypeError) as e:
            print(f"[Math.Add] Error: {e}")
            return self.create_result(False, f"Invalid parameters: {e}")


# Gender-compatible name of Worker
UserPrimitive = R2R_Math_Add
