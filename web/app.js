// mico's web view: a client of the state protocol (src/api/client.h).
// Everything from a transcript goes into the page as text, never as markup:
// nodes are built with createElement and textContent, and a link is followed
// only if it is http, https or mailto.
"use strict";

const $ = (id) => document.getElementById(id);
const el = (tag, cls, text) => {
  const e = document.createElement(tag);
  if (cls) e.className = cls;
  if (text !== undefined) e.textContent = text;
  return e;
};

// Kept in the browser, for conveniences only: it may be empty or refuse.
const store = {
  get(key, fallback) {
    try {
      const v = localStorage.getItem("mico." + key);
      return v === null ? fallback : JSON.parse(v);
    } catch (_) { return fallback; }
  },
  set(key, value) { try { localStorage.setItem("mico." + key, JSON.stringify(value)); } catch (_) { /* private mode */ } },
};

const params = new URLSearchParams(location.hash.slice(1));
const token = params.get("token") || "";
// #token=…&chat=<transcript path> opens that chat: a chat can be bookmarked.
const startChat = params.get("chat");

const narrow = matchMedia("(max-width: 859px)");
const coarse = matchMedia("(pointer: coarse)");

const st = {
  ws: null,
  adapters: [],
  folders: [],
  agents: [],
  chat: null,        // {path, key, title, start}: a stored chat, or a running agent
  state: {},         // the open chat's chat_state
  waiting: new Set(),  // tool ids of questions still waiting for an answer
  optional: new Set(), // tool ids of questions answered with a message instead
  openKey: null,     // an agent just started here, to open once it is listed
  calls: new Map(),  // tool id -> its element, so a result lands under its call
  running: new Set(),  // the calls still without a result, in the order made
  views: new Map(),  // chats lately on screen, as they were left: path -> what openChat puts back
  rid: 0,
  pending: new Map(),  // rid -> what to do with the result
  backoff: 500,
  patience: 10000,      // ms given to an attempt to connect: more on a slow link
  began: 0,             // when the last attempt did
  heard: 0,             // when the daemon last said anything
  run: "",              // the daemon process the agents' keys are from
  listed: false,        // the agents listed on this connection
  filter: "",
  collapsed: new Set(store.get("collapsed", [])),
  showAll: new Set(),   // folders listed in full
  showArchived: false,  // archived chats listed too, dimmed
  newFor: null,         // the folder whose "start an agent" row is open
  project: null,        // on a phone, the folder whose own screen is up
  drafts: new Map(),    // chat id -> an unsent message
  attached: [],         // images going with the message being written: {url, data, busy}
  attachedFor: new Map(), // chat id -> those of a chat not on screen
  atBottom: true,
  lastTop: 0,
  scrollQueued: false,  // here, not beside its use: a phone opened on a chat scrolls while this file is still being run
  unread: 0,
  loadingOlder: false,
  view: store.get("view", "normal"),  // minimal | normal | full
  pics: new Map(),      // image asked for -> {msg, figs}: what waits on it, until it arrives
  diagrams: new Map(),  // "cols\nsource" -> {rows} or {error}: a diagram drawn
  diagramWait: new Map(), // "cols\nsource" -> {msg, boxes}: asked, not yet drawn
  diagramIds: new Map(),  // the id an ask went with -> its "cols\nsource"
  math: new Map(),      // an equation (mathKey) -> its picture, or {error}
  mathWait: new Map(),  // an equation -> the nodes that wait for it
  mathAsks: new Map(),  // the id an ask went with -> {msg, keys}
  work: { open: false, tab: "agent", selected: "", items: [], output: "", supports_btw: false },
};

// What an agent is shown to be, in the terminal list's words. "running" is the
// page's own: the protocol calls it idle, with work left in the background.
const STATUS = { waiting: "needs you", working: "working", running: "running", idle: "ready", exited: "stopped" };
const STATUS_HINT = {
  waiting: "Waiting for your answer",
  working: "Working on its turn",
  running: "Its turn is over, but tasks it started are still running",
  idle: "Ready for your next message",
  exited: "Stopped; resume it to go on",
};

function backgroundTasks(a) { return a && a.status !== "exited" ? a.background || [] : []; }

// An agent whose turn is over while a task it started still runs is not
// ready: more is coming without you. Every dot and word goes through here.
function stateOf(a) { return a.status === "idle" && backgroundTasks(a).length ? "running" : a.status; }

// The state that matters most among several agents, for a dot that stands for them all.
function stateOfAll(agents) {
  return ["waiting", "working", "running", "idle"].find((s) => agents.some((a) => stateOf(a) === s)) || "";
}

// "2 in background 45%": the first task that gives its progress, as in the terminal.
function taskNote(a) {
  const tasks = backgroundTasks(a);
  if (!tasks.length) return "";
  const at = tasks.find((t) => t.percent !== undefined);
  return `${tasks.length} in background${at ? ` ${at.percent}%` : ""}`;
}

// ------------------------------------------------------------------ connection

const CONNECTION_TIMEOUT = 10000;  // for the listing to come, at the least (st.patience)
const LONGEST_TIMEOUT = 40000;
const QUIET = 25000;  // after this long without a word from the daemon, it is asked for one
// The page's name to the daemon: a socket this page lost is let go when the
// next one opens, rather than kept beside it.
const pageId = randomId();
let connectionTimer = 0;
let retryTimer = 0;
let connected = false;
let needsLink = !/^[0-9a-f]{64}$/.test(token);

function connect() {
  clearTimeout(retryTimer);
  if (st.ws) return;
  if (needsLink) {
    setConn(false, "Open the full link from :web in mico.");
    return;
  }
  // Over https (tailscale serve) the socket is wss, from the same host.
  const scheme = location.protocol === "https:" ? "wss" : "ws";
  // The token is never sent, not even in a header: the daemon sends a nonce,
  // and the page answers with an HMAC of it keyed with the token. Over plain
  // http from the local network, whoever listens on the WiFi learns nothing
  // they could connect with.
  const ws = new WebSocket(`${scheme}://${location.host}/ws`, ["mico"]);
  st.ws = ws;
  st.began = st.heard = Date.now();
  expectWord(ws, st.patience);
  ws.onmessage = (e) => {
    if (st.ws !== ws) return;
    st.heard = Date.now();
    // Slow, but it is coming.
    if (connectionTimer) expectWord(ws, connected ? replyTimeout() : st.patience);
    const m = JSON.parse(e.data);
    if (m.type === "challenge") {
      ws.send(JSON.stringify({ type: "auth", proof: hmacSha256(token, "mico-auth " + m.nonce), client: pageId }));
      return;
    }
    if (m.type === "pong" && connected) {
      clearTimeout(connectionTimer);
      connectionTimer = 0;
      return;
    }
    receive(m);
    if (m.type === "folders" && !connected) opened();
  };
  ws.onclose = (e) => disconnected(ws, e.code);
}

// Gives the connection up unless something comes within `ms`. A message still
// going out holds the reply back: a picture on a slow link takes a while.
function expectWord(ws, ms) {
  clearTimeout(connectionTimer);
  const unsent = ws.bufferedAmount;
  connectionTimer = setTimeout(() => {
    if (ws.bufferedAmount < unsent) return expectWord(ws, ms);
    if (!connected) st.patience = Math.min(st.patience * 2, LONGEST_TIMEOUT);
    disconnected(ws);
  }, ms);
}

// For an answer on a connection that was up.
function replyTimeout() { return st.patience * 0.4; }

function disconnected(ws, code) {
  if (st.ws !== ws) return;
  st.ws = null;
  st.listed = false;
  clearTimeout(connectionTimer);
  connectionTimer = 0;
  if (st.pending.size) toast("The connection dropped before mico answered: check that it went through.", true);
  st.pending.clear();
  todos.asked.clear();
  todos.ticking.clear();
  if (ws.readyState < WebSocket.CLOSING) ws.close();
  if (code === 1008) {
    needsLink = true;
    setConn(false, "This link was rejected. Open a current link from :web in mico.");
    return;
  }
  setConn(false, "Disconnected from mico. Reconnecting…");
  outboxLost(code);
  retryTimer = setTimeout(connect, st.backoff);
  // A page nobody looks at tries on, less often.
  st.backoff = Math.min(st.backoff * 2, document.hidden ? 30000 : 10000);
}

// A socket can look open long after the network under it went. It is asked
// for a word when it has been quiet, on screen or not: a page in the
// background stays up to date for as long as the browser lets it run.
function checkConnection() {
  if (needsLink || !connected || connectionTimer || Date.now() - st.heard < QUIET) return;
  if (send({ type: "ping" })) expectWord(st.ws, st.patience);
}

// Back on screen, awake, or on another network: what was under way before may
// never end, and there is no waiting for the next try.
function comeBack() {
  if (needsLink) return;
  st.backoff = 500;
  if (st.ws && !connected && Date.now() - st.heard > replyTimeout()) disconnected(st.ws);
  if (!st.ws) return connect();
  if (!connectionTimer && send({ type: "ping" })) expectWord(st.ws, replyTimeout());
}

function opened() {
  clearTimeout(connectionTimer);
  connectionTimer = 0;
  st.backoff = 500;
  // A link this slow to open is as slow the next time.
  st.patience = Math.min(Math.max(2 * (Date.now() - st.began), CONNECTION_TIMEOUT), LONGEST_TIMEOUT);
  setConn(true);
  followTodos();
  if (st.chat && st.chat.path) {
    send({ type: "open", path: st.chat.path });
    if (st.work.open) requestWork();
  }
  else if (startChat && !st.chat) openChat(startChat, "");
  // Diagrams asked for while the connection was down, or lost with it.
  for (const w of st.diagramWait.values()) send(w.msg);
  for (const a of st.mathAsks.values()) send(a.msg);
  flushOutbox();
}

// Not crypto.randomUUID, which plain http from another machine does not get.
function randomId() {
  return Array.from(crypto.getRandomValues(new Uint8Array(16)), (x) => x.toString(16).padStart(2, "0")).join("");
}

// SHA-256 and HMAC (RFC 2104) over the bytes of strings, as hex. Here rather
// than crypto.subtle, which a page over plain http from another machine does
// not get.
function sha256(bytes) {
  const K = [
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2];
  const h = [0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19];
  const n = Math.ceil((bytes.length + 9) / 64) * 64;
  const m = new Uint8Array(n);
  m.set(bytes);
  m[bytes.length] = 0x80;
  const bits = bytes.length * 8;
  for (let i = 0; i < 8; i++) m[n - 1 - i] = i < 4 ? (bits >>> (8 * i)) & 255 : Math.floor(bits / 2 ** (8 * i)) & 255;
  const ror = (x, r) => (x >>> r) | (x << (32 - r));
  const w = new Uint32Array(64);
  for (let off = 0; off < n; off += 64) {
    for (let i = 0; i < 16; i++)
      w[i] = (m[off + 4 * i] << 24) | (m[off + 4 * i + 1] << 16) | (m[off + 4 * i + 2] << 8) | m[off + 4 * i + 3];
    for (let i = 16; i < 64; i++) {
      const s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >>> 3);
      const s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >>> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    let [a, b, c, d, e, f, g, hh] = h;
    for (let i = 0; i < 64; i++) {
      const t1 = (hh + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i]) | 0;
      const t2 = ((ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c))) | 0;
      hh = g; g = f; f = e; e = (d + t1) | 0; d = c; c = b; b = a; a = (t1 + t2) | 0;
    }
    [a, b, c, d, e, f, g, hh].forEach((x, i) => { h[i] = (h[i] + x) | 0; });
  }
  const out = new Uint8Array(32);
  h.forEach((x, i) => { out[4 * i] = x >>> 24; out[4 * i + 1] = x >>> 16; out[4 * i + 2] = x >>> 8; out[4 * i + 3] = x; });
  return out;
}

function hmacSha256(key, message) {
  const enc = new TextEncoder();
  let k = enc.encode(key);
  if (k.length > 64) k = sha256(k);
  const inner = new Uint8Array(64), outer = new Uint8Array(64);
  for (let i = 0; i < 64; i++) {
    inner[i] = (k[i] || 0) ^ 0x36;
    outer[i] = (k[i] || 0) ^ 0x5c;
  }
  const msg = enc.encode(message);
  const a = new Uint8Array(64 + msg.length);
  a.set(inner);
  a.set(msg, 64);
  const b = new Uint8Array(96);
  b.set(outer);
  b.set(sha256(a), 64);
  return Array.from(sha256(b), (x) => x.toString(16).padStart(2, "0")).join("");
}

function setConn(on, message) {
  connected = on;
  const c = $("conn");
  c.className = "conn " + (on ? "on" : "off");
  c.title = on ? "Connected" : "Not connected";
  const banner = $("banner");
  if (!on) banner.textContent = message;
  banner.hidden = on;
}

function send(msg) {
  if (!connected || st.ws?.readyState !== WebSocket.OPEN) return false;
  st.ws.send(JSON.stringify(msg));
  return true;
}

function command(msg, then) {
  msg.rid = String(++st.rid);
  if (!send(msg)) return toast("mico is disconnected.", true);
  if (then) st.pending.set(msg.rid, then);
  return msg.rid;
}

let toastTimer = 0;
function toast(text, bad) {
  const t = $("toast");
  t.textContent = text;
  t.className = (text ? "show" : "") + (bad ? " bad" : "");
  clearTimeout(toastTimer);
  if (text) toastTimer = setTimeout(() => { t.className = ""; }, bad ? 6000 : 3000);
}

function receive(m) {
  switch (m.type) {
    case "hello":
      st.adapters = m.adapters || [];
      // Another daemon process gives its agents other keys: the open chat is
      // found by its transcript, never by a key that may now be another's.
      if (st.run && st.run !== m.run) {
        st.openKey = null;
        if (st.chat && st.chat.key) { st.chat.key = null; st.chat.rekey = true; }
      }
      st.run = m.run || "";
      break;
    case "folders": st.folders = m.folders; renderSide(); renderHead(); break;
    case "agents": st.agents = m.agents; st.listed = true; agentsChanged(); flushOutbox(); break;
    case "chat": if (st.chat && m.path === st.chat.path) addEvents(m); break;
    case "chat_state": if (st.chat && m.path === st.chat.path) applyState(m); break;
    case "todos": gotTodos(m); break;
    case "work_state": if (st.chat && m.path === st.chat.path) applyWork(m); break;
    case "result": {
      if (outboxAnswered(m)) break;
      const then = st.pending.get(m.rid);
      st.pending.delete(m.rid);
      todoSettled(m.rid, m.ok);
      if (!m.ok) toast(m.error || "that did not work", true);
      else if (then) then(m);
      break;
    }
    case "chip_choices": {
      const then = st.pending.get(m.rid);
      st.pending.delete(m.rid);
      if (then) then(m);
      break;
    }
    case "image": case "file_image": gotPicture(m); break;
    case "diagram": gotDiagram(m); break;
    case "math": gotMath(m); break;
    case "error": {
      toast(m.message, true);
      const opening = document.querySelector("#events > .opening");
      if (opening) opening.textContent = m.message;
      break;
    }
  }
}

// ----------------------------------------------------------------- navigation

// One screen at a time on a phone: the list, a folder's own screen, then a
// chat, each with a way back that is the browser's own back, so a phone's
// back gesture does the same.
function setScreen(s) {
  $("app").dataset.screen = s;
  // The message box could not be measured while the list hid it.
  if (s !== "chat") return;
  sizePrompt();
  // Nor could it scroll to what came meanwhile.
  if (st.atBottom) scrollToBottom();
}

function showChatScreen() {
  if (narrow.matches && $("app").dataset.screen !== "chat") history.pushState({ screen: "chat" }, "");
  setScreen("chat");
}

function showProject(path) {
  st.project = path;
  history.pushState({ screen: "list", project: path }, "");
  renderSide();
  $("side-scroll").scrollTop = 0;
}

window.addEventListener("popstate", (e) => {
  const s = e.state || {};
  // Back from an open picture closes it and nothing else.
  if (viewer.node && !viewer.node.hidden && !s.viewer) { hideViewer(); return; }
  setScreen(s.screen === "chat" ? "chat" : "list");
  if (s.screen !== "chat" && (s.project || null) !== st.project) {
    st.project = s.project || null;
    renderSide();
  }
});

$("back").onclick = () => {
  if (history.state && history.state.screen === "chat") history.back();
  else setScreen("list");
};

// From a folder's screen back to the list.
function leaveProject() {
  if (history.state && history.state.project) history.back();
  else { st.project = null; renderSide(); }
}

// The address keeps the token and names the chat, so a reload comes back to it.
function keepAddress() {
  const p = new URLSearchParams();
  p.set("token", token);
  if (st.chat && st.chat.path) p.set("chat", st.chat.path);
  try { history.replaceState(history.state, "", "#" + p.toString()); } catch (_) { /* sandboxed */ }
}

// Opened on a chat, a phone's back still has the list to go back to.
if (startChat && narrow.matches) {
  history.replaceState({ screen: "list" }, "");
  history.pushState({ screen: "chat" }, "");
  setScreen("chat");
}

// ------------------------------------------------------------------- sidebar

function ago(seconds) {
  const d = Date.now() / 1000 - seconds;
  if (d < 60) return "now";
  if (d < 3600) return `${Math.floor(d / 60)}m`;
  if (d < 86400) return `${Math.floor(d / 3600)}h`;
  return `${Math.floor(d / 86400)}d`;
}

function agoWords(seconds) {
  const t = ago(seconds);
  return t === "now" ? "just now" : `${t} ago`;
}

const base = (p) => (p || "").replace(/\/+$/, "").split("/").pop() || p || "";

// Both looked up for every row of every redraw, so indexed once per listing.
function indexed(list, build) {
  let of = null, index = null;
  return () => {
    if (of !== list()) { of = list(); index = build(of); }
    return index;
  };
}
const chatIndex = indexed(() => st.folders, (folders) => {
  const m = new Map();
  for (const f of folders) for (const c of f.chats) if (!m.has(c.path)) m.set(c.path, { chat: c, folder: f });
  return m;
});
const agentIndex = indexed(() => st.agents, (agents) => {
  const m = new Map();
  for (const a of agents) if (a.status !== "exited" && a.transcript && !m.has(a.transcript)) m.set(a.transcript, a);
  return m;
});

function findChat(path) { return (path && chatIndex().get(path)) || null; }
function agentFor(chat) { return agentIndex().get(chat.path); }

// When a chat was last used: its transcript's time, or, while its agent runs,
// when you last started it or sent it something, as the terminal's list
// orders chats.
function usedAt(c) {
  const a = agentFor(c);
  return Math.max(c.mtime || 0, (a && a.used_at) || 0);
}

// A folder's chats, the last used first. A subagent's run is not one: it
// opens from its session's chat.
function chatsOf(f) {
  return f.chats.filter((c) => !c.parent && (st.showArchived || !c.archived))
    .map((c) => [usedAt(c), c]).sort((x, y) => y[0] - x[0]).map((p) => p[1]);
}

function foldersByUse() {
  const at = new Map(st.folders.map((f) => [f, f.chats.reduce((m, c) => (c.parent ? m : Math.max(m, usedAt(c))), 0)]));
  return [...st.folders].sort((x, y) => at.get(y) - at.get(x));
}

// On a phone, with nothing in the filter, the list keeps a folder to a line,
// and the folder has a screen of its own.
const phoneList = () => narrow.matches && !st.filter;
function openProject() {
  return phoneList() && st.project ? st.folders.find((f) => f.path === st.project) || null : null;
}

function agentsChanged() {
  if (st.openKey) {
    const a = st.agents.find((x) => x.key === st.openKey);
    if (a) { st.openKey = null; openAgent(a); }
  }
  if (st.chat && st.chat.rekey && liveAgent()) { st.chat.key = liveAgent().key; st.chat.rekey = false; }
  // Follow the first transcript, and a replacement when /clear or /new
  // starts another chat in the same running agent.
  if (st.chat && st.chat.key) {
    const a = st.agents.find((x) => x.key === st.chat.key);
    if (a && a.transcript && a.transcript !== st.chat.path)
      openChat(a.transcript, a.title, a.key);
  }
  renderSide();
  renderHead();
}

let sideQueued = false;
function renderSide() {
  if (sideQueued) return;
  sideQueued = true;
  requestAnimationFrame(() => { sideQueued = false; drawSide(); });
}

// The list is drawn again on every change of any agent's state. What is on the
// page is kept, by key, and only what differs is touched: the browser lays out
// only that, and a row being pressed, or with the focus, is still there after.
const drawn = new Map();  // key -> {node, pass, …}
let drawPass = 0;
let revealCurrent = false;  // the open chat was reached from the keyboard: scroll its row into view
function drawSide() {
  drawPass++;
  todos.wanted.clear();
  renderAgents();
  renderFolders();
  renderCount();
  followTodos();
  for (const [key, e] of drawn) if (e.pass !== drawPass) drawn.delete(key);
  if (revealCurrent) {
    revealCurrent = false;
    const row = document.querySelector("#side .row.current");
    if (row) row.scrollIntoView({ block: "nearest" });
  }
}

function kept(key, make) {
  let e = drawn.get(key);
  if (!e) { e = make(); drawn.set(key, e); }
  e.pass = drawPass;
  return e;
}

// Makes `nodes` the children of `box`, moving only those out of place.
function place(box, nodes) {
  const want = new Set(nodes);
  for (const n of [...box.childNodes]) if (!want.has(n)) n.remove();
  let at = box.firstChild;
  for (const n of nodes) {
    if (n === at) at = at.nextSibling;
    else box.insertBefore(n, at);
  }
}

const setText = (node, text) => { if (node.textContent !== text) node.textContent = text; };
const setClass = (node, cls) => { if (node.className !== cls) node.className = cls; };

function note(key, text) {
  const e = kept(key, () => ({ node: el("div", "dim-note") }));
  setText(e.node, text);
  return e.node;
}

// A row of the list. `r`: {id, title, state?, when, sub, need?, current, cls,
// tip, open, actions?}; state is an agent's, for the dot and the word's colour.
function row(key, r) {
  const e = kept(key, () => {
    const b = el("button");
    b.type = "button";
    const e = { node: b, lead: el("span"), t: el("span", "t"), w: el("span", "w"), m: el("span", "m"), need: el("span", "need") };
    b.append(e.lead, e.t, e.w, e.m);
    b.onclick = () => e.r.open();
    if (r.actions) holdMenu(b, () => e.r.actions());
    b.row = e;
    return e;
  });
  const b = e.node;
  e.r = r;
  setClass(b, `row ${r.cls || ""}${r.state ? ` live ${r.state}` : ""}${r.current ? " current" : ""}`);
  setClass(e.lead, r.state ? `dot lead ${r.state}` : "nolead");
  setText(e.t, r.title);
  setText(e.w, r.when);
  const need = r.need ? `${r.need} need${r.need === 1 ? "s" : ""} you` : "";
  if (e.sub !== r.sub || e.needs !== need) {
    e.sub = r.sub;
    e.needs = need;
    e.m.textContent = r.sub + (need ? " · " : "");
    if (need) { e.need.textContent = need; e.m.append(e.need); }
  }
  if (b.title !== r.tip) b.title = r.tip;
  if (r.current) b.setAttribute("aria-current", "true"); else b.removeAttribute("aria-current");
  return b;
}

// The agents by what they are doing, beside the section's name; those that
// need you as a button in the header, which goes to the next of them.
function renderCount() {
  const n = {};
  for (const a of st.agents) n[stateOf(a)] = (n[stateOf(a)] || 0) + 1;
  setText($("count"), ["working", "running", "idle"].filter((s) => n[s]).map((s) => `${n[s]} ${STATUS[s]}`).join(" · "));
  const need = n.waiting || 0;
  $("need").hidden = !need;
  setText($("need"), `${need} need${need === 1 ? "s" : ""} you`);
  setTitle();
}

$("need").onclick = () => {
  const list = st.agents.filter((a) => a.status === "waiting");
  if (!list.length) return;
  revealCurrent = true;
  openAgent(list[(list.findIndex((a) => isCurrent(a.transcript, a.key)) + 1) % list.length]);
};

function setTitle() {
  const need = st.agents.filter((a) => a.status === "waiting").length;
  const prefix = need ? `(${need}) ` : "";
  const a = liveAgent();
  const t = st.chat ? ((a && a.title) || st.chat.title) : "";
  document.title = `${prefix}${t ? t + " · " : ""}mico`;
}

// Every word of the filter, in any order: "shop login" finds the chat
// "login" of the folder "shop".
function matches(text) {
  if (!st.filter) return true;
  const t = text.toLowerCase();
  return st.filter.split(/\s+/).every((w) => t.includes(w));
}

function renderAgents() {
  const list = st.agents.filter((a) => !(a.archived && a.status === "exited" && !st.showArchived) &&
                                       matches(`${a.title || ""} ${a.agent} ${a.cwd}`));
  $("running-sec").hidden = (!list.length && !!st.filter) || !!openProject();
  // The last used first, as the terminal's list has them: a row stays where
  // it is as its agent starts and stops working.
  list.sort((x, y) => (y.used_at || 0) - (x.used_at || 0));
  const rows = list.map((a) => {
    const state = stateOf(a), title = a.title || `New ${a.agent} chat`;
    const ps = a.places || [];
    const where = ps.length ? `${ps[0].repo}${ps[0].branch ? " @ " + ps[0].branch : ""}${ps.length > 1 ? ` +${ps.length - 1}` : ""}` : base(a.cwd);
    return row(`agent ${a.key}`, {
      id: a.transcript || a.key, title, state, when: STATUS[state] || state,
      sub: [a.agent, where, taskNote(a)].filter(Boolean).join(" · "),
      current: isCurrent(a.transcript, a.key), cls: "agent" + (a.archived ? " archived" : ""),
      tip: [title, STATUS_HINT[state], ps.length ? ps.map(placeLine).join("\n\n") : a.cwd].filter(Boolean).join("\n\n"),
      open: () => openAgent(a), actions: () => chatActions(subjectOfAgent(a)),
    });
  });
  if (!rows.length) rows.push(note("no agents", "No agent is running."));
  place($("agents"), rows);
}

function isCurrent(path, key) {
  if (!st.chat) return false;
  return (key && st.chat.key === key) || (path && st.chat.path === path);
}

// The "start an agent" row of a folder or sub-project, which offers a todo too;
// on a folder's own screen (`label`) its todos are there already.
function newRow(path, name, label) {
  const e = kept(`new ${path} ${label || ""}`, () => ({ node: el("div", "newrow") }));
  if (e.adapters === st.adapters) return e.node;
  e.adapters = st.adapters;
  e.node.replaceChildren();
  if (label) e.node.append(el("span", "newlabel", label));
  for (const a of st.adapters) {
    const b = el("button", "", a.name || a.id);
    b.type = "button";
    b.onclick = () => command({ type: "start", agent: a.id, cwd: path }, (r) => {
      toast(`Started ${a.id} in ${name}`);
      st.newFor = null;
      st.openKey = r.key;  // opened once the agents list names it
      agentsChanged();
    });
    e.node.append(b);
  }
  if (!label) {
    const b = el("button", "add-todo", "Add a todo");
    b.type = "button";
    b.onclick = () => { st.newFor = null; writeTodo(path); };
    e.node.append(b);
  }
  return e.node;
}

// How many of a group's chats to show before "Show older": the ones used
// this week, a few at least and never a wall. The rest are a click away.
const RECENT_S = 7 * 86400;
function foldAt(list) {
  if (st.showArchived) return list.length;  // asked for everything
  const now = Date.now() / 1000;
  let n = 0;
  while (n < list.length && n < 8 && (n < 3 || now - usedAt(list[n]) < RECENT_S || agentFor(list[n]))) n++;
  return n;
}

function linkRow(key, text, run) {
  const e = kept(key, () => {
    const e = { node: el("button", "more") };
    e.node.type = "button";
    e.node.onclick = () => e.run();
    return e;
  });
  e.run = run;
  setText(e.node, text);
  return e.node;
}

function moreRow(key, list, limit, show) {
  const older = limit < list.length && Date.now() / 1000 - usedAt(list[limit]) >= RECENT_S;
  return linkRow(`more ${key}`, `Show ${list.length - limit} ${older ? "older" : "more"}`, show);
}

function renderArchivedToggle() {
  let n = 0;
  for (const f of st.folders) n += f.chats.filter((c) => c.archived && !c.parent).length;
  const b = $("archived-toggle");
  b.hidden = !n;
  setText(b, st.showArchived ? "Hide archived" : `Show ${n} archived`);
  b.setAttribute("aria-pressed", String(st.showArchived));
}

// The line a folder or sub-project is folded from. `h`: {key, name, count,
// open, path, label, live}; live are the agents in it, whose state its dot
// shows while it is folded and their rows are not there to.
function folderHead(h, sub) {
  const e = kept(`head ${h.key}`, () => {
    const e = { node: el("div", "folder-head" + (sub ? " sub-head" : "")), toggle: el("button", "folder-toggle"),
                chev: el("span", "chev", "▶"), name: el("span", "name"), n: el("span", "n"), dot: el("span"),
                plus: el("button", "icon-btn", "+") };
    e.toggle.type = e.plus.type = "button";
    e.toggle.append(e.chev, e.name, e.n, e.dot);
    const start = () => { st.newFor = st.newFor === e.h.path ? null : e.h.path; drawSide(); };
    e.toggle.onclick = () => {
      if (e.h.bare) return start();  // nothing to unfold
      const key = e.h.key;
      if (st.collapsed.has(key)) st.collapsed.delete(key); else st.collapsed.add(key);
      store.set("collapsed", [...st.collapsed]);
      drawSide();
    };
    e.plus.onclick = start;
    e.node.append(e.toggle, e.plus);
    return e;
  });
  e.h = h;
  setText(e.name, h.name);
  setText(e.n, String(h.count));
  const state = h.open ? "" : stateOfAll(h.live);
  setClass(e.dot, state ? `dot ${state}` : "");
  e.toggle.title = h.path + (state ? `\n${STATUS[state]}` : "");
  e.toggle.setAttribute("aria-expanded", String(h.open));
  e.plus.title = `Start an agent or add a todo in ${h.label}`;
  e.plus.setAttribute("aria-label", e.plus.title);
  return e.node;
}

function renderFolders() {
  const box = $("folders");
  renderArchivedToggle();
  const project = openProject(), phone = phoneList() && !project;
  $("folders-h").hidden = !!project;
  if (phone) renderRecent();
  else { $("recent-sec").hidden = true; place($("recent"), []); }
  if (project) return place(box, projectScreen(project));
  if (phone) {
    const rows = foldersByUse().map(folderRow);
    return place(box, rows.length ? rows : [note("no folders", "No folders tracked yet.")]);
  }
  const shown = [];
  for (const f of foldersByUse()) {
    const chats = chatsOf(f);
    const hits = chats.filter((c) => matches(`${c.title || ""} ${c.agent} ${f.name} ${c.sub || ""}`));
    if (st.filter && !hits.length && !matches(f.name)) continue;
    const open = st.filter ? true : !st.collapsed.has(f.path);
    const e = kept(`folder ${f.path}`, () => ({ node: el("div") }));
    setClass(e.node, "folder" + (open ? " open" : ""));
    const parts = [folderHead({ key: f.path, name: f.name, count: chats.length, open, path: f.path, label: f.name, live: liveIn(f.path) })];
    if (st.newFor === f.path) parts.push(newRow(f.path, f.name));
    if (!st.filter && (open || todos.writing === f.path)) parts.push(...todoList(f.path));
    if (open) parts.push(...folderBody(f, chats, hits));
    place(e.node, parts);
    shown.push(e.node);
  }
  place(box, shown.length ? shown : [note("no folders", st.filter ? "No chat matches." : "No folders tracked yet.")]);
}

// What an open folder lists: the chats of the folder itself, then each
// sub-project with its own, and the sub-projects nested in it inside it.
// A sub-project's name is its path down from the folder: "web/api" is
// "api" inside "web".
const subParent = (name) => (name.includes("/") ? name.slice(0, name.lastIndexOf("/")) : "");
const subLeaf = (name) => name.slice(name.lastIndexOf("/") + 1);
const subWithin = (sub, scope) => sub === scope || (!!sub && sub.startsWith(scope + "/"));
const subLabel = (name) => name.split("/").join(" › ");

function folderBody(f, chats, hits) {
  // One in the folder's own folder is not listed (a chat cannot be started
  // in it from here): its chats, and the sub-projects in it, show under what
  // it is in.
  const subs = (f.subs || []).filter((sp) => sp.path !== f.path);
  const known = new Set(subs.map((sp) => sp.name));
  // Where a sub-project's name lands: it, or the nearest listed one it is in.
  const home = (name) => {
    while (name && !known.has(name)) name = subParent(name);
    return name || "";
  };
  const chatsIn = (key, list) => {
    const limit = st.showAll.has(key) || st.filter ? list.length : foldAt(list);
    const rows = list.slice(0, limit).map((c) => chatRow(`chat ${c.path}`, c));
    if (list.length > limit) rows.push(moreRow(key, list, limit, () => { st.showAll.add(key); drawSide(); }));
    return rows;
  };
  const level = (scope) => {
    const out = [], empty = [];
    for (const sp of subs) {
      if (home(subParent(sp.name)) !== scope) continue;
      const inside = (c) => subWithin(home(c.sub), sp.name);
      const mine = chats.filter(inside);
      if (st.filter && !hits.some(inside) && !matches(sp.name)) continue;
      const live = liveIn(sp.path);
      const key = `${f.path}\u0000${sp.name}`;
      const bare = !mine.length && !live.length;
      const open = !bare && (st.filter ? true : !st.collapsed.has(key));
      const e = kept(`sub ${key}`, () => ({ node: el("div") }));
      const nested = level(sp.name);
      const list = st.filter ? [] : todoList(sp.path);
      setClass(e.node, "subfolder" + (open ? " open" : "") + (bare ? " bare" : ""));
      const parts = [folderHead({ key, name: subLeaf(sp.name), count: mine.length, open, path: sp.path, label: subLabel(sp.name), live, bare }, true)];
      if (st.newFor === sp.path) parts.push(newRow(sp.path, subLabel(sp.name)));
      if (open || bare || todos.writing === sp.path) parts.push(...list);
      if (open) parts.push(...chatsIn(key, hits.filter((c) => home(c.sub) === sp.name)));
      if (open || bare) parts.push(...nested);
      place(e.node, parts);
      // One with nothing in it is a line at the end, there to start an agent in.
      (bare && !list.length ? empty : out).push(e.node);
    }
    // Several of them are one line until asked for.
    const key = `${f.path}\u0000${scope}\u0000empty`;
    if (empty.length < 2 || st.filter || scope || st.showAll.has(key)) return out.concat(empty);
    return out.concat(linkRow(`more ${key}`, `Show ${empty.length} sub-projects without chats`,
                              () => { st.showAll.add(key); drawSide(); }));
  };
  const parts = chatsIn(f.path, hits.filter((c) => home(c.sub) === "")).concat(level(""));
  if (!hits.length && !subs.length && !st.filter) parts.push(note(`none ${f.path}`, "No chats yet."));
  return parts;
}

// -------------------------------------------------------------------- todos

// The todos of the folders listed: each one's notes/TODO.md, as the daemon
// last read it. It is followed while it is listed, and comes again when it
// changes, whoever changed it; the page keeps no list of its own.
const todos = {
  lists: new Map(),    // folder -> its tasks, as last sent
  wanted: new Set(),   // the folders in the list as drawn
  asked: new Set(),    // those followed on this connection
  open: new Map(store.get("todos", [])),  // folder -> unfolded or not, where one chose
  // task id -> a tick on its way: {rid, sent, on, settled}. `on` is what was
  // chosen last, which may no longer be what was sent.
  ticking: new Map(),
  ticked: new Set(),   // done since the page opened: still shown, to undo
  all: new Set(),      // folders whose done ones are shown
  section: new Map(),  // folder -> the section to add to, where one chose
  writing: null,       // the folder whose first todo is being written
};

function followTodos() {
  for (const dir of todos.wanted)
    if (!todos.asked.has(dir) && send({ type: "todos", path: dir, open: true })) todos.asked.add(dir);
  for (const dir of todos.asked)
    if (!todos.wanted.has(dir) && send({ type: "todos", path: dir, open: false })) todos.asked.delete(dir);
}

function gotTodos(m) {
  // A task is known by its words, and which of those with the same it is: its
  // line moves as others are added.
  const seen = new Map();
  for (const t of m.tasks) {
    const words = `${m.path}\u0000${t.section}\u0000${t.text}`;
    const n = seen.get(words) || 0;
    seen.set(words, n + 1);
    t.id = `${words}\u0000${n}`;
    // Its line as the tick left it. Chosen otherwise meanwhile, it goes again.
    const k = todos.ticking.get(t.id);
    if (!k || !k.settled) continue;
    todos.ticking.delete(t.id);
    if (k.on !== k.sent && k.on !== t.done) sendTick(m.path, t, k.on);
  }
  todos.lists.set(m.path, m.tasks);
  renderSide();
}

// The answer to a tick. One that took is followed by the list with it in; one
// refused leaves the task as the list has it.
function todoSettled(rid, ok) {
  for (const [id, k] of todos.ticking) {
    if (k.rid !== rid) continue;
    if (ok) k.settled = true;
    else todos.ticking.delete(id);
    renderSide();
  }
}

function sendTick(dir, t, on) {
  const rid = command({ type: "todo_done", path: dir, line: t.line, mark: t.mark, on });
  if (rid) todos.ticking.set(t.id, { rid, sent: on, on, settled: false });
}

function tickTodo(dir, id, on) {
  todos.ticked.add(id);
  // A tick changes the line it names, so the next one waits for the list; and
  // the list may be newer than the row, which is drawn a frame later.
  const k = todos.ticking.get(id), t = todos.lists.get(dir).find((x) => x.id === id);
  if (k) k.on = on;
  else if (t && t.done !== on) sendTick(dir, t, on);
  renderSide();  // back as it was, when it could not be sent
}

// Opens a folder's todos with the cursor in the box for a new one. Drawn at
// once: a phone brings its keyboard up only from within the tap.
function writeTodo(dir, section) {
  todos.writing = dir;
  todos.open.set(dir, true);
  if (section !== undefined) todos.section.set(dir, section);
  drawSide();
  const e = drawn.get(`todo add ${dir}`);
  if (e) e.input.focus();
}

function todoForm(dir, tasks) {
  const e = kept(`todo add ${dir}`, () => {
    const e = { node: el("form", "todo-add"), input: el("input"), add: el("button", "", "Add") };
    e.input.type = "text";
    e.input.maxLength = 1000;
    e.input.autocomplete = "off";
    e.input.enterKeyHint = "done";
    e.add.type = "submit";
    e.node.append(e.input, e.add);
    e.node.onsubmit = (ev) => {
      ev.preventDefault();
      const typed = e.input.value, text = typed.trim();
      if (!text) return;
      const msg = { type: "todo_add", path: dir, text };
      if (e.section) msg.section = e.section;
      // What is written stays until it is in the list; the cursor, for another.
      command(msg, () => { if (e.input.value === typed) e.input.value = ""; });
    };
    return e;
  });
  // The section chosen while there is one of that name; else the list's first,
  // which is where mico puts one that names none.
  const chosen = todos.section.get(dir);
  e.section = tasks.some((t) => t.section === chosen) ? chosen : tasks.length ? tasks[0].section : "";
  const label = e.section ? `Add to ${e.section}` : "Add a todo";
  if (e.input.placeholder !== label) { e.input.placeholder = label; e.input.setAttribute("aria-label", label); }
  return e.node;
}

function todoRow(dir, t, on) {
  const e = kept(`todo ${t.id}`, () => {
    const e = { node: el("label", "todo"), box: el("input"), t: el("span", "t") };
    e.box.type = "checkbox";
    e.box.onchange = () => tickTodo(dir, t.id, e.box.checked);
    e.node.append(e.box, e.t);
    return e;
  });
  if (e.text !== t.text) { e.text = t.text; e.t.replaceChildren(); inline(e.t, t.text); }
  if (e.box.checked !== on) e.box.checked = on;
  setClass(e.node, `todo in${Math.min(3, Math.floor(t.indent / 2))}${on ? " done" : ""}`);
  return e.node;
}

// A folder's todos, folded to a line until asked for; on the folder's own
// screen (`main`) they are open, and there to add to before there are any.
function todoList(dir, main) {
  todos.wanted.add(dir);
  const tasks = todos.lists.get(dir) || [];
  if (!tasks.length && !main && todos.writing !== dir) return [];
  const open = todos.open.get(dir) ?? !!main;
  const e = kept(`todos ${dir}`, () => {
    const e = { node: el("div"), head: el("button", "folder-toggle"), n: el("span", "n") };
    e.head.type = "button";
    e.head.append(el("span", "chev", "▶"), el("span", "name", "Todos"), e.n);
    e.head.onclick = () => {
      todos.open.set(dir, !e.open);
      if (todos.writing === dir) todos.writing = null;
      store.set("todos", [...todos.open]);
      drawSide();
    };
    return e;
  });
  e.open = open;
  const isDone = (t) => todos.ticking.get(t.id)?.on ?? t.done;
  const left = tasks.filter((t) => !isDone(t)).length;
  setText(e.n, left ? `${left} to do` : tasks.length ? "all done" : "");
  e.head.setAttribute("aria-expanded", String(open));
  setClass(e.node, "todos" + (open ? " open" : ""));
  const parts = [e.head];
  if (open) {
    const all = todos.all.has(dir);
    let section = "", hidden = 0;
    for (const t of tasks) {
      if (isDone(t) && !all && !todos.ticked.has(t.id)) { hidden++; continue; }
      if (t.section !== section) { section = t.section; if (section) parts.push(todoSection(dir, section)); }
      parts.push(todoRow(dir, t, isDone(t)));
    }
    if (hidden || (all && left < tasks.length))
      parts.push(linkRow(`todo done ${dir}`, hidden ? `Show ${hidden} done` : "Hide done", () => {
        if (!todos.all.delete(dir)) todos.all.add(dir);
        else for (const t of tasks) todos.ticked.delete(t.id);
        drawSide();
      }));
    parts.push(todoForm(dir, tasks));
  }
  place(e.node, parts);
  return [e.node];
}

function todoSection(dir, name) {
  const e = kept(`todo section ${dir}\u0000${name}`, () => {
    const node = el("div", "todo-section"), plus = el("button", "icon-btn", "+");
    plus.type = "button";
    plus.title = `Add a todo to ${name}`;
    plus.setAttribute("aria-label", plus.title);
    plus.onclick = () => writeTodo(dir, name);
    node.append(el("span", "name", name), plus);
    return { node };
  });
  return e.node;
}

// A phone's list: the chats last used, across every folder, the running
// ones aside (they are above).
const RECENT_N = 5;
function renderRecent() {
  const all = [];
  for (const f of st.folders)
    for (const c of chatsOf(f)) if (!c.archived && !agentFor(c)) all.push([c.mtime || 0, c, f]);
  all.sort((x, y) => y[0] - x[0]);
  place($("recent"), all.slice(0, RECENT_N).map(([, c, f]) =>
    chatRow(`recent ${c.path}`, c, f.name + (c.sub ? ` › ${subLabel(c.sub)}` : ""))));
  $("recent-sec").hidden = !all.length;
}

function liveIn(path) {
  return st.agents.filter((a) => a.status !== "exited" && a.cwd && (a.cwd === path || a.cwd.startsWith(path + "/")));
}

// A folder on a phone's list: one line, and its own screen a tap away.
function folderRow(f) {
  const chats = chatsOf(f).filter((c) => !c.archived);
  const live = liveIn(f.path);
  const need = live.filter((a) => a.status === "waiting").length;
  const sub = `${chats.length} chat${chats.length === 1 ? "" : "s"}${live.length ? ` · ${live.length} active` : ""}`;
  return row(`project ${f.path}`, {
    title: f.name, state: stateOfAll(live), when: chats.length ? ago(usedAt(chats[0])) : "", sub, need,
    cls: "project", tip: f.path, open: () => showProject(f.path),
  });
}

// A folder's own screen on a phone: a way back, a new chat, its chats, then
// each sub-project with its own.
function projectScreen(f) {
  const head = kept(`screen ${f.path}`, () => {
    const node = el("div", "project-head");
    const back = el("button", "icon", "‹");
    back.type = "button";
    back.setAttribute("aria-label", "Back to the list");
    back.onclick = leaveProject;
    const names = el("div", "titles");
    names.append(el("div", "project-name", f.name), el("div", "project-path", f.path));
    node.append(back, names);
    return { node };
  });
  const parts = [head.node];
  if (st.adapters.length) parts.push(newRow(f.path, f.name, "New chat"));
  parts.push(...todoList(f.path, true));
  const chats = chatsOf(f);
  const body = kept(`in ${f.path}`, () => ({ node: el("div", "folder open in-project") }));
  place(body.node, folderBody(f, chats, chats));
  parts.push(body.node);
  return parts;
}

function chatRow(key, c, where) {
  const live = agentFor(c), state = live ? stateOf(live) : "";
  return row(key, {
    id: c.path, title: c.title || "(untitled)", state,
    when: state ? STATUS[state] : c.archived ? "archived" : ago(c.mtime),
    sub: where ? `${c.agent} · ${where}` : c.agent,
    current: !!st.chat && c.path === st.chat.path, cls: "chat" + (c.archived ? " archived" : ""),
    tip: [c.title, state && STATUS_HINT[state]].filter(Boolean).join("\n\n"),
    open: () => openChat(c.path, c.title), actions: () => chatActions(subjectOfChat(c)),
  });
}

$("archived-toggle").onclick = () => { st.showArchived = !st.showArchived; renderSide(); };

// ------------------------------------------------------------- chat actions

// What the actions act on: a chat as the listing names it (its agent and the
// agent's session id), whether it is stored or running.
function subjectOfChat(c) {
  const live = agentFor(c);
  return { agent: c.agent, id: c.id, path: c.path, title: c.title, archived: !!c.archived, live: live || null };
}
function subjectOfAgent(a) {
  return { agent: a.agent, id: a.session_id, path: a.transcript, title: a.title, archived: !!a.archived,
           live: a.status === "exited" ? null : a, key: a.key };
}
function currentSubject() {
  const a = liveAgent();
  if (a) return subjectOfAgent(a);
  const found = st.chat && findChat(st.chat.path);
  return found ? subjectOfChat(found.chat) : null;
}

// The actions of a chat, as the chat list's own menu offers them, and only
// those that apply: a name and an archive mark need the chat to be named,
// resuming needs it stopped, stopping needs it running.
function chatActions(s, open) {
  const items = [{ title: s.title || "(untitled)" }];
  if (!open) items.push({ label: "Open", run: () => (s.live ? openAgent(s.live) : openChat(s.path, s.title)) });
  if (s.id) {
    items.push({ label: "Rename…", run: () => renameSheet(s) });
    items.push(s.archived ? { label: "Unarchive", run: () => setArchived(s, false) }
                          : { label: "Archive", run: () => setArchived(s, true) });
  }
  if (s.path) items.push({ label: "Copy path", run: async () => toast((await copyText(s.path)) ? "Copied" : "Could not copy", false) });
  if (s.id) {
    items.push("-");
    if (!s.live) items.push({ label: "Resume chat", run: () => continueSubject(s, false) });
    items.push({ label: "Fork into a new chat", run: () => continueSubject(s, true) });
  }
  if (s.live) {
    items.push("-");
    items.push({ label: "Stop agent", danger: true, run: () => stopAgent(s.live) });
  }
  return items;
}

function setArchived(s, on) {
  command({ type: "archive", agent: s.agent, id: s.id, on }, () => toast(on ? "Archived" : "Unarchived"));
}

function continueSubject(s, fork) {
  command({ type: "resume", agent: s.agent, id: s.id, fork }, (r) => {
    toast(fork ? "Forked into a new chat" : "Resuming…");
    st.openKey = r.key;
    agentsChanged();
  });
}

function stopAgent(a) {
  if (!confirm(`Stop ${a.agent}?\n\nIts chat stays; you can resume it.`)) return;
  command({ type: "stop", key: a.key }, () => toast("Stopped"));
}

// Rename, in the sheet itself: a field, prefilled with the name it has.
function renameSheet(s) {
  const form = el("form", "sheet-form");
  const input = el("input");
  input.type = "text";
  input.value = s.title || "";
  input.placeholder = "Chat name";
  input.maxLength = 200;
  input.setAttribute("aria-label", "Chat name");
  const save = el("button", "", "Save");
  save.type = "submit";
  form.append(input, save);
  form.onsubmit = (e) => {
    e.preventDefault();
    const title = input.value.trim();
    closeSheet();
    command({ type: "rename", agent: s.agent, id: s.id, title }, () => toast(title ? `Renamed to ${title}` : "Name cleared"));
  };
  openSheet([{ title: "Rename chat" }, { node: form }]);
  input.focus();
  input.select();
}

// The sheet: at the pointer on a desk, from the bottom on a phone. Items are
// {label, run, danger?, detail?, checked?}, {title}, {node}, or "-" for a
// rule. `checked` (true or false) makes the item one of a set to pick from.
let sheetFrom = null;  // what had focus, to give it back
let sheetAt = 0;       // when it opened: the lift after a long press is not a tap on the backdrop
function openSheet(items, x, y) {
  const box = $("sheet");
  box.replaceChildren();
  for (const it of items) {
    if (it === "-") { box.append(el("hr")); continue; }
    if (it.node) { box.append(it.node); continue; }
    if (it.title !== undefined) { box.append(el("div", "sheet-title" + (it.whole ? " whole" : ""), it.title)); continue; }
    const b = el("button", "sheet-item" + (it.danger ? " danger" : ""), it.label);
    b.type = "button";
    b.setAttribute("role", it.checked !== undefined ? "menuitemradio" : "menuitem");
    if (it.checked !== undefined) {
      b.setAttribute("aria-checked", String(!!it.checked));
      b.prepend(el("span", "check", it.checked ? "✓" : ""));
    }
    if (it.detail) b.append(el("span", "detail", it.detail));
    b.onclick = () => { closeSheet(); it.run(); };
    box.append(b);
  }
  if (box.hidden) sheetFrom = document.activeElement;
  sheetAt = Date.now();
  box.hidden = false;
  $("sheet-back").hidden = false;
  const at = !narrow.matches && x !== undefined;
  box.classList.toggle("at", at);
  $("sheet-back").classList.toggle("dim", !at);  // a sheet dims the page; a menu does not
  if (at) {
    const r = box.getBoundingClientRect();
    box.style.setProperty("--sheet-x", Math.max(8, Math.min(x, innerWidth - r.width - 8)) + "px");
    box.style.setProperty("--sheet-y", Math.max(8, Math.min(y, innerHeight - r.height - 8)) + "px");
  }
  const first = box.querySelector("button, input");
  if (first && !coarse.matches) first.focus();
}

function closeSheet() {
  const box = $("sheet");
  if (box.hidden) return;
  box.hidden = true;
  $("sheet-back").hidden = true;
  box.replaceChildren();
  if (sheetFrom && sheetFrom.isConnected && !coarse.matches) sheetFrom.focus();
  sheetFrom = null;
}
$("sheet-back").onclick = () => { if (Date.now() - sheetAt > 500) closeSheet(); };
document.addEventListener("keydown", (e) => {
  if (e.key === "Escape" && !$("sheet").hidden) { e.preventDefault(); e.stopImmediatePropagation(); closeSheet(); }
}, true);

// A row's actions open on a long press (a phone) or a right-click (a desk):
// never on a tap, since opening a chat resumes its agent, and "tap it, then
// archive it" would start what was meant to be put away.
function holdMenu(b, actions) {
  // held: the press now down has opened the menu, so its lift is not a click.
  let timer = 0, x = 0, y = 0, down = false, held = false;
  const cancel = () => { if (timer) clearTimeout(timer); timer = 0; };
  const open = (cx, cy) => {
    held = down;
    if (!cx && !cy) { const r = b.getBoundingClientRect(); cx = r.left + 24; cy = r.bottom; }  // from the keyboard
    openSheet(actions(), cx, cy);
  };
  b.addEventListener("pointerdown", (e) => {
    if (e.pointerType === "mouse" && e.button !== 0) return;
    down = true;
    held = false;
    x = e.clientX;
    y = e.clientY;
    cancel();
    timer = setTimeout(() => { timer = 0; open(e.clientX, e.clientY); }, 450);
  });
  b.addEventListener("pointermove", (e) => { if (timer && Math.hypot(e.clientX - x, e.clientY - y) > 8) cancel(); });
  for (const ev of ["pointerup", "pointercancel", "pointerleave"]) b.addEventListener(ev, () => { down = false; cancel(); });
  // The click that follows a long press is the press, not a tap.
  b.addEventListener("click", (e) => { if (held) { held = false; e.preventDefault(); e.stopImmediatePropagation(); } }, true);
  b.addEventListener("contextmenu", (e) => {
    e.preventDefault();
    cancel();
    if ($("sheet").hidden) open(e.clientX, e.clientY);
  });
}

$("chat-menu").onclick = (e) => {
  const s = currentSubject();
  if (!s && !narrow.matches) return;
  const r = e.currentTarget.getBoundingClientRect();
  openSheet(headActions(s), r.left, r.bottom + 4);
};
// On a phone the title is where to look for the chat's details.
document.querySelector("#chat-head .titles").onclick = () => { if (narrow.matches) $("chat-menu").click(); };

// The open chat's actions. On a phone they also hold what the header has no
// room for beside the title: what the chat is, how much of the work shows,
// the work panel, and interrupting or stopping the agent.
function headActions(s) {
  const actions = s ? chatActions(s, true) : [];
  if (!narrow.matches) return actions;
  const a = liveAgent();
  const items = [{ title: (a && a.title) || st.chat.title || "Chat", whole: true }, { node: chatFacts(a) }, { node: viewPicker() }];
  const { n, need } = workCount(a);
  items.push({ label: `Work${n ? ` · ${n}` : ""}${need ? " · needs you" : ""}`, run: () => openWork() });
  if (a && a.status === "working") items.push({ label: "Interrupt", run: interruptAgent });
  for (const c of chipFields(a)) items.push({ label: chipText(c), run: () => openChipMenu(a, c) });
  return items.concat(actions.length ? ["-", ...actions.slice(1)] : []);
}

function chatFacts(a) {
  const box = el("div", "sheet-facts");
  const found = st.chat && findChat(st.chat.path);
  const line = el("div");
  if (a) line.append(el("span", `dot ${stateOf(a)}`), ` ${STATUS[stateOf(a)] || a.status} · ${a.agent}`);
  else line.append(found ? `Not running · ${found.chat.agent} · ${agoWords(found.chat.mtime)}` : "Not running");
  box.append(line);
  for (const p of (a && a.places) || []) box.append(el("div", "", placeLine(p).split("\n")[0]));
  const facts = Object.entries(st.state || {}).filter(([, v]) => v).map(([k, v]) => (k === "model" ? v : `${k} ${v}`));
  if (facts.length) box.append(el("div", "", facts.join(" · ")));
  return box;
}

function viewPicker() {
  const box = el("div", "sheet-views");
  box.setAttribute("role", "group");
  box.setAttribute("aria-label", "How much of the work to show");
  for (const v of VIEWS) {
    const b = el("button", "", v[0].toUpperCase() + v.slice(1));
    b.type = "button";
    b.setAttribute("aria-pressed", String(st.view === v));
    b.onclick = () => { closeSheet(); setView(v); };
    box.append(b);
  }
  return box;
}

// The theme: Auto follows the system, the rest are the terminal's own.
const THEMES = ["auto", "light", "dark", "dracula", "warm", "contrast"];
function setTheme(t) {
  if (!THEMES.includes(t)) t = "auto";
  if (t === "auto") delete document.documentElement.dataset.theme;
  else document.documentElement.dataset.theme = t;
  store.set("theme", t);
  $("theme").value = t;
  // The browser's own bars take the page's colour.
  const bg = getComputedStyle(document.documentElement).getPropertyValue("--bg").trim();
  for (const m of document.querySelectorAll('meta[name="theme-color"]')) { m.content = bg; m.removeAttribute("media"); }
}
$("theme").onchange = (e) => setTheme(e.target.value);
setTheme(store.get("theme", "auto"));

// On a phone the choice is in the chat's ⋯.
const VIEWS = ["minimal", "normal", "full"];
for (const b of document.querySelectorAll("#views button")) b.onclick = () => setView(b.dataset.view);
setView(VIEWS.includes(st.view) ? st.view : "normal");

$("filter").addEventListener("input", (e) => { st.filter = e.target.value.trim().toLowerCase(); renderSide(); });
$("filter").addEventListener("keydown", (e) => {
  if (e.key === "Escape") { e.target.value = ""; st.filter = ""; renderSide(); e.target.blur(); }
  else if (e.key === "Enter" && st.filter) {
    // The first match, as drawn for what is typed now.
    e.preventDefault();
    drawSide();
    const first = document.querySelector("#side-scroll .row");
    if (first) { e.target.blur(); first.click(); }
  } else if (e.key === "ArrowDown") { e.preventDefault(); moveFocus(1); }
});
$("side-scroll").addEventListener("keydown", (e) => {
  if (e.altKey || (e.key !== "ArrowDown" && e.key !== "ArrowUp")) return;
  e.preventDefault();
  moveFocus(e.key === "ArrowDown" ? 1 : -1);
});

// The arrows go through the list as it is seen, from the filter down.
function moveFocus(d) {
  const all = [$("filter"), ...document.querySelectorAll("#side-scroll .row, #side-scroll .folder-toggle, #side-scroll .more, #side-scroll .todos input")]
    .filter((n) => n.offsetParent);
  const to = all[all.indexOf(document.activeElement) + d];
  if (to) to.focus();
}

// Alt+↓ and Alt+↑: the next chat of the list and the one before, each once
// though a running one is listed twice.
function stepChat(d) {
  const ids = new Set();
  const list = [...document.querySelectorAll("#side-scroll .row")].map((b) => b.row.r)
    .filter((r) => r.id && !ids.has(r.id) && ids.add(r.id));
  const at = list.findIndex((r) => r.current);
  const to = at < 0 ? list[0] : list[at + d];
  if (to) { revealCurrent = true; to.open(); }
}
document.addEventListener("keydown", (e) => {
  if (!e.altKey || e.ctrlKey || e.metaKey || e.shiftKey || (e.key !== "ArrowDown" && e.key !== "ArrowUp")) return;
  if (/^(INPUT|TEXTAREA)$/.test(e.target.tagName) && e.target.value) return;  // there they move in what is typed
  e.preventDefault();
  stepChat(e.key === "ArrowDown" ? 1 : -1);
});
document.addEventListener("keydown", (e) => {
  const tag = (e.target && e.target.tagName) || "";
  if (e.key === "/" && tag !== "INPUT" && tag !== "TEXTAREA" && !e.ctrlKey && !e.metaKey && !e.altKey) {
    e.preventDefault();
    if (narrow.matches) setScreen("list");
    $("filter").focus();
  } else if (e.key === "Escape" && narrow.matches && tag !== "INPUT" && tag !== "TEXTAREA") {
    $("back").click();
  }
});

// ---------------------------------------------------------------------- chat

function openChat(path, title, key) {
  // The same chat again (resumed, or an agent started in it): keep what is there.
  if (st.chat && path && st.chat.path === path) {
    st.chat.key = key || st.chat.key;
    renderHead();
    renderSide();
    showChatScreen();
    return;
  }
  if (st.chat) {
    st.drafts.set(chatId(), $("prompt-text").value);
    if (st.attached.length) st.attachedFor.set(chatId(), st.attached);
    leaveView();
  }
  if (st.chat && st.chat.path) send({ type: "close", path: st.chat.path });
  // seen: the events on the page, in order, as "at:kind"
  st.chat = { path, key: key || null, title: title || "", start: false, seen: [] };
  // Asked first: the daemon reads it while the page clears the last chat.
  if (path) send({ type: "open", path });
  st.unread = 0;
  st.loadingOlder = false;
  st.askedOlder = st.jumpAfter = false;
  st.work = { ...st.work, selected: "", items: [], output: "", supports_btw: false };
  $("older").hidden = true;
  $("latest").hidden = true;
  if (!enterView(path) && path) $("events").append(el("div", "opening", "Opening…"));
  $("prompt-text").value = st.drafts.get(chatId()) || "";
  st.attached = st.attachedFor.get(chatId()) || [];
  st.attachedFor.delete(chatId());
  renderTray();
  sizePrompt();
  if (!path) $("events").append(notice("Nothing written yet: the chat starts with your first message."));
  keepAddress();
  renderHead();
  renderSide();
  showChatScreen();
  renderWork();
}

// The chats lately on screen stay in the page, so going back to one shows it
// at once and where it was read to; the daemon's answer then adds what came
// since (addEvents). A phone goes back and forth between a few all the time.
const KEEP_VIEWS = 8;
function leaveView() {
  // Where it was read to is st.lastTop: on a phone it is left from the list,
  // and a chat not on screen has no scroll position to ask for.
  const old = $("events"), fresh = el("div");
  fresh.id = "events";
  fresh.dataset.view = st.view;
  if (st.chat.path && st.chat.seen.length) {
    st.views.delete(st.chat.path);
    st.views.set(st.chat.path, { node: old, seen: st.chat.seen, start: st.chat.start, calls: st.calls, running: st.running,
                                 pics: st.pics, state: st.state, held: st.held, waiting: st.waiting, optional: st.optional,
                                 view: st.view, top: st.atBottom ? null : st.lastTop });
    if (st.views.size > KEEP_VIEWS) st.views.delete(st.views.keys().next().value);
  }
  old.replaceWith(fresh);
}

function enterView(path) {
  const v = path && st.views.get(path);
  st.calls = v ? v.calls : new Map();
  st.running = v ? v.running : new Set();
  st.pics = v ? v.pics : new Map();
  st.state = v ? v.state : {};
  st.held = v ? v.held : [];
  st.waiting = v ? v.waiting : new Set();
  st.optional = v ? v.optional : new Set();
  st.atBottom = !v || v.top === null;
  if (!v) return false;
  st.views.delete(path);
  if (v.top !== null) st.lastTop = v.top;
  st.chat.seen = v.seen;
  st.chat.start = v.start;
  $("events").replaceWith(v.node);
  if (v.view !== st.view) applyView();
  // Once the chat is laid out: on a phone the list may still be the screen.
  requestAnimationFrame(() => {
    if (st.chat && st.chat.path === path) $("chat").scrollTop = v.top === null ? $("chat").scrollHeight : v.top;
  });
  return true;
}

function chatId() { return st.chat ? (st.chat.path || `key:${st.chat.key}`) : ""; }

// A running agent: its chat once it has one, or the agent itself before then.
function openAgent(a) {
  openChat(a.transcript || null, a.title, a.key);
}

function liveAgent() {
  if (!st.chat) return null;
  return st.agents.find((a) => a.status !== "exited" &&
                        (st.chat.key ? a.key === st.chat.key : a.transcript && a.transcript === st.chat.path));
}

function renderHead() {
  const open = !!st.chat;
  renderBack();
  renderWorkToggle(open ? liveAgent() : null);
  $("chat-head").hidden = !open;
  $("chat").hidden = !open;
  $("empty").hidden = open;
  if (!open) { $("prompt").hidden = true; $("resume-bar").hidden = true; setTitle(); return; }
  const a = liveAgent();
  const found = findChat(st.chat.path);
  if (found && found.chat.title) st.chat.title = found.chat.title;
  setText($("chat-title"), (a && a.title) || st.chat.title || "Chat");
  renderMeta(a, found);
  $("stop").hidden = !a;
  // On a phone the ⋯ is also where the view, the work and the details are.
  $("chat-menu").hidden = !narrow.matches && !a && !found;
  $("interrupt").hidden = !(a && a.status === "working");
  const wasHidden = $("prompt").hidden;
  renderPermission(a);
  // A dialog waiting on you takes the message box's place: what is typed
  // then would be typed into the dialog.
  $("prompt").hidden = !a || !!a.permission;
  if (wasHidden && !$("prompt").hidden) sizePrompt();
  $("resume-bar").hidden = !!a || !found;
  if (a) $("prompt-text").placeholder = `Message ${a.agent}…`;
  if (a && wasHidden && !st.chat.path && !coarse.matches) $("prompt-text").focus();
  renderSend();
  renderHint(a);
  renderOutbox();
  renderActivity(a);
  setTitle();
}

// A phone shows one screen at a time: in a chat, the ‹ says how many others need you.
function renderBack() {
  const n = st.agents.filter((a) => a.status === "waiting" && !isCurrent(a.transcript, a.key)).length;
  const b = $("back");
  if (n) b.dataset.need = String(n); else delete b.dataset.need;
  b.setAttribute("aria-label", "Back to chats" + (n ? `: ${n} need${n === 1 ? "s" : ""} you` : ""));
}

// Where an agent works: the repo and branch it was last at, and, when it has
// been in more than one work tree, a count; hovering lists them all.
function placeLine(p) {
  const wt = p.worktree ? " (worktree)" : "";
  const br = p.branch || (p.head ? `detached ${p.head}` : "no branch");
  const ch = p.changed ? ` · ${p.changed} changed` : "";
  return `${p.repo} · ${br}${wt}${ch}\n${p.top}`;
}

function placeEl(a) {
  const ps = a.places || [];
  if (!ps.length) return el("span", "", base(a.cwd));
  const p = ps[0];
  const box = el("span", "place");
  box.append(el("span", "p-repo", p.repo));
  box.append(el("span", "p-branch", p.branch || p.head || "detached"));
  if (p.worktree) box.append(el("span", "p-wt", "worktree"));
  if (ps.length > 1) box.append(el("span", "p-more", `+${ps.length - 1}`));
  box.title = ps.length > 1
    ? "Working in:\n\n" + ps.map(placeLine).join("\n\n")
    : placeLine(p);
  return box;
}

let metaSig = "";
function renderMeta(a, found) {
  // Drawn again only when it says something else: a chip being pressed stays.
  const sig = JSON.stringify([st.chat.path, st.state, st.adapters.length,
                              a ? [a.key, stateOf(a), a.agent, a.cwd, a.places] : found && [found.chat.agent, ago(found.chat.mtime)]]);
  if (sig === metaSig) return;
  metaSig = sig;
  const box = $("chat-meta");
  box.replaceChildren();
  const sep = () => el("span", "sep", "·");
  if (a) {
    const state = stateOf(a), word = el("span", `m-status ${state}`, STATUS[state] || state);
    word.title = STATUS_HINT[state] || "";
    box.append(el("span", `dot ${state}`), word);
    box.append(sep(), el("span", "", a.agent), sep(), placeEl(a));
  } else {
    box.append(el("span", "m-status", "Not running"));
    if (found) box.append(sep(), el("span", "", found.chat.agent), sep(), el("span", "", agoWords(found.chat.mtime)));
  }
  const chips = el("span", "chips");
  // A running agent's settings are buttons that change them; the rest only
  // say what the transcript reported.
  const fields = chipFields(a);
  for (const f of fields) {
    const b = chip("button", "chip set", f.key, st.state[f.key] || f.label);
    b.type = "button";
    b.title = `${f.label}: change it`;
    b.setAttribute("aria-haspopup", "menu");
    b.onclick = () => {
      const r = b.getBoundingClientRect();
      openChipMenu(a, f, r.left, r.bottom + 4);
    };
    chips.append(b);
  }
  for (const [k, v] of Object.entries(st.state || {})) {
    if (!v || fields.some((f) => f.key === k)) continue;
    chips.append(chip("span", "chip", k, v));
  }
  if (chips.childNodes.length) box.append(chips);
}

// A setting by name and value: "effort high". A model's name says what it is.
function chip(tag, cls, key, value) {
  const c = el(tag, cls);
  if (key !== "model" && value !== key) c.append(el("span", "k", key));
  c.append(value);
  return c;
}

// The settings a running agent reports and mico may change: those its adapter
// declares, there before the first turn has reported any.
function chipFields(a) {
  if (!a) return [];
  const ad = (st.adapters || []).find((x) => x.id === a.agent);
  return (ad && ad.chips) || [];
}

function chipText(f) {
  const v = st.state[f.key];
  return `${f.label[0].toUpperCase()}${f.label.slice(1)}${v ? ` · ${v}` : ""}…`;
}

// Asks mico what the setting can be, then offers it: a menu at the chip on a
// desk, a sheet on a phone.
function openChipMenu(a, f, x, y) {
  command({ type: "chip_choices", key: a.key, field: f.key }, (m) => {
    const items = [{ title: m.title || f.label }];
    for (const c of m.choices || [])
      items.push({ label: c.label, detail: c.detail, checked: !!c.checked, run: () => setChip(a, f, c) });
    if (!(m.choices || []).length)
      items.push({ node: el("div", "sheet-note", "mico has no choices it can set from here yet. Change it in the agent's own terminal.") });
    openSheet(items, x, y);
  });
}

function setChip(a, f, c) {
  command({ type: "chip_set", key: a.key, field: f.key, id: c.id }, () => {
    // Shown at once; the agent writes it into its transcript on its next turn.
    st.state[f.key] = c.hint || c.label;
    renderHead();
    toast(`${f.label}: ${c.label}`);
  });
}

function renderHint(a) {
  const h = $("hint");
  if (!a) { h.textContent = ""; return; }
  const queued = (a.queued || []).length;
  const held = (st.held || []).length;
  if (queued || held) h.textContent = `${queued + held} message${queued + held === 1 ? "" : "s"} waiting for the agent to finish`;
  else if (a.status === "working")
    h.textContent = narrow.matches ? "The agent is working: a message steers it, ■ interrupts it."
                                   : "The agent is working: a message now steers it.";
  else h.textContent = "";
}

function workCount(a) {
  const active = st.work.items.filter(i => i.status === "working" || i.status === "failed" || i.status === "waiting");
  return { n: Math.max(active.length, backgroundTasks(a).length), need: active.filter(i => i.status === "waiting").length };
}

function renderWorkToggle(a) {
  const { n, need } = workCount(a);
  // On a phone the work is behind the ⋯, which says when there is some.
  $("chat-menu").classList.toggle("has-work", n > 0);
  $("chat-menu").classList.toggle("needs-attention", need > 0);
  $("work-toggle").textContent = n ? `Work · ${n}${need ? " !" : ""}` : "Work";
  $("work-toggle").classList.toggle("needs-attention", need > 0);
  $("work-toggle").title = need ? `${need} side conversation${need === 1 ? " needs" : "s need"} you` : "Subagents, terminals and side questions";
  $("work-toggle").setAttribute("aria-expanded", String(st.work.open));
}

function requestWork() {
  if (st.chat && st.chat.path) send({ type: "work", path: st.chat.path, item: st.work.selected, open: st.work.open });
}

function openWork(kind, id) {
  st.work.open = true;
  if (kind) st.work.tab = kind;
  if (id !== undefined) st.work.selected = id;
  renderWork();
  requestWork();
}

function closeWork() {
  st.work.open = false;
  renderWork();
  requestWork();
  (narrow.matches ? $("chat-menu") : $("work-toggle")).focus();
}

function applyWork(m) {
  const w = st.work;
  w.items = m.items || [];
  w.supports_btw = !!m.supports_btw;
  if (m.selected === w.selected && m.output !== undefined) w.output = m.output;
  if (w.awaitingBtw) {
    // The side thread is one item, titled by its latest question.
    const reply = w.items.find(i => i.kind === "btw" && i.title === w.awaitingBtw);
    if (reply) { w.awaitingBtw = ""; w.selected = reply.id; w.output = ""; requestWork(); }
  }
  renderWork();
}

let workListSig = "", workOutputSig = "";
function renderWork() {
  const w = st.work;
  $("work-panel").hidden = !w.open || !st.chat;
  renderWorkToggle(liveAgent());
  if (!w.open || !st.chat) return;
  const items = w.items.filter(i => i.kind === w.tab);
  if (!items.some(i => i.id === w.selected)) {
    w.selected = items.length ? items[0].id : "";
    w.output = "";
    requestWork();
  }
  const selected = items.find(i => i.id === w.selected);
  for (const b of $("work-tabs").children) {
    const on = b.dataset.kind === w.tab;
    b.setAttribute("aria-selected", String(on));
    b.tabIndex = on ? 0 : -1;
  }
  $("work-content").setAttribute("aria-labelledby", `work-tab-${w.tab}`);
  $("btw-form").hidden = w.tab !== "btw" || !w.supports_btw || !liveAgent();
  $("btw-history").hidden = $("btw-form").hidden || !items.some(i => i.id === "btw:thread");
  const sig = JSON.stringify([w.tab, w.selected, items, w.supports_btw]);
  if (sig !== workListSig) {
    workListSig = sig;
    const list = $("work-list"), wasOpen = list.querySelector("details")?.open || false;
    list.replaceChildren();
    const done = el("details", "work-done");
    done.open = wasOpen || !!(selected && selected.status === "done");
    done.append(el("summary", "", "Completed"));
    for (const i of items) {
      const b = el("button", `work-item ${i.status}${i.id === w.selected ? " selected" : ""}`);
      b.type = "button";
      b.setAttribute("aria-pressed", String(i.id === w.selected));
      b.append(el("span", "work-item-title", i.title), el("span", "work-status", i.status === "working" ? "running" : i.status));
      if (i.info) b.append(el("span", "work-info", i.info));
      b.onclick = () => { w.selected = i.id; w.output = ""; renderWork(); requestWork(); };
      (i.status === "done" ? done : list).append(b);
    }
    if (done.children.length > 1) list.append(done);
    if (!items.length) list.append(el("p", "dim-note", w.tab === "btw" ? (w.supports_btw ? "Ask a quick question while the main task continues." : "This agent does not offer /btw side questions.") : `No ${w.tab === "agent" ? "subagents" : "terminal commands"} in this chat yet.`));
  }
  $("work-title").textContent = selected ? selected.title : "";
  $("work-source").hidden = !selected || (selected.kind === "btw" && !selected.path);
  $("work-source").textContent = selected && selected.path ? "Open conversation" : "Show in chat";
  $("work-copy").hidden = !w.output;
  const outputSig = JSON.stringify([w.selected, w.output]);
  if (outputSig !== workOutputSig) {
    const output = $("work-output");
    const same = output.dataset.item === w.selected;
    const bottom = output.scrollHeight - output.scrollTop - output.clientHeight < 60;
    workOutputSig = outputSig;
    output.dataset.item = w.selected;
    output.replaceChildren();
    if (w.output) {
      if (w.tab === "terminal") output.append(el("pre", "block", w.output.replace(/\x1b\][^\x07]*(?:\x07|\x1b\\)/g, "").replace(/\x1b\[[0-?]*[ -/]*[@-~]/g, "")));
      else output.append(markdown(w.output));
    } else if (selected) output.append(el("p", "dim-note", selected.status === "working" ? "Waiting for output…" : "Loading…"));
    // Terminal output and the side thread are read from their newest end.
    const fromEnd = w.tab === "terminal" || w.selected === "btw:thread";
    if (!same) output.scrollTop = fromEnd ? output.scrollHeight : 0;
    else if (bottom && fromEnd) output.scrollTop = output.scrollHeight;
  }
}

$("work-toggle").onclick = () => st.work.open ? closeWork() : openWork();
$("work-close").onclick = closeWork;
for (const b of $("work-tabs").children) {
  b.onclick = () => { st.work.tab = b.dataset.kind; st.work.selected = ""; st.work.output = ""; renderWork(); requestWork(); };
  b.onkeydown = (e) => {
    if (e.key !== "ArrowLeft" && e.key !== "ArrowRight") return;
    e.preventDefault();
    const tabs = [...$("work-tabs").children], n = tabs.indexOf(b);
    const next = tabs[(n + (e.key === "ArrowRight" ? 1 : tabs.length - 1)) % tabs.length];
    next.click(); next.focus();
  };
}
$("work-copy").onclick = () => copyText(st.work.output);
$("work-source").onclick = () => {
  const item = st.work.items.find(i => i.id === st.work.selected);
  if (item && item.path) { closeWork(); openChat(item.path, item.title, item.key || null); return; }
  const source = item && $("events").querySelector(`[data-at="${Number(item.at)}"]`);
  if (source) { if (narrow.matches) closeWork(); source.scrollIntoView({ block: "center" }); }
  else toast("Load older messages to see where this work started.");
};
$("btw-form").onsubmit = (e) => {
  e.preventDefault();
  const a = liveAgent(), input = $("btw-text"), text = input.value.trim();
  if (!a || !text) return;
  command({ type: "btw", key: a.key, text }, () => { st.work.awaitingBtw = text; input.value = ""; });
};
$("btw-clear").onclick = () => {
  const a = liveAgent();
  if (a) command({ type: "btw", key: a.key, action: "clear" }, () => { st.work.selected = ""; st.work.output = ""; requestWork(); });
};
document.addEventListener("keydown", (e) => {
  if (e.key === "Escape" && st.work.open) { e.preventDefault(); e.stopImmediatePropagation(); closeWork(); }
}, true);

// The step being run now: the latest call still without a result, if it is
// in the run of steps the chat ends in (one cut short never gets its result).
function stepNow() {
  const call = [...st.running].pop();
  const group = call && call.closest("details.tools");
  if (!group || group !== lastGroup()) return "";
  const name = call.querySelector(".name").textContent, what = call.querySelector(".sum").textContent;
  return what ? `${name}: ${what}` : name;
}

// What the agent is doing, at the foot of the chat: the step it is on, that it
// waits for you, or what it left running after its turn.
let activitySig = "";
function renderActivity(a) {
  const box = $("activity");
  const state = a ? stateOf(a) : "";
  const step = state === "working" ? stepNow() : "";
  const tasks = state === "running" ? backgroundTasks(a) : [];
  const sig = JSON.stringify([state, step, tasks.map((t) => [t.id, t.kind, t.what, t.percent, t.eta_s])]);
  if (sig === activitySig) return;
  activitySig = sig;
  box.replaceChildren();
  box.className = state;
  box.hidden = !["working", "waiting", "running"].includes(state);
  if (box.hidden) return;
  if (state === "working") {
    const dots = el("span", "dots");
    dots.append(el("i"), el("i"), el("i"));
    box.append(dots, el("span", "", "Working"));
    if (step) box.append(el("span", "step", step));
  } else if (state === "waiting") {
    box.append(el("span", "dot waiting"), "Waiting for you.");
  } else {
    const head = el("div", "tasks-head");
    head.append(el("span", "dot running"), `${tasks.length} task${tasks.length === 1 ? "" : "s"} still running`);
    box.append(head);
    for (const t of tasks.slice(0, 3)) {
      const b = el("button", "task");
      b.type = "button";
      b.title = "Show it in the Work panel";
      b.append(el("span", "what", t.what || t.kind));
      if (t.percent !== undefined) {
        const bar = el("progress");
        bar.max = 100;
        bar.value = t.percent;
        b.append(bar, el("span", "pct", `${t.percent}%`));
      }
      b.onclick = () => openWork(t.kind === "agent" ? "agent" : "terminal");
      box.append(b);
    }
    if (tasks.length > 3) box.append(el("div", "dim-note", `and ${tasks.length - 3} more`));
  }
  if (st.atBottom) scrollToBottom();
}

// The dialog an agent is waiting on (a permission, a plan to approve), as its
// own screen shows it: each choice a button. What is sent is the index; mico
// walks the agent's cursor there and confirms, as its terminal panel does.
let permSig = "";
function renderPermission(a) {
  const box = $("perm");
  const p = a && a.permission;
  if (!p) { box.hidden = true; permSig = ""; box.replaceChildren(); return; }
  // Redrawn only when the dialog is another one: a half-typed note stays.
  const sig = JSON.stringify([a.key, p.title, p.question, p.options, p.plan_text]);
  box.hidden = false;
  if (sig === permSig) return;
  permSig = sig;
  box.replaceChildren();
  const head = el("div", "perm-head", p.plan ? "Plan" : "Needs your permission");
  box.append(head);
  for (const t of p.title || []) box.append(el("div", "perm-title", t));
  if (p.plan_text) box.append(markdown(p.plan_text));
  if (p.question) box.append(el("div", "perm-q", p.question));
  let note = null;
  if (p.amend) {
    note = el("input", "perm-note");
    note.type = "text";
    note.placeholder = "A note for the agent (optional)";
    note.enterKeyHint = "send";
    box.append(note);
  }
  const opts = el("div", "perm-opts");
  (p.options || []).forEach((label, i) => {
    const b = el("button", "perm-opt" + (i === p.cursor ? " cursor" : ""));
    b.type = "button";
    b.append(el("span", "n", String(i + 1)), el("span", "l", label));
    const d = (p.details || [])[i];
    if (d) b.append(el("span", "d", d));
    if ((p.disabled || [])[i]) b.disabled = true;
    b.onclick = () => {
      for (const x of opts.children) x.disabled = true;
      command({ type: "answer_permission", key: a.key, index: i, note: note ? note.value.trim() : "" }, () => {
        toast("Answered");
      });
      // A refused answer leaves the dialog up: let it be tried again.
      setTimeout(() => { permSig = ""; renderHead(); }, 2500);
    };
    opts.append(b);
  });
  box.append(opts);
  box.scrollIntoView({ block: "nearest" });
}

function interruptAgent() {
  const a = liveAgent();
  if (a) command({ type: "interrupt", key: a.key }, () => toast("Interrupted"));
}
$("interrupt").onclick = interruptAgent;

// ------------------------------------------------------------------ markdown

// Inline: `code`, **bold**, *italic*, ~~strike~~, [text](url) and bare URLs.
// Groups: 1 escaped char, 2-3 code, 4 bold italic, 5 bold, 6 italic, 7 strike,
// 8-9 link, 10 URL, 11 an equation taken out by takeMath().
const INLINE = /\\([\\`*_{}[\]()#+\-.!|~>$])|(`+)([\s\S]*?[^`])\2(?!`)|\*\*\*([^*\n]+?)\*\*\*|\*\*(?=\S)([\s\S]+?\S)\*\*|\*(?=[^\s*])([^*\n]+?)\*(?!\*)|~~([^~\n]+)~~|\[([^\]\n]+)\]\(([^)\s]+)(?:\s+"[^"]*")?\)|(https?:\/\/[^\s<>]+)|\uFDD0(\d+)\uFDD1/g;

function safeUrl(u) {
  try {
    const url = new URL(u);  // relative links are not links: there is no page for them to be relative to
    if (url.protocol === "http:" || url.protocol === "https:" || url.protocol === "mailto:") return url.href;
  } catch (_) { /* not a URL */ }
  return null;
}

function link(text, href) {
  const safe = safeUrl(href);
  if (!safe) return document.createTextNode(text);
  const a = el("a", "", text);
  a.href = safe;
  a.target = "_blank";
  a.rel = "noopener noreferrer";
  return a;
}

function inline(parent, text) {
  const rx = new RegExp(INLINE.source, "g");
  let last = 0, m;
  while ((m = rx.exec(text))) {
    const eq = m[11] !== undefined && maths ? maths[m[11]] : null;
    let before = text.slice(last, m.index);
    last = rx.lastIndex;
    if (eq && eq.display) {  // on lines of its own: the breaks around it are its
      before = before.replace(/\n$/, "");
      if (text[last] === "\n") rx.lastIndex = ++last;
    }
    if (before) parent.append(before);
    if (eq) parent.append(mathNode(eq));
    else if (m[11] !== undefined) parent.append(m[0]);
    else if (m[1] !== undefined) parent.append(m[1]);
    else if (m[2] !== undefined) parent.append(el("code", "", mathSource(m[3])));
    else if (m[4] !== undefined) { const e = el("strong"); const i = el("em"); inline(i, m[4]); e.append(i); parent.append(e); }
    else if (m[5] !== undefined) { const e = el("strong"); inline(e, m[5]); parent.append(e); }
    else if (m[6] !== undefined) { const e = el("em"); inline(e, m[6]); parent.append(e); }
    else if (m[7] !== undefined) { const e = el("del"); inline(e, m[7]); parent.append(e); }
    else if (m[8] !== undefined) {
      const a = link("", mathSource(m[9]));
      if (a.nodeType === 1) inline(a, m[8]); else a.textContent = m[8];
      parent.append(a);
    } else {
      // A bare URL, without the punctuation that ends a sentence around it.
      let url = m[10];
      for (;;) {
        const c = url[url.length - 1];
        if (c && ".,;:!?'\"]".includes(c)) url = url.slice(0, -1);
        else if (c === ")" && !url.includes("(")) url = url.slice(0, -1);
        else break;
      }
      rx.lastIndex = m.index + url.length;
      last = rx.lastIndex;
      url = mathSource(url);
      parent.append(link(url, url));
    }
  }
  if (last < text.length) parent.append(text.slice(last));
}

const FENCE = /^\s*(`{3,}|~{3,})\s*([\w+#.-]*)[^\n]*$/;
const HEAD = /^\s{0,3}(#{1,6})\s+(.+?)\s*#*\s*$/;
const HR = /^\s{0,3}([-*_])(?:\s*\1){2,}\s*$/;
const LIST = /^(\s*)([-*+]|\d{1,9}[.)])\s+(.*)$/;
const QUOTE = /^\s{0,3}>\s?(.*)$/;
const TABLE_SEP = /^\s*\|?\s*:?-+:?\s*(\|\s*:?-+:?\s*)*\|?\s*$/;

const indentOf = (l) => l.replace(/\t/g, "    ").match(/^ */)[0].length;

function splitRow(line) {
  // A bar in a cell is written \|, in an equation too.
  for (const [, n] of maths ? line.matchAll(/\uFDD0(\d+)\uFDD1/g) : [])
    if (maths[n]) maths[n].tex = maths[n].tex.replace(/\\\|/g, "|");
  let s = line.trim().replace(/\\\|/g, "\u0000");
  if (s.startsWith("|")) s = s.slice(1);
  if (s.endsWith("|")) s = s.slice(0, -1);
  return s.split("|").map((c) => c.trim().replace(/\u0000/g, "|"));
}

function isTableStart(lines, i) {
  return lines[i].includes("|") && i + 1 < lines.length && lines[i + 1].includes("-") &&
         TABLE_SEP.test(lines[i + 1]) && splitRow(lines[i]).length >= 1;
}

function startsBlock(lines, i) {
  const l = lines[i];
  return MATH_LINE.test(l) || FENCE.test(l) || HEAD.test(l) || HR.test(l) || LIST.test(l) || QUOTE.test(l) || isTableStart(lines, i);
}

async function copyText(text) {
  try { await navigator.clipboard.writeText(text); return true; } catch (_) { /* not a secure page */ }
  const ta = document.createElement("textarea");
  ta.value = text;
  ta.style.position = "fixed";
  ta.style.opacity = "0";
  document.body.append(ta);
  ta.select();
  let ok = false;
  try { ok = document.execCommand("copy"); } catch (_) { ok = false; }
  ta.remove();
  return ok;
}

function codeBlock(lang, code) {
  if (lang === "chart") {
    const c = chartNode(code);
    if (c) return c;
  }
  if (lang === "mermaid") {
    const d = diagramNode(code);
    if (d) return d;
  }
  return codeBox(lang, code);
}

function codeBox(lang, code) {
  const box = el("div", "code");
  const bar = el("div", "code-bar");
  const tools = el("span", "code-tools");
  const btn = el("button", "", "Copy");
  btn.type = "button";
  btn.onclick = async () => {
    btn.textContent = (await copyText(code)) ? "Copied" : "Press Ctrl+C";
    setTimeout(() => { btn.textContent = "Copy"; }, 1400);
  };
  tools.append(btn);
  bar.append(el("span", "", lang || "text"), tools);
  box.append(bar, el("pre", "block", code));
  return box;
}

function table(lines, i) {
  const head = splitRow(lines[i]);
  const align = splitRow(lines[i + 1]).map((c) => (c.startsWith(":") && c.endsWith(":") ? "c" : c.endsWith(":") ? "r" : ""));
  const wrap = el("div", "md-table");
  const t = el("table");
  const tr = el("tr");
  head.forEach((h, k) => { const th = el("th", align[k] || ""); inline(th, h); tr.append(th); });
  const thead = el("thead");
  thead.append(tr);
  t.append(thead);
  const body = el("tbody");
  i += 2;
  while (i < lines.length && lines[i].trim() && lines[i].includes("|")) {
    const row = el("tr");
    const cells = splitRow(lines[i]);
    for (let k = 0; k < head.length; k++) { const td = el("td", align[k] || ""); inline(td, cells[k] || ""); row.append(td); }
    body.append(row);
    i++;
  }
  t.append(body);
  wrap.append(t);
  return [wrap, i];
}

function list(lines, i) {
  const first = LIST.exec(lines[i]);
  const baseIndent = indentOf(lines[i]);
  const ordered = /\d/.test(first[2]);
  const ul = el(ordered ? "ol" : "ul");
  if (ordered && parseInt(first[2], 10) !== 1) ul.start = parseInt(first[2], 10);
  while (i < lines.length) {
    // A blank line between items keeps one list.
    if (!lines[i].trim()) {
      let j = i + 1;
      while (j < lines.length && !lines[j].trim()) j++;
      const next = j < lines.length ? LIST.exec(lines[j]) : null;
      if (next && indentOf(lines[j]) === baseIndent && /\d/.test(next[2]) === ordered) { i = j; continue; }
      break;
    }
    const m = LIST.exec(lines[i]);
    if (!m || indentOf(lines[i]) !== baseIndent) break;
    const li = el("li");
    let text = m[3];
    const task = /^\[( |x|X)\]\s+/.exec(text);
    if (task) {
      li.className = "task" + (task[1] === " " ? "" : " done");
      li.append(el("span", "box", task[1] === " " ? "☐" : "☑"));
      text = text.slice(task[0].length);
    }
    inline(li, text);
    i++;
    // What is indented under it belongs to it: more paragraphs, a nested list.
    const content = baseIndent + m[2].length + 1;
    const sub = [];
    while (i < lines.length) {
      if (!lines[i].trim()) {
        let j = i + 1;
        while (j < lines.length && !lines[j].trim()) j++;
        if (j < lines.length && indentOf(lines[j]) > baseIndent) { sub.push(""); i++; continue; }
        break;
      }
      if (indentOf(lines[i]) > baseIndent) {
        sub.push(lines[i].replace(new RegExp(`^[ \\t]{0,${content}}`), ""));
        i++;
        continue;
      }
      break;
    }
    if (sub.length) li.append(markdown(sub.join("\n")));
    ul.append(li);
  }
  return [ul, i];
}

// A message, or a part of one: a quote and a list item are read as messages of
// their own, their equations taken out already.
function markdown(text) {
  if (maths) return markdownBlocks(text);
  maths = [];
  try { return markdownBlocks(takeMath(text)); } finally { maths = null; }
}

function markdownBlocks(text) {
  const root = el("div", "md");
  const lines = text.replace(/\r\n?/g, "\n").split("\n");
  let i = 0;
  while (i < lines.length) {
    const line = lines[i];
    if (!line.trim()) { i++; continue; }
    let m;
    if ((m = FENCE.exec(line))) {
      const mark = m[1];
      const body = [];
      i++;
      // Unclosed (a reply still streaming): the rest is the block.
      while (i < lines.length) {
        const t = lines[i].trim();
        if (/^(`{3,}|~{3,})$/.test(t) && t[0] === mark[0] && t.length >= mark.length) { i++; break; }
        body.push(lines[i]);
        i++;
      }
      root.append(codeBlock(m[2], mathSource(body.join("\n"))));
    } else if ((m = /^\s*!\[([^\]]*)\]\(\s*([^)\s]+)[^)]*\)\s*$/.exec(line))) {
      root.append(markdownImage(mathSource(m[1]), mathSource(m[2])));
      i++;
    } else if ((m = MATH_LINE.exec(line)) && maths[m[1]]) {
      root.append(mathNode(maths[m[1]]));
      i++;
    } else if ((m = HEAD.exec(line))) {
      const h = el("h" + m[1].length);
      inline(h, m[2]);
      root.append(h);
      i++;
    } else if (HR.test(line)) {
      root.append(el("hr"));
      i++;
    } else if (isTableStart(lines, i)) {
      const [t, next] = table(lines, i);
      root.append(t);
      i = next;
    } else if (QUOTE.test(line)) {
      const inner = [];
      while (i < lines.length && QUOTE.test(lines[i])) { inner.push(QUOTE.exec(lines[i])[1]); i++; }
      const bq = el("blockquote");
      bq.append(markdown(inner.join("\n")));
      root.append(bq);
    } else if (LIST.test(line)) {
      const [l, next] = list(lines, i);
      root.append(l);
      i = next;
    } else {
      const para = [];
      while (i < lines.length && lines[i].trim() && (para.length === 0 || !startsBlock(lines, i))) { para.push(lines[i]); i++; }
      const p = el("p");
      inline(p, para.join("\n"));
      root.append(p);
    }
  }
  return root;
}

// ----------------------------------------------------------------- equations

// A message's equations are taken out before its markdown is read, and stand in
// it as a mark: to markdown their _ and * are emphasis, their \\ and \( escapes,
// and their | ends a table's cell. The forms are those the terminal knows: $…$ and
// \(…\) in a line; $$…$$, \[…\] and a bare \begin{align}…\end{align} on their own.
let maths = null;  // those of the message being read: {tex, display, source}
const MATH_LINE = /^\s*\uFDD0(\d+)\uFDD1\s*$/;
const ENVS = "equation|align|aligned|alignat|flalign|gather|gathered|multline|eqnarray|displaymath|split|cases|array|[pbvBV]?matrix";
const LEAD = String.raw`[ \t>]*(?:(?:[-*+]|\d{1,9}[.)])[ \t]+)*`;  // a quote's bars, a list's markers
// What may open an equation, and what is not to be looked into. Only openers: what
// closes them is searched for apart, so that no text makes this go back and forth.
const MATH_OPEN = new RegExp([
  `^(?<lead>${LEAD})(?:(?<fence>\\x60{3,}|~{3,})|(?<block>\\$\\$(?!\\$)|\\\\\\[|\\\\begin\\{(?<env>(?:${ENVS})\\*?)\\}))`,
  String.raw`(?<ticks>\x60+)`,
  String.raw`\\[\\$\x60]`,
  String.raw`https?:\/\/[^\s<>]+`,
  String.raw`\]\([^)\s]*\)`,
  String.raw`(?<open>\$+|\\\[|\\\()`,
].join("|"), "gm");
const DOLLAR = /((?:\\[^\n]|[^$\\\n`]){1,1000})\$/y;  // up to the dollar that closes one

// $…$ is also two prices, or two shell variables: "$5 and $10", "$HOME/$USER".
// As pandoc has it, no space inside the dollars and no digit after them; and
// nothing that runs on into a name.
function isMath(tex, before, after) {
  return !/^\s/.test(tex) && !/[\s\/:,;=]$/.test(tex) && !/[\w$\\]/.test(before) && !/[\dA-Z_{$]/.test(after) &&
         !(/[a-z]/.test(after) && /[-+.]$/.test(tex));
}

function takeMath(text) {
  text = text.replace(/[\uFDD0\uFDD1]/g, "\uFFFD");
  if (!/[$\\]/.test(text)) return text;
  // Where `what` is next, from `from` on: asked with ever later places, so an
  // answer still ahead holds, and nothing is searched for twice.
  const ahead = new Map();
  const next = (what, from) => {
    let at = ahead.get(what);
    if (at === undefined || at < from) {
      at = what === "\n\n" ? text.slice(from).search(/\n[ \t]*\n/) : text.indexOf(what, from);
      if (at < 0) at = Infinity;
      else if (what === "\n\n") at += from;
      ahead.set(what, at);
    }
    return at;
  };
  const rx = new RegExp(MATH_OPEN.source, "gm");
  let out = "", last = 0, m;
  const take = (from, lead, tex, end, display) => {
    if (lead.includes(">")) tex = tex.replace(/\n[ \t]*>[ \t]?/g, "\n");
    out += text.slice(last, from) + `\uFDD0${maths.length}\uFDD1`;
    maths.push({ tex: tex.trim(), display, source: text.slice(from, end) });
    last = rx.lastIndex = end;
  };
  while ((m = rx.exec(text))) {
    const g = m.groups, at = rx.lastIndex;
    if (g.fence) {
      const close = new RegExp(`^${LEAD}${g.fence}[\`~]*[ \\t]*$`, "gm");
      close.lastIndex = at;
      if (text.indexOf("\n", at) < 0 || !close.exec(text)) break;  // code to the end
      rx.lastIndex = close.lastIndex;
    } else if (g.ticks) {
      const run = /`+/g, stop = next("\n\n", at);
      run.lastIndex = at;
      for (let r; (r = run.exec(text)) && r.index < stop;)
        if (r[0].length === g.ticks.length) { rx.lastIndex = run.lastIndex; break; }
    } else if (g.block) {
      const lead = g.lead, from = m.index + lead.length;
      const closer = g.env ? `\\end{${g.env}}` : g.block === "$$" ? "$$" : "\\]";
      const close = next(closer, at), end = close + closer.length;
      const tex = close - at <= 8000 ? text.slice(at, close) : "";
      // \[x\] with more on its line is an escaped [x], unless it says something.
      const escaped = g.block === "\\[" && !/[\\^_=\n]/.test(tex) && /\S/.test(text.slice(end, next("\n", end)));
      if (tex.trim() && !escaped) take(from, lead, g.env ? text.slice(from, end) : tex, end, true);
    } else if (g.open === "$") {
      DOLLAR.lastIndex = at;
      const d = DOLLAR.exec(text);
      if (d && isMath(d[1], text[m.index - 1] || "", text[at + d[0].length] || "")) take(m.index, "", d[1], at + d[0].length, false);
    } else if (g.open === "$$" || g.open === "\\[") {
      const closer = g.open === "$$" ? "$$" : "\\]", close = next(closer, at);
      const tex = close < next("\n", at) ? text.slice(at, close) : "";
      if (tex.trim() && (closer === "$$" ? text[close + 2] !== "$" : /[\\^_=]/.test(tex))) take(m.index, "", tex, close + 2, true);
    } else if (g.open === "\\(") {
      const close = next("\\)", at);
      const tex = close - at <= 2000 && close < next("\n\n", at) ? text.slice(at, close) : "";
      if (tex.trim()) take(m.index, "", tex, close + 2, false);
    }
  }
  return out + text.slice(last);
}

// `s` with its equations as they were written, for what is shown as it is.
function mathSource(s) {
  return maths ? s.replace(/\uFDD0(\d+)\uFDD1/g, (all, n) => maths[n] ? maths[n].source : all) : s;
}

const mathKey = (eq) => (eq.display ? "D" : "I") + eq.tex;

// An equation: its LaTeX until mico has set it, as the terminal shows it, and
// under the picture from then on, for whoever selects it or has it read out.
function mathNode(eq) {
  const n = el("span", "math" + (eq.display ? " display" : ""));
  n.title = eq.tex;
  n.append(el("span", "tex", eq.display ? `$$${eq.tex}$$` : `$${eq.tex}$`));
  const done = st.math.get(mathKey(eq));
  if (done) showMath(n, done);
  else {
    n._math = eq;
    queueMicrotask(() => askMath(n));  // once it is on the page
  }
  return n;
}

// As with pictures: once it is within a screen of being seen.
let nearMath = null;
function askMath(n) {
  if (!box().contains(n)) return wantMath(n);
  if (!nearMath)
    nearMath = new IntersectionObserver((seen) => {
      for (const e of seen) {
        if (!e.isIntersecting) continue;
        nearMath.unobserve(e.target);
        wantMath(e.target);
      }
    }, { root: box(), rootMargin: "100% 0px" });
  nearMath.observe(n);
}

let mathQueue = [];
function wantMath(n) {
  const eq = n._math;
  if (!eq) return;
  delete n._math;
  const key = mathKey(eq), done = st.math.get(key), wait = st.mathWait.get(key);
  if (done) return showMath(n, done);
  if (wait) return void wait.push(n);
  st.mathWait.set(key, [n]);
  if (!mathQueue.length) queueMicrotask(sendMath);  // with the others found now
  mathQueue.push(eq);
}

function sendMath() {
  const all = mathQueue;
  mathQueue = [];
  // The font of what they stand in, and a size at which their x is as tall as its x.
  const font = parseFloat(getComputedStyle($("events")).fontSize) || 16;
  const scale = Math.min(Math.max(window.devicePixelRatio || 1, 1), 3);
  for (let i = 0; i < all.length; i += 32) {
    const some = all.slice(i, i + 32);
    const msg = { type: "math", id: String(++st.rid), em: font * 1.18, scale,
                  items: some.map((eq) => ({ tex: eq.tex, display: eq.display })) };
    st.mathAsks.set(msg.id, { msg, keys: some.map(mathKey), px: font * scale });
    send(msg);  // or once connected: opened() asks again
  }
}

function gotMath(m) {
  const ask = st.mathAsks.get(m.id);
  if (!ask) return;
  st.mathAsks.delete(m.id);
  if (st.math.size >= 3000) st.math.clear();
  ask.keys.forEach((key, i) => {
    const r = (m.items || [])[i] || {};
    const done = r.data ? { ...r, px: ask.px } : { error: r.error || "not drawn" };
    st.math.set(key, done);
    for (const n of st.mathWait.get(key) || []) keepPlace(n, () => showMath(n, done));
    st.mathWait.delete(key);
  });
  if (st.atBottom) scrollToBottom();
}

// Drawn as a mask over the text's own colour, so it follows the theme, and
// measured in em, so it follows the text's size.
function showMath(n, done) {
  if (!done.data || n.classList.contains("set")) return;
  const ink = el("span", "ink"), em = (px) => px / done.px + "em";
  const url = `url("data:image/png;base64,${done.data}")`;
  ink.style.width = em(done.w);
  ink.style.aspectRatio = `${done.w} / ${done.h}`;
  if (n.classList.contains("display")) ink.style.minWidth = em(done.w * 0.7);  // narrower, it scrolls
  else ink.style.verticalAlign = em(-done.depth);
  ink.style.webkitMaskImage = url;
  ink.style.maskImage = url;
  ink.setAttribute("aria-hidden", "true");
  n.classList.add("set");
  n.prepend(ink);
}

// ------------------------------------------------------------------ pictures

const MEDIA = new Set(["image/png", "image/jpeg", "image/gif", "image/webp"]);

function picture(alt) {
  const fig = el("figure", "pic loading");
  fig.append(el("span", "cap", alt ? `${alt} …` : "Loading image…"));
  return fig;
}

// Only what it is called, where it cannot be shown.
function noPicture(fig, alt) {
  fig.classList.remove("loading");
  fig.replaceChildren(el("span", "cap", alt || "image"));
}

// Changes `node`, which may change its height, and keeps what is read below it
// where it is. Safari has no scroll anchoring to do that.
const ANCHORS = !!window.CSS && CSS.supports("overflow-anchor", "auto");
function keepPlace(node, change) {
  if (ANCHORS || st.atBottom) return void change();
  const c = box(), top = c.scrollTop, tall = c.scrollHeight;
  const above = node.getBoundingClientRect().bottom < c.getBoundingClientRect().top;
  change();
  if (above) c.scrollTop = top + c.scrollHeight - tall;
}

// The most a picture takes in a message, in CSS px (figure.pic img).
const PIC_W = 560, PIC_H = 420;

// The pixels a picture is shown in here: mico sends a copy that fits them, not
// the megabyte a screenshot weighs. Two to a CSS px at most, sharp enough at
// this size (the viewer has the original); the width in steps, so that a
// window a little wider asks for the copy mico has already made.
function picBox() {
  const d = Math.min(Math.max(window.devicePixelRatio || 1, 1), 2);
  const w = Math.min(PIC_W, box().clientWidth || PIC_W) * d;
  return { max_w: Math.ceil(w / 160) * 160, max_h: Math.ceil(PIC_H * d) };
}

// `m`: the answer that brought it. `msg`: what asks for it.
function showPicture(fig, alt, m, msg) {
  fig.classList.remove("loading");
  fig.replaceChildren();
  if (!MEDIA.has(m.media)) return noPicture(fig, alt);
  const img = el("img");
  img.alt = alt || "image";
  if (m.w > 0 && m.h > 0) {
    // As large as the original would be, and at once, before it is decoded.
    img.style.width = Math.min(m.w, PIC_W, PIC_H * m.w / m.h) + "px";
    img.style.aspectRatio = `${m.w} / ${m.h}`;
  }
  // Without its size it has a height only once decoded: a chat read at its end stays there.
  img.onload = () => { if (st.atBottom) scrollToBottom(); };
  img.src = `data:${m.media};base64,${m.data}`;
  const pic = m.preview ? { msg, w: m.w, h: m.h, full: "" } : null;
  img.onclick = () => openViewer(pic && pic.full || img.src, img.alt, pic);
  img.title = "Open to zoom";
  fig.append(img);
  if (alt) fig.append(el("figcaption", "", alt));
}

// A picture opened on its own, over everything: pinched, wheeled or
// double-tapped to zoom, dragged when zoomed. The page itself does not zoom,
// so this is where a picture is looked at closely. Back closes it.
const viewer = { node: null, img: null, s: 1, x: 0, y: 0, pts: new Map(), pinch: null, drag: null, tap: 0, moved: false };

function viewerFit() {
  const v = viewer, r = v.node.getBoundingClientRect();
  // The original's size, also while a smaller copy stands in for it.
  const w = v.pic && v.pic.w || v.img.naturalWidth || 1, h = v.pic && v.pic.h || v.img.naturalHeight || 1;
  // At 1 the picture fits the screen, never larger than its own pixels.
  const k = Math.min(r.width / w, r.height / h, 1);
  v.base = { w: w * k, h: h * k, cw: r.width, ch: r.height };
}

function viewerClamp() {
  const v = viewer, b = v.base;
  v.s = Math.min(Math.max(v.s, 1), Math.max(8, 4 * Math.max(b.cw / b.w, b.ch / b.h)));
  // Panned no further than the picture's edges, and centred while smaller than the screen.
  const mx = Math.max(0, (b.w * v.s - b.cw) / 2), my = Math.max(0, (b.h * v.s - b.ch) / 2);
  v.x = Math.min(mx, Math.max(-mx, v.x));
  v.y = Math.min(my, Math.max(-my, v.y));
}

function viewerDraw() {
  const v = viewer;
  viewerClamp();
  v.img.style.width = v.base.w + "px";
  v.img.style.height = v.base.h + "px";
  v.img.style.transform = `translate(${v.x}px, ${v.y}px) scale(${v.s})`;
  v.node.classList.toggle("zoomed", v.s > 1.01);
}

// Zoomed by `f` about the screen point (px, py): that point stays put.
function viewerZoom(f, px, py) {
  const v = viewer, b = v.base, s0 = v.s;
  v.s = s0 * f;
  viewerClamp();
  const k = v.s / s0, cx = px - b.cw / 2, cy = py - b.ch / 2;
  v.x = cx - (cx - v.x) * k;
  v.y = cy - (cy - v.y) * k;
  viewerDraw();
}

// `pic`: what `src` is a smaller copy of, when it is one. The original is asked
// for then, and takes its place where it is, zoomed or not.
function openViewer(src, alt, pic) {
  if (!viewer.node) {
    const n = el("div");
    n.id = "viewer";
    n.setAttribute("role", "dialog");
    n.setAttribute("aria-label", "Image");
    n.tabIndex = -1;
    const img = el("img");
    img.draggable = false;
    const close = el("button", "icon", "×");
    close.type = "button";
    close.id = "viewer-close";
    close.setAttribute("aria-label", "Close image");
    close.onclick = (e) => { e.stopPropagation(); closeViewer(); };
    n.append(img, close);
    document.body.append(n);
    viewer.node = n;
    viewer.img = img;
    const pos = (e) => { const r = n.getBoundingClientRect(); return [e.clientX - r.left, e.clientY - r.top]; };
    n.addEventListener("pointerdown", (e) => {
      if (e.target === close) return;
      n.setPointerCapture(e.pointerId);
      viewer.pts.set(e.pointerId, pos(e));
      viewer.moved = false;
      if (viewer.pts.size === 2) {
        const [a, b] = [...viewer.pts.values()];
        viewer.pinch = { d: Math.hypot(a[0] - b[0], a[1] - b[1]) || 1, m: [(a[0] + b[0]) / 2, (a[1] + b[1]) / 2] };
        viewer.drag = null;
      } else if (viewer.pts.size === 1) {
        viewer.drag = pos(e);
      }
    });
    n.addEventListener("pointermove", (e) => {
      if (!viewer.pts.has(e.pointerId)) return;
      const p = pos(e);
      viewer.pts.set(e.pointerId, p);
      if (viewer.pinch && viewer.pts.size >= 2) {
        const [a, b] = [...viewer.pts.values()];
        const d = Math.hypot(a[0] - b[0], a[1] - b[1]) || 1, m = [(a[0] + b[0]) / 2, (a[1] + b[1]) / 2];
        viewer.x += m[0] - viewer.pinch.m[0];
        viewer.y += m[1] - viewer.pinch.m[1];
        viewerZoom(d / viewer.pinch.d, m[0], m[1]);
        viewer.pinch = { d, m };
        viewer.moved = true;
      } else if (viewer.drag) {
        const dx = p[0] - viewer.drag[0], dy = p[1] - viewer.drag[1];
        if (Math.abs(dx) + Math.abs(dy) > 3) viewer.moved = true;
        viewer.x += dx;
        viewer.y += dy;
        viewer.drag = p;
        viewerDraw();
      }
    });
    const up = (e) => {
      if (!viewer.pts.delete(e.pointerId)) return;
      if (viewer.pts.size < 2) viewer.pinch = null;
      viewer.drag = viewer.pts.size === 1 ? [...viewer.pts.values()][0] : null;
      if (e.type !== "pointerup" || viewer.pts.size || viewer.moved) return;
      // A double tap zooms in where it lands, or back out; a single tap on the
      // dark around an unzoomed picture closes it.
      const [px, py] = pos(e), now = Date.now();
      if (now - viewer.tap < 300) {
        viewer.tap = 0;
        clearTimeout(viewer.tapTimer);
        if (viewer.s > 1.01) { viewer.s = 1; viewer.x = viewer.y = 0; viewerDraw(); }
        else viewerZoom(2.5, px, py);
        return;
      }
      viewer.tap = now;
      const r = viewer.img.getBoundingClientRect();
      const onPicture = e.clientX >= r.left && e.clientX <= r.right && e.clientY >= r.top && e.clientY <= r.bottom;
      clearTimeout(viewer.tapTimer);
      viewer.tapTimer = setTimeout(() => { if (!onPicture && viewer.s <= 1.01) closeViewer(); }, 300);
    };
    n.addEventListener("pointerup", up);
    n.addEventListener("pointercancel", up);
    n.addEventListener("wheel", (e) => {
      e.preventDefault();
      const [px, py] = pos(e);
      viewerZoom(Math.exp(-e.deltaY * (e.deltaMode === 1 ? 0.05 : 0.002)), px, py);
    }, { passive: false });
    n.addEventListener("keydown", (e) => {
      const r = n.getBoundingClientRect();
      if (e.key === "Escape") { e.preventDefault(); e.stopImmediatePropagation(); closeViewer(); }
      else if (e.key === "+" || e.key === "=") viewerZoom(1.25, r.width / 2, r.height / 2);
      else if (e.key === "-") viewerZoom(0.8, r.width / 2, r.height / 2);
      else if (e.key === "0") { viewer.s = 1; viewer.x = viewer.y = 0; viewerDraw(); }
    });
    window.addEventListener("resize", () => { if (!n.hidden) { viewerFit(); viewerDraw(); } });
  }
  const v = viewer;
  v.s = 1; v.x = v.y = 0; v.pts.clear(); v.pinch = v.drag = null; v.tap = 0;
  v.pic = pic || null;
  v.img.alt = alt || "image";
  v.img.src = src;
  if (pic && !pic.full) askOriginal(pic);
  v.node.hidden = false;
  v.opener = document.activeElement;
  const show = () => { viewerFit(); viewerDraw(); };
  if (v.img.complete) show(); else v.img.onload = show;
  history.pushState(Object.assign({}, history.state, { viewer: true }), "");
  v.node.focus();
}

// Safari before 13 pinch-zooms the page whatever touch-action says.
document.addEventListener("gesturestart", (e) => e.preventDefault());

function closeViewer() {
  if (!viewer.node || viewer.node.hidden) return;
  if (history.state && history.state.viewer) history.back();  // popstate hides it
  else hideViewer();
}

function hideViewer() {
  if (!viewer.node || viewer.node.hidden) return;
  viewer.node.hidden = true;
  viewer.pic = null;
  viewer.img.removeAttribute("src");
  if (viewer.opener && viewer.opener.focus) viewer.opener.focus();
}

// A picture is asked for once it is within a screen of being seen: a chat's
// history holds megabytes of them, and what is said meanwhile comes over the
// same socket, behind them.
let nearScreen = null;
function ask(fig, alt, msg) {
  if (!st.chat || !st.chat.path) return noPicture(fig, alt);
  if (!nearScreen)
    nearScreen = new IntersectionObserver((seen) => {
      for (const e of seen) {
        // Of a chat left meanwhile: seen again when that chat is gone back to.
        const a = e.target._ask;
        if (!e.isIntersecting || !a || !st.chat || st.chat.path !== a.msg.path) continue;
        nearScreen.unobserve(e.target);
        askNow(e.target);
      }
    }, { root: box(), rootMargin: "100% 0px" });
  fig._ask = { alt, msg: { ...msg, path: st.chat.path } };
  nearScreen.observe(fig);
}

const picKey = (m) => m.type === "image" ? `t:${m.at}:${m.off}` : `f:${m.file}`;

function askNow(fig) {
  const { alt, msg } = fig._ask, key = picKey(msg);
  delete fig._ask;
  const wait = st.pics.get(key);
  if (wait) return void wait.figs.push({ fig, alt });
  const sized = { ...msg, ...picBox() };
  st.pics.set(key, { msg: sized, figs: [{ fig, alt }] });
  send(sized);
}

// The original of a picture shown as a smaller copy, for the viewer.
function askOriginal(pic) {
  const key = "full:" + picKey(pic.msg);
  if (st.pics.has(key)) return;
  const { max_w, max_h, ...msg } = pic.msg;
  st.pics.set(key, { msg, pic });
  send(msg);
}

// An image the transcript holds.
function pictureNode(ev) {
  const n = el("div", "ev assistant");
  const [, off, len] = (ev.summary || "").split(" ");
  const fig = picture("");
  n.append(fig);
  if (off === undefined || len === undefined) { noPicture(fig, ""); return n; }
  ask(fig, "", { type: "image", at: ev.at, off: Number(off), len: Number(len) });
  return n;
}

// ![alt](file) in a message: a file on the machine, or only its link.
function markdownImage(alt, target) {
  let file = null;
  if (target.startsWith("file://")) { try { file = decodeURIComponent(new URL(target).pathname); } catch (_) { /* odd */ } }
  else if (target.startsWith("/")) file = target;
  if (!file) {
    const p = el("p");
    p.append(link(alt || target, target));
    return p;
  }
  const fig = picture(alt);
  ask(fig, alt, { type: "file_image", file });
  return fig;
}

function gotPicture(m) {
  if (!st.chat || m.path !== st.chat.path) return;
  const key = picKey(m), full = !m.preview && st.pics.get("full:" + key);
  if (full) {
    st.pics.delete("full:" + key);
    if (!m.error && MEDIA.has(m.media)) {
      full.pic.full = `data:${m.media};base64,${m.data}`;
      if (viewer.pic === full.pic) viewer.img.src = full.pic.full;
    }
  }
  const wait = st.pics.get(key);
  st.pics.delete(key);
  for (const { fig, alt } of wait ? wait.figs : []) {
    keepPlace(fig, () => {
      if (m.error) noPicture(fig, `${alt || "image"} (${m.error})`);
      else showPicture(fig, alt, m, wait.msg);
    });
  }
  if (st.atBottom) scrollToBottom();
}

// ------------------------------------------------------------------ diagrams

// A ```mermaid block uses the terminal's grid and scrolls sideways
// when it cannot fit. A pie is the bar chart it reads
// better as. The block shows its source until the drawing comes, and keeps
// it when none does: a kind mico does not draw (gantt, class, ER…).
const DRAWN = /^(graph|flowchart|stateDiagram|sequenceDiagram)\b/;

function diagramNode(code) {
  const lines = code.split("\n").map((l) => l.trim()).filter((l) => l && !l.startsWith("%%"));
  if (!lines.length) return null;
  if (/^pie\b/.test(lines[0])) return pieChart(lines);
  if (!DRAWN.test(lines[0])) return null;
  const box = codeBox("mermaid", code);
  // Measure on first display (possibly inside a folded step), and again
  // when the pane changes width. A change in drawing height is immaterial.
  let timer;
  new ResizeObserver(() => {
    if (!box.clientWidth) return;
    const cols = diagramCols(box);
    if (cols === box._diagramCols) return;
    const first = !box._diagramCols;
    box._diagramCols = cols;
    clearTimeout(timer);
    if (first) askDiagram(box, code);
    else timer = setTimeout(() => askDiagram(box, code), 100);
  }).observe(box);
  return box;
}

function pieChart(lines) {
  const spec = { type: "bar", labels: [], series: [{ name: "", y: [] }] };
  for (const l of lines) {
    const title = l.match(/^(?:pie\b.*?\s)?title\s+(.+)$/);
    if (title) { spec.title = title[1].trim(); continue; }
    if (/^pie\b/.test(l)) continue;
    const colon = l.lastIndexOf(":");
    if (colon < 0) continue;
    spec.labels.push(l.slice(0, colon).trim().replace(/^"(.*)"$/, "$1"));
    spec.series[0].y.push(Number(l.slice(colon + 1).trim()) || 0);
  }
  if (!spec.labels.length) return null;
  const box = el("div", "chart");
  box.append(chartOne(spec));
  return box;
}

// Fixed 8 x 16 cells for both the layout request and the drawing. The
// terminal supplies display widths for labels with wide or joined glyphs.
const diagramCell = 8;
function diagramCols(box) {
  return Math.min(160, Math.max(20, Math.floor((box.clientWidth - 24) / diagramCell)));
}

function askDiagram(box, code) {
  const cols = box._diagramCols;
  const key = `${cols}\n${code}`;
  const done = st.diagrams.get(key);
  if (done) return showDiagram(box, done);
  const wait = st.diagramWait.get(key);
  if (wait) return void wait.boxes.push(box);
  const msg = { type: "diagram", id: String(++st.rid), text: code, cols };
  st.diagramWait.set(key, { msg, boxes: [box] });
  st.diagramIds.set(msg.id, key);
  send(msg);  // or once connected: opened() asks again
}

function gotDiagram(m) {
  const key = st.diagramIds.get(m.id);
  if (key === undefined) return;
  st.diagramIds.delete(m.id);
  const wait = st.diagramWait.get(key);
  st.diagramWait.delete(key);
  const done = Array.isArray(m.rows) ? { rows: m.rows } : { error: m.error || "not drawn" };
  if (st.diagrams.size >= 200) st.diagrams.clear();
  st.diagrams.set(key, done);
  if (wait) for (const box of wait.boxes) {
    if (box._diagramCols === wait.msg.cols) showDiagram(box, done);
  }
  if (st.atBottom) scrollToBottom();
}

// Keep the original text selectable, including the box-drawing characters.
// Paint the strokes on a single grid behind it. Font fallback, line spacing
// and rounding at fractional zoom can no longer move the ends of the lines.
// A run's ink says what it is, then the colour it has if any: "b danger".
function diagramGrid(rows) {
  const grid = el("span", "d-grid");
  const borders = rows.map(row => row.map(([text, ink, n = text.length]) =>
    ink[0] === "b" ? text : " ".repeat(n)).join(""));
  const width = Math.max(...borders.map(line => line.length)) * diagramCell;
  const art = svg("svg", { viewBox: `0 0 ${width} ${rows.length * 16}`, width: "100%", height: "100%",
                           preserveAspectRatio: "none", "aria-hidden": "true" });
  grid.append(art);
  const paths = new Map();
  const stroke = (kind, role, d) => paths.set(`${kind} ${role}`, (paths.get(`${kind} ${role}`) || "") + d);
  const arrows = {
    "▼": "m-4 4h8l-4 9z", "▲": "m-4 -4h8l-4 -9z",
    "▶": "m-1 -4v8l7 -4z", "◀": "m1 -4v8l-7 -4z",
  };
  function wire(col, row, ch, role) {
    const cx = col * 8 + 4, cy = row * 16 + 8, m = `M${cx} ${cy}`;
    const up = borders[row - 1]?.[col], down = borders[row + 1]?.[col];
    const left = borders[row][col - 1], right = borders[row][col + 1];
    // Extend stems to the middle of the adjacent border cell.
    const top = "─═".includes(up) ? 16 : 8, bottom = "─═".includes(down) ? 16 : 8;
    const l = "│║".includes(left) ? 8 : 4, r = "│║".includes(right) ? 8 : 4;
    if (arrows[ch]) {
      stroke("arrow", role, m + arrows[ch]);
      stroke("line", role, m + ({ "▼": `m0 4v-${4 + top}`, "▲": `m0 -4v${4 + bottom}`,
        "▶": `m-1 0h${1 - l}`, "◀": `m1 0h${r - 1}` })[ch]);
    } else if ("─━┄╌│┃┆╎".includes(ch)) {
      const kind = "━┃".includes(ch) ? "heavy" : "┄┆".includes(ch) ? "dash" : "╌╎".includes(ch) ? "frame" : "line";
      stroke(kind, role, m + ("─━┄╌".includes(ch) ? `m-${l} 0h${l + r}` : `m0 -${top}v${top + bottom}`));
    } else if (ch === "╪") {
      // A gap under the horizontal line distinguishes a crossing from a join.
      stroke("line", role, m + "m-4 0h8" + m + "m0 -8v5m0 6v5");
    } else {
      if ("├┤┬┴┼".includes(ch)) art.append(svg("circle", { cx, cy, r: 2.4, class: `joint ${role}`.trim() }));
      if ("└┘├┤┴┼".includes(ch)) stroke("line", role, m + "v-8");
      if ("┌┐├┤┬┼".includes(ch)) stroke("line", role, m + "v8");
      if ("┐┘┤┬┴┼".includes(ch)) stroke("line", role, m + "h-4");
      if ("┌└├┬┴┼".includes(ch)) stroke("line", role, m + "h4");
    }
  }
  rows.forEach((row, i) => {
    if (i) grid.append("\n");
    let col = 0;
    for (const [text, ink, n = text.length] of row) {
      const span = el("span", `d-${ink}`, text), part = ink[0], role = ink.slice(2);
      span.style.width = n * diagramCell + "px";
      grid.append(span);
      if (part === "l") {
        for (let k = 0; k < n; k++) wire(col + k, i, text[k], role);
      } else if (part === "b" && "┌╭╔".includes(text[0])) {
        // The entire top border is one run. Follow its left side to the
        // bottom corner, so wrapped labels and taller nodes work too.
        let end = i + 1;
        while ("│║".includes(borders[end]?.[col])) end++;
        const x = col * 8 + 4, y = i * 16 + 8, w = (n - 1) * 8, h = (end - i) * 16;
        art.append(svg("rect", { x, y, width: w, height: h, rx: text[0] === "╭" ? 12 : 2, class: `node ${role}`.trim() }));
        if (text[0] === "╔") art.append(svg("rect", { x: x + 3, y: y + 3, width: w - 6, height: h - 6, class: `decision ${role}`.trim() }));
      }
      col += n;
    }
  });
  // Heads over lines, and what has a colour over what has none.
  for (const kind of ["line", "heavy", "dash", "frame", "arrow"])
    for (const role of ["", ...ROLES]) {
      const d = paths.get(`${kind} ${role}`);
      if (d) art.append(svg("path", { d, class: `${kind} ${role}`.trim() }));
    }
  return grid;
}

// The drawing in place of the source, which a button brings back.
function showDiagram(box, done) {
  const source = box.querySelector("pre.block");
  if (!done.rows || !source) return;
  const previous = box.querySelector("pre.diagram");
  if (previous) {
    // Keep the user's choice of source or drawing across a resize.
    previous.replaceChildren(diagramGrid(done.rows));
    return;
  }
  const pre = el("pre", "diagram");
  pre.setAttribute("role", "img");
  pre.setAttribute("aria-label", "diagram");
  pre.append(diagramGrid(done.rows));
  source.hidden = true;
  source.after(pre);
  const toggle = el("button", "", "Source");
  toggle.type = "button";
  toggle.onclick = () => {
    const drawing = !pre.hidden;
    pre.hidden = drawing;
    source.hidden = !drawing;
    toggle.textContent = drawing ? "Diagram" : "Source";
  };
  box.querySelector(".code-tools").prepend(toggle);
}

// ------------------------------------------------------------------- charts

const SVGNS = "http://www.w3.org/2000/svg";
const svg = (tag, attrs, text) => {
  const e = document.createElementNS(SVGNS, tag);
  for (const k in attrs) e.setAttribute(k, attrs[k]);
  if (text !== undefined) e.textContent = text;
  return e;
};
// Colours by what they are for, in diagrams and charts: each theme has its own
// (--c-danger). The list, and the other names, are views/palette.h's.
const ROLES = ["primary", "secondary", "tertiary", "success", "warning", "danger", "muted"];
const ROLE_ALIAS = { info: "secondary", ok: "success", warn: "warning", error: "danger" };
// What an agent gave as a colour: a role, or a CSS colour as it is.
function cssColour(c) {
  if (typeof c !== "string") return null;
  const name = c.trim().toLowerCase(), role = ROLES.includes(name) ? name : Object.hasOwn(ROLE_ALIAS, name) ? ROLE_ALIAS[name] : "";
  return role ? `var(--c-${role})` : CSS.supports("color", name) ? name : null;
}
const PALETTE = ["#2d6cb5", "#d9822b", "#3d8b4f", "#b23b3b", "#7b5ea7", "#2a9d9d", "#a67c00", "#d6578c"];

function niceTicks(lo, hi, n) {
  if (!(hi > lo)) { hi = lo + 1; }
  const step0 = (hi - lo) / n, mag = Math.pow(10, Math.floor(Math.log10(step0)));
  const step = [1, 2, 5, 10].map((k) => k * mag).find((v) => v >= step0) || mag * 10;
  const out = [];
  for (let v = Math.ceil(lo / step) * step; v <= hi + step * 1e-9; v += step) out.push(+v.toPrecision(12));
  return out;
}
// A log axis's: the whole powers of its base, or every so many of them. Where
// it covers fewer than two, round numbers.
function logTicks(lo, hi, n, base) {
  const at = base === 2 ? Math.log2 : Math.log10;
  const a = Math.ceil(at(lo) - 1e-9), b = Math.floor(at(hi) + 1e-9), every = Math.max(1, Math.ceil((b - a + 1) / n));
  const out = [];
  for (let e = a; e <= b; e += every) out.push(base ** e);
  return out.length > 1 ? out : niceTicks(lo, hi, n);
}
const clipped = (s, n) => (s.length > n ? s.slice(0, n - 1) + "…" : s);
// A number read for itself, such as a count or a year: whole ones in full.
const valueLabel = (v) => (Number.isInteger(v) && Math.abs(v) < 1e6 ? String(v) : String(+v.toPrecision(3)));
// 0 to 1 on viridis, as the terminal has it, and black or white to write on it.
function viridis(t) {
  const stops = [[68, 1, 84], [59, 82, 139], [33, 145, 140], [94, 201, 98], [253, 231, 37]];
  const k = Math.min(3, Math.floor(t * 4)), rgb = stops[k].map((c, i) => Math.round(c + (stops[k + 1][i] - c) * (t * 4 - k)));
  const [r, g, b] = rgb.map((c) => (c / 255 <= 0.04045 ? c / 255 / 12.92 : ((c / 255 + 0.055) / 1.055) ** 2.4));
  return { fill: `rgb(${rgb})`, ink: 0.2126 * r + 0.7152 * g + 0.0722 * b > 0.179 ? "#000" : "#fff" };
}
const fmt = (v) => (Math.abs(v) >= 1e5 || (v !== 0 && Math.abs(v) < 1e-3) ? v.toExponential(1) : String(+v.toPrecision(4)));

function chartNode(code) {
  let spec;
  try { spec = JSON.parse(code); } catch (_) { return null; }
  if (!spec || typeof spec !== "object") return null;
  const box = el("div", "chart");
  if (Array.isArray(spec.subplots)) {
    const cols = Math.max(1, Math.min(4, spec.columns | 0 || 1));
    box.style.display = "grid";
    box.style.gridTemplateColumns = `repeat(${cols}, minmax(0, 1fr))`;
    for (const sp of spec.subplots) box.append(chartOne(sp));
  } else box.append(chartOne(spec));
  return box;
}

function chartOne(spec) {
  const wrap = el("div", "chart-one");
  if (spec.title) wrap.append(el("div", "chart-title", String(spec.title)));
  if (spec.file) { wrap.append(el("div", "dim-note", `Chart of ${spec.file}: drawn from a file in the terminal view.`)); return wrap; }
  const W = Math.max(280, Math.min(560, ($("events").clientWidth || 560) - 4)), H = Math.max(120, Math.min(480, (spec.height | 0 || 12) * 20)), L = 48, R = 12, T = 8, B = spec.xlabel ? 34 : 30;
  const root = svg("svg", { viewBox: `0 0 ${W} ${H}`, class: "chart-svg", role: "img", "aria-label": spec.title || "chart" });
  const type = spec.type || "line";
  const nums = (a) => (Array.isArray(a) ? a.map((v) => (v === null ? NaN : Number(v))) : []);  // null: a gap
  const finite = (a) => a.filter(Number.isFinite);
  const small = (x, y, text, anchor = "middle") => svg("text", { x, y, "text-anchor": anchor, "font-size": 11, fill: "currentColor", "fill-opacity": ".7" }, text);
  // `x`: no ticks on it (null), names for 0, 1, 2…, or the base of its
  // logarithm (0: not a log axis).
  const frame = (xlo, xhi, ylo, yhi, x) => {
    const names = Array.isArray(x) ? x : null, base = !names && xlo > 0 ? x : 0;
    const along = base ? Math.log10 : (v) => v;
    const X = (v) => L + ((along(v) - along(xlo)) / (along(xhi) - along(xlo) || 1)) * (W - L - R);
    const logy = spec.log_y && ylo > 0;
    const Y = (v) => T + (1 - ((logy ? Math.log10(v) : v) - (logy ? Math.log10(ylo) : ylo)) / ((logy ? Math.log10(yhi) - Math.log10(ylo) : yhi - ylo) || 1)) * (H - T - B);
    for (const t of logy ? logTicks(ylo, yhi, 6, 10) : niceTicks(ylo, yhi, 4)) {
      if (t < ylo || t > yhi) continue;
      root.append(svg("line", { x1: L, x2: W - R, y1: Y(t), y2: Y(t), stroke: "currentColor", "stroke-opacity": ".12" }));
      root.append(small(L - 6, Y(t) + 4, fmt(t), "end"));
    }
    if (names) {
      // Every one, or as many as have room.
      const widest = Math.max(1, ...names.map((t) => Math.min(t.length, 14))) * 6.5 + 10;
      const every = Math.max(1, Math.ceil(((xhi - xlo) * widest) / (W - L - R)));
      for (let i = Math.ceil(xlo); i <= xhi; i += every) if (names[i]) {
        const t = clipped(names[i], 14), half = t.length * 3.25;
        root.append(small(Math.min(X(i), W - half), H - B + 15, t));
      }
    } else if (x !== null) for (const t of base ? logTicks(xlo, xhi, 7, base) : niceTicks(xlo, xhi, 5)) {
      const slack = (xhi - xlo) * 1e-9;  // a power of ten can be off by a rounding
      if (t < xlo - slack || t > xhi + slack) continue;
      root.append(small(X(t), H - B + 15, fmt(t)));
    }
    root.append(svg("line", { x1: L, x2: L, y1: T, y2: H - B, stroke: "currentColor", "stroke-opacity": ".4" }));
    if (!logy && ylo < 0 && yhi > 0) root.append(svg("line", { x1: L, x2: W - R, y1: Y(0), y2: Y(0), class: "zero", stroke: "currentColor", "stroke-opacity": ".5" }));
    root.append(svg("line", { x1: L, x2: W - R, y1: H - B, y2: H - B, stroke: "currentColor", "stroke-opacity": ".4" }));
    if (spec.xlabel) root.append(svg("text", { x: (L + W - R) / 2, y: H - 4, "text-anchor": "middle", "font-size": 11, fill: "currentColor" }, spec.xlabel + (base ? " (log)" : "")));
    if (spec.ylabel) root.append(svg("text", { x: 4, y: T + 8, "font-size": 11, fill: "currentColor" }, String(spec.ylabel)));
    return { X, Y };
  };
  // One series may be given bare, as "y" or "values". The chart's own colours
  // go to a lone series (a bar each), or one to each of several.
  const bare = spec.y || spec.values || spec.data, list = (c) => (c ? [].concat(c) : []);
  const given = (Array.isArray(spec.series) ? spec.series : Array.isArray(bare) ? [bare] : []).map((s) => (Array.isArray(s) ? { y: s } : s || {}));
  const shared = list(spec.color || spec.colors);
  const series = given.map((s, k) => {
    const own = list(s.color || s.colors);
    return { name: s.name || "", y: nums(s.y || s.values || s.data), x: s.x ? nums(s.x) : null,
             colours: own.length ? own : given.length === 1 ? shared : shared.slice(k, k + 1) };
  });
  // Text for x, unless all of it is numbers.
  const isText = (v) => typeof v === "string" && (!v.trim() || Number.isNaN(Number(v)));
  const xText = Array.isArray(spec.x) && spec.x.every((v) => typeof v === "string") && spec.x.some(isText) ? spec.x : null;
  const colour = (k, i = 0) => cssColour(series[k].colours[series[k].colours.length === 1 ? 0 : i]) || PALETTE[k % PALETTE.length];
  let legend = series.length > 1;
  if (type === "heatmap" && Array.isArray(spec.z)) {
    const z = spec.z.map(nums), rows = z.length, cols = Math.max(1, ...z.map((r) => r.length));
    const flat = finite(z.flat());
    if (!flat.length) return wrap;
    const lo = flat.reduce((a, b) => Math.min(a, b)), hi = flat.reduce((a, b) => Math.max(a, b));
    const across = (spec.labels || spec.xlabels || []).map(String), down = (spec.ylabels || []).map(String);
    const left = Math.min(W / 3, Math.max(R, ...down.map((t) => t.length * 6.5 + 10))), top = spec.ylabel ? 20 : T, below = (across.length ? 18 : 4) + (spec.xlabel ? 16 : 0);
    // As tall as the rows' values need, when those fit across.
    const cw = (W - left - R) / cols, wide = Math.max(...flat.map((v) => valueLabel(v).length)) * 6.5 + 6;
    const values = spec.show_values !== false && wide <= cw && rows <= 60;
    const tall = values ? Math.max(Math.min(H, rows * 40 + top + below), rows * 18 + top + below) : H, ch = (tall - top - below) / rows;
    root.setAttribute("viewBox", `0 0 ${W} ${tall}`);
    z.forEach((r, i) => r.forEach((v, j) => {
      if (!Number.isFinite(v)) return;
      const c = viridis(hi > lo ? (v - lo) / (hi - lo) : 0.5);
      root.append(svg("rect", { x: left + j * cw, y: top + i * ch, width: cw + .5, height: ch + .5, fill: c.fill }));
      if (values) root.append(svg("text", { x: left + (j + .5) * cw, y: top + (i + .5) * ch + 4, class: "value", "text-anchor": "middle", "font-size": 11, fill: c.ink }, valueLabel(v)));
    }));
    root.append(svg("rect", { x: left, y: top, width: W - left - R, height: tall - top - below, fill: "none", stroke: "currentColor", "stroke-opacity": ".4" }));
    // Labels: every row and column, or as many as have room.
    const fit = Math.floor(cw / 6.5), skip = fit >= 3 ? 1 : Math.ceil(30 / cw), step = Math.max(1, Math.ceil(12 / ch));
    for (let j = 0; j < Math.min(cols, across.length); j += skip) root.append(small(left + (j + .5) * cw, tall - below + 14, clipped(across[j], Math.max(4, fit))));
    for (let i = 0; i < Math.min(rows, down.length); i += step) root.append(small(left - 6, top + (i + .5) * ch + 4, clipped(down[i], Math.floor((left - 8) / 6.5)), "end"));
    if (spec.xlabel) root.append(small((left + W - R) / 2, tall - 4, String(spec.xlabel)));
    if (spec.ylabel) root.append(small(4, 12, String(spec.ylabel), "start"));
    if (!values) wrap.append(el("div", "dim-note", `${fmt(lo)} → ${fmt(hi)}`));
    legend = false;
  } else if (type === "bar") {
    const labels = (spec.labels || xText || (Array.isArray(spec.x) ? spec.x.map((v) => (v === null ? "" : valueLabel(Number(v)))) : [])).map(String), all = finite(series.flatMap((s) => s.y));
    const hi = Math.max(0, ...all), lo = Math.min(0, ...all), n = Math.max(labels.length, ...series.map((s) => s.y.length), 1);
    const { Y } = frame(0, n, lo, hi === lo ? lo + 1 : hi, null);
    const slot = (W - L - R) / n, bw = slot * 0.8 / Math.max(1, series.length);
    series.forEach((s, k) => s.y.forEach((v, i) => {
      if (!Number.isFinite(v)) return;
      root.append(svg("rect", { x: L + i * slot + slot * 0.1 + k * bw, y: Math.min(Y(v), Y(0)), width: bw, height: Math.abs(Y(v) - Y(0)), fill: colour(k, i) }));
    }));
    labels.slice(0, n).forEach((t, i) => root.append(small(L + (i + .5) * slot, H - B + 15, clipped(t, 12))));
  } else if (type === "hist") {
    // Counted along the axis: on a log one, bins as wide as each other there.
    const along = spec.log_x ? Math.log10 : (x) => x, back = spec.log_x ? (x) => 10 ** x : (x) => x;
    const v = finite(series.flatMap((s) => s.y).map(along));
    if (!v.length) return wrap;
    const lo = Math.min(...v), hi = Math.max(...v), bins = spec.bins > 0 ? Math.min(200, Math.ceil(spec.bins)) : Math.max(5, Math.min(40, Math.ceil(Math.sqrt(v.length) * 1.5)));
    const counts = new Array(bins).fill(0);
    for (const x of v) counts[Math.min(bins - 1, Math.floor(((x - lo) / (hi - lo || 1)) * bins))]++;
    const { X, Y } = frame(back(lo), back(hi === lo ? lo + 1 : hi), 0, Math.max(...counts), spec.log_x ? 10 : 0);
    counts.forEach((c, i) => root.append(svg("rect", { x: X(back(lo + (i / bins) * (hi - lo))), y: Y(c), width: (W - L - R) / bins - 1, height: H - B - Y(c), fill: colour(0, i) })));
    legend = false;
  } else {
    // line, scatter, spark: the series against x, or their index.
    const sharedX = xText ? [] : nums(spec.x);
    const numbered = sharedX.length > 0 || series.some((s) => s.x && s.x.length);
    const names = numbered ? null : xText || (Array.isArray(spec.labels) ? spec.labels.map(String) : null);
    const logx = spec.log_x && !names;
    const pts = series.map((s) => s.y.map((y, i) => [s.x && s.x.length > i ? s.x[i] : (sharedX.length > i ? sharedX[i] : i), y]));
    const shown = ([x, y]) => Number.isFinite(x) && Number.isFinite(y) && (!spec.log_y || y > 0) && (!logx || x > 0);
    const xs = pts.flat().filter(shown).map((p) => p[0]), ys = pts.flat().filter(shown).map((p) => p[1]);
    if (!xs.length || !ys.length) return wrap;
    const ylo = Math.min(...ys), yhi = Math.max(...ys);
    // Doublings (batch sizes, thread counts) are ticked as such.
    const base = !logx ? 0 : numbered && new Set(xs).size > 1 && xs.every((x) => Number.isInteger(Math.log2(x))) ? 2 : 10;
    const { X, Y } = frame(Math.min(...xs), Math.max(...xs), ylo, yhi === ylo ? ylo + 1 : yhi, names || base);
    pts.forEach((p, k) => {
      const color = colour(k);
      // A line for each stretch between gaps; a point alone in one is a dot.
      const runs = [[]];
      for (const q of p) if (shown(q)) runs[runs.length - 1].push(q); else runs.push([]);
      for (const run of runs) {
        if (type === "scatter" || run.length === 1) for (const q of run) root.append(svg("circle", { cx: X(q[0]), cy: Y(q[1]), r: 2.6, fill: color }));
        else if (run.length) root.append(svg("polyline", { points: run.map((q) => `${X(q[0])},${Y(q[1])}`).join(" "), fill: "none", stroke: color, "stroke-width": 1.8, "stroke-linejoin": "round" }));
      }
    });
  }
  wrap.append(root);
  if (legend) {
    const lg = el("div", "chart-legend");
    series.forEach((s, k) => {
      const item = el("span", "key", s.name || `series ${k + 1}`);
      item.style.setProperty("--c", colour(k));
      lg.append(item);
    });
    wrap.append(lg);
  }
  return wrap;
}

// ------------------------------------------------------------------- events

// Minimal, normal or full: how much of the work shows. Minimal keeps the
// conversation and folds every run of steps to its line; normal opens short
// runs; full opens everything, thinking and tool output too.
function applyView(root) {
  const view = st.view;
  const scope = root || $("events");
  for (const g of scope.querySelectorAll("details.tools")) {
    const calls = g.querySelectorAll("details.tool").length;
    g.open = view === "full" || (view === "normal" && (calls <= 4 || !!g.querySelector(".running")));
    if (g.querySelector(".running") && view !== "minimal") g.open = true;
  }
  for (const d of scope.querySelectorAll("details.tool")) if (view === "full") d.open = true; else if (!d.classList.contains("failed")) d.open = false;
  for (const d of scope.querySelectorAll("details.thinking")) d.open = view === "full";
  $("events").dataset.view = view;
}

function setView(v) {
  st.view = v;
  store.set("view", v);
  for (const b of document.querySelectorAll("#views button")) b.setAttribute("aria-pressed", String(b.dataset.view === v));
  applyView();
}

// What a call does, whatever its agent calls it, with its icon and how it is counted.
const TOOL_KINDS = {
  command: ["$", "command", "commands", "bash exec exec_command shell local_shell run_command powershell"],
  edit: ["✎", "file edit", "file edits", "edit write multiedit notebookedit apply_patch edit_file write_file write_to_file replace replace_file_content"],
  read: ["≡", "file read", "file reads", "read read_file view_file view_image notebookread"],
  search: ["⌕", "search", "searches", "grep glob find ls list_dir grep_search codebase_search"],
  web: ["↗", "web lookup", "web lookups", "webfetch websearch web_search search_web fetch read_url_content"],
  agent: ["◈", "subagent", "subagents", "task agent spawn_agent"],
  plan: ["☑", "plan update", "plan updates", "todowrite todo update_plan"],
  other: ["·", "other", "others", ""],
};
const KIND_OF = new Map(Object.entries(TOOL_KINDS).flatMap(([kind, [, , , names]]) => names.split(" ").filter(Boolean).map((n) => [n, kind])));
const kindOf = (name) => KIND_OF.get((name || "").toLowerCase()) || "other";

function notice(text, bad, detail) {
  if (bad && detail) {
    const d = el("details", "ev notice bad translation-warning");
    d.append(el("summary", "", text), markdown(detail));
    return d;
  }
  const d = el("div", "ev notice" + (bad ? " bad" : ""));
  d.append(el("span", "", text));
  return d;
}

function toolCall(ev) {
  const d = el("details", "tool");
  d.dataset.at = String(ev.at);
  const sum = el("summary");
  const kind = kindOf(ev.name);
  d.kind = kind;
  sum.append(el("span", "ico", TOOL_KINDS[kind][0]), el("span", "name", ev.name || "tool"));
  // As the Work panel names a command: by what it runs, not where it went first.
  const what = ev.summary || "", short = kind === "command" ? what.replace(/^cd\s+("[^"]*"|'[^']*'|\S+)\s*(&&|;)\s*(?=\S)/, "") : what;
  sum.append(el("span", "sum", short), el("span", "st"));
  if (short !== what) sum.title = what;
  d.append(sum);
  if (ev.detail) d.append(kind === "edit" ? diffNode(ev.detail) : el("pre", "detail block", ev.detail));
  if (ev.tool) {
    st.calls.set(ev.tool, d);
    st.running.add(d);
    d.classList.add("running");
  }
  return d;
}

// An edit's lines, those taken out and put in coloured: a node per run of
// lines alike, not per line.
function diffNode(text) {
  const pre = el("pre", "detail block");
  if (!/^[+-]/m.test(text)) { pre.textContent = text; return pre; }
  let run = "", cls = "";
  const flush = () => { if (run) pre.append(cls ? el("span", cls, run) : run); run = ""; };
  for (const line of text.split(/(?<=\n)/)) {
    const c = line[0] === "+" ? "add" : line[0] === "-" ? "del" : "";
    if (c !== cls) { flush(); cls = c; }
    run += line;
  }
  flush();
  return pre;
}

// A run of tool calls is one group, folded to a line that says what it was:
// "3 commands, 1 file edit · 1 failed". One mico has no word for is a tool call.
function groupHeader(g) {
  const { failed, running, kinds } = g._counts;
  const what = Object.keys(TOOL_KINDS).filter((k) => kinds[k] && k !== "other").map((k) => `${kinds[k]} ${TOOL_KINDS[k][kinds[k] === 1 ? 1 : 2]}`);
  if (kinds.other) what.push(`${kinds.other} ${what.length ? "other " : ""}tool call${kinds.other === 1 ? "" : "s"}`);
  const sum = g.firstChild;
  sum.replaceChildren(el("span", "kinds", what.join(", ")));
  if (running) sum.append(el("span", "flag run", ` · ${running} running`));
  if (failed) sum.append(el("span", "flag bad", ` · ${failed} failed`));
}

function countCall(g, kind, by = 1) {
  g._counts.kinds[kind] = (g._counts.kinds[kind] || 0) + by;
}

// The agent's task list as a call left it: a line each, "# phase" or
// "[ ] to do", "[>] being done", "[x] done", "[-] dropped".
function todoNode(ev) {
  const n = el("div", "ev todo");
  const lines = (ev.text || "").split("\n");
  // A phase is named only when there is more than one.
  const phased = lines.filter((l) => l.startsWith("# ")).length > 1;
  let ul = null;
  for (const line of lines) {
    const m = /^\[([ >x-])\] (.*)$/.exec(line);
    if (m) {
      if (!ul) { ul = el("ul"); n.append(ul); }
      const li = el("li", m[1] === "x" ? "done" : m[1] === ">" ? "doing" : m[1] === "-" ? "dropped" : "");
      li.append(el("span", "mark", m[1] === "x" ? "\u2611" : m[1] === ">" ? "\u25D0" : m[1] === "-" ? "\u2612" : "\u2610"));
      li.append(el("span", "what", m[2]));
      ul.append(li);
    } else if (phased && line.startsWith("# ")) {
      n.append(el("div", "phase", line.slice(2)));
      ul = null;
    }
  }
  return n.childElementCount ? n : null;
}

function thinkingNode(ev) {
  const n = el("details", "ev thinking");
  n.append(el("summary", "", "Thinking"), el("div", "body", ev.text || ""));
  return n;
}

function newGroup() {
  const g = el("details", "ev tools");
  g._counts = { running: 0, failed: 0, kinds: {} };
  g.open = true;
  g.append(el("summary"), el("div", "tools-body"));
  return g;
}

function toolResult(ev, groups) {
  const call = ev.tool && st.calls.get(ev.tool);
  const text = ev.text || "";
  if (!call) {
    const d = el("details", "tool" + (ev.ok === false ? " failed" : " ok"));
    const sum = el("summary");
    sum.append(el("span", "ico", "·"), el("span", "name", "result"), el("span", "sum", text.split("\n")[0].slice(0, 120)), el("span", "st"));
    d.append(sum, el("pre", "out block", text || "(no output)"));
    return { node: d, standalone: true };
  }
  if (call.classList.contains("question")) {
    call.classList.remove("waiting");
    for (const x of call.querySelectorAll(".hint, .submit, .multi")) x.remove();
    for (const ul of call.querySelectorAll("ul.pick")) ul.classList.remove("pick");
    call.querySelector(".badge").textContent = "Question · answered";
    if (text) call.append(el("div", "answer", text));
    return { node: null };
  }
  const g = call.closest("details.tools");
  if (g) {
    g._counts.running -= Number(call.classList.contains("running"));
    g._counts.failed += Number(ev.ok === false) - Number(call.classList.contains("failed"));
    groups.add(g);
  }
  st.running.delete(call);
  call.classList.remove("running", "ok", "failed");
  call.classList.add(ev.ok === false ? "failed" : "ok");
  const out = el("pre", "out block" + (ev.ok === false ? " err" : ""), text || "(no output)");
  call.append(out);
  if (ev.ok === false) call.open = true;
  return { node: null };
}

function questionNode(ev) {
  const d = el("div", "ev question");
  d.append(el("div", "badge", "Question"));
  let qs = [];
  try { qs = JSON.parse(ev.detail || "[]"); } catch (_) { qs = []; }
  d._q = { tool: ev.tool, qs: [], lists: [] };
  if (!Array.isArray(qs) || !qs.length) {
    d.append(el("div", "q", ev.text || "A question"));
  } else {
    for (const q of qs) {
      const head = el("div", "q");
      if (q.header) head.append(el("span", "qh", q.header));
      head.append(document.createTextNode(q.question || q.title || ""));
      d.append(head);
      const ul = el("ul");
      for (const o of q.options || []) {
        const li = el("li");
        li.append(document.createTextNode(typeof o === "string" ? o : o.label || ""));
        if (o && o.description) li.append(el("span", "d", o.description));
        ul.append(li);
      }
      d._q.qs.push({ multi: !!q.multiSelect, picked: new Set() });
      d._q.lists.push(ul);
      d.append(ul);
    }
  }
  if (ev.tool) {
    st.calls.set(ev.tool, d);
    if (st.waiting.has(ev.tool)) markWaiting(d);
    else if (st.optional.has(ev.tool)) markOptional(d);
  }
  return d;
}

// A question waiting on you: its options become buttons, and Send answers it
// the way mico's terminal card does.
function markWaiting(d) {
  d.classList.add("waiting");
  d.querySelector(".badge").textContent = "Question · waiting for you";
  const hint = d.querySelector(".hint");
  if (hint) hint.remove();
  const q = d._q;
  if (!q || !q.qs.length || d.querySelector(".submit")) return;
  q.qs.forEach((spec, qi) => {
    const ul = q.lists[qi];
    ul.classList.add("pick");
    [...ul.children].forEach((li, oi) => {
      li.tabIndex = 0;
      li.setAttribute("role", spec.multi ? "checkbox" : "radio");
      const toggle = () => {
        if (!spec.multi) { spec.picked.clear(); for (const x of ul.children) x.classList.remove("sel"); }
        if (spec.picked.has(oi)) { spec.picked.delete(oi); li.classList.remove("sel"); }
        else { spec.picked.add(oi); li.classList.add("sel"); }
        li.setAttribute("aria-checked", String(spec.picked.has(oi)));
        send.disabled = !q.qs.every((s) => s.picked.size > 0);
      };
      li.onclick = toggle;
      li.onkeydown = (e) => { if (e.key === " " || e.key === "Enter") { e.preventDefault(); toggle(); } };
    });
    if (spec.multi) ul.before(el("div", "multi", "Choose any"));
  });
  const send = el("button", "submit primary", "Send answer");
  send.type = "button";
  send.disabled = true;
  send.onclick = () => {
    const a = liveAgent();
    if (!a) return;
    send.disabled = true;
    command({ type: "answer", key: a.key, tool: q.tool, chosen: q.qs.map((s) => [...s.picked].sort((x, y) => x - y)) }, () => {
      send.textContent = "Answer sent…";
      for (const ul of q.lists) ul.classList.remove("pick");
    });
    // A refused answer leaves the question up: let it be sent again.
    setTimeout(() => { if (d.classList.contains("waiting")) send.disabled = !q.qs.every((s) => s.picked.size > 0); }, 2500);
  };
  d.append(send);
}

// Answered with a message, not through the agent's menu (codex's optional questions).
function markOptional(d) {
  d.classList.add("waiting");
  d.querySelector(".badge").textContent = "Question · reply with a message";
  if (!d.querySelector(".hint")) d.append(el("div", "hint", "Type your reply below."));
}

// Builds the nodes for a batch of events. `last` is the group the page ends in,
// which a following tool call joins. A run of work is one group: thinking, a
// passing notice or a result without its call goes inside the group it falls
// in, so a run that thinks between its calls still folds to one line.
function buildEvents(events, last) {
  const frag = document.createDocumentFragment();
  const groups = new Set();
  let group = last || null;
  let visible = 0;
  const join = (node) => {
    if (!group) { group = newGroup(); frag.append(group); }
    group.querySelector(".tools-body").append(node);
    groups.add(group);
  };
  for (const ev of events) {
    if (ev.k === "tool_call") {
      const call = toolCall(ev);
      join(call);
      countCall(group, call.kind);
      group._counts.running += Number(call.classList.contains("running"));
      visible++;
      continue;
    }
    if (ev.k === "tool_result") {
      const r = toolResult(ev, groups);
      if (r.node) {
        join(r.node);
        countCall(group, "other");
        group._counts.failed += Number(ev.ok === false);
        visible++;
      }
      continue;
    }
    if (ev.k === "turn_end" || ev.k === "meta" || ev.k === "queue_add" || ev.k === "queue_take") continue;
    if (ev.k === "assistant" && !(ev.text || "").trim()) continue;
    // A task list goes under the call that set it, whichever of the calls
    // made with it the answer came after.
    if (ev.k === "todo") {
      const n = todoNode(ev);
      const call = ev.tool && st.calls.get(ev.tool);
      if (n && call) call.after(n);
      else if (n && group) group.querySelector(".tools-body").append(n);
      else if (n) frag.append(n);
      visible += Number(!!n);
      continue;
    }
    if (group && (ev.k === "thinking" || ((ev.k === "notice" || ev.k === "task") && ev.ok !== false))) {
      const n = ev.k === "thinking" ? thinkingNode(ev) : notice(ev.text || "", false, ev.detail);
      group.querySelector(".tools-body").append(n);
      visible++;
      continue;
    }
    group = null;
    let n = null;
    switch (ev.k) {
      case "user": {
        n = el("div", "ev user");
        n.append(el("div", "bubble", ev.text || ""));
        break;
      }
      case "assistant": {
        n = el("div", "ev assistant");
        n.append(markdown(ev.text || ""));
        break;
      }
      case "thinking": n = thinkingNode(ev); break;
      case "question": n = questionNode(ev); break;
      case "notice": case "task": n = notice(ev.text || "", ev.ok === false, ev.detail); break;
      case "peer": {
        n = el("div", "ev peer");
        n.append(el("div", "from", (ev.name || "agent") + (ev.summary ? " \u2192 " + ev.summary : "")));
        n.append(markdown(ev.text || ""));
        break;
      }
      case "chart": n = el("div", "ev assistant"); n.append(markdown(ev.text || "")); break;
      case "image": n = pictureNode(ev); break;
      default: break;
    }
    if (n) { frag.append(n); visible++; }
  }
  for (const g of groups) groupHeader(g);
  return { frag, visible };
}

function lastGroup() {
  const kids = $("events").children;
  const l = kids[kids.length - 1];
  return l && l.classList.contains("tools") ? l : null;
}

const box = () => $("chat");
function scrollToBottom() {
  if (st.scrollQueued) return;
  st.scrollQueued = true;
  requestAnimationFrame(() => {
    st.scrollQueued = false;
    box().scrollTop = box().scrollHeight;
  });
}

const eventId = (ev) => `${ev.at}:${ev.k}`;

// How many of a tail's events the page already shows, when it only goes on
// from them; -1 when it does not (nothing shown yet, too far ahead, or turns
// shown that the agent has since dropped).
function alreadyShown(events) {
  const seen = st.chat.seen;
  if (!seen || !seen.length || !events.length || events[0].at === undefined) return -1;
  const from = seen.indexOf(eventId(events[0]));
  const n = seen.length - from;
  if (from < 0 || n > events.length) return -1;
  for (let i = 0; i < n; i++) if (seen[from + i] !== eventId(events[i])) return -1;
  return n;
}

function addEvents(m) {
  // The rest of an opening's window, sent straight after its latest events:
  // held until those have been painted, so the end of the chat shows first.
  if (m.where === "older" && st.chat.rest) {
    st.chat.rest = false;
    const chat = st.chat;
    requestAnimationFrame(() => setTimeout(() => { if (st.chat === chat) addEvents(m); }, 0));
    return;
  }
  const list = $("events");
  const chat = box();
  const wasBottom = st.atBottom;
  const seen = st.chat.seen || (st.chat.seen = []);
  if (m.where === "tail") {
    // The chat opened again, by going back to it or after the connection was
    // lost: only what came since is new, and the page stays where it is.
    const shown = alreadyShown(m.events);
    if (shown >= 0) {
      for (const w of st.pics.values()) send(w.msg);
      st.chat.rest = st.loadingOlder = !!m.more;
      st.chat.kept = true;
      addEvents({ ...m, where: "newer", events: m.events.slice(shown) });
      $("older").hidden = st.chat.start || !!st.chat.rest;
      return;
    }
    list.replaceChildren(); st.calls.clear(); st.running.clear(); st.pics.clear();
    seen.length = 0;
    st.chat.kept = false;
  }
  if (m.where === "older" && st.chat.kept) {
    // The daemon's window starts over at each opening; the page may go further back.
    const top = Number(seen[0].split(":")[0]), known = new Set(seen);
    m = { ...m, start: m.start || st.chat.start,
          events: m.events.filter((ev) => ev.at < top || (ev.at === top && !known.has(eventId(ev)))) };
    if (!m.events.length) {
      const asked = st.askedOlder;
      st.chat.start = m.start;
      st.loadingOlder = st.askedOlder = false;
      $("older").hidden = m.start;
      if (asked && !m.start) loadOlder();  // nothing new in that slab: the next
      else if (st.jumpAfter) { st.jumpAfter = false; jumpTurn(-1); }
      return;
    }
  }
  if (m.where === "older") seen.unshift(...m.events.map(eventId));
  else for (const ev of m.events) seen.push(eventId(ev));
  if (m.where === "older") {
    const { frag } = buildEvents(m.events, null);
    // Long histories fold their long runs of tool calls; what is live stays open.
    for (const g of frag.querySelectorAll("details.tools")) {
      if (g.querySelectorAll("details.tool").length > 4 && !g.querySelector(".running")) g.open = false;
    }
    // Keep what is on screen where it is as history goes in above it.
    const top = chat.scrollTop;
    const before = chat.scrollHeight;
    applyView(frag);
    // A run cut in two by the slab's edge is still one group.
    const tail = frag.lastChild, head = list.firstElementChild;
    if (tail && head && tail.classList.contains("tools") && head.classList.contains("tools")) {
      head.querySelector(".tools-body").prepend(...tail.querySelector(".tools-body").childNodes);
      for (const k of ["running", "failed"]) head._counts[k] += tail._counts[k];
      for (const k in tail._counts.kinds) countCall(head, k, tail._counts.kinds[k]);
      groupHeader(head);
      tail.remove();
    }
    list.prepend(frag);
    // The browser may already have anchored the old content during layout.
    // Use the position captured before the prepend, rather than adding the
    // same height to an automatically adjusted scrollTop a second time.
    chat.scrollTop = top + chat.scrollHeight - before;
    st.loadingOlder = false;
    st.askedOlder = false;
    if (st.jumpAfter) { st.jumpAfter = false; jumpTurn(-1); }
  } else {
    const { frag, visible } = buildEvents(m.events, m.where === "newer" ? lastGroup() : null);
    if (m.where === "tail") {
      for (const g of frag.querySelectorAll("details.tools")) {
        if (g.querySelectorAll("details.tool").length > 4 && !g.querySelector(".running")) g.open = false;
      }
    }
    applyView(frag);
    list.append(frag);
    if (m.events.some((ev) => ev.k === "user" || ev.k === "queue_add")) outboxShown();
    if (m.where === "tail" || wasBottom) { scrollToBottom(); st.atBottom = true; }
    else if (visible) { st.unread += visible; showLatest(); }
  }
  if (m.where !== "newer") st.chat.start = m.start;
  if (m.where === "tail" && m.more) {
    // The rest is coming: no need to ask for it.
    st.chat.rest = true;
    st.loadingOlder = true;
  }
  $("older").hidden = st.chat.start || !!st.chat.rest;
  renderActivity(liveAgent());
  renderJump();
}

function showLatest() {
  const b = $("latest");
  b.hidden = false;
  setText(b, st.unread ? `↓ ${st.unread} new` : "Latest");
}

$("chat").addEventListener("scroll", () => {
  const c = box();
  // Away from the end only by going up: what grows below, a picture that has
  // just loaded, leaves the end further down without anyone having moved.
  if (c.scrollHeight - c.scrollTop - c.clientHeight < 80) st.atBottom = true;
  else if (c.scrollTop < st.lastTop - 2) st.atBottom = false;
  st.lastTop = c.scrollTop;
  $("jump").classList.toggle("up", !st.atBottom);
  if (st.atBottom) { st.unread = 0; $("latest").hidden = true; }
  else if (c.scrollHeight - c.scrollTop - c.clientHeight > 600) showLatest();
  // Reaching the top reads the next slab of history.
  if (c.scrollTop < 80 && st.chat && st.chat.path && !st.chat.start && !st.loadingOlder) loadOlder();
}, { passive: true });

$("latest").onclick = () => { scrollToBottom(); st.unread = 0; $("latest").hidden = true; };

function loadOlder() {
  if (!st.chat || !st.chat.path || st.loadingOlder) return;
  st.loadingOlder = true;
  st.askedOlder = true;
  send({ type: "older", path: st.chat.path });
  setTimeout(() => { st.loadingOlder = false; }, 4000);  // a lost answer must not stop it for good
}
$("older").onclick = loadOlder;

// From one of your messages to the one before or after it: a long chat is
// mostly the agent's work, and what you asked is how you find your way in it.
const turns = () => document.querySelectorAll("#events > .ev.user");
function renderJump() { $("jump").hidden = turns().length < 2; }
function jumpTurn(d) {
  const chat = box(), top = chat.getBoundingClientRect().top;
  const all = [...turns()], at = (n) => n.getBoundingClientRect().top - top;
  const to = d < 0 ? all.filter((n) => at(n) < 0).pop() : all.find((n) => at(n) > 24);
  if (to) { chat.scrollTop += at(to) - 12; return; }
  if (d > 0) return void $("latest").onclick();
  if (st.chat.start) chat.scrollTop = 0;
  else { st.jumpAfter = true; loadOlder(); }  // it is further back than what is loaded
}
$("jump-up").onclick = () => jumpTurn(-1);
$("jump-down").onclick = () => jumpTurn(1);

function applyState(m) {
  st.state = m.state || {};
  st.held = m.held || [];
  st.waiting = new Set(m.waiting || []);
  st.optional = new Set(m.optional || []);
  // Cards already drawn: waiting, or not any more.
  for (const [id, node] of st.calls)
    if (node.classList && node.classList.contains("question") && !node.querySelector(".answer")) {
      if (st.waiting.has(id)) markWaiting(node);
      else if (st.optional.has(id)) markOptional(node);
    }
  renderHead();
}

// -------------------------------------------------------------------- prompt

function sizePrompt() {
  const t = $("prompt-text");
  t.style.height = "auto";
  // Not laid out (on a phone, while the list is the screen): its one line until it is.
  if (t.scrollHeight) t.style.height = Math.min(t.scrollHeight, 200) + "px";
  renderSend();
}

// On a phone the header has no room for Interrupt: while the agent works and
// nothing is typed, the send button interrupts, as a phone's chat apps do.
function renderSend() {
  const b = $("send"), a = liveAgent();
  const typed = !!$("prompt-text").value.trim() || st.attached.length > 0;
  const halt = narrow.matches && !typed && !!a && a.status === "working";
  b.classList.toggle("halt", halt);
  b.textContent = halt ? "■" : "↑";
  b.setAttribute("aria-label", halt ? "Interrupt" : "Send");
  b.title = halt ? "Interrupt what it is doing" : "";
  b.disabled = !halt && !typed;
}

$("send").addEventListener("click", (e) => {
  if (!$("send").classList.contains("halt")) return;
  e.preventDefault();
  interruptAgent();
});

$("prompt-text").addEventListener("input", sizePrompt);

$("prompt").onsubmit = (e) => {
  e.preventDefault();
  const a = liveAgent();
  const text = $("prompt-text").value.trim();
  const sent = st.attached;
  if (!a || (!text && !sent.length)) return;
  if (sent.some((p) => p.busy)) { toast("Still preparing an image…"); return; }
  if (needsLink) { toast("This link no longer connects to mico.", true); return; }
  $("prompt-text").value = "";
  st.drafts.delete(chatId());
  st.attached = [];
  for (const p of sent) URL.revokeObjectURL(p.url);
  renderTray();
  sizePrompt();
  st.atBottom = true;
  sendMessage(a, text, sent.map((p) => p.data));
  scrollToBottom();
};

// -------------------------------------------------------------------- outbox

// A message stays here, under the chat, until mico says its agent has it. On a
// bad connection the message or the answer to it gets lost: it goes again when
// the connection is back, under the same id, which the daemon knows it by if
// it did arrive (api/client.h), so the agent never gets it twice. After a few
// tries, or too long a wait, it stops and asks: what was right to say then may
// not be now. A copy is in the browser's storage, for a phone that drops the
// page meanwhile.
const SEND_TRIES = 6;
const SEND_FOR = 10 * 60 * 1000;
const KEEP_FAILED = 7 * 24 * 3600 * 1000;
const OUT = "mico.out.";
// {id, text, images, at, title; key, run, agent, session, path: whom it is for;
//  state: wait | going | sent | failed, tries, next: not before, why, rid;
//  unsure: it went out, and whether it arrived was never heard}
const outbox = { list: [], timer: 0, sig: "" };

function keepMessage(m) {
  const { rid, next, ...copy } = m;
  try { localStorage.setItem(OUT + m.id, JSON.stringify(copy)); } catch (_) {
    // Pictures can be more than a browser stores: the text at least.
    try { localStorage.setItem(OUT + m.id, JSON.stringify({ ...copy, images: [], lost: m.images.length })); } catch (_) { /* private mode */ }
  }
}

function dropMessage(m) {
  outbox.list = outbox.list.filter((o) => o !== m);
  try { localStorage.removeItem(OUT + m.id); } catch (_) { /* private mode */ }
}

// What an earlier visit left unsent.
function loadOutbox() {
  let keys = [];
  try { keys = Object.keys(localStorage).filter((k) => k.startsWith(OUT)); } catch (_) { /* private mode */ }
  for (const k of keys) {
    try {
      const m = JSON.parse(localStorage.getItem(k));
      if (!(Date.now() - m.at < KEEP_FAILED)) { localStorage.removeItem(k); continue; }
      m.next = 0;
      if (m.state === "going") { m.state = "wait"; m.unsure = true; }
      if (m.lost) { m.state = "failed"; m.why = `attach its ${m.lost === 1 ? "picture" : m.lost + " pictures"} again.`; }
      outbox.list.push(m);
    } catch (_) { /* not one of ours */ }
  }
  outbox.list.sort((a, b) => a.at - b.at);
}

// Its agent, among those listed. A key is good only for the daemon process
// that gave it; a session's id is good for ever.
function targetOf(m) {
  return st.agents.find((a) => (m.run === st.run ? a.key === m.key : !!m.session && a.session_id === m.session));
}

function sendMessage(a, text, images) {
  const m = { id: randomId(), text, images, at: Date.now(), title: a.title || a.agent, tries: 0, next: 0, state: "wait", why: "" };
  aimMessage(m, a);
  outbox.list.push(m);
  keepMessage(m);
  flushOutbox();
}

function aimMessage(m, a) {
  Object.assign(m, { key: a.key, run: st.run, agent: a.agent, session: a.session_id || "", path: a.transcript || "" });
}

// Sends what can go now: to each agent one at a time, in the order written.
function flushOutbox() {
  clearTimeout(outbox.timer);
  const now = Date.now(), ahead = new Set();
  let wake = Infinity;
  for (const m of [...outbox.list]) {
    if (m.state !== "wait" && m.state !== "going") continue;
    const a = connected && st.listed ? targetOf(m) : null;
    const whom = a ? a.key : `${m.run} ${m.key}`;
    if (m.state === "going" || ahead.has(whom)) { ahead.add(whom); continue; }
    if (now - m.at > SEND_FOR) { failMessage(m, m.why || (m.hold ? "its agent was not free to take it." : "mico could not be reached.")); continue; }
    wake = Math.min(wake, m.at + SEND_FOR + 1000);
    ahead.add(whom);
    m.hold = "";
    if (!connected || !st.listed) continue;
    if (!a || (a.status === "exited" && !a.sleeping)) { ahead.delete(whom); failMessage(m, "its agent is not running."); continue; }
    // A new agent gets its session, then its transcript, a little later.
    if (m.session !== a.session_id || m.path !== a.transcript || m.run !== st.run) { aimMessage(m, a); keepMessage(m); }
    if (a.status === "exited") { m.hold = "Waiting for its agent to wake…"; continue; }
    // Typed now, it would go into the dialog.
    if (a.permission) { m.hold = "Waiting for your answer to the agent first."; continue; }
    if (m.next > now) { wake = Math.min(wake, m.next); continue; }
    const msg = { type: "send", rid: String(++st.rid), key: a.key, id: m.id, text: m.text };
    if (m.images.length) msg.images = m.images;
    if (!send(msg)) continue;
    m.rid = msg.rid;
    m.state = "going";
    m.tries++;
    keepMessage(m);
  }
  if (wake < Infinity) outbox.timer = setTimeout(flushOutbox, Math.max(wake - now, 100));
  renderOutbox();
}

function failMessage(m, why) {
  m.state = "failed";
  m.why = why;
  keepMessage(m);
  if (!inOpenChat(m)) toast(`${m.title}: ${outboxNote(m)}`, true);
}

// The answer to a message sent; false when it answers something else.
function outboxAnswered(r) {
  const m = outbox.list.find((o) => o.state === "going" && o.rid === r.rid);
  if (!m) return false;
  m.unsure = false;
  if (r.ok) {
    dropMessage(m);
    // Shown until the transcript has it, a moment later.
    if (inOpenChat(m)) {
      m.state = "sent";
      outbox.list.push(m);
      setTimeout(() => { dropMessage(m); renderOutbox(); }, 4000);
    }
  } else if (r.retry && m.tries < SEND_TRIES) {
    m.state = "wait";
    m.why = r.error || "";
    m.next = Date.now() + 1000 * 2 ** (m.tries - 1);
  } else {
    failMessage(m, r.error || "that did not work");
  }
  flushOutbox();
  return true;
}

function outboxShown() {
  outbox.list = outbox.list.filter((m) => m.state !== "sent");
  renderOutbox();
}

// The connection went with messages under way: each may have arrived or not.
function outboxLost(code) {
  for (const m of outbox.list) {
    if (m.state !== "going") continue;
    m.state = "wait";
    m.unsure = code !== 1009;
    if (code === 1009) failMessage(m, "it is too large.");
    else if (m.tries >= SEND_TRIES) failMessage(m, "the connection keeps dropping.");
  }
  flushOutbox();
}

function inOpenChat(m) {
  if (!st.chat) return false;
  const a = liveAgent();
  return (!!m.path && m.path === st.chat.path) || (!!a && targetOf(m) === a);
}

function outboxNote(m) {
  if (m.state === "going") return m.tries > 1 ? "Sending again…" : "Sending…";
  if (m.state === "failed") return `${m.unsure ? "It may not have arrived" : "Not sent"}: ${m.why}`;
  if (m.state === "sent") return "";
  if (!connected) return m.tries ? "The connection dropped. It goes again when it is back." : "Goes when the connection is back.";
  return m.hold || (m.why ? `Trying again: ${m.why}` : "Waiting…");
}

function renderOutbox() {
  const box = $("outbox"), a = liveAgent();
  const mine = outbox.list.filter(inOpenChat);
  const editable = !!a && !a.permission;
  const sig = JSON.stringify([mine.map((m) => [m.id, m.state, outboxNote(m)]), editable]);
  if (sig === outbox.sig) return;
  outbox.sig = sig;
  box.replaceChildren(...mine.map((m) => {
    const n = el("div", `ev user unsent ${m.state}`);
    const bubble = el("div", "bubble", m.text);
    if (m.images.length) {
      const row = el("div", "out-pics");
      for (const data of m.images) {
        const img = el("img");
        img.src = "data:image/png;base64," + data;  // the browser goes by the bytes
        img.alt = "Attached image";
        row.append(img);
      }
      bubble.append(row);
    }
    n.append(bubble);
    const foot = el("div", "out-foot");
    foot.append(el("span", "out-note", outboxNote(m)));
    const button = (label, run) => {
      const b = el("button", "", label);
      b.type = "button";
      b.onclick = run;
      foot.append(b);
    };
    if (m.state === "failed" && !m.lost) button("Try again", () => retryMessage(m));
    // Not once it has gone out and may have arrived, until it is given up.
    if (editable && (m.state === "failed" || (m.state === "wait" && !m.tries))) button("Edit", () => takeBack(m));
    else if (m.state === "failed") button("Discard", () => { dropMessage(m); renderOutbox(); });
    n.append(foot);
    return n;
  }));
  if (st.atBottom) scrollToBottom();
}

function retryMessage(m) {
  const a = liveAgent();
  if (a && targetOf(m) !== a) aimMessage(m, a);
  // Under the id it had: if it did arrive, it is not typed twice.
  Object.assign(m, { state: "wait", at: Date.now(), tries: 0, next: 0, why: "" });
  keepMessage(m);
  if (!st.ws) comeBack();
  flushOutbox();
}

// Back into the message box, before anything typed there since.
function takeBack(m) {
  dropMessage(m);
  const t = $("prompt-text");
  t.value = [m.text, t.value].filter((s) => s.trim()).join("\n\n");
  const pics = m.images.map((data) => ({ url: "data:image/png;base64," + data, data, busy: false }));
  st.attached = [...pics, ...st.attached].slice(0, MAX_IMAGES);
  renderTray();
  sizePrompt();
  renderOutbox();
  t.focus();
}

// Sent, or given up, from another tab.
window.addEventListener("storage", (e) => {
  if (!e.key || !e.key.startsWith(OUT) || e.newValue !== null) return;
  outbox.list = outbox.list.filter((m) => OUT + m.id !== e.key || m.state === "going");
  renderOutbox();
});

// ------------------------------------------------------------ attached images

// Pictures go with the message: pasted, picked (a phone offers its gallery and
// camera), or dropped on the box. Each is made small enough for the agent,
// which scales a large one down anyway, and for one message to carry them all.
const MAX_IMAGES = 8;          // as the daemon allows a message
const MAX_EDGE = 2000;         // px on the longer side
const MAX_BYTES = 1400 * 1024; // each, so that eight fit one message

function blobBase64(blob) {
  return new Promise((ok, fail) => {
    const r = new FileReader();
    r.onload = () => ok(String(r.result).slice(String(r.result).indexOf(",") + 1));
    r.onerror = () => fail(r.error);
    r.readAsDataURL(blob);
  });
}

function canvasBlob(canvas, type, quality) {
  return new Promise((ok) => canvas.toBlob(ok, type, quality));
}

// The picture as it is sent: as it came when it is already small and of a
// kind the agent reads; otherwise drawn again, smaller, as PNG when that stays
// small (a screenshot's text stays sharp) and else as JPEG.
async function prepareImage(file) {
  if (MEDIA.has(file.type) && file.size <= MAX_BYTES) {
    const bmp = await createImageBitmap(file).catch(() => null);
    const fits = bmp && Math.max(bmp.width, bmp.height) <= MAX_EDGE;
    if (bmp) bmp.close();
    if (fits || file.type === "image/gif") return file;
  }
  const bmp = await createImageBitmap(file);
  const k = Math.min(1, MAX_EDGE / Math.max(bmp.width, bmp.height));
  const canvas = document.createElement("canvas");
  canvas.width = Math.max(1, Math.round(bmp.width * k));
  canvas.height = Math.max(1, Math.round(bmp.height * k));
  const g = canvas.getContext("2d");
  g.fillStyle = "#fff";  // a transparent picture turned JPEG is on white, not black
  g.fillRect(0, 0, canvas.width, canvas.height);
  g.drawImage(bmp, 0, 0, canvas.width, canvas.height);
  bmp.close();
  if (file.type === "image/png") {
    const png = await canvasBlob(canvas, "image/png");
    if (png && png.size <= MAX_BYTES) return png;
  }
  for (const q of [0.85, 0.7, 0.55, 0.4]) {
    const jpeg = await canvasBlob(canvas, "image/jpeg", q);
    if (jpeg && (jpeg.size <= MAX_BYTES || q === 0.4)) return jpeg;
  }
  throw new Error("could not encode");
}

function addImages(files) {
  const images = [...files].filter((f) => f && f.type.startsWith("image/"));
  if (!images.length) return false;
  if (!liveAgent()) { toast("Images go to a running agent", true); return true; }
  const room = MAX_IMAGES - st.attached.length;
  if (images.length > room) toast(`At most ${MAX_IMAGES} images a message`, true);
  const list = st.attached;
  for (const file of images.slice(0, Math.max(0, room))) {
    const p = { url: URL.createObjectURL(file), data: "", busy: true };
    list.push(p);
    prepareImage(file)
      .then(blobBase64)
      .then((data) => { p.data = data; p.busy = false; })
      .catch(() => {
        const i = list.indexOf(p);
        if (i >= 0) list.splice(i, 1);
        URL.revokeObjectURL(p.url);
        toast(`Could not read ${file.name || "that image"}`, true);
      })
      .finally(() => { if (list === st.attached) { renderTray(); renderSend(); } });
  }
  renderTray();
  renderSend();
  return true;
}

function renderTray() {
  const tray = $("tray");
  tray.replaceChildren();
  for (const p of st.attached) {
    const t = el("div", "thumb" + (p.busy ? " busy" : ""));
    const img = el("img");
    img.src = p.url;
    img.alt = "Attached image";
    const x = el("button", "", "×");
    x.type = "button";
    x.setAttribute("aria-label", "Remove image");
    x.onclick = () => {
      st.attached = st.attached.filter((q) => q !== p);
      URL.revokeObjectURL(p.url);
      renderTray();
      renderSend();
    };
    t.append(img, x);
    tray.append(t);
  }
  tray.hidden = !st.attached.length;
}

$("attach").onclick = () => $("attach-file").click();
$("attach-file").addEventListener("change", (e) => {
  addImages(e.target.files);
  e.target.value = "";  // the same picture can be picked again
});

// A pasted picture is attached. Copied from a spreadsheet or a document,
// a clipboard carries a picture of the text as well: there the text is meant.
$("prompt-text").addEventListener("paste", (e) => {
  const cd = e.clipboardData;
  if (!cd || [...cd.types].includes("text/plain")) return;
  const files = [...cd.items].filter((i) => i.kind === "file").map((i) => i.getAsFile());
  if (addImages(files)) e.preventDefault();
});

{
  const box = $("prompt").querySelector(".box");
  const hasFiles = (e) => e.dataTransfer && [...e.dataTransfer.types].includes("Files");
  box.addEventListener("dragover", (e) => {
    if (!hasFiles(e)) return;
    e.preventDefault();
    box.classList.add("drop");
  });
  box.addEventListener("dragleave", () => box.classList.remove("drop"));
  box.addEventListener("drop", (e) => {
    box.classList.remove("drop");
    if (!hasFiles(e)) return;
    e.preventDefault();
    addImages(e.dataTransfer.files);
  });
}

// Enter sends with a keyboard; on a touch screen it is a new line, and Send is the button.
$("prompt-text").addEventListener("keydown", (e) => {
  if (e.key === "Enter" && !e.shiftKey && !e.isComposing && !coarse.matches) {
    e.preventDefault();
    $("prompt").requestSubmit();
  }
});

$("stop").onclick = () => {
  const a = liveAgent();
  if (!a) return;
  if (!confirm(`Stop ${a.agent}?\n\nIts chat stays; you can resume it.`)) return;
  command({ type: "stop", key: a.key }, () => toast("Stopped"));
};

function continueChat(fork) {
  const found = st.chat && findChat(st.chat.path);
  if (!found) return;
  command({ type: "resume", agent: found.chat.agent, id: found.chat.id, fork }, (r) => {
    toast(fork ? "Forked into a new chat" : "Resuming…");
    st.openKey = r.key;
    agentsChanged();
  });
}
$("resume").onclick = () => continueChat(false);
$("fork").onclick = () => continueChat(true);

// The keyboard on a phone: the page is the height of what is left above it.
// Times the zoom: a page zoomed in by the browser all the same keeps its
// height, rather than squeezing its bars into what the zoom leaves on screen.
if (window.visualViewport) {
  const fit = () => {
    const vv = window.visualViewport;
    document.documentElement.style.setProperty("--vh", vv.height * (vv.scale || 1) + "px");
    if (st.atBottom) scrollToBottom();
  };
  window.visualViewport.addEventListener("resize", fit);
  fit();
}

// A phone turned, a window narrowed: the list and the header lay out anew.
narrow.addEventListener("change", () => { renderSide(); renderHead(); });

setInterval(renderSide, 60000);  // "3m" moves on its own
setInterval(checkConnection, 10000);
document.addEventListener("visibilitychange", () => { if (!document.hidden) comeBack(); });
document.addEventListener("resume", comeBack);  // a page the browser had frozen
window.addEventListener("online", comeBack);
window.addEventListener("pageshow", (e) => { if (e.persisted) comeBack(); });
window.addEventListener("hashchange", () => {
  if ((new URLSearchParams(location.hash.slice(1)).get("token") || "") !== token) location.reload();
});
loadOutbox();
connect();
