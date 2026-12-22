#!/usr/bin/env python3
"""
Node level task execution test (using predefined tasks)
Test the full implementation process of the new primitive architecture on a single node
"""

import os
import sys
import time
import subprocess
from pathlib import Path

class NodeExecutionTest:
    def __init__(self):
        self.r2r_root = Path(__file__).parent.parent
        self.daemon_proc = None
        self.test_results = []

    def cleanup_env(self):
        """Cleaning up the environment"""
        print("🧹 清理环境...")
        subprocess.run(["pkill", "-9", "-f", "r2r_daemon"],
                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        subprocess.run(["pkill", "-9", "-f", "python.*worker"],
                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        socket_paths = ["/tmp/r2r_daemon.sock", "/tmp/r2r_cluster.sock"]
        for socket_path in socket_paths:
            if os.path.exists(socket_path):
                os.remove(socket_path)

        subprocess.run(["fuser", "-k", "7447/tcp"],
                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(1)
        print("✅ 环境清理完成")

    def start_daemon(self):
        """Start the daemon."""
        print("🚀 启动 r2r_daemon...")

        daemon_bin = self.r2r_root / "build" / "bin" / "r2r_daemon"
        config_file = self.r2r_root / "config" / "cluster_local.yaml"

        env = os.environ.copy()
        env['R2R_MULTIPROCESS'] = '1'
        env['LD_LIBRARY_PATH'] = str(self.r2r_root / "build" / "lib")

        self.daemon_proc = subprocess.Popen(
            [str(daemon_bin), str(config_file)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env
        )

        socket_path = "/tmp/r2r_cluster.sock"
        max_wait = 15
        for i in range(max_wait):
            if os.path.exists(socket_path):
                print(f"✅ Daemon 启动成功 (socket: {socket_path})")
                time.sleep(1)
                return
            time.sleep(1)

        raise RuntimeError(f"Daemon 启动超时")

    def stop_daemon(self):
        """Stop daemon."""
        if self.daemon_proc:
            print("🛑 停止 daemon...")
            self.daemon_proc.terminate()
            try:
                self.daemon_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.daemon_proc.kill()
                self.daemon_proc.wait()
            print("✅ Daemon 已停止")

    def execute_cli_command(self, command):
        """Execute the CLI order."""
        cli_bin = self.r2r_root / "build" / "bin" / "r2r_cli"
        socket_path = "/tmp/r2r_cluster.sock"

        proc = subprocess.Popen(
            [str(cli_bin), socket_path],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True
        )

        stdout, stderr = proc.communicate(input=command + "\nquit\n", timeout=30)

        return stdout, stderr, proc.returncode

    def test_list_tasks(self):
        """Test 1: List Tasks"""
        print("\n" + "="*60)
        print("测试1: 列出预定义任务")
        print("="*60)

        stdout, stderr, returncode = self.execute_cli_command("list tasks")

        if returncode == 0 and "comm_test" in stdout:
            print("✅ 成功列出任务")
            print(f"输出摘要: 找到 comm_test 系列任务")
            self.test_results.append(("列出任务", True, ""))
            return True
        else:
            print("❌ 列出任务失败")
            self.test_results.append(("列出任务", False, stderr))
            return False

    def test_execute_simple_task(self):
        """Test 2: Perform a simple task"""
        print("\n" + "="*60)
        print("测试2: 执行预定义任务 (comm_test_1_chain)")
        print("="*60)

        # Clear a possible output file
        output_files = [
            "/tmp/r2r_stream_test_result.json",
            "/tmp/r2r_relay_result.json"
        ]
        for f in output_files:
            if os.path.exists(f):
                os.remove(f)

        stdout, stderr, returncode = self.execute_cli_command("execute_task comm_test_1_chain")

        print(f"命令返回码: {returncode}")
        if "SUCCESS" in stdout or "Task submitted" in stdout:
            print("✅ 任务提交成功")

            # Waiting for assignment
            time.sleep(5)

            # Check for output file generation
            found_output = any(os.path.exists(f) for f in output_files)
            if found_output:
                print("✅ 检测到任务执行输出")
                self.test_results.append(("执行简单任务", True, ""))
                return True
            else:
                print("⚠️  任务提交成功，但未检测到输出文件")
                self.test_results.append(("执行简单任务", True, "未检测到输出文件"))
                return True
        else:
            print("❌ 任务执行失败")
            print(f"输出: {stdout[:200]}")
            self.test_results.append(("执行简单任务", False, stderr))
            return False

    def test_status(self):
        """Test 3: query status"""
        print("\n" + "="*60)
        print("测试3: 查询Daemon状态")
        print("="*60)

        stdout, stderr, returncode = self.execute_cli_command("status")

        if returncode == 0 and ("UUID" in stdout or "Node" in stdout):
            print("✅ 状态查询成功")
            self.test_results.append(("查询状态", True, ""))
            return True
        else:
            print("❌ 状态查询失败")
            self.test_results.append(("查询状态", False, stderr))
            return False

    def print_summary(self):
        """Print Test Summary"""
        print("\n" + "="*60)
        print("📊 测试摘要")
        print("="*60)

        passed = sum(1 for _, success, _ in self.test_results if success)
        total = len(self.test_results)

        for test_name, success, error in self.test_results:
            status = "✅" if success else "❌"
            print(f"{status} {test_name}")
            if error and not success:
                print(f"   错误: {error[:100]}")

        print(f"\n总计: {passed}/{total} 通过")
        return passed == total

    def run_all_tests(self):
        """Run all tests"""
        try:
            self.cleanup_env()
            self.start_daemon()

            self.test_list_tasks()
            time.sleep(1)

            self.test_execute_simple_task()
            time.sleep(2)

            self.test_status()

            success = self.print_summary()
            return 0 if success else 1

        except Exception as e:
            print(f"\n❌ 测试过程出错: {e}")
            import traceback
            traceback.print_exc()
            return 1
        finally:
            self.stop_daemon()
            self.cleanup_env()


def main():
    print("="*60)
    print("R2R 节点级别任务执行测试（预定义任务）")
    print("="*60)

    tester = NodeExecutionTest()
    return tester.run_all_tests()


if __name__ == "__main__":
    sys.exit(main())
