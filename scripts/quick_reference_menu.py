"""Exercise the handbook's project menus through a real terminal."""
import fcntl
import json
import os
from pathlib import Path
import pty
import re
import select
import shlex
import struct
import subprocess
import termios
import time


class Menu:
    def __init__(self, command, cwd, env, log, language):
        self.master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 34, 132, 0, 0))
        self.process = subprocess.Popen(shlex.split(command), cwd=cwd, env=env,
                                        stdin=slave, stdout=slave, stderr=slave,
                                        start_new_session=True)
        os.close(slave)
        self.output = b''
        self.pending = b''
        self.log = log
        self.cwd = cwd
        catalog = Path(__file__).resolve().parents[1] / 'r2r/r2r_core/locales/en.json'
        self.catalog = json.loads(catalog.read_text()) if language == 'en' else {}

    def tr(self, text):
        return self.catalog.get(text, text)

    def wait(self, text):
        target = self.tr(text).encode()
        deadline = time.monotonic() + 30
        while target not in self.pending:
            if self.process.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError(f'Menu did not reach {text!r}:\n' + self.output.decode(errors='replace')[-6000:])
            if select.select([self.master], [], [], .1)[0]:
                try:
                    chunk = os.read(self.master, 65536)
                except OSError:
                    chunk = b''
                self.pending += chunk
                self.output += chunk
        # A screen can arrive in several writes. Wait briefly for its footer too.
        while select.select([self.master], [], [], .03)[0]:
            try:
                chunk = os.read(self.master, 65536)
            except OSError:
                break
            if not chunk:
                break
            self.pending += chunk
            self.output += chunk

    def keys(self, keys, screen):
        self.pending = b''
        os.write(self.master, keys)
        self.wait(screen)

    def move(self, index, screen):
        # All lists clamp at the top; this also works after returning from an editor.
        self.keys(b'\x1b[A' * 24 + b'\x1b[B' * index, screen)

    def field(self, index, value, screen):
        self.move(index, screen)
        self.keys(b'\r', 'Enter 确认   Esc 取消')
        # The line editor starts at the end of the current value.
        current = re.search(rb'> \x1b\[\?25h([^\r\n]*)', self.pending)
        if current is None:
            raise RuntimeError('Line editor value was not visible')
        self.keys(b'\x7f' * len(current[1].decode()) + value.encode() + b'\r', screen)

    def choice(self, index, option, screen, prompt):
        self.move(index, screen)
        self.keys(b'\r', prompt)
        count = {'接口模板': 6, '参数类型': 7, '是否必填': 2, '任务模板': 5, '调用方式': 3}[prompt]
        # These dialogs wrap; new drafts begin at option zero.
        self.keys(b'\x1b[C' * (option % count) + b'\r', screen)

    def snapshot(self, path):
        # Preserve the last complete screen emitted by the CLI, including ANSI colors.
        frame = self.output.rsplit(b'\x1b[2J', 1)[-1]
        frame = frame.replace(str(self.cwd).encode(), b'~/r2r-runtime/' + self.cwd.name.encode())
        path.write_bytes(b'\x1b[2J' + frame)

    def finish(self):
        deadline = time.monotonic() + 30
        while self.process.poll() is None:
            if time.monotonic() > deadline:
                raise RuntimeError('Project menu did not exit')
            if select.select([self.master], [], [], .05)[0]:
                try:
                    self.output += os.read(self.master, 65536)
                except OSError:
                    pass
        if self.process.returncode:
            raise RuntimeError(self.output.decode(errors='replace')[-6000:])

    def close(self):
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait()
        self.log.write_bytes(self.output)
        os.close(self.master)


PROJECT = '↑↓ 移动   Enter 编辑   s 保存   q 取消'
PRIMITIVE = '↑↓ 移动   Enter 编辑   空格 切模式   s 生成   q 取消   ? 帮助'
TASK = '↑↓ 移动   Enter 编辑   s 生成   q 取消'
STEPS = '↑↓ 移动   Enter 编辑/新增   d 删除   Esc/q 返回'
STEP = '↑↓ 移动   Enter 编辑   Esc/q 完成'
PRIMITIVES = '↑↓ 移动   Enter 新建   Esc/q 返回   （改已有：r2r edit primitive <文件>）'
TASKS = 'Enter 新建任务（向导）   Esc/q 返回'


def verify_menu(name, command, *, cwd, env, work, language, guide):
    """Follow the chapter 3–5 menu instructions; retain a screen for CLI images."""
    m = Menu(command, cwd, env, work / ('commands-' + name + '.log'), language)
    screen = work / (name + '.ansi')
    try:
        m.wait(PROJECT)
        if name == 'create-project':
            m.field(0, 'textlab', PROJECT)
            m.move(6, PROJECT)
            m.keys(b'\r', '↑↓ 选择   Enter 编辑   空格 切模式   Esc/q 返回')
            network = '↑↓ 选择   Enter 编辑   空格 切模式   Esc/q 返回'
            for index, value in ((0, '127.0.0.1'), (5, '30928'), (6, '/tmp/r2r_textlab.sock')):
                m.field(index, value, network)
            m.keys(b'q', PROJECT)
            m.snapshot(screen)
        elif name.startswith('scaffold-'):
            kind = name.removeprefix('scaffold-')
            part = guide.split('<!-- verify: ' + name + ' -->', 1)[1].split('<!-- verify:', 1)[0]
            # Values come from the guide's field table, including localized summaries.
            values = re.findall(r'^\|[^|]*\| `([^`]+)` \|$', part, re.M)
            identity, author, version, summary, template = values[:5]
            m.move(7, PROJECT)
            m.keys(b'\r', PRIMITIVES)
            existing = len(list((cwd / 'projects/textlab/primitives/python').glob('R2R_*.py')))
            m.move(existing, PRIMITIVES)
            m.keys(b'\r', PRIMITIVE)
            for index, value in ((0, identity), (12, author), (11, version), (2, summary)):
                m.field(index, value, PRIMITIVE)
            m.choice(14, {'execute': 1, 'handler': 2, 'arbiter': 4}[template], PRIMITIVE, '接口模板')
            if kind == 'execute':
                m.move(3, PRIMITIVE)
                m.keys(b'\r', STEPS)
                m.keys(b'\r', '↑↓ 选择   Enter 编辑   Esc/q 完成')
                argument = '↑↓ 选择   Enter 编辑   Esc/q 完成'
                m.field(0, 'text', argument)
                m.choice(1, 0, argument, '参数类型')  # string is the first argument type
                m.choice(4, 1, argument, '是否必填')
                m.keys(b'q', STEPS)
                m.keys(b'q', PRIMITIVE)
            if kind == 'handler':
                for index, value in ((15, values[5]), (16, values[6])):
                    m.field(index, value, PRIMITIVE)
            m.snapshot(screen)
            m.keys(b's', PRIMITIVES)
            m.keys(b'q', PROJECT)
        else:
            recipe = {
                'task-execute': ('count_once', 0, [('count', 'Count', 0, 'hello R2R')]),
                'task-dag': ('normalize_once', 0, [('clean', 'Normalize', 0, '  hello R2R  '), ('count', 'Count', 0, '${steps.clean.result.text}')]),
                'task-service': ('normalize_shared', 1, [('normalizer', 'Normalize', 1, None), ('first', 'Normalize', 2, {'text': '  hello R2R  '}), ('second', 'Normalize', 2, {'text': '${steps.first.result.text}'})]),
                'task-composition': ('normalize_flow', 2, [('normalizer', 'Normalize', 1, None), ('clean', 'Normalize', 2, {'text': '${request.text}'}), ('finish', 'Normalize', 2, {'text': '${steps.clean.result.text}'})]),
                'task-arbitration': ('normalize_interactive', 3, [('normalizer', 'Normalize', 1, None), ('normalize', 'Normalize', 2, {'from': 'context.intent.slots'})]),
            }[name]
            task_id, mode, steps = recipe
            assert task_id in guide
            m.move(8, PROJECT)
            m.keys(b'\r', TASKS)
            m.keys(b'\r', TASK)
            m.field(0, task_id, TASK)
            m.choice(3, mode, TASK, '任务模板')
            if mode == 3:
                m.field(4, '{"main":{"primitive":"R2R.Acme.RuleArbiter__acme"}}', TASK)
            m.move(2, TASK)
            m.keys(b'\r', STEPS)
            for step_index, (step_id, primitive, call_mode, value) in enumerate(steps):
                m.move(step_index, STEPS)
                m.keys(b'\r', '↑↓ 选择   Enter 确认   Esc 取消')
                # Catalog order is by source filename; select the visible identity rather than a fixed index.
                frame = m.pending.decode(errors='replace')
                ids = re.findall(r'R2R\.Acme\.[A-Za-z]+__acme', frame)
                target = 'R2R.Acme.' + primitive + '__acme'
                m.move(ids.index(target), '↑↓ 选择   Enter 确认   Esc 取消')
                m.keys(b'\r', STEP)
                m.field(0, step_id, STEP)
                if call_mode:
                    m.choice(8, call_mode, STEP, '调用方式')
                    if call_mode == 2:
                        m.field(9, 'normalizer', STEP)
                        if value is not None:
                            m.field(10, json.dumps(value, ensure_ascii=False), STEP)
                else:
                    m.move(3, STEP)
                    m.keys(b'\r', '↑↓ 移动   Enter 改值/新增   d 删除   Esc/q 返回')
                    params = '↑↓ 移动   Enter 改值/新增   d 删除   Esc/q 返回'
                    if primitive == 'Normalize':
                        m.keys(b'\r', 'Enter 确认   Esc 取消')
                        m.keys(b'text\r', 'Enter 确认   Esc 取消')
                        m.keys(value.encode() + b'\r', params)
                    else:
                        m.field(0, value, params)
                    m.keys(b'q', STEP)
                m.keys(b'q', STEPS)
            m.keys(b'q', TASK)
            if mode == 2:
                part = guide.split('<!-- verify: task-composition -->', 1)[1].split('### 5.5', 1)[0]
                values = re.findall(r'^\|[^|]*\| `([^`]+)` \|$', part, re.M)[-3:]
                for index, value in zip((7, 8, 9), values):
                    m.field(index, value, TASK)
            m.snapshot(screen)
            m.keys(b's', TASKS)
            m.keys(b'q', PROJECT)
        m.pending = b''
        os.write(m.master, b's')
        m.finish()
    finally:
        m.close()
    return screen
