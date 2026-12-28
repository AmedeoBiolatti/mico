#!/usr/bin/env python3
"""The web view over a bad connection: a real daemon, a real page (headless
Chrome) whose socket is cut or loses its answers, and an agent that writes
down every message typed into it.

A message goes out again until mico says the agent has it, and the agent gets
it once, whether the message or only the answer was lost; it outlives the page;
it waits for a dialog to be answered; given up, it can be sent again or edited.
A page in the background still notices that its connection died.
The parts without a browser run everywhere; the rest is skipped without Chrome.
Run: python3 tests/web_offline.py build/mico
"""
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time

from web_page import Page
from web_socket import WebSocket, free_port, proof

binary = str(Path(sys.argv[1] if len(sys.argv) > 1 else 'build/mico').resolve())
chrome = next((p for p in (shutil.which(n) for n in ('google-chrome', 'google-chrome-stable', 'chromium',
                                                      'chromium-browser', 'chrome')) if p), None)
SESSION = '7d1f0a52-3c4b-4d5e-8f60-718293a4b5c6'

# Claude's idle box, or its permission dialog while `ask` is there. What is
# entered goes to `said`, a line each, and to the transcript as claude writes it.
AGENT = r'''#!/usr/bin/env python3
import json, os, select, sys, tty
if '--resume' not in sys.argv:
    sys.exit(0)
tty.setraw(0)
root = os.environ['FIXTURE_ROOT']
BOX = '\u2500' * 40 + '\r\n\u276f \r\n' + '\u2500' * 40 + '\r\n'
ASK = ('\u2500' * 60 + '\r\n Bash command\r\n   touch fixture.txt\r\n\r\n Do you want to proceed?\r\n'
       ' \u276f 1. Yes\r\n   2. No\r\n\r\n Esc to cancel \u00b7 Tab to amend\r\n')
shown, typed = None, b''
while True:
    want = ASK if os.path.exists(root + '/ask') else BOX
    if want != shown:
        os.write(1, ('\x1b[2J\x1b[H' + want).encode())
        shown = want
    if not select.select([0], [], [], 0.05)[0]:
        continue
    typed += os.read(0, 4096)
    while b'\r' in typed:
        line, typed = typed.split(b'\r', 1)
        text = line.replace(b'\x1b[200~', b'').replace(b'\x1b[201~', b'').decode()
        with open(root + '/said', 'a') as f:
            f.write(text + '\n')
        with open(os.environ['FIXTURE_TRANSCRIPT'], 'a') as f:
            f.write(json.dumps({'type': 'user', 'timestamp': '2026-10-03T10:00:00.000Z',
                                'message': {'role': 'user', 'content': text}}, separators=(',', ':')) + '\n')
'''

# The page's network: `up` false, no socket opens; `loseAnswers` n, the next n
# answers are lost, and the connection with them. Kept over a reload.
NETWORK = r'''
  window.net = Object.assign({up: true, loseAnswers: 0, dropPong: false}, JSON.parse(sessionStorage.net || '{}'));
  window.sends = [];
  window.sockets = 0;
  window.WebSocket = class extends WebSocket {
    constructor(...args) {
      super(...args);
      window.sockets++;
      if (!net.up) this.close();
      this.addEventListener('message', e => {
        const {type} = JSON.parse(e.data);
        if (type === 'pong' && net.dropPong) e.stopImmediatePropagation();
        if (type !== 'result' || !net.loseAnswers) return;
        net.loseAnswers--;
        e.stopImmediatePropagation();
        this.close();
      });
    }
    send(data) {
      const m = JSON.parse(data);
      if (m.type === 'send') sends.push(m);
      super.send(data);
    }
  };
'''

failures = []


def check(ok, what):
    if not ok:
        failures.append(what)
        print(f'FAIL web offline: {what}')


def until(what, seconds=15):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if what():
            return True
        time.sleep(0.05)
    return False


with tempfile.TemporaryDirectory(prefix='mico-offline-', ignore_cleanup_errors=True) as directory:
    root = Path(directory)
    work = root / 'work'
    work.mkdir()
    (root / 'bin').mkdir()
    agent = root / 'bin/claude'
    agent.write_text(AGENT)
    agent.chmod(0o755)
    chat = root / '.claude/projects/-work' / f'{SESSION}.jsonl'
    chat.parent.mkdir(parents=True)
    chat.write_text(''.join(json.dumps(r, separators=(',', ':')) + '\n' for r in [
        {'type': 'user', 'cwd': str(work), 'sessionId': SESSION, 'timestamp': '2026-10-03T09:00:00.000Z',
         'message': {'role': 'user', 'content': 'Do it'}},
        {'type': 'ai-title', 'aiTitle': 'Offline fixture', 'sessionId': SESSION}]))
    port = free_port()
    (root / 'mico').mkdir(mode=0o700)
    (root / 'mico/folders').write_text(f'{work}\n')
    (root / 'mico/web').write_text(f'on {port}\n')
    env = dict(os.environ, HOME=directory, XDG_CONFIG_HOME=directory, XDG_STATE_HOME=directory, XDG_RUNTIME_DIR=directory,
               PATH=f'{root / "bin"}:{os.environ.get("PATH", "")}', FIXTURE_ROOT=directory, FIXTURE_TRANSCRIPT=str(chat))
    env.pop('DISPLAY', None)
    daemon = subprocess.Popen([binary, '--daemon'], cwd=work, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    debug_port = free_port()
    browser = chrome and subprocess.Popen(
        [chrome, '--headless=new', '--no-sandbox', '--disable-gpu', '--disable-extensions',
         f'--user-data-dir={root / "chrome"}', f'--remote-debugging-port={debug_port}', 'about:blank'],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def reachable(p):
        try:
            socket.create_connection(('127.0.0.1', p), timeout=0.1).close()
            return True
        except OSError:
            return False

    said = lambda: (root / 'said').read_text().splitlines() if (root / 'said').exists() else []

    try:
        assert until(lambda: reachable(port)), 'the daemon never listened'
        token = (root / 'mico/web-token').read_text().strip()

        # ---- the protocol: a message repeated under its id is sent once
        ws = WebSocket(port, token)

        def ask(ws, **msg):
            rid = str(time.monotonic_ns())
            ws.send({**msg, 'rid': rid})
            end = time.monotonic() + 15
            while time.monotonic() < end:
                for m in ws.messages(2, until=1):
                    if m.get('type') == 'result' and m.get('rid') == rid:
                        return m
            raise AssertionError(f'no answer to {msg}')

        hello = ws.messages(5, until=1)[0]
        check(hello.get('type') == 'hello' and hello.get('run'), 'hello names the daemon process')
        key = ask(ws, type='resume', agent='claude', id=SESSION, fork=False)['key']
        def deliver(ws, **msg):
            """Sent until taken: the agent may be starting, or still taking the last one."""
            end = time.monotonic() + 20
            while True:
                r = ask(ws, type='send', key=key, **msg)
                if r['ok'] or time.monotonic() > end:
                    return r['ok']
                check(r.get('retry') is True, f'refused only for now, it says so: {r}')
                time.sleep(0.2)
        check(deliver(ws, text='one', id='m1'), 'a message with an id is sent')
        other = WebSocket(port, token)  # as after a reconnect
        check(ask(other, type='send', key=key, text='one', id='m1')['ok'], 'sent again under it, it is answered as sent')
        check(deliver(other, text='two', id='m2'), 'and another after it')
        check(until(lambda: said() == ['one', 'two']), f'and the agent gets each once: {said()}')
        check('retry' not in ask(other, type='send', key=key + 99, text='x', id='m3'), 'no agent is not worth a retry')

        # ---- a page that lost its socket takes its own place
        def join(name):
            s = WebSocket(port, None)
            nonce = s.messages(5, until=1)[0]['nonce']
            s.send({'type': 'auth', 'proof': proof(token, nonce), 'client': name})
            assert s.messages(5, until=1)[0]['type'] == 'hello'
            return s

        def closed(s):
            s.sock.settimeout(1)
            try:
                while s.sock.recv(65536):
                    pass
                return True
            except socket.timeout:
                return False
        lost, neighbour = join('page-a'), join('page-b')
        join('page-a')
        check(closed(lost), 'a page connecting again lets its old connection go')
        check(not closed(neighbour), 'and no other page\'s')

        if not chrome:
            print('web offline: the page skipped, no Chrome or Chromium here')
            sys.exit(1 if failures else 0)

        # ---- the page
        assert until(lambda: reachable(debug_port), 60), 'the browser never opened its debugging port'
        page = Page(debug_port, '')
        page.call('Page.addScriptToEvaluateOnNewDocument', source=NETWORK)
        page.open(f'http://127.0.0.1:{port}/#token={token}&chat={chat}', 390, 800, True)
        ready = "connected && st.listed && !!liveAgent() && !document.getElementById('prompt').hidden"
        assert page.wait(ready), 'the chat never opened: ' + str(page.eval(
            "JSON.stringify([location.href, typeof net, window.sockets, connected, st.listed, st.chat, st.agents, "
            "$('banner').textContent])"))
        write = lambda text: page.eval(f"(() => {{ const t = $('prompt-text'); t.value = {json.dumps(text)}; "
                                       "t.dispatchEvent(new Event('input')); $('prompt').requestSubmit(); return t.value; })()")
        out = lambda: page.eval("[...document.querySelectorAll('#outbox .ev.unsent')].map(n => [n.classList[3], "
                                "n.querySelector('.bubble').textContent, n.querySelector('.out-note').textContent, "
                                "[...n.querySelectorAll('button')].map(b => b.textContent)])")
        stored = "Object.keys(localStorage).filter(k => k.startsWith('mico.out.')).length"
        press = lambda label: page.eval(f"[...document.querySelectorAll('#outbox button')].find(b => b.textContent === '{label}').click()")
        shot = 0

        def picture():
            """What it looks like, for whoever asks to see it."""
            global shot
            if os.environ.get('MICO_WEB_SCREENSHOTS'):
                import base64
                shot += 1
                time.sleep(1.3)
                data = page.call('Page.captureScreenshot', format='png')['data']
                Path(f"{os.environ['MICO_WEB_SCREENSHOTS']}-offline-{shot}.png").write_bytes(base64.b64decode(data))

        def arrived(text, how):
            check(until(lambda: text in said()), f'{how}: it reaches the agent')
            check(page.wait(f"[...document.querySelectorAll('#events .ev.user')].some(n => n.textContent === {json.dumps(text)}) && "
                            f"!document.querySelector('#outbox .ev') && {stored} === 0"),
                  f'{how}: then it is in the chat, and nothing is left waiting: {out()}')
            time.sleep(0.3)
            check(said().count(text) == 1, f'{how}: once: {said()}')

        # Looked at in the same breath: the agent has it a few milliseconds later.
        at_once = page.eval("(() => { const t = $('prompt-text'); t.value = 'plain'; $('prompt').requestSubmit(); "
                            "return [t.value, ...[...document.querySelectorAll('#outbox .ev.unsent.going')].map("
                            "n => n.querySelector('.bubble').textContent)]; })()")
        check(at_once == ['', 'plain'], f'a message sent leaves the box for the chat at once: {at_once}')
        arrived('plain', 'a good connection')

        # Only the answer was lost: the agent has it, the page cannot know.
        page.eval('sends.length = 0; net.loseAnswers = 1')
        write('answer lost')
        arrived('answer lost', 'the answer lost')
        ids = page.eval('sends.map(m => m.id)')
        check(len(ids) == 2 and ids[0] == ids[1], f'it did go twice, under one id: {ids}')

        # No connection: it waits, over a phone dropping the page, for one.
        page.eval("net.up = false; sessionStorage.net = JSON.stringify({up: false}); st.ws.close()")
        check(page.wait('!connected'), 'the connection goes')
        write('while away')
        write('and then')
        check([m[:2] + [m[3]] for m in out()] == [['wait', 'while away', ['Edit']], ['wait', 'and then', ['Edit']]],
              f'what is written meanwhile waits, and can be taken back: {out()}')
        picture()
        page.call('Page.reload')
        check(page.wait(f"window.sockets > 0 && !connected && outbox.list.length === 2 && {stored} === 2"),
              'a page loaded anew still has it')
        page.eval("net.up = true; sessionStorage.net = '{}'; window.dispatchEvent(new Event('online'))")
        arrived('while away', 'back online')
        arrived('and then', 'back online, the second')
        check([t for t in said() if t in ('while away', 'and then')] == ['while away', 'and then'], 'in the order written')

        # A dialog came up meanwhile: typed now, the message would answer it.
        page.eval("net.up = false; st.ws.close()")
        page.wait('!connected')
        write('not an answer')
        (root / 'ask').touch()
        time.sleep(0.5)
        page.eval("net.up = true; comeBack()")
        check(page.wait("connected && !!liveAgent()?.permission"), 'back, the agent asks something')
        time.sleep(0.5)
        check('not an answer' not in said() and [m[0] for m in out()] == ['wait'] and 'answer' in out()[0][2],
              f'the message waits for that: {out()}')
        (root / 'ask').unlink()
        arrived('not an answer', 'the dialog gone')

        # Too long: it stops, and asks. The list says so too, off the chat.
        page.eval("net.up = false; st.ws.close()")
        page.wait('!connected')
        write('stale')
        page.eval("outbox.list[0].at -= SEND_FOR + 1000; net.up = true; comeBack()")
        check(page.wait(ready) and page.wait("outbox.list[0]?.state === 'failed'") and out()[0][3] == ['Try again', 'Edit'] and
              out()[0][2].startswith('Not sent'), f'an old message is not sent by itself: {out()}')
        picture()
        time.sleep(0.3)
        check('stale' not in said(), 'not at all')
        press('Edit')
        check(page.eval("$('prompt-text').value") == 'stale' and out() == [] and page.eval(stored) == 0,
              'Edit puts it back in the message box')
        page.eval("$('prompt').requestSubmit()")
        arrived('stale', 'sent after all')
        page.eval("net.up = false; st.ws.close()")
        page.wait('!connected')
        write('again')
        page.eval("outbox.list[0].at -= SEND_FOR + 1000; flushOutbox(); net.up = true")
        press('Try again')
        arrived('again', 'Try again')

        # In the background, a connection that died unheard is found out.
        page.eval("Object.defineProperty(document, 'hidden', {configurable: true, get: () => true}); "
                  "window.before = sockets; net.dropPong = true; st.patience = 500; st.heard = 0; checkConnection()")
        check(page.wait('sockets > before', 5), 'a page in the background checks its connection, and opens another')
        page.eval("net.dropPong = false; delete document.hidden")
        check(page.wait(ready), 'which works')

        # A slow upload is not a dead connection: as long as it moves, it goes on.
        slow = page.eval("""(async () => {
          const real = st.ws, rest = ms => new Promise(ok => setTimeout(ok, ms)), fake = {bufferedAmount: 400, readyState: 3};
          st.ws = fake;
          expectWord(fake, 100);
          for (let i = 0; i < 8; i++) { await rest(50); fake.bufferedAmount -= 50; }
          const during = st.ws === fake;
          await rest(400);
          const after = st.ws !== fake;
          real.close();
          return [during, after];
        })()""")
        check(slow == [True, True], f'a message still going out holds off giving up, until it stops: {slow}')
        check(page.wait(ready), 'and the page connects again')

        # Another daemon process: the key the page had may be another agent's.
        moved = page.eval("""(() => {
          const a = liveAgent(), key = a.key;
          st.ws.onmessage = null;
          st.chat.key = key;
          receive({type: 'hello', run: 'another', adapters: []});
          receive({type: 'agents', agents: [{...a, key, session_id: 'x', transcript: '/nowhere/x.jsonl', title: 'Not this one'},
                                            {...a, key: key + 1}]});
          return [st.chat.path === a.transcript, liveAgent().key === key + 1, st.chat.key === key + 1];
        })()""")
        check(moved == [True, True, True], f'an updated daemon\'s keys do not lead the page to another agent: {moved}')
        page.call('Page.close')
        if not failures:
            print('web offline: messages sent once over a bad connection, kept, held and given up; background checks passed')
    finally:
        if browser:
            browser.terminate()
            try:
                browser.wait(timeout=10)
            except subprocess.TimeoutExpired:
                browser.kill()
        daemon.terminate()
        try:
            daemon.wait(timeout=5)
        except subprocess.TimeoutExpired:
            daemon.kill()
            daemon.wait()
    sys.exit(1 if failures else 0)
