#!/usr/bin/env python3
"""Each agent, and the daemon, in a systemd scope of its own.

Where a systemd user manager runs scopes (it skips elsewhere): a client starts
the daemon in a scope of its own, the daemon starts an agent in another, and
killing the agent's whole scope, as systemd-oomd does under memory pressure,
takes that agent and what it ran but leaves the daemon, which logs it.
Run: python3 tests/agent_scopes.py build/mico
"""
import os
from pathlib import Path
import pty
import select
import subprocess
import sys
import tempfile
import time

binary = str(Path(sys.argv[1] if len(sys.argv) > 1 else 'build/mico').resolve())
SESSION = '3d2c1b0a-9f8e-4d7c-8b6a-5f4e3d2c1b0a'
SECOND = '7d2c1b0a-9f8e-4d7c-8b6a-5f4e3d2c1b0b'

# Claude as far as mico can tell, and a heavy process of its own, as an
# agent's build or test would be.
FAKE_CLAUDE = r'''#!/usr/bin/env python3
import os, signal, subprocess, sys, time
if '--resume' not in sys.argv:
    kind = 'commands' if '--input-format' in sys.argv else 'models'
    with open(os.path.join(os.environ['HOME'], kind + '.group'), 'w') as f:
        f.write(open('/proc/self/cgroup').read())
    sys.exit(0)
child = subprocess.Popen(['sleep', '600'])
path = os.path.join(os.environ['HOME'], sys.argv[sys.argv.index('--resume') + 1] + '.pid')
def saw_stop(signum, frame):
    signal.signal(signal.SIGTERM, signal.SIG_DFL)
    open(path + '.stop', 'w').write(str(signum))
signal.signal(signal.SIGTERM, saw_stop)
open(path + '.tmp', 'w').write(f'{os.getpid()} {child.pid}\n')
with open(path + '.jobs', 'w') as f:
    f.write(' '.join(os.getenv(k, '-') for k in ('CMAKE_BUILD_PARALLEL_LEVEL', 'MAKEFLAGS', 'CARGO_BUILD_JOBS')))
os.rename(path + '.tmp', path)
sys.stdout.write('> \r\n')
sys.stdout.flush()
time.sleep(600)
'''


def wait_for(what, check, seconds=15, drain=None):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if check():
            return
        if drain:
            drain()
        time.sleep(0.05)
    raise AssertionError(f'timed out waiting for {what}')


def cgroup_of(pid):
    line = Path(f'/proc/{pid}/cgroup').read_text().splitlines()[0]
    return Path('/sys/fs/cgroup') / line.split(':', 2)[2].lstrip('/')


def alive(pid):
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False


with tempfile.TemporaryDirectory(prefix='mico-scopes-') as directory:
    root = Path(directory)
    work = root / 'work'
    work.mkdir()
    (root / 'bin').mkdir()
    fake = root / 'bin/claude'
    fake.write_text(FAKE_CLAUDE)
    fake.chmod(0o755)
    for session in (SESSION, SECOND):
        transcript = root / '.claude/projects/fixture' / f'{session}.jsonl'
        transcript.parent.mkdir(parents=True, exist_ok=True)
        transcript.write_text('{"type":"user","message":{"content":"hello"},"cwd":"%s"}\n' % work)
    (root / 'state/mico').mkdir(parents=True)
    (root / 'state/mico/running').write_text(f'claude\t{SESSION}\t{work}\nclaude\t{SECOND}\t{work}\n')
    env = dict(os.environ, HOME=directory, XDG_CONFIG_HOME=str(root / 'config'),
               XDG_STATE_HOME=str(root / 'state'), XDG_RUNTIME_DIR=directory,
               PATH=f'{root / "bin"}:{os.environ.get("PATH", "")}')
    env.pop('MICO_SCOPES', None)
    for k in ('CMAKE_BUILD_PARALLEL_LEVEL', 'MAKEFLAGS', 'GNUMAKEFLAGS', 'MFLAGS'):
        env.pop(k, None)
    env['CARGO_BUILD_JOBS'] = '3'
    # Keep launch timing deterministic even on a busy CI runner.
    (root / 'config/mico').mkdir(parents=True)
    (root / 'config/mico/ram-guard').write_text('off\n')
    env.pop('DISPLAY', None)
    env.pop('WAYLAND_DISPLAY', None)
    # Keep mico's socket isolated but let systemd-run find the real user
    # manager's private socket even when it ignores DBUS_SESSION_BUS_ADDRESS.
    private = Path(f'/run/user/{os.getuid()}/systemd/private')
    if private.is_socket():
        (root / 'systemd').mkdir()
        (root / 'systemd/private').symlink_to(private)
    probe = subprocess.run(['systemd-run', '--user', '--scope', '--quiet', '--collect', 'true'],
                           env=env, capture_output=True, text=True)
    if probe.returncode:
        print('agent scopes: skipped, no systemd user scopes here', probe.stderr)
        sys.exit(0)
    avoid = subprocess.run(['systemd-run', '--user', '--scope', '--quiet', '--collect',
                            '--property=ManagedOOMPreference=avoid', '--', 'true'],
                           env=env, capture_output=True).returncode == 0
    pidfile = root / 'state/mico/daemon'
    log = root / 'state/mico/mico.log'

    # A client on a terminal of its own starts the daemon, as `mico` does.
    client, master = pty.fork()
    if client == 0:
        os.chdir(work)
        os.execve(binary, [binary], env)

    screen = bytearray()

    def drain():
        while select.select([master], [], [], 0)[0]:
            try:
                data = os.read(master, 65536)
                if not data:
                    return
                screen.extend(data)
            except OSError:
                return

    daemon = 0
    try:
        wait_for('the daemon', lambda: pidfile.exists() and pidfile.read_text().split(), drain=drain)
        daemon = int(pidfile.read_text().split()[0])
        unit = cgroup_of(daemon).name
        assert unit.startswith('mico-daemon-') and unit.endswith('.scope'), (unit, log.read_text())
        boot = Path('/proc/sys/kernel/random/boot_id').read_text().strip().replace('-', '')
        assert pidfile.read_text().split()[3:] == [boot, unit]
        if avoid:
            preference = subprocess.check_output(['systemctl', '--user', 'show', unit,
                                                  '-p', 'ManagedOOMPreference', '--value'], env=env, text=True)
            assert preference.strip() == 'avoid', preference
            print('agent scopes: daemon requests ManagedOOMPreference=avoid')

        # The agent the daemon resumes, in a scope of its own.
        agent_pid = root / f'{SESSION}.pid'
        other_pid = root / f'{SECOND}.pid'
        wait_for('both agents', lambda: agent_pid.exists() and other_pid.exists(), drain=drain)
        agent, heavy = (int(x) for x in agent_pid.read_text().split())
        other = int(other_pid.read_text().split()[0])
        assert Path(str(agent_pid) + '.jobs').read_text() == '2 -j2 3', 'build defaults or override lost'
        group = cgroup_of(agent)
        assert cgroup_of(other) != group and cgroup_of(other).parent == group.parent
        agent_unit = group.name
        assert agent_unit.startswith('mico-claude-') and agent_unit.endswith('.scope'), f'the agent runs in {agent_unit}'
        assert cgroup_of(heavy) == group, 'what the agent runs is not in its scope'
        assert 'user.oomd_avoid' not in os.listxattr(group), 'the daemon preference leaked to an agent'
        for kind in ('commands', 'models'):
            record = root / (kind + '.group')
            wait_for(kind + ' probe', lambda: record.exists() and record.read_text(), drain=drain)
            helper = Path('/sys/fs/cgroup' + record.read_text().strip().split(':', 2)[2])
            assert helper.name.startswith(f'mico-{kind}-{daemon}-') and helper.parent == group.parent, helper
        print('agent scopes: discovery helpers run in their own agent scopes')
        if (group / 'memory.high').exists():
            assert group.parent.name == f'app-mico{daemon}.slice', group
            assert group.parent not in cgroup_of(daemon).parents, 'the daemon shares the throttle'
            total = int(Path('/proc/meminfo').read_text().split('MemTotal:')[1].split()[0]) * 1024
            high = int((group.parent / 'memory.high').read_text())
            assert abs(high - total * .60) < 1024 * 1024, (high, total)
            assert (group.parent / 'memory.max').read_text().strip() == 'max'
            print(f'agent scopes: shared soft limit {high / 2**30:.2f} GiB, no hard limit')
            # The last row of Settings changes the existing slice.
            os.write(master, b':settings\r')
            view = root / 'config/mico/view'
            wait_for('the Settings tab', lambda: view.exists() and 'tab settings' in view.read_text().lower(), drain=drain)
            os.write(master, b'\x1b[F\x1b[D')
            setting = root / 'config/mico/agent-ram'
            wait_for('45% preference', lambda: setting.exists() and setting.read_text().strip() == '45', drain=drain)
            limit = group.parent / 'memory.high'
            wait_for('45% live limit', lambda: abs(int(limit.read_text()) - total * .45) < 1024 * 1024, drain=drain)
            os.write(master, b'\x1b[D')
            wait_for('throttle off', lambda: limit.read_text().strip() == 'max', drain=drain)

            def menu(keys, label):
                drain()
                screen.clear()
                os.write(master, keys)
                wait_for(label, lambda: label in screen, drain=drain)

            # Hard limits need a second decision, defaulting to cancel. Use
            # only the tiny stand-ins in our own slice. Never induce an OOM.
            ram = group.parent / 'memory.max'
            swap = group.parent / 'memory.swap.max'
            ram_pref = root / 'config/mico/agent-ram-max'
            swap_pref = root / 'config/mico/agent-swap-max'
            menu(b'\x1b[A\x1b[C', b'jobs may be killed')
            menu(b'\r', b'\x1b[')  # let the cancel repaint before reopening
            menu(b'\x1b[C', b'jobs may be killed')
            assert ram.read_text().strip() == 'max' and not ram_pref.exists()
            os.write(master, b'\x1b[F\r')
            wait_for('95% RAM ceiling', lambda: ram.read_text().strip() != 'max', drain=drain)
            wait_for('saved RAM ceiling', lambda: ram_pref.exists() and ram_pref.read_text().strip() == '95', drain=drain)
            assert abs(int(ram.read_text()) - total * .95) < 1024 * 1024
            if swap.exists():
                assert swap.read_text().strip() == 'max'
                menu(b'\x1b[A\x1b[C', b'jobs may be killed')
                os.write(master, b'\x1b[F\r')
                wait_for('4 GiB swap ceiling', lambda: swap.read_text().strip() == str(4 << 30), drain=drain)
                wait_for('saved swap ceiling', lambda: swap_pref.exists() and swap_pref.read_text().strip() == '4', drain=drain)
                menu(b'\x1b[D', b'jobs may be killed')
                os.write(master, b'\x1b[B\r')
                wait_for('swap ceiling off', lambda: swap.read_text().strip() == 'max', drain=drain)
                assert swap_pref.read_text().strip() == 'off'
                assert ram.read_text().strip() != 'max'
                os.write(master, b'\x1b[B')
            menu(b'\x1b[D', b'jobs may be killed')
            os.write(master, b'\x1b[B\r')
            wait_for('RAM ceiling off', lambda: ram.read_text().strip() == 'max', drain=drain)
            assert ram_pref.read_text().strip() == 'off'
            assert limit.read_text().strip() == 'max'
            assert alive(agent) and alive(other) and alive(heavy)
            print('agent scopes: hard limits can be confirmed and released independently')

            # The picker acts only on this agent. No pressure or large allocations needed.
            if os.access(group / 'memory.high', os.W_OK):
                menu(b':memory\r', b'available')
                assert b'Scope ' in screen and b'file ' in screen, screen[-1024:]
                menu(str(agent).encode() + b'\r', b'Throttle')
                os.write(master, b'\r')
                wait_for('manual throttle', lambda: (group / 'memory.high').read_text().strip() != 'max', drain=drain)
                assert (group / 'memory.max').read_text().strip() == 'max'
                assert (cgroup_of(other) / 'memory.high').read_text().strip() == 'max'
                menu(b':memory\r', b'available')
                menu(str(agent).encode() + b'\r', b'Release')
                os.write(master, b'\r')
                wait_for('release', lambda: (group / 'memory.high').read_text().strip() == 'max', drain=drain)
                assert alive(agent) and alive(other) and alive(heavy)
                print('agent scopes: manual throttle and release passed')

                # Just opening the confirmation must not signal anything. The
                # stand-in records its first SIGTERM and keeps running.
                marker = Path(str(agent_pid) + '.stop')
                menu(b':memory\r', b'available')
                menu(str(agent).encode() + b'\r', b'Throttle')
                menu(b'\x1b[F\r', b'Cancel')
                assert not marker.exists()
                os.write(master, b'\x1b[F\r')
                wait_for('confirmed stop', lambda: marker.exists() and marker.read_text() == '15', drain=drain)
                assert not Path(str(other_pid) + '.stop').exists()
                print('agent scopes: confirmed process stop passed')

        # Killed for memory: the whole scope, outright.
        subprocess.run(['systemctl', '--user', 'kill', '--signal=SIGKILL', agent_unit], env=env, check=True)
        wait_for('the agent to go', lambda: not alive(agent) and not alive(heavy), drain=drain)
        wait_for('the log of it', lambda: 'session KILLED (SIGKILL)' in log.read_text(), drain=drain)
        drain()
        assert alive(daemon), 'killing an agent\'s scope took the daemon'
        assert alive(other), 'killing an agent\'s scope took the other agent'
        assert agent_unit in log.read_text(), 'the log does not name the scope to look up'
        print('agent scopes: daemon and agent in scopes of their own; an agent killed alone passed')
    finally:
        subprocess.run([binary, 'kill'], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if daemon:
            end = time.monotonic() + 10
            while alive(daemon) and time.monotonic() < end:
                drain()
                time.sleep(0.05)
        try:
            os.kill(client, 9)
        except ProcessLookupError:
            pass
        os.waitpid(client, 0)
        os.close(master)
