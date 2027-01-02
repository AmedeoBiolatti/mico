# mico — the full manual

The short version is the [README](../README.md). This is everything else:
every key, every tab, and why the code is shaped the way it is.

A visibility and interaction layer over terminal coding agents. Not a harness:
mico never touches a model API, never owns an agent loop, and never writes into
`~/.claude`, `~/.codex`, `~/.gemini/antigravity-cli`, `~/.pi`, or `~/.omp`,
with one narrow exception: Claude's folder trust flag (see **New sessions in a
new folder** below). If mico dies, your
agents keep running. Supported agents: **Claude Code**, **Codex**,
**Antigravity CLI** (`agy`), **pi**
(`@earendil-works/pi-coding-agent`), and **Oh My Pi** (`omp`) — pi and omp
share one adapter, since omp is built on pi's engine and writes the same
session format.

Each agent's sessions are looked for where the agent itself keeps them:
`$CLAUDE_CONFIG_DIR`, `$CODEX_HOME`, `~/.gemini/antigravity-cli` (agy),
`$PI_CODING_AGENT_DIR` (pi and omp), an
omp profile (`$OMP_PROFILE`, `~/.omp/profiles/<name>/agent`) or omp's
`$XDG_DATA_HOME/omp`, and the flat folder `$PI_CODING_AGENT_SESSION_DIR` or a
`--session-dir` on the command line names — the home-directory defaults
otherwise.
For a live omp launch, `--profile <name>` selects that profile's transcript
folder. Codex's `--cd` / `-C` and omp's `--cwd` also set the folder mico uses
to match the live chat, including relative paths.

## Status: M3 — daemon, live agents, raw + chat views

Agents run in a background daemon and survive the client exiting, an ssh drop,
or a closed laptop. Each is shown as its real terminal or as a chat rendered
from its transcript, switchable per pane; stored sessions are browsable and
forkable.

```
cmake -S . -B build -G Ninja && cmake --build build
./build/mico            # attach; starts a daemon if none is running
```

| command | |
|---|---|
| `mico` | attach, starting a daemon if needed |
| `mico --attach` | attach only; fail if no daemon is running |
| `mico --daemon` | run the daemon in the foreground |
| `mico update` | install the latest release over this binary, after checking its SHA-256 (`--check` only looks); then `mico reset` to reload it |
| `mico --version` | print the version |
| `mico kill` | stop the daemon **and every agent it owns** (the next daemon resumes them) |
| `mico reset` | reload the daemon in place and attach; agents keep working (just `mico` if no daemon runs) |
| `mico --local` | single process; agents die with it |

Detaching is just closing the client, or pressing `q`. Agents keep running.
Detaching never stops agents. `mico kill` or `:quit` stops them all.

A newly created chat with no draft, sent message or queued work closes when
you select another chat or project. Resumed chats, forks and raw commands stay
open. Typing or pasting directly in an agent's raw terminal also keeps it open.

| key | |
|---|---|
| `alt-1` · `alt-2` · `alt-3` | focus Projects · Chats · the chat and its message box, from anywhere (over a raw pane too) |
| `alt-←` · `alt-→` | previous / next pane: Projects ↔ Chats ↔ Chat; stop at either end; also works while typing and over a raw pane |
| `tab` / `shift-tab` | cycle pane focus |
| `↑ ↓ j k`, `pgup/pgdn`, `end` | move / scroll |
| `d` | cycle density · `a` show/hide archived chats |
| `space` | select a chat · `⇧↑`/`⇧↓` extend · `ctrl-a` all · `esc` clear |
| left click | open/resume a chat, expand/collapse a tool call (opens on release), open a link |
| `ctrl` + left click | open a URL or file link with the system's default app |
| left drag | select text and copy it to the clipboard |
| `↑ ↓ ← →`, `enter`, `space`, `1`-`9` | answer a live question card (click an option or its header too); optional Codex cards take only arrows and `enter` |
| `Shift+←` | jump to the newest unanswered Codex question; `Esc` returns to the draft |
| drag a seam | resize the split either side of it |
| drag the scrollbar | seek anywhere in the transcript; click the track to jump |
| right click | context menu |
| `:`, `alt-x` or `F1` | mico's command line — `:help` lists everything; `alt-x` and `F1` work while typing a message, and over a raw pane |
| `q` | detach — agents keep running (not while a raw pane has focus) |
| `F2` | toggle raw ↔ chat for the focused agent |
| `F3` | next pane · `F4` new Claude · `F5` new Codex · `F6` fork |
| `F7` | new agent — pick `claude`, `codex`, `agy`, `pi`, `omp` or type any command, then pick the folder |
| `ctrl-k` · `F12` | go to any chat, in any folder, by name (`F12` works over a raw pane too) |
| `ctrl-g` | outline of the chat on screen: go to any message, edit, failure or question in it |
| `alt-↑` / `alt-↓` | step to the previous / next message you wrote |
| `F8` | selection mode: hands the mouse back so your terminal can copy |
| `F10` | detach (works even over a raw pane) |
| `F11` | open or close the focused chat's Work panel |

Function keys and pane-focus shortcuts stay global even over a raw pane.
Other keystrokes are forwarded to the agent.

Testing hooks, so the TUI can be exercised without a tty:

```
mico --dump [w h] [--project N --session N --density 0|1|2 --scroll N]
mico --vt FILE [--dump w h]     replay captured pty bytes through the emulator
mico --spawn 'CMD'              run any command as a pane (no adapter)
mico --spawn-agent claude|codex|agy|pi|omp  start an agent at launch
mico --math 'TEX' out.png [--inline] [--cell W H]   draw one equation to a PNG
mico --chart 'JSON' out.png [--cols N] [--cell W H]   draw one chart to a PNG
```

The self-tests and the benchmark are a binary of their own, built beside mico
and never installed, so the mico that ships carries none of their code:

```
mico-test --selftest            JSON reader, wrapper, markdown, both adapters
mico-test --api-test            the state protocol against fixture sessions
mico-test --bench               time scan, open, frame and scroll paths
```

The self-test also covers session identity, resume, draft isolation, tool
completion, transcript tailing, and terminal input backpressure using temporary
fixtures. `python3 tests/daemon_input.py` checks fragmented paste delivery and
Escape against an isolated daemon; neither test starts a real coding agent.
`python3 tests/claude_questions.py` checks question choices, multi-select,
review submission, cancellation, and stalled delivery against a simulated
Claude terminal that delays rendering and rejects batched keystrokes.
`ctest --test-dir build --output-on-failure` runs all of these, each with its
own HOME and XDG dirs; GitHub CI runs it on every push to `main` or `ci/**` and
on every pull request, built with both GCC 13 and Clang 18.
`python3 tests/render_preview.py artifacts/design/preview` renders the actual
terminal cells at several sizes using synthetic chats (requires Pillow).

`--vt` is how the emulator is regression-tested: capture real agent output with
`script`, replay it, diff the grid.

## On a phone

Below 80 columns — a phone in portrait, over ssh — mico shows one pane at a
time instead of the sidebar beside the chat:

```
 ‹ Folders │ mico                    ≡
▌· Fix the tabs
▌  working · Claude · 1 in background
 · Themes improvement
   saved · Claude                   3h
```

- **Folders**, **Chats**, **the chat**: tap a folder for its chats, a chat
  to open it. `‹` in the top bar goes back (so do `←` and Backspace on the
  lists); `Alt+1`/`Alt+2`/`Alt+3` jump to each, and so do `Ctrl+1`/`2`/`3`
  where the terminal can send them. A plain terminal has no bytes for
  Ctrl+digit (Ctrl+1 is a `1`, Ctrl+3 an Esc); they arrive only as kitty's
  `CSI 49;5u` or xterm's modifyOtherKeys `CSI 27;5;49~`. `mico --keys` shows
  what a terminal sends for each key, and what mico makes of it.
- `Alt+←` / `Alt+→` move between Folders, Chats and the chat, stopping at
  either end, just as they move focus between panes on a wide terminal.
- **≡** is the menu: go to any chat, a new agent, raw terminal ↔ chat view,
  the pane's own menu (what right-click opens), every tab, all commands, and
  detach — nothing needs a function key.
- Panes lose their borders: on a phone every column is the chat's.

Settings → Appearance → Layout chooses `auto` (compact below 80 columns),
`wide` or `compact`. Every attached terminal shares one layout, sized to the
smallest: while a phone is attached, a terminal attached elsewhere is drawn
at the phone's size too.

## Projects

mico tracks a **curated list of folders**, not every directory an agent has ever
run in. The list lives in `$XDG_CONFIG_HOME/mico/folders` (one absolute path per
line) and seeds with mico's own working directory on first run.

The Projects pane ends with a `+ add folder` row — select it and press Enter,
or right-click the empty part of the list for **Add folder…** (or `:folder`);
right-click a folder to **Remove folder**, or **Stop all agents** to close every
open chat in it (its sub-projects' too; on a sub-project's own menu, just that
one's). The menu says how many are open and how many are working before you
choose; a working agent is stopped like the rest, and every chat stays in the
list to be resumed.
Adding opens a folder browser in mico itself, starting at `~/`: typing
narrows the folders listed, `Tab` goes into the one under the cursor, `Enter`
tracks it, and the last row tracks exactly the path typed. It works the same
over ssh. (It used to open `zenity`/`kdialog`, which blocked the daemon — every
agent's screen — for as long as that window was open.) A tracked folder shows
even with no sessions yet (its count reads `—`); sessions whose working
directory is not a tracked folder are simply not shown.

A tracked folder can go missing — a disconnected network drive, a deleted
checkout. Its chats still list from the transcripts, and resuming one runs in a
folder that exists (the selected folder, another tracked one, or `$HOME`) with
the status saying `(original folder unavailable)`, rather than leaving a dead
pane that never started.

Each folder carries the same mark as its chats (below) when it has a live
agent. With several, it shows the one that wants you most: `!` needs you, then
`●` a new reply, then the working spinner, then `○` ready. Nothing running means
no mark, so the sidebar still reads as a list of folders when the daemon is idle.

### Sub-projects

A folder can be split into sub-projects: right-click it → **Add
sub-project…**, pick the folder the sub-project runs in, then name it. The
Projects pane shows them as a tree, each under its folder (`└ web`), with where
it runs (`./web`, or `same folder`) and how many chats it has. Selecting one
narrows the chat list to its chats, a new chat started there runs in its
folder, and on Usage, Search, Tools and Diff it is one more level of the filter:
All folders → a folder → a sub-project → a chat.

Sub-projects nest: right-click a sub-project → **Add sub-project…** puts one
inside it, in its folder or one under it, and so on as deep as you like
(`shop › web › api`). Each level is indented under the one it is in, counts
the chats of those nested in it too, and selecting it lists them all: `web`
shows its own chats and `web › api`'s.

Which chats a sub-project holds depends on its folder:

- **A folder of its own** (anywhere under its parent's): every chat run in
  that folder or below it, unless a sub-project nested deeper has a folder
  closer to the chat's. Such chats are listed under the project even though
  their folder is not the project's own — a tracked folder used to show only
  chats run exactly there.
- **Its parent's own folder** (the project's, for one at the top): the
  folder cannot tell its chats from the parent's, so it holds the chats started
  from it, and the ones you put in it with right-click on a chat → **Move to
  sub-project…**.

A folder or sub-project that holds sub-projects has a `▾` before its name;
click it, or press `Space` (or `←`; `→` opens one again) to fold it to `▸`
and hide what is inside. A folded row says how many it hides (`+3`), and its
chats still show their state:

- The mark before its name is the most urgent of every chat inside it.
- At the right it counts them by state: `!2` need you, `●1` have a reply you
  haven't read, `⠋3` are working. Ready chats are not counted.

So `▸! shop  !1 ⠋2 +3` says one chat in there needs you, without opening
it. On an open row the counts cover only the chats no row below shows, so
each chat is counted once on the screen. Folding the sub-project the chat
list is filtered to moves the selection onto the folded row. `←` on a row
that is already folded, or holds nothing, goes up to the one it is in. In the
compact layout `←` goes back, so use `Space` there. Folds are kept with the
view.

When the list is longer than the pane, a scrollbar in its last column shows
where you are; click or drag it to scroll.

A move overrides the folder either way, including "No sub-project". Right-click
a sub-project to rename or remove it. A rename takes those nested in it along;
removing one removes those nested in it too, and sends their chats to what it
was in (the folder, for one at the top). It is all mico's own bookkeeping, in `$XDG_CONFIG_HOME/mico/subprojects`
— the agents' files are never touched.

The selected folder is remembered by its path, not its place in the list: the
list re-sorts as chats move, and a remembered position used to land on
whichever folder moved into it.

## Client and daemon

The daemon owns everything stateful — ptys, terminal emulators, transcript
tailing, layout — and it also does the rendering. The client owns its terminal
and nothing else: it forwards the bytes its terminal produced and writes the
bytes the daemon sends back. Neither side models the other's state, which is
why the protocol is six messages.

```
client                          daemon
  raw stdin bytes  ──Input──▶     InputDecoder ─▶ App
  cell-diff ANSI   ◀──Frame──     encode_frame(back, per-client front)
  size on attach   ──Hello──▶     surface sized to the smallest client
```

Each attached client keeps its own front buffer inside the daemon, so a client
joining late gets a full repaint without disturbing anyone already attached, and
several terminals can watch the same session at once. An idle daemon with no
clients renders nothing at all.

The client cannot decode input and does not try: sending raw bytes keeps one
implementation of escape-sequence parsing, in one place, whether mico is running
locally or across an ssh connection.

## Web view

`:web on` has the daemon serve a web page on `127.0.0.1:7311` (`:web on PORT`
for another port; `:web off` stops it; `:web lan` serves it to the local
network too, below). `:web` puts the page's address on the
clipboard. The address carries a token, `#token=…`, which the page needs to
connect; add `&chat=<transcript path>` to open a chat directly.

The page lists the tracked folders and the running agents, shows a chat as it
grows, loads older history, starts, stops, resumes and forks agents, and sends a
running one a message, answers its questions and permission dialogs, and
interrupts it.

- **Questions** the agent asks (a multiple-choice card) become buttons while
  they wait: tap an option (several, for a multi-select), then **Send answer**.
- **A permission dialog or a plan** to approve takes the message box's place:
  each choice a button, with a note field where the dialog takes one.
- **Interrupt** sends Esc, as in the terminal; **Stop** ends the agent.
- **Model, effort and mode** are chips beside a running chat's state (in its
  **⋯** on a phone): a click lists the values the terminal's chip would, the one
  in use checked, and a pick sets it the same way (`chip_choices {key, field}`,
  then `chip_set {key, field, id}` with a choice's id; anything else is
  refused). A setting only the agent's own picker can change — the model chip
  before mico has read the model list — says so instead.
- **Images go with a message**: paste one into the message box, drop one on
  it, or press **+** to pick some (a phone offers its gallery and camera). They
  wait above the box, each with a × to take it off, up to eight a message. A
  large picture is scaled to 2000 px on its longer side before it leaves the
  browser. The daemon saves each where a terminal paste goes
  (`$XDG_RUNTIME_DIR/mico/images`) and hands the agent its path ahead of the
  text, as the terminal's Ctrl+V does (`send {key, text, images}`).

mico answers as its terminal panel does: the protocol carries the *choice*
(`answer_permission {key, index, note}`, `answer {key, tool, chosen}`,
`interrupt {key}`), and the daemon walks the agent's own cursor there and
confirms, through the same code (`src/core/answers.cpp`) — and only a question
that is waiting, read from the agent's own transcript, never as a client says it
was.

- **Sub-projects** are listed under their folder, each with its own chats and a
  **+** to start an agent in it, and the sub-projects nested in it inside it.
- **Todos** of a folder ([Notes](#notes)) are on its screen on a phone, and a
  line in the list on a desk, folded until you click it; a sub-project has its
  own. Tick one, or write one in the box: the **+** of a section puts it there,
  and a folder's **+** starts the list of a folder without one. The page changes
  the same `notes/TODO.md`, a line at a time, and shows within about a second
  what you, an editor or an agent changed in it. A tick is refused if that line
  changed meanwhile. Only the folders and sub-projects mico lists can be
  read or written this way.
- **Minimal, Normal, Full** (beside the chat's title; in its **⋯** on a phone): minimal keeps the
  conversation and folds every run of steps to its line, normal opens short
  runs, full opens every step with its output and the thinking. The choice is
  remembered in the browser.
- **Pictures** a chat holds (screenshots, an image the agent read) and local
  files a message shows with `![alt](/path/to/file.png)` are drawn as images,
  fetched when they come within a screen of being seen. What is fetched is a
  copy that fits the message, a WebP of a seventh of the size or so for a large
  screenshot, made by worker threads and kept a while; a picture under 64 KB, a
  GIF, and every picture where the system has no libwebp come as they are. A
  click or tap opens one on its own, over the page, where the original takes
  the copy's place as soon as it is there, to be zoomed: pinch, scroll the wheel, press + and −,
  or double-tap where to look; drag to move around a zoomed picture. Esc,
  ×, the browser's back, or a tap beside an unzoomed picture closes it. The
  page itself does not pinch-zoom, which only made its bars bigger. **Charts**
  (```` ```chart ````) are drawn as SVG: line, scatter, bar, hist, heatmap and
  several side by side; a CSS colour is used as given. **Mermaid diagrams** (```` ```mermaid ````) use the same
  layout as the terminal. The browser draws boxes and connectors as SVG so
  lines meet at any zoom. A dot marks a junction and a small gap marks a
  crossing. Colours are the page theme's. You can select and copy the drawing as text. Flowcharts, state and
  sequence diagrams adjust to the width of the chat and scroll sideways
  when they cannot fit. A pie is a bar chart.
  **Source** shows the block's code instead, and **Copy** copies it. A kind
  mico does not draw (gantt, class, ER…) shows as code. **Equations** (`$…$`
  and `\(…\)` in a line; `$$…$$`, `\[…\]` and a bare
  `\begin{align}…\end{align}` on their own) are typeset by mico as in the
  terminal, in the text's colour and size; one too wide for the screen scrolls
  sideways. They copy as LaTeX, and one mico cannot draw shows it. Two prices
  in a line (`$5 and $10`) are not an equation. A chart read from a data file
  is terminal-only for now.
- **A phone gets one screen at a time**, the list, a folder, then the chat, as
  the terminal does below 80 columns, each with a ‹ that is the browser's own
  back (so the phone's back gesture works), tap targets that fit a thumb, and a
  message box that sits above the keyboard. On a touch screen Enter is a new
  line and ↑ sends; with a keyboard, Enter sends.
  - The list keeps a folder to a line — its chats, what is running in it, when
    it was last used — and puts the chats last used, across every folder,
    under **Recent**. A tap on a folder opens its own screen: **New chat**, its
    chats, then each sub-project with its own.
  - A chat's header is its title (two lines of it) and one line of what it is
    doing and where. The **⋯**, or a tap on the title, holds the rest: the
    whole title, the agent, its model and branches, the view, **Work** (a dot on
    the ⋯ says when there is some), **Interrupt**, and the chat's actions.
    A number on the ‹ is how many other chats need you.
  - While the agent works and nothing is typed, the message box's button is ■
    and interrupts it; typing makes it ↑ again, to steer.
- **What an agent is doing** is a dot and a word, the same everywhere: a full
  blue dot that breathes, *working*; an open blue ring going round, *running*,
  when its turn is over but tasks it started still run (a build, a monitor, a
  subagent), so more is coming without you; a green dot, *ready* for your next
  message; an amber dot with a halo, *needs you*. While tasks run, the foot of
  the chat lists them, with a bar for each that says how far it is; a click
  opens one in the Work panel. While the agent works, it says the step it is on.
- **The list** filters as you type (`/` focuses it): by words in any order, of a
  chat's title, its agent, and the folder or sub-project it is in; Enter opens
  the first match, and the arrow keys walk the list. It folds folders
  (remembered; a folded one keeps the dot of what is running in it), shows the
  **Active** chats first and counts them by state. **N need you** at the top goes
  to the next chat that does; the browser tab's title has the same count.
  Alt+↓ and Alt+↑ go from one chat to the next. Active chats and
  a folder's chats are in the order you last used them, as in the terminal's
  list: started, resumed or sent a message, not what the agent is doing, so a
  row stays put as its agent works. A subagent's run is not a chat of the list;
  it opens from the Work panel of the chat that started it. Sub-projects without
  chats come last, folded behind one line when there are several. A folder shows
  this week's chats (a few at least) and folds the older ones behind **Show N
  older**; archived chats are hidden, with **Show N archived** at the foot of
  the list to see them, dimmed.
- **A chat's actions** — open, rename, archive or unarchive, copy path, resume,
  fork, stop its agent — open from a long press on its row (a phone), a
  right-click (a desk), or the **⋯** beside the open chat's title. The same
  actions the terminal's list has, through the same marks: a name or an
  archive made here shows there, and the other way round. Archiving stops the
  chat's agent when it is idle, as the terminal does, and is refused mid-turn.
- **The chat** renders markdown — headings, nested and numbered lists, task
  lists, tables, quotes, code blocks with a Copy button, links — folds a run of
  tool calls into one line that says what it was ("3 commands, 1 file edit ·
  1 failed"), shows a failed call's error, an edit's lines in colour, the
  agent's task list as a checklist under the call that set it,
  thinking folded, a working indicator while the agent works, and
  "↓ 3 new" when you have scrolled up. Older history loads as you reach the top.
  The ↑ and ↓ over the message box go from one of your messages to the one
  before or after. The address keeps the chat, so a reload comes back to it.
- **Going back to a chat** is immediate: the last eight stay in the page as you
  left them, read to the same place, and only what came since is added. The
  same goes for a connection lost and found again, as a phone's is each time it
  sleeps. The page's script and styles are kept by the browser too, which asks
  only whether they changed (an `ETag`).
- **A bad connection** does not lose what you send. A message leaves the box at
  once and stays under the chat until mico says its agent has it; if the
  connection drops first, it goes again when it is back, up to six times within
  ten minutes, several in the order you wrote them. The agent gets it once even
  when only the answer was lost: each message has an id, and the daemon knows
  the ones an agent has had (not across an update of the daemon). It waits, too,
  while the agent has a permission dialog up. After that it says why it was not
  sent and offers **Try again** and **Edit**. Unsent messages are kept in the
  browser's storage, so a phone that drops the page does not lose them; of
  pictures too large for that, only the text is.
  - The page tries again after half a second, then less and less often: every
    10 seconds at most, 30 in the background; and at once when you come back to
    it or the phone finds a network. It asks a quiet connection for an answer
    every half a minute or so, and gives a slow one more time.
  - In the background it does the same for as long as the browser lets it run. A
    **locked phone** soon stops it: an iPhone within seconds, Android within
    minutes. No page can go on from there; it catches up when you unlock.
- **What a transcript says is never markup.** The page builds nodes with
  `createElement` and `textContent`; a message containing `<img onerror>`,
  `<script>` or a `javascript:` link shows them as text, and only http, https
  and mailto links are followed. `tests/web_ui.py` drives a real (headless)
  Chrome against a daemon to check this, and the rendering; it skips where
  there is no Chrome.

It is a client of mico's state protocol (`src/api/client.h`): JSON over a
WebSocket, carrying chats and agents rather than terminal frames, so any program
can be another client. It is for this machine only, unless you say otherwise
(Tailscale or the local network, below):

- the daemon listens on 127.0.0.1, never on a network address;
- the WebSocket needs the token, kept in `$XDG_CONFIG_HOME/mico/web-token`,
  readable by you alone. It rides in the page address's fragment, which a
  browser never sends, and the page never sends it either: the daemon sends a
  nonce (`{"type":"challenge","nonce":…}`) and the page answers with an
  HMAC-SHA256 of `mico-auth <nonce>` keyed with the token
  (`{"type":"auth","proof":…}`), before anything else is read or sent. Another
  client may instead name the token as a WebSocket subprotocol,
  `mico-token.<hex>`: a header, never in an address a proxy would log (a token
  in the address is refused). `:web new-token` makes a new one, should an
  address have gone where it should not, and lets go every browser that came
  in with the old;
- a request naming any other host is refused, so a web page that points its own
  name at 127.0.0.1 gets nowhere, and so is a WebSocket opened from any other
  origin;
- a client can open only chats mico lists, and start only agents mico has an
  adapter for, in folders you track.
- at most 32 connections at once, and a request has ten seconds to arrive.

**From a phone, over Tailscale.** The daemon still listens on 127.0.0.1 only;
`tailscale serve` puts HTTPS in front of it, inside your tailnet. `:web tailscale`
(or `:web phone`) does the whole of it:

```
:web tailscale   # asks tailscale for this machine's name, turns the web view on,
                 # publishes it with `tailscale serve --bg 7311`, and shows the
                 # address as a QR code: scan it with the phone (Tailscale connected)
```

- The address is also on the clipboard; `c` in the card copies it again, any
  other key puts the card away.
- mico runs `tailscale serve` only when nothing else is served on this machine
  (`tailscale serve status`). Another configuration is never touched: mico says
  so and leaves it, and you forward to `http://localhost:7311` yourself. Never
  `funnel`: the web view stays inside the tailnet.
- What mico put up, `:web off` takes down again (`tailscale serve --https=443
  off`); what it did not put up, it never removes.
- If `tailscale serve` waits, Serve is probably not switched on for your tailnet:
  run `tailscale serve --bg 7311` once by hand to see the link. If it says it needs
  permission, run `sudo tailscale set --operator=$USER` once.
- The tailnet name is kept in `web-host`; the daemon then answers to that one
  host as well (any other is refused), accepts a WebSocket from that host's https
  page, and lets the page open its `wss://` socket. The token is still required,
  and still rides in the fragment. `:web host <name>` sets the name by hand
  (another reverse proxy, say), `:web host off` clears it. HTTPS also lets a
  phone install the page and copy from it.

**From any device on the same WiFi.** `:web lan` has the daemon listen on
every address, answer to this machine's own address on the network, and show
the address (`http://192.168.1.23:7311/#token=…`) as a QR code, also on the
clipboard. `:web lan off` takes it back to 127.0.0.1; `:web off` ends both.
The setting is kept, as `on 7311 lan` in `web`.

- It is plain http, so what the page shows (your chats, the code in them)
  crosses the WiFi as it is, readable by anyone who can listen on it, and
  someone on the network who can tamper with traffic could take a session
  over. The token itself never crosses it: the page answers the challenge,
  and a socket that names the token as a subprotocol from a network address
  is refused. A home network you trust, then; anywhere else, Tailscale.
- The daemon answers to its own addresses only (a page on another site that
  points its name here is refused, as on 127.0.0.1), and a WebSocket only from
  the page it served there.
- A firewall may need the port open (`sudo ufw allow 7311/tcp`).
- The address in the QR code is the first private IPv4 address of an
  interface that is up, passing over container bridges and VPNs. Should the
  network hand this machine another, `:web lan` again shows the new one.
- A page over plain http from another machine is not a secure context: it
  cannot copy to the clipboard or be installed. Tailscale's HTTPS can.

## Three data planes

An observer of agents it does not control has exactly three sources:

1. **PTY** — universal, works with any agent, but yields only a cell grid. You
   cannot semantically filter a rendered TUI (60% of Claude Code's output stream
   is escape sequences, and word gaps are `CSI n G` cursor jumps, not spaces).
2. **Transcript JSONL** — structured: roles, thinking, tool calls, results.
   Per-agent adapter, format drifts.
3. **Hooks** — `SessionStart`/`Stop` push events for working/blocked/idle.

M2 runs planes 1 and 2 together. Both are always live for a known agent; the
toggle only chooses which one is painted, so nothing is missed while you are
looking at the other. Plane 3 is not wired yet.

**Correlating a pane with its transcript** is the whole problem behind the
toggle. Claude and pi are exact: mico generates a uuid, spawns with
`--session-id <uuid>` (pi's file carries a timestamp prefix mico doesn't know
in advance, so it matches on the `_<uuid>.jsonl` suffix instead of the whole
name). Codex and omp offer no such flag. On Linux, new Codex runs match a rollout
opened by the agent's own process session, with matching `cwd` and fork origin
where applicable; this prevents simultaneous runs from swapping transcripts.
When Codex's local help advertises `--no-daemon`, mico adds it so its transcript
writer stays in that process session rather than the CLI's shared background
server. Older versions receive no unsupported flag. An explicit `--remote`
connection keeps its server choice; a server outside the local process session
has only the raw terminal view.
Antigravity CLI (`agy`) cannot be told the id to use, and makes a
conversation only at its first prompt. Its transcript is
`brain/<conversation id>/.system_generated/logs/transcript_full.jsonl` under
`~/.gemini/antigravity-cli`, and its folder comes from `history.jsonl`.
mico learns the id from a `SessionStart` hook (see **Agents** under Settings),
which agy runs at the first prompt of each conversation it makes, `/clear`'s
included; without the hook mico takes the newest new transcript whose folder
matches. `/resume` and `/fork` run no hook: mico follows them by the next
prompt typed, which `history.jsonl` records with its conversation, while no
other agy runs in the folder. It resumes with `--conversation <id>`. agy has
no fork from its command line, so Fork resumes the conversation in place; its
own `/fork` works inside it, but the new conversation's transcript starts at
the fork, so its chat shows only what came after. Each line of the transcript is one step, numbered. A rewind writes
nothing, but the prompt after it reuses the number of the step it went back
to: mico drops every line since the last one numbered below that.
Codex and omp resumes match the original session id, including existing files.
New omp runs still discover the newest matching session created after spawn. No
adapter, or correlation not yet resolved, degrades to raw-only.
Codex's `/clear` and `/new` can start another conversation inside the same
terminal process. mico follows its new main transcript and shows its first
prompt and reply, while keeping the previous conversation in stored history.
Claude's `/clear`, and `/resume` from inside a session, do the same. Claude
leaves no pointer to the new conversation in the old one, but it records the
session each running process is on, and mico follows that.

Content that Codex or omp emits in a format mico cannot translate appears as a
warning in chat, at every density. Click it to inspect a bounded preview of the
original content. The terminal context menu can copy the complete original
transcript record for a bug report; the web view can copy the preview.
Known internal metadata and deliberately hidden
records stay hidden.

## Performance

`mico-test --bench` measures the paths that matter against the largest transcript in
the folder it runs in, or in `$MICO_BENCH_FOLDER` (here a 205 MB codex rollout).
`mico-test --selftest` checks the hand-written JSON reader and the wrapper; with
`$MICO_BENCH_FOLDER` set it also checks scrollbar seeking on that folder's
largest transcript.

|                                   | start | now |
|-----------------------------------|------:|----:|
| `Store::scan` (list 202 sessions)  | 135 ms | **13 ms** |
| open a 205 MB transcript            |  39 ms | **0.3 ms** |
| first frame                        |  44 ms | **0.3 ms** |
| 60 idle frames, scrolled back 5000 rows | 1048 ms | **4.4 ms** |
| jump to scroll 5000                | 630 ms | **53 ms** |
| peak RSS                           | 214 MB | **92 MB** |

The order of the work was set by profiles, not intuition, and the guesses were
wrong more than once.

**Structure.** Layout is cached and invalidated only by what it depends on —
pane width, density, tool expansion — so scrolling extends it rather than
rebuilding it, and recolouring does not touch it at all. Indexing starts at the
tail of the file and walks back in slabs only when a reader scrolls past what it
has.

**Ownership.** `Event` is a 40-byte trivially-copyable POD; it was 152 bytes
holding four `std::string`s, so every event cost up to four allocations. All
text lives in one append-only arena, rows are `{offset, length}` spans into it,
wrapping computes break points instead of copying substrings, and indentation is
a draw-time x-offset instead of a prefix of spaces. A steady frame allocates
nothing.

**Terminal history.** The emulator reuses each screen row when it scrolls
off the top. In the raw terminal (`F2`), each agent keeps up to 10,000 rows
of scrollback or 6 MiB of cells, whichever fills first. Default blanks at
the end of a line cost nothing. Long, dense lines leave less room for old
output. The chat view still reads the full transcript. Live reload writes
the snapshot in chunks and frees it as soon as the new daemon has read it.

**Doing less.** Codex writes `type` before `payload`, so the 60% of a rollout
that is token counts and event mirrors is rejected after three members and its
payload — often 100 KB — is never read. Tool call ids are hashed at parse time
rather than stored as strings.

**Nothing depends on where a read was split.** The daemon, the client and the
emulator all receive whatever the last read produced. A multi-byte character or
an escape sequence that straddles a boundary has to decode the same as one that
does not, and a line the writer has not finished is not a line. These are tested
as properties — the same bytes fed in every chunk size must produce the same
events — because the failures are silent and only appear under load.

**Seeking by byte.** The scrollbar reports true position in the file, so
dragging it seeks by byte offset — which means extending the tail-first index
backwards until it reaches that far, then re-anchoring the window there. Asking
for a position and reading the thumb back agree to under half a percent. A seek
near the start also has to be able to fill the screen *forwards*: the opening
lines of a rollout are preamble that renders nothing, and a window that only
grows backwards has nothing to show.

**Read what the data says, not what it looks like.** Both listings are
two-tier: a prefix that answers almost every file, and a deeper read only for
the ones it did not. The sizes come from measuring the corpus — a claude
`ai-title` lands by 54 KB, and a codex `session_meta` reaches 21 KB because it
carries the whole system preamble, which is why two thirds of rollouts need
more than a token-sized first read.

**No quadratic paths.** Scrolling back laid an event out on the end of the row
deque and then `std::rotate`d it to the front, which touches every row already
there — once per event, so the cost grew with the square of the window. It is
moved instead. That alone was 40% of a long scroll back.

**Bounded memory.** Reading is what costs memory in a 200 MB transcript, not
keeping: most of a rollout is rejected without contributing a byte of retained
text, so reclamation is driven by bytes *scanned* rather than bytes kept. The
mapping is released back to the kernel every 24 MB scanned, and the parse window
re-anchors on the viewport once retained text passes its budget. Scrolling all
the way back through the largest transcript on this machine holds ~67 MB, flat,
instead of accumulating the file.

**Primitives.** The JSON reader jumps quote to quote with `memchr` instead of
walking bytes, unescaping copies whole runs between backslashes, glyph width has
an ASCII fast path, filling a pane writes cell runs directly instead of going
through the per-cell put path, and the terminal writer formats integers by hand
rather than through `snprintf`. Built with LTO and eager symbol binding: lazy
PLT resolution was ~10% of samples.

**Idle costs nothing.** The daemon renders only when something actually
changed — new agent output, input, a status transition, or the one-per-second
tick that keeps relative timestamps honest. An attached client watching an idle
agent measures 0.0% CPU on both processes, and an agent emitting 20 lines a
second costs about 1.2 KB/s on the wire.

**A short chat reads from the top.** A conversation shorter than the pane
starts at the first line and grows down; only once it fills the pane does it
scroll from the bottom like a terminal.

**Cells are written once.** Every cell used to be cleared up to three times
before any content reached it — the surface clear, the pane's chrome clear and
the pane's own clear. The chrome only paints its border ring now. Text draws
straight into the grid for single-width ASCII, which is nearly all of it, rather
than through a bounds-checked call per glyph.

**Frames are small.** A style change used to emit a full SGR reset plus both
truecolor channels — 34 bytes, and over half of every frame. Only the delta is
sent now, and a short hop between changed cells is walked rather than paid for
with a cursor address. A one-line scroll of the chat repaints the pane in
roughly 3 KB, under a byte per changed cell.

There are no third-party dependencies.

**Session names.** Codex keeps its own thread names in
`~/.codex/session_index.jsonl`, refined as a session goes on. mico reads that
one small file rather than scraping two hundred rollouts, so the chat list shows
"Analyze loss causes" instead of `01a07284-7640-…`. Claude's equivalent is the
`ai-title` record inside its transcript; omp writes its own `title`/
`title_change` records straight into the session. Where none of that exists
(plain pi), the first real user turn is used, and a bare id is the last resort.
Subagents write transcripts of their own beside the session that spawned them:
omp's `<session>/<AgentName>.jsonl`, Claude's
`<session>/subagents/agent-<id>.jsonl`, with an `agent-<id>.meta.json` naming
the `Agent` call, its description and the agent type. Each is a chat of its
own, opened from its session's chat rather than the chat list (see
[Subagents](#subagents)); a search or a picker names it
`↳ <name> · <the parent's title>`. Resuming an omp run resumes
it by its path, since omp looks ids up among top-level sessions only; Claude
cannot resume a subagent's run alone, so its chat is read-only.

## Design constraints that shaped the code

- **Transcripts reach 200 MB.** Nothing is parsed on open, and most of the file
  is never even indexed. See Performance above.
- **Schemas drift.** The same field is a string in one release and an array in
  the next. Every field read goes through `str_field()`/`join_content()`, so an
  unexpected type renders empty instead of aborting.
- **A spawned agent must not inherit its launcher's identity.** Running mico
  from inside a coding agent leaks `CLAUDECODE`, `CLAUDE_CODE_SESSION_ID` and
  friends into the child, which then runs as a nested sub-session and stops
  writing a transcript entirely — silently breaking the chat view. `Pty::spawn`
  scrubs those prefixes.
- **Never resize the pty when switching views.** Both agents render inline, so a
  resize makes them repaint and rewrites captured scrollback. The pty is pinned
  to the pane rect and only follows the pane, never the view.
- **Matching the agent's own rendering is an anti-goal.** If the chat looked
  identical to `claude`, the view would have added nothing. Density and the
  markdown renderer are the product.

## Source layout

Each directory under `src/` is one library, and each may use only the ones
above it in this list; `tools/check_layers.py` (the `layers` test) fails on an
`#include` that reaches the other way.

| | |
|---|---|
| `base/` | text, JSON, paths, logging: nothing mico-specific |
| `vt/` | the cell grid, the terminal emulator, key encoding |
| `math/` | equation and image layout and rasterizing |
| `model/` | mico's plain types: `Event`, `SessionRef`, `Launch`, changes, usage, commands |
| `adapters/` | the `Adapter` interface, and one directory per agent |
| `core/` | sessions, the store, the indexes: everything but drawing |
| `term/` | the host terminal: output, input, kitty and sixel |
| `views/`, `ui/` | the TUI |
| `net/` | daemon and client |

Everything mico knows about one agent is in its adapter (`adapters/adapter.h`):
how to start, resume and fork it, where its transcripts are and how to read
them, what its screen means, and how its menus take keys. Nothing outside
`adapters/` asks which agent it is dealing with, so supporting another agent is
a new `adapters/<agent>/` directory and one line in `adapters/registry.cpp`.
The existing ones split it the same way: `transcript.cpp` (chat events),
`session.cpp` (launch, discovery, liveness), `screen.cpp`, `list.cpp`,
`changes.cpp`, `tools.cpp`, `usage.cpp`, `commands.cpp`.

## What the agent is running

Under the chat is a strip of what the session reports about itself, read out of
the transcript rather than guessed:

```
 model opus-5 ▾ · effort medium ▾ · mode normal ▾ · permissions auto ▾
```

The fields are whatever that agent actually wrote, so they differ by agent —
claude reports a mode and a permission mode, codex reports an approval policy,
a sandbox, a personality and a summary setting, and a `/goal` once one is set
(with its status when it is not active), pi and omp report a model,
provider and thinking level, and omp a mode (plan, vibe, goal) and service
tier once one is set. Nothing is fabricated: a field absent from the
transcript is absent from the strip.

Each chip opens a picker sitting on top of the chip itself, with the cursor
on the value in effect and a check beside it. Typing narrows; a list longer
than eight rows starts with the filter row showing (`hai` + Enter sets
haiku). Right-click keeps the small popup at the pointer. Claude's model
chip lists the account's actual models — read from the same `initialize`
answer as the "/" commands, so it carries claude's own names, descriptions
and the exact `/model` values, with no screen-scraping — and the effort chip
lists the levels those models report (`low` through `max`) rather than a
hardcoded three. The other agents' models come from their own command
lines, asked once per folder in a throwaway process: `codex debug models`,
`pi --list-models`, `omp models --json`, each model with the levels it takes
where the agent says. For Codex, mico opens `/model`, looks up each row by
name and follows the reasoning submenu when needed. It can scroll to a
model below the first page. For Codex and Claude, mico checks the input
box before typing and waits for the exact command to appear before sending
Enter. A queued message waits until the picker closes. If a picker stalls,
press **F2** to finish or dismiss it in the agent's terminal.

The Codex permissions chip opens the agent's own `/permissions` picker.
The chat view returns when the agent is ready for input again. The chips
read `thread_settings_applied` records so permission, sandbox, model and
effort changes appear without sending another message.

pi takes `/model provider/id` and `/thinking <level>`; omp, which has no
command for the level alone, takes `/switch provider/id:level` for the
session. Both open a completion menu as the line is typed, so the chip sends
Enter twice: once to take the completion, once to send. The **mode** chip walks Claude's
permission ring — `default`, `accept edits`, `plan mode` — sending exactly the
number of Shift+Tab presses needed to reach the entry you pick, so plan mode
is one click away. Until a model list has come in, the model chip opens the
agent's own picker instead. Chips with no known command show their value and can be copied — "copy
value" stays in the picker whatever is typed. A
stored transcript is read-only: there is nothing running to command.

### What it runs in the background

Claude can leave work running beside its turn: a monitor streaming a
command's lines back to it, a command moved to the background. Its footer
says "2 monitors still running"; the chat view says so too. At the right of
the strip, `◉ 1 monitor · 1 command running ▾` lists them when clicked —
each with how long it has run, when a monitor times out, and its last event
— and choosing one goes to the call that started it. The chat's row in the
list adds `· 2 in background`.

It is read from what Claude writes while the session runs: a `Monitor` or
`Bash` call whose result names a task (`taskId`, `backgroundTaskId`), the
`<task-notification>` notices that carry a monitor's events and each task's
end, and `TaskStop`. A resumed chat is followed from where it was resumed —
what an earlier Claude process left running went with it — and nothing
shows once the agent has exited. `mico --background FILE` replays a
transcript's starts and ends.

Claude's subagents launched to run in the background are in the same list,
under **Agents**: from the `Agent` call whose result says `isAsync` (named by
its `agentId`) to the `<task-notification>` that ends it. A subagent run in
the foreground is not background work: its call is simply still running.

omp and codex leave work running too, and the same list follows it. omp's
come from its tool results: a `bash` call run with `async` and a `task`'s
subagents (each one a row, under **Agents**) start when their result says
`"async": {"state": "running"}`, hub services while `details.daemon` runs,
and vibe sessions between their `turn-started` and `turn-settled` records;
they end when the finished jobs are delivered, or a `wait` or `hub` snapshot
no longer lists them as running. Codex's: a code cell its `exec` tool yields
("Script running with cell ID 3"), until a `wait` on it completes, and a
command still running when its call returned (its output names a
`session_id` and no exit code) until its `CommandExecution` item completes —
what codex's own `/ps` lists.

agy's `run_command` can hand a command to a background task. The chat
status and **Work** (`F11`) keep showing it while it runs, including across
progress notices. The command keeps one row with its final output and exit
status. **Tools** measures its duration until completion.

Each task's progress shows too, read the way the activity row reads a
foreground command's: from the end of what it prints, its last line that is
a tqdm bar, a `[n/m]` or `[ NN%]` counter, or a bar with a count. Claude
writes a task's output to `<tmp>/claude-<uid>/<folder>/<session>/tasks/<task>.output`
— a background command's result names the file; a monitor's is found beside
it — and mico reads its last few kilobytes once a second; a monitor with no
file is read from its latest event. The chip and the chat's row add the
first task's percentage (`◉ 1 command running 45% ▾`), and the list gives
each a bar, its count and the time left — its own estimate, or worked out
from its pace since mico first saw it. The chat shows the same bars under
its last message while the tasks run.

omp keeps a command's output to itself, but a job can put a widget in omp's
dock, above its input box: a meter and a count
(`pages indexed  ██████░░░░  21/48`). When exactly one command is
running in the background and nothing else gives its progress, that meter is
read off omp's screen and shown as the command's.

## New sessions in a new folder

Claude Code asks "do you trust this folder?" the first time it runs anywhere.
Since a folder only gets into mico's list because you added it, mico writes the
trust flag into `~/.claude.json` when you add it — the same effect as clicking
"Yes, I trust this folder" — so the dialog never appears. (If `~/.claude.json`
has no project store yet, mico falls back to answering the dialog once.) Any
*later* prompt is yours to answer; use F2 to open the agent's terminal when
its prompt cannot be answered through a question card.

Codex asks too, in a git repository it has not seen ("Trust this folder?").
mico writes nothing into codex's config for it: it answers the dialog when a
session starts, one key at a time, Enter only once the cursor is on "Trust
and continue", and codex saves the decision itself. When a newer codex is out,
it opens "Update available" at startup with the cursor on "Update now";
mico picks "Skip" (this time only), so a message never lands there and runs
the install. Update codex yourself, the way you installed it.

What you send a chat that is still starting waits for the agent: mico types
nothing until the agent's input box is on screen and has stayed there, with
no dialog over it, for a second. That covers a message, a chip's change and
anything queued. Claude keeps text typed while it loads but loses the Enter,
so the text would sit in its box and the next message would be added to it.
An agent whose box mico can't recognise is sent to after ten seconds.

## While you are away

**Notifications.** When an agent finishes its turn, or stops on something
only you can answer (a permission prompt, a question), mico says so. A turn
counts as finished once the agent has stayed idle for a second and a half,
so one pausing between steps does not. Nobody is told while mico is the
window in front: the client turns on the terminal's focus reports, and a
terminal that has focus gets nothing. One that does not report focus is
told only about chats other than the one on screen. How it is said follows
the terminal, learnt from its XTVERSION answer at attach: kitty's OSC 99,
OSC 777 for Ghostty, WezTerm and foot, OSC 9 for iTerm2, the bell anywhere
else (and inside tmux). It is all escape sequences in the frame, so it
crosses ssh. With no client attached, a daemon on a machine with a desktop
runs `notify-send` instead. A chat that is not on screen also gets a line in
the status bar. Settings → Away → Notifications: off, bell or desktop.

**Resuming agents.** The daemon keeps `$XDG_STATE_HOME/mico/running` listing
the agents it runs — adapter, session id, folder — for chats that have a
transcript to resume. When a daemon starts, it resumes the agents its
predecessor listed, each in place, as the chat list's **resume** would. So a
reboot, a crash or `mico kill` costs the processes
but not the conversations. An agent that exited stays listed for ten
seconds, since at shutdown the agents are often killed a moment before their
daemon; one you closed goes at once. `:quit` (or `:kill`, or "Stop all
agents and quit") is the way to end them for good: it empties the list. A
`--local` mico lists nothing. Settings → Away → Resume agents turns it off.

**Updating without interrupting work.** `:update` downloads and checks the
latest release in the background, installs it, then reloads mico in place.
`:update --check` only checks. After installing a source build, `:reset`
reloads it. The daemon execs the installed binary with the same PID, inheriting
its listening socket, attached terminals and each agent's existing pty. Agents
and their children keep their PIDs and continue their current work; terminal
screens, unsent drafts and queued messages are carried into the new daemon.
The web view reconnects. These commands need the daemon, rather than `--local`.

The installed executable must accept the running daemon's handoff format.
An incompatible executable or a failed update leaves agents running and reports
the error in the status bar and `:log`. A daemon from before live reload support
needs one ordinary restart to enable it. `mico update` from a shell installs
only; `mico reset` performs the live reload and attaches that terminal.

## Logs

mico writes a line-per-event log to `$XDG_STATE_HOME/mico/mico.log`
(`~/.local/state/mico/mico.log`). It records daemon/client attach, every agent
spawn (argv, resolved binary, cwd, pid), transcript linking, and — when an
agent exits — its code and the last screen it drew. `:log` shows the path.
The file resets itself once it passes ~4 MB.

**Damaged transcripts.** Malformed JSON stops the affected field scan instead
of blocking the daemon. When a failed append joins a cut-off record to another
record, mico looks for the next opening header and recovers complete JSON
objects in file order. It also separates complete records whose newline was
lost. Chat views, search and background indexes read the recovered records at
their original byte positions; an unfinished final line waits for its newline.
Recovery is bounded and logged as `transcript recovery`, with the file and
position or counts. The agent's file is left unchanged. Bytes missing from a
damaged record cannot be reconstructed by this reader.

**When the daemon goes down**, the log says how, as far as anything can:

- **A crash** (SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, an uncaught
  exception) writes a `---- CRASH` entry: the signal, what the crashing
  thread was doing — pumping which session (agent, id, folder), drawing which
  tab and chat, indexing or searching which transcript, running git where —
  and a backtrace. `addr2line -Cfie build/mico +0x…` names a frame, for the
  same build. An installed mico is stripped of its debug info, which is nine
  tenths of the file: the build folder keeps it in `build/mico`, and each
  release has it as `mico-<tag>-linux-<arch>-debug.tar.gz`, whose
  `mico.debug` put beside the binary is what addr2line and gdb then read.
- **A kill** (SIGKILL, which is what the OOM killer and `systemd-oomd`
  send) leaves nothing: it cannot be caught. So the daemon keeps
  `$XDG_STATE_HOME/mico/daemon` (pid, start, a heartbeat each minute, boot ID
  and scope when available) and
  removes it when it stops as it should, logging why (`mico kill`, `:quit`,
  SIGTERM…). A daemon that finds the file left behind logs that its
  predecessor died, when it was last seen alive, and what the journal says of
  its end. It checks the boot and scope recorded in the file so it
  can report a `systemd-oomd` kill even when the journal omits the daemon PID.
- **Memory.** Once a second mico checks available RAM, swap and Linux
  [memory stalls](https://docs.kernel.org/accounting/psi.html). It samples
  each agent's process tree every five seconds, or every second under pressure.
  The log records the largest process as the tree passes 1, 2, 4, 8… GB.
  When RAM is low, every 30 seconds it lists trees holding at least 100 MB.
  See [Agent RAM](#agent-ram) for the controls.

**Scopes of their own.** Under memory pressure `systemd-oomd` kills a whole
cgroup. A daemon started from a terminal would share that terminal's — and
so would its agents and everything they run, so one agent's runaway build or
test took the daemon and every other agent with it. So where a systemd user
manager runs scopes, the client starts the daemon in one of its own
(`mico-daemon-<pid>.scope`), and the daemon starts each agent in another
(`mico-claude-<daemon pid>-<n>.scope`), through `systemd-run --user --scope`,
which moves itself into the scope and then becomes the command — the agent
keeps its pid, its terminal and its environment. This lets Linux stop an
agent's scope without taking down the terminal and daemon too. The daemon
logs `session KILLED (SIGKILL)` with the scope to look up
(`journalctl --user -u <scope>`), the status bar says which chat it was, and
it can be resumed. Whether scopes work is tried once, with a trial scope;
without them (no systemd, a container, Settings → Away → Own scopes off, or
`MICO_SCOPES=0`) everything runs as before. A daemon started in a scope that
does not come up within three seconds is started again without one.

On a fresh start the client requests
[`ManagedOOMPreference=avoid`](https://www.freedesktop.org/software/systemd/man/latest/systemd.resource-control.html#ManagedOOMPreference=)
for the daemon alone. Where the user manager supports it and ownership
permits, `systemd-oomd` prefers other eligible groups under memory pressure.
The kernel can still kill the daemon. Older managers keep ordinary scope
isolation. A live `:reset` keeps the existing scope and its preference.
Command and model discovery and side questions each run in a separate
scope under the same budget as agents, where available.

### Agent RAM

Under `:settings` → **Away** → **Agent RAM**, choose **45%**, **60%**
(default), **75%**, or **off**. A lower value makes Linux reclaim memory
from agent jobs sooner, which can slow large builds and increase swapping.
The [soft limit](https://www.kernel.org/doc/html/latest/admin-guide/cgroup-v2.html#memory)
can be exceeded. It neither reserves RAM for the desktop nor directly kills
jobs. It does not manage GPU memory.

With **Own scopes** on and systemd user memory control available, the
agent scopes and their children share one budget per daemon. The daemon
and your terminal stay outside it. Mico sets `MemoryHigh` on
`app-mico<daemon pid>.slice` at runtime. Check `:log` for the slice name
and limit or a setup failure. If setup fails, individual scopes still work.
The preference is stored in `~/.config/mico/agent-ram`.

Changing the percentage updates the slice for running jobs too. After an
upgrade via `:reset`, agents launched by an older version stay in their
original scopes until the next time they start.

Two independent hard limits in **Away** start **off**. **Agent RAM max**
sets `MemoryMax` to **80%**, **90%** or **95%** of physical RAM.
**Agent swap max** sets `MemorySwapMax` to **1**, **2** or **4 GiB**.
Each limit covers the combined agent slice, including jobs and probes.
Choosing a value in the confirmation picker applies it to running work
immediately. **Linux may kill a job in the slice if it runs out of memory.**
That job can belong to a different chat. See the
[systemd memory controls](https://www.freedesktop.org/software/systemd/man/latest/systemd.resource-control.html#MemoryMax=).
Esc cancels. Choose **off** in the picker to release that ceiling.
Changing **Agent RAM** or **RAM guard** leaves both hard limits alone.
Mico saves the choices in `agent-ram-max` and `agent-swap-max` in the
configuration directory. Check `:log` for failures on hosts without
the necessary memory controllers.

#### Inspecting a workload

Open `:memory` for a snapshot of available RAM, memory stalls, free swap, NVIDIA memory
when available, and agents sorted by total resident memory (RSS). Shared
pages may count more than once. Each row shows the largest process and
the tree's recent growth. A tree growing by at least 128 MB/s once it
holds 512 MB can trigger a status warning without interrupting typing.
The mico row shows process RSS and, for a dedicated daemon scope, its
current memory charge, file memory and swap. File memory includes cached
files and is part of the scope charge. These figures overlap. The
low-memory log records them even when no agent is running.

Select a row to **Throttle agent** (a soft limit of 4% of RAM, at least
256 MB), **Release throttle**, mute growth alerts for ten minutes, or
**Stop** the named process. Throttling needs a writable agent scope.
A manual throttle lasts until released, the agent exits or mico reloads.
Stopping requires confirmation and sends SIGTERM only if the same process
is still the largest in that agent's tree. This can lose unsaved work.
There is no automatic stop of a growing job.

#### RAM guard

The guard is on by default in `:settings` → **Away**. Either low RAM or
stalls can trigger each stage. The RAM thresholds scale down on machines
with less than 16 GiB. Low swap or a combination of stalls and low RAM
can trigger protections earlier.

| Stage | Available RAM | Full stalls | What mico does |
|---|---|---|---|
| Watch | Under 4 GiB | ≥ 5% | Drops cached graphics, reduces image budgets and background scrollback, uses one worker per transcript index and throttles fast-growing background agents. |
| Low | Under 2 GiB | ≥ 10% | Holds new launches, probes and side questions. Throttles background agents, with tighter limits for fast growth. |
| Critical | Under 1 GiB | ≥ 20% | Pauses indexing, transcript search and Git queries between jobs. Stops temporary command and model discovery processes so they can retry after recovery. Tightens background limits, trims raw history to 128 KiB per background agent and saves terminal drafts. |
| Emergency | Under 512 MiB | ≥ 35% | Switches terminal graphics to text and can throttle even a foreground agent if it is growing rapidly. |

Fast growth means at least 128 MiB/s for an agent tree holding at least
512 MiB. The guard remembers each burst for 15 seconds. Automatic limits
are soft and require **Agent RAM** and a writable scope.

Terminal and web connections share a budget for unsent output. It starts
at 128 MiB total and 64 MiB per client, halves at Watch and halves again at
Critical. These limits measure message bytes. When space runs out, mico
disconnects clients with the largest backlogs first. It also rejects
terminal sizes above 1,048,576 cells to bound frame buffer allocations.
Agents continue running. Reattach the terminal or reconnect the browser
to get a fresh view.

Mico takes the highest ten-second average of full memory stalls (PSI
`full avg10`) across the host, your systemd user service and the agent
slice. The log shows those readings in that order, with `-1` for unavailable
sources. With no PSI readings, the RAM and swap checks still work. Each
restriction lifts after 30 seconds in which both the RAM and stall readings
indicate a less severe stage.

At critical pressure with swap space and limited stalls, mico can ask
[Linux to reclaim](https://docs.kernel.org/admin-guide/cgroup-v2.html#memory)
about 64 MiB from one idle scope in the background. When memory recovers,
queued launches start one at a time, two seconds apart. A cold restart
also staggers restores after the first two agents. Agent RAM **off** disables automatic per-agent limits too. RAM guard
**off** keeps warnings and leaves the shared Agent RAM budget in place.
Trimming raw scrollback leaves saved conversations intact.

At Critical or Emergency, mico saves a private plain-text copy of
unsent terminal drafts and queued messages every two seconds when changed.
After a crash look for `recovery-<pid>.txt` under `$XDG_STATE_HOME/mico`
(default `~/.local/state/mico`). The copy is limited to about 1 MiB and
includes image paths. Review it before copying text back. Mico never
replays it and removes the current copy when pressure subsides.

On systems with an active NVIDIA GPU and `nvidia-smi`, mico samples free
VRAM in the background about every 30 seconds. Below both 512 MiB and
10% free it temporarily uses text in the terminal. This reduces mico's
graphics load. Other applications can still exhaust RAM or VRAM.

#### Other Away settings

- **Hibernate idle** is off by default. After 30 minutes at a recognized
  empty prompt, an offscreen Claude or Codex agent with a resumable
  transcript can receive SIGTERM. Opening the chat resumes it in the same
  pane with its draft. In-process state such as a tool's REPL may be lost.
  A visible chat, raw terminal input, pending work, questions, active
  helpers or unknown processes in the scope prevent hibernation. Mico
  skips sessions whose scope or idle state it cannot verify.
- **Small builds** defaults new agents to two jobs in Cargo, CMake and
  Make. Existing environment settings and explicit build flags take
  precedence. Turn this off to inherit the usual build defaults.

## Commands

A line under the chat takes mico's own commands, opened with `:` — or `F1`,
which works even over a raw pane, where every ordinary key belongs to the agent.
Keeping mico behind `:` is what lets `/model` still mean the agent's slash
command.

```
:help            open the palette — every command, clickable
:memory          inspect agent RAM and manage the largest processes
:go [name]       jump to any chat (Ctrl+K)
:new [command]   start an agent; no argument asks which
:folder          track another folder
:outline         the chat's outline (Ctrl+G)
:expand  :collapse   open or close every tool call in the chats on screen
:claude [dir]    :codex [dir]   :agy [dir]   :pi [dir]   :omp [dir]
:fork  :resume   act on the selected chat
:commit <hash>   the chat that made a commit
:blame <file>:<line>   the chat that last changed a line
:todo [text]     add a todo to the selected folder
:usage  :tools  :diff  :git  :notes  :sessions   switch tabs
:density m|n|f   :select   :redraw   :rescan   :close
:update [--check] install the latest release and reload; agents keep working
:reset           reload an installed build; agents keep working
:detach          leave; agents keep running
:quit            stop every agent and quit
```

How the view was left comes back after a restart: the density, the tab, the
folder, sub-project and chat selected, the folds in the Projects list, the
sidebar's "All" filters, the Diff
tab's span and grouping, the Git tab's view, and the last hundred command
lines. They are kept in
`~/.config/mico/view`, beside the split sizes in `~/.config/mico/layout`.

`:help` opens the same list as a palette, so a command can be run by clicking
it rather than remembering it; typing narrows it (`se` finds `search`,
`select`, `sessions`), and Enter runs the top match. Up and Down on the
command line walk the command history. Feedback
appears in the status bar and takes precedence over the standing counts —
otherwise a message loses a fight for space on a narrow terminal and vanishes.

The Projects and Chats column is on the left on every tab; the tabs switch
the rest of the screen — click one, or `[` / `]` to cycle, and the keys go to
what the tab shows. `Sessions` is the working view; `Usage` adds up what the
agents spent, `Search` searches chats, `Tools` shows where their time went,
`Diff` what they changed in files, `Git` the repository and who works where,
`Notes` the folder's todos, notes and agent guides.

On `Sessions` the **All folders** row at the top of Projects lists the chats
of every folder in Chats, newest first, each with its folder; opening one
selects its folder.

On `Usage`, `Search`, `Tools`, `Diff`, `Git` and `Notes` the column is the filter. Each list gains a
row at the top — **All folders** above the folders, **All chats** above the
chats — and what is lit is what the tab covers:

| lit | the tab covers |
|---|---|
| All folders | every tracked folder |
| a folder, All chats | that folder |
| a folder, a chat | that one chat (on `Notes`, its folder) |

Clicking a chat there only narrows the tab — nothing is opened or resumed for
a look at its usage; `Enter` on it opens it in `Sessions`. `↑` from the first
row reaches the "All" row and `↓` leaves it. Each tab names its scope in its
heading ("Usage  gamedev · Kin open source readiness"), and `Search` runs its
query again when the selection changes. A search asked with a query — a
chat's find bar's "all chats", or `:search <text>` — starts at All folders.
Account limits stay visible across filters. Codex reports them in its
transcripts. Claude sends its readings to the `mico --claude-status`
command that mico supplies when launching Claude. mico saves them in
`~/.local/state/mico/claude-limits` and passes the same input to your own
status line command if you have one. Settings → Agents → Usage limits
controls this for newly started Claude sessions.

Chrome yields on small screens: the tab strip goes below six rows, the
command line below four.

## Usage

**Usage** checks active and saved transcripts when you open the tab and
about every four seconds while it is visible. Press **r** or click
**Refresh** to discover new sessions started outside mico as well.
During a refresh, mico keeps the previous totals visible until the new
readings are ready.

```
 mico                                         Files checked just now  r Refresh
 codex  5 hours  █████████░░░░░░░░░░   47.5%  resets in 2h 4m   reported 20s ago
 codex  week     ██████░░░░░░░░░░░░░   32.0%  resets in 3d 4h   reported 20s ago

 817M in / 1.8M out  ·  98% cached  ·  35 sessions
```

**Files checked** tells you when mico last checked the local files.
**Reported** tells you when the agent supplied a particular limit. A
reading ten minutes or older is highlighted. After a reset, the row
disappears until the agent supplies a new reading. Refreshing makes no
requests to the provider.

The tables break down tokens by project and model. The cache percentage
is the share of prompt tokens read from cache. Claude's message counts
and recorded model prices provide its cost estimate. pi and omp report
per-message costs. Codex reports tokens and account limits. The cost
column appears only when the table includes priced usage.

## Settings

The Settings tab (`:settings`) chooses the theme, how each part of the chat
is drawn, and what agents are given. Every setting lists its ways side by
side, the one in force filled in. A change applies at once (every chat lays
itself out again) and is kept in `~/.config/mico/render`, one `name way` per
line; a file from when each part was `on` or `off` still reads as it meant.

- **Appearance:** the theme — `dark` (mico's own), `light`, `high contrast`,
  `warm`, `dracula`. Also `:theme <name>`. The terminal's own background follows it.
- **Rendering**, the plainest way first:

  | | |
  |---|---|
  | Pictures | off · small (12 rows) · medium (24) · large (48) |
  | Equations | source (the LaTeX as written) · unicode · typeset |
  | Charts | source (the JSON) · text (in characters) · pictures |
  | Diagrams | source · drawn |
  | Code colours | off · blocks (fenced code) · everywhere (also files a tool printed) |
  | JSON results | raw · laid out |
  | Notebooks | raw · cells |
  | Output colours | plain · kept |
  | Links | off · urls · urls and paths |
  | Progress | off · bar |

  Typeset equations and charts as pictures need a terminal that shows
  pictures; elsewhere they are drawn in text.
- **Agents:** the agent hints (the note on what mico draws, added to their
  system prompt) and the plot tool (mico's MCP server), off or on. These apply
  to agents started from then on. Antigravity CLI reads a
workspace folder's `.agents/`, so mico writes nothing in
`~/.gemini/antigravity-cli`: it keeps a folder of its own,
`$XDG_STATE_HOME/mico/agy/workspace-<hash>`, adds it to the session with
`--add-dir`, and puts the hints there as an always-on rule
(`.agents/rules/mico.md`), the MCP server in `.agents/mcp_config.json`, and
the `SessionStart` hook in `.agents/hooks.json`. agy loads a workspace's MCP
servers when the first prompt is sent, after that prompt's tools are fixed, so
the plot tool is there from the second prompt of each run on, and the first
call asks for permission ("always allow in this conversation" answers it for
the rest). mico also sets `AGY_CLI_OSC7501=on`, which makes agy report
whether it is working or waiting on you. pi and omp load extensions rather than MCP
  servers, so they get the tool as one: `$XDG_STATE_HOME/mico/mico-tools.js`,
  passed with `-e`, which asks `mico --mcp` for the tool and hands it each
  call, so the check is the same. omp calls an extension's tool through its
  `write` tool, at `xd://mico_plot`; either way the call is drawn as a chart.
- **Away** covers notifications, resuming agents, separate systemd scopes
  and the [memory controls](#agent-ram), including idle hibernation and build parallelism.

Pictures are their own axis, not part of density: shown, a screenshot or plot
appears at every density, even among the folded steps of a finished turn;
density decides how much of the conversation is shown, the settings how it
is drawn. `↑`/`↓` (or `j`/`k`) choose a setting, `←`/`→` (or `h`/`l`) or a
click choose a way, Space or Enter take the next.

## Diff

The `Diff` tab shows what the agents changed in files, and which chat changed
each: every file edited, created, rewritten or deleted in the span, newest
first, with its lines added and removed and the chat (or chats) that did it.
Below the list is the selected file's history, one change at a time, newest
first, each headed by its agent, chat and time:

```
 Diff  mico · last 7 days          t time range · g by chat · a all folders
 12 files changed +1,204 −311 · by 3 chats (Claude 2, Codex 1)
 ❯   +40    −12  src/core/edits.cpp        Claude · Diff tab               2m ago
     +3     −1   src/ui/app.cpp            2 chats · Claude, Codex        1h ago
 ─ src/core/edits.cpp · 3 changes ─ n/p change · enter open the chat there
  Claude · Diff tab · edited · 2m ago                                  +12 −3
   @@ -106 +106 @@
   106   }
   107 + int add_row() const { … }
```

`g` groups by chat instead: each chat, and every file it touched; `g` again
groups by commit (see **Git** below). `↑`/`↓`
choose a row; `PgUp`/`PgDn` (or the wheel over the diff) scroll it, `←`/`→`
scroll it sideways, `n`/`p` jump between changes. `Enter`, or a click on a
change's heading, opens the chat at the call that made it. `t` cycles today,
7 days, 30 days and all time; the sidebar picks the folder, sub-project or chat.

The diffs are the agents' own records, so nothing is compared or guessed:
Claude's `structuredPatch`, Codex's `FileChange` items (or, in older rollouts,
the `apply_patch` call once its result says it applied), pi's and omp's edit
results and their `write` calls. omp's `edit` argument is a script in its own
language (`[path#hash]` headers, `SWAP`/`INS.POST`/`DEL` commands), not a
diff, so its chat row is summarised by the files it names and its result shows
the numbered diff omp recorded for it. A change that failed is left out. Only the
counts are kept in memory — the index behind `Tools` gathers them in the same
pass — and a change's lines are read again from its transcript line when it
scrolls into view. The index's first pass runs as soon as the daemon starts,
in 25 ms slices between frames (about a second for a gigabyte of
transcripts), so both tabs open on numbers; later passes re-read only the
transcripts that grew.

What it cannot see is a change made through the shell (`sed -i`, a script
that writes a file): the transcript holds the command, not the diff. Once
such a change is committed, grouping by commit shows it, from git.

## Git

mico reads git, never writes it (a line of `.git/info/exclude` aside, when it
makes a `notes/` folder: see **Notes**): `status`, `show` and `blame`, each with
`--no-optional-locks` so a look never takes the index lock from an agent
that is committing, on a thread of their own so a slow repository never
holds up a frame (`src/core/git.h`).

**The sidebar** shows each tracked folder's branch on its second line —
`main ±3 ↑1 ↓2`: the branch (or the commit, when HEAD is detached), how many
files differ from it (staged, changed or untracked, each once), conflicts,
and commits ahead of and behind its upstream. A sub-project in a folder of
its own shows its own, since it may be another branch or another
repository. A folder in no repository that holds some shows how many, and
their states added up: `3 repos ±19 ↑1` (see [Several
repositories](#several-repositories)). One that holds none shows nothing. It is read
again when an agent there finishes a turn, when git's HEAD, its log or the
index change (a commit, a checkout, staging), and every half minute while it
is on screen.

**Commits by chat.** When an agent commits, git prints `[main 777c513] The
subject` in what the call printed, and the activity index keeps it: which
chat made which commit, and the call that did. Only a command that runs
`git commit`, `cherry-pick` or `revert` counts — one that only mentions them
(`grep 'git commit'`), or prints a log that quotes such a line, does not.
The output is read only for those commands, so indexing every transcript
costs no more than it did. The Diff tab's third grouping (`g` until it says
"by commit") lists them, newest first, each with its chat; below the one
selected is its diff as git has it, file by file, drawn like any other
change — so it holds what a shell command or a formatter changed too, which
the agents' own records cannot. `Enter` opens the chat at the commit. The
commit is looked for in the repository holding the folder the chat ran in,
then in every repository in that folder and in its tracked folder, so one an
agent made with `cd api && git commit` from the folder above is found. A
commit none of them has — amended, rebased away, made elsewhere — is still
listed, marked `not in git`.

**From a commit, or a line, to its chat.** `:commit <hash>` (full or
abbreviated) opens the chat that made the commit, at the call.
`:blame <file>:<line>` asks git which commit last changed that line of a
file in the selected folder, and opens the chat that made it — or says that
no chat mico knows did. Git is asked in the file's own folder, so
`:blame api/src/main.c:12` works from a folder above the repository.

### The Git tab

`:git`, or the tab after Diff: the selected folder's repository, or
repositories, and the agents in them, in views switched with `1`–`5` (or a
click on the strip). The heading names the folder, the focused repository
when there are several, and its focused work tree's branch, state and agents.

```
 Git  mico · release-0.1.2 ±18 ↑1  ⠋ 2 agents        1-4 views · ←→ fold · enter go
  1 Changes 18   2 Log   3 Branches 11   4 Trees 2
 ─────────────────────────────────────────────────────────────────────────────────
 ▾ Staged 1                                       │ src/ui/app.cpp
   ▾ src/ui 1                                     │ changed, not staged · last changed
       M app.h                    +2              │ by Claude · Git tab
 ▾ Changes 15                                     │ ┄┄┄ line 120 ┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄┄
   ▾ src 14                                       │ 120   if (key == "tab") {
     ▾ core 6                                     │ 121 − // By name; a number is…
         M git.cpp          +177 −6  Claude · Git │ 121 + // By name …
     ▾ ui 2
         M app.cpp          +143 −9  Claude · Git
 ▾ Untracked 2
     U tests/git_repos.py     new
```

- **1 Changes**: what the focused work tree has not committed, as an editor
  lists it: **Conflicts**, **Staged**, **Changes** (not staged) and
  **Untracked**, each a tree of folders, a folder that holds only one folder
  shown as one (`src/core`). Each file has git's letter (`M`, `A`, `D`, `R`,
  `U` untracked, `!` in conflict), the lines it adds and removes in that
  section, and the chat that last changed it since HEAD's commit, from the
  agents' own edit records. A file staged and changed again is in both, each
  with its own diff (`--cached`, or against the index). A file changed through
  the shell, or by you, names no chat. `Enter` opens that chat at the edit.
- **2 Log**: the focused branch's commits, two hundred deep, on git's own
  graph, with where branches and tags point, who made each and when. `◆`
  marks one a chat made, and names it; `Enter` opens it there. Opened from a
  branch, it is that branch's log; `Esc` goes back to HEAD.
- **3 Branches**: **Local** and **Remote** (folded until opened), each grouped
  by prefix (`feature/`, `fix/`). `●` is the branch the focused work tree has
  checked out, `○` one another work tree has (`in mico-refactor`); then how
  far it is from its upstream (`↑2 ↓3`, or `gone`), and the chat that last
  committed to it (from what the chats announced), else its last subject.
  `Enter` shows its log.
- **4 Trees**, from `git worktree list`: each work tree with its branch,
  `±N ↑a ↓b` and folder, `●` on the focused one, and under it every running
  agent at work in it, with the same marks as the chat list. Where an agent
  works is where it last did: the folder of its latest edit, or of its latest
  command that names one (`cd ../kin-wt/shipping && make`, `git -C ../web
  status`), reading aside — else the folder it runs in. An agent started in
  the main checkout and at work in another work tree is listed under that
  one, with where it runs: `runs in ./`. The deepest work tree wins, so one
  nested in the main checkout is its own. `Enter` on an agent opens its chat;
  on a work tree, focuses it and shows its Changes.
- **5 Repos**, when the folder has several (see below).

Folders, sections and branch groups fold: `Enter` or `←`/`→` on one, or a
click on its `▾`; `←` elsewhere goes up to the fold the row is in. What is
folded is kept while mico runs; the view shown, across restarts.

Beside the list (below it, on a narrow pane) is whatever is selected: a
file's diff, a commit's, what a section or folder holds (its files, their
lines, the chats that changed them), or what is known of a branch, work tree
or repository. `PgUp`/`PgDn` scroll it, `r` reads git again. With every
folder in the filter, the tab lists each folder's branch and state (or how
many repositories it holds) and how many agents work there; `Enter` narrows
to one.

#### Several repositories

A folder may hold more than one repository: a folder of checkouts side by
side, a repository with submodules, or one with another cloned inside it.
The strip then has **5 Repos**, the heading names the focused one
(`platform › api`), and the other views are its:

```
 ● api        main        ±5 ↑1        ⠋ 2     │ ~/w/platform/api
   └ vendor/lib  main ±1  submodule · changed  │ on main, tracking origin/main
   libs/shared  main      clean                │ 1 staged · 3 changed · 1 untracked
   web        feat/login  ±12          ⠋ 1     │ 2 agents at work in it
```

- **Which repositories**: the one holding the folder, if any; those inside
  it where its sub-projects, its chats, the running agents and the files they
  changed are; each one's submodules, and the repositories git lists as
  untracked folders in it; and, when the folder is in no repository itself,
  every one in it and one level further down (hidden folders and
  `node_modules` aside). A `.git` git finds no repository in is passed over.
  A work tree `git worktree add` made is listed with its repository, not as
  one of its own. Each is drawn under the one it is inside of, with its
  branch, state, and the mark and count of the agents at work in it.
- **Which is focused**: the one `Enter` chose (which shows its Changes), else
  the one holding the selected chat's folder, else the selected folder's own,
  else the first with something uncommitted.
- **Agents** belong to the repository where they work (see Trees above): one
  that runs in the folder above the checkouts and works in `api` is counted
  on `api`'s row and listed under its work tree, with `runs in ./`.
- **Changes**: a submodule, or a repository git lists as an untracked folder,
  is one row, marked `submodule` or `repository`; `Enter` on it focuses it.
  `g` lists every repository's changes instead of the focused one's, each
  under its name, and `g` again goes back.
- **Log**: `◆` marks the commits any chat that ran in the folder, above it,
  or in one of the repository's work trees announced, once git confirms the
  repository has them.

## Continuing a chat

Right-click a chat in the sidebar (or press `F6`) to **fork** it into a new
branch, or **resume** it in place. Right-click a live agent pane to fork
whatever it is doing right now into a separate session.

mico never rewrites a transcript to do this — it hands the session id back to
the agent that wrote it and lets the agent do the forking:

```
claude   --resume <id> --fork-session --session-id <new-uuid>
codex    fork <id>
pi       --fork <id> --session-id <new-uuid>
omp      --resume <id>   (no fork flag — mico resumes in place instead)
```

Claude and pi honour `--session-id` even when forking, so a branch is
correlated exactly from the moment it exists. Codex and omp have no such flag
(and omp has no fork flag at all, so mico resumes it in place and says so in
the status bar); their new session is discovered afterwards by cwd and
creation time — the same path a fresh session of that agent takes.

None of the four CLIs fork from anywhere but the **end** of a conversation.
None exposes a way to branch from a chosen message, so mico does not pretend
to: rewinding would mean writing a truncated transcript into the agent's own
store, which is exactly the line this project does not cross.

## The chat list

The sidebar's second pane is one list of every chat in the selected folder —
running sessions and stored transcripts together, no separate "agents" view.
Each chat is two lines tall, so it is easy to tap from a phone terminal: its
name, then its state, agent and when it last moved:

| glyph | state | |
|---|---|---|
| `!` | needs you | a question, a permission or a dialog is waiting on you |
| `●` | new reply | finished a turn you have not looked at yet (its title is bold) |
| `⠋` | working | the agent is working; the spinner turns |
| `○` | ready | live and idle, and you have seen its last reply |
| `·` | saved / stopped | nothing running; opens with automatic resume |
| `✗` (red) | killed | the process was killed outright (SIGKILL), nearly always for memory; opens with automatic resume |

A turn counts as finished once the agent has stayed idle for a moment, so the
gaps between its steps are not taken for a reply. A chat is read as soon as it
is on screen, whether or not its pane has the focus.

**The order is when you last used a chat**, newest first: started or resumed
it, or sent it a message (a saved chat: when its transcript last changed).
What an agent is doing does not move it — the dot says that — so a chat
stays put while its agent works. While the list is in use, focused, touched in
the last few seconds or with its menu open, nothing moves at all; a chat
started from it goes on top, and the rest catch up once you leave it.

**A single click or Enter opens a chat and resumes it automatically.** A running
chat takes focus without starting another process. An exited chat restarts in
place, keeping its unsent draft and avoiding duplicate rows. Arrow keys only
preview a row, so browsing the list does not launch agents. A saved preview also
has an **Open chat** button and accepts Enter. The `+ New chat` button,
pinned to the bottom of the pane, asks which agent to start, then which folder
to run it in. Right-click a
chat for what applies to it: open, rename, archive, move to a sub-project,
copy its path, resume, fork, stop. Right-click the empty part of the list for
**New chat…** (which asks which agent) and **Show archived** (`a`). The main pane
is whatever the list has selected — a live session's own view, or a read-only
browse of a stored transcript.

The Projects pane above it works the same way: each folder shows its name,
then its path, chat count and last activity, with `+ Add folder` pinned below.
On a narrow sidebar the path, then the agent, give way to keep the title.
The chat view adds speaker labels, a clear focus accent, and a framed composer
with send/newline hints. Live conversations keep their saved or custom titles.

**Selecting several.** `space` gathers the cursor row and steps down, `⇧↑`/`⇧↓`
extend a run, `ctrl-a` takes every row, `esc` lets go; gathered rows carry a `✓`
and a tint, and the pane title names the count. With more than one gathered, the
context menu switches to bulk actions (archive / unarchive the set). Ctrl-click
toggles a row, shift-click extends.

### Subagents

Subagents' runs (omp's `task`, Claude's `Agent`, agy's `invoke_subagent`) are
not in the chat list: each belongs to the chat of the session that started
it, and opens from there. An omp run resumed on its own is a running agent
like any other, and listed while it runs. agy keeps a subagent as a
conversation of its own; mico finds it from the step output agy saves for the
call (`.system_generated/steps/<n>/output.txt`, its `conversationId`) and
from the parent's `.system_generated/subagents/`, which gives its role.

In the session's chat, the call that started them stays in view at every
density but Minimal, even when the rest of the turn's steps fold away, with a
row for each subagent under it: its name and the agent it runs as (`↳
MarketReview  reviewer`), a spinner while it runs. A click on one opens its
chat. What passes between the agents is drawn as messages rather than as
tool output or as turns of yours: a session's message to a subagent (omp's
`<irc>` envelope, agy's message from another conversation), a subagent's
message back, and an omp subagent's result when it finishes (`✉ MarketReview
· completed · 4m49s`, then its report). A background command's news is one
line: omp's job finishing as its details say (`Background job bash-3
completed: make · 1m 05s`, failed only when the job did) and its watched output
matching a pattern, agy's task still running or finished with its exit code.
Each is shown whole up to eight lines, at every density but Minimal, which
keeps the conversation alone; a click opens a longer one. omp's
`write` to `agent://<name>` reads as `→ <name>: <message>`.

A subagent's chat has a **Parent chat** button where a saved chat has
**Open chat**; Enter goes there too, to the session's live pane if it runs.
An omp run can still be resumed on its own from the right-click menu.

**Rename and archive** are mico's own marks, kept beside the folder list in
`$XDG_CONFIG_HOME/mico` — they never rewrite an agent's transcript. A rename
overrides the title mico shows; an archive hides the row. `a` shows archived
chats (marked as such) so they can be brought back, and the cursor row's menu
offers both. A running chat cannot be hidden while its pane is open: archiving
it marks its transcript, which takes effect once the agent exits.


## Previewing linked files

Hover over a local-file link in the chat to read it in a floating preview.
Markdown files are rendered with headings, lists and code blocks; other text
files use syntax colouring where available. Move into the preview and use the
mouse wheel to scroll. Moving away or pressing Escape closes it. Clicking the
original link still opens the file in `$VISUAL` / `$EDITOR`.
Ctrl+click opens it with the system's default app instead. URLs open in the
default browser. The opener runs on the machine where your mico client runs.

Previews read up to 256 KiB of a regular text file. Binary files and files that
cannot be read show a short message instead.

## Copying text

Dragging with the left mouse button over any pane selects the text under it and
copies it to the clipboard the moment you let go. The copy goes through OSC 52,
so it reaches your local clipboard even across ssh, and the range stays
highlighted until the next click or keypress. What it copies is the text, not
the view: the bars beside turns and quotes, the scrollbar, frames and cursors
are left out, and so is the pane's margin, while anything indented further keeps
its indent. A plain click is untouched: it
still activates whatever it landed on — a row, a chip, a tool call — and a tool
call now opens on release rather than on press, so a drag that happens to start
on one selects text instead of also toggling it.

Mouse capture means the terminal's own selection is disabled, so `F8` gives it
back when you want it anyway (to copy across mico's scrollback, say): mico
releases the mouse and **stops repainting**, because a redraw mid-drag clears
the selection out from under you. Drag and copy as you normally would, then
`F8` to resume.

For a single message, right-click it and "Copy this message" — that goes through
OSC 52 too. The same menu ends with a dim line saying when the message was sent,
in your local time and how long ago. Raw panes offer "Copy visible screen". A picture, a chart or an
equation can be copied as itself: see *Zoom and copy* below.

## The chat view

Prose is rendered, not printed. Headings, bold, italics, strikethrough,
inline code, fenced code blocks, lists, blockquotes, rules, links and tables
all get their markers stripped and their own ink. Lists nest (by indent, with
`•`, `◦`, `▪` bullets; ordered lists keep their numbers) and wrap under their
item; task items become `☐`/`☑`, a done one struck through. GitHub callouts
(`> [!NOTE]`, `TIP`, `IMPORTANT`, `WARNING`, `CAUTION`) get a coloured bar and
title, and `<details><summary>…</summary>` shows its summary as a `▾` heading
with the contents open beneath it.
Tables become aligned columns with a ruled header, honouring `:---:`
alignment, right-aligning columns of numbers, and, when the pane is too narrow,
wrapping the widest cells onto more lines rather than cutting them:

```
 metric                   │ before │  after
──────────────────────────┼────────┼────────
 scan                     │ 135 ms │  13 ms
 open a 205 MB transcript │  39 ms │ 0.3 ms
```

**Diffs.** Edit-shaped tool calls (`Edit`, `Write`, codex `apply_patch`) and
diff output expand into a diff rather than a wall of arguments: removed and
added lines on red and green tints, coloured as the file's language (from its
name or the diff's header), with removed and added lines paired up so the
characters that actually changed stand out on a stronger tint.

**Claude plan approval.** When Claude asks to proceed, mico draws the
plan above the approval choices in chat. It uses the full Markdown from
Claude when available. Otherwise it shows the visible part of the plan,
including plans displayed beside the choices.

**Task lists.** mico draws a checklist under the call that set it. It reads
omp's `todo`, Claude's `TodoWrite`, Codex's `update_plan` and agy's
`update_steps` from the transcript. The symbols show each task's state.
`☐` to do, `◐` being done (bold), `☑` done and `☒` dropped (both dim and
struck through). A call that only moved tasks along shows the tasks it
moved; the first call, one that changed the list itself, or any call you
open shows the whole list, by phase when it has more than one
(`Build · 2/3`). The tool's own answer ("Remaining items…") is left out,
since the list says it; a failed call still shows its error. omp makes
several calls at once and answers them afterwards: the list still goes under
its own `todo` call, not under the last call of the batch. A list of more
than ten tasks ends in `… N more` until its call is opened.

While the agent works on a list — it is busy, or waiting on something it
left running — the list also stays under the chat, below the reply being
written, with a bar for how much of it is closed:

```
  ▶ index the docs █████▎       44% · 21/48 · 4m left
  Todo ████████▋     2/3
   ☑ Write the parser
   ☑ Wire it in
   ◐ Tag a release
```

Eight tasks at most, around the first one still open (`… 3 earlier`,
`… 5 more`), of the phase work is in (`· Build 1/2` after the count). Above
it, each background task that reports progress has a bar of its own, up to
three (see "What it runs in the background"). Both go when the turn ends
with nothing left running: a list left open then is where the agent stopped,
not what it is doing. A chat resumed, or one a reloaded daemon picked up,
starts from the list its transcript last set.

**Diagrams.** A ```` ```mermaid ```` block is drawn with box-drawing
characters, in any terminal, and copies as text: flowcharts (`graph` /
`flowchart`, top-down or left-right; `[ ]`, `( )`, `{ }` shapes; solid,
dotted `-.->` and thick `==>` edges; `|labels|` and `-- label -->`; `&`
groups; `subgraph` blocks as dashed, titled boxes round their members),
state diagrams (`[*]` start and end, `A --> B : event`, composite
`state X { … }` as boxes), sequence
diagrams (participants and aliases, `->>` / `-->>` messages, notes, `loop` /
`alt` / `opt` blocks, self-messages) and pies (as a bar chart).

Boxes and arrows take colours, by what they are for: `primary`, `secondary`,
`tertiary`, `success`, `warning`, `danger` and `muted`. Each theme draws them
in its own colours. They are given the way Mermaid styles things:

| | |
|---|---|
| a box | `A[Text]:::danger`, `class A,B success`, `style A stroke:warning` |
| an arrow | `linkStyle 0,2 stroke:danger` (arrows count from 0, in the order written), or `A e1@--> B` with `class e1 danger` |
| a subgraph | `class` or `style` with its id |
| a sequence | `box primary Name` … `end` round participants, `rect danger` … `end` round messages |

A `classDef` of your own works too, and a CSS colour (`fill:#f96`, `rgb(…)`,
`tomato`) becomes the nearest of these; a grey is no colour. An arrow's label
has its arrow's colour. Once one box has a colour, those without are drawn
muted, so that it stands out.

Mico orders the boxes and bends to reduce crossings. Where two lines still
cross, `╪` means they pass each other and `┼` means they join. Labelled
arrows arrive separately, and a loop back has its own connection. If a
diagram is too wide for the pane, mico tries the other orientation. A diagram
that fits neither way, or a kind mico cannot draw (gantt, class, ER…), shows
as code.

**Images.** In a terminal that shows images, pictures are drawn in the chat:
a screenshot a browser tool returns, an image file the agent read, one you
pasted, and a markdown `![alt](plot.png)` on a line of its own (relative to the
agent's folder, and watched, so a plot the agent saves again is redrawn).
Transcripts keep their images as base64; mico notes where each is and reads
it from the line only when it draws it. omp keeps them in files of its own
(`<agent dir>/blobs/<sha256>`, as WebP) and names the file in the transcript;
mico reads that file the same way. PNG, JPEG, GIF and BMP are decoded by
stb_image, and WebP by the system's libwebp when it has one (WebP is otherwise
a line saying there is one), in a throwaway child process, so a malformed image can only kill the
child, never the daemon the agents run under; they are scaled down (never up)
to fit the pane and 24 rows. Elsewhere an image is a line saying there is one.
In kitty a PNG is not decoded by mico at all: the terminal is sent it as it is
and fits it to its cells. Other formats are decoded and compressed on worker
threads, never in the frame: a picture shows as soon as it is ready, and those
a screen above and below the view are made ready before they scroll in.

**Zoom and copy.** A click on a picture, a chart or a display equation zooms
it where it is: laid out again as wide as the chat and as tall as the pane
(a picture may be enlarged past its own size; an equation is typeset up to
twice as large; a chart is drawn taller), and brought to the top of the view.
A second click puts it back, and the view where it was. A right-click offers
what it can be copied as: **Copy image** (a picture as the file it is, an
equation or a chart as a PNG), **Copy LaTeX**, **Copy chart spec**, **Copy
file path**. An image is put on the clipboard of the machine mico runs on,
through wl-copy or xclip, and is offered only where one of them is there: a
terminal reached over ssh takes text alone.

**Tool output.** Command output keeps its ANSI colours: the sixteen of a
terminal palette as the theme tunes them, 256-colour and 24-bit ones exactly,
backgrounds included, with bold, dim, italic, underline and strike-through. A
progress bar's carriage-return redraws settle to their last state. A file's
contents — a `Read` result, or `cat`/`head`/`sed -n` of one file — are
coloured as that file's language, with `cat -n`/Read line numbers set apart.

**Emoji.** An emoji takes the two columns terminals give it, and one made of
several code points — ⚠️ with its emoji selector, 👍🏽 with a skin tone, a flag
such as 🇮🇹, a joined 👩‍💻 — is kept whole in one cell, in the chat, the lists
and an agent's own screen alike. Widths follow Unicode's East Asian Width, the
table terminals' wcwidth uses; after a glyph a terminal may measure otherwise
(a sequence, or an emoji newer than its table) the cursor is placed again, so
a disagreement can only change how that glyph looks, never shift the row.

**JSON results.** A tool result that is one JSON object or array (an MCP
tool's answer, an API response) is laid out and coloured: collapsed, it is a
one-line outline of the top level, each member's contents counted
(`"labels": […2 items]`, long strings shortened); expanded, the whole of it,
indented, with short arrays of plain values kept on one line. Every object
and array opens with a `▾`: a click on that line closes it to `▸ {…4 keys}`
and a click opens it again, without collapsing the result. A big document
(over 80 lines) opens with what lies below its top two levels closed.

**Notebooks.** A Jupyter notebook the agent reads is shown as a notebook:
markdown cells as prose, code cells as code in the kernel's language, each
cell's outputs under it in an `out` block (tracebacks without their colour
codes), and its plots as pictures in place. That works from Claude's reading of
one (its `<cell id=…>` blocks and the images between them, read again from
the transcript line so each plot lands under its own cell) and from the
notebook's own JSON (`cat analysis.ipynb`). DataFrames become real tables:
from their HTML when the notebook has it, else from pandas' text, read back
into columns (a Series, a wrapped frame or a plain `print` stays text).

**Progress.** While a command runs, the activity row reads its progress off
the agent's screen — tqdm, ninja's `[123/456]`, make's `[ 37%]`, cargo's and
pip's bars, anything with a bar and a count or percentage, never a bare
percentage — and draws it as a bar with how far it is and the time left: the
command's own estimate when it gives one, otherwise worked out from how fast
it has been going since mico first saw it.

**Links.** URLs are links: a markdown `[label](url)` shows its label and
opens its target, and bare `https://…`, `www.…` and `<https://…>` are found
in prose, inline code, code blocks and tool output (trailing punctuation left
out, a Wikipedia URL's brackets kept). A click on one opens it — on the
machine the terminal is on: the daemon hands the URL to the client the click
came from, which runs `xdg-open` (or `open`), detached, with no shell. Only
http, https, file and mailto links open. File paths are links too, when the
file exists (relative to the agent's folder): `src/app.py`, `app.py:42`,
`app.py:42:7`, `app.py#L42`. A click opens `$VISUAL`/`$EDITOR` at that line in
a terminal pane, on the daemon's machine, where the file is; `vi` is used if
neither variable is set. The editor is shown immediately, without a chat
prompt box, and F2 leaves it in terminal view. The cells are also written as
OSC 8 hyperlinks, so the terminal itself knows them: it underlines a whole
wrapped link on hover, and its own modifier-click works in selection mode
(F8) and over ssh.

**Code.** A fenced block sits on its own surface, coloured by a small lexer
per language family — C/C++, Rust, Go, JS/TS, Java/Kotlin/C#/Swift, Python,
shell, Ruby, Lua, SQL, JSON, YAML, TOML/INI, HTML/XML, CSS, Dockerfile,
Makefile/CMake, diff — that finds comments (block comments and multi-line
strings carry across lines), strings, numbers, keywords, types, calls,
decorators and macros. The fence's language is shown at the right of the
first line. Tabs become four-column stops. A long line is wrapped at the
code's own width, at a space or after a comma or bracket when one is near,
and continues under its own indentation behind a `↪`; selecting it copies the
line back whole, without the marks or padding. Inline `code` is a chip of the
same surface.

**LaTeX.** In a terminal that can show images, mico typesets equations itself:
no TeX installation, no subprocess. `$$ … $$`, `\[ … \]` and bare
`\begin{align} … \end{align}` blocks are drawn as pictures, and so is inline
math that has structure — a fraction, radical, matrix, accent, stretched
delimiter, `\sum` with limits, `\mathbb`, or a script Unicode has no
characters for. Simple inline math (`$x^2 + \alpha$`) stays text: it matches
the font around it and copies as characters.

The renderer is a small version of TeX's own: a parser into atoms,
fractions, radicals, scripts, delimiters, arrays and accents; TeX's layout
rules (inter-atom spacing by class, the math axis, limits, delimiters that
grow with what they enclose, assembled from top, extender and bottom pieces
when they get tall); and glyphs pre-rendered from Latin Modern Math into a
600 KB atlas linked into the binary (`tools/gen_math_atlas.py` regenerates
it). Glyphs are resampled with a summed-area table, which is an exact box
filter at any scale, so the same atlas serves every cell size, script size
and stretched delimiter. Script sizes never drop below about 11 px, because a
legible subscript matters more than TeX's exact ratios.

An equation is sized to a whole number of cells and laid out as that many rows
of image cells, so scrolling, clipping at a pane edge, folding and frame
diffing treat it exactly like text. Inline math that is taller than a line
gets rows of its own above and below the line it sits on, with the text kept
on the equation's baseline. Selecting over an equation copies its LaTeX.

How the picture reaches the terminal depends on what the terminal says it can
do when mico starts:

- **kitty (0.28+) and Ghostty:** kitty's graphics protocol with Unicode
  placeholders. Each image is sent once, compressed, and from then on the
  cells themselves name it; the terminal moves it with the text. Above 64 MiB
  of pictures, mico frees the oldest offscreen images and sends them again if
  they return to view. Visible pictures can exceed that budget. An older
  kitty, which would draw placeholders as stray glyphs, is detected by its
  version and left on Unicode.
- **Inside tmux:** the same, wrapped for tmux's passthrough, when the terminal
  outside is kitty or Ghostty, `allow-passthrough` is on, and tmux keeps
  truecolour (`terminal-features` includes `RGB`): the placeholders' colour is
  the image's id.
- **Sixel terminals** (foot, WezTerm, Windows Terminal, `xterm -ti vt340`…):
  a sixel picture is painted pixels, not an image the terminal can move, so
  mico redraws it, cropped to what is visible, whenever its cells change, and
  blends it onto the cell background itself.

If any attached terminal can show neither, everyone gets the Unicode
rendering, because the layout is shared (so does a sixel terminal whose cells
are a different pixel size from the others'). `MICO_GRAPHICS=off` turns
images off; `=kitty` or `=sixel` forces one.

Everywhere else, rendering means turning the symbols into the Unicode that
already means the same thing. `$x^2$` and `\(x^2\)` render inline as `x²`;
display blocks render indented. Greek letters, relations, arrows, set
theory, `\frac`, `\sqrt`, and `^`/`_` scripts all convert; a command mico does
not recognise still shows its name rather than vanishing, and a script it
cannot represent in Unicode (most letters, as opposed to digits) falls back to
`^(...)` / `_(...)` instead of silently dropping it:

```
 The quadratic formula is x = (-b ± √(b² - 4ac))⁄2a.

 Euler's identity: e^(iπ) + 1 = 0.

   ∑ᵢ₌₁ⁿ xᵢ = α + β · γ
```

**Charts.** A ```` ```chart ```` block (a small JSON spec: line, scatter,
bar, hist, spark or heatmap; inline data or a CSV/JSONL file) and a call to mico's `plot` MCP tool
draw the same chart. In a terminal that shows images, the plot itself —
grid, axes, anti-aliased lines, dots or bars — is a picture, and everything
written on it is text in the terminal's own font: the title, the legend, tick
labels, axis names, a bar's value. Ticks are placed a whole number of cells
apart, so each label sits on its grid line; a bar takes only as many picture
cells as it is long, and its value follows it as text. `"font": "math"` draws
the whole chart as one picture instead, labels typeset like the equations.
Without images it is drawn in cells (braille by default). A histogram
(`"values"`, optional `"bins"`) bins its data itself; `spark` draws each
series as a one-line sparkline with its last value; a heatmap (`"z"` rows,
`"labels"`, `"ylabels"`) colours its cells on viridis.

A heatmap writes each value in its cell when they all fit, as text on the
cell's colour, so it copies as numbers and needs no images. When they do not
fit, or with `"show_values": false`, it is colours alone with the range under
them: a picture where there are images, coloured cells elsewhere. One with
more columns than the chat is wide shows the mean of a few in each cell.

`"log_x": true` and `"log_y": true` make an axis logarithmic, and leave out
what is zero or below. The x axis is marked in powers of ten, or of two when
every x is one (batch sizes, thread counts). A histogram with `"log_x"` has
bins that are equally wide on that axis.

`"x"` may be text instead of numbers, inline or as a column of a file: it names
the bars, or the points along a line (dates, versions), which are then evenly
spaced and labelled as often as there is room. Bars given numbers for `"x"`,
such as years, are named by them. A column that mixes the two names bars with
all of it; along a line its text is a gap. CSV cells in quotes may hold commas.
A heatmap reads a file as a table: a row for each of its rows, named by the
`"x"` column, and a column for each of `"y"`, or for every other column of
numbers.

Bars with values below zero grow left from the axis, which moves in to make
room, each with its value at its end. A line or scatter chart whose values
change sign has a line across it at zero. `"color"` on a series picks one of
the colours a diagram has (`"danger"`, or a CSS colour for the nearest); on
the chart itself it may be an array, one for each series, or for each bar when
there is one series: `"color": ["success", "danger"]`.

Several charts make a figure: `{"title": "…", "subplots": [chart, chart, …]}`
lays them side by side (`"columns": n` wraps them into a grid; a chat too
narrow for them stacks them). Each subplot is a chart of its own and may read
its own file. A chart read from a file is redrawn when the file changes, so it
follows a running job; its new frame replaces the old picture rather than
adding one.

Rows are runs of styled segments drawn from one flat pool, and a segment's
*ink* is separate from its row's *base* colour — so a bold run inside a user
turn still reads as the user, and changing the theme does not invalidate a
single laid-out row. Text with no markup at all takes a zero-copy path that
references the arena directly.

**User turns.** A turn you typed is drawn as a block: a gutter bar down its
left edge and a background tint across the full width of the pane, for its whole
height. Three cues rather than one, because a fast scroll defeats any of them
alone — and the tint runs the full width because a background that stops at the
end of the text reads as ragged highlighting rather than as a surface. Claude also records slash-commands,
their output, and injected reminders as *user* messages; on this machine that
was 8 of 28 apparent user rows. Command output and bare reminders are demoted to
machinery, a slash-command collapses to the one line it was (`/model`), and a
reminder injected into a real turn is stripped out of it.
omp keeps its own notices in `custom_message` records (or, lately, messages
with role `custom`) and marks the ones it displays: a background job finishing
and a message from another agent each become a one-line notice, a collab
guest's prompt is a user turn, and the reminders it hides stay hidden. Its
`compaction` records are a divider, as claude's and codex's are, and a turn
that ended on an error (`403 …`) shows it. The `changes.jsonl` omp keeps
beside a session's subagent runs is no run. agy's notes to the model are
sorted by who sent them: another conversation's is its message, a background
task's or the system's is one line, and a compaction (agy's `CHECKPOINT`) is a
divider.
When codex rolls back turns (backtracking to edit an earlier message), they
stay in its rollout but not in the conversation, and mico leaves them out the
same way: a one-line "Rolled back 2 turns" notice takes their place, and an
open chat drops them as soon as the rollback lands. Codex counts turns from
your own messages and messages from other agents, and so does mico.
Codex sometimes stops writing a record partway and writes the whole record
again on the next line. A line that opens a record and never closes it holds
nothing complete, so mico skips it rather than warning that it cannot display
it; a line that is not a record at all is still shown as malformed.

**Long messages.** A message is shown whole, however long: a prompt you
pasted a log into, a long answer, thinking (a short preview while its turn
runs, and the whole of it once its fold is opened; always at Full density),
another agent's message once opened. Only a tool's output is cut: three lines
until you open it, then the first two hundred rows, ending in `… N more lines`.

**Answers and the work before them.** What an agent writes between its tool
calls ("Let me check the tests first") and what it answers at the end look
alike in a transcript, but every agent records which is which: Claude marks
the final message `end_turn`, codex `final_answer`, pi and omp `stop`. mico
reads those turn ends. The text after a turn's last step is its **answer**,
drawn at full brightness with an accent bar down its left edge; the text
before it is **commentary**, drawn dim. Once a turn has ended, its steps and
commentary fold into one line above the answer:

```
▌ why is the build slow

  ▸ 18 steps · 2 edits · 1 failed · 4 comments · Thinking

▎ It spends most of its time linking: …
```

While a turn is running its thinking is shown as a short italic preview;
when the answer lands it folds into the line above with the rest of the work,
and opening that line shows it whole. A click on that line (or right-click →
Show these steps) opens it in place; a search match or a jump into a folded
turn opens it too. A turn still running is never folded, and nothing in it is
an answer yet, since only its end says which text was the answer. A cancelled
turn has no answer and keeps its steps. Questions, charts and notices stay out
of the fold: they were said to you. Full density shows every step and the
whole of its thinking.

Claude's text also stays visible at every density. Claude can write a full
proposal or ask questions, then call a tool to save memory before ending with
a short acknowledgement. The earlier reply remains visible when those tool
calls fold.

Steps loaded while folded keep no text, only what the fold line counts; opening
a fold reads them again. Scrolling back past a long autonomous turn then costs
a few bytes per step instead of filling the window with text that is never
drawn.

**Chat is the default view for supported agents.** When Codex or Claude
needs a trust or update decision, mico temporarily shows the terminal,
even in an existing chat. Queued messages wait until the dialog closes.
F2 switches between chat and terminal and remembers your preference.
An agent that exits before creating a transcript shows its terminal
output. Editors and commands without a chat adapter stay in terminal view.

**The terminal view draws the agent's cursor**, highlighted like the prompt
box's caret, on the pane that has focus. It follows the agent's own
cursor-shown state and hides when that pane loses focus or the command exits,
and when scrolling back takes its row out of view.

**The prompt box** is a real single-field text editor, not an append-only
line: Left/Right/Home/End move the cursor by codepoint (never splitting a
multi-byte character), and Up/Down move within the box once it holds more
than one line.

**`↑` on an empty box recalls what you sent**, newest first; `↑` again steps
older, `↓` steps back and past the newest empties the box. The history is
read out of the transcript, so it survives a daemon restart, covers turns
typed into the agent's own terminal, and is per chat. Editing a recalled
message turns it into an ordinary draft: the arrows go back to moving in it,
and sending or `Esc` ends the browsing. A queued message still comes back
first (see below), and a chat with nothing said yet keeps `↑` scrolling the
transcript; otherwise scrolling is PgUp/PgDn, the wheel, and `Alt+↑`/`Alt+↓`
between your messages.
Shift with any of those extends a selection; typing or Backspace/Delete over
one replaces or removes it, and a bare arrow afterwards collapses it to
whichever edge it points at rather than also taking its usual step. **Ctrl+J**
inserts a real newline — Enter still sends — which grows the box up to six
lines, scrolling vertically to keep the cursor's line on screen and
soft-wrapping a line longer than the pane onto the next row rather than
scrolling it sideways. This logic lives in
`PromptEditor` (`views/prompt_editor.h`), split out from the pane itself
specifically so the cursor and selection arithmetic can be unit-tested
without a live pty.

The caret highlights the character at the cursor in a contrasting color,
keeping the character visible and preserving its width. At the end of a line
it uses a thin bar. Moving the cursor never shifts or hides the text.

While the box holds text, the classical Ctrl editing keys apply: `Ctrl+A`/`E`
line ends, `Ctrl+B`/`F` and `Ctrl+←`/`→` (or `Alt+B`/`F`) by character and by
word, `Ctrl+W` (and `Ctrl+Backspace` where the terminal distinguishes it)
plus `Alt+D`/`Ctrl+Delete` delete a word, and
`Ctrl+U`/`Ctrl+K` kill to the line start/end. An **empty** box is left alone:
every Ctrl combination still reaches the agent, so an interrupt is never
swallowed while there is nothing to edit — except `Ctrl+K`, which on an empty
box opens the chat switcher.

**What the agent is doing.** One reserved line above the message controls has a turning
braille spinner and the current action: the pending tool's name and argument
("Edit src/foo.cpp", "Bash cargo test"), or "Thinking…" between calls. Claude's
visible working footer determines whether it is active: idle redraws and
completion notices cannot start the spinner, and quiet work does not stop it.
The tool name comes from pending calls in the transcript. The same pending call turns its `▸` bullet into the
spinner and tints its row, which is what makes an executing tool block
unmistakable in the denser views. The spinner only advances while some live
agent is busy (about eight frames a second, a few bytes each), so an idle
daemon still renders nothing. Question forms and answer delivery suppress the
thinking indicator. Codex is working while its "Working (… esc to interrupt)"
line shows above its input box, or while its transcript has a turn open
(`task_started` without `task_complete` or `turn_aborted`), which covers the
moments that line is off screen; typing into it or its startup redraws are
not work. It needs you when a dialog (a command to approve, the folder trust
question) has taken its input box's place, not when its reply happens to ask
something. omp and agy say it themselves: each reports working, blocked on
you or idle with an OSC 7501 sequence (omp by default, agy with
`AGY_CLI_OSC7501=on`, which mico sets), and mico goes by that report while
there is one. Without it, omp needs you only when a list with its `❯` cursor
shows near the bottom: the `❯` that heads its finished tool calls, or a reply
that happens to ask "(y/n)", is not one. Other agents currently use recent
terminal output to estimate activity.

The right side of the activity row shows elapsed time for the current thinking
phase or tool call (`8s`, `1m 05s`, `1h 02m 03s`). A new tool call resets it,
including repeated calls with identical commands. Switching views preserves
the timer; idle clears it along with the rest of the row.

**The activity row stays reserved when idle.** The latest useful terminal hint
shares this row instead of changing the transcript's height. The input box,
the status line, everything at or above a completed-message bullet, and any
indented row — a wrapped continuation or nested tool detail the transcript will
capture — are all dropped. When in doubt it shows nothing; the pane title and
the chip bar already say the agent is working.

**The pty is spawned at the size it will be drawn at.** `LiveSession::start`
only prepares the launch; the fork happens on the pane's first render, when the
real geometry is known. Spawning at a provisional 80×24 and resizing a frame
later made the agent paint its banner twice and leave torn cells behind.

**Live terminal output.** Messages not yet written to the transcript remain
available through F2. Chat keeps a stable viewport and uses its single activity
row for hints while waiting for the completed records.

Only the work is spliced in, never the agent's own furniture: an agent parks a
bordered input box and a status line at the bottom of its screen, and pasting
those under the chat stacks a second prompt and a second status line on top of
mico's own. See "The live strip is a two-line hint" above: every furniture row is dropped
individually rather than by cutting at the first border, an inline-rendering
agent can briefly hold two copies of its box mid-repaint, and indented
continuations of a completed message are the subtle leak. pi and omp render a
chat of their own into the terminal, so their views are transcript-only: no
tail is spliced at all, because any row of their screen is their rendering of
a turn mico renders itself — the streaming reply, the thinking, the tool
output. Claude and Codex keep the strip. The reply being written is read off
every agent's screen all the same, as markdown, until the transcript has it:
for pi and omp, the plain text one column in above their input box (pi's two
rules) or status bar (omp's), under the user's message or a tool's box, each
in a background of its own. The grey italic of thinking is read there too, as
a short preview while the model thinks, until the transcript holds it. omp's
dock sits in the same place and is drawn the same way — its `TODO` tree, the
jobs it left running, a job's widget, progress of its own — so the blocks at the
bottom that are the dock's are left out, and nothing at all is read while a
call of the turn waits on its result: pi and omp write a message into the
transcript whole, calls included, so nothing is being written then. Claude draws a
thinking block that has text in it as a reply line over the tool it leads to;
that text is in the transcript as thinking, which holds it just as a reply
does, so it is not drawn a second time under the chat. Codex's dim
`Worked for 6s • 12:17 PM` under a finished reply is its footer, not part of
the reply. pi and omp write their transcript file only once the first reply
is complete; until then the chat shows the messages you sent, as your turns,
with the reply being written under them, and the transcript takes over as soon
as it exists. A transcript is watched (inotify) as well as read on each frame:
a block the agent writes wakes mico at once, not at its next tick (120 ms
while the agent works, a second when it is idle). Antigravity's reply is not
read off its screen yet: its chat shows a reply when the transcript step lands. `Esc` in the chat prompt still
reaches the agent, because interrupting has to keep working when the agent's
own "esc to interrupt" hint is not the thing on screen. This is why both planes are always running even though only one
is painted.

## Model questions

When an agent asks the user a multiple-choice question — Claude's
`AskUserQuestion`, Codex's `request_user_input` and `request_user_input_async`,
omp/pi's `ask` — the chat renders it as a card rather than a bare tool row: a
header chip, the question, and each option with its description. Nothing is
guessed from the screen; the card is parsed from the tool call in the
transcript. A stored transcript shows the card with the recorded answer beneath
it.

omp 18 asks with one HTML form instead (`{"html": "<form>…</form>"}`). mico
reads it the way omp does. Each radio group, checkbox group or `<select>` is
a question, and what it asks is the field's label, else the text just before
the field, else its fieldset's legend. Options omp shows disabled are left
out, and checkboxes start ticked the way the form has them. An answer fills
in omp's own form dialog: the cursor goes to each choice, Space ticks or
unticks checkboxes, `←`/`→` change a `<select>`, and Enter on Submit sends
the form. A form with something to type (a text box, a textarea), or more
than eight fields, is shown as a card but answered in omp's terminal (`F2`).

Claude (2.1.x) does **not** write a pending `AskUserQuestion` call to its
transcript: the call stays in memory while its dialog is up and is written
together with the answer, so without help the chat shows nothing and the agent
simply looks stopped. Claude does flush the transcript before running a hook,
since hooks are handed `transcript_path`. So every `claude` mico launches gets

```
--settings '{"hooks":{"PreToolUse":[{"matcher":"AskUserQuestion","hooks":[{"type":"command","command":"true"}]}]}}'
```

— a do-nothing hook on that one tool. It lands the call in the transcript
before the dialog opens, and the card appears the moment the question exists.
Flag settings merge with your own and are never written anywhere. A launch
that already passes `--settings` is left alone (Claude reads only one), and
then its questions only appear once answered; answer them with F2.

A **live** card is answerable without leaving chat, however many questions it
has. While the prompt box is empty it owns the navigation keys. `←`/`→` (or
`tab`) move between the questions and the trailing `Submit` step, `↑`/`↓` move
the option cursor on the current question, `Enter` selects the current option
and advances — answer the first, land on the second — and `Space` toggles a
multi-select. Enter advances a multi-select without changing its selections.
`1`-`9` pick an option directly, and a left-click picks an option
or switches question. A single-question single-select card commits on `Enter`;
everything else goes through `Submit`. Submission focuses any unanswered
single-select question instead of silently sending its default option.

mico answers by driving the agent's own menu. For Claude, it toggles the chosen
options, navigates to the separate Next/Submit button for multi-select, and
confirms the review screen when present. Each key waits for the previous
terminal update to settle; delivery continues if you switch chats. Selected
answers remain visible until the tool result arrives. If delivery stalls, F2
opens the terminal and cancels any remaining automatic keys so you can finish
there. A draft is kept until the pending question finishes. The transcript is
never edited by mico.

The transcript is also polled when a raw pane is waiting for input. Question
cards keep the conversation in chat; F2 opens the terminal for other dialogs.

### Work panel and side questions

Open **Work** in the web chat header, press `F11` in a terminal chat, or
click its background-work chip. **Agents** shows subagent conversations,
**Terminals** shows commands, progress and output, and **Btw** holds side
questions. Each tab says how many items it has. The main chat keeps its draft
and position. On narrow screens the panel fills the chat area; beside the chat
it takes two fifths of the width. Only the selected item's output is followed.

Each item is one row: ● running, ✓ done, ✗ failed or ! needs you, then what it
is, then its progress or kind on the right (or under it, when both do not fit).
A command is named by the description its agent gave it when there is one,
otherwise by the command without a leading `cd <dir> &&`. Its detail starts
with the whole command line and whether it is running, finished or failed,
then a bounded tail of its recorded output; it is not an interactive shell.
A subagent's detail is its conversation, its steps folded into one line
above its report. Claude's subagents hand their report back through a tool; mico shows
that report as the subagent's answer.

In the terminal panel, `Tab` changes tabs, `↑`/`↓` select work, `PgUp`/`PgDn`
scroll its detail, `s` shows a command's call in the chat, and `Esc` or `F11`
closes the panel. Clicking the main chat returns typing to its draft.

**Btw** is one side thread per chat. Type a question and press `Enter` (in the
web panel, use its **Ask** box); `/btw <question>` typed in a terminal chat's
own prompt goes to the same thread. The agent answers from a throwaway copy
of the conversation as it is now, while the chat carries on:

- Claude runs `claude -p --resume <id> --fork-session --no-session-persistence`
  with only its Read, Grep and Glob tools; Codex runs
  `codex exec fork <id> --ephemeral` in a read-only sandbox. Both use low
  effort and no MCP servers, so the answer comes in seconds.
- Nothing reaches the chat or its transcript, no new chat appears, and no
  file is edited.
- Each question carries the thread's earlier questions and answers, so
  follow-ups read as one conversation. Questions asked while one is being
  answered wait their turn.
- The thread is kept in `$XDG_STATE_HOME/mico/btw/`, so it is still there
  after closing the panel, switching chats or restarting mico. `Ctrl+N` in
  the panel (**New thread** in the web panel) starts a new one; so does the
  chat's own `/clear`, which gives it a new session.

Agents without such a mode (pi) answer in a separate fork of the chat, which
is reused for follow-ups and can be opened as a full conversation. Agents that
can do neither do not offer the box.

### Optional questions (Codex)

Codex's `request_user_input_async` asks without stopping: the call returns
`{"accepted":true}` at once and the agent keeps working. Its reply is not a
tool result but an ordinary user message quoting the question —
`> question` then a blank line then the answer — whenever the user gets to it.
mico shows it as a card marked **optional**, hides the receipt, and leaves the
agent's status as Working (`Working · question for you` in the pane header).

- The newest open optional card takes `↑`/`↓`/`Enter` and clicks while the
  prompt box is empty — but never typed characters: `1`-`9` and `Space` go to
  the prompt box, so a message starting "1." stays a message. A blocking
  question always takes precedence.
- Picking an option sends that quoted message, byte for byte what Codex's own
  UI writes, so the agent reads it the same way.
- **Answer in your own words** (always offered, and the only choice when the
  question has no options) opens `> question` plus a blank line in the prompt
  box. Nothing is sent until you press Enter.
- A card stays open across turns. It closes when a message quoting it arrives
  (the answer is drawn on the card) or when you send anything else, which
  marks it *not answered — the conversation moved on*.

## Pickers

Every list of choices — right-click menus, the `:help` palette, the chip
menus, Claude's permission panel — is one component, `Picker`
(`ui/picker.h`). A new one is a list of items and what to do with the answer;
the keys, the mouse, filtering, scrolling and drawing come with it, so they
behave the same everywhere.

A right-click menu is about what was clicked: a message, a chat, a folder.
It lists only what applies there (Resume only on a stopped chat, Stop only on a
running one), with the key that does the same at its right edge. What is about
the whole view — the density, detaching, quitting, expanding every tool call —
is a command or a setting, not a menu item. Off a row, the menu is the list's
own: a new chat, archived chats, a new folder.

| | |
|---|---|
| `↑ ↓`, `ctrl-p/n`, `tab`/`shift-tab` | move; one step wraps round, a page does not |
| `pgup pgdn home end` | by page, to either end |
| `enter` · click | pick (single) or confirm the marked set (multi) |
| `space` · `tab` while filtering · click | mark an item in a multi-select; `⇧↑`/`⇧↓` mark as they go, `ctrl-a` marks all or none |
| `1`-`9` | pick (or mark) the nth item, when the picker numbers them |
| typing · paste | narrow the list, where filtering is on |
| `esc` | clear the query, then close |
| wheel · hover | scroll without moving the cursor · move the cursor |

An item has a label, a dim detail (after the label, aligned in a column, or
wrapped under it), a right-aligned hint, a lead glyph, a group heading,
disabled and separator states, and a checked flag. Two frames: **Popup**, a
bordered box with its title in the border and the key hint along the bottom,
and **Panel**, a borderless strip on the footer surface with a title, a
subtitle, a note and a hint row.

Filtering is fuzzy and ranked: the query as a run at a word start ranks
first, then its characters in order where each continues a run or starts a
word (`tc` finds "tool calls"), then a run inside a word ("fetch"). Letters
scattered through the middle of a word do not match at all. A query with
spaces that does not match as a whole is taken a word at a time, each word
matching the label or the detail, in any order. Matched characters are underlined, and a detail counts only when it
contains the query as a run, since a subsequence scattered over a sentence of
help text matches nearly anything. A list refreshed every frame (a dialog
read off the agent's screen) keeps its cursor where it was.

### Going places

**`Ctrl+K`** (or `F12`, or `:go`) opens a switcher over every chat in every
tracked folder: running agents first — the ones that need you at the top,
with the same marks as the sidebar — then every saved chat, newest first. Each
row says its folder and agent, so `mico codex` finds the Codex chats in mico.
`Enter` opens the chat exactly as a click in the sidebar does: a running one
is focused, a saved one resumes. It needs no trip through the Projects pane,
and it works from a raw pane (`F12`), where every other key goes to the agent.

**`F7`** (or `:new`) starts an agent in two steps. First *what*: the four
agents, then commands you ran this way before (kept in
`$XDG_CONFIG_HOME/mico/commands`), and whatever you are typing as a command of
its own; `Tab` puts an entry in the query so arguments can be added. Then
*where*: the tracked folders, the selected one first, or type `~/` or `/` to
browse anywhere, `Tab` going into a folder. `Backspace` on an empty query goes
back to the first step with the command still there.

**`Ctrl+G`** (or `:outline`, or the chat's right-click menu) opens the chat's
outline: every message you wrote (`›`), every file the agent edited (`✎`,
in-place `sed -i` included), every tool call that failed (`✗`, named after
the call), every question it asked (`?`) and every compaction (`◆`), newest
first, the cursor on where the view is now. Type to narrow — `arrow.cpp`
finds the edits to that file — and `Enter` scrolls the chat there, loading
older history as needed. `Alt+↑`/`Alt+↓` still step one message at a time.

The outline is read from the transcript file, not from the part of it laid
out on screen, and kept: opening it again reads only what the agent wrote
since. The first read is bounded — about 0.7 s, which covers a 490 MB Codex
rollout whole and most of a 527 MB Claude transcript — and when it stops short
the last row, *Read older history…*, reads the rest.

The switcher and the new-agent and folder pickers belong to mico rather than to a pane, so an agent starting or
exiting underneath — which rebuilds the layout — does not close them.

### "/" and "@" in the prompt box

Typing `/` at the start of a message opens the agent's command menu above
the box; `@` anywhere opens its files. The box stays the query field — keep
typing to narrow, `↑`/`↓` move, `Tab` completes, `Esc` closes the menu for
that word. `Enter` on a command completes it and runs it, as the agents' own
menus do, unless it needs an argument (`/compact <instructions>` waits for
you). `Enter` on a file puts `@path` in the message; on a folder it puts
`@folder/` and the menu goes on inside it.

- **Claude's commands come from claude.** Its commands, skills, plugins and
  your own `.claude/commands` change with every release and install, so mico
  does not keep a list: it asks. `claude -p` answers the SDK's `initialize`
  request with the list its own menu draws from, without a conversation, a
  transcript, or a model call. mico asks once per folder in a throwaway
  process (again after five minutes, if the menu is used), shows the
  interactive-only commands (`/resume`, `/rewind`, `/theme` …) from a short
  table, and merges the two. Like any claude run, the probe runs your
  SessionStart hooks and leaves an empty `~/.claude/session-env/<id>` folder.
- **Codex, pi and omp** list their built-in commands from tables taken from
  their current releases; pi and omp add prompt templates (`/name`) and skills
  (`/skill:name`) from `~/.pi/agent`, `~/.omp/agent` and the project's
  `.pi`/`.omp`.
- **Files** are what `git ls-files` lists (tracked plus untracked, not
  ignored) in a work tree, and otherwise a breadth-first walk that skips
  hidden and dependency folders, capped at 60,000 entries. A match in the
  file's name ranks above one spread over its folders; a query with a `/` in
  it matches the whole path. The listing is refreshed when an `@` word starts
  and it is more than five seconds old, so a file the agent just wrote can be
  named.

Menus match names only, not descriptions, and a character has to continue
the run before it or start a word: `/co` finds `/compact` and `/remote-control`,
not `/doctor`.

Question cards are not on it yet: they are laid out inside the chat's own
rows, with notes and a Submit step, and remain their own code.

## Notes

A folder can keep todos, notes and guides for its agents beside its chats.
They are plain markdown files in the folder itself, so they are there without
mico too: any editor writes them and any agent reads them.

| file | what it is |
|---|---|
| `notes/TODO.md` | what is left to do: `- [ ]` lines, under `##` headings if you like |
| `notes/*.md` | notes, a file each (folders inside `notes/` too) |
| `AGENTS.md` | the guide agents read by themselves, with `CLAUDE.md` and the markdown files either names |

The **Notes** tab (`:notes`) lists them for the selected folder, with the file
the selected row is from beside the list (below it, on a narrow pane):

```
 Notes  shop · 4 to do          space tick · enter open · c chat · n todo · …
 ───────────────────────────────────────────────────────────────────────────
 Todo                                        │ notes/TODO.md
  Now                                        │
▌ ☐ Checkout fails when the basket is empty  │ Todo
    ☑ Write a failing test                   │ Now
  Later                                      │   ☐ Checkout fails when the
  ☐ Dark mode                                │     basket is empty
                                             │     ☑ Write a failing test
 Notes                                       │ Later
  pricing.md                        2d ago   │   ☐ Dark mode
                                             │
 Guides for agents                           │
  AGENTS.md                         5d ago   │
                                             │
 shop › web 1                                │
  ☐ Wire the search box                      │
```

| key | |
|---|---|
| `Space` · click on the box | tick a todo, or untick it |
| `Enter` · second click | open the file in `$VISUAL`/`$EDITOR`, a todo at its line; the tab is back when the editor exits |
| `c` | start a chat from a todo |
| `n` | add a todo, to the section the selection is in |
| `w` | write a new note: its name, then the editor |
| `h` | hide what is done, or show it |
| `a` | all folders, or this one |
| `PgUp` · `PgDn` | scroll the file |

`:todo <text>` adds a todo to the selected folder from any tab, after the last
one of the list's first section. A folder also lists what is open in its
sub-projects; with every folder in the filter, the tab lists what is open in
each, and `Enter` on a folder's name goes to it.

**From a todo to a chat.** `c` on a todo asks which agent, and starts it in the
todo's folder or sub-project. The todo waits in the message box, with whatever
is indented under it, for you to add to and send: nothing goes to the agent
before that. mico keeps no link between the two; tick the todo when it is done.

**From a chat to a note.** Right-click a message → **Save to a note…** adds it
to the end of one of the folder's notes, or of a new one if you type a name.
It goes in as the markdown the agent wrote, under a line saying which chat it
is from and the day.

**From a phone.** The [web view](#web-view) lists the todos too, to tick and
to add to. The notes and guides are the terminal's alone for now.

**Shared with agents.** The files are read again as they are shown, so what an
agent writes is on screen within a second. mico reads a file again before each
change and rewrites only the line it is about; if that line is no longer the
one you were looking at, it changes nothing and says so. To let agents know,
choose **point agents to these notes in AGENTS.md**: the tab shows the line,
and `Enter` adds it (making the file when there is none). mico tells them in
no other way.

**Git.** When mico makes the `notes/` folder in a repository, it lists it in
`.git/info/exclude`: the notes stay out of commits, on this machine only, with
nothing to commit for it. To track them, delete that line. A `notes/` folder
that is already there is left as git has it. Every linked work tree shows and
changes the main one's notes, so there is one list, not one per branch. The
`@` menu names the notes although git ignores them, by their whole path from a
linked work tree.

## Layout

```
src/term/    surface.h   Cell / Surface / Painter (clipped, translated)
             term.h      raw mode, key + SGR mouse decoding, diffing renderer
             text.h      UTF-8, display width, wrapping
src/term/    vt.h        terminal emulator: bytes -> cell grid + scrollback
             keys.h      re-encodes decoded input back out to a child pty
src/core/    fs.h        the little filesystem walking both agents need
             json.h      scanning JSON reader: no tree, no allocation
             pty.h       forkpty spawn, non-blocking io, env scrubbing
             session.h   a running agent: pty + emulator + transcript link
             jsonl.h     mmap + newline index, lazy line views
             event.h     40-byte POD Event + the arena that owns all text
             adapter.h   per-agent line -> 0..N Events
             claude.cpp  codex.cpp  pi.cpp  store.cpp (project/session discovery)
             commands.h  what "/" offers per agent; claude's asked of claude
             files.h     what "@" can name in a folder
             notes.h     a folder's TODO.md, notes and agent guides
src/ui/      pane.h      the Pane interface: render / key / mouse / menu
             layout.h    split tree; places panes and hit-tests them
             picker.h    every list of choices: menus, palette, panels
             app.h       theme, density, focus, context-menu overlay, loop
src/views/   project_list  chat_list
             chat_render   the chat renderer, shared by both consumers below
             chat_view     browses stored transcripts
             session_pane  a live agent: raw view, chat view, prompt box
             markdown.cpp  latex.cpp  chips.cpp  prompt_editor.h
             code.cpp      syntax colouring for fenced code
src/math/    tex.h       math parser: atoms, fractions, scripts, arrays…
             layout.h    TeX's box rules, simplified: spacing, axis, limits
             atlas.h     pre-rendered Latin Modern Math glyphs (atlas.bin.z)
             math.h      equation -> cell-sized image, cached per config
             kitty.h     sends images to a terminal once, frees them
             sixel.h     redraws images as sixel pictures when they move
             deflate.h   zlib streams for image data and --math PNGs
             raster.h    coverage masks: glyphs, rules, strokes, text
             picture.h   images from files and transcripts: decode, fit
src/third_party/ stb_image.h (public domain / MIT), image decoding
             completion    the "/" and "@" menus over the prompt box
```

`Surface`/`Cell` are deliberately the types a terminal emulator needs, so M2's
PTY plane reuses them rather than replacing them.

**Draggable splits.** `Node::place()` emits the seam between adjacent children
as a `Divider` alongside the pane rectangles, so hit-testing and layout stay in
one place. A drag moves the boundary by reweighting only the two neighbouring
fractions, leaving every other child untouched. Dividers are collected
deepest-first, so a nested seam wins a hit test against the outer one it sits
inside. Mouse mode 1002 reports motion only while a button is held — enough to
drag, but there is no hover state, so each seam draws a permanent handle as the
affordance. Resizing a pane holding an agent resizes its pty through the normal
pane-geometry path, with no special case. The fractions are written to
`$XDG_CONFIG_HOME/mico/layout` when a drag ends and re-applied whenever the tree
is rebuilt or mico restarts, so switching chats or folders — or quitting — does
not snap the columns back.

## Next

Done through M3. What is left is hardening rather than new structure: a bounded
parse window, an accurate scrollback scrollbar, the codex correlation race,
and named daemons.

### Known gaps

- Sessions die with the *daemon*: `mico kill`, a reboot, or a daemon crash takes
  the agents' processes with it. The next daemon resumes their conversations
  (see **While you are away**), but a turn that was running is not carried on,
  and a plain command or a chat with no transcript yet is not brought back.
- Only one daemon per user (`default.sock`); named sessions are not implemented.
- Forking branches from the end of a conversation only; see above.
- Markdown covers what agents actually emit; nested lists are not special-cased
  and fall through as plain text.
- New Codex correlation requires Linux `/proc` access to identify the rollout
  opened by the agent process. New OMP sessions still use cwd/time discovery;
  resumes use the known session id.
