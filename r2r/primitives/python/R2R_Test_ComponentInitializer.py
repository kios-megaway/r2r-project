#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
R2R Primitive: Test.ComponentInitializer
Initialization process for components initialifier - simulation system components
"""

import time
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.ComponentInitializer",
    cost=0.1,
    spec={
        "summary": "组件初始化器 - 模拟组件初始化过程",
        "args": [
            {
                "name": "component_name",
                "summary": "组件名称",
                "type": "string",
                "default": "Unknown Component"
            },
            {
                "name": "init_duration",
                "summary": "初始化耗时（秒）",
                "type": "number",
                "default": 1.0
            }
        ],
        "inputs": [],
        "outputs": [],
        "waits": [],
        "emits": [
            {
                "name": "done",
                "summary": "组件初始化完成信号"
            }
        ]
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_ComponentInitializer(R2RPrimitiveBase):
    """Component Initializer Original Language"""

    def execute(self):
        component_name = self.params.get('component_name', 'Unknown Component')
        init_duration = self.params.get('init_duration', 1.0)

        print(f"[ComponentInitializer] 开始初始化组件: {component_name}", flush=True)
        print(f"[ComponentInitializer] 预计耗时: {init_duration} 秒", flush=True)

        # Simulate initialization process
        time.sleep(init_duration)

        print(f"[ComponentInitializer] 组件 {component_name} 初始化完成 ✓", flush=True)

        # Send a complete signal.
        self.emit_signal('done', {
            "component": component_name,
            "timestamp": time.time()
        })

        # Return to standard PrimitiveResult
        result = self.create_result(True, f"Component {component_name} initialized successfully")
        result.add_data("component", component_name)
        result.add_data("duration", init_duration)
        result.add_data("status", "initialized")
        return result
