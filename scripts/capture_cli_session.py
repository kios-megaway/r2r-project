"""Capture real CLI output in GNOME Terminal on a private Xvfb display."""
from contextlib import contextmanager
import os
from pathlib import Path
import shlex
import signal
import subprocess
import time


@contextmanager
def display(work):
    with (work / 'xvfb.log').open('w') as log:
        child = subprocess.Popen(['Xvfb', '-displayfd', '1', '-screen', '0', '1600x1050x24',
                                  '-nolisten', 'tcp'], stdout=subprocess.PIPE, stderr=log, text=True)
        try:
            number = child.stdout.readline().strip()
            if not number:
                raise RuntimeError('Xvfb did not allocate a display')
            yield ':' + number
        finally:
            child.terminate()
            child.wait(timeout=10)


def capture(commands, *, cwd, env, log, output, work, wait_for=None, keys=None):
    work.mkdir(parents=True, exist_ok=False)
    status = work / 'exit-status'
    script = work / 'commands.sh'
    script.write_text("set -euo pipefail\ntrap 'printf \"$ %s\\n\" \"$BASH_COMMAND\"' DEBUG\n" + commands + '\n')
    runner = work / 'run.sh'
    command = 'bash ' + shlex.quote(str(script))
    if wait_for:
        command = 'script --quiet --flush --return --command ' + shlex.quote(command) + ' ' + shlex.quote(str(log))
    else:
        command += ' > >(tee ' + shlex.quote(str(log)) + ') 2>&1'
    if keys:
        command = "(sleep 1; printf '%s' " + shlex.quote(keys) + '; sleep 30) | ' + command
    runner.write_text(command + "\nresult=$?\nprintf '%s' \"$result\" > "
                      + shlex.quote(str(status)) + '\nread -r -t 30 || true\n')
    with display(work) as screen:
        terminal_env = dict(env, DISPLAY=screen, NO_AT_BRIDGE='1', GDK_BACKEND='x11')
        for key in ('GNOME_TERMINAL_SERVICE', 'GNOME_TERMINAL_SCREEN', 'DBUS_SESSION_BUS_ADDRESS'):
            terminal_env.pop(key, None)
        launcher = work / 'terminal.sh'
        launcher.write_text('''#!/bin/bash
set -e
profile="$(gsettings get org.gnome.Terminal.ProfilesList default | tr -d "'")"
schema="org.gnome.Terminal.Legacy.Profile:/org/gnome/terminal/legacy/profiles:/:$profile/"
gsettings set "$schema" use-system-font false
gsettings set "$schema" font 'DejaVu Sans Mono 12'
gsettings set "$schema" use-theme-colors false
gsettings set "$schema" background-color '#15212c'
gsettings set "$schema" foreground-color '#e6edf3'
exec gnome-terminal --wait --geometry=132x34 --title='R2R CLI' -- bash ''' + shlex.quote(str(runner)) + '\n')
        with (work / 'terminal.log').open('w') as terminal_log:
            child = subprocess.Popen(['dbus-run-session', '--', 'bash', str(launcher)], cwd=cwd,
                env=terminal_env, stdout=terminal_log, stderr=subprocess.STDOUT, start_new_session=True)
            try:
                deadline = time.monotonic() + 180
                def ready():
                    return (log.exists() and wait_for in log.read_text(errors="replace")) if wait_for else status.exists()
                while not ready():
                    if child.poll() is not None or time.monotonic() >= deadline:
                        raise RuntimeError((work / 'terminal.log').read_text() + (log.read_text() if log.exists() else ''))
                    time.sleep(.1)
                time.sleep(.5)
                output.parent.mkdir(parents=True, exist_ok=True)
                subprocess.run(['/usr/bin/python3', '-c', '''import gi,sys
from PIL import Image
gi.require_version('Gdk','3.0')
from gi.repository import Gdk
root = Gdk.get_default_root_window()
pixbuf = Gdk.pixbuf_get_from_window(root, 0, 0, root.get_width(), root.get_height())
pixbuf.savev(sys.argv[1], 'png', [], [])
image = Image.open(sys.argv[1]).convert('RGB')
image.crop(image.getbbox()).save(sys.argv[1])
''', str(output)], env=terminal_env, check=True)
                if not wait_for and status.read_text() != '0':
                    raise RuntimeError(log.read_text()[-10000:])
            finally:
                if child.poll() is None:
                    os.killpg(child.pid, signal.SIGTERM)
                    child.wait(timeout=10)
