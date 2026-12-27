#!/usr/bin/env python3
"""`mico reset` swaps the daemon and keeps the running chats.

Against an isolated daemon and a stand-in for claude: `mico reset` in a
terminal reloads the daemon in place without restarting the listed agent, and
attaches to it; with no daemon running it only starts one.
Run: python3 tests/daemon_reset.py build/mico
"""
import os
from pathlib import Path
import pty
import signal
import subprocess
import sys
import tempfile
import termios
import time

binary = str(Path(sys.argv[1] if len(sys.argv) > 1 else 'build/mico').resolve())
SESSION = '0f8e2c1a-5b7d-4e3f-9a6c-2d1b0e9f8a7c'

# Claude as far as mico can tell: a working spinner, then an idle prompt.
FAKE_CLAUDE = r'''#!/usr/bin/env python3
import os, sys, time
# mico also asks claude what commands and models it offers; not a session.
if '--resume' not in sys.argv:
    sys.exit(0)
with open(os.path.join(os.environ['HOME'], 'argv.log'), 'a') as f:
    f.write(' '.join(sys.argv[1:2] + sys.argv[2:3]) + '\n')
with open(os.path.join(os.environ['HOME'], 'agent.pid'), 'w') as f:
    f.write(str(os.getpid()))
# More than a single pty read budget and many chunks of reload state.
sys.stdout.write(('progress ' + 'x' * 52 + '\r\n') * 10000)
sys.stdout.write('✻ Working… (esc to interrupt)\r\n')
sys.stdout.flush()
open(os.path.join(os.environ['HOME'], 'output.done'), 'w').close()
time.sleep(2)
sys.stdout.write('\x1b[2J\x1b[H> \r\n')
sys.stdout.flush()
time.sleep(600)
'''




def wait_for(what, check, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if check():
            return
        time.sleep(0.05)
    raise AssertionError(f'timed out waiting for {what}')


with tempfile.TemporaryDirectory(prefix='mico-daemon-reset-') as directory:
    root = Path(directory)
    work = root / 'work'
    work.mkdir()
    (root / 'bin').mkdir()
    fake = root / 'bin/claude'
    fake.write_text(FAKE_CLAUDE)
    fake.chmod(0o755)
    transcript = root / '.claude/projects/fixture' / f'{SESSION}.jsonl'
    transcript.parent.mkdir(parents=True)
    transcript.write_text('{"type":"user","message":{"content":"hello"},"cwd":"%s"}\n' % work)
    state = root / 'state/mico'
    state.mkdir(parents=True)
    (state / 'running').write_text(f'claude\t{SESSION}\t{work}\n')
    argv_log = root / 'argv.log'
    pidfile_dir = root / 'mico'

    env = dict(os.environ, HOME=directory, XDG_CONFIG_HOME=str(root / 'config'),
               XDG_STATE_HOME=str(root / 'state'), XDG_RUNTIME_DIR=directory,
               PATH=f'{root / "bin"}:{os.environ.get("PATH", "")}', TERM='xterm', MICO_SCOPES='0')
    env.pop('DISPLAY', None)
    env.pop('WAYLAND_DISPLAY', None)
    address = root / 'mico/default.sock'

    def reset_in_terminal():
        """Runs `mico reset` on a pty; returns (pid, fd) of the client."""
        pid, fd = pty.fork()
        if pid == 0:
            os.chdir(work)
            os.execve(binary, [binary, 'reset'], env)
        os.set_blocking(fd, False)  # let the detach deadline run on a quiet terminal
        return pid, fd

    def finish(pid, fd):
        # The daemon can log the reload before the client enters raw mode.
        # TCSAFLUSH would discard a detach key sent during that interval.
        wait_for('the attached terminal', lambda: not (termios.tcgetattr(fd)[3] & termios.ICANON), 5)
        try:
            os.write(fd, b'q')  # detach
        except OSError:
            pass
        end = time.monotonic() + 10
        while time.monotonic() < end:
            try:
                if os.waitpid(pid, os.WNOHANG)[0]:
                    break
            except ChildProcessError:
                break
            try:
                os.read(fd, 1 << 16)
            except OSError:
                pass
            time.sleep(0.05)
        else:
            os.kill(pid, signal.SIGKILL)
            os.waitpid(pid, 0)
            raise AssertionError('the client did not detach')

    def kill_daemon():
        subprocess.run([binary, 'kill'], env=env, cwd=work, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL, timeout=15)

    def drain(fd):
        try:
            os.read(fd, 1 << 16)
        except OSError:
            pass

    try:
        # No daemon: reset starts one, which resumes the listed agent.
        pid, fd = reset_in_terminal()
        wait_for('a daemon', address.exists, 10)
        wait_for('claude to be resumed', lambda: argv_log.exists() and SESSION in argv_log.read_text(), 10)
        wait_for('terminal output to drain', (root / 'output.done').exists, 10)
        drain(fd)
        assert len(argv_log.read_text().splitlines()) == 1, argv_log.read_text()
        agent_pid = int((root / 'agent.pid').read_text())
        daemon_pid = int((state / 'daemon').read_text().split()[0])
        finish(pid, fd)

        # A daemon running: reset execs it in place, and never resumes the agent.
        pid, fd = reset_in_terminal()
        log = state / 'mico.log'
        wait_for('the reload', lambda: log.exists() and 'reload complete' in log.read_text(), 15)
        assert len(argv_log.read_text().splitlines()) == 1, argv_log.read_text()
        assert int((root / 'agent.pid').read_text()) == agent_pid
        assert int((state / 'daemon').read_text().split()[0]) == daemon_pid
        assert 'memfd:mico-handoff' not in Path(f'/proc/{daemon_pid}/maps').read_text()
        os.kill(agent_pid, 0)
        assert all(f'--resume {SESSION}' in line for line in argv_log.read_text().splitlines())
        wait_for('the new daemon', address.exists, 5)
        finish(pid, fd)
    finally:
        kill_daemon()

print('ok')
