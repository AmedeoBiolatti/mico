#!/usr/bin/env python3
"""The web view's page, in a real browser (headless Chrome), against a real daemon.

Markdown becomes structure, tool calls are grouped, a question is a card, a
phone gets one screen at a time, and what a transcript says is never markup:
an <img onerror>, a javascript: link and a <script> in a message stay text.
Skipped where there is no Chrome or Chromium.
Run: python3 tests/web_ui.py build/mico
"""
import base64
import json
import os
import struct
from html.parser import HTMLParser
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time

from web_page import Page
from web_socket import big_png, has_libwebp

binary = str(Path(sys.argv[1] if len(sys.argv) > 1 else 'build/mico').resolve())
chrome = next((p for p in (shutil.which(n) for n in ('google-chrome', 'google-chrome-stable', 'chromium',
                                                      'chromium-browser', 'chrome')) if p), None)
if not chrome:
    print('web ui: skipped, no Chrome or Chromium here')
    sys.exit(0)

SESSION = '4d3c2b1a-9f8e-4d7c-8b6a-1a2b3c4d5e6f'
# Every way an equation is written, among what markdown would make of it, and what is none.
MATH = r'''The loss $L_{i} = x_{i}^2 * y_{i} * 2$ falls, with \(a_1 + b_1\) and **bold \(\frac{a}{b}\)**.

\[
\sum_{i=1}^n x_i * y_i * z_i
\]

\begin{align}
a_1 &= b_1 \\
c_1 &= d_1
\end{align}

- item $\alpha_{1} + \beta_{1}$

> quoted
> $$
> \int_0^1 f
> $$

| size | value |
|---|---|
| $|x|$ | $x_1$ |

It costs $5 and $10; run `echo $x $y`.

```sh
echo $a $b
```
'''
MARKDOWN = """## What changed

I rewrote the **notification path** with *care*, in `notify_seq`, and ~~dropped~~ the old one.

- kitty gets OSC 99
- Ghostty gets OSC 777
  - and WezTerm too
- everything else rings the bell

1. Read the version
2. Pick the escape

> A terminal that has focus gets nothing.

| terminal | escape |
|---|---|
| kitty | OSC 99 |
| iTerm2 | OSC 9 |

```cpp
std::string notify_seq() { return "\\x07"; }
```

See [the docs](https://example.com/docs) or https://example.com/bare.

Hostile: <img src=x onerror="document.title='pwned'"> and <script>document.title='pwned'</script>
and [click](javascript:document.title='pwned') and [data](data:text/html,<b>x</b>).
"""


class Node:
    def __init__(self, tag, attrs, parent):
        self.tag, self.attrs, self.parent, self.kids, self.text = tag, dict(attrs), parent, [], ''

    def classes(self):
        return set(self.attrs.get('class', '').split())

    def walk(self):
        yield self
        for k in self.kids:
            yield from k.walk()

    def all_text(self):
        return self.text + ''.join(k.all_text() for k in self.kids)


class Tree(HTMLParser):
    VOID = {'meta', 'link', 'br', 'hr', 'img', 'input', 'col'}

    def __init__(self):
        super().__init__()
        self.root = Node('#root', [], None)
        self.cur = self.root

    def handle_starttag(self, tag, attrs):
        n = Node(tag, attrs, self.cur)
        self.cur.kids.append(n)
        if tag not in self.VOID:
            self.cur = n

    def handle_endtag(self, tag):
        n = self.cur
        while n and n.tag != tag:
            n = n.parent
        if n and n.parent:
            self.cur = n.parent

    def handle_data(self, data):
        self.cur.text += data


def parse(dom):
    t = Tree()
    t.feed(dom)
    return t.root


def find(root, tag=None, cls=None):
    return [n for n in root.walk() if (tag is None or n.tag == tag) and (cls is None or cls in n.classes())]


def free_port():
    s = socket.socket()
    s.bind(('127.0.0.1', 0))
    port = s.getsockname()[1]
    s.close()
    return port


failures = []


def check(ok, what):
    if not ok:
        failures.append(what)
        print(f'FAIL web ui: {what}')


# Chrome may still be writing its profile as the folder goes.
with tempfile.TemporaryDirectory(prefix='mico-webui-', ignore_cleanup_errors=True) as directory:
    root = Path(directory)
    port = free_port()
    project = root / 'project'
    project.mkdir()
    (root / 'mico').mkdir(mode=0o700)
    (root / 'mico/folders').write_text(f'{project}\n')
    (root / 'mico/web').write_text(f'on {port}\n')
    cwd = str(project)
    ts = '2026-10-03T10:00:00.000Z'
    rec = lambda kind, content, **kw: {'type': kind, 'cwd': cwd, 'sessionId': SESSION, 'timestamp': ts,
                                       'message': content, **kw}
    chat = root / '.claude/projects/-project' / f'{SESSION}.jsonl'
    chat.parent.mkdir(parents=True)
    records = [
        {'type': 'ai-title', 'aiTitle': 'Markdown fixture chat', 'sessionId': SESSION},
        rec('user', {'role': 'user', 'content': 'Explain the notification path <b>please</b>'}),
        rec('assistant', {'role': 'assistant', 'content': [
            {'type': 'tool_use', 'id': 't1', 'name': 'Bash', 'input': {'command': 'grep -rn notify src'}},
            {'type': 'tool_use', 'id': 't2', 'name': 'Edit',
             'input': {'file_path': cwd + '/a.cpp', 'old_string': 'a', 'new_string': 'b'}}]}),
        rec('user', {'role': 'user', 'content': [{'type': 'tool_result', 'tool_use_id': 't1', 'content': 'src/a.cpp:1: notify'}]}),
        rec('user', {'role': 'user', 'content': [{'type': 'tool_result', 'tool_use_id': 't2', 'is_error': True,
                                                  'content': 'String to replace not found in file.'}]}),
        rec('assistant', {'role': 'assistant', 'content': [{'type': 'text', 'text': MARKDOWN}]}),
        rec('assistant', {'role': 'assistant', 'content': [
            {'type': 'tool_use', 'id': 't3', 'name': 'AskUserQuestion', 'input': {'questions': [
                {'question': 'Where should it live?', 'header': 'Placement', 'multiSelect': False,
                 'options': [{'label': 'Settings tab', 'description': 'next to Away'},
                             {'label': 'A file', 'description': 'by hand'}]}]}}]}),
    ]
    chat.write_text(''.join(json.dumps(r, separators=(',', ':')) + '\n' for r in records))

    # A sub-project, and a chat in it with a picture, a chart, a picture file and an equation.
    inner = project / 'inner'
    inner.mkdir()
    (root / 'mico/subprojects').write_text(f'sub\t{project}\tinner\t{inner}\n')
    SESSION2 = '5e4d3c2b-0a9f-4e8d-9c7b-2b3c4d5e6f70'
    import zlib

    def png(w, h):
        def chunk(t, d):
            return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
        rows = b''.join(b'\x00' + bytes([200, 60, 60, 255]) * w for _ in range(h))
        return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)) +
                chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b''))
    (inner / 'pic.png').write_bytes(png(8, 8))
    shot = base64.b64encode(png(6, 6)).decode()
    chart = json.dumps({'type': 'line', 'title': 'loss', 'x': [0, 1, 2], 'series': [{'name': 'a', 'y': [3, 2, 1]},
                                                                                       {'name': 'b', 'y': [2, 2, 2]}]})
    cwd2 = str(inner)
    rec2 = lambda kind, content, **kw: {'type': kind, 'cwd': cwd2, 'sessionId': SESSION2, 'timestamp': ts,
                                        'message': content, **kw}
    chat2 = root / '.claude/projects/-project-inner' / f'{SESSION2}.jsonl'
    chat2.parent.mkdir(parents=True)
    pics = [
        {'type': 'ai-title', 'aiTitle': 'Pictures fixture', 'sessionId': SESSION2},
        rec2('user', {'role': 'user', 'content': 'show me'}),
        rec2('assistant', {'role': 'assistant', 'content': [{'type': 'text', 'text': MATH}]}),
        rec2('assistant', {'role': 'assistant', 'content': [{'type': 'thinking', 'thinking': 'let me think'}]}),
        rec2('assistant', {'role': 'assistant', 'content': [
            {'type': 'tool_use', 'id': 'u1', 'name': 'Bash', 'input': {'command': 'ls'}}]}),
        rec2('user', {'role': 'user', 'content': [{'type': 'tool_result', 'tool_use_id': 'u1', 'content': 'out'}]}),
        rec2('user', {'role': 'user', 'content': [{'type': 'image', 'source': {'type': 'base64', 'media_type': 'image/png',
                                                                                'data': shot}}]}),
        rec2('assistant', {'role': 'assistant', 'content': [{'type': 'text', 'text':
            f'A file:\n\n![the file]({inner}/pic.png)\n\nA chart:\n\n```chart\n{chart}\n```\n\n$$x^2 + y^2$$\n\n'
            '```mermaid\ngraph TD\n  A[Start] --> B{Ready?}\n  B -->|yes| C[Ship it]\n```\n\n'
            '```mermaid\ngraph LR\n  A[👩🏽‍💻 Developer] -->|publish| B[数据库] --> C[Search]\n```\n\n'
            '```mermaid\npie title Pets\n  "Dogs" : 386\n  "Cats" : 85\n```\n\n'
            '```mermaid\ngantt\n  title Plan\n```\n\n'
            '```mermaid\ngraph TD\n  P[Plain] --> Q{Broken?}:::danger\n  P --> R[Fine]\n  linkStyle 1 stroke:success\n```\n\nDone.'}]}),
    ]
    chat2.write_text(''.join(json.dumps(r, separators=(',', ':')) + '\n' for r in pics))

    # A chat of many large pictures, with something said between them.
    SESSION3 = '6f5e4d3c-1b0a-4f9e-8d8c-3c4d5e6f7081'
    chat3 = chat2.with_name(f'{SESSION3}.jsonl')
    shots = [{'type': 'ai-title', 'aiTitle': 'Many shots', 'sessionId': SESSION3},
             rec2('user', {'role': 'user', 'content': 'go through the shots'})]
    for i in range(12):
        shots.append(rec2('user', {'role': 'user', 'content': [{'type': 'image', 'source': {
            'type': 'base64', 'media_type': 'image/png', 'data': base64.b64encode(big_png(1200, 600, i)).decode()}}]}))
        shots.append(rec2('assistant', {'role': 'assistant', 'content': [{'type': 'text', 'text': f'Picture {i}.\n\n' + 'So it goes. ' * 60}]}))
    chat3.write_text(''.join(json.dumps(dict(r, sessionId=SESSION3), separators=(',', ':')) + '\n' for r in shots))

    codex = root / '.codex/sessions/2026/10/03/rollout-warning.jsonl'
    codex.parent.mkdir(parents=True)
    codex.write_text('\n'.join(json.dumps(r) for r in [
        {'type': 'session_meta', 'payload': {'id': 'warning-session', 'cwd': cwd}},
        {'type': 'response_item', 'payload': {'type': 'message', 'role': 'user',
            'content': [{'type': 'input_text', 'text': 'First prompt after clear'}]}},
        {'type': 'response_item', 'payload': {'type': 'message', 'role': 'assistant',
            'phase': 'final_answer', 'content': [
                {'type': 'output_text', 'text': 'Supported reply'},
                {'type': 'future_audio', 'data': '<script>RAW_UNKNOWN_MARKER</script>'}]}}
    ]) + '\n')

    env = dict(os.environ, HOME=directory, XDG_CONFIG_HOME=directory, XDG_STATE_HOME=directory,
               XDG_RUNTIME_DIR=directory)
    env.pop('DISPLAY', None)
    daemon = subprocess.Popen([binary, '--daemon'], cwd=directory, env=env, stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL)

    debug_port = free_port()
    profile = tempfile.mkdtemp(prefix='chrome-', dir=directory)  # never the user's own browser
    browser = subprocess.Popen([chrome, '--headless=new', '--no-sandbox', '--disable-gpu', '--disable-extensions',
                                f'--user-data-dir={profile}', f'--remote-debugging-port={debug_port}', 'about:blank'],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    # Chrome takes a moment to open its debugging port, longer on a loaded runner.
    deadline = time.monotonic() + 60
    while True:
        try:
            socket.create_connection(('127.0.0.1', debug_port), timeout=0.1).close()
            break
        except OSError:
            assert browser.poll() is None, 'the browser exited at startup'
            assert time.monotonic() < deadline, 'the browser never opened its debugging port'
            time.sleep(0.05)

    def dom_of(url, width, height, touch=False, ready="document.querySelectorAll('.row').length > 0"):
        page = Page(debug_port, url)
        page.open(url, width, height, touch)
        check(page.wait(ready), f'the page was ready at {width}px')
        dom = page.dom()
        page.call('Page.close')
        return dom

    try:
        for _ in range(300):
            try:
                socket.create_connection(('127.0.0.1', port), timeout=0.1).close()
                break
            except OSError:
                assert daemon.poll() is None, 'daemon exited at startup'
                time.sleep(0.02)
        token = (root / 'mico/web-token').read_text().strip()
        base = f'http://127.0.0.1:{port}/#token={token}'

        # Simulate a phone socket that stays open while the page stops receiving
        # either its first listing or replies after coming back to the foreground.
        page = Page(debug_port, '')
        page.call('Page.addScriptToEvaluateOnNewDocument', source="""
          window.sockets = [];
          window.WebSocket = class extends WebSocket {
            constructor(...args) {
              super(...args);
              const index = sockets.push(this);
              this.addEventListener('message', e => {
                const {type} = JSON.parse(e.data);
                if (index === 1 && type === 'folders') {
                  window.listingStalled = true;
                  e.stopImmediatePropagation();
                }
                if (this.dropPong && type === 'pong') {
                  window.probeStalled = true;
                  e.stopImmediatePropagation();
                }
              });
            }
          };
        """)
        page.open(f'{base}&chat={chat}', 390, 844, True)
        check(page.wait("window.listingStalled && sockets[0].readyState === WebSocket.OPEN && "
                        "!document.getElementById('banner').hidden && !document.querySelector('.conn.on')", 5),
              'an open socket without a listing still shows the loading status')
        ready = ("document.querySelector('.conn.on') && document.querySelectorAll('#folders .row').length > 0 && "
                 "document.querySelectorAll('#events .ev').length >= 4")
        check(page.wait(f"sockets.length === 2 && ({ready})"), 'a stalled listing retries and opens the linked chat')
        page.eval("sockets[1].dropPong = true; document.dispatchEvent(new Event('visibilitychange'))")
        check(page.wait("window.probeStalled && sockets[1].readyState === WebSocket.OPEN", 5),
              'returning to the phone page checks the apparently open socket')
        check(page.wait(f"sockets.length === 3 && ({ready}) && sockets[1].readyState === WebSocket.CLOSED"),
              'a stalled reply reconnects and restores the open chat and folders')
        page.call('Page.close')

        page = Page(debug_port, '')
        page.open(f'http://127.0.0.1:{port}/', 390, 844, True)
        check(page.wait("!document.getElementById('banner').hidden && "
                        "document.getElementById('banner').textContent.includes('full link from :web')", 5),
              'a phone opened without a token shows how to get the full link')
        page.open(f'http://127.0.0.1:{port}/#token={"0" * 64}', 390, 844, True)
        check(page.wait("document.getElementById('banner').textContent.includes('link was rejected')", 5),
              'an old token shows how to get a current link')
        page.call('Page.close')

        # A desk: the list beside the chat.
        dom = dom_of(f'{base}&chat={chat}', 1200, 900, ready="document.querySelectorAll('#events .ev').length >= 4")
        tree = parse(dom)
        check('<title>Markdown fixture chat' in dom, 'the tab is titled by the chat')
        check(len(find(tree, 'h2')) >= 3 and any(h.all_text() == 'What changed' for h in find(tree, 'h2')),
              'a heading is a heading')
        md = next(iter(find(tree, 'div', 'assistant')), None)
        check(md is not None, 'the reply is shown')
        uls = [u for u in find(tree, 'ul') if 'tool' not in u.parent.classes()]
        check(any(len([k for k in u.kids if k.tag == 'li']) == 3 for u in uls), 'a bullet list has its three items')
        check(any(find(li, 'ul') for u in uls for li in u.kids if li.tag == 'li'), 'a nested list nests')
        check(any(len(find(o, 'li')) == 2 for o in find(tree, 'ol')), 'a numbered list is an ol')
        check(len(find(tree, 'blockquote')) == 1, 'a quote is a blockquote')
        tables = find(tree, 'table')
        check(len(tables) == 1 and len(find(tables[0], 'th')) == 2 and len(find(tables[0], 'td')) == 4,
              'a table has its header and cells')
        blocks = find(tree, 'pre', 'block')
        check(any('notify_seq' in b.all_text() for b in blocks), 'a fenced block is a code block')
        check(any(c.all_text().strip() == 'cpp' for c in find(tree, 'div', 'code-bar') for c in c.kids if c.tag == 'span'),
              'and says its language')
        check(find(tree, 'strong') and find(tree, 'em') and find(tree, 'del'), 'bold, italic and strike')
        check(any(c.all_text() == 'notify_seq' for c in find(tree, 'code')), 'inline code')
        links = [a for a in find(tree, 'a') if a.attrs.get('href', '').startswith('https://example.com')]
        check(len(links) == 2 and all(a.attrs.get('target') == '_blank' and 'noopener' in a.attrs.get('rel', '')
                                      for a in links), 'links, and a bare URL, open in a new tab without the opener')

        # What a transcript says is never markup.
        check('<img' not in dom and not find(tree, 'img'), 'an <img onerror> in a message is text, not an image')
        check(len(find(tree, 'script')) == 1, 'a <script> in a message is text, not a script')
        check('&lt;img src=x' in dom and '&lt;script&gt;' in dom, 'and is shown as the text it was')
        check('pwned' not in find(tree, 'title')[0].all_text(), 'nothing it said ran')
        check(not [a for a in find(tree, 'a') if a.attrs.get('href', '').split(':')[0] in ('javascript', 'data')],
              'javascript: and data: links are not links')
        check(any('<b>please</b>' in b.all_text() for b in find(tree, 'div', 'bubble')),
              'your own message with markup in it is text')

        groups = find(tree, 'details', 'tools')
        check(len(groups) == 1 and groups[0].kids[0].all_text() == '1 command, 1 file edit · 1 failed',
              'tool calls are one group, which says what they were and how many failed')
        check(len(find(tree, 'details', 'failed')) == 1 and
              any('String to replace' in o.all_text() for o in find(tree, 'pre', 'err')),
              'a failed call shows its error')
        qs = find(tree, 'div', 'question')
        check(len(qs) == 1 and len(find(qs[0], 'li')) == 2 and 'Placement' in qs[0].all_text(),
              'a question is a card with its options')
        check(len(find(tree, 'div', 'folder')) == 1 and any('current' in r.classes() for r in find(tree, 'button', 'row')),
              'the folder lists its chat, this one marked')
        subs = find(tree, 'div', 'subfolder')
        check(len(subs) == 1 and 'inner' in subs[0].all_text() and 'Pictures fixture' in subs[0].all_text(),
              'a sub-project is listed under its folder, with its chat')
        check(find(tree, 'div', 'app') == [] and any(n.attrs.get('id') == 'app' for n in tree.walk()),
              'the page is its app')

        # A phone: one screen at a time. With a chat in the address, the chat; without, the list.
        phone = parse(dom_of(f'{base}&chat={chat}', 390, 800, True, "document.querySelectorAll('#events .ev').length >= 4"))
        app = next(n for n in phone.walk() if n.attrs.get('id') == 'app')
        check(app.attrs.get('data-screen') == 'chat', 'a phone opened on a chat shows the chat')
        # Opened on nothing, the list: the chats last used across folders, then
        # a line for each folder, whose chats are on a screen of its own.
        page = Page(debug_port, '')
        page.open(base, 390, 800, True)
        check(page.wait("document.querySelectorAll('#folders .row').length > 0"), 'the phone list is up')
        check(page.eval("document.getElementById('app').dataset.screen") == 'list' and
              page.eval("document.querySelectorAll('#recent .row').length") == 4 and
              page.eval("[...document.querySelectorAll('#folders .row')].map(r => r.classList.contains('project') && "
                        "r.querySelector('.t').textContent)") == ['project'],
              'a phone opened on nothing shows the list: the recent chats, and a line for the folder')
        page.eval("document.querySelector('#folders .row.project').click()")
        check(page.wait("!!document.querySelector('.project-head')") and
              page.eval("document.getElementById('running-sec').hidden && document.getElementById('recent-sec').hidden && "
                        "document.querySelectorAll('#folders .row').length === 4 && "
                        "document.querySelector('#folders .subfolder').textContent.includes('Pictures fixture') && "
                        "!!document.querySelector('.project-head + .newrow button')"),
              'the folder has a screen of its own: its chats, its sub-project and a new chat')
        page.eval("history.back()")
        check(page.wait("!document.querySelector('.project-head') && !document.getElementById('recent-sec').hidden"),
              'back goes back to the list')
        # A chat's header keeps its room for the title; the rest is in the ⋯.
        page.eval("[...document.querySelectorAll('#recent .row')].find(r => r.textContent.includes('Markdown fixture')).click()")
        check(page.wait("document.querySelectorAll('#events .ev').length >= 4"), 'a recent chat opens')
        page.eval("st.ws.onmessage = null; window.sent = []; "
                  "st.ws = {readyState: WebSocket.OPEN, send: m => sent.push(JSON.parse(m))}")
        live = {'key': 'live-1', 'agent': 'claude', 'status': 'working', 'cwd': cwd, 'transcript': str(chat),
                'session_id': SESSION, 'title': 'Markdown fixture chat', 'used_at': int(time.time())}
        page.eval(f"receive({json.dumps({'type': 'agents', 'agents': [live]})})")
        check(page.wait("!document.getElementById('prompt').hidden") and
              page.eval("document.getElementById('chat-title').getBoundingClientRect().width > 250 && "
                        "['views', 'work-toggle', 'interrupt', 'stop'].every(id => "
                        "getComputedStyle(document.getElementById(id)).display === 'none')"),
              'on a phone the title has the header')
        check(page.eval("document.getElementById('prompt-text').getBoundingClientRect().height >= 30"),
              'the message box opened from the list has its height')
        check(page.eval("(() => { const b = document.getElementById('send'); return b.classList.contains('halt') && "
                        "!b.disabled && b.getAttribute('aria-label') === 'Interrupt'; })()"),
              'while the agent works, the empty message box\'s button interrupts')
        page.eval("document.getElementById('send').click()")
        check(page.eval("sent.some(m => m.type === 'interrupt' && m.key === 'live-1') && !sent.some(m => m.type === 'send')"),
              'and sends an interrupt, not a message')
        page.eval("(() => { const t = document.getElementById('prompt-text'); t.value = 'steer'; t.dispatchEvent(new Event('input')); })()")
        check(page.eval("document.getElementById('send').getAttribute('aria-label')") == 'Send', 'typed text makes it Send again')
        # Pictures go with a message: one pasted, one picked from the gallery.
        # A large one is drawn again smaller; each comes off with its ×.
        page.eval("""(async () => {
          const c = document.createElement('canvas'); c.width = 4000; c.height = 3000;
          const g = c.getContext('2d'); g.fillStyle = '#3a7'; g.fillRect(0, 0, 4000, 3000);
          const big = await new Promise(ok => c.toBlob(ok, 'image/jpeg', 0.9));
          const small = new Blob([Uint8Array.from(atob('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAAAABJRU5ErkJggg=='), ch => ch.charCodeAt(0))]);
          const paste = new DataTransfer();
          paste.items.add(new File([small], 'shot.png', {type: 'image/png'}));
          document.getElementById('prompt-text').dispatchEvent(new ClipboardEvent('paste', {clipboardData: paste, bubbles: true, cancelable: true}));
          const pick = new DataTransfer();
          pick.items.add(new File([big], 'photo.jpg', {type: 'image/jpeg'}));
          pick.items.add(new File([small], 'gone.png', {type: 'image/png'}));
          const input = document.getElementById('attach-file');
          input.files = pick.files;
          input.dispatchEvent(new Event('change'));
        })()""")
        check(page.wait("st.attached.length === 3 && st.attached.every(p => !p.busy) && "
                        "document.querySelectorAll('#tray .thumb').length === 3 && !document.getElementById('tray').hidden"),
              'a pasted and two picked pictures wait in the tray')
        page.eval("document.querySelectorAll('#tray .thumb button')[2].click()")
        check(page.eval("st.attached.length === 2 && document.querySelectorAll('#tray .thumb').length === 2"),
              'the × takes one off')
        check(page.eval("""(async () => {
          const im = new Image(); im.src = 'data:image/jpeg;base64,' + st.attached[1].data; await im.decode();
          return st.attached[0].data.startsWith('iVBOR') && im.naturalWidth === 2000 && im.naturalHeight === 1500;
        })()"""), 'the pasted PNG goes as it came, the large photo at 2000 px')
        page.eval("window.sent = []; document.getElementById('prompt').requestSubmit()")
        msg = (page.eval("sent.find(m => m.type === 'send')") or {})
        check(msg.get('text') == 'steer' and len(msg.get('images') or []) == 2, 'the message carries its pictures')
        page.eval(f"receive({{type: 'result', rid: {json.dumps(msg.get('rid'))}, ok: true}})")
        check(page.eval("st.attached.length === 0 && document.getElementById('tray').hidden && "
                        "document.getElementById('prompt-text').value === ''"), 'sent, the tray empties')
        page.eval("(() => { const t = document.getElementById('prompt-text'); t.value = 'steer'; t.dispatchEvent(new Event('input')); })()")
        page.eval("document.getElementById('chat-menu').click()")
        labels = page.eval("[...document.querySelectorAll('#sheet .sheet-item')].map(b => b.textContent)") or []
        check(labels[:2] == ['Work', 'Interrupt'] and 'Rename…' in labels and 'Open' not in labels and
              page.eval("document.querySelectorAll('#sheet .sheet-views button').length") == 3,
              f'the ⋯ holds the view, the work, Interrupt and the chat\'s actions: {labels}')
        page.eval("[...document.querySelectorAll('#sheet .sheet-views button')].find(b => b.textContent === 'Full').click()")
        check(page.eval("st.view === 'full' && document.getElementById('sheet').hidden"), 'a view is chosen from it')
        page.eval("setView('normal')")
        page.call('Page.close')
        # Opened on a chat, back goes to the list rather than out of the page.
        page = Page(debug_port, '')
        page.open(f'{base}&chat={chat}', 390, 800, True)
        check(page.wait("document.querySelectorAll('#events .ev').length >= 4"), 'the phone opened on a chat')
        page.eval("document.getElementById('back').click()")
        check(page.wait("document.getElementById('app').dataset.screen === 'list'"), 'and its ‹ goes to the list')
        page.call('Page.close')

        # A folder's todos: a plain file in it, listed on its screen, ticked
        # and added to from there, and the same file for whoever else writes it.
        todo = project / 'notes/TODO.md'
        page = Page(debug_port, '')
        page.open(base, 390, 800, True)
        check(page.wait("document.querySelectorAll('#folders .row').length > 0"), 'the phone list is up for its todos')
        page.eval("document.querySelector('#folders .row.project').click()")
        rows = lambda: page.eval("[...document.querySelectorAll('.todos .todo')].map(r => r.querySelector('.t').textContent + "
                                 "(r.querySelector('input').checked ? ' x' : ''))")
        write = lambda text: page.eval("(() => { const f = document.querySelector('.todos .todo-add'); "
                                       f"f.querySelector('input').value = {json.dumps(text)}; f.requestSubmit(); return true; }})()")
        tick = lambda text: page.eval("[...document.querySelectorAll('.todos .todo')].find(r => r.querySelector('.t').textContent"
                                      f" === {json.dumps(text)}).querySelector('input').click()")
        def on_disk(text, seconds=5):
            deadline = time.monotonic() + seconds
            while time.monotonic() < deadline:
                if todo.exists() and todo.read_text() == text:
                    return True
                time.sleep(0.05)
            return False

        check(page.wait("!!document.querySelector('.todos .todo-add input')") and not todo.exists() and rows() == [],
              'a folder\'s screen has a place for its first todo, and no file yet')
        write('fix the <img src=x onerror="document.title=1"> page')
        check(page.wait("document.querySelectorAll('.todos .todo').length === 1") and
              on_disk('# Todo\n\n- [ ] fix the <img src=x onerror="document.title=1"> page\n') and
              page.eval("!document.querySelector('.todos img') && document.querySelector('.todo-add input').value === ''"),
              'one written there is in the file, shown as text')
        lines = ['# Todo', '', '## Now', '- [ ] use `make`', '  - [ ] and test', '- [x] was done', '', '## Later', '- [ ] rest', '']
        todo.write_text('\n'.join(lines))
        check(page.wait("document.querySelectorAll('.todos .todo').length === 3") and rows() == ['use make', 'and test', 'rest'] and
              page.eval("document.querySelector('.todos .n').textContent === '3 to do' && "
                        "[...document.querySelectorAll('.todo-section .name')].map(n => n.textContent).join() === 'Now,Later' && "
                        "document.querySelector('.todos .more').textContent === 'Show 1 done' && "
                        "document.querySelectorAll('.todo.in1').length === 1 && !!document.querySelector('.todo code')"),
              f'what an agent writes to it is there by itself, with what is done put away: {rows()}')
        tick('use make')
        lines[3] = '- [x] use `make`'
        check(on_disk('\n'.join(lines)) and page.wait("document.querySelector('.todos .n').textContent === '2 to do'") and
              rows() == ['use make x', 'and test', 'rest'], 'a tick changes its line alone, and stays in sight to undo')
        tick('use make')
        lines[3] = '- [ ] use `make`'
        check(on_disk('\n'.join(lines)) and page.wait("document.querySelector('.todos .n').textContent === '3 to do'"), 'undone')
        # Changed again before the daemon has answered, as over a phone's slow
        # connection: the last choice stands, and nothing is refused.
        page.eval("toast(''); window.quick = st.ws.onmessage; st.ws.onmessage = e => setTimeout(() => quick(e), 400)")
        tick('use make')
        tick('use make')
        check(rows()[0] == 'use make' and page.wait("todos.ticking.size === 0") and on_disk('\n'.join(lines)) and
              rows() == ['use make', 'and test', 'rest'] and page.eval("document.getElementById('toast').textContent === ''"),
              'a tick undone at once is undone')
        tick('use make')
        tick('use make')
        tick('use make')
        lines[3] = '- [x] use `make`'
        check(page.wait("todos.ticking.size === 0") and on_disk('\n'.join(lines)) and rows()[0] == 'use make x' and
              page.eval("document.getElementById('toast').textContent === ''"), 'and one done again is done')
        page.eval("st.ws.onmessage = quick")
        tick('use make')
        lines[3] = '- [ ] use `make`'
        check(on_disk('\n'.join(lines)) and page.wait("todos.ticking.size === 0"), 'and back')
        # The list can be newer than the rows, drawn a frame later: held undrawn
        # here, with the task's line changed and its words the same.
        page.eval("window.draw = renderSide; renderSide = () => {}; "
                  "window.marked = todos.lists.get(st.project)[0].mark")
        lines[3] = '* [ ] use `make`'
        todo.write_text('\n'.join(lines))
        check(page.wait("todos.lists.get(st.project)[0].mark !== marked"), 'a line changed is sent')
        tick('use make')
        page.eval("renderSide = draw; renderSide()")
        lines[3] = '* [x] use `make`'
        check(on_disk('\n'.join(lines)) and page.wait("todos.ticking.size === 0"), 'a tick goes by the list, not by the row')
        tick('use make')
        lines[3] = '* [ ] use `make`'
        check(on_disk('\n'.join(lines)) and page.wait("todos.ticking.size === 0"), 'and so does its undoing')
        # In a chosen section, with the box as it was for another.
        page.eval("[...document.querySelectorAll('.todo-section')].find(s => s.textContent.startsWith('Later')).querySelector('button').click()")
        check(page.eval("document.activeElement === document.querySelector('.todo-add input') && "
                        "document.activeElement.placeholder === 'Add to Later'"), 'a section\'s + goes to the box')
        write('sleep')
        lines.insert(9, '- [ ] sleep')
        check(on_disk('\n'.join(lines)) and page.wait("document.querySelectorAll('.todos .todo').length === 4") and
              page.eval("document.activeElement === document.querySelector('.todo-add input')"),
              'and what is added goes there, the cursor staying for another')
        # The list goes on after the connection is lost, as a phone's is.
        page.eval("st.ws.close()")
        check(page.wait("!connected") and page.wait("connected"), 'the page reconnects')
        lines[8] = '- [ ] rest well'
        todo.write_text('\n'.join(lines))
        check(page.wait("[...document.querySelectorAll('.todo .t')].some(t => t.textContent === 'rest well')"),
              'and follows the list again')
        # A tick on a line that changed meanwhile: refused, and the list as it is.
        page.eval("todos.lists.get(st.project).find(t => t.text === 'sleep').mark = '0000000000000000'")
        tick('sleep')
        check(page.wait("document.getElementById('toast').textContent.includes('changed under you')") and
              page.wait("todos.ticking.size === 0 && ![...document.querySelectorAll('.todo input')].some(b => b.checked)") and
              on_disk('\n'.join(lines), 1), 'a tick refused is taken back on the page')
        overflow = page.eval("document.documentElement.scrollWidth")
        check(overflow <= 390, f'the todos fit a phone: {overflow}')
        page.call('Page.close')

        # On a desk they are a line in the folder; a sub-project has its own.
        page = Page(debug_port, '')
        page.open(base, 1200, 900, False)
        check(page.wait("document.querySelector('.todos .n')?.textContent === '4 to do'") and rows() == [] and
              page.eval("document.querySelectorAll('.todos').length === 1"), 'on a desk the todos are one line, folded')
        page.eval("document.querySelector('.todos .folder-toggle').click()")
        check(page.wait("document.querySelectorAll('.todos .todo').length === 4"), 'which unfolds')
        page.eval("document.querySelector('.todos .folder-toggle').click()")
        page.eval("document.querySelector('#folders .subfolder .icon-btn').click()")
        check(page.wait("!!document.querySelector('.subfolder .newrow .add-todo')"), 'a sub-project\'s + offers a todo')
        page.eval("document.querySelector('.subfolder .newrow .add-todo').click()")
        check(page.eval("document.activeElement === document.querySelector('.subfolder .todo-add input')"), 'and goes to its box')
        page.eval("(() => { const f = document.querySelector('.subfolder .todo-add'); f.querySelector('input').value = 'inner one'; "
                  "f.requestSubmit(); })()")
        check(page.wait("document.querySelector('.subfolder .todos .n')?.textContent === '1 to do'") and
              (inner / 'notes/TODO.md').read_text() == '# Todo\n\n- [ ] inner one\n', 'in a file of its own')
        shutil.rmtree(project / 'notes')
        shutil.rmtree(inner / 'notes')
        check(page.wait("document.querySelectorAll('.todos').length === 1 && !document.querySelector('.todos .todo')"),
              'a list deleted is gone from the page')
        page.call('Page.close')

        # A chat's actions: a right-click on its row (a long press on a phone)
        # opens a sheet; rename and archive go through the daemon and come
        # back in the listing. Opening a chat resumes its agent, so none of
        # this goes through a tap.
        page = Page(debug_port, '')
        page.open(base, 1200, 900, False)
        check(page.wait("document.querySelectorAll('#folders .row').length >= 3"), 'the list is up for its actions')
        row_of = lambda title: ("[...document.querySelectorAll('#folders .row')]"
                                f".find(r => r.querySelector('.t').textContent === {json.dumps(title)})")
        menu_on = lambda title: page.eval(f"(() => {{ const r = {row_of(title)}; if (!r) return false; "
                                          "r.dispatchEvent(new MouseEvent('contextmenu', {bubbles: true, cancelable: true, "
                                          "clientX: 120, clientY: 300})); return !document.getElementById('sheet').hidden; })()")
        items = lambda: page.eval("[...document.querySelectorAll('#sheet .sheet-item')].map(b => b.textContent)")
        check(menu_on('Markdown fixture chat') and items() == ['Open', 'Rename…', 'Archive', 'Copy path', 'Resume chat',
                                                                  'Fork into a new chat'],
              f'a right-click on a stored chat offers its actions: {items()}')
        check(page.eval("document.getElementById('sheet').classList.contains('at') && "
                        "document.getElementById('sheet').getBoundingClientRect().left >= 100"),
              'on a desk the menu opens at the pointer')
        page.eval("document.dispatchEvent(new KeyboardEvent('keydown', {key: 'Escape', bubbles: true}))")
        check(page.eval("document.getElementById('sheet').hidden"), 'Escape closes it')
        check(menu_on('Markdown fixture chat') and page.eval(
            "(() => { [...document.querySelectorAll('#sheet .sheet-item')].find(b => b.textContent === 'Rename…').click(); "
            "const i = document.querySelector('#sheet input'); if (!i) return false; i.value = 'Renamed fixture'; "
            "document.querySelector('#sheet form').requestSubmit(); return true; })()"), 'Rename… offers a field')
        check(page.wait(f"!!{row_of('Renamed fixture')}"), 'the new name comes back in the listing')
        check(page.eval(f"!{row_of('Markdown fixture chat')}"), 'in place of the old one')
        check(menu_on('Renamed fixture') and page.eval(
            "(() => { [...document.querySelectorAll('#sheet .sheet-item')].find(b => b.textContent === 'Archive').click(); return true; })()")
              and page.wait(f"!{row_of('Renamed fixture')} && document.getElementById('sheet').hidden"),
              'Archive puts the chat away')
        toggle = "document.getElementById('archived-toggle')"
        check(page.eval(f"!{toggle}.hidden && {toggle}.textContent === 'Show 1 archived'"),
              'the list says how many are put away')
        page.eval(f"{toggle}.click()")
        check(page.wait(f"{row_of('Renamed fixture')}?.classList.contains('archived')"), 'shown again on request, marked')
        check(page.eval(f"{toggle}.textContent === 'Hide archived' && {row_of('Renamed fixture')}.querySelector('.w').textContent === 'archived'"),
              'the row says it is archived')
        check(menu_on('Renamed fixture') and items()[2] == 'Unarchive' and page.eval(
            "(() => { [...document.querySelectorAll('#sheet .sheet-item')].find(b => b.textContent === 'Unarchive').click(); return true; })()")
              and page.wait(f"{row_of('Renamed fixture')} && !{row_of('Renamed fixture')}.classList.contains('archived')"),
              'Unarchive brings it back')
        check(page.wait(f"{toggle}.hidden"), 'and the toggle goes with the last archived chat')
        check(menu_on('Renamed fixture') and page.eval(
            "(() => { [...document.querySelectorAll('#sheet .sheet-item')].find(b => b.textContent === 'Rename…').click(); "
            "document.querySelector('#sheet input').value = ''; document.querySelector('#sheet form').requestSubmit(); return true; })()")
              and page.wait(f"!!{row_of('Markdown fixture chat')}"), 'an empty name gives the chat its own title back')
        # A long press, as a phone does it: the sheet opens before the finger lifts, and the lift is not a tap.
        check(page.eval(f"(() => {{ const r = {row_of('Pictures fixture')}; const o = {{bubbles: true, pointerType: 'touch', clientX: 50, clientY: 400}}; "
                        "r.dispatchEvent(new PointerEvent('pointerdown', o)); return true; })()")
              and page.wait("!document.getElementById('sheet').hidden", 3), 'a long press opens the actions')
        page.eval(f"(() => {{ const r = {row_of('Pictures fixture')}; "
                  "r.dispatchEvent(new PointerEvent('pointerup', {bubbles: true, pointerType: 'touch'})); "
                  "document.getElementById('sheet-back').click(); r.click(); })()")
        check(page.eval("!document.getElementById('sheet').hidden && !st.chat && "
                        "document.querySelector('#sheet .sheet-title').textContent === 'Pictures fixture'"),
              'the lift after it neither closes the sheet nor opens the chat')
        page.eval("document.dispatchEvent(new KeyboardEvent('keydown', {key: 'Escape', bubbles: true}))")
        # The same actions from the open chat's own ⋯, and a running list that
        # puts an archived, exited agent away as the terminal's list does.
        page.eval(f"{row_of('Markdown fixture chat')}.click()")
        check(page.wait("document.querySelectorAll('#events .ev').length >= 4 && !document.getElementById('chat-menu').hidden"),
              'the chat opens with its ⋯')
        page.eval("document.getElementById('chat-menu').click()")
        check(page.eval("document.querySelector('#sheet .sheet-title')?.textContent") == 'Markdown fixture chat' and
              'Rename…' in items(), 'the ⋯ offers the open chat its actions')
        page.eval("document.dispatchEvent(new KeyboardEvent('keydown', {key: 'Escape', bubbles: true}))")
        page.eval("st.ws.onmessage = null")  # what follows is injected; the daemon's own listing must not replace it
        gone = {'key': 'gone', 'agent': 'claude', 'status': 'exited', 'archived': True, 'cwd': cwd,
                'transcript': '/nowhere/gone.jsonl', 'session_id': 'gone-id', 'title': 'Gone agent'}
        page.eval(f"st.showArchived = false; receive({json.dumps({'type': 'agents', 'agents': [gone, dict(gone, key='kept', archived=False, title='Kept agent')]})})")
        check(page.wait("document.querySelectorAll('#agents .row').length === 1") and
              page.eval("document.querySelector('#agents .row .t').textContent") == 'Kept agent',
              'a stopped agent whose chat is archived leaves the running list; one not archived stays')
        page.eval(f"{toggle}.hidden = false; st.showArchived = true; renderSide()")
        check(page.wait("document.querySelectorAll('#agents .row').length === 2"), 'until archived chats are shown')
        ranked = [dict(gone, key='w', status='waiting', archived=False, title='Asked first', used_at=100),
                  dict(gone, key='k', status='working', archived=False, title='Used last', used_at=300),
                  dict(gone, key='i', status='idle', archived=False, title='Used between', used_at=200)]
        page.eval(f"receive({json.dumps({'type': 'agents', 'agents': ranked})})")
        check(page.wait("[...document.querySelectorAll('#agents .row .t')].map(t => t.textContent).join() === "
                        "'Used last,Used between,Asked first'"),
              'running chats are listed by when they were last used, not by what they are doing')
        # A turn that is over with tasks still running is not "ready": another
        # dot, another colour and another word, wherever the chat is shown.
        def css(sel, prop):
            return page.eval(f"getComputedStyle(document.querySelector({json.dumps(sel)})).{prop}")
        states = [dict(gone, key='bg', status='idle', archived=False, title='Left a build', used_at=300, transcript=str(chat),
                       background=[{'id': 'b1', 'kind': 'shell', 'what': 'make all', 'percent': 45}]),
                  dict(gone, key='rd', status='idle', archived=False, title='All done', used_at=200, background=[]),
                  dict(gone, key='wt', status='waiting', archived=False, title='Asks', used_at=100, transcript='/nowhere/asks.jsonl')]
        show = lambda agents: page.eval(f"(() => {{ receive({json.dumps({'type': 'agents', 'agents': agents})}); drawSide(); }})()")
        show(states)
        check(page.eval("[...document.querySelectorAll('#agents .row')].map(r => r.querySelector('.dot').className + '|' + r.querySelector('.w').textContent)") ==
              ['dot lead running|running', 'dot lead idle|ready', 'dot lead waiting|needs you'],
              'a chat with tasks still running is told from a ready one in the list')
        check(page.eval(f"{row_of('Markdown fixture chat')}.querySelector('.dot').className + "
                        f"{row_of('Markdown fixture chat')}.querySelector('.w').textContent") == 'dot lead runningrunning',
              'and in its folder')
        check(css('#agents .dot.running', 'borderBottomColor') != css('#agents .dot.idle', 'backgroundColor') and
              css('#agents .dot.running', 'backgroundColor') == 'rgba(0, 0, 0, 0)', 'in another colour and shape')
        check(page.eval("document.querySelector('#chat-meta .dot').className + document.querySelector('#chat-meta .m-status').textContent")
              == 'dot runningrunning', 'and in the open chat\'s header')
        check(page.eval("(() => { const a = document.getElementById('activity'); return !a.hidden && a.textContent.includes('1 task still running') && "
                        "a.querySelector('.task .what').textContent === 'make all' && a.querySelector('progress').value === 45; })()"),
              'whose foot lists the task and how far it is')
        check(page.eval("document.getElementById('count').textContent") == '1 running · 1 ready' and
              page.eval("document.getElementById('need').textContent") == '1 needs you', 'the agents are counted by state')
        # What changes in one row leaves the others, and the row itself, in the page.
        page.eval("window.before = [...document.querySelectorAll('#side .row')]")
        states[0]['background'][0]['percent'] = 46
        show(states)
        check(page.eval("(() => { const now = [...document.querySelectorAll('#side .row')]; return now.length === before.length && "
                        "now.every((r, i) => r === before[i]) && now[0].textContent.includes('46%'); })()"),
              'an update changes what a row says and keeps the row')
        show([states[1], dict(states[0], used_at=50), states[2]])
        check(page.eval("[...document.querySelectorAll('#agents .row')].map(r => before.indexOf(r)).join()") == '1,2,0', 'and its place moves with it')
        # Finding a chat: words in any order, a folder's or sub-project's name among them.
        page.eval("(() => { const f = document.getElementById('filter'); f.value = 'pictures INNER'; f.dispatchEvent(new Event('input')); drawSide(); })()")
        check(page.eval("[...document.querySelectorAll('#side-scroll .row .t')].map(t => t.textContent)") == ['Pictures fixture'],
              'the filter takes words of the title and of where the chat is')
        page.eval("document.getElementById('filter').dispatchEvent(new KeyboardEvent('keydown', {key: 'Enter', bubbles: true}))")
        check(page.eval("st.chat.title") == 'Pictures fixture', 'Enter opens the first match')
        page.eval("(() => { const f = document.getElementById('filter'); f.dispatchEvent(new KeyboardEvent('keydown', {key: 'Escape', bubbles: true})); drawSide(); })()")
        alt = lambda key: page.eval(f"document.body.dispatchEvent(new KeyboardEvent('keydown', {{key: '{key}', altKey: true, bubbles: true}})); drawSide(); st.chat.path || st.chat.key")
        order = page.eval("[...new Set([...document.querySelectorAll('#side-scroll .row')].map(b => b.row.r.id))]")
        here = order.index(str(chat2))
        check(alt('ArrowUp') == order[here - 1] and alt('ArrowDown') == str(chat2), 'Alt and the arrows go through the chats of the list')
        page.eval("document.getElementById('need').click()")
        check(page.eval("st.chat.key") == 'wt', 'the count of those that need you goes to the next one')
        page.eval("st.agents = []; drawSide()")
        # Old chats fold: this week's show, a few at least, the rest behind one row.
        now = time.time()
        many = [{'agent': 'claude', 'id': f'old-{i}', 'path': f'/nowhere/old-{i}.jsonl', 'title': f'Chat {i}', 'cwd': cwd,
                 'mtime': now - (i * 3600 if i < 2 else 10 * 86400 + i), 'bytes': 1, 'sub': '', 'archived': False}
                for i in range(12)]
        many.append({'agent': 'claude', 'id': 'run', 'path': '/nowhere/run.jsonl', 'title': '↳ Explore · Chat 0', 'cwd': cwd,
                     'mtime': now, 'bytes': 1, 'sub': '', 'archived': False, 'parent': '/nowhere/old-0.jsonl'})
        # Headless Chrome may hold the frame the sidebar is drawn in until one is asked for.
        page.eval(f"(async () => {{ st.showArchived = false; st.agents = []; receive({json.dumps({'type': 'folders', 'folders': [{'path': cwd, 'name': 'project', 'subs': [], 'chats': many}]})}); "
                  "await new Promise(r => requestAnimationFrame(r)); })()")
        check(page.wait("document.querySelectorAll('#folders .row').length === 3") and
              page.eval("document.querySelector('#folders .more')?.textContent") == 'Show 9 older',
              'a folder shows this week\'s chats, three at least, and folds the older ones')
        page.eval("document.querySelector('#folders .more').click()")
        check(page.wait("document.querySelectorAll('#folders .row').length === 12"), 'which one click unfolds')
        check(page.eval("![...document.querySelectorAll('#folders .row .t')].some(t => t.textContent.startsWith('↳'))"),
              'a subagent\'s run is not listed as a chat')
        page.call('Page.close')

        # Pictures, a chart, an equation, and how much of the work shows.
        page = Page(debug_port, '')
        page.open(f'{base}&chat={chat2}', 1200, 900, False)
        check(page.wait("document.querySelectorAll('#events figure.pic img').length >= 2"),
              'a transcript image and a picture file are drawn as images')
        check(page.eval("[...document.querySelectorAll('#events img')].every(i => i.src.startsWith('data:image/png;base64,') && i.naturalWidth > 0)"),
              'and they decode')

        # A picture opens on its own, to be zoomed there: the page itself does not pinch-zoom.
        check(page.eval("getComputedStyle(document.body).touchAction") == 'pan-x pan-y', 'the page does not pinch-zoom')
        page.eval("document.querySelector('#events figure.pic img').click()")
        check(page.wait("!document.getElementById('viewer').hidden && document.querySelector('#viewer img').naturalWidth > 0"),
              'clicking a picture opens it in the viewer')
        zoom = "new DOMMatrix(getComputedStyle(document.querySelector('#viewer img')).transform).a"
        check(abs(page.eval(zoom) - 1) < 0.01, 'the viewer opens unzoomed')
        page.call('Input.dispatchMouseEvent', type='mouseWheel', x=600, y=450, deltaX=0, deltaY=-500)
        check(page.wait(f"{zoom} > 2"), 'the wheel zooms the picture in')
        page.call('Input.dispatchKeyEvent', type='keyDown', key='Escape', code='Escape', windowsVirtualKeyCode=27)
        check(page.wait("document.getElementById('viewer').hidden"), 'Escape closes it')
        check(page.eval("!!document.querySelector('#events figure.pic img') && !history.state?.viewer"),
              'back on the chat it was opened from')
        page.call('Emulation.setTouchEmulationEnabled', enabled=True, maxTouchPoints=5)
        page.eval("document.querySelector('#events figure.pic img').click()")
        check(page.wait("!document.getElementById('viewer').hidden"), 'it opens again')
        touch = lambda kind, pts: page.call('Input.dispatchTouchEvent', type=kind,
                                            touchPoints=[{'x': x, 'y': y, 'id': i} for i, (x, y) in enumerate(pts)])
        touch('touchStart', [(560, 450), (640, 450)])
        for step in range(1, 6):
            touch('touchMove', [(560 - 40 * step, 450), (640 + 40 * step, 450)])
        touch('touchEnd', [])
        check(page.wait(f"{zoom} > 3"), 'two fingers pinch the picture in')
        page.eval("history.back()")
        check(page.wait("document.getElementById('viewer').hidden"), 'back closes it')
        check(page.eval("!!document.querySelector('#events figure.pic img')"), 'and leaves the chat open')
        page.call('Emulation.setTouchEmulationEnabled', enabled=False)
        check(page.eval("document.querySelectorAll('#events svg.chart-svg polyline').length") == 2, 'a chart is drawn, a line per series')
        check(page.eval("!!document.querySelector('#events .chart-legend')"), 'with its legend')
        # Equations: mico sets them, and the page shows them in the colour of its text.
        page.eval("document.getElementById('chat').scrollTop = 0")
        check(page.wait("(() => { const all = [...document.querySelectorAll('#events .math')]; "
                        "return all.length === 10 && all.every(n => n.classList.contains('set')); })()"),
              'every equation is typeset: ' + str(page.eval("[...document.querySelectorAll('#events .math')].map(n => n.className + ' ' + n.textContent)")))
        tex = page.eval("[...document.querySelectorAll('#events .math .tex')].map(n => n.textContent)")
        check(tex == ['$L_{i} = x_{i}^2 * y_{i} * 2$', '$a_1 + b_1$', r'$\frac{a}{b}$', r'$$\sum_{i=1}^n x_i * y_i * z_i$$',
                      '$$\\begin{align}\na_1 &= b_1 \\\\\nc_1 &= d_1\n\\end{align}$$', r'$\alpha_{1} + \beta_{1}$',
                      r'$$\int_0^1 f$$', '$|x|$', '$x_1$', '$$x^2 + y^2$$'], f'its LaTeX whole, markdown kept out of it: {tex}')
        check(page.eval("[...document.querySelectorAll('#events .math .ink')].every(n => { const s = getComputedStyle(n), r = n.getBoundingClientRect(); "
                        "return (s.maskImage || s.webkitMaskImage).startsWith('url(\"data:image/png;base64,') && "
                        "s.backgroundColor === s.color && r.width > 4 && r.height > 8; })"), 'drawn as a mask over its own colour')
        check(page.eval("(() => { const li = document.querySelector('#events li .ink').getBoundingClientRect(); return li.height < 30; })()"),
              'one in a line is as tall as the line')
        check(page.eval("document.querySelectorAll('#events td').length") == 2, 'a bar in an equation does not split its cell')
        plain = page.eval("[...document.querySelectorAll('#events .md p')].find(p => p.textContent.startsWith('It costs'))?.textContent")
        check(plain == 'It costs $5 and $10; run echo $x $y.', f'prices and code are no equations: {plain}')
        check(page.eval("[...document.querySelectorAll('#events pre.block')].some(p => p.textContent.trim() === 'echo $a $b')"),
              'nor is a script')
        # Mermaid: mico draws it as the terminal does, a pie is a bar chart, and
        # a kind it does not draw stays its source.
        drawn = "document.querySelector('#events pre.diagram')?.textContent || ''"
        check(page.wait(f"({drawn}).includes('Ship it')"), 'a mermaid flowchart is drawn')
        text = page.eval(drawn)
        check(all(w in text for w in ('Start', 'Ready?', 'yes')) and '┌' in text and '▼' in text and 'graph TD' not in text,
              'in boxes and arrows, not its source')
        check(page.eval("document.querySelector('#events pre.diagram').closest('.code').querySelector('pre.block').hidden"),
              'the source is hidden behind it')
        page.eval("[...document.querySelectorAll('#events .code-bar button')].find(b => b.textContent === 'Source').click()")
        check(page.eval("(() => { const b = document.querySelector('#events pre.diagram').closest('.code'); "
                        "return b.querySelector('pre.diagram').hidden && !b.querySelector('pre.block').hidden && "
                        "b.querySelector('pre.block').textContent.startsWith('graph TD'); })()"),
              'which one click shows instead')
        # A proportional fallback font and fractional zoom must not move
        # the boxes, labels and arrows relative to one another.
        check(page.wait("document.querySelectorAll('#events pre.diagram')[1]?.textContent.includes('▶')"),
              'a wide flowchart initially fits left to right')
        check(page.eval("""(() => {
          const pre = document.querySelectorAll('#events pre.diagram')[1];
          const grid = pre.querySelector('.d-grid');
          grid.style.fontFamily = 'sans-serif';
          grid.style.zoom = '1.25';
          const boxes = [...grid.querySelectorAll('svg rect.node')];
          const labels = [...grid.querySelectorAll('.d-t')];
          const centered = ['👩🏽‍💻 Developer', '数据库', 'Search'].every((name, i) => {
            const label = labels.find(s => s.textContent.trim() === name)?.getBoundingClientRect();
            const box = boxes[i]?.getBoundingClientRect();
            return box && label && Math.abs(label.x + label.width / 2 - box.x - box.width / 2) < 1 &&
                   Math.abs(label.y + label.height / 2 - box.y - box.height / 2) < 1;
          });
          const selection = window.getSelection();
          selection.selectAllChildren(pre);
          const copied = selection.toString();
          selection.removeAllRanges();
          return centered && grid.querySelector('path.line').getTotalLength() > 0 &&
                 grid.querySelector('path.arrow').getTotalLength() > 0 && copied === pre.textContent;
        })()"""), 'wide and joined glyphs stay aligned with the vector drawing, which still copies as text')
        page.eval("""(() => {
          const box = document.querySelectorAll('#events pre.diagram')[1].closest('.code');
          box.querySelector('.code-tools button').click();
          box.style.width = '220px';
        })()""")
        check(page.wait("""(() => {
          const pre = document.querySelectorAll('#events pre.diagram')[1];
          const box = pre.closest('.code');
          return pre.hidden && !box.querySelector('pre.block').hidden && pre.textContent.includes('▼') &&
                 box.querySelectorAll('pre.diagram').length === 1 && box.querySelectorAll('.code-tools button').length === 2;
        })()"""), 'resizing reflows the drawing without closing the source or duplicating controls')
        check(page.eval("""(() => {
          const pre = document.querySelectorAll('#events pre.diagram')[1];
          pre.closest('.code').querySelector('.code-tools button').click();
          const label = [...pre.querySelectorAll('.d-t')].find(s => s.textContent === 'publish');
          return !pre.hidden && pre.scrollWidth === pre.clientWidth && label?.offsetWidth === 7 * 8;
        })()"""), 'at the narrower width the edge label occupies its own seven cells')
        check(page.eval("[...document.querySelectorAll('#events .chart-title')].some(t => t.textContent === 'Pets') && "
                        "document.querySelectorAll('#events svg.chart-svg rect[fill]').length >= 2"),
              'a mermaid pie is drawn as a bar chart')
        # Colours by role, as the page's theme has them.
        check(page.wait("document.querySelectorAll('#events pre.diagram')[2]?.textContent.includes('Broken?')"), 'a coloured flowchart is drawn')
        colours = page.eval("""(() => {
          const grid = document.querySelectorAll('#events pre.diagram')[2].querySelector('.d-grid');
          const css = (sel, prop) => [...grid.querySelectorAll(sel)].map(n => getComputedStyle(n)[prop]);
          const theme = (name) => {
            const s = document.createElement('span');
            s.style.color = `var(${name})`;
            grid.append(s);
            const c = getComputedStyle(s).color;
            s.remove();
            return c;
          };
          const all = (list, want) => list.length > 0 && list.every(c => c === theme(want));
          return {
            danger: all(css('rect.danger', 'stroke'), '--bad'),
            muted: css('rect.node.muted', 'stroke').length === 2 && all(css('rect.muted', 'stroke'), '--dim'),
            arrow: all(css('path.line.success', 'stroke'), '--idle') && all(css('path.arrow.success', 'fill'), '--idle'),
            plain: all(css('path.line:not(.success)', 'stroke'), '--dim'),
            hidden: css('.d-b, .d-l', 'color').every(c => c === 'rgba(0, 0, 0, 0)'),
            label: new Set(css('.d-t.danger', 'color')).size === 1 && css('.d-t.danger', 'color')[0] !== theme('--ink'),
            before: getComputedStyle(document.querySelector('#events pre.diagram rect.node')).stroke === theme('--accent'),
          };
        })()""")
        check(colours and all(colours.values()), f'its boxes and arrows in the theme\'s colours: {colours}')
        # Charts: bars either side of zero, gaps, one bare series, and colours.
        charts = page.eval("""(() => {
          const draw = (spec) => {
            const n = chartNode(JSON.stringify(spec));
            document.getElementById('events').append(n);
            const num = (sel, ...keys) => [...n.querySelectorAll(sel)].map(e => keys.map(k => +e.getAttribute(k)));
            const out = { bars: num('rect', 'y', 'height'), zero: num('line.zero', 'y1'), lines: n.querySelectorAll('polyline').length,
                          dots: n.querySelectorAll('circle').length, text: n.textContent,
                          fills: [...n.querySelectorAll('rect')].map(e => getComputedStyle(e).fill) };
            n.remove();
            return out;
          };
          return [draw({ type: 'bar', x: ['up', 'down', 'gap'], y: [2, -2, null], color: ['success', 'danger'] }),
                  draw({ type: 'line', series: [{ y: [1, 2, null, 3, null, 4, 5] }] }),
                  draw({ type: 'bar', labels: ['a'], y: [3] }),
                  draw({ type: 'hist', values: [1, 2, 3, 4], bins: 2, color: '#ff0000' })];
        })()""")
        bars, line, above, hist = charts or ({}, {}, {}, {})
        zero = bars.get('zero') or [[0]]
        check(len(bars.get('bars', [])) == 2 and abs(sum(bars['bars'][0]) - zero[0][0]) < 0.01 and abs(bars['bars'][1][0] - zero[0][0]) < 0.01
              and abs(bars['bars'][0][1] - bars['bars'][1][1]) < 0.01 and bars['bars'][0][1] > 20 and 'down' in bars['text']
              and len(set(bars['fills'])) == 2,
              f'a bar chart of one bare series has bars on both sides of zero, each in its colour: {bars}')
        check((line.get('lines'), line.get('dots')) == (2, 1) and above.get('zero') == [], f'a null is a gap in a line, not a zero: {line}')
        named = page.eval("""(() => {
          const draw = (spec) => {
            const n = chartNode(JSON.stringify(spec));
            document.getElementById('events').append(n);
            const out = { texts: [...n.querySelectorAll('text')].map(t => t.textContent),
                          values: [...n.querySelectorAll('text.value')].map(t => [t.textContent, t.getAttribute('fill')]),
                          xs: [...n.querySelectorAll('circle')].map(c => +c.getAttribute('cx')), cells: n.querySelectorAll('rect').length };
            n.remove();
            return out;
          };
          return [draw({ type: 'scatter', x: [1, 10, 100, 0], y: [1, 2, 3, 4], log_x: true, xlabel: 'n' }),
                  draw({ type: 'scatter', x: [8, 16, 32], y: [1, 2, 3], log_x: true }),
                  draw({ x: ['2026-01-05', '2026-01-06'], y: [1, 2] }),
                  draw({ type: 'bar', x: [2021, 2022], y: [1, 2] }),
                  draw({ type: 'heatmap', z: [[50, 3], [null, 1204]], labels: ['cat', 'dog'], ylabels: ['x', 'y'] }),
                  draw({ type: 'heatmap', z: [[50, 3]], show_values: false }),
                  draw({ type: 'scatter', x: [-10, 10], y: [1, 2] })];
        })()""")
        decades, doubles, dates, years, heat, bare, below = named or [{}] * 7
        xs = decades.get('xs', [])
        check(len(xs) == 3 and abs((xs[1] - xs[0]) - (xs[2] - xs[1])) < 0.01 and {'1', '10', '100', 'n (log)'} <= set(decades['texts']),
              f'a log x axis puts decades evenly apart, and leaves zero out: {decades}')
        check({'8', '16', '32'} <= set(doubles.get('texts', [])), f'powers of two are marked as such: {doubles}')
        check({'2026-01-05', '2026-01-06'} <= set(dates.get('texts', [])) and {'2021', '2022'} <= set(years.get('texts', [])),
              f'dates name points and years name bars: {dates} {years}')
        check(heat.get('values') == [['50', '#fff'], ['3', '#fff'], ['1204', '#000']] and {'cat', 'dog', 'x', 'y'} <= set(heat['texts']),
              f'a heatmap has its values and labels: {heat}')
        check(bare.get('values') == [] and bare.get('cells') == 3, f'or its colours alone: {bare}')
        check('-10' in below.get('texts', []), f'an axis from below zero is marked from its start: {below}')
        check(len(hist.get('bars', [])) == 2 and set(hist['fills']) == {'rgb(255, 0, 0)'}, f'a histogram has the bins asked for: {hist}')
        check(page.eval("[...document.querySelectorAll('#events .code')].some(b => b.querySelector('pre.block')?.textContent.startsWith('gantt') && !b.querySelector('pre.diagram'))"),
              'a kind mico does not draw stays its source')
        check(page.eval("document.querySelector('#events details.thinking')?.open") is False, 'normal view: thinking is folded')
        page.eval("document.querySelector('#views button[data-view=full]').click()")
        check(page.eval("document.querySelector('#events details.thinking').open && document.querySelector('#events details.tool').open"),
              'the full view opens thinking and every step')
        page.eval("document.querySelector('#views button[data-view=minimal]').click()")
        check(page.eval("!document.querySelector('#events details.tools').open && getComputedStyle(document.querySelector('#events .ev.thinking')).display === 'none'"),
              'the minimal view folds the steps and hides the thinking')
        check(page.eval("document.querySelector('#views button[aria-pressed=true]').dataset.view") == 'minimal', 'the choice is marked')
        check(page.eval("getComputedStyle(document.body).backgroundColor") in ('rgb(250, 249, 247)', 'rgb(20, 20, 22)'),
              'a theme of the system\'s own to begin with')
        page.eval("(() => { const s = document.getElementById('theme'); s.value = 'dracula'; s.dispatchEvent(new Event('change')); })()")
        check(page.eval("getComputedStyle(document.body).backgroundColor") == 'rgb(40, 42, 54)', 'Dracula is chosen from the list')
        check(page.eval("document.documentElement.dataset.theme") == 'dracula', 'and kept on the page')
        page.eval("(() => { const s = document.getElementById('theme'); s.value = 'light'; s.dispatchEvent(new Event('change')); })()")
        check(page.eval("getComputedStyle(document.body).backgroundColor") == 'rgb(250, 249, 247)', 'Light overrides a dark system')
        page.eval("(() => { const s = document.getElementById('theme'); s.value = 'auto'; s.dispatchEvent(new Event('change')); })()")
        check(page.eval("document.documentElement.dataset.theme") is None, 'Auto goes back to the system')
        page.call('Page.close')

        # Pictures are asked for as they come near the screen, as copies that fit it.
        # In a browser without scroll anchoring, as Safari is.
        page = Page(debug_port, '')
        page.call('Page.addScriptToEvaluateOnNewDocument', source="""
          window.asked = []; window.came = [];
          (() => {  // its names are not the page's
          const supports = CSS.supports.bind(CSS);
          CSS.supports = (...a) => a[0] !== 'overflow-anchor' && supports(...a);
          const send = WebSocket.prototype.send;
          WebSocket.prototype.send = function (m) {
            const o = JSON.parse(m);
            if (o.type === 'image') asked.push(o);
            return send.call(this, m);
          };
          window.WebSocket = class extends WebSocket {
            constructor(...args) {
              super(...args);
              this.addEventListener('message', e => {
                const m = JSON.parse(e.data);
                if (m.type === 'image') came.push({at: m.at, preview: !!m.preview, bytes: m.data.length});
              });
            }
          };
          })();
        """)
        page.open(f'{base}&chat={chat3}', 390, 800, True)
        page.wait("!!document.getElementById('chat')")
        page.eval("document.getElementById('chat').style.overflowAnchor = 'none'")
        shown = "document.querySelectorAll('#events figure.pic img').length"
        check(page.wait(f"{shown} > 0 && {shown} === asked.length && !st.chat.rest"), 'the pictures near the end are drawn')
        page.eval("new Promise(r => setTimeout(r, 500))")
        first = page.eval("[asked.length, document.querySelectorAll('#events figure.pic').length, st.atBottom]")
        check(0 < first[0] < 8 and first[1] == 12 and first[2], f'and those further up are not asked for: {first}')
        check(page.eval("asked.every(m => m.max_w >= 390 && m.max_w <= 1120 && m.max_h >= 420)"), 'each with the size it is shown in')
        if has_libwebp():
            check(page.eval("came.every(m => m.preview)") and
                  page.eval("[...document.querySelectorAll('#events figure.pic img')].every(i => i.src.startsWith('data:image/webp') && "
                            "Math.abs(i.clientWidth / i.clientHeight - 2) < 0.05)"), 'and comes as a smaller copy, in its own shape')
            page.eval("document.querySelector('#events figure.pic img').click()")
            check(page.wait("document.querySelector('#viewer img').src.startsWith('data:image/png') && "
                            "document.querySelector('#viewer img').naturalWidth === 1200"), 'opened, it is the original')
            check(page.eval("asked.filter(m => !m.max_w).length") == 1, 'asked for then')
            page.eval("history.back()")
            check(page.wait("document.getElementById('viewer').hidden"), 'the viewer closes')
            page.eval("document.querySelector('#events figure.pic img').click()")
            check(page.eval("document.querySelector('#viewer img').src.startsWith('data:image/png') && asked.filter(m => !m.max_w).length === 1"),
                  'and opened again, it is there already')
            page.eval("history.back()")
            check(page.wait("document.getElementById('viewer').hidden"), 'and closes again')
        page.eval("document.getElementById('chat').scrollTop = 0")
        check(page.wait("!!document.querySelector('#events figure.pic img') && "
                        "!!document.querySelector('#events figure.pic').querySelector('img')"), 'one scrolled to is drawn')
        for step in range(40):
            if page.eval("(() => { const c = document.getElementById('chat'); c.scrollTop += 600; "
                         "return new Promise(r => setTimeout(() => r(c.scrollHeight - c.scrollTop - c.clientHeight < 5), 60)); })()"):
                break
        check(page.wait(f"{shown} === 12"), 'and all of them, read through')
        check(page.eval("new Set(asked.filter(m => m.max_w).map(m => m.at)).size === 12 && asked.filter(m => m.max_w).length === 12"),
              'each asked for once')
        # A picture that grows above what is read does not move it.
        moved = page.eval("""(() => {
          const c = document.getElementById('chat'), fig = document.querySelector('#events figure.pic');
          c.scrollTop = c.scrollHeight / 2;
          st.atBottom = false;
          const below = [...document.querySelectorAll('#events > .ev')].find(n => n.getBoundingClientRect().top > 200);
          const was = below.getBoundingClientRect().top, tall = c.scrollHeight;
          keepPlace(fig, () => { fig.style.height = (fig.offsetHeight + 150) + 'px'; });
          return [c.scrollHeight - tall, Math.round(below.getBoundingClientRect().top - was)];
        })()""")
        check(moved == [150, 0], f'a picture growing further up leaves what is read where it is: {moved}')
        page.call('Page.close')

        # Going back to a chat shows it at once, where it was read to; the same
        # after the connection was lost. Only what came since is added.
        page = Page(debug_port, '')
        page.open(f'{base}&chat={chat}', 390, 500, True)
        check(page.wait("document.querySelectorAll('#events .ev').length >= 4 && !st.chat.rest"), 'the chat to come back to is open')
        page.eval("(async () => { await new Promise(r => requestAnimationFrame(r)); const c = document.getElementById('chat'); c.scrollTop = 120; "
                  "await new Promise(r => setTimeout(r, 200)); window.first = document.querySelector('#events .ev'); "
                  "window.shown = document.querySelectorAll('#events > *').length; })()")
        check(page.eval("st.atBottom") is False, 'read from further up')
        back = page.eval(f"(async () => {{ openChat({json.dumps(str(chat2))}, ''); const other = !document.contains(first); openChat({json.dumps(str(chat))}, ''); "
                         "const now = document.contains(first); await new Promise(r => setTimeout(r, 300)); "
                         "return [other, now, document.getElementById('chat').scrollTop]; })()")
        check(back == [True, True, 120], f'a chat gone back to is there at once, where it was: {back}')
        # As a phone does it: out to the list, into another, out again and back.
        row_for = lambda title: f"[...document.querySelectorAll('#recent .row')].find(r => r.textContent.includes({json.dumps(title)}))"
        for title in ('Pictures fixture', 'Markdown fixture chat'):
            page.eval("document.getElementById('back').click()")
            check(page.wait("document.getElementById('app').dataset.screen === 'list'"), 'out to the list')
            page.eval(f"{row_for(title)}.click()")
            time.sleep(0.4)
        check(page.eval("[document.contains(first), document.getElementById('chat').scrollTop]") == [True, 120],
              'left and entered through the list, it is still where it was read to')
        page.eval("st.ws.close()")
        check(page.wait("!connected") and page.wait("connected"), 'the connection comes back')
        with chat.open('a') as f:
            f.write(json.dumps(rec('assistant', {'role': 'assistant', 'content': [{'type': 'text', 'text': 'Said while you were away.'}]}),
                               separators=(',', ':')) + '\n')
        check(page.wait("document.getElementById('events').textContent.includes('while you were away')"), 'what was said since is added')
        check(page.eval("[document.contains(first), document.querySelectorAll('#events > *').length - shown, document.getElementById('chat').scrollTop]")
              == [True, 1, 120], 'to what was there, once, and the page stays where it was read')
        check(page.eval("!document.getElementById('latest').hidden && document.getElementById('latest').textContent") == '↓ 1 new', 'and says so')
        page.eval("st.ws.onmessage = null")
        asks = {'key': 'other', 'agent': 'claude', 'status': 'waiting', 'cwd': cwd, 'transcript': '/nowhere/other.jsonl', 'title': 'Other'}
        page.eval(f"receive({json.dumps({'type': 'agents', 'agents': [asks]})})")
        check(page.eval("document.getElementById('back').dataset.need") == '1' and
              page.eval("document.getElementById('back').getAttribute('aria-label')") == 'Back to chats: 1 needs you',
              'inside a chat, a phone\'s ‹ says that another needs you')
        # From one of your messages to another, and to the end.
        page.eval("""(() => { $('events').replaceChildren(); st.chat.seen = []; st.chat.start = true; st.atBottom = true;
          const long = i => ({k: 'assistant', text: ('Reply ' + i + ' paragraph. ').repeat(60)});
          addEvents({where: 'tail', start: true, events: [1, 2, 3].flatMap(i => [{k: 'user', text: 'Ask ' + i}, long(i)])}); })()""")
        time.sleep(0.3)
        top = ("(() => { const t = document.getElementById('chat').getBoundingClientRect().top; "
               "return [...document.querySelectorAll('#events .ev.user')].find(n => Math.abs(n.getBoundingClientRect().top - t - 12) < 2)?.textContent; })()")
        jump = lambda way: page.eval(f"document.getElementById('jump-{way}').click(); {top}")
        check(not page.eval("document.getElementById('jump').hidden") and [jump('up'), jump('up'), jump('down')] == ['Ask 3', 'Ask 2', 'Ask 3'],
              'the arrows go from one of your messages to the next')
        page.call('Page.close')

        # A replacement transcript on the same live agent must reset the chat
        # and subscribe from its first record. Unknown content stays inspectable.
        page = Page(debug_port, '')
        page.open(f'{base}&chat={chat}', 1200, 900, False)
        check(page.wait("document.querySelectorAll('#events .ev').length >= 4"), 'the old chat loaded before clear')
        page.eval("st.chat.key = 'clear-fixture'; st.agents = [{key: 'clear-fixture', status: 'idle', "
                  f"transcript: {json.dumps(str(codex))}, title: 'New chat'}}]; agentsChanged()")
        check(page.wait("!!document.querySelector('#events details.translation-warning')"),
              'a replacement transcript shows its translation warning')
        check(page.eval("document.getElementById('events').textContent.includes('First prompt after clear') && "
                        "document.getElementById('events').textContent.includes('Supported reply') && "
                        "!document.getElementById('events').textContent.includes('What changed')"),
              'the replacement starts at the first prompt and clears the old chat')
        page.eval("document.querySelector('#views button[data-view=minimal]').click()")
        check(page.eval("getComputedStyle(document.querySelector('#events .translation-warning')).display !== 'none'"),
              'translation warnings remain visible in minimal view')
        page.eval("document.querySelector('#events .translation-warning > summary').click()")
        check(page.eval("document.querySelector('#events .translation-warning').open && "
                        "document.querySelector('#events .translation-warning pre').textContent.includes('RAW_UNKNOWN_MARKER')"),
              'a warning expands to the original content')
        check(page.eval("document.querySelectorAll('#events .translation-warning script').length === 0 && "
                        "!!document.querySelector('#events .translation-warning .code-bar button')"),
              'original content is inert and has a copy button')

        # The shared panel keeps the parent chat and its draft intact while
        # changing between subagent messages, terminal output and Btw replies.
        agent = {'key': 'clear-fixture', 'status': 'idle', 'agent': 'claude', 'cwd': cwd,
                 'transcript': str(codex), 'title': 'Work fixture', 'background': [
                     {'id': 'cell 3', 'kind': 'shell', 'what': 'build', 'percent': 45},
                     {'id': 'monitor-1', 'kind': 'monitor', 'what': 'watch the bake'}]}
        items = [
            {'id': 'terminal-1', 'kind': 'terminal', 'title': 'make <img src=x onerror=alert(1)>', 'status': 'working',
             'at': 0, 'info': '45% · 45/100 · 2m 05s left'},
            {'id': 'agent-1', 'kind': 'agent', 'title': 'Review the change', 'status': 'working', 'at': 0, 'info': 'Explore'},
            {'id': 'btw-1', 'kind': 'btw', 'title': 'Why this approach?', 'status': 'done', 'at': 0, 'info': ''},
            {'id': 'terminal-done', 'kind': 'terminal', 'title': 'previous build', 'status': 'done', 'at': 0, 'info': ''}]
        for width, height, touch in ((1200, 900, False), (390, 800, True)):
            if touch:
                page.call('Page.close')
                page = Page(debug_port, '')
                page.open(f'{base}&chat={codex}', width, height, touch)
                check(page.wait("!!document.querySelector('#events .translation-warning')"), 'the phone chat loaded')
            page.eval("window.panelMessages = []; st.ws.onmessage = null; st.ws = {readyState: WebSocket.OPEN, send: m => panelMessages.push(JSON.parse(m))}")
            page.eval(f"st.chat.key = 'clear-fixture'; receive({json.dumps({'type': 'agents', 'agents': [agent]})}); "
                      f"receive({json.dumps({'type': 'work_state', 'path': str(codex), 'items': items, 'selected': '', 'supports_btw': True})})")
            check(page.wait("document.querySelector('#agents .m')?.textContent.includes('2 in background')"),
                  f'background work remains visible in the sidebar at {width}px')
            page.eval("window.mainEvent = document.getElementById('events').firstElementChild; "
                      "document.getElementById('prompt-text').value = 'Keep this main draft'; openWork('terminal')")
            page.eval(f"receive({json.dumps({'type': 'work_state', 'path': str(codex), 'items': items, 'selected': 'terminal-1', 'supports_btw': True, 'output': '<script>inert terminal output</script>'})})")
            check(page.eval("!document.getElementById('work-panel').hidden && "
                            "document.querySelector('#work-list .work-info').textContent.includes('45/100') && "
                            "document.querySelector('#work-output pre').textContent.includes('<script>inert terminal output</script>')"),
                  f'terminal progress and output show in the panel at {width}px')
            check(page.eval("document.querySelectorAll('#work-panel img, #work-panel script').length === 0 && "
                            "document.documentElement.scrollWidth <= innerWidth && "
                            "document.getElementById('work-panel').getBoundingClientRect().bottom <= innerHeight"),
                  f'the panel fits the screen and keeps output inert at {width}px')
            page.eval("document.getElementById('work-tab-agent').click()")
            page.eval(f"receive({json.dumps({'type': 'work_state', 'path': str(codex), 'items': items, 'selected': 'agent-1', 'supports_btw': True, 'output': '**Assistant**: Found the problem.'})})")
            check(page.eval("document.querySelector('#work-output strong').textContent === 'Assistant' && "
                            "document.getElementById('events').firstElementChild === window.mainEvent && "
                            "document.getElementById('prompt-text').value === 'Keep this main draft'"),
                  'reading a subagent preserves the parent transcript and draft')
            page.eval("document.getElementById('work-tab-btw').click()")
            page.eval(f"receive({json.dumps({'type': 'work_state', 'path': str(codex), 'items': items, 'selected': 'btw-1', 'supports_btw': True, 'output': 'Because **it stays responsive**.'})})")
            check(page.eval("!document.getElementById('btw-form').hidden && "
                            "document.querySelector('#work-output strong').textContent === 'it stays responsive'"),
                  'Btw replies use the same panel with a separate composer')
            page.eval("window.panelMessages = []; window.savedWS = st.ws; "
                      "st.ws = {readyState: WebSocket.OPEN, send: m => panelMessages.push(JSON.parse(m))}; "
                      "document.getElementById('btw-text').value = 'What about caching?'; "
                      "document.getElementById('btw-form').requestSubmit()")
            check(page.eval("panelMessages.some(m => m.type === 'btw' && m.key === 'clear-fixture' && m.text === 'What about caching?') && "
                            "document.getElementById('prompt-text').value === 'Keep this main draft'"),
                  'a side question is sent separately from the main draft')
            page.eval("st.ws = savedWS")
            if os.environ.get('MICO_WEB_SCREENSHOTS'):
                shot = page.call('Page.captureScreenshot', format='png')['data']
                Path(os.environ['MICO_WEB_SCREENSHOTS'] + f'-{width}.png').write_bytes(base64.b64decode(shot))
            page.eval("document.dispatchEvent(new KeyboardEvent('keydown', {key:'Escape', bubbles:true}))")
            check(page.eval("document.getElementById('work-panel').hidden && "
                            f"document.activeElement.id === '{'chat-menu' if touch else 'work-toggle'}' && "
                            "document.getElementById('prompt-text').value === 'Keep this main draft'"),
                  'Escape closes the panel and restores focus without changing the draft')

        # Count the actual work, avoiding timing thresholds that depend on
        # the machine: shared chart x values and tool groups must be linear.
        chart_work = page.eval("""(() => {
          const n = 2000, x = Array.from({length: n}, (_, i) => i);
          const code = JSON.stringify({type: 'line', x, series: [{y: x}, {x: [0, 10], y: [1, 2]}]});
          const map = Array.prototype.map;
          let visits = 0, node;
          Array.prototype.map = function (...args) { visits += this.length; return map.apply(this, args); };
          try { node = chartNode(code); } finally { Array.prototype.map = map; }
          const lines = [...node.querySelectorAll('polyline')];
          return {visits, points: lines.map(l => l.getAttribute('points').split(' ').length)};
        })()""")
        check(chart_work and chart_work['visits'] < 40000 and chart_work['points'] == [2000, 2],
              f'chart coordinates are converted in linear work: {chart_work}')
        tool_work = page.eval("""(() => {
          st.calls.clear();
          const events = Array.from({length: 1000}, (_, i) => [
            {k: 'tool_call', name: 'exec', tool: String(i)},
            {k: 'tool_result', tool: String(i), text: 'out', ok: i !== 2}
          ]).flat();
          events.pop();
          const query = Element.prototype.querySelectorAll;
          let visits = 0, frag;
          Element.prototype.querySelectorAll = function (...args) {
            const result = query.apply(this, args); visits += result.length; return result;
          };
          try { ({frag} = buildEvents(events, null)); } finally { Element.prototype.querySelectorAll = query; }
          const group = frag.firstChild;
          const first = group.firstChild.textContent;
          buildEvents([{k: 'tool_result', tool: '999', text: 'done'}], group);
          return {visits, first, final: group.firstChild.textContent};
        })()""")
        check(tool_work and tool_work['visits'] < 10000 and '1000 commands' in tool_work['first'] and
              '1 running' in tool_work['first'] and '1 failed' in tool_work['first'] and
              'running' not in tool_work['final'] and '1 failed' in tool_work['final'],
              f'large tool groups update their totals in linear work: {tool_work}')
        run = page.eval("""(() => {
          st.calls.clear();
          const {frag} = buildEvents([
            {k: 'thinking', text: 'first'},
            {k: 'tool_call', name: 'Read', tool: 'r1'}, {k: 'tool_result', tool: 'r1', text: 'a'},
            {k: 'thinking', text: 'then'}, {k: 'assistant', text: '  '},
            {k: 'tool_call', name: 'Bash', tool: 'r2'}, {k: 'tool_result', tool: 'r2', text: 'b'},
            {k: 'task', text: 'a background task finished'},
            {k: 'tool_result', tool: 'gone', text: 'c'},
            {k: 'tool_call', name: 'Edit', tool: 'r3'}, {k: 'tool_result', tool: 'r3', text: 'd'},
            {k: 'assistant', text: 'done'},
          ], null);
          return [...frag.children].map(n => n.className + (n.classList.contains('tools') ? ':' + n.firstChild.textContent : ''));
        })()""")
        check(run == ['ev thinking', 'ev tools:1 command, 1 file edit, 1 file read, 1 other tool call', 'ev assistant'],
              f'thinking, a notice or a lone result between calls keeps them one group: {run}')
        edge = page.eval("""(() => {
          closeWork(); st.chat.start = false; st.chat.rest = false; st.calls.clear(); $('events').replaceChildren();
          addEvents({where: 'tail', start: false, events: [{k: 'tool_call', name: 'Bash', tool: 'e2'}, {k: 'tool_result', tool: 'e2', text: 'x'}]});
          addEvents({where: 'older', start: true, events: [{k: 'user', text: 'go'}, {k: 'tool_call', name: 'Read', tool: 'e1'}, {k: 'tool_result', tool: 'e1', text: 'y'}]});
          return [...$('events').children].map(n => n.className + (n.classList.contains('tools') ? ':' + n.firstChild.textContent : ''));
        })()""")
        check(edge == ['ev user', 'ev tools:1 command, 1 file read'], f'a run cut by the edge of a slab of history is one group: {edge}')
        anchor = page.eval("""(async () => {
          closeWork(); st.chat.start = true; st.calls.clear(); $('events').replaceChildren();
          const events = n => Array.from({length:n}, (_,i) => ({k:'assistant', text:'Message '+i+' paragraph text. '.repeat(20)}));
          addEvents({where:'tail', start:true, events:events(100)});
          addEvents({where:'tail', start:true, events:events(100)});
          if ($('events').children.length !== 100) return 100000;
          await new Promise(requestAnimationFrame); await new Promise(requestAnimationFrame);
          const c=$('chat'); c.scrollTop=500; st.atBottom=false;
          await new Promise(requestAnimationFrame);
          const anchor=$('events').children[20], before=anchor.getBoundingClientRect().top;
          addEvents({where:'older', start:true, events:events(50)});
          await new Promise(requestAnimationFrame);
          return anchor.getBoundingClientRect().top-before;
        })()""")
        check(anchor is not None and abs(anchor) < 1, f'loading older history keeps the reading position: {anchor}')
        page.call('Page.close')

        if not failures:
            print('web ui: markdown, tool groups, questions, phone screens and inert transcripts passed')
    finally:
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
