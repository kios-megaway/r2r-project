#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
R2R Primitive: Test.ServiceStarter
Service starter -, start main service after all dependent components have been initialised
"""

import time
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.ServiceStarter",
    cost=0.1,
    spec={
        "summary": "服务启动器 - 等待所有组件就绪后启动服务",
        "args": [
            {
                "name": "service_name",
                "summary": "服务名称",
                "type": "string",
                "default": "Main Service"
            },
            {
                "name": "startup_duration",
                "summary": "启动耗时（秒）",
                "type": "number",
                "default": 0.5
            }
        ],
        "inputs": [],
        "outputs": [],
        "waits": [],
        "emits": []  # __success__ is a system signal, not a declaration.
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_ServiceStarter(R2RPrimitiveBase):
    """Service Starter Original Language"""

    def execute(self):
        service_name = self.params.get('service_name', 'Main Service')
        startup_duration = self.params.get('startup_duration', 0.5)

        print(f"[ServiceStarter] 所有依赖组件已就绪，开始启动服务: {service_name}", flush=True)

        # Simulation service startup process
        time.sleep(startup_duration)

        print(f"[ServiceStarter] 服务 {service_name} 启动完成 ✓", flush=True)
        print(f"[ServiceStarter] 系统已就绪，可以接受请求", flush=True)

        return {
            "service": service_name,
            "status": "running",
            "startup_time": startup_duration
        }
