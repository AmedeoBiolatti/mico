#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>

#include "adapters/adapters.h"
#include "adapters/screen.h"
#include "base/json.h"
#include "base/jsonl.h"
#include "base/line_reader.h"
#include "base/records.h"
#include "base/fs.h"
#include "base/path.h"
#include "core/files.h"
#include "core/git.h"
#include "core/notes.h"
#include "core/session.h"
#include "core/store.h"
#include "adapters/user_text.h"
#include "vt/keys.h"
#include "base/text.h"
#include "core/chips.h"
#include "math/math.h"
#include "math/picture.h"
#include "ui/app.h"
#include "term/input.h"
#include "term/links.h"
#include "views/chat_render.h"
#include "views/views.h"
#include "vt/vt.h"
#include "term/encoder.h"

namespace mico {
namespace {
struct EnvScope {
  std::string key;
  std::optional<std::string> old;
  EnvScope(const char* name, const std::string& value) : key(name) {
    if (const char* v = getenv(name)) old = v;
    setenv(name, value.c_str(), 1);
  }
  ~EnvScope() {
    if (old) setenv(key.c_str(), old->c_str(), 1);
    else unsetenv(key.c_str());
  }
};
void put(const std::string& path, const std::string& text, bool append = false) {
  std::filesystem::create_directories(std::filesystem::path(path).parent_path());
  std::ofstream f(path, append ? std::ios::app : std::ios::trunc);
  f << text;
}
std::string screen(const Surface& sf) {
  std::string out;
  for (int y = 0; y < sf.height(); ++y) {
    for (int x = 0; x < sf.width(); ++x) {
      const auto& c = sf.at(x, y);
      if (c.width) text::encode(c.cp ? c.cp : U' ', out);
    }
    out += '\n';
  }
  return out;
}
const std::string call = R"({"type":"response_item","payload":{"type":"function_call","name":"read","call_id":"old","arguments":"file"}})" "\n";
const std::string result = R"({"type":"response_item","payload":{"type":"function_call_output","call_id":"old","output":"ok"}})" "\n";
}  // namespace

int run_regression_tests() {
  int failures = 0;
  auto check = [&](bool ok, const char* what) {
    if (!ok) { printf("  FAIL  regression: %s\n", what); ++failures; }
  };
  char tmp[] = "/tmp/mico_regression_XXXXXX";
  if (!mkdtemp(tmp)) { check(false, "create isolated fixture directory"); return failures; }
  const std::string base = tmp;
  // Everything, including child processes and App's folder seeding, is isolated
  // from real agent transcripts and user configuration.
  EnvScope home("HOME", base);
  EnvScope config("XDG_CONFIG_HOME", base + "/config");
  const std::string project = base + "/project", other = base + "/other";
  std::filesystem::create_directories(project);
  std::filesystem::create_directories(other);
  put(base + "/config/mico/folders", project + "\n" + other + "\n");

  {
    const std::string path = base + "/message-layout.jsonl";
    const auto message = [](const char* source, const std::string& body) {
      return std::string("{\"type\":\"") + source + "\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"" + body + "\"}]}}\n";
    };
    put(path, message("user", "\\n \\t\\r\\n<pasted_content id=\\\"bdd7\\\">\\nFIRSTUSER\\n\\nSECONDLINE\\n</pasted_content>") +
              message("user", "NEXTUSER") + message("assistant", "FIRSTANSWER") +
              R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"between","name":"Bash","input":{"command":"true"}}]}})" "\n" +
              message("assistant", "SECONDANSWER") + message("user", "LASTUSER") +
              message("assistant", "LASTANSWER"));
    ChatRenderer chat;
    chat.open(path, &claude_adapter());
    Surface sf; sf.resize(80, 40);
    Painter painter(sf, {0, 0, 80, 40});
    const auto count = [](const std::string& text, const std::string& word) {
      size_t n = 0, at = 0;
      while ((at = text.find(word, at)) != std::string::npos) { ++n; at += word.size(); }
      return n;
    };
    chat.render(painter, Theme{}, Filters{});
    auto rendered = screen(sf);
    const auto row_of = [&](const std::string& word) {
      const size_t at = rendered.find(word);
      return at == std::string::npos ? -1 : int(std::count(rendered.begin(), rendered.begin() + at, '\n'));
    };
    // Turns carry no "You" / agent label: the gutter and tint say who speaks.
    const auto first_text_row = [&] {
      int row = 0;
      for (size_t at = 0; at < rendered.size(); ++row) {
        const size_t nl = rendered.find('\n', at);
        const std::string line = rendered.substr(at, nl - at);
        if (line.find_first_not_of(" \xE2\x96\x8C") != std::string::npos) return row;  // not blank, not only the gutter
        if (nl == std::string::npos) break;
        at = nl + 1;
      }
      return -1;
    };
    check(row_of("FIRSTUSER") >= 0 && row_of("FIRSTUSER") == first_text_row(),
          "user content is the first thing shown, leading blank paste lines dropped");
    check(row_of("SECONDLINE") == row_of("FIRSTUSER") + 2,
          "blank lines inside a user message are preserved");
    check(count(rendered, "You") == 0 && count(rendered, "Claude") == 0,
          "turns carry no speaker labels");
    check(row_of("FIRSTANSWER") >= 0 && row_of("SECONDANSWER") > row_of("FIRSTANSWER") &&
              row_of("LASTANSWER") > row_of("LASTUSER"),
          "every turn is still shown, in order");
    put(path, message("assistant", "APPENDEDANSWER"), true);
    chat.poll_growth();
    chat.render(painter, Theme{}, Filters{});
    check(screen(sf).find("APPENDEDANSWER") != std::string::npos && count(screen(sf), "Claude") == 0,
          "live appended messages arrive without a label");
    sf.resize(60, 40);
    Painter narrow(sf, {0, 0, 60, 40});
    Filters minimal; minimal.density = Density::Minimal;
    chat.render(narrow, Theme{}, minimal);
    check(count(screen(sf), "Claude") == 0 && count(screen(sf), "You") == 0,
          "no labels at other widths and densities either");

    std::string history;
    for (int i = 0; i < 520; ++i) history += message("assistant", "HISTORY" + std::to_string(i));
    const std::string history_path = base + "/grouped-history.jsonl";
    put(history_path, history);
    ChatRenderer grouped;
    grouped.open(history_path, &claude_adapter());
    grouped.render(narrow, Theme{}, Filters{});
    sf.resize(60, 1100);
    Painter tall(sf, {0, 0, 60, 1100});
    grouped.render(tall, Theme{}, Filters{});
    check(count(screen(sf), "Claude") == 0 && screen(sf).find("HISTORY0") != std::string::npos &&
              screen(sf).find("HISTORY519") != std::string::npos,
          "loading older history across a chunk boundary shows every message");
  }

  {
    const std::string envelope = R"(<task-notification>\n<task-id>background-job</task-id>\n<tool-use-id>old</tool-use-id>\n<output-file>/tmp/internal-task.output</output-file>\n<status>completed</status>\n<summary>Background command &quot;Capture HUD&quot; completed (exit code 0)</summary>\n</task-notification>)";
    const auto record = [](const std::string& content) {
      return "{\"type\":\"user\",\"message\":{\"content\":\"" + content + "\"}}\n";
    };
    Arena arena;
    std::vector<Event> events;
    claude_adapter().parse(record(envelope), arena, events);
    check(events.size() == 1 && events[0].kind == EventKind::TaskStatus && events[0].ok &&
              events[0].tool_id == hash_id("old") &&
              arena.view(events[0].text) == "Background command \"Capture HUD\" completed (exit code 0)",
          "Claude background notifications become task summaries with decoded text");
    for (const std::string& content : {"Explain this: " + envelope,
                                      "```xml\\n" + envelope + "\\n```",
                                      envelope + "\\nMy additional message",
                                      std::string("<task-notification>unfinished")}) {
      events.clear();
      claude_adapter().parse(record(content), arena, events);
      check(events.size() == 1 && events[0].kind == EventKind::User,
            "quoted, mixed, and incomplete task notifications stay user text");
    }
    const std::string path = base + "/task-notification.jsonl";
    const std::string task = R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"old","name":"Bash","input":{"command":"capture HUD"}}]}})" "\n";
    put(path, task + record(envelope));
    ChatRenderer chat;
    chat.open(path, &claude_adapter());
    chat.set_working(true, U'X');
    Surface sf; sf.resize(100, 16);
    Painter painter(sf, {0, 0, 100, 16});
    chat.render(painter, Theme{}, Filters{});
    const auto rendered = screen(sf);
    check(rendered.find("Capture HUD") != std::string::npos &&
              rendered.find("task-notification") == std::string::npos &&
              rendered.find("internal-task.output") == std::string::npos &&
              rendered.find("You") == std::string::npos,
          "task updates render compactly without XML, internal paths, or user attribution");
    check(!chat.in_flight_tool(nullptr, nullptr), "a background completion clears the matching tool's running indicator");
    std::string failure = envelope;
    failure.replace(failure.find("<status>completed"), std::string("<status>completed").size(), "<status>failed");
    failure.replace(failure.find("completed (exit code 0)"), std::string("completed (exit code 0)").size(), "failed (exit code 1)");
    put(path, record(failure), true);
    chat.poll_growth();
    Filters minimal; minimal.density = Density::Minimal;
    chat.render(painter, Theme{}, minimal);
    check(screen(sf).find("failed (exit code 1)") != std::string::npos,
          "failed background tasks remain visible in minimal chat mode");

    // Shapes seen in real transcripts: orphans a previous session left
    // "stopped" (several task ids, no tool id), and Monitor events, which have
    // an <event> and no <status>.
    const std::string orphans = R"(<task-notification>\n<task-id>b1</task-id>\n<task-id>b2</task-id>\n<task-id>__orphan_summary__:shell</task-id>\n<status>stopped</status>\n<summary>2 background shell command tasks didn't finish before the previous session ended.</summary>\n<note>No completion record was found.</note>\n</task-notification>)";
    const std::string monitor = R"(<task-notification>\n<task-id>bw</task-id>\n<summary>Monitor event: &quot;bake&quot;</summary>\n<event>done foundry 24 s</event>\nIf this event is something the user would act on now, send a PushNotification.\n</task-notification>)";
    events.clear();
    claude_adapter().parse(record(orphans), arena, events);
    claude_adapter().parse(record(monitor), arena, events);
    check(events.size() == 2 && events[0].kind == EventKind::TaskStatus && !events[0].ok &&
              arena.view(events[0].text).starts_with("2 background shell") &&
              events[1].kind == EventKind::TaskStatus && events[1].ok &&
              arena.view(events[1].text) == "Monitor event: \"bake\" \xE2\x80\x94 done foundry 24 s",
          "stopped orphans and Monitor events are task activity, not user text");
  }

  // What passes between agents is their work: shown with the steps, and put
  // away with them at Minimal, which keeps the conversation alone.
  {
    const std::string path = base + "/peer-density.jsonl";
    put(path,
        R"({"type":"session_meta","payload":{"id":"peer-density","cwd":"/tmp"}})" "\n"
        R"({"type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"PEERASK"}]}})" "\n"
        R"({"type":"response_item","payload":{"type":"agent_message","author":"/root/match_evidence_review","recipient":"/root","content":[{"type":"input_text","text":"PEERTEXT"}]}})" "\n"
        R"({"type":"response_item","payload":{"type":"message","role":"assistant","phase":"final_answer","content":[{"type":"output_text","text":"PEERANSWER"}]}})" "\n");
    ChatRenderer chat;
    chat.open(path, &codex_adapter());
    Surface sf; sf.resize(100, 20);
    Painter painter(sf, {0, 0, 100, 20});
    chat.render(painter, Theme{}, Filters{});
    check(screen(sf).find("match_evidence_review") != std::string::npos && screen(sf).find("PEERTEXT") != std::string::npos,
          "an agent's message to another shows at Normal density, with who sent it to whom");
    Filters minimal; minimal.density = Density::Minimal;
    chat.render(painter, Theme{}, minimal);
    check(screen(sf).find("match_evidence_review") == std::string::npos && screen(sf).find("PEERTEXT") == std::string::npos &&
              screen(sf).find("PEERASK") != std::string::npos && screen(sf).find("PEERANSWER") != std::string::npos,
          "and is put away at Minimal, which keeps the conversation");
  }

  {
    const std::string wrapped = "<pasted_content id=\"9253\">\ndid you receive the answer?\n</pasted_content id=\"9253\">";
    auto cleaned = [&](const std::string& input) {
      Arena arena;
      const Str result = unwrap_pasted_content(arena, arena.add(input));
      return std::string(arena.view(result));
    };
    check(cleaned(wrapped) == "did you receive the answer?", "paste envelopes retain only their message text");
    const std::string screenshot_message = "improve the arm and the merger look. now they look pretty generic";
    check(cleaned("<pasted_content id=\"bdd7\">\n" + screenshot_message + "\n</pasted_content id=\"bdd7\">") ==
              screenshot_message, "Claude's hexadecimal paste id from the screenshot is unwrapped");
    check(cleaned("Before\n" + wrapped + "\nAfter\n" + wrapped) ==
              "Before\ndid you receive the answer?\nAfter\ndid you receive the answer?",
          "multiple paste envelopes preserve surrounding text");
    check(cleaned("<pasted_content id=\"1\">\r\n  indented\r\n\r\nsecond\r\n</pasted_content>") ==
              "  indented\r\n\r\nsecond", "paste cleanup preserves content whitespace and accepts plain closing tags");
    check(cleaned("```xml\n" + wrapped + "\n```") == "```xml\n" + wrapped + "\n```",
          "literal paste tags in fenced code remain visible");
    const std::string incomplete = "<pasted_content id=\"9253\">\nunfinished";
    check(cleaned(incomplete) == incomplete, "incomplete paste envelopes do not discard text");
    const std::string mismatch = "<pasted_content id=\"1\">\ntext\n</pasted_content id=\"2\">";
    check(cleaned(mismatch) == mismatch, "mismatched paste ids remain intact");
    const std::string quoted = "Use `<pasted_content id=\"9253\">` to describe it.";
    check(cleaned(quoted) == quoted, "inline examples of paste tags remain intact");

    for (const std::string id : {"9253", "bdd7", "paste_A9-uuid"}) {
      const std::string content = "\"<pasted_content id=\\\"" + id +
          "\\\">\\ndid you receive the answer?\\n</pasted_content id=\\\"" + id + "\\\">\"";
      for (const Adapter* adapter : {&claude_adapter(), &codex_adapter(), &pi_adapter(), &omp_adapter()}) {
        Arena arena;
        std::vector<Event> events;
        const std::string record = adapter->id() == "claude"
            ? "{\"type\":\"user\",\"message\":{\"content\":" + content + "}}"
            : adapter->id() == "codex"
            ? "{\"type\":\"response_item\",\"payload\":{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"text\":" + content + "}]}}"
            : "{\"type\":\"message\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":" + content + "}]}}";
        adapter->parse(record, arena, events);
        check(events.size() == 1 && events[0].kind == EventKind::User &&
                  arena.view(events[0].text) == "did you receive the answer?",
              "each agent normalizes paste wrappers in user messages");
        const std::string path = base + "/paste-" + std::string(adapter->id()) + ".jsonl";
        put(path, record + "\n");
        ChatRenderer chat;
        chat.open(path, adapter);
        Surface sf; sf.resize(80, 12);
        Painter painter(sf, Rect{0, 0, 80, 12});
        chat.render(painter, Theme{}, Filters{});
        const auto rendered = screen(sf);
        check(rendered.find("did you receive the answer?") != std::string::npos &&
                  rendered.find("pasted_content") == std::string::npos,
              "chat displays the pasted message without its wrapper");
      }
    }
  }

  {
    // Claude writes a pending AskUserQuestion to its transcript only when a
    // hook is about to read it; without one the chat saw no question at all.
    const auto has_settings = [](const LiveSession& s) {
      return std::find(s.argv().begin(), s.argv().end(), "--settings") != s.argv().end();
    };
    LiveSession claude, other_program, own_settings;
    LiveSession::Launch launch;
    launch.agent = "claude"; launch.cwd = project; launch.session_id = "hook-fixture";
    launch.argv = {"/usr/local/bin/claude", "--resume", "hook-fixture"};
    claude.start(launch);
    launch.argv = {"/bin/cat"};
    other_program.start(launch);
    launch.argv = {"claude", "--settings", "mine.json"};
    own_settings.start(launch);
    const auto& a = claude.argv();
    const auto at = std::find(a.begin(), a.end(), "--settings");
    check(at != a.end() && at + 1 != a.end() && at[1].find("\"AskUserQuestion\"") != std::string::npos &&
              at[1].find("\"ExitPlanMode\"") != std::string::npos &&
              at[1].find("PreToolUse") != std::string::npos,
          "claude flushes pending questions and plans before showing the dialog");
    check(!has_settings(other_program), "a non-claude program under the claude agent gets no claude flags");
    // Agents are told about charts at launch, unless that is turned off; a
    // command line that already sets the prompt or instructions is left alone.
    {
      const auto count = [](const std::vector<std::string>& a, std::string_view flag) {
        return std::count(a.begin(), a.end(), std::string(flag));
      };
      const auto hinted = [](const std::vector<std::string>& a) {
        return std::any_of(a.begin(), a.end(), [](const std::string& x) { return x.find("```") == std::string::npos && x.find("`chart`") != std::string::npos; });
      };
      check(count(claude.argv(), "--append-system-prompt") == 1 && hinted(claude.argv()),
            "claude is told about charts at launch");
      LiveSession codex, mine;
      LiveSession::Launch cl;
      cl.agent = "codex"; cl.cwd = project;
      cl.argv = {"codex", "resume", "abc"};
      codex.start(cl);
      check(codex.argv().size() > 3 && codex.argv()[1] == "-c" &&
                codex.argv()[2].starts_with("developer_instructions=\"") &&
                std::find(codex.argv().begin() + 3, codex.argv().end(), "resume") != codex.argv().end(),
            "codex gets the charts note as developer_instructions, before its subcommand");
      {
        // The user's own developer_instructions in config.toml are not overridden.
        const char* had = getenv("CODEX_HOME");
        const std::string saved = had ? had : "";
        const std::string home = project + "/codex-home";
        mkdir(home.c_str(), 0700);
        if (FILE* f = fopen((home + "/config.toml").c_str(), "w")) {
          fputs("model = \"x\"\ndeveloper_instructions = \"mine\"\n", f);
          fclose(f);
        }
        setenv("CODEX_HOME", home.c_str(), 1);
        LiveSession own;
        cl.argv = {"codex"};
        own.start(cl);
        check(std::none_of(own.argv().begin(), own.argv().end(),
                           [](const std::string& x) { return x.starts_with("developer_instructions="); }),
              "codex keeps developer_instructions set in the user's config.toml");
        if (had) setenv("CODEX_HOME", saved.c_str(), 1);
        else unsetenv("CODEX_HOME");
      }
      cl.agent = "claude"; cl.session_id = "own-prompt";
      cl.argv = {"claude", "--append-system-prompt", "mine"};
      mine.start(cl);
      check(count(mine.argv(), "--append-system-prompt") == 1, "a claude prompt of the user's own is kept");
      // mico's MCP tools: absent until turned on; then claude gets the server
      // and plot allowed, codex the server with plot approved.
      const auto starts = [](const std::vector<std::string>& a, std::string_view p) {
        return std::any_of(a.begin(), a.end(), [&](const std::string& x) { return x.starts_with(p); });
      };
      check(!starts(claude.argv(), "--mcp-config"), "agents get no MCP server unless it is turned on");
      set_mcp_tools(true);
      LiveSession mc, mx;
      cl.agent = "claude"; cl.session_id = "mcp-on"; cl.argv = {"claude"};
      mc.start(cl);
      cl.agent = "codex"; cl.session_id.clear(); cl.argv = {"codex"};
      mx.start(cl);
      check(starts(mc.argv(), "--mcp-config={\"mcpServers\":{\"mico\"") && starts(mc.argv(), "--allowedTools=mcp__mico__plot") &&
                std::any_of(mc.argv().begin(), mc.argv().end(), [](const std::string& x) { return x.find("`plot` tool") != std::string::npos; }),
            ":mcp on gives claude mico's server, plot allowed, and says so in its note");
      check(starts(mx.argv(), "mcp_servers.mico.command=") && starts(mx.argv(), "mcp_servers.mico.tools.plot.approval_mode=\"approve\""),
            ":mcp on gives codex mico's server with plot approved");
      set_mcp_tools(false);
      set_agent_hints(false);
      LiveSession off;
      cl.argv = {"claude"};
      cl.session_id = "hints-off";
      off.start(cl);
      check(count(off.argv(), "--append-system-prompt") == 0, ":charts off stops telling agents");
      set_agent_hints(true);
    }
    check(std::count(own_settings.argv().begin(), own_settings.argv().end(), "--settings") == 1,
          "a launch that brings its own --settings keeps it");
  }

  {
    // The sidebar's marks: a spinner while it works; a reply only once the
    // work has stayed stopped, so a blink of Claude's spinner between steps
    // is no answer; and read as soon as the chat is on screen.
    App app;
    LiveSession session;
    LiveSession::Launch launch;
    launch.agent = "claude"; launch.cwd = project; launch.session_id = "marks-fixture";
    launch.argv = {"/bin/cat"};
    session.start(launch);
    const auto pump_for = [&](int ms) {
      for (int i = 0; i < ms / 10; ++i) { session.pump(); usleep(10000); }
    };
    const auto work = [&](bool on) {
      session.vt().write(on ? "\x1b[2J\x1b[H\xE2\x9C\xBB Thinking\xE2\x80\xA6 (2s)\r\n\xE2\x9D\xAF \r\n"
                            : "\x1b[2J\x1b[H\xE2\x9D\xAF \r\n");
      session.pump();
    };
    // The pty is spawned by the pane's first frame.
    auto pane = make_session_pane(&session);
    pane->set_app(&app);
    Surface sf; sf.resize(80, 20);
    Painter painter(sf, {0, 0, 80, 20});
    pane->render(painter, false);
    pump_for(50);
    work(true);
    const ChatState busy = chat_state(&session, app.theme(), 3);
    check(busy.rank == 2 && busy.glyph == spinner_glyph(3) && busy.glyph != chat_state(&session, app.theme(), 4).glyph,
          "marks: a working chat turns a spinner");
    work(false);
    pump_for(300);
    work(true);
    work(false);
    pump_for(300);
    check(!session.unseen() && chat_state(&session, app.theme()).rank == 3,
          "marks: a pause between steps is not a reply");
    pump_for(1300);
    check(session.unseen() && chat_state(&session, app.theme()).rank == 1,
          "marks: a turn that stayed finished is a new reply");
    pane->render(painter, false);
    check(!session.unseen() && chat_state(&session, app.theme()).rank == 3,
          "marks: a chat on screen is read, focused or not");
    // Killed outright (as for memory) is a red cross, not the grey dot of a
    // chat that was merely ended.
    const pid_t pid = session.pty().pid();
    kill(pid, SIGKILL);
    pump_for(300);
    const ChatState dead = chat_state(&session, app.theme());
    check(session.exited() && dead.rank == 4 && dead.glyph == U'\u2717' && dead.color == app.theme().err &&
              std::string(dead.word) == "killed",
          "marks: a chat killed by SIGKILL is a red cross");
  }

  // A live omp chat's task list follows its transcript: picked up partway,
  // it starts from the list the transcript last set, then takes each change
  // omp writes; while omp works on it, the chat shows it under the messages.
  {
    const std::string path = base + "/.omp/agent/sessions/-todo-fixture/2026-01-01T00-00-00-000Z_todo-fixture.jsonl";
    const auto result = [](const std::string& id, const std::string& first, const std::string& second) {
      return R"({"type":"message","message":{"role":"toolResult","toolCallId":")" + id +
             R"(","toolName":"todo","content":[{"type":"text","text":"ok"}],"details":{"op":"done","phases":[{"name":"Tasks","tasks":[)"
             R"({"content":"Write the parser","status":")" + first + R"("},{"content":"Wire it in","status":")" + second +
             R"("}]}],"storage":"session"},"isError":false}})" "\n";
    };
    put(path, R"({"type":"session","version":3,"id":"todo-fixture","cwd":")" + project + R"("})" "\n" +
                  R"({"type":"message","message":{"role":"user","content":[{"type":"text","text":"build it"}]}})" "\n" +
                  result("t1", "in_progress", "pending"));
    App app;
    LiveSession session;
    LiveSession::Launch launch;
    launch.agent = "omp"; launch.cwd = project; launch.session_id = "todo-fixture"; launch.origin = "todo-fixture";
    launch.argv = {"/bin/cat"};
    session.start(launch);
    auto pane = make_session_pane(&session);
    pane->set_app(&app);
    Surface sf; sf.resize(80, 20);
    Painter painter(sf, {0, 0, 80, 20});
    pane->render(painter, true);
    const auto pump_until = [&](const std::function<bool()>& done) {
      for (int i = 0; i < 300 && !done(); ++i) { session.pump(); usleep(10000); }
      return done();
    };
    check(pump_until([&] { return session.transcript() == path; }), "todo: a resumed omp chat finds its transcript");
    check(pump_until([&] { return session.todo().total() == 2; }) && session.todo().closed() == 0 && session.todo().open(),
          "todo: a chat picked up partway starts from the list it had");
    put(path, result("t2", "completed", "in_progress"), true);
    check(pump_until([&] { return session.todo().closed() == 1; }) && session.todo().phases[0].tasks[1].status == '>',
          "todo: the list follows what omp writes");
    // Working: the list is under the chat, with its bar.
    session.pty().write("working\n");
    pump_until([&] { return session.busy(); });
    pane->render(painter, true);
    const std::string shown = screen(sf);
    check(session.busy() && shown.find("Todo ") != std::string::npos && shown.find(" 1/2") != std::string::npos &&
              shown.find("\xE2\x98\x91 Write the parser") != std::string::npos &&
              shown.find("\xE2\x97\x90 Wire it in") != std::string::npos,
          "todo: a working chat shows its list under the messages");
    put(path, result("t3", "completed", "completed"), true);
    check(pump_until([&] { return !session.todo().open(); }), "todo: a list all done is closed");
    session.pty().write("more\n");
    pump_until([&] { return session.busy(); });
    pane->render(painter, true);
    check(screen(sf).find("Todo ") == std::string::npos, "todo: and is no longer shown under the chat");
    session.pty().terminate();
  }

  {
    const std::string activity_path = base + "/.claude/projects/fixture/activity-fixture.jsonl";
    put(activity_path, R"({"type":"assistant","message":{"content":[{"type":"text","text":"Activity fixture"}]}})" "\n");
    App app;
    LiveSession session;
    LiveSession::Launch launch;
    launch.agent = "claude"; launch.cwd = project; launch.session_id = "activity-fixture";
    launch.argv = {"/bin/cat"};
    session.start(launch);
    auto pane = make_session_pane(&session);
    pane->set_app(&app);
    Surface sf; sf.resize(80, 20);
    Painter painter(sf, {0, 0, 80, 20});
    const auto right_timer = [&] {
      for (int y = 0; y < sf.height(); ++y) {
        if (sf.at(0, y).st.bg != app.theme().strip_bg || sf.at(78, y).cp != 's') continue;
        std::string value;
        for (int x = 77; x <= 79; ++x) text::encode(sf.at(x, y).cp, value);
        return value;
      }
      return std::string{};
    };
    pane->render(painter, true);
    session.pty().write("Idle redraw\n");
    for (int i = 0; i < 100; ++i) { session.pump(); usleep(1000); }
    pane->render(painter, true);
    check(!session.busy() && screen(sf).find("Thinking") == std::string::npos,
          "Claude idle terminal output does not flash Thinking");
    session.vt().write("\x1b[2J\x1b[H✻ Thinking… (2s)\r\n❯ \r\n");
    session.pump();
    pane->render(painter, true);
    check(session.busy() && screen(sf).find("Thinking") != std::string::npos,
          "Claude's active footer enables the activity row");
    check(right_timer() == "0s ", "activity timer starts at the right edge of the bar");
    usleep(1300000);
    pane->render(painter, true);
    check(session.busy() && screen(sf).find("Thinking") != std::string::npos,
          "quiet Claude work does not blink off after an output timeout");
    check(!right_timer().empty() && right_timer() != "0s ", "thinking timer advances across redraws");
    const auto tool_call = [](const std::string& id) {
      return "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"tool_use\",\"id\":\"" + id +
          "\",\"name\":\"Bash\",\"input\":{\"command\":\"same-command\"}}]}}\n";
    };
    put(activity_path, tool_call("timed-one"), true);
    pane->render(painter, true);
    check(right_timer() == "0s ", "starting a tool resets the thinking timer");
    const auto command_count = [&] {
      const std::string rendered = screen(sf);
      size_t at = 0, count = 0;
      while ((at = rendered.find("same-command", at)) != std::string::npos) { ++count; ++at; }
      return count;
    };
    check(command_count() == 1, "the running command appears only in the reserved activity row");
    ChatRenderer stored;
    stored.open(activity_path, &claude_adapter());
    Surface history; history.resize(80, 20);
    Painter history_painter(history, {0, 0, 80, 20});
    stored.render(history_painter, Theme{}, Filters{});
    check(screen(history).find("same-command") != std::string::npos,
          "stored chats retain tool rows without an activity bar");
    usleep(1100000);
    pane->on_key(KeyEvent{Key::F2});
    pane->render(painter, true);
    pane->on_key(KeyEvent{Key::F2});
    pane->render(painter, true);
    check(!right_timer().empty() && right_timer() != "0s ", "tool elapsed time survives switching views");
    check(command_count() == 1, "returning from raw view does not duplicate the active command");
    put(activity_path, R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"timed-one","content":"done"}]}})" "\n", true);
    pane->render(painter, true);
    check(command_count() == 1 && screen(sf).find("Thinking") != std::string::npos,
          "completed commands return to history while the activity bar resumes Thinking");
    put(activity_path, tool_call("timed-two"), true);
    pane->render(painter, true);
    check(right_timer() == "0s ", "a new call resets the timer even when its name and arguments match");
    check(command_count() == 2, "a new identical command keeps the completed history entry and one activity entry");
    session.vt().write("\x1b[2J\x1b[H✻ Worked for 5s\r\n❯ \r\n");
    pane->render(painter, true);
    check(!session.busy() && screen(sf).find("Thinking") == std::string::npos,
          "Claude's completed footer clears Thinking immediately");
    check(right_timer().empty(), "idle activity clears the elapsed timer");
    session.pty().terminate();
    std::filesystem::remove(activity_path);
  }

  {
    // An agent gets its terminal and nothing else of mico's: not a descriptor
    // mico left inheritable, nor another agent's terminal. Held, they would
    // keep the daemon's sockets and other panes alive past mico's exit.
    int leak[2];
    check(pipe(leak) == 0, "fds: a descriptor that would be inherited");
    Pty first, second;
    check(first.spawn({"/bin/sleep", "5"}, project, 80, 24) && second.spawn({"/bin/sleep", "5"}, project, 80, 24),
          "fds: two agents start");
    const auto fds_of = [](pid_t pid) {
      const std::string dir = "/proc/" + std::to_string(pid) + "/fd";
      // The executable link changes before the dynamic loader closes its
      // library descriptors. Wait for sleep to settle; inherited descriptors
      // would stay open for its whole lifetime and still fail this check.
      size_t count = 0;
      for (int i = 0; i < 200; i++) {
        std::error_code ec;
        if (std::filesystem::read_symlink("/proc/" + std::to_string(pid) + "/exe", ec).filename() == "sleep") {
          count = 0;
          for ([[maybe_unused]] const auto& e : std::filesystem::directory_iterator(dir)) count++;
          if (count == 3) break;
        }
        usleep(5000);
      }
      return count;
    };
    check(fds_of(second.pid()) == 3, "fds: an agent holds only its terminal");
    close(leak[0]);
    close(leak[1]);
    first.terminate();
    second.terminate();
  }

  {
    // An agent's environment: no session identity of whatever launched mico,
    // the terminal it is drawn for, and everything else as it was.
    setenv("CLAUDECODE", "1", 1);
    setenv("MICO_TEST_LEAK", "1", 1);
    setenv("LINES", "5", 1);
    setenv("MICO_KEEP_NOT", "1", 1);
    setenv("PLAIN_TEST_VAR", "kept", 1);
    setenv("CLAUDE_CODE_SESSION_ID", "parent", 1);
    setenv("CLAUDE_CODE_ENTRYPOINT", "cli", 1);
    setenv("CLAUDE_CONFIG_DIR_TEST_KEEP", "1", 1);
    setenv("CODEX_HOME", project.c_str(), 1);
    const std::string got = project + "/agent-env";
    Pty p;
    check(p.spawn({"/bin/sh", "-c", "env > '" + got + "'"}, project, 80, 24), "env: an agent starts");
    std::string env;
    for (int i = 0; i < 200; i++) {
      p.poll_exit();
      std::ifstream f(got);
      env.assign(std::istreambuf_iterator<char>(f), {});
      if (p.exited()) break;  // env writes in chunks: inspect the complete file
      usleep(5000);
    }
    const auto has = [&](std::string_view line) { return ("\n" + env).find("\n" + std::string(line)) != std::string::npos; };
    check(has("PLAIN_TEST_VAR=kept") && has("TERM=xterm-256color\n") && has("COLORTERM=truecolor\n"),
          "env: an agent gets mico's environment and the terminal it is drawn for");
    check(!has("CLAUDECODE=") && !has("MICO_TEST_LEAK=") && !has("MICO_KEEP_NOT=") && !has("LINES=") &&
              !has("CLAUDE_CODE_SESSION_ID=") && !has("CLAUDE_CODE_ENTRYPOINT="),
          "env: an agent gets no session identity of what launched mico, and no stale size");
    check(has("CLAUDE_CONFIG_DIR_TEST_KEEP=1") && has("CODEX_HOME=" + project + "\n"),
          "env: the user's own CLAUDE_ and CODEX_ configuration reaches the agent");
    for (const char* k : {"CLAUDECODE", "MICO_TEST_LEAK", "LINES", "MICO_KEEP_NOT", "PLAIN_TEST_VAR",
                          "CLAUDE_CODE_SESSION_ID", "CLAUDE_CODE_ENTRYPOINT", "CLAUDE_CONFIG_DIR_TEST_KEEP", "CODEX_HOME"})
      unsetenv(k);
    p.terminate();
  }

  {
    Pty pty;
    check(pty.spawn({"/bin/sh", "-c", "stty raw -echo; printf READY; exec cat"}, project, 80, 24),
          "start the paste backpressure fixture");
    std::string echoed;
    for (int i = 0; i < 500 && echoed.find("READY") == std::string::npos; ++i) {
      pty.read_available(echoed); usleep(1000);
    }
    check(echoed == "READY", "paste fixture enters raw mode before sending");
    echoed.clear();
    const std::string paste(256u << 10, 'p');
    pty.write(paste);
    pty.write("END");
    for (int i = 0; i < 2000 && echoed.size() < paste.size() + 3; ++i) {
      pty.read_available(echoed); pty.flush_input(); usleep(1000);
    }
    check(echoed == paste + "END", "PTY backpressure preserves the full paste and following keystrokes");
    pty.terminate();
  }

  {
    const std::string path = base + "/partial.jsonl";
    put(path, "complete\nhalf");
    Jsonl file;
    check(file.open(path) && file.line_count() == 1, "opening a partial record excludes it");
    put(path, "-done\n", true);
    check(file.refresh() && file.line_count() == 2 && file.line(1) == "half-done",
          "partial record is parsed exactly once after completion");

    const std::string big = base + "/big.jsonl";
    put(big, "first\n" + std::string(6u << 20, 'x') + "\nlast\n");
    Jsonl original;
    original.open(big);
    Jsonl moved(std::move(original));
    check(!moved.complete(), "moving a lazy index preserves its unread prefix");
    while (!moved.complete()) moved.extend_back();
    check(moved.line_count() == 3 && moved.line(0) == "first" &&
              moved.line(1).size() == (6u << 20), "a line larger than the slab does not hide history");

    const std::string empty = base + "/empty.jsonl";
    put(empty, "");
    ChatRenderer chat;
    check(!chat.open(empty, &codex_adapter()), "an empty transcript is initially unavailable");
    put(empty, call);
    check(chat.open(empty, &codex_adapter()), "an initially empty transcript can be reopened");
  }

  {
    const std::string before = R"({"parentUuid":"root","type":"user","message":{"content":"BEFORE_DAMAGE"}})";
    const std::string after = R"({"parentUuid":"next","type":"assistant","message":{"content":[{"type":"text","text":"RECOVERED_REPLY"}]}})";
    const std::string clipped = R"({"parentUuid":"old","type":"user","message":{"content":[{"type":"image","source":{"data":"AAA)";
    const std::string nested = R"({"parentUuid":"root","nested":{"parentUuid":"child","number":-1.25e+3,"bool":true,"null":null},"text":"}{ and \"parentUuid\": quoted"})";
    check(!recover_records(nested).damaged, "recovery leaves valid nested and quoted headers alone");
    const auto recovered = recover_records(clipped + after);
    check(recovered.damaged && recovered.records.size() == 1 &&
              std::string_view(clipped + after).substr(recovered.records[0].from, recovered.records[0].size) == after,
          "a complete record after a cut-off base64 field is recovered");
    const auto joined = recover_records(before + after);
    check(joined.damaged && joined.records.size() == 2,
          "two complete records with a missing newline both survive");
    const auto bad_suffix = recover_records(before + R"({"parentUuid":"bad","number":01})");
    check(bad_suffix.damaged && bad_suffix.records.size() == 1,
          "recovery rejects an invalid candidate without losing its valid predecessor");
    const auto signature = recover_records(R"({"parentUuid":"old","message":{"content":[{"type":"thinking","signature":"AAA)" + after);
    check(signature.damaged && signature.records.size() == 1,
          "a record after a cut-off signature is recovered");
    std::string deep = R"({"parentUuid":"bad","value":)" + std::string(150, '[') + "0" + std::string(150, ']') + "}";
    check(recover_records(clipped + deep + after).records.size() == 1,
          "recovery bounds nesting and continues to the next intact record");
    check(!recover_records(R"({"parentUuid":"root","nested":)" + deep + "}").damaged,
          "a recovery depth limit does not classify a valid deep record as damaged");

    const std::string path = base + "/recover.jsonl";
    const std::string original = before + "\n" + clipped + after + "\n" + before + after + "\n" + nested + "\n";
    put(path, original);
    const auto stream = [&] {
      std::vector<std::pair<uint64_t, std::string>> records;
      LineReader reader(path);
      const uint64_t end = reader.each(0, [&](std::string_view raw, uint64_t at) {
        records.emplace_back(at, raw);
      });
      check(end == std::filesystem::file_size(path), "recovery advances a streaming reader past the physical newline");
      return records;
    };
    const auto mapped = [&](Jsonl& file) {
      std::vector<std::pair<uint64_t, std::string>> records;
      while (!file.complete()) file.extend_back();
      for (size_t i = 0; i < file.line_count(); ++i)
        if (!file.line(i).empty()) records.emplace_back(file.line_offset(i), file.line(i));
      return records;
    };
    Jsonl file;
    file.open(path);
    check(mapped(file) == stream() && stream().size() == 5,
          "mapped and streaming recovery agree on every record and its true byte offset");
    Jsonl moved(std::move(file));
    check(mapped(moved) == stream(), "moving a mapped file keeps its recovered record boundaries");
    put(path, clipped + after, true);
    moved.refresh();
    check(mapped(moved).size() == 5, "an incomplete physical line is held back during recovery");
    put(path, "\n", true);
    moved.refresh();
    check(mapped(moved) == stream() && stream().size() == 6,
          "a growing file recovers a joined record once its newline arrives");

    ChatRenderer chat;
    chat.open(path, &claude_adapter());
    Surface sf; sf.resize(100, 40);
    Painter painter(sf, {0, 0, 100, 40});
    chat.render(painter, Theme{}, Filters{});
    check(screen(sf).find("RECOVERED_REPLY") != std::string::npos,
          "a chat renders the intact reply after transcript damage");

    const std::string big = base + "/recover-backwards.jsonl";
    put(big, clipped + after + "\n" + std::string(6u << 20, 'x') + "\n" + before + "\n");
    Jsonl backwards;
    backwards.open(big);
    check(!backwards.complete(), "the recovery fixture exercises backward indexing");
    const auto records = mapped(backwards);
    check(records.size() == 3 && records[0].second == after && records[0].first == clipped.size(),
          "loading older slabs recovers records and preserves their byte positions");
    std::ifstream unchanged(path);
    const std::string bytes((std::istreambuf_iterator<char>(unchanged)), {});
    check(bytes == original + clipped + after + "\n", "reading a damaged transcript never changes its bytes");
  }

  {
    const std::string path = base + "/tools.jsonl";
    std::string body = call + R"({"type":"response_item","payload":{"type":"function_call","name":"request_user_input","call_id":"question","arguments":"{\"questions\":[{\"question\":\"Choose?\",\"options\":[{\"label\":\"yes\"}]}]}"}})" "\n";
    for (int i = 0; i < 600; ++i) body += "{\"type\":\"ignored\"}\n";
    body += result + R"({"type":"response_item","payload":{"type":"function_call_output","call_id":"question","output":"yes"}})" "\n";
    put(path, body);
    ChatRenderer chat;
    chat.open(path, &codex_adapter());
    chat.set_questions_interactive(true);
    chat.set_working(true, U'X');
    Surface sf; sf.resize(80, 20);
    Painter p(sf, Rect{0, 0, 80, 20});
    Theme theme; Filters filters;
    chat.render(p, theme, filters);
    chat.set_scroll(2000);
    chat.render(p, theme, filters);
    check(!chat.in_flight_tool(nullptr, nullptr), "backward parsing does not revive completed tools");
    check(!chat.has_pending_question(), "backward parsing does not revive answered questions");

    put(path, call, true);
    chat.poll_growth(); chat.to_bottom(); chat.render(p, theme, filters);
    check(chat.in_flight_tool(nullptr, nullptr), "a new unresolved call becomes active");
    put(path, R"({"type":"event_msg","payload":{"type":"turn_aborted"}})" "\n", true);
    chat.poll_growth();
    check(!chat.in_flight_tool(nullptr, nullptr), "an aborted turn settles unresolved calls");
    put(path, call, true);
    chat.poll_growth();
    chat.set_working(false, U'X');
    check(!chat.in_flight_tool(nullptr, nullptr), "an idle agent does not report an active tool");
  }

  {
    const std::string dir = base + "/.codex/sessions/2026/09/21/";
    const std::string sid = "11111111-1111-4111-8111-111111111111";
    const std::string path = dir + "rollout-old.jsonl";
    put(path, "{\"type\":\"session_meta\",\"payload\":{\"id\":\"" + sid +
                  "\",\"cwd\":\"" + project + "\",\"instructions\":\"" +
                  std::string(100000, 'x') + "\"}}\n");
    const std::string legacy = dir + "rollout-legacy.jsonl";
    put(legacy, "{\"type\":\"session_meta\",\"payload\":{\"session_id\":\"legacy\",\"cwd\":\"" + project + "\"}}\n");
    put(base + "/.codex/session_index.jsonl",
        "{\"id\":\"" + sid + "\",\"thread_name\":\"Old name\"}\n" + std::string(4u << 20, ' ') + "\n" +
        "{\"id\":\"" + sid + "\",\"thread_name\":\"Latest \\\"name\\\"\"}\n" +
        "{\"id\":\"" + sid + "\",\"thread_name\":\"Incomplete record\"}");
    Store store;
    store.scan();
    bool modern_found = false, legacy_found = false;
    for (const auto& pr : store.projects()) for (const auto& s : pr.sessions) {
      modern_found |= s.id == sid;
      legacy_found |= s.id == "legacy";
      if (s.id == sid) check(s.title == "Latest \"name\"", "codex: names past 4 MB win, partial index records wait");
    }
    check(modern_found && legacy_found, "discovery accepts both metadata id fields and large headers");
    {
      const std::string question_path = dir + "rollout-question.jsonl";
      put(question_path, "{\"type\":\"session_meta\",\"payload\":{\"id\":\"question-fixture\",\"cwd\":\"" + project + "\"}}\n" +
          R"({"type":"response_item","payload":{"type":"function_call","name":"request_user_input","call_id":"pick","arguments":"{\"questions\":[{\"header\":\"Library\",\"question\":\"Choose a library\",\"options\":[{\"label\":\"Alpha option\"},{\"label\":\"Beta option\"}]}]}"}})" "\n");
      App app;
      LiveSession session;
      LiveSession::Launch launch;
      launch.agent = "codex"; launch.cwd = project; launch.session_id = "question-fixture";
      launch.argv = {"/bin/sh", "-c", "stty raw -echo; printf READY; exec cat"};
      session.start(launch); session.set_geometry(80, 36);
      auto receive = [&](size_t count) {
        std::string bytes;
        for (int i = 0; i < 200 && bytes.size() < count; ++i) {
          session.pty().read_available(bytes); session.pty().flush_input(); usleep(1000);
        }
        return bytes;
      };
      check(receive(5) == "READY", "question fixture is ready for exact input capture");
      session.pump();
      auto pane = make_session_pane(&session);
      pane->set_app(&app);
      Surface sf; sf.resize(80, 36);
      Painter painter(sf, Rect{0, 0, 80, 36});
      pane->render(painter, true);
      int option_y = -1;
      for (int y = 0; y < sf.height(); ++y) {
        std::string row;
        for (int x = 0; x < sf.width(); ++x) text::encode(sf.at(x, y).cp, row);
        if (row.find("Beta option") != std::string::npos) option_y = y;
      }
      check(option_y >= 0, "question option is visible in the live pane");
      if (option_y >= 0) {
        pane->on_mouse(MouseEvent{MouseKind::Press, MouseButton::Left}, Point{8, option_y});
        check(receive(4) == "\x1b[B\r", "clicking a question sends the selected answer to the PTY");
        // A second input can arrive before the next render clears the hit map.
        pane->on_mouse(MouseEvent{MouseKind::Press, MouseButton::Left}, Point{8, option_y});
        check(receive(1).empty(), "a stale question hit cannot submit the same answer twice");
      }
      put(question_path, R"({"type":"response_item","payload":{"type":"function_call_output","call_id":"pick","output":"Beta"}})" "\n", true);
      pane->render(painter, true);
      for (const std::string draft : {"VISIBLE_TEXT", "Aé界Z", "line one\nline two"}) {
        pane->on_paste(draft);
        pane->render(painter, true);
        const Surface original = sf;
        bool retained = true, highlighted = false;
        for (size_t i = 0; i < draft.size(); ++i) {
          pane->on_key(KeyEvent{Key::Left});
          pane->render(painter, true);
          for (int y = 0; y < sf.height(); ++y) for (int x = 0; x < sf.width(); ++x) {
            const Cell& before = original.at(x, y);
            const Cell& after = sf.at(x, y);
            // The end-of-line caret is the only glyph allowed to change.
            if (before.cp != U'▏' && after.cp != U'▏')
              retained &= before.cp == after.cp && before.width == after.width;
            else if (after.cp == U'▏')
              retained &= before.cp == U' ' || before.cp == U'▏';
            highlighted |= after.cp != U' ' && after.width > 0 &&
                           after.st.bg == Theme{}.accent && after.st.fg != after.st.bg;
          }
        }
        check(retained && highlighted,
              "moving the prompt cursor preserves every glyph and column with a contrasting highlight");
        pane->on_key(KeyEvent{Key::Escape});
      }
      pane->on_paste("MESSAGE_TEST");
      pane->on_key(KeyEvent{Key::Enter});
      check(receive(13) == "MESSAGE_TEST\r", "chat sends a message to the same PTY");
      session.vt().write("\r\n\xe2\x9d\xaf MESSAGE_TEST\r\nDo you want to continue?\r\n");
      pane->render(painter, true);
      check(pane->title().find("terminal") == std::string::npos,
            "sending a message does not switch chat to raw on prompt-like output");
      pane->on_key(KeyEvent{Key::F2});
      check(pane->title().find("terminal") != std::string::npos, "F2 still opens raw view explicitly");
      pane->on_key(KeyEvent{Key::F2});
      check(pane->title().find("terminal") == std::string::npos, "F2 returns to chat view");

      // A long transcript exposes viewport jumps that a short, top-aligned
      // conversation would hide. Status changes must not move its final line.
      std::string history;
      for (int i = 0; i < 45; ++i) history += "History line " + std::to_string(i) + "\\n\\n";
      history += "STABLETAILMARKER";
      put(question_path, "{\"type\":\"response_item\",\"payload\":{\"type\":\"message\",\"role\":\"assistant\",\"content\":[{\"text\":\"" + history + "\"}]}}\n", true);
      const auto tail_row = [&] {
        pane->render(painter, true);
        for (int y = 0; y < sf.height(); ++y) {
          std::string row;
          for (int x = 0; x < sf.width(); ++x) text::encode(sf.at(x, y).cp, row);
          if (row.find("STABLETAILMARKER") != std::string::npos) return y;
        }
        return -1;
      };
      const int idle_y = tail_row();
      // Codex at work: its status line over its input box, the bullet styled
      // (a reply's is plain).
      const auto codex_screen = [&](std::string_view status) {
        session.pty().write("\x1b[2J\x1b[H" + std::string(status) + "\r\n\r\n\xe2\x80\xba Ask Codex to do anything\r\n");
      };
      codex_screen("\x1b[1m\xe2\x80\xa2\x1b[0m Working (0s \xe2\x80\xa2 esc to interrupt)");
      for (int i = 0; i < 200 && !session.busy(); ++i) { session.pump(); usleep(1000); }
      const int busy_y = tail_row();
      check(session.busy() && idle_y >= 0 && busy_y == idle_y,
            "starting activity keeps the transcript at the same screen position");
      codex_screen("\x1b[1m\xe2\x80\xa2\x1b[0m Working (1s \xe2\x80\xa2 esc to interrupt)");
      for (int i = 0; i < 50; ++i) { session.pump(); usleep(1000); }
      check(tail_row() == idle_y, "additional terminal hints stay in the reserved activity row");
      codex_screen("");
      for (int i = 0; i < 1600 && session.busy(); ++i) { session.pump(); usleep(1000); }
      check(!session.busy() && tail_row() == idle_y && screen(sf).find("Thinking") == std::string::npos,
            "ending activity clears its reserved row without moving the transcript");
      // Between status lines (a reply being written, say) the turn its
      // transcript has open keeps it working, and the turn's end ends it.
      put(question_path, R"({"timestamp":"t","type":"event_msg","payload":{"type":"task_started"}})" "\n", true);
      codex_screen("\xe2\x80\xa2 Reading the parser");
      for (int i = 0; i < 600 && !session.busy(); ++i) { session.pump(); usleep(1000); }
      check(session.busy(), "codex: a turn open in its transcript is work while the status line is off");
      put(question_path, R"({"timestamp":"t","type":"event_msg","payload":{"type":"task_complete"}})" "\n", true);
      for (int i = 0; i < 600 && session.busy(); ++i) { session.pump(); usleep(1000); }
      check(!session.busy(), "codex: the turn's end in its transcript ends the work");
      codex_screen("\xe2\x80\xa2 Fixed. Do you want to proceed with the release? (y/n)");
      for (int i = 0; i < 50; ++i) { session.pump(); usleep(1000); }
      check(session.status() == LiveSession::Status::Idle, "codex: a reply that asks something leaves it idle");
      session.pty().write("\x1b[2J\x1b[H  $ touch probe.txt\r\n\r\n\xe2\x80\xba 1. Yes, proceed (y)\r\n  2. No (esc)\r\n");
      for (int i = 0; i < 200 && !session.needs_input(); ++i) { session.pump(); usleep(1000); }
      check(session.status() == LiveSession::Status::Waiting, "codex: its approval dialog needs you");
      session.pty().terminate();
      std::filesystem::remove(question_path);
    }
    {
      // codex's optional question: the call returns at once, the agent works
      // on, and the answer is a message quoting the question.
      const std::string async_path = dir + "rollout-async.jsonl";
      put(async_path, "{\"type\":\"session_meta\",\"payload\":{\"id\":\"async-fixture\",\"cwd\":\"" + project + "\"}}\n" +
          R"({"type":"response_item","payload":{"type":"function_call","name":"request_user_input_async","call_id":"later","arguments":"{\"questions\":[{\"title\":\"Pause the jobs?\",\"options\":[\"Pause them\",\"Continue later\"]}]}"}})" "\n"
          R"({"type":"response_item","payload":{"type":"function_call_output","call_id":"later","output":"{\"accepted\":true}"}})" "\n"
          R"({"type":"event_msg","payload":{"type":"task_complete"}})" "\n");
      App app;
      LiveSession session;
      LiveSession::Launch launch;
      launch.agent = "codex"; launch.cwd = project; launch.session_id = "async-fixture";
      launch.argv = {"/bin/sh", "-c", "stty raw -echo; printf READY; exec cat"};
      session.start(launch); session.set_geometry(80, 36);
      auto receive = [&](size_t count) {
        std::string bytes;
        for (int i = 0; i < 200 && bytes.size() < count; ++i) {
          session.pty().read_available(bytes); session.pty().flush_input(); usleep(1000);
        }
        return bytes;
      };
      check(receive(5) == "READY", "async question fixture is ready for exact input capture");
      session.pump();
      auto pane = make_session_pane(&session);
      pane->set_app(&app);
      Surface sf; sf.resize(80, 36);
      Painter painter(sf, Rect{0, 0, 80, 36});
      const auto row_of = [&](std::string_view needle) {
        pane->render(painter, true);
        for (int y = 0; y < sf.height(); ++y) {
          std::string row;
          for (int x = 0; x < sf.width(); ++x) text::encode(sf.at(x, y).cp, row);
          if (row.find(needle) != std::string::npos) return y;
        }
        return -1;
      };
      check(row_of("accepted") < 0, "an optional question hides codex's receipt");
      check(row_of("optional") >= 0 && row_of("Answer in your own words") >= 0,
            "an optional question outlives the turn that asked it and stays answerable");
      pane->on_key(KeyEvent{Key::Char, '1'});
      check(receive(1).empty(), "typing beside an optional question writes a message, not an answer");
      pane->on_key(KeyEvent{Key::Escape});
      receive(1);
      const int later_y = row_of("Continue later");
      check(later_y >= 0, "optional question options are visible in the live pane");
      // The reply as codex 0.159 writes it, user message and all.
      const auto reply_line = [](const std::string& text) {
        return R"({"type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":)" +
               js::quote(text) + "}]}}\n";
      };
      const std::string later_reply =
          "<send_user_message_question_reply>\n"
          R"([{"answer":"Continue later","question":"Pause the jobs?","questionItemId":"[\"request_user_input_async\",\"later\",0]"}])"
          "\n</send_user_message_question_reply>";
      if (later_y >= 0) {
        std::string work;
        for (int i = 0; i < 80; i++) work += "Continuing the independent work.\n";
        put(async_path, R"({"type":"response_item","payload":{"type":"message","role":"assistant","content":[{"type":"output_text","text":)" +
            js::quote(work) + "}]}}\n", true);
        check(row_of("Continue later") < 0, "continued work scrolls the optional question out of view");
        pane->on_paste("UNSENT_ASYNC_DRAFT");
        pane->on_key(KeyEvent{Key::Left, 0, false, false, true});
        check(row_of("Pause the jobs?") >= 0, "Shift+Left reveals the question above the current work");
        pane->on_key(KeyEvent{Key::Down});
        pane->on_key(KeyEvent{Key::Enter});
        const std::string sent = encode_paste(later_reply, false) + "\r";
        check(receive(sent.size()) == sent, "an optional answer is sent as codex's own reply envelope");
        check(row_of("UNSENT_ASYNC_DRAFT") >= 0,
              "Shift+Left answers an optional card while preserving the unsent draft");
      }
      put(async_path, reply_line(later_reply), true);
      for (int i = 0; i < 6 && row_of("\xE2\x86\xB3 Continue later") < 0; i++)
        pane->on_key(KeyEvent{Key::PageUp});
      check(row_of("\xE2\x86\xB3 Continue later") >= 0 && row_of("Answer in your own words") < 0 &&
                row_of("questionItemId") < 0,
            "the envelope settles the card and shows the answer on it, not the envelope");
      for (int i = 0; i < 6; i++) pane->on_key(KeyEvent{Key::PageDown});

      put(async_path, R"({"type":"response_item","payload":{"type":"function_call","name":"request_user_input_async","call_id":"why","arguments":"{\"questions\":[{\"title\":\"Which benchmark matters?\"}]}"}})" "\n", true);
      const int own_y = row_of("Answer in your own words");
      check(own_y >= 0, "a question without options still offers an answer in the user's words");
      if (own_y >= 0) {
        pane->on_mouse(MouseEvent{MouseKind::Press, MouseButton::Left}, Point{8, own_y});
        check(receive(1).empty() && row_of("Answer to \"Which benchmark matters?\"") >= 0,
              "answering in one's own words opens the box for the answer instead of sending");
        Handoff saved;
        pane->handoff(saved);
        pane = make_session_pane(&session);
        pane->set_app(&app);
        Handoff restored(saved.data());
        pane->handoff(restored);
        check(restored.finished(), "question reply and suspended draft survive a pane handoff");
        pane->render(painter, true);
        for (char c : std::string("nightly")) pane->on_key(KeyEvent{Key::Char, char32_t(c)});
        pane->on_key(KeyEvent{Key::Enter});
        const std::string why_reply =
            "<send_user_message_question_reply>\n"
            R"([{"answer":"nightly","question":"Which benchmark matters?","questionItemId":"[\"request_user_input_async\",\"why\",0]"}])"
            "\n</send_user_message_question_reply>";
        const std::string sent = encode_paste(why_reply, false) + "\r";
        check(receive(sent.size()) == sent, "the answer in one's own words goes in the envelope");
        put(async_path, reply_line(why_reply), true);
        check(row_of("\xE2\x86\xB3 nightly") >= 0, "the own-words answer lands on its card");
        check(row_of("UNSENT_ASYNC_DRAFT") >= 0,
              "sending a free-text answer restores the suspended draft after reload");
      }
      put(async_path, R"({"type":"response_item","payload":{"type":"function_call","name":"request_user_input_async","call_id":"cancel-own","arguments":"{\"questions\":[{\"title\":\"Explain the choice?\"}]}"}})" "\n", true);
      row_of("Explain the choice?");
      pane->on_key(KeyEvent{Key::Left, 0, false, false, true});
      pane->render(painter, true);
      pane->on_key(KeyEvent{Key::Enter});
      pane->on_paste("CANCELLED_ANSWER");
      pane->on_key(KeyEvent{Key::Escape});
      check(receive(1).empty() && row_of("UNSENT_ASYNC_DRAFT") >= 0 && row_of("CANCELLED_ANSWER") < 0,
            "cancelling an optional free-text answer restores the original draft without sending");
      put(async_path, R"({"type":"response_item","payload":{"type":"function_call","name":"request_user_input_async","call_id":"fresh-keyboard","arguments":"{\"questions\":[{\"title\":\"Use the new choice?\",\"options\":[\"First\",\"Second\"]}]}"}})" "\n", true);
      pane->on_key(KeyEvent{Key::Left, 0, false, false, true});
      pane->on_key(KeyEvent{Key::Down});
      pane->on_key(KeyEvent{Key::Enter});
      const std::string fresh_reply = async_reply_envelope({AsyncReply{"fresh-keyboard", 0, "Use the new choice?", "Second"}});
      const std::string fresh_sent = encode_paste(fresh_reply, false) + "\r";
      check(receive(fresh_sent.size()) == fresh_sent && row_of("UNSENT_ASYNC_DRAFT") >= 0,
            "Shift+Left and answer keys work for a new card before the next redraw without sending the draft");
      put(async_path, reply_line(fresh_reply), true);
      pane->on_key(KeyEvent{Key::Escape});  // clear the ordinary draft

      // An older codex quoted the question instead.
      put(async_path, R"({"type":"response_item","payload":{"type":"function_call","name":"request_user_input_async","call_id":"old","arguments":"{\"questions\":[{\"title\":\"Keep the cache?\",\"options\":[\"Keep it\",\"Drop it\"]}]}"}})" "\n", true);
      put(async_path, reply_line("> Keep the cache?\n\nDrop it"), true);
      check(row_of("\xE2\x86\xB3 Drop it") >= 0, "a quoted reply still settles its card");

      put(async_path, R"({"type":"response_item","payload":{"type":"function_call","name":"request_user_input_async","call_id":"skip","arguments":"{\"questions\":[{\"title\":\"Rename the module?\"}]}"}})" "\n", true);
      check(row_of("Answer in your own words") >= 0, "a new optional question is open");
      put(async_path, R"({"type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"never mind, ship it"}]}})" "\n", true);
      check(row_of("not answered") >= 0 && row_of("Answer in your own words") < 0,
            "an unrelated message moves past an open optional question");
      session.pty().terminate();
      std::filesystem::remove(async_path);
    }
    {
      LiveSession resumed;
      LiveSession::Launch launch;
      launch.agent = "codex"; launch.cwd = other; launch.session_id = sid;
      launch.argv = {"/bin/cat"};
      resumed.start(launch); resumed.set_geometry(80, 24); resumed.pump();
      check(resumed.transcript() == path, "resume links the original rollout despite a different launch cwd");
      resumed.pty().terminate();
    }
    {
      App app;
      check(app.spawn_continuation("codex", sid, project, false), "prepare a resume");
      auto* selected = app.selected_live();
      check(app.spawn_continuation("codex", sid, project, false) &&
                app.live_sessions().size() == 1 && app.selected_live() == selected,
            "resuming an already running chat focuses its existing session");
      check(selected->session_id() == sid, "a prepared resume keeps its known id");
      // No frame is drawn: this verifies launch routing without invoking Codex.
    }
    {
      App app;
      LiveSession stopped;
      LiveSession::Launch launch;
      launch.agent = "codex"; launch.cwd = project; launch.session_id = sid;
      launch.argv = {base + "/missing-agent"};
      stopped.start(launch); stopped.set_geometry(80, 24);
      stopped.pump();
      check(stopped.exited() && stopped.transcript() == path,
            "a failed resume still loads its original conversation after the process exits");
      auto pane = make_session_pane(&stopped);
      pane->set_app(&app);
      bool resumable = false;
      for (const auto& item : pane->context_menu({}))
        if (item.action == "resume_self") resumable = item.enabled;
      check(resumable, "an exited session exposes an enabled resume action");
      pane->on_action("resume_self");
      check(app.live_sessions().size() == 1 && app.selected_live()->session_id() == sid,
            "an exited session resumes with its original identity");
    }
    {
      LiveSession first, second;
      LiveSession::Launch launch;
      launch.agent = "codex"; launch.cwd = project;
      const std::string a = dir + "rollout-a.jsonl", b = dir + "rollout-b.jsonl";
      launch.argv = {"/bin/sh", "-c", "exec 3< '" + a + "'; exec cat"};
      first.start(launch);
      launch.argv = {"/bin/sh", "-c", "exec 3< '" + b + "'; exec cat"};
      second.start(launch);
      put(a, "{\"type\":\"session_meta\",\"payload\":{\"id\":\"a\",\"cwd\":\"" + project + "\"}}\n");
      put(b, "{\"type\":\"session_meta\",\"payload\":{\"id\":\"b\",\"cwd\":\"" + project + "\"}}\n");
      std::filesystem::last_write_time(b, std::filesystem::file_time_type::clock::now() +
                                           std::chrono::seconds(10));
      first.set_geometry(80, 24); second.set_geometry(80, 24);
      for (int i = 0; i < 150 && (first.transcript().empty() || second.transcript().empty()); ++i) {
        first.pump(); second.pump(); usleep(10000);
      }
      check(first.transcript() == a && second.transcript() == b,
            "simultaneous chats link only to the transcript their own process opened");
      first.pty().terminate(); second.pty().terminate();
    }
    // A resumed claude may go on in a file of its own: the chat follows it.
    {
      const std::string projects = base + "/claude-continued/projects/p/";
      std::filesystem::create_directories(projects);
      EnvScope home("CLAUDE_CONFIG_DIR", base + "/claude-continued");
      const std::string old_file = projects + "old-id.jsonl", next_file = projects + "next-id.jsonl";
      put(old_file, "{\"type\":\"user\"}\n");
      LiveSession resumed;
      LiveSession::Launch launch;
      launch.agent = "claude"; launch.cwd = project; launch.session_id = "old-id";
      launch.origin = "old-id";
      launch.argv = {"/bin/cat"};
      resumed.start(launch); resumed.set_geometry(80, 24);
      for (int i = 0; i < 150 && resumed.transcript().empty(); ++i) { resumed.pump(); usleep(10000); }
      check(resumed.transcript() == old_file, "a resumed claude links its transcript");
      put(old_file, "{\"type\":\"continued-in\",\"timestamp\":\"2026-10-08T13:18:10.535Z\",\"sessionId\":\"old-id\","
                    "\"continuedInSessionId\":\"gone-id\"}\n", true);
      for (int i = 0; i < 20; ++i) { resumed.pump(); usleep(20000); }
      check(resumed.transcript() == old_file, "a chat handed on to a file that is not there stays");
      put(next_file, "{\"type\":\"user\"}\n");
      put(old_file, "{\"type\":\"continued-in\",\"timestamp\":\"2026-10-08T13:18:10.535Z\",\"sessionId\":\"old-id\","
                    "\"continuedInSessionId\":\"next-id\"}\n", true);
      for (int i = 0; i < 150 && resumed.transcript() != next_file; ++i) { resumed.pump(); usleep(10000); }
      check(resumed.transcript() == next_file && resumed.session_id() == "next-id",
            "a chat handed on to another file is followed there");
      resumed.pty().terminate();
    }
    // Keep subsequent UI tests free from auto-selected stored sessions.
    {
      // Open/resume through the actual list and application, with a dummy
      // executable so no provider, credentials or real agent is involved.
      const std::string bin = base + "/bin";
      put(bin + "/codex", "#!/bin/sh\nexec /bin/cat\n");
      std::filesystem::permissions(bin + "/codex", std::filesystem::perms::owner_all);
      const char* path_env = getenv("PATH");
      EnvScope search_path("PATH", bin + ":" + (path_env ? path_env : "/bin"));
      std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() +
                                               std::chrono::seconds(30));
      App app;
      app.select_stored(path);
      app.store().set_custom_name("codex", sid, "Resume fixture");
      Surface sf; sf.resize(120, 32);
      app.draw(sf);
      check(app.live_sessions().empty(), "initial preview does not start an agent");
      auto list = make_chat_list();
      list->set_app(&app);
      Painter painter(sf, Rect{0, 0, 36, 18});
      list->render(painter, true);
      list->on_key(KeyEvent{Key::Down});
      check(app.live_sessions().empty(), "arrow browsing leaves saved chats stopped");
      list->on_key(KeyEvent{Key::Home});
      list->render(painter, true);
      MouseEvent modified_click{MouseKind::Press, MouseButton::Left};
      modified_click.ctrl = true;
      list->on_mouse(modified_click, Point{4, 0});
      check(app.live_sessions().empty(), "multi-select clicks do not start an agent");
      list->on_mouse(MouseEvent{MouseKind::Press, MouseButton::Left}, Point{4, 0});
      LiveSession* resumed = app.selected_live();
      check(resumed && resumed->session_id() == sid && app.live_sessions().size() == 1,
            "one click opens and resumes the chosen saved chat");
      if (resumed) {
        app.draw(sf); app.service(); app.draw(sf);
        check(app.session_title(*resumed) == "Resume fixture", "resuming retains the conversation title");
        const pid_t original_pid = resumed->pty().pid();
        list->render(painter, true);
        // The status word sits at the far right of the row.
        list->on_mouse(MouseEvent{MouseKind::Press, MouseButton::Left}, Point{30, 0});
        app.draw(sf);
        check(resumed->pty().pid() == original_pid && app.live_sessions().size() == 1,
              "clicking a row's status focuses the same chat without a duplicate process");
        app.focus_session(resumed);
        app.feed(InputEvent{InputEvent::Type::Paste, {}, {}, "PRESERVED_RESTART_DRAFT"});
        resumed->pty().terminate();
        for (int i = 0; i < 200 && !resumed->exited(); ++i) { app.service(); usleep(1000); }
        check(resumed->exited(), "the restart fixture has exited");
        check(app.open_selected_chat(), "opening an exited chat prepares its restart");
        app.draw(sf); app.service(); app.draw(sf);
        check(app.selected_live() == resumed && app.live_sessions().size() == 1 &&
                  resumed->pty().pid() != original_pid && !resumed->exited(),
              "an exited chat restarts in place without duplicate rows");
        check(screen(sf).find("PRESERVED_RESTART_DRAFT") != std::string::npos,
              "automatic restart preserves the unsent draft");
        resumed->pty().terminate();
      }
      // Enter works from a saved preview as well as from the list.
      app.select_stored(legacy);
      auto preview = make_chat_view();
      preview->set_app(&app);
      check(preview->on_key(KeyEvent{Key::Enter}) && app.selected_live() &&
                app.selected_live()->session_id() == "legacy",
            "Enter in a saved preview resumes that conversation");

      // ↑ on an empty prompt box recalls what was sent, out of the transcript.
      {
        const std::string hist = base + "/.claude/projects/fixture/hist-fixture.jsonl";
        put(hist,
            R"({"type":"user","message":{"role":"user","content":"first thing"}})" "\n"
            R"({"type":"assistant","message":{"role":"assistant","content":[{"type":"text","text":"ok"}]}})" "\n"
            R"({"type":"user","message":{"role":"user","content":"second\nline two"}})" "\n"
            R"({"type":"assistant","message":{"role":"assistant","content":[{"type":"text","text":"done"}]}})" "\n");
        LiveSession session;
        LiveSession::Launch launch;
        launch.agent = "claude";
        launch.cwd = project;
        launch.session_id = "hist-fixture";
        launch.argv = {"/bin/sh", "-c", "stty raw -echo; exec cat"};
        session.start(launch);
        session.set_geometry(80, 30);
        session.pump();
        auto pane = make_session_pane(&session);
        pane->set_app(&app);
        Surface psf;
        psf.resize(80, 30);
        Painter pp(psf, Rect{0, 0, 80, 30});
        pane->render(pp, true);
        const auto box = [&] {
          pane->render(pp, true);
          return screen(psf);
        };
        const auto tap = [&](Key k, char32_t ch = 0) {
          KeyEvent e;
          e.key = k;
          e.ch = ch;
          pane->on_key(e);
        };
        tap(Key::Up);
        check(box().find("\xE2\x80\xBA second") != std::string::npos, "history: ↑ recalls the newest message");
        check(box().find("line two") != std::string::npos, "history: a multi-line message comes back whole");
        tap(Key::Up);
        std::string sc = box();
        check(sc.find("\xE2\x80\xBA first thing") != std::string::npos &&
                  sc.find("\xE2\x80\xBA second") == std::string::npos,
              "history: ↑ again steps older");
        tap(Key::Up);
        check(box().find("\xE2\x80\xBA first thing") != std::string::npos, "history: the oldest holds");
        tap(Key::Down);
        check(box().find("\xE2\x80\xBA second") != std::string::npos, "history: ↓ steps newer");
        tap(Key::Down);
        check(box().find("\xE2\x80\xBA second") == std::string::npos, "history: ↓ past the newest empties the box");
        // Editing a recalled message turns it into a draft: ↑ stops stepping.
        tap(Key::Up);
        tap(Key::Char, 'X');
        tap(Key::Up);
        sc = box();
        check(sc.find("line twoX") != std::string::npos &&
                  sc.find("\xE2\x80\xBA first thing") == std::string::npos,
              "history: an edited recall is a draft, not a rung");
        session.pty().terminate();
      }

      // Claude's own /btw panel, opened in its terminal: its keys pass
      // through, and it is closed before a message is typed. (mico's side
      // questions go to their own thread, never to this panel.)
      {
        const std::string hist = base + "/.claude/projects/fixture/btw-fixture.jsonl";
        put(hist, R"({"type":"user","message":{"role":"user","content":"say PINEAPPLE"}})" "\n");
        const std::string got = base + "/btw-keys";
        std::string rule;
        for (int i = 0; i < 70; i++) rule += "\xE2\x96\x94";
        const std::string screen_bytes =
            "\xE2\x97\x8F PINEAPPLE\r\n" + rule + "\r\n\r\n    \x1b[1m/btw what fruit\x1b[0m\r\n\r\n"
            "      It was a SIDEANSWER pineapple.\r\n\r\n    \x1b[38;5;246m\xE2\x86\x91/\xE2\x86\x93 to scroll"
            " \xC2\xB7 Esc to close\x1b[39m\r\n";
        put(base + "/btw-screen", screen_bytes);
        LiveSession session;
        LiveSession::Launch launch;
        launch.agent = "claude";
        launch.cwd = project;
        launch.session_id = "btw-fixture";
        launch.argv = {"/bin/sh", "-c", "cat '" + base + "/btw-screen'; stty raw -echo; exec cat > '" + got + "'"};
        session.start(launch);
        session.set_geometry(80, 30);
        auto pane = make_session_pane(&session);
        pane->set_app(&app);
        Surface psf;
        psf.resize(80, 30);
        Painter pp(psf, Rect{0, 0, 80, 30});
        // The panel is on claude's screen, not in the chat: let it arrive.
        for (int i = 0; i < 200; i++) {
          session.pump();
          pane->render(pp, true);
          usleep(2000);
        }
        const auto keys = [&]() {
          std::string bytes;
          if (FILE* f = fopen(got.c_str(), "rb")) {
            char b[256];
            size_t n;
            while ((n = fread(b, 1, sizeof b, f)) > 0) bytes.append(b, n);
            fclose(f);
          }
          return bytes;
        };
        const auto settle = [&](size_t want) {
          // Each paced step waits for the agent to redraw, or 1.5 s; this
          // one never redraws.
          for (int i = 0; i < 2500 && keys().size() < want; i++) {
            session.pump();
            usleep(2000);
          }
        };
        KeyEvent down;
        down.key = Key::Down;
        pane->on_key(down);
        settle(3);
        check(keys() == "\x1b[B", "btw: ↓ scrolls claude's panel");
        // A message while the panel is up closes it first, then goes.
        pane->on_paste("next question");
        KeyEvent enter;
        enter.key = Key::Enter;
        pane->on_key(enter);
        settle(3 + 1 + 13);
        const std::string k = keys();
        check(k.starts_with("\x1b[B\x1b") && k.find("next question") != std::string::npos &&
                  k.find("next question") > 3,
              "btw: a message closes the panel with Esc before it is typed");
        session.pty().terminate();
      }

      // Sub-projects: in a folder of their own, a chat's folder decides;
      // in the project's own folder, only the chats put there.
      {
        std::filesystem::create_directories(project + "/web/src");
        const std::string dir = base + "/.claude/projects/subfix";
        const auto chat = [&](const std::string& id, const std::string& cwd, const std::string& said) {
          put(dir + "/" + id + ".jsonl", "{\"type\":\"user\",\"cwd\":\"" + cwd +
                                             "\",\"message\":{\"role\":\"user\",\"content\":\"" + said + "\"}}\n");
        };
        chat("sub-web", project + "/web/src", "web work");
        chat("sub-root", project, "root work");
        Store& st = app.store();
        st.scan();
        const auto find = [&](const std::string& id) -> const SessionRef* {
          for (const auto& pr : st.projects())
            if (pr.path == project)
              for (const auto& ss : pr.sessions)
                if (ss.id == id) return &ss;
          return nullptr;
        };
        check(!find("sub-web") && find("sub-root"), "sub: a chat under an untracked folder is not listed");
        check(st.add_subproject(project, "web", project + "/web"), "sub: one in a folder of its own");
        check(find("sub-web") && find("sub-web")->sub == "web", "sub: its folder's chats, however deep, join it");
        check(find("sub-root") && find("sub-root")->sub.empty(), "sub: the root's chats stay the project's");
        check(!st.add_subproject(project, "web", project), "sub: names are unique in a project");
        check(!st.add_subproject(project, "out", base), "sub: only inside the project");
        check(st.add_subproject(project, "notes", project), "sub: one in the project's own folder");
        check(find("sub-root")->sub.empty(), "sub: a same-folder sub-project claims nothing by folder");
        st.assign_sub(project, "claude", "sub-root", "notes");
        check(find("sub-root")->sub == "notes" && st.sub_of_path(find("sub-root")->path) == "notes",
              "sub: a chat put in one belongs to it");
        st.assign_sub(project, "claude", "sub-web", "");
        check(find("sub-web")->sub.empty(), "sub: taken out, even of the one its folder is in");
        st.assign_sub(project, "claude", "sub-web", "web");

        // The filter: the sub-project narrows every tab to its chats.
        int pi = -1;
        for (size_t i = 0; i < st.projects().size(); i++)
          if (st.projects()[i].path == project) pi = int(i);
        app.select_project(pi);
        app.select_sub("web");
        check(app.current_sub() && app.selected_cwd() == project + "/web", "sub: new chats run in its folder");
        const auto only = app.filtered_projects();
        check(only.size() == 1 && only[0].sessions.size() == 1 && only[0].sessions[0].id == "sub-web",
              "sub: the filter holds its chats only");
        check(app.in_filter(only[0].name, find("sub-web")->path) &&
                  !app.in_filter(only[0].name, find("sub-root")->path),
              "sub: in_filter agrees");
        check(app.view_filter().label.find("web") != std::string::npos, "sub: the filter names it");

        // Nested: a sub-project of a sub-project, in a folder of its own or in
        // its parent's, as deep as wanted.
        std::filesystem::create_directories(project + "/web/api/v1");
        chat("sub-api", project + "/web/api/v1", "api work");
        st.scan();
        check(find("sub-api") && find("sub-api")->sub == "web", "nested: before it, the parent's folder claims the chat");
        check(!st.add_subproject(project, "nope/api", project + "/web/api"), "nested: only in one that exists");
        check(!st.add_subproject(project, "web/out", project), "nested: only inside its parent's folder");
        check(!st.add_subproject(project, "web//x", project + "/web"), "nested: no empty name on the way");
        check(st.add_subproject(project, "web/api", project + "/web/api"), "nested: one in a folder of its own");
        check(find("sub-api")->sub == "web/api", "nested: the deepest folder claims the chat");
        check(find("sub-web")->sub == "web", "nested: the parent keeps its own");
        check(st.add_subproject(project, "web/api/v2", project + "/web/api"), "nested: a third level, in its parent's folder");
        check(find("sub-api")->sub == "web/api", "nested: one in its parent's folder claims nothing by folder");
        {
          std::vector<std::string> order;
          for (const auto& pr : st.projects())
            if (pr.path == project)
              for (const auto& sp : pr.subs) order.push_back(sp.name);
          check(order == std::vector<std::string>{"web", "web/api", "web/api/v2", "notes"},
                "nested: listed in tree order, each under what it is in");
        }
        app.select_sub("web");
        {
          const auto web = app.filtered_projects();
          check(web.size() == 1 && web[0].sessions.size() == 2 && app.in_filter(web[0].name, find("sub-api")->path),
                "nested: the parent's filter holds the chats of those nested in it");
        }
        app.select_sub("web/api");
        check(app.view_filter().label.find("web \xE2\x80\xBA api") != std::string::npos, "nested: the filter names the path");
        app.select_project(pi);
        st.assign_sub(project, "claude", "sub-api", "web/api/v2");
        check(find("sub-api")->sub == "web/api/v2", "nested: a chat put in the third level is there");
        check(st.rename_subproject(project, "web", "site"), "nested: renamed");
        check(find("sub-api")->sub == "site/api/v2" && find("sub-web")->sub == "site",
              "nested: a rename carries what is in it");
        check(!st.rename_subproject(project, "site/api", "other/api"), "nested: a rename keeps its parent");
        check(st.remove_subproject(project, "site/api/v2"), "nested: removed");
        check(find("sub-api")->sub == "site/api", "nested: its chats go to its parent");
        check(st.rename_subproject(project, "site", "web"), "nested: renamed back");
        check(st.remove_subproject(project, "web/api"), "nested: removed with what is in it");
        check(find("sub-api")->sub == "web", "nested: up to the parent again");
        app.select_sub("web");

        // The Projects list folds a folder or a sub-project away, keeps what
        // runs inside it marked on the folded row, says how many it hides,
        // and scrolls with a scrollbar when it is longer than the pane.
        {
          check(st.add_subproject(project, "web/api", project + "/web/api"), "fold: a nested sub-project again");
          LiveSession* inside = app.workspace().start_command({"/bin/sh", "-c", "sleep 30"}, project + "/web/api");
          auto list = make_project_list();
          list->set_app(&app);
          Surface lsf;
          lsf.resize(40, 40);
          const auto draw = [&] {
            Painter lp(lsf, Rect{0, 0, 40, 40});
            list->render(lp, true);
            return screen(lsf);
          };
          const auto row_of = [&](const std::string& sc, std::string_view what) {
            std::string out;
            size_t at = 0;
            while (at < sc.size()) {
              const size_t nl = sc.find('\n', at);
              const std::string line = sc.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
              if (line.find(what) != std::string::npos && out.empty()) out = line;
              if (nl == std::string::npos) break;
              at = nl + 1;
            }
            return out;
          };
          std::string sc = draw();
          check(row_of(sc, " api").find("\xE2\x96\xB8") == std::string::npos && row_of(sc, " web").find("\xE2\x96\xBE") != std::string::npos,
                "fold: a sub-project with others in it is open, ▾");
          const std::string name = std::filesystem::path(project).filename().string();
          const auto key = [&](Key k, char32_t ch = 0) {
            KeyEvent e;
            e.key = k;
            e.ch = ch;
            list->on_key(e);
            return draw();
          };
          // The chats are filtered to "web": ← folds it, ← again goes up to
          // the folder, and ← there folds the folder.
          check(app.current_sub() && app.current_sub()->name == "web", "fold: the list is on the sub-project");
          sc = key(Key::Left);
          check(row_of(sc, " web").find("\xE2\x96\xB8") != std::string::npos && row_of(sc, " web").find("+1") != std::string::npos &&
                    row_of(sc, " api").empty(),
                "fold: ← folds it; its nested one is not listed and is counted");
          check(row_of(sc, " web").find("\xE2\x97\x8B") != std::string::npos,
                "fold: what runs in a folded-away sub-project still marks the row it is folded into");
          sc = key(Key::Left);
          check(app.current_sub() == nullptr, "fold: ← on a folded one goes up to what it is in");
          sc = key(Key::Left);
          check(row_of(sc, name).find("\xE2\x96\xB8") != std::string::npos && row_of(sc, " web").empty() &&
                    row_of(sc, name).find("\xE2\x97\x8B") != std::string::npos,
                "fold: a folded folder hides its sub-projects and keeps their mark");
          {
            // A chat at work inside it: the folded row counts it, by state.
            std::filesystem::create_directories(base + "/foldbin");
            put(base + "/foldbin/claude",
                "#!/bin/sh\nprintf '\\342\\224\\200\\342\\224\\200\\342\\224\\200\\r\\n\\342\\235\\257 \\r\\n"
                "\\342\\224\\200\\342\\224\\200\\342\\224\\200\\r\\n  esc to interrupt\\r\\n'\nexec sleep 30\n");
            chmod((base + "/foldbin/claude").c_str(), 0755);
            const char* old_path = getenv("PATH");
            EnvScope fold_path("PATH", base + "/foldbin:" + (old_path ? old_path : "/bin"));
            app.spawn_continuation("claude", "sub-api", project + "/web/api/v1", false);
            LiveSession* busy = nullptr;
            for (LiveSession* l : app.live_sessions()) if (l->session_id() == "sub-api") busy = l;
            for (int i = 0; i < 200 && busy && !busy->busy(); i++) { app.workspace().service(false); usleep(10000); }
            sc = draw();
            const std::string folded_row = row_of(sc, name);
            check(busy && busy->busy() && folded_row.find("1 +3") != std::string::npos,
                  "fold: a folded row counts the chats inside it by state, before what it hides");
            // Opened, the count moves to the row that shows the chat.
            app.set_folded(App::fold_key(project), false);
            app.set_folded(App::fold_key(project, "web"), false);
            sc = draw();
            // (The chat was moved into "web" earlier, so "web" is its row.)
            check(row_of(sc, name).find("1") == std::string::npos && row_of(sc, " web").find("1") != std::string::npos,
                  "fold: open, each chat is counted on its own row");
            app.set_folded(App::fold_key(project, "web"), true);
            app.set_folded(App::fold_key(project), true);
            app.close_session(busy);
            // Reaped as the App does it, which forgets the chat it had selected.
            app.service();
          }
          // Kept with the view; the view file is put back as it was after.
          const std::string view_path = config_dir() + "/view";
          std::string vbuf;
          const bool had_view = fs::exists(view_path);
          const std::string old_view(fs::read_prefix(view_path, 1 << 20, vbuf));
          app.save_view_if_changed();
          const std::string saved(fs::read_prefix(view_path, 1 << 20, vbuf));
          check(saved.find("fold " + project + "\n") != std::string::npos &&
                    saved.find("fold " + project + "\\nweb\n") != std::string::npos,
                "fold: kept with the view");
          if (had_view) write_file_atomic(view_path, old_view);
          else unlink(view_path.c_str());
          // Space opens it again; → opens the sub-project.
          sc = key(Key::Char, U' ');
          check(row_of(sc, name).find("\xE2\x96\xBE") != std::string::npos && !row_of(sc, " web").empty(),
                "fold: Space opens a folded folder");
          sc = key(Key::Down);
          sc = key(Key::Right);
          check(!row_of(sc, " api").empty(), "fold: → opens a folded sub-project");
          // A click on its ▾ folds the one the chats are filtered to from
          // inside, and moves the selection onto it.
          app.select_sub("web/api");
          sc = draw();
          int web_y = -1;
          for (int y = 0; y < 40 && web_y < 0; y++) {
            std::string row;
            for (int x = 0; x < 40; x++) text::encode(lsf.at(x, y).cp, row);
            if (row.find("\xE2\x96\xBE") != std::string::npos && row.find(" web") != std::string::npos) web_y = y;
          }
          MouseEvent click;
          click.kind = MouseKind::Press;
          click.button = MouseButton::Left;
          click.pos = Point{4, web_y};
          list->on_mouse(click, Point{4, web_y});
          sc = draw();
          check(web_y >= 0 && row_of(sc, " api").empty() && app.current_sub() && app.current_sub()->name == "web",
                "fold: a click on ▾ folds it, and the filter follows onto it");
          app.set_folded(App::fold_key(project, "web"), false);
          // A pane too short for every row: a scrollbar in the last column.
          lsf.resize(40, 8);
          Painter small(lsf, Rect{0, 0, 40, 8});
          list->render(small, true);
          sc = screen(lsf);
          check(sc.find("\xE2\x96\x90") != std::string::npos, "fold: a list longer than its pane has a scrollbar");
          // Pressed at its foot it shows the end of the list; dragged back up,
          // past the pane even, the start again.
          const std::string at_start = sc;
          MouseEvent bar;
          bar.kind = MouseKind::Press;
          bar.button = MouseButton::Left;
          list->on_mouse(bar, Point{39, 5});  // the last line of its track: the "All folders" row and the button take the rest
          list->render(small, true);
          const std::string at_end = screen(lsf);
          bar.kind = MouseKind::Drag;
          list->on_mouse(bar, Point{12, -5});
          bar.kind = MouseKind::Release;
          list->on_mouse(bar, Point{12, -5});
          list->render(small, true);
          check(at_end != at_start && screen(lsf) == at_start, "fold: the scrollbar is pressed and dragged to scroll");
          app.close_session(inside);
          // Reaped as the App does it, which forgets the chat it had selected.
          app.service();
          check(st.remove_subproject(project, "web/api"), "fold: the nested one removed again");
          app.select_sub("web");
        }

        // Kept across a restart, and gone with the folder's own removal.
        Store again;
        again.scan();
        bool kept = false;
        for (const auto& pr : again.projects())
          if (pr.path == project)
            for (const auto& ss : pr.sessions) kept |= ss.id == "sub-root" && ss.sub == "notes";
        check(kept, "sub: sub-projects and their chats are kept");
        check(st.remove_subproject(project, "web"), "sub: removed");
        check(!find("sub-web"), "sub: its folder's chats go with it");
        st.remove_subproject(project, "notes");
        app.select_project(pi);
        std::filesystem::remove_all(dir);
        st.scan();
      }

      // Ctrl+K: any chat by name. A running one is focused, not started again.
      {
        const auto type = [&](std::string_view t) {
          for (char c : t) app.feed(InputEvent{InputEvent::Type::Key, KeyEvent{Key::Char, char32_t(c)}, {}, {}});
        };
        const auto press = [&](Key k) { app.feed(InputEvent{InputEvent::Type::Key, KeyEvent{k}, {}, {}}); };
        size_t running = app.live_sessions().size();
        app.open_switcher();
        app.draw(sf);
        check(screen(sf).find("Go to chat") != std::string::npos && screen(sf).find("Resume fixture") != std::string::npos,
              "the switcher lists chats by title");
        type("resume fix");
        press(Key::Enter);
        app.draw(sf);
        check(app.selected_live() && app.selected_live()->session_id() == sid &&
                  app.live_sessions().size() == running,
              "the switcher opens a running chat without starting another");
        check(screen(sf).find("Go to chat") == std::string::npos, "and closes");

        // Both activating the New chat row with Enter and clicking it use
        // the chooser, without launching the first agent before a choice.
        auto chats = make_chat_list();
        chats->set_app(&app);
        Painter cp(sf, {0, 0, sf.width(), sf.height()});
        chats->render(cp, true);
        chats->on_key({Key::End});
        chats->on_key({Key::Enter});
        app.draw(sf);
        check(screen(sf).find("New chat") != std::string::npos &&
                  screen(sf).find("codex") != std::string::npos && app.live_sessions().size() == running,
              "New chat: Enter offers the agent chooser and starts nothing");
        press(Key::Escape);
        chats->render(cp, true);
        int add_y = -1;
        for (int y = 0; y < sf.height(); y++) {
          std::string row;
          for (int x = 0; x < sf.width(); x++) text::encode(sf.at(x, y).cp, row);
          if (row.find("+ New chat") != std::string::npos) add_y = y;
        }
        check(add_y >= 0, "New chat: its row is visible");
        if (add_y >= 0) {
          chats->on_mouse({MouseKind::Press, MouseButton::Left}, {2, add_y});
          type("codex");
          press(Key::Enter);
          app.draw(sf);
          check(screen(sf).find("Run codex in") == std::string::npos &&
                    app.live_sessions().size() == running + 1 && app.selected_live() &&
                    app.selected_live()->cwd() == project,
                "New chat: clicking and choosing Codex starts in the current project without a folder prompt");
          running = app.live_sessions().size();
        }

        for (const std::string sub : {"chat-web", "chat-notes"}) {
          const std::string cwd = sub == "chat-web" ? project + "/web" : project;
          check(app.store().add_subproject(project, sub, cwd), "New chat: add a sub-project fixture");
          app.select_sub(sub);
          app.draw(sf);  // leaving the previous unused chat closes it
          running = app.live_sessions().size();
          chats->render(cp, true);
          chats->on_key({Key::End});
          chats->on_key({Key::Enter});
          type("codex");
          press(Key::Enter);
          check(app.live_sessions().size() == running + 1 && app.selected_live() &&
                    app.selected_live()->cwd() == cwd && app.live_sub(*app.selected_live()) == sub,
                "New chat: Enter starts in the selected sub-project and preserves its membership");
          running = app.live_sessions().size();
          app.select_sub("");
          app.draw(sf);
          running = app.live_sessions().size();
          app.store().remove_subproject(project, sub);
        }

        // F7: an agent, or any command, then where. Backspace on an empty
        // query steps back with the command still typed.
        app.open_new_agent();
        type("/bin/cat");
        app.draw(sf);
        check(screen(sf).find("Run \xE2\x80\x9C/bin/cat\xE2\x80\x9D") != std::string::npos,
              "new agent: what is typed can be run as it is");
        press(Key::Enter);
        app.draw(sf);
        check(screen(sf).find("Run /bin/cat in") != std::string::npos, "new agent: then where");
        press(Key::Backspace);
        app.draw(sf);
        check(screen(sf).find("New agent") != std::string::npos && screen(sf).find("\xE2\x80\xBA /bin/cat") != std::string::npos,
              "new agent: Backspace goes back with the command kept");
        press(Key::Enter);
        press(Key::Enter);  // the selected folder is first
        app.draw(sf);
        check(app.live_sessions().size() == running + 1, "new agent: Enter runs it in the folder");
        std::string recent;
        if (FILE* f = fopen((base + "/config/mico/commands").c_str(), "r")) {
          char line[256];
          if (fgets(line, sizeof line, f)) recent = line;
          fclose(f);
        }
        check(recent == "/bin/cat\n", "new agent: the command is remembered");
        for (LiveSession* s : app.live_sessions()) s->pty().terminate();

        // Tracking a folder: browse into it, Enter adds it.
        std::filesystem::create_directories(base + "/browse/inner");
        app.pick_folder();
        type("browse/");
        app.draw(sf);
        check(screen(sf).find("~/browse/inner/") != std::string::npos, "folder: browsing lists what is inside");
        press(Key::Enter);
        const auto& folders = app.store().folders();
        check(std::find(folders.begin(), folders.end(), base + "/browse/inner") != folders.end(),
              "folder: Enter tracks the one chosen");
      }
    }
    {
      // Archiving acts on the row that was right-clicked, starts nothing, and
      // takes the chat out of the list — also when its agent was running.
      const char* path_env = getenv("PATH");
      EnvScope search_path("PATH", base + "/bin:" + (path_env ? path_env : "/bin"));
      App app;
      app.select_stored(path);  // the selection is some other chat
      Surface sf; sf.resize(120, 32);
      app.draw(sf);
      auto list = make_chat_list();
      list->set_app(&app);
      Painter painter(sf, Rect{0, 0, 36, 18});
      const auto row_showing = [&](const std::string& text) {
        list->render(painter, true);
        for (int y = 0; y < 18; y++) {
          std::string row;
          for (int x = 0; x < 36; x++) text::encode(sf.at(x, y).cp, row);
          if (row.find(text) != std::string::npos) return y;
        }
        return -1;
      };
      const int y = row_showing("legacy");
      check(y >= 0, "the archive fixture chat is listed");
      // The menu: what is about the chat clicked, and only what applies.
      const auto labels = [](const std::vector<MenuItem>& items) {
        std::vector<std::string> out;
        for (const auto& it : items)
          if (!it.separator) out.push_back(it.label);
        return out;
      };
      const auto has = [](const std::vector<std::string>& v, std::string_view l) {
        return std::find(v.begin(), v.end(), std::string(l)) != v.end();
      };
      {
        const auto on_chat = labels(list->context_menu(Point{4, y}));
        check(has(on_chat, "Open") && has(on_chat, "Archive") && has(on_chat, "Copy path") &&
                  has(on_chat, "Resume chat") && has(on_chat, "Fork into a new chat") &&
                  !has(on_chat, "Stop agent") && !has(on_chat, "Show archived") && on_chat.size() <= 7,
              "menu: a stored chat's offers what applies to it, and no more than seven things");
        const auto off = labels(list->context_menu(Point{4, 17}));
        check(off.size() == 2 && has(off, "Show archived"), "menu: off a chat, the list's own: new chat, archived");
      }
      list->context_menu(Point{4, y});
      list->on_action("archive");
      app.draw(sf);
      check(app.live_sessions().empty(), "archiving a chat from its menu does not start its agent");
      check(app.store().archived("codex", "legacy") && row_showing("legacy") < 0,
            "an archived chat leaves the list");
      app.store().set_archived("codex", "legacy", false);

      check(app.spawn_continuation("codex", "legacy", project, false) &&
                app.live_sessions().size() == 1,
            "the archive fixture chat is running");
      for (int i = 0; i < 20; i++) { app.service(); app.draw(sf); usleep(2000); }
      // A running chat is listed under its session title, marked "ready".
      const int live_y = row_showing("ready");
      {
        const auto on_live = labels(list->context_menu(Point{4, live_y}));
        check(has(on_live, "Stop agent") && !has(on_live, "Resume chat"), "menu: a running chat's offers Stop, not Resume");
      }
      list->context_menu(Point{4, live_y});
      list->on_action("archive");
      app.draw(sf);
      check(live_y >= 0 && app.live_sessions().empty() && row_showing("ready") < 0 &&
                row_showing("legacy") < 0,
            "archiving an idle running chat stops its agent and hides it");
      app.store().set_archived("codex", "legacy", false);
    }
    {
      const char* path_env = getenv("PATH");
      EnvScope search_path("PATH", base + "/bin:" + (path_env ? path_env : "/bin"));
      App app;
      const std::string recent = dir + "rollout-recent-stop.jsonl";
      put(recent, R"({"type":"session_meta","payload":{"id":"recent-stop","cwd":)" + js::quote(project) + "}}\n");
      app.store().set_custom_name("codex", "recent-stop", "RECENT_STOP_CHAT");
      check(app.spawn_continuation("codex", "recent-stop", project, false), "recent stop fixture starts");
      Surface sf; sf.resize(120, 32);
      app.draw(sf);
      LiveSession* live = app.selected_live();
      auto list = make_chat_list(); list->set_app(&app);
      Painter painter(sf, {0, 0, 36, 18});
      const auto row_of = [&](std::string_view text) {
        list->render(painter, true);
        for (int y = 0; y < 18; y++) {
          std::string row;
          for (int x = 0; x < 36; x++) mico::text::encode(sf.at(x, y).cp, row);
          if (row.find(text) != std::string::npos) return y;
        }
        return -1;
      };
      const int y = row_of("RECENT_STOP_CHAT");
      if (live && y >= 0) {
        app.focus_session(live);
        app.feed(InputEvent{InputEvent::Type::Paste, {}, {}, "STOP_KEEP_DRAFT"});
        list->context_menu({4, y});
        list->on_action("stop");
        for (int i = 0; i < 200 && !live->exited(); i++) { app.service(); usleep(1000); }
        app.draw(sf);
        check(live->exited() && app.selected_live() == live && app.live_sessions().size() == 1 &&
                  screen(sf).find("STOP_KEEP_DRAFT") != std::string::npos,
              "stopping from the chat list retains the chat and its draft");
        check(row_of("RECENT_STOP_CHAT") >= 0 && row_of("stopped") >= 0,
              "a stopped chat stays listed before its transcript has been scanned");
        app.close_session(live);
        app.draw(sf);
        check(app.live_sessions().empty() && app.selected_path() == recent && row_of("RECENT_STOP_CHAT") >= 0,
              "closing a recent stopped pane refreshes saved history and retains its selection");
      } else check(false, "recent stop fixture is visible");
    }
    {
      // "Stop all agents" on a folder's menu closes every open chat of the
      // folder, its sub-projects' too; on a sub-project's, that one's alone.
      const char* path_env = getenv("PATH");
      EnvScope search_path("PATH", base + "/bin:" + (path_env ? path_env : "/bin"));
      std::filesystem::create_directories(project + "/stopall-web");
      for (const auto& [id, cwd] : {std::pair<std::string, std::string>{"stopall-root", project},
                                    {"stopall-web", project + "/stopall-web"}})
        put(dir + "rollout-" + id + ".jsonl",
            R"({"type":"session_meta","payload":{"id":)" + js::quote(id) + R"(,"cwd":)" + js::quote(cwd) + "}}\n");
      App app;
      check(app.store().add_subproject(project, "stopall-web", project + "/stopall-web"), "stop all: add a sub-project fixture");
      check(app.spawn_continuation("codex", "stopall-root", project, false) &&
                app.spawn_continuation("codex", "stopall-web", project + "/stopall-web", false) &&
                app.live_sessions().size() == 2,
            "stop all: two chats are open, one in the folder and one in its sub-project");
      Surface sf; sf.resize(120, 32);
      app.draw(sf);
      auto list = make_project_list(); list->set_app(&app);
      Painter painter(sf, Rect{0, 0, 36, 18});
      const auto row_of = [&](std::string_view text) {
        list->render(painter, true);
        for (int y = 0; y < 18; y++) {
          std::string row;
          for (int x = 0; x < 36; x++) text::encode(sf.at(x, y).cp, row);
          if (row.find(text) != std::string::npos) return y;
        }
        return -1;
      };
      const auto stop_all = [](const std::vector<MenuItem>& items) {
        for (const auto& it : items)
          if (it.action == "stop_all") return it;
        return MenuItem{"", "", false};
      };
      const int sub_y = row_of("stopall-web");
      check(sub_y >= 2, "stop all: the sub-project is listed under its folder");
      if (sub_y >= 2) {
        const int folder_y = sub_y - 2;  // two lines to a row
        check(stop_all(list->context_menu(Point{4, folder_y})).detail == "2 open" &&
                  stop_all(list->context_menu(Point{4, sub_y})).detail == "1 open",
              "stop all: each menu says how many chats it will stop");
        list->context_menu(Point{4, sub_y});
        list->on_action("stop_all");
        for (int i = 0; i < 50; i++) { app.service(); app.draw(sf); usleep(2000); }
        check(app.live_sessions().size() == 1 && app.live_sessions()[0]->session_id() == "stopall-root",
              "stop all: a sub-project's menu stops only its own chats");
        list->context_menu(Point{4, folder_y});
        list->on_action("stop_all");
        for (int i = 0; i < 50; i++) { app.service(); app.draw(sf); usleep(2000); }
        check(app.live_sessions().empty(), "stop all: a folder's menu stops all its chats");
        const MenuItem none = stop_all(list->context_menu(Point{4, folder_y}));
        check(none.action == "stop_all" && !none.enabled, "stop all: with nothing open it is offered, but cannot be chosen");
      }
    }
    std::filesystem::remove_all(base + "/.codex");
  }

  {
    // A file link opens only an absolute path in the editor: one from an
    // agent's text like file://+!cmd would be an editor option, not a file.
    App app;
    const size_t before = app.workspace().live().size();
    app.open_in_editor("file://+!true");
    app.open_in_editor("file://-c!true");
    check(app.workspace().live().size() == before, "a file link that is not an absolute path opens no editor");
  }

  {
    const std::string file = project + "/hover-preview.md";
    const std::string path = base + "/.claude/projects/hover-preview/hover-preview.jsonl";
    std::string document = "# FLOATING_MARKDOWN_HEADING\n\n**BOLD_PREVIEW** and `inline code`.\n\n";
    for (int i = 0; i < 60; i++) document += "PREVIEW_ROW_" + std::to_string(i) + "\n";
    put(file, document);
    put(path, "{\"type\":\"user\",\"cwd\":" + js::quote(project) +
        ",\"sessionId\":\"hover-preview\",\"message\":{\"content\":\"preview the file\"}}\n" +
        "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":" +
        js::quote("See [the Markdown file](" + file + ")") + "}]}}\n");
    App app;
    app.select_stored(path);
    Surface sf; sf.resize(120, 32);
    app.draw(sf);
    Point link{-1, -1};
    for (int y = 0; y < sf.height() && link.x < 0; y++)
      for (int x = 0; x < sf.width(); x++)
        if (links::url(sf.at(x, y).link) == "file://" + file) { link = {x, y}; break; }
    check(link.x >= 0 && app.wants_motion(), "visible file links request hover motion reporting");
    if (link.x >= 0) {
      const auto mouse = [&](MouseKind kind, Point at) {
        app.feed({InputEvent::Type::Mouse, {}, {kind, MouseButton::None, at}, {}});
        app.draw(sf);
      };
      const size_t sessions = app.live_sessions().size();
      mouse(MouseKind::Move, link);
      check(screen(sf).find("FLOATING_MARKDOWN_HEADING") != std::string::npos &&
                screen(sf).find("# FLOATING_MARKDOWN_HEADING") == std::string::npos &&
                screen(sf).find("Wheel: scroll") != std::string::npos,
            "hovering renders a floating Markdown preview without source markers");
      check(app.live_sessions().size() == sessions, "hovering a file never launches an editor");
      Point inside{-1, -1};
      for (int y = 0; y < sf.height() && inside.x < 0; y++) {
        std::string row;
        for (int x = 0; x < sf.width(); x++) text::encode(sf.at(x, y).cp, row);
        if (row.find("BOLD_PREVIEW") != std::string::npos) {
          for (int x = 0; x < sf.width(); x++)
            if (sf.at(x, y).cp == U'B' && (sf.at(x, y).st.a & attr::kBold)) { inside = {x, y}; break; }
        }
      }
      check(inside.x >= 0, "the preview preserves Markdown emphasis");
      if (inside.x >= 0) {
        mouse(MouseKind::Move, inside);
        check(screen(sf).find("FLOATING_MARKDOWN_HEADING") != std::string::npos,
              "moving into the floating preview keeps it open");
        for (int i = 0; i < 5; i++) mouse(MouseKind::WheelDown, inside);
        check(screen(sf).find("FLOATING_MARKDOWN_HEADING") == std::string::npos &&
                  screen(sf).find("PREVIEW_ROW_20") != std::string::npos &&
                  screen(sf).find("the Markdown file") != std::string::npos,
              "the wheel scrolls the preview while the chat stays in place");
      }
      mouse(MouseKind::Move, {0, 0});
      check(screen(sf).find("Wheel: scroll") == std::string::npos, "moving away dismisses the preview");
      mouse(MouseKind::Move, link);
      app.feed({InputEvent::Type::Key, {Key::Escape}, {}, {}});
      app.draw(sf);
      check(screen(sf).find("Wheel: scroll") == std::string::npos, "Escape dismisses a hover preview");
      mouse(MouseKind::Move, link);
      sf.resize(70, 12); app.draw(sf);
      check(screen(sf).find("preview the file") != std::string::npos,
            "resizing with a preview open retains the underlying chat");
    }
    std::filesystem::remove_all(base + "/.claude/projects/hover-preview");
  }

  {
    FilePreview preview;
    Surface sf; sf.resize(80, 24);
    const auto show = [&](const std::string& path) {
      sf.clear();
      preview.open("file://" + path);
      preview.render(sf, {0, 0, 80, 24}, {4, 0, 8, 1}, active_theme());
      return screen(sf);
    };
    const std::string binary = project + "/binary-preview.bin";
    put(binary, std::string("abc\0def", 7));
    check(show(binary).find("No text preview available") != std::string::npos,
          "binary links show a message instead of raw bytes");
    check(show(project + "/missing-preview.md").find("Cannot preview this file") != std::string::npos,
          "missing files have a readable preview error");
    const std::string pipe = project + "/preview-pipe";
    mkfifo(pipe.c_str(), 0600);
    check(show(pipe).find("Cannot preview this file") != std::string::npos,
          "a file link to a pipe never blocks the UI");
    unlink(pipe.c_str());
  }

  // Notes: a folder's TODO.md, read and changed a line at a time.
  {
    const auto slurp = [](const std::string& path) {
      std::ifstream f(path);
      return std::string(std::istreambuf_iterator<char>(f), {});
    };
    const std::string home = base + "/notes-home";
    const std::string todo = notes::todo_path(home);
    const std::string text =
        "# Work\n\nintro - [ ] not a task\n\n- [ ] first\n  goes on\n  - [x] nested\n    - detail\n\n"
        "```\n- [ ] in code\n```\n## Later\n* [X] old\n* [ ] twice\n* [ ] twice\n1. [ ] numbered\n- [link](x)\n- [ ]\n\nend\n";
    put(todo, text);
    std::vector<notes::Task> t = notes::parse_tasks(text);
    check(t.size() == 7 && t[0].text == "first" && t[0].section.empty() && !t[0].done && t[0].line == 4 &&
              t[1].text == "nested" && t[1].done && t[1].indent == 2 && t[2].text == "old" && t[2].done &&
              t[2].section == "Later" && t[5].text == "numbered" && t[6].text.empty(),
          "notes: tasks are read with their headings, code and links left out");

    check(notes::set_done(todo, t[4], true).empty(), "notes: a task is ticked");
    std::string want = text;
    want.replace(want.rfind("* [ ] twice"), 11, "* [x] twice");
    check(slurp(todo) == want, "notes: ticking changes that line's mark and nothing else");
    check(!notes::set_done(todo, t[4], true).empty() && slurp(todo) == want,
          "notes: a line that is no longer the one read is left alone");
    put(todo, "- [ ] new on top\n" + want);
    check(!notes::set_done(todo, t[0], true).empty(), "notes: so is one that moved");
    check(slurp(todo) == "- [ ] new on top\n" + want, "notes: and the file is as it was");

    put(todo, text);
    check(notes::add_task(home, "  added\nhere ").empty() &&
              slurp(todo).find("    - detail\n- [ ] added here\n\n```") != std::string::npos,
          "notes: a new task goes after the first section's last, past what is nested in it");
    check(notes::add_task(home, "for later", std::string("Later")).empty() &&
              slurp(todo).find("- [ ]\n- [ ] for later\n\nend\n") != std::string::npos,
          "notes: or at the end of the section named");
    check(!notes::add_task(home, " \n ").empty(), "notes: an empty task is not added");
    put(todo, "- [ ] one\r\n- [ ] two");
    notes::add_task(home, "three");
    check(slurp(todo) == "- [ ] one\r\n- [ ] two\n- [ ] three\n", "notes: a file without a last newline gets one");
    put(todo, "- [ ] one\r\n- [ ] two\r\n");
    notes::add_task(home, "three");
    notes::set_done(todo, notes::parse_tasks(slurp(todo))[1], true);
    check(slurp(todo) == "- [ ] one\r\n- [x] two\r\n- [ ] three\r\n", "notes: Windows line ends are kept");
    put(todo, "just prose");
    notes::add_task(home, "a task");
    check(slurp(todo) == "just prose\n\n- [ ] a task\n", "notes: a file with no list gets one at its end");

    // Through a link, and with the permissions it had.
    std::filesystem::remove(todo);
    put(home + "/real.md", "- [ ] linked\n");
    chmod((home + "/real.md").c_str(), 0664);
    std::filesystem::create_symlink("../real.md", todo);
    notes::set_done(todo, notes::parse_tasks("- [ ] linked\n")[0], true);
    struct stat st{};
    check(std::filesystem::is_symlink(todo) && slurp(home + "/real.md") == "- [x] linked\n" &&
              stat((home + "/real.md").c_str(), &st) == 0 && (st.st_mode & 0777) == 0664,
          "notes: a linked TODO.md stays a link, its file's permissions kept");

    put(todo, "- [ ] ship\n  the thing\n  - [ ] part\n      - deep\n- [ ] next\n");
    t = notes::parse_tasks(slurp(todo));
    check(notes::task_message(todo, t[0]) == "ship\nthe thing\n- [ ] part\n    - deep" &&
              notes::task_message(todo, t[1]) == "part\n- deep" && notes::task_message(todo, t[2]) == "next",
          "notes: a task as a message has what is under it, without its indent");

    std::string path;
    check(notes::new_note(home, "Design: the big / plan", &path).empty() && path == home + "/notes/Design-the-big-plan.md" &&
              slurp(path) == "# Design: the big / plan\n\n",
          "notes: a note is named after its title");
    put(path, "mine");
    check(notes::new_note(home, "Design: the big / plan", &path).empty() && slurp(path) == "mine",
          "notes: a note already there is not written over");
    check(!notes::new_note(home, "../", &path).empty(), "notes: a name that says nothing makes no note");

    check(notes::append(path, "more\n\n").empty() && slurp(path) == "mine\n\nmore\n" &&
              notes::append(path, "again").empty() && slurp(path) == "mine\n\nmore\n\nagain\n" &&
              !notes::append(path, " \n").empty() && !notes::append(home + "/notes/gone.md", "x").empty(),
          "notes: what is added to a note goes at its end, a blank line apart");

    put(home + "/docs/build.md", "how to build\n");
    put(home + "/CLAUDE.md", "@AGENTS.md\nSee docs/build.md, docs/gone.md and ../outside.md.\n");
    notes::Folder f = notes::read(home);
    check(!f.told && f.guides.size() == 2 && f.guides[0].name == "CLAUDE.md" && f.guides[1].name == "docs/build.md" &&
              f.notes.size() == 1 && f.notes[0].name == "Design-the-big-plan.md",
          "notes: the guides are the files agents read and those they name");
    check(notes::tell_agents(home).empty() && notes::read(home).told && notes::tell_agents(home).empty() &&
              slurp(home + "/AGENTS.md") == "# Agent guide\n\n" + notes::agents_line(home) + "\n",
          "notes: AGENTS.md is told of the notes once");
  }

  // Notes in a repository: one copy for all its work trees, out of git.
  {
    const std::string repo = base + "/notes repo", linked = repo + "/wt/feature";
    const auto sh = [](const std::string& c) { return system((c + " >/dev/null 2>&1").c_str()) == 0; };
    const std::string git = "git -c user.name=T -c user.email=t@example.com -C '" + repo + "' ";
    put(repo + "/pkg/a.txt", "a\n");
    check(sh("git init -q -b main '" + repo + "'") && sh(git + "add .") && sh(git + "commit -q -m one") &&
              sh(git + "worktree add -q '" + linked + "' -b feature"),
          "notes: fixture repository");
    check(notes::home_of(linked) == repo && notes::home_of(linked + "/pkg") == repo + "/pkg" &&
              notes::home_of(repo + "/pkg") == repo + "/pkg" && notes::home_of(base) == base,
          "notes: a linked work tree's are the main one's");
    check(notes::add_task(notes::home_of(linked), "shared").empty() && fs::exists(repo + "/notes/TODO.md") &&
              !fs::exists(linked + "/notes"),
          "notes: a todo added from a work tree goes to the main one");
    check(notes::add_task(repo + "/pkg", "in the package").empty(), "notes: a folder of the repository has its own");
    check(sh("test -z \"$(" + git + "status --porcelain -- notes pkg)\""), "notes: git does not see them");
    std::ifstream ex(repo + "/.git/info/exclude");
    const std::string rules(std::istreambuf_iterator<char>(ex), {});
    check(rules.find("\n/notes/\n") != std::string::npos && rules.find("\n/pkg/notes/\n") != std::string::npos,
          "notes: through the repository's own exclude file");
    const auto has = [](const std::vector<std::string>& v, const std::string& x) {
      return std::count(v.begin(), v.end(), x) == 1;
    };
    check(has(list_files(repo), "notes/TODO.md") && has(list_files(repo), "notes/") && has(list_files(repo), "pkg/a.txt"),
          "notes: \"@\" names them although git ignores them");
    const std::vector<std::string> there = list_files(linked);
    check(has(there, repo + "/notes/TODO.md") && has(there, "pkg/a.txt") && !has(there, "/"),
          "notes: and from a linked work tree, by their whole path");

    // One the user has made is theirs to track.
    const std::string own = base + "/notes-tracked";
    put(own + "/notes/plan.md", "plan\n");
    check(sh("git init -q '" + own + "'") && notes::add_task(own, "x").empty() &&
              sh("test -n \"$(git -C '" + own + "' status --porcelain)\""),
          "notes: a notes folder already there is not hidden from git");
  }

  // The Notes tab.
  {
    const std::string place = base + "/tab-notes", sub = place + "/web";
    std::filesystem::create_directories(sub);
    put(place + "/AGENTS.md", "# Guide\n\nGUIDE_BODY\n");
    put(place + "/notes/ideas.md", "# Ideas\n\nIDEA_BODY\n");
    put(place + "/notes/TODO.md", "# Todo\n\n## Now\n- [ ] ship it\n- [x] was done\n");
    put(sub + "/notes/TODO.md", "- [ ] fix the page\n- [x] page done\n");
    const auto slurp = [](const std::string& path) {
      std::ifstream f(path);
      return std::string(std::istreambuf_iterator<char>(f), {});
    };
    EnvScope visual("VISUAL", "/bin/sh -c 'echo EDITED >> \"$1\"' editor");
    App app;
    app.store().add_folder(place, false);
    app.store().add_subproject(place, "web", sub);
    for (size_t i = 0; i < app.store().projects().size(); i++)
      if (app.store().projects()[i].path == place) app.select_project(int(i));
    app.run_command("notes");
    Surface sf; sf.resize(170, 40);
    const auto draw = [&] { app.draw(sf); return screen(sf); };
    const auto key = [&](KeyEvent k) { app.feed(InputEvent{InputEvent::Type::Key, k, {}, {}}); };
    const auto type = [&](std::string_view t) { for (const char c : t) key(KeyEvent{Key::Char, char32_t(c)}); };
    draw();
    std::string shown = draw();
    const auto has = [&](const char* w) { return shown.find(w) != std::string::npos; };
    check(has("ship it") && has("was done") && has("ideas.md") && has("AGENTS.md") && has("2 to do") &&
              has("fix the page") && !has("page done"),
          "the Notes tab lists the folder's todos, notes and guides, and what its sub-projects have open");
    type(" ");
    shown = draw();
    check(slurp(place + "/notes/TODO.md").find("- [x] ship it") != std::string::npos && has("1 to do") &&
              has("done: ship it"),
          "space ticks the selected todo in its file");
    type(" ");
    check(slurp(place + "/notes/TODO.md").find("- [ ] ship it") != std::string::npos, "and unticks it");
    type("h");
    shown = draw();
    check(!has("\xE2\x98\x91 was done\xE2\x94\x82") && has("h show done"), "h hides what is done");
    type("h");
    type("n");
    type("say so");
    key(KeyEvent{Key::Enter});
    check(slurp(place + "/notes/TODO.md") == "# Todo\n\n## Now\n- [ ] ship it\n- [x] was done\n- [ ] say so\n",
          "n adds a todo to the section the selection is in");
    app.run_command("todo from anywhere: a task");
    check(slurp(place + "/notes/TODO.md").ends_with("- [ ] from anywhere: a task\n"), ":todo adds one to the selected folder");
    shown = draw();
    check(has("from anywhere: a task"), "and the tab shows it at once");

    // Down past the tasks to the note, then the guide.
    for (int i = 0; i < 4; i++) key(KeyEvent{Key::Down});
    shown = draw();
    check(has("IDEA_BODY"), "a note selected is shown beside the list");
    key(KeyEvent{Key::Down});
    shown = draw();
    check(has("GUIDE_BODY"), "and so is a guide");
    key(KeyEvent{Key::Down});
    shown = draw();
    check(has("AGENTS.md would gain this line"), "what agents would be told is shown first");
    key(KeyEvent{Key::Enter});
    shown = draw();
    check(slurp(place + "/AGENTS.md").find("notes/TODO.md") != std::string::npos && !has("point agents to these notes"),
          "Enter adds it to AGENTS.md");

    // Enter on a note edits it, and comes back when the editor exits.
    key(KeyEvent{Key::Home});
    for (int i = 0; i < 4; i++) key(KeyEvent{Key::Down});
    key(KeyEvent{Key::Enter});
    for (int i = 0; i < 300; i++) {
      app.draw(sf);
      app.service();
      if (i > 5 && !app.has_live()) break;
      usleep(10000);
    }
    shown = draw();
    check(slurp(place + "/notes/ideas.md").find("EDITED") != std::string::npos, "Enter opens the note in $EDITOR");
    check(!app.has_live() && has("Guides for agents") && has("EDITED"), "and the tab is back when the editor exits");

    // Every folder: what is open, by folder; Enter goes to one.
    type("a");
    shown = draw();
    check(has("all folders") && has("tab-notes \xE2\x80\xBA web") && has("ship it") && !has("ideas.md") && !has("was done\xE2\x94\x82"),
          "over all folders the tab lists what is open in each");
    key(KeyEvent{Key::End});
    key(KeyEvent{Key::Up});
    key(KeyEvent{Key::Enter});
    draw();
    shown = draw();
    check(!app.all_folders() && app.current_sub() && app.current_sub()->name == "web" && has("page done"),
          "Enter on a folder's heading goes to it");

    // A todo starts a chat: the agent is asked for, the message waits.
    put(base + "/notes-bin/codex", "#!/bin/sh\nexec sleep 60\n");
    chmod((base + "/notes-bin/codex").c_str(), 0755);
    {
      EnvScope path("PATH", base + "/notes-bin:" + getenv("PATH"));
      put(sub + "/notes/TODO.md", "- [ ] fix the page\n  - [ ] and its title\n");
      app.set_all_folders(true);
      app.select_sub("");
      draw();
      key(KeyEvent{Key::End});
      key(KeyEvent{Key::Up});
      type("c");
      shown = draw();
      check(has("New chat: fix the page") && has("codex") && !app.has_live(), "c on a todo asks which agent, and starts none yet");
      type("codex");
      key(KeyEvent{Key::Enter});
      draw();
      shown = draw();
      LiveSession* s = app.selected_live();
      check(s && s->agent() == "codex" && s->cwd() == sub && app.current_sub() && app.current_sub()->name == "web",
            "the chat runs in the todo's folder, whatever was selected");
      check(has("fix the page") && has("- [ ] and its title"), "the todo waits in its message box, with what is under it");
      app.select_sub("");
      draw();
      check(app.live_sessions().size() == 1, "and keeps the chat open while it is not sent");
      for (LiveSession* l : app.live_sessions()) app.close_session(l);
      app.service();
    }

    // A message goes to a note, from its menu.
    {
      const std::string chat = base + "/.claude/projects/note-chat/note-chat.jsonl";
      put(chat, "{\"type\":\"user\",\"cwd\":" + js::quote(place) + ",\"sessionId\":\"note-chat\",\"message\":{\"content\":\"how so\"}}\n" +
                    "{\"type\":\"ai-title\",\"aiTitle\":\"Asking why\",\"sessionId\":\"note-chat\"}\n" +
                    "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"REPLY **bold**\\n\\n- because\"}]}}\n" +
                    "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"tool_use\",\"id\":\"n1\",\"name\":\"Bash\",\"input\":{\"command\":\"TOOLROW\"}}]}}\n");
      app.store().scan();
      for (size_t i = 0; i < app.store().projects().size(); i++)
        if (app.store().projects()[i].path == place) app.select_project(int(i));
      app.select_stored(chat);
      app.open_tab(0);
      draw();
      const auto menu_on = [&](const char* word) {
        shown = draw();
        std::string row;
        for (int y = 0; y < sf.height(); y++) {
          row.clear();
          for (int x = 0; x < sf.width(); x++) text::encode(sf.at(x, y).cp ? sf.at(x, y).cp : U' ', row);
          const size_t at = row.find(word);
          if (at == std::string::npos) continue;
          const int x = text::str_width(std::string_view(row).substr(0, at));
          app.feed({InputEvent::Type::Mouse, {}, {MouseKind::Press, MouseButton::Right, {x, y}}, {}});
          break;
        }
        shown = draw();
      };
      menu_on("TOOLROW");
      check(has("Copy this message") && !has("Save to a note"), "a tool call is not a message to keep");
      key(KeyEvent{Key::Escape});
      menu_on("REPLY");
      check(has("Save to a note"), "a reply's menu offers to save it");
      type("save to");
      key(KeyEvent{Key::Enter});
      shown = draw();
      check(has("ideas.md") && has("A new note"), "to one of the folder's notes, or a new one");
      type("ideas");
      key(KeyEvent{Key::Enter});
      const std::string ideas = slurp(place + "/notes/ideas.md");
      check(ideas.starts_with("# Ideas\n") && ideas.find("\n\nFrom a Claude") != std::string::npos &&
                ideas.find("Asking why") != std::string::npos && ideas.ends_with(":\n\nREPLY **bold**\n\n- because\n"),
            "it is added as the agent wrote it, with where it is from");
      menu_on("REPLY");
      type("save to");
      key(KeyEvent{Key::Enter});
      type("Why it is so");
      key(KeyEvent{Key::Enter});
      check(slurp(place + "/notes/Why-it-is-so.md").starts_with("# Why it is so\n\nFrom a Claude"), "a new name makes a new note");
      shown = draw();
      check(app.current_session() && has("REPLY") && has("saved to"), "and the chat stays open");
      std::filesystem::remove_all(base + "/.claude/projects/note-chat");
      app.run_command("notes");
      app.select_sub("web");
    }

    // A phone's width: the same rows, the file under them.
    sf.resize(60, 30);
    draw();
    shown = draw();
    check(has("fix the page") && has("nothing yet") == false, "the tab fits a narrow terminal");
    app.store().remove_folder(place);
  }

  for (int format = 0; format < 5; format++) {
    // File links must show the command's terminal, not an empty chat. Use a
    // reader that stays alive after displaying the actual file, without
    // requiring an editor to be installed in the test environment.
    const std::string name = format >= 3 ? "file-link (100%).txt" : "file-link.txt";
    const std::string file = project + "/" + name;
    const std::string path = base + "/.claude/projects/file-link/file-link.jsonl";
    put(file, "FILE_LINK_VISIBLE_CONTENT\n");
    const std::string target = "file://" + project + "/" +
        (format >= 3 ? "file-link%20%28100%25%29.txt" : name) + "#L1";
    const std::string answer = format == 0 ? "See file-link.txt:1" :
        format == 1 ? "See [the file](" + file + ":1)" :
        format == 2 ? "See [the file](./file-link.txt#L1)" :
        format == 3 ? "See [the file](<" + file + ":1>)" :
                      "See [the file](" + target + ")";
    put(path, "{\"type\":\"user\",\"cwd\":" + js::quote(project) +
              ",\"sessionId\":\"file-link\",\"message\":{\"content\":\"open the file\"}}\n" +
              "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":" +
              js::quote(answer + "\n[Browser](https://example.org/path#section)") + "}]}}\n");
    EnvScope visual("VISUAL", "/bin/sh -c 'shift; cat \"$@\"; exec sleep 60' file-reader");
    App app;
    app.select_stored(path);
    Surface sf; sf.resize(120, 32);
    app.draw(sf);
    Point link{-1, -1};
    for (int y = 0; y < sf.height() && link.x < 0; ++y)
      for (int x = 0; x < sf.width(); ++x)
        if (links::url(sf.at(x, y).link) == target) { link = {x, y}; break; }
    check(link.x >= 0, "the existing file is clickable in the chat");
    if (link.x >= 0) {
      const auto click = [&](Point at, bool ctrl_press, bool ctrl_release) {
        for (MouseKind kind : {MouseKind::Press, MouseKind::Release}) {
          MouseEvent m{kind, MouseButton::Left, at};
          m.ctrl = kind == MouseKind::Press ? ctrl_press : ctrl_release;
          app.feed({InputEvent::Type::Mouse, {}, m, {}});
        }
      };
      const size_t sessions = app.live_sessions().size();
      click(link, true, true);
      check(app.take_open_url() == file_url(file) && app.live_sessions().size() == sessions,
            "Ctrl+click opens the file with the client's default app, without its line fragment");
      click(link, true, false);
      check(app.take_open_url() == file_url(file) && app.live_sessions().size() == sessions,
            "Ctrl+click remembers Ctrl from the press when it is released before the mouse");
      Point web{-1, -1};
      for (int y = 0; y < sf.height() && web.x < 0; ++y)
        for (int x = 0; x < sf.width(); ++x)
          if (links::url(sf.at(x, y).link) == "https://example.org/path#section") { web = {x, y}; break; }
      check(web.x >= 0, "the web link is clickable in the chat");
      if (web.x >= 0) {
        click(web, true, true);
        check(app.take_open_url() == "https://example.org/path#section",
              "Ctrl+click sends a web URL and its fragment to the client's default browser");
      }
      MouseEvent drag{MouseKind::Press, MouseButton::Left, link};
      drag.ctrl = true;
      app.feed({InputEvent::Type::Mouse, {}, drag, {}});
      drag.kind = MouseKind::Drag;
      drag.pos.x += 2;
      app.feed({InputEvent::Type::Mouse, {}, drag, {}});
      drag.kind = MouseKind::Release;
      app.feed({InputEvent::Type::Mouse, {}, drag, {}});
      app.draw(sf);
      check(app.take_open_url().empty() && app.live_sessions().size() == sessions,
            "Ctrl+drag selects text without opening its link");
      for (MouseKind kind : {MouseKind::Press, MouseKind::Release})
        app.feed(InputEvent{InputEvent::Type::Mouse, {}, MouseEvent{kind, MouseButton::Left, link}, {}});
      bool visible = false;
      for (int i = 0; i < 200 && !visible; ++i) {
        app.service(); app.draw(sf); usleep(5000);
        visible = screen(sf).find("FILE_LINK_VISIBLE_CONTENT") != std::string::npos;
      }
      check(visible, "clicking a file shows its contents in the command's terminal");
      app.feed(InputEvent{InputEvent::Type::Key, KeyEvent{Key::F2}, {}, {}});
      app.draw(sf);
      check(screen(sf).find("FILE_LINK_VISIBLE_CONTENT") != std::string::npos,
            "F2 does not hide a file command behind an unsupported chat view");
    }
    for (auto* s : app.live_sessions()) s->pty().terminate();
    std::filesystem::remove_all(base + "/.claude/projects/file-link");
  }

  {
    // A released selection follows the transcript, including when both ends
    // leave the viewport. Copying it again must still give the original text.
    const std::string path = base + "/.claude/projects/selection/selection-scroll.jsonl";
    std::string answer;
    for (int i = 0; i < 100; ++i) answer += "Selection row " + std::to_string(i) + " stays attached\n";
    put(path, "{\"type\":\"user\",\"cwd\":" + js::quote(project) +
              ",\"sessionId\":\"selection-scroll\",\"message\":{\"content\":\"Scroll fixture\"}}\n" +
              "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":" +
              js::quote(answer) + "}]}}\n");
    for (bool backwards : {false, true}) {
      App app;
      app.select_stored(path);
      Surface sf; sf.resize(120, 32);
      app.draw(sf);
      const auto locate = [&](std::string_view word) {
        for (int y = 0; y < sf.height(); ++y) {
          std::string line;
          for (int x = 0; x < sf.width(); ++x) text::encode(sf.at(x, y).cp, line);
          const size_t at = line.find(word);
          if (at != std::string::npos) return Point{text::str_width(line.substr(0, at)), y};
        }
        return Point{-1, -1};
      };
      const Point start = locate("Selection row 85");
      const Point end = locate("Selection row 87");
      check(start.x >= 0 && end.x >= 0, "scroll selection fixture is visible");
      if (start.x < 0 || end.x < 0) continue;
      const Point last{end.x + 15, end.y};
      const auto mouse = [&](MouseKind kind, Point pt) {
        app.feed(InputEvent{InputEvent::Type::Mouse, {}, MouseEvent{kind, MouseButton::Left, pt}, {}});
      };
      mouse(MouseKind::Press, backwards ? last : start);
      mouse(MouseKind::Drag, backwards ? start : last);
      mouse(MouseKind::Release, backwards ? start : last);
      app.draw(sf);
      const std::string copied = app.take_clipboard();
      check(copied.starts_with("Selection row 85") && copied.ends_with("Selection row 87"),
            "scroll selection copies its partial first and last lines");
      const auto highlighted = [&](Point p) { return (sf.at(p.x, p.y).st.a & attr::kReverse) != 0; };
      check(highlighted(start), "selection initially highlights its text");
      mouse(MouseKind::WheelUp, start);
      app.draw(sf);
      Point moved = locate("Selection row 85");
      check(moved.y == start.y + 3 && highlighted(moved), "wheel up moves the highlight with its transcript row");
      check(!highlighted(start), "scrolling does not highlight replacement text at the old screen position");
      for (int n = 0; n < 20; ++n) { mouse(MouseKind::WheelUp, start); app.draw(sf); }
      bool any = false;
      for (int y = 1; y < sf.height() - 1; ++y)
        for (int x = start.x; x <= last.x; ++x) any |= highlighted({x, y});
      check(!any, "an offscreen selection leaves no highlight on unrelated content or controls");
      app.feed(InputEvent{InputEvent::Type::Key, KeyEvent{Key::Char, 'c', true}, {}, {}});
      app.draw(sf);
      check(app.take_clipboard() == copied, "Ctrl+C preserves the original selection while it is offscreen");
      for (int n = 0; n < 21; ++n) { mouse(MouseKind::WheelDown, start); app.draw(sf); }
      moved = locate("Selection row 85");
      check(moved.y == start.y && highlighted(moved), "wheel down restores the selection on the same text");
      sf.resize(110, 32);
      app.draw(sf);
      const Point resized = locate("Selection row 85");
      check(resized.x >= 0 && !highlighted(resized), "changing wrap width clears stale selection coordinates");
    }
    std::filesystem::remove_all(base + "/.claude/projects/selection");
  }

  {
    // Ctrl+C with text highlighted copies it. It must not reach the agent as
    // an interrupt, or detach mico.
    const std::string got = base + "/ctrl-c-received";
    App app;
    Surface sf; sf.resize(120, 32);
    app.spawn_raw({"/bin/sh", "-c", "printf 'SELECTME here'; stty raw -echo; exec cat > '" + got + "'"}, project);
    int sx = -1, sy = -1;
    for (int i = 0; i < 200 && sx < 0; i++) {
      app.service(); app.draw(sf); usleep(5000);
      const std::string all = screen(sf);
      const size_t at = all.find("SELECTME");
      if (at == std::string::npos) continue;
      sy = int(std::count(all.begin(), all.begin() + long(at), '\n'));
      const size_t line = all.rfind('\n', at);
      sx = text::str_width(all.substr(line == std::string::npos ? 0 : line + 1, at - (line == std::string::npos ? 0 : line + 1)));
    }
    check(sx >= 0, "the selection fixture text is on screen");
    const auto mouse = [&](MouseKind kind, int x) {
      MouseEvent m{kind, MouseButton::Left, Point{x, sy}};
      app.feed(InputEvent{InputEvent::Type::Mouse, {}, m, {}});
    };
    mouse(MouseKind::Press, sx);
    mouse(MouseKind::Drag, sx + 4);
    mouse(MouseKind::Drag, sx + 7);
    mouse(MouseKind::Release, sx + 7);
    app.draw(sf);
    app.take_clipboard();  // the copy the release made
    app.feed(InputEvent{InputEvent::Type::Key, KeyEvent{Key::Char, 'c', true}, {}, {}});
    app.draw(sf);
    const std::string clip = app.take_clipboard();
    for (int i = 0; i < 20; i++) { app.service(); usleep(2000); }
    std::string received;
    { std::ifstream f(got); received.assign(std::istreambuf_iterator<char>(f), {}); }
    check(clip.find("SELECTME") != std::string::npos, "Ctrl+C over a selection copies it");
    check(received.find('\x03') == std::string::npos, "Ctrl+C over a selection does not interrupt the agent");
    check(app.running(), "Ctrl+C over a selection does not detach mico");
    for (auto* s : app.live_sessions()) s->pty().terminate();
  }

  {
    // The editing keys, as the terminal's bytes, act on the draft and never
    // reach the agent: Ctrl+Backspace deletes a word, Ctrl+Z brings it back,
    // Ctrl+A then Ctrl+X cuts the whole draft to the clipboard.
    const std::string got = base + "/edit-keys-received";
    // The command catalog also invokes claude in the background. Its SDK
    // initialize request is independent of input sent to the live chat.
    put(base + "/edit-bin/claude", "#!/bin/sh\nfor arg in \"$@\"; do\n"
        "  if [ \"$arg\" = --no-session-persistence ]; then exit 0; fi\ndone\n"
        "stty raw -echo\nexec cat > '" + got + "'\n");
    chmod((base + "/edit-bin/claude").c_str(), 0755);
    const char* path_env = getenv("PATH");
    EnvScope search_path("PATH", base + "/edit-bin:" + (path_env ? path_env : "/bin"));
    App app;
    Surface sf; sf.resize(120, 32);
    app.spawn_agent("claude", project);
    for (int i = 0; i < 20; i++) { app.service(); app.draw(sf); usleep(2000); }
    app.focus_session(app.selected_live());
    const auto keys = [&](const char* bytes) {
      InputDecoder d;
      d.feed(bytes);
      while (auto e = d.next()) app.feed(*e);
      app.draw(sf);
    };
    app.feed(InputEvent{InputEvent::Type::Paste, {}, {}, "DRAFT_ONE DRAFT_TWO"});
    keys("\x08");  // Ctrl+Backspace
    check(screen(sf).find("DRAFT_ONE") != std::string::npos &&
              screen(sf).find("DRAFT_T") == std::string::npos,
          "Ctrl+Backspace deletes the word before the cursor");
    keys("\x1a");  // Ctrl+Z
    check(screen(sf).find("DRAFT_ONE DRAFT_TWO") != std::string::npos, "Ctrl+Z undoes it");
    keys("\x1b\x7f");  // Alt+Backspace
    check(screen(sf).find("DRAFT_T") == std::string::npos, "Alt+Backspace deletes a word too");
    keys("\x1a");  // Ctrl+Z
    check(screen(sf).find("DRAFT_ONE DRAFT_TWO") != std::string::npos, "undo again");
    keys("\x19");  // Ctrl+Y
    check(screen(sf).find("DRAFT_ONE") != std::string::npos &&
              screen(sf).find("DRAFT_T") == std::string::npos,
          "Ctrl+Y redoes");
    keys("\x19");  // nothing left to redo: still not the agent's
    keys("\x1a");
    app.take_clipboard();
    keys("\x01\x18");  // Ctrl+A, Ctrl+X
    const std::string clip = app.take_clipboard();
    check(clip == "DRAFT_ONE DRAFT_TWO" && screen(sf).find("DRAFT_ONE") == std::string::npos,
          "Ctrl+A then Ctrl+X cuts the draft to the clipboard");
    for (int i = 0; i < 20; i++) { app.service(); usleep(2000); }
    std::string received;
    { std::ifstream f(got); received.assign(std::istreambuf_iterator<char>(f), {}); }
    check(received.empty(), "editing keys never reach the agent");
    if (!received.empty()) {
      std::string hex;
      for (unsigned char c : received) { char b[8]; snprintf(b, sizeof b, "%02x ", c); hex += b; }
      fprintf(stderr, "received: %s\n", hex.c_str());
    }
    for (auto* s : app.live_sessions()) s->pty().terminate();
  }

  {
    // Leaving a fresh blank chat should stop its process, while anything the
    // user has written, sent or queued keeps its session and draft intact.
    put(base + "/unused-bin/claude", "#!/bin/sh\nexec cat\n");
    chmod((base + "/unused-bin/claude").c_str(), 0755);
    put(base + "/unused-bin/codex", "#!/bin/sh\n"
        "[ \"$1\" = --help ] && exit 0\n"
        "if [ -n \"$UNUSED_CHAT_CODEX_FILE\" ]; then\n"
        "  while [ ! -f \"$UNUSED_CHAT_CODEX_FILE\" ]; do sleep 0.01; done\n"
        "  exec 9>>\"$UNUSED_CHAT_CODEX_FILE\"\n"
        "fi\nexec cat\n");
    chmod((base + "/unused-bin/codex").c_str(), 0755);
    const char* path_env = getenv("PATH");
    EnvScope search_path("PATH", base + "/unused-bin:" + (path_env ? path_env : "/bin"));
    const std::string saved = base + "/.claude/projects/unused/unused-existing.jsonl";
    put(saved, "{\"type\":\"user\",\"cwd\":" + js::quote(project) +
        ",\"sessionId\":\"unused-existing\",\"message\":{\"content\":\"An existing conversation\"}}\n");
    const std::string empty_codex = base + "/.codex/sessions/2026/10/25/rollout-unused-new-chat.jsonl";
    for (int mode = 0; mode < 11; ++mode) {
      EnvScope rollout("UNUSED_CHAT_CODEX_FILE", mode == 9 ? empty_codex : "");
      App app;
      Surface sf; sf.resize(120, 32);
      if (mode == 6) app.spawn_raw({"/bin/cat"}, project);
      else if (mode == 10) app.spawn_raw({"claude", "--initial-prompt", "EXPLICIT_COMMAND"}, project);
      else if (mode == 7 || mode == 8) app.spawn_continuation("claude", "unused-existing", project, mode == 8);
      else if (mode == 9) app.spawn_agent("codex", project);
      else app.spawn_agent("claude", project);
      app.draw(sf);
      LiveSession* s = app.selected_live();
      check(s != nullptr, "unused chat fixture starts");
      if (!s) continue;
      const uint64_t serial = s->serial();
      if (mode == 0) {
        app.select_live(s); app.draw(sf);
        check(app.live_sessions().size() == 1, "selecting the same new chat keeps it open");
        app.open_tab(1); app.draw(sf); app.open_tab(0); app.draw(sf);
        check(app.live_sessions().size() == 1, "switching tabs does not abandon a new chat");
      } else if (mode == 1) {
        app.feed({InputEvent::Type::Paste, {}, {}, "KEEP_UNUSED_DRAFT"});
      } else if (mode == 2) {
        check(s->send_parts({MessagePart{false, "FIRST_MESSAGE"}}), "first message is accepted");
      } else if (mode == 3) {
        s->enqueue({MessagePart{false, "QUEUED_FIRST_MESSAGE"}});
      } else if (mode == 4 || mode == 5) {
        app.feed({InputEvent::Type::Key, KeyEvent{Key::F2}, {}, {}});
        if (mode == 4) app.feed({InputEvent::Type::Key, KeyEvent{Key::Char, 'x'}, {}, {}});
        else app.feed({InputEvent::Type::Paste, {}, {}, "RAW_FIRST_MESSAGE"});
      } else if (mode == 9) {
        put(empty_codex, "{\"type\":\"session_meta\",\"payload\":{\"id\":\"unused-new-chat\",\"cwd\":" +
            js::quote(project) + "}}\n");
        // Discovery requires the actual PTY child to own the rollout file.
        for (int i = 0; i < 200 && s->transcript().empty(); ++i) { s->pump(); usleep(10000); }
        check(s->transcript() == empty_codex, "an empty Codex chat can already have a metadata transcript");
      }
      app.select_stored(saved);
      app.draw(sf);
      if (mode == 0 || mode == 9) {
        check(app.live_sessions().empty(), "switching to a stored chat closes an unused new agent");
      } else {
        const auto live = app.live_sessions();
        check(live.size() == 1 && live.front()->serial() == serial,
              "drafts, messages, queues, raw input, commands, resumes and forks survive switching chats");
        if (mode == 1 && live.size() == 1) {
          app.select_live(live.front()); app.draw(sf);
          check(screen(sf).find("KEEP_UNUSED_DRAFT") != std::string::npos,
                "a new chat's draft is restored when returning to it");
        }
      }
    }
    {
      App app;
      Surface sf; sf.resize(120, 32);
      app.spawn_agent("claude", project); app.draw(sf);
      app.spawn_agent("claude", project); app.draw(sf);
      check(app.live_sessions().size() == 1 && app.selected_live() == app.live_sessions().front(),
            "starting another chat closes the unused one");
      int other_index = -1;
      for (size_t i = 0; i < app.store().projects().size(); ++i)
        if (app.store().projects()[i].path == other) other_index = int(i);
      check(other_index >= 0, "the other project is available for unused chat cleanup");
      app.select_project(other_index); app.draw(sf);
      check(app.live_sessions().empty(), "switching projects closes a fresh blank chat");
    }
    std::filesystem::remove_all(base + "/.claude/projects/unused");
    std::filesystem::remove(empty_codex);
  }

  {
    put(base + "/draft-bin/claude", "#!/bin/sh\nexec cat\n");
    chmod((base + "/draft-bin/claude").c_str(), 0755);
    const char* path_env = getenv("PATH");
    EnvScope search_path("PATH", base + "/draft-bin:" + (path_env ? path_env : "/bin"));
    App app;
    Surface sf; sf.resize(120, 32);
    app.spawn_agent("claude", project); app.draw(sf);
    LiveSession* a = app.selected_live();
    app.focus_session(a);
    app.feed(InputEvent{InputEvent::Type::Paste, {}, {}, "ALPHA_DRAFT"});
    app.spawn_agent("claude", other); app.draw(sf);
    LiveSession* b = app.selected_live();
    app.focus_session(b);
    app.feed(InputEvent{InputEvent::Type::Paste, {}, {}, "BETA_DRAFT"});
    app.select_live(a); app.draw(sf);
    check(screen(sf).find("ALPHA_DRAFT") != std::string::npos &&
              screen(sf).find("BETA_DRAFT") == std::string::npos,
          "switching chats preserves each draft independently");
    app.open_tab(1); app.draw(sf); app.open_tab(0); app.draw(sf);
    check(screen(sf).find("ALPHA_DRAFT") != std::string::npos, "switching tabs preserves the chat draft");

    app.focus_session(a);
    app.select_live(b);
    // No draw/service between selection and paste, as with one socket read.
    app.feed(InputEvent{InputEvent::Type::Paste, {}, {}, "_SECOND_ONLY"});
    app.select_live(a); app.draw(sf);
    check(screen(sf).find("SECOND_ONLY") == std::string::npos, "batched paste cannot reach the previously selected chat");
    app.select_live(b); app.draw(sf);
    check(screen(sf).find("BETA_DRAFT_SECOND_ONLY") != std::string::npos,
          "batched paste reaches the newly selected chat");

    int project_index = -1, other_index = -1;
    for (size_t i = 0; i < app.store().projects().size(); ++i) {
      if (app.store().projects()[i].path == project) project_index = int(i);
      if (app.store().projects()[i].path == other) other_index = int(i);
    }
    app.select_project(other_index); app.draw(sf);
    app.select_project(project_index); app.draw(sf);
    app.focus_session(a);
    app.feed(InputEvent{InputEvent::Type::Paste, {}, {}, "_PROJECT_ONLY"});
    app.draw(sf);
    check(screen(sf).find("ALPHA_DRAFT_PROJECT_ONLY") != std::string::npos,
          "switching projects rebuilds the input target");
    app.select_live(b); app.draw(sf);
    check(screen(sf).find("PROJECT_ONLY") == std::string::npos,
          "project switching never pastes into a different project");
    a->pty().terminate(); b->pty().terminate();
  }

  {
    // Search across chats, as a user drives it: / opens the Search tab,
    // typing searches, Enter opens the chat at the match (far back in a long
    // transcript) with the find bar counting, and Esc closes the bar.
    const std::string dir = base + "/.claude/projects/search-fixture";
    std::filesystem::create_directories(dir);
    std::string body = R"({"type":"ai-title","aiTitle":"Search fixture chat"})" "\n";
    const auto line = [&](const char* role, const std::string& text) {
      body += std::string("{\"type\":\"") + role + "\",\"cwd\":\"" + project +
              "\",\"message\":{\"role\":\"" + role + "\",\"content\":[{\"type\":\"text\",\"text\":\"" +
              text + "\"}]}}\n";
    };
    line("user", "first question");
    line("assistant", "the UNIQUEWORD is here");
    for (int i = 0; i < 200; i++) {
      line("user", "filler question " + std::to_string(i));
      line("assistant", "filler answer " + std::to_string(i));
    }
    put(dir + "/11111111-2222-3333-4444-555555555555.jsonl", body);

    App app;
    Surface sf; sf.resize(120, 32);
    app.draw(sf);
    const auto key = [&](KeyEvent k) { app.feed(InputEvent{InputEvent::Type::Key, k, {}, {}}); };
    key(KeyEvent{Key::Char, '/'});
    for (char c : std::string("uniqueword")) key(KeyEvent{Key::Char, char32_t(c)});
    for (int i = 0; i < 200; i++) app.service();
    app.draw(sf);
    std::string shown = screen(sf);
    check(shown.find("Search fixture chat") != std::string::npos &&
              shown.find("UNIQUEWORD is here") != std::string::npos,
          "/ and typing search every chat and list the match");
    key(KeyEvent{Key::Enter});
    app.draw(sf);
    app.draw(sf);
    shown = screen(sf);
    check(shown.find("UNIQUEWORD is here") != std::string::npos &&
              shown.find("filler answer 199") == std::string::npos,
          "Enter opens the chat scrolled back to the match");
    check(shown.find("Find") != std::string::npos && shown.find("1 of 1") != std::string::npos,
          "the opened chat has its find bar counting the match");
    key(KeyEvent{Key::Escape});
    app.draw(sf);
    check(screen(sf).find("1 of 1") == std::string::npos, "Esc closes the find bar");
    std::filesystem::remove_all(dir);
  }

  {
    // A daemon's listing can predate the current turn by hours. The old
    // session has a later reset and a newer file mtime, but an older report.
    const std::string root = base + "/usage";
    const std::string dir = root + "/codex/sessions/2026/10/22/";
    EnvScope codex("CODEX_HOME", root + "/codex");
    EnvScope cfg("XDG_CONFIG_HOME", root + "/config");
    EnvScope state("XDG_STATE_HOME", root + "/state");
    put(root + "/config/mico/folders", root + "\n");
    const auto meta = [&](const std::string& id) {
      return R"({"type":"session_meta","payload":{"id":")" + id + R"(","cwd":")" + root + "\"}}\n";
    };
    const std::string a = dir + "rollout-a.jsonl", b = dir + "rollout-b.jsonl";
    const std::string first =
        R"({"type":"event_msg","payload":{"type":"token_count","info":{"total_token_usage":{"input_tokens":125,"output_tokens":30}},"rate_limits":{"primary":{"used_percent":47.5,"resets_at":4102444800,"window_minutes":300},"secondary":{"used_percent":58.1,"resets_at":4102444800,"window_minutes":10080}}},"timestamp":"2025-01-01T10:00:00.500Z"})" "\n";
    const std::string next =
        R"({"timestamp":"2025-01-01T10:00:00.800Z","type":"event_msg","payload":{"type":"token_count","info":{"total_token_usage":{"input_tokens":215,"output_tokens":37}},"rate_limits":{"primary":{"used_percent":50.2,"resets_at":4102444800,"window_minutes":300}}}})" "\n";
    put(a, meta("a") + first);
    put(b, meta("b") +
        R"({"timestamp":"2025-01-01T10:00:00.100Z","type":"event_msg","payload":{"type":"token_count","rate_limits":{"primary":{"used_percent":11.9,"resets_at":4102444801,"window_minutes":300}}}})" "\n");

    App app;
    Surface sf; sf.resize(132, 28);
    auto& usage = app.workspace().usage();
    auto show = [&] {
      app.draw(sf);
      for (int i = 0; i < 100 && !usage.complete(); ++i) usage.step(10);
      app.draw(sf);
      return screen(sf);
    };
    app.open_tab(1);
    auto shown = show();
    check(shown.find("47.5%") != std::string::npos && shown.find("58.1%") != std::string::npos &&
              shown.find("11.9%") == std::string::npos && shown.find("reported ") != std::string::npos &&
              shown.find("r Refresh") != std::string::npos && shown.find("125 in / 30 out") != std::string::npos,
          "usage: picks each window by report time across chats and shows the age and refresh key");
    const uint64_t version = app.store().version();
    put(a, next, true);
    // Keep using the exact same Store snapshot and include live duplicates.
    usage.start(app.store().projects(), {{a, "codex", root, "usage", ""}});
    check(usage.total() == 2 && usage.entries().size() == 2,
          "usage: a refresh keeps the previous numbers visible and counts live files once");
    shown = show();
    check(app.store().version() == version && shown.find("50.2%") != std::string::npos &&
              shown.find("58.1%") != std::string::npos && shown.find("215 in / 37 out") != std::string::npos,
          "usage: appended turns and partial limit updates arrive without rebuilding the Store");

    put(dir + "rollout-c.jsonl", meta("c") +
        R"({"timestamp":"2025-01-01T11:00:00Z","type":"event_msg","payload":{"type":"token_count","rate_limits":{"primary":{"used_percent":68.3,"resets_at":4102444800,"window_minutes":300},"secondary":{"used_percent":99.8,"resets_at":100,"window_minutes":10080}}}})" "\n");
    app.feed(InputEvent{InputEvent::Type::Key, KeyEvent{Key::Char, 'r'}, {}, {}});
    shown = show();
    check(usage.total() == 3 && shown.find("68.3%") != std::string::npos &&
              shown.find("58.1%") == std::string::npos && shown.find("99.8%") == std::string::npos,
          "usage: r discovers external sessions and drops expired limits");

    put(a + ".new", meta("a") + first + std::string(next.size() + 1, ' ') + "\n");
    std::filesystem::rename(a + ".new", a);
    usage.start(app.store().projects());
    shown = show();
    check(shown.find("125 in / 30 out") != std::string::npos,
          "usage: replacement with a longer file resets incremental totals");
    sf.resize(46, 22);
    shown = show();
    check(shown.find("68.3%") != std::string::npos && shown.find("125 in / 30 out") != std::string::npos &&
              shown.find("r Refresh") != std::string::npos && shown.find("cached") != std::string::npos,
          "usage: a narrow pane keeps the limit, token totals and refresh key");
  }

  {
    // The Tools tab, as a user sees it: a chat's slow build is counted as a
    // build, listed among the slowest calls, and Enter opens the chat there.
    const std::string dir = base + "/.claude/projects/tools-fixture";
    std::filesystem::create_directories(dir);
    const auto iso = [](int64_t unix_s) {
      char b[40];
      const time_t t = time_t(unix_s);
      tm g{};
      gmtime_r(&t, &g);
      strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%S.000Z", &g);
      return std::string(b);
    };
    const int64_t t0 = int64_t(time(nullptr)) - 3600;
    std::string body = "{\"type\":\"user\",\"cwd\":\"" + project +
                       "\",\"timestamp\":\"" + iso(t0) + "\",\"message\":{\"role\":\"user\",\"content\":\"build it\"}}\n";
    const auto call = [&](const std::string& id, const std::string& cmd, int64_t at, int64_t took) {
      body += "{\"type\":\"assistant\",\"timestamp\":\"" + iso(at) +
              "\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"tool_use\",\"id\":\"" + id +
              "\",\"name\":\"Bash\",\"input\":{\"command\":\"" + cmd + "\"}}]}}\n";
      body += "{\"type\":\"user\",\"timestamp\":\"" + iso(at + took) +
              "\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"" + id +
              "\",\"content\":\"ok\"}]}}\n";
    };
    call("b1", "cd /x && cmake --build build -j8 SLOWBUILD", t0 + 10, 300);
    for (int i = 0; i < 60; i++) call("r" + std::to_string(i), "grep -n needle file" + std::to_string(i), t0 + 400 + i * 5, 1);
    put(dir + "/22222222-3333-4444-5555-666666666666.jsonl", body);

    App app;
    Surface sf; sf.resize(130, 40);
    app.open_tab(3);
    app.draw(sf);
    app.draw(sf);
    std::string shown = screen(sf);
    check(shown.find("build") != std::string::npos && shown.find("cmake --build") != std::string::npos &&
              shown.find("5m 00s") != std::string::npos,
          "the Tools tab counts a chat's build and its time");
    check(shown.find("SLOWBUILD") != std::string::npos, "the slowest call is listed first");
    app.feed(InputEvent{InputEvent::Type::Key, KeyEvent{Key::Enter}, {}, {}});
    app.draw(sf);
    app.draw(sf);
    shown = screen(sf);
    check(shown.find("slowest calls") == std::string::npos && shown.find("SLOWBUILD") != std::string::npos &&
              shown.find("file59") == std::string::npos,
          "Enter opens the chat at the call");
    std::filesystem::remove_all(dir);
  }

  {
    // The chat list is newest first by use, and holds still while in use.
    const std::string dir = base + "/.claude/projects/order-fixture";
    std::filesystem::create_directories(dir);
    const auto chat = [&](const std::string& id, const std::string& title, int ahead) {
      const std::string f = dir + "/" + id + ".jsonl";
      put(f, "{\"type\":\"user\",\"cwd\":\"" + project + "\",\"message\":{\"role\":\"user\",\"content\":\"" + title +
                 "\"}}\n");
      std::filesystem::last_write_time(f, std::filesystem::file_time_type::clock::now() + std::chrono::seconds(ahead));
      return f;
    };
    chat("44444444-0000-0000-0000-00000000000a", "ORDERALPHA", 500);
    const std::string beta = chat("44444444-0000-0000-0000-00000000000b", "ORDERBETA", 600);
    App app;
    Surface sf; sf.resize(120, 40);
    app.draw(sf);
    auto list = make_chat_list();
    list->set_app(&app);
    Painter painter(sf, Rect{0, 0, 40, 30});
    const auto above = [&](const char* a, const char* b) {
      const std::string sc = screen(sf);
      const size_t x = sc.find(a), y = sc.find(b);
      return x != std::string::npos && y != std::string::npos && x < y;
    };
    list->render(painter, false);
    check(above("ORDERBETA", "ORDERALPHA"), "chats are listed newest first");
    // ALPHA is used after BETA; while the list has the focus nothing moves.
    chat("44444444-0000-0000-0000-00000000000a", "ORDERALPHA", 700);
    app.store().scan();
    list->render(painter, true);
    check(above("ORDERBETA", "ORDERALPHA"), "the order holds while the chat list is in use");
    list->on_mouse(MouseEvent{MouseKind::WheelDown, MouseButton::None}, Point{2, 2});
    list->render(painter, false);
    check(above("ORDERBETA", "ORDERALPHA"), "and for a moment after it was touched");
    app.chat_order().held_until_ms = 0;
    list->render(painter, false);
    check(above("ORDERALPHA", "ORDERBETA"), "then it catches up");
    const auto snapshot = app.chat_order().snapshot;
    auto other = make_chat_list();
    other->set_app(&app);
    other->render(painter, false);
    check(snapshot && snapshot == app.chat_order().snapshot, "a new layout reuses unchanged chat rows");
    const std::string beta_id = "44444444-0000-0000-0000-00000000000b";
    app.store().set_custom_name("claude", beta_id, "BETANEW");
    list->render(painter, false);
    check(snapshot != app.chat_order().snapshot && above("ORDERALPHA", "BETANEW"),
          "renaming a chat invalidates the sidebar");
    app.store().set_archived("claude", beta_id, true);
    list->render(painter, false);
    check(screen(sf).find("BETANEW") == std::string::npos, "archiving a chat invalidates the sidebar");
    app.store().set_archived("claude", beta_id, false);
    app.store().set_custom_name("claude", beta_id, {});
    (void)beta;
    std::filesystem::remove_all(dir);
    app.store().scan();
  }

  {
    // The Diff tab: a chat's edit and the file it created are listed by file,
    // with the chat that made them and the diff, and Enter opens the chat at
    // the edit.
    const std::string dir = base + "/.claude/projects/diff-fixture";
    std::filesystem::create_directories(dir);
    const auto iso = [](int64_t unix_s) {
      char b[40];
      const time_t t = time_t(unix_s);
      tm g{};
      gmtime_r(&t, &g);
      strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%S.000Z", &g);
      return std::string(b);
    };
    const int64_t t0 = int64_t(time(nullptr)) - 3600;
    std::string body = "{\"type\":\"user\",\"cwd\":\"" + project + "\",\"timestamp\":\"" + iso(t0) +
                       "\",\"message\":{\"role\":\"user\",\"content\":\"tidy the parser\"}}\n";
    body += "{\"type\":\"assistant\",\"timestamp\":\"" + iso(t0 + 5) +
            "\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"tool_use\",\"id\":\"w1\",\"name\":\"Write\",\"input\":{\"file_path\":\"" +
            project + "/src/notes.txt\"}}]}}\n";
    body += "{\"type\":\"user\",\"timestamp\":\"" + iso(t0 + 6) +
            "\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"w1\",\"content\":\"ok\"}]},"
            "\"toolUseResult\":{\"type\":\"create\",\"filePath\":\"" + project +
            "/src/notes.txt\",\"content\":\"first note\\nsecond note\\n\",\"structuredPatch\":[]}}\n";
    body += "{\"type\":\"assistant\",\"timestamp\":\"" + iso(t0 + 10) +
            "\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"EDITMARK now the parser\"},{\"type\":\"tool_use\",\"id\":\"e1\",\"name\":\"Edit\",\"input\":{\"file_path\":\"" +
            project + "/src/parse.cpp\"}}]}}\n";
    body += "{\"type\":\"user\",\"timestamp\":\"" + iso(t0 + 11) +
            "\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"e1\",\"content\":\"ok\"}]},"
            "\"toolUseResult\":{\"filePath\":\"" + project +
            "/src/parse.cpp\",\"structuredPatch\":[{\"oldStart\":40,\"oldLines\":2,\"newStart\":40,\"newLines\":2,"
            "\"lines\":[\" int parse() {\",\"-  return OLDCALL();\",\"+  return NEWCALL();\"]}]}}\n";
    for (int i = 0; i < 80; i++)
      body += "{\"type\":\"assistant\",\"timestamp\":\"" + iso(t0 + 20 + i) +
              "\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"filler " +
              std::to_string(i) + "\"}]}}\n";
    put(dir + "/33333333-4444-5555-6666-777777777777.jsonl", body);

    App app;
    Surface sf; sf.resize(130, 40);
    app.open_tab(4);
    app.draw(sf);
    app.draw(sf);
    std::string shown = screen(sf);
    check(shown.find("2 files changed") != std::string::npos && shown.find("src/parse.cpp") != std::string::npos &&
              shown.find("src/notes.txt new") != std::string::npos && shown.find("tidy the parser") != std::string::npos,
          "the Diff tab lists each file a chat changed, and the chat");
    check(shown.find("NEWCALL") != std::string::npos && shown.find("OLDCALL") != std::string::npos &&
              shown.find(" line 40 ") != std::string::npos,
          "the newest file's diff is shown under the list");
    app.feed(InputEvent{InputEvent::Type::Key, KeyEvent{Key::Down}, {}, {}});
    app.draw(sf);
    shown = screen(sf);
    check(shown.find("second note") != std::string::npos && shown.find("created") != std::string::npos,
          "choosing a file shows its changes: a new file, every line added");
    app.feed(InputEvent{InputEvent::Type::Key, KeyEvent{Key::Up}, {}, {}});
    app.feed(InputEvent{InputEvent::Type::Key, KeyEvent{Key::Enter}, {}, {}});
    app.draw(sf);
    app.draw(sf);
    shown = screen(sf);
    check(shown.find("files changed") == std::string::npos && shown.find("EDITMARK") != std::string::npos &&
              shown.find("filler 79") == std::string::npos,
          "Enter opens the chat at the edit");
    std::filesystem::remove_all(dir);
  }

  // Claude's replies stay visible when a finished turn's steps fold above
  // its final answer. A turn still running shows every step.
  {
    const std::string path = base + "/turns.jsonl";
    const auto asst = [](const std::string& block, const char* stop) {
      return std::string(R"({"type":"assistant","message":{"role":"assistant","stop_reason":")") + stop +
             R"(","content":[)" + block + "]}}\n";
    };
    std::string body =
        R"({"type":"user","message":{"role":"user","content":"why is the build slow"}})" "\n" +
        asst(R"({"type":"text","text":"Let me time it COMMENTMARK."})", "tool_use") +
        asst(R"({"type":"tool_use","id":"t1","name":"Bash","input":{"command":"make TOOLMARK"}})", "tool_use") +
        R"({"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"t1","content":"ok"}]}})" "\n" +
        asst(R"({"type":"thinking","thinking":"THOUGHTMARK hmm"})", "end_turn") +
        asst(R"({"type":"text","text":"It spends ANSWERMARK minutes linking."})", "end_turn");
    put(path, body);
    ChatRenderer chat;
    chat.open(path, &claude_adapter());
    Surface sf; sf.resize(80, 24);
    Painter p(sf, Rect{0, 0, 80, 24});
    Theme theme; Filters filters;
    const auto row_of = [&](std::string_view what) {
      const std::string s = screen(sf);
      const size_t at = s.find(what);
      return at == std::string::npos ? -1 : int(std::count(s.begin(), s.begin() + long(at), '\n'));
    };
    const auto line = [&](int y) {
      const std::string s = screen(sf);
      size_t from = 0;
      for (int i = 0; i < y; i++) from = s.find('\n', from) + 1;
      return s.substr(from, s.find('\n', from) - from);
    };
    chat.render(p, theme, filters);
    std::string shown = screen(sf);
    check(shown.find("\xE2\x96\xB8 1 step") != std::string::npos &&
              shown.find("COMMENTMARK") != std::string::npos && shown.find("TOOLMARK") == std::string::npos &&
              shown.find("THOUGHTMARK") == std::string::npos && line(row_of("1 step")).find("Thinking") != std::string::npos,
          "a finished Claude turn folds its steps and thinking, and keeps its replies visible");
    const int ans = row_of("ANSWERMARK");
    check(ans >= 0 && line(ans).find("\xE2\x96\x8E") != std::string::npos && row_of("1 step") < ans,
          "the answer follows the fold, with a bar of its own");

    // A click opens the fold, where it was.
    const int fold = row_of("1 step");
    chat.on_mouse(MouseEvent{MouseKind::Press, MouseButton::Left, Point{4, fold}}, Point{4, fold});
    chat.on_mouse(MouseEvent{MouseKind::Release, MouseButton::Left, Point{4, fold}}, Point{4, fold});
    chat.render(p, theme, filters);
    shown = screen(sf);
    check(shown.find("\xE2\x96\xBE 1 step") != std::string::npos && shown.find("COMMENTMARK") != std::string::npos &&
              shown.find("TOOLMARK") != std::string::npos && shown.find("THOUGHTMARK") != std::string::npos &&
              row_of("1 step") == fold,
          "clicking the fold shows the steps and the thinking");
    chat.on_mouse(MouseEvent{MouseKind::Press, MouseButton::Left, Point{4, fold}}, Point{4, fold});
    chat.on_mouse(MouseEvent{MouseKind::Release, MouseButton::Left, Point{4, fold}}, Point{4, fold});

    // A new turn, still running: everything shows, nothing is an answer yet.
    put(path,
        R"({"type":"user","message":{"role":"user","content":"then fix it"}})" "\n" +
            asst(R"({"type":"thinking","thinking":"Trying THINKPREVIEW first."})", "tool_use") +
            asst(R"({"type":"text","text":"Trying LIVEMARK first."})", "tool_use") +
            asst(R"({"type":"tool_use","id":"t2","name":"Bash","input":{"command":"make LIVETOOL"}})", "tool_use"),
        true);
    chat.poll_growth();
    chat.render(p, theme, filters);
    shown = screen(sf);
    const int live = row_of("LIVEMARK");
    check(live >= 0 && shown.find("LIVETOOL") != std::string::npos &&
              line(live).find("\xE2\x96\x8E") == std::string::npos && shown.find("COMMENTMARK") != std::string::npos &&
              shown.find("THINKPREVIEW") != std::string::npos,
          "a running turn is not folded, its thinking previews, and its text is not an answer");
    // It ends: its steps fold as well.
    put(path,
        R"({"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"t2","content":"ok"}]}})" "\n" +
            asst(R"({"type":"text","text":"Fixed: DONEMARK."})", "end_turn"),
        true);
    chat.poll_growth();
    chat.render(p, theme, filters);
    shown = screen(sf);
    check(shown.find("LIVEMARK") != std::string::npos && shown.find("DONEMARK") != std::string::npos &&
              shown.find("THINKPREVIEW") == std::string::npos &&
              line(row_of("DONEMARK")).find("\xE2\x96\x8E") != std::string::npos,
          "a turn folds, and collapses its thinking, when it ends");

    // Finding text in a folded turn opens it.
    chat.set_find_query("TOOLMARK");
    chat.find_next(-1);
    chat.render(p, theme, filters);
    check(screen(sf).find("TOOLMARK") != std::string::npos, "a match inside a fold opens it");

    // Full density folds nothing.
    ChatRenderer full;
    full.open(path, &claude_adapter());
    Filters all;
    all.density = Density::Full;
    Surface sf2; sf2.resize(80, 40);
    Painter p2(sf2, Rect{0, 0, 80, 40});
    full.render(p2, theme, all);
    shown = screen(sf2);
    check(shown.find("COMMENTMARK") != std::string::npos && shown.find("LIVEMARK") != std::string::npos &&
              shown.find("1 step") == std::string::npos,
          "at full density every step shows");
  }

  // Claude can write the whole answer, then save memory before a brief final
  // acknowledgement. The proposal and its questions remain part of the chat.
  {
    const std::string path = base + "/claude-proposal.jsonl";
    const std::string proposal =
        R"({"parentUuid":"request","message":{"content":[{"type":"text","text":"## PROPOSALMARK\n\nBuild a shared library and editor.\n\n## Decisions\n\n1. LANGUAGEQUESTION: which language?\n2. EDITORQUESTION: standalone or integrated?\n3. STYLEQUESTION: stylized or realistic?\n4. EXPORTQUESTION: which engines?"}],"stop_reason":"tool_use"},"type":"assistant"})" "\n";
    const std::string memory =
        R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"memory","name":"Write","input":{"file_path":"MEMORYFILE","content":"project goals"}}],"stop_reason":"tool_use"}})" "\n"
        R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"memory","content":"saved"}]}})" "\n";
    const std::string done =
        R"({"type":"assistant","message":{"content":[{"type":"text","text":"Waiting for your answers. ACKNOWLEDGEMENT"}],"stop_reason":"end_turn"}})" "\n";
    put(path, R"({"type":"user","message":{"content":"Discuss a first version"}})" "\n" + proposal + memory);
    Surface sf; sf.resize(80, 40);
    Painter painter(sf, {0, 0, 80, 40});
    ChatRenderer live;
    live.open(path, &claude_adapter());
    live.render(painter, Theme{}, Filters{});
    put(path, done, true);
    live.poll_growth();
    live.render(painter, Theme{}, Filters{});
    check(screen(sf).find("PROPOSALMARK") != std::string::npos &&
              screen(sf).find("EXPORTQUESTION") != std::string::npos &&
              screen(sf).find("ACKNOWLEDGEMENT") != std::string::npos &&
              screen(sf).find("MEMORYFILE") == std::string::npos,
          "Claude's proposal and questions survive live turn completion after saving memory");
    for (const Density density : {Density::Minimal, Density::Normal, Density::Full}) {
      ChatRenderer stored;
      stored.open(path, &claude_adapter());
      Filters filters; filters.density = density;
      stored.render(painter, Theme{}, filters);
      sf.resize(60, 40);
      Painter narrow(sf, {0, 0, 60, 40});
      stored.render(narrow, Theme{}, filters);
      const std::string shown = screen(sf);
      check(shown.find("PROPOSALMARK") != std::string::npos &&
                shown.find("LANGUAGEQUESTION") != std::string::npos &&
                shown.find("EDITORQUESTION") != std::string::npos &&
                shown.find("STYLEQUESTION") != std::string::npos &&
                shown.find("EXPORTQUESTION") != std::string::npos &&
                shown.find("ACKNOWLEDGEMENT") != std::string::npos,
            "a reopened Claude chat preserves its proposal through density and width changes");
      sf.resize(80, 40);
    }
  }

  // pi: a turn that stops with text has its steps folded above that text.
  {
    const std::string path = base + "/turns_pi.jsonl";
    put(path,
        R"({"type":"message","id":"1","message":{"role":"user","content":[{"type":"text","text":"count the files"}]}})" "\n"
        R"({"type":"message","id":"2","message":{"role":"assistant","stopReason":"toolUse","content":[{"type":"text","text":"Listing PISTEP."},{"type":"toolCall","id":"k1","name":"bash","arguments":{"command":"ls | wc -l"}}]}})" "\n"
        R"({"type":"message","id":"3","message":{"role":"toolResult","toolCallId":"k1","toolName":"bash","isError":false,"content":[{"type":"text","text":"12"}]}})" "\n"
        R"({"type":"message","id":"4","message":{"role":"assistant","stopReason":"stop","content":[{"type":"text","text":"There are PIANSWER files."}]}})" "\n");
    ChatRenderer chat;
    chat.open(path, &pi_adapter());
    Surface sf; sf.resize(80, 20);
    Painter p(sf, Rect{0, 0, 80, 20});
    Theme theme; Filters filters;
    chat.render(p, theme, filters);
    const std::string shown = screen(sf);
    check(shown.find("PISTEP") == std::string::npos && shown.find("PIANSWER") != std::string::npos &&
              shown.find("\xE2\x96\xB8 1 step \xC2\xB7 1 comment") != std::string::npos,
          "pi: a finished turn folds above its answer");
  }

  // Codex /clear starts a new conversation inside the same PTY. Follow its
  // writer rather than leaving the pane attached to the previous session.
  {
    const std::string root = base + "/codex-clear";
    const std::string home = root + "/codex-home";
    EnvScope codex_home("CODEX_HOME", home);
    const std::string old_file = home + "/sessions/2026/10/10/old.jsonl";
    const std::string next_file = home + "/sessions/2026/10/10/new.jsonl";
    put(old_file, R"({"type":"session_meta","payload":{"id":"before-clear","source":"cli","cwd":)" + js::quote(project) + "}}\n" +
        R"({"type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"OLDCHAT"}]}})" "\n");
    const std::string fixture = root + "/clear.py";
    put(fixture, R"PY(import json, os, pathlib, sys, tty
old, new, cwd, root = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), sys.argv[3], pathlib.Path(sys.argv[4])
tty.setraw(0)
writers = [old.open('a')]
sub = new.with_name('subagent.jsonl').open('w')
sub.write(json.dumps({'type': 'session_meta', 'payload': {'id': 'worker', 'cwd': cwd,
    'source': {'subagent': {'thread_spawn': {'parent_thread_id': 'before-clear'}}}}}, separators=(',', ':')) + '\n')
sub.flush()
os.write(1, b'READY\r\n')
(root / 'ready').touch()
def line():
    text = b''
    while not text.endswith(b'\r'):
        text += os.read(0, 1)
    return text[:-1].decode()
assert line() == '/clear'
writers.append(new.open('w'))
writer = writers[-1]
writer.write(json.dumps({'type': 'session_meta', 'payload': {'id': 'after-clear', 'cwd': cwd, 'source': 'cli'}}, separators=(',', ':')) + '\n')
writer.flush()
os.write(1, b'\x1b[2J\x1b[HNEWCHAT\r\n')
(root / 'cleared').touch()
prompt = line()
writer.write(json.dumps({'type': 'response_item', 'payload': {'type': 'message', 'role': 'user',
    'content': [{'type': 'input_text', 'text': prompt}]}}, separators=(',', ':')) + '\n')
writer.write(json.dumps({'type': 'response_item', 'payload': {'type': 'message', 'role': 'assistant', 'phase': 'final_answer',
    'content': [{'type': 'output_text', 'text': 'NEWANSWER'}]}}, separators=(',', ':')) + '\n')
writer.flush()
writers[0].write(json.dumps({'type': 'event_msg', 'payload': {'type': 'token_count'}}, separators=(',', ':')) + '\n')
writers[0].flush()
(root / 'answered').touch()
os.write(1, b'NEWANSWER\r\n')
os.read(0, 1)
)PY");
    LiveSession session;
    Launch l;
    l.agent = "codex"; l.cwd = project; l.session_id = "before-clear"; l.origin = "before-clear";
    l.argv = {"python3", fixture, old_file, next_file, project, root};
    session.start(l);
    App app;
    auto pane = make_session_pane(&session); pane->set_app(&app);
    Surface sf; sf.resize(100, 32); Painter p(sf, {0, 0, 100, 32});
    const auto wait_for = [&](const char* marker, const std::string& path) {
      for (int i = 0; i < 500; i++) {
        session.pump(); pane->render(p, true);
        if (std::filesystem::exists(root + "/" + marker) && session.transcript() == path) return true;
        if (session.exited()) return false;
        usleep(5000);
      }
      return false;
    };
    check(wait_for("ready", old_file), "codex clear: resumed chat initially attaches to its old transcript");
    for (int i = 0; i < 120; i++) { session.pump(); usleep(5000); }
    check(session.transcript() == old_file, "codex clear: a subagent writer does not replace the main chat");
    session.pty().write("/clear\r");
    check(wait_for("cleared", next_file) && session.session_id() == "after-clear" && session.origin().empty(),
          "codex clear: a new conversation adopts a fresh identity without retaining the resume origin");
    session.pty().write("FIRSTAFTERCLEAR\r");
    check(wait_for("answered", next_file), "codex clear: the first turn is delivered to the replacement chat");
    pane->render(p, true);
    check(screen(sf).find("FIRSTAFTERCLEAR") != std::string::npos && screen(sf).find("NEWANSWER") != std::string::npos &&
              screen(sf).find("OLDCHAT") == std::string::npos,
          "codex clear: the first prompt and answer show in the new chat, with no previous conversation");
    for (int i = 0; i < 120; i++) { session.pump(); usleep(5000); }
    check(session.transcript() == next_file, "codex clear: an old writer's later output cannot steal the pane back");
    std::vector<SessionRef> saved;
    codex_adapter().list_sessions([&](SessionRef&& r) { saved.push_back(std::move(r)); });
    check(std::any_of(saved.begin(), saved.end(), [](const SessionRef& r) { return r.id == "before-clear"; }) &&
              std::any_of(saved.begin(), saved.end(), [](const SessionRef& r) { return r.id == "after-clear"; }),
          "codex clear: both conversations remain separately available in history");
    check(std::any_of(saved.begin(), saved.end(), [&](const SessionRef& r) {
            return r.id == "worker" && r.parent == old_file && r.subagent == "worker";
          }), "codex subagents retain their parent transcript for the Work panel");
    session.pty().terminate();
  }

  // Claude /clear moves on to a new transcript and leaves no pointer in the
  // old one; sessions/<pid>.json names the session the process is now on.
  {
    const std::string root = base + "/claude-clear";
    const std::string home = root + "/claude-home";
    EnvScope claude_home("CLAUDE_CONFIG_DIR", home);
    const std::string old_file = home + "/projects/slug/before-clear.jsonl";
    const std::string next_file = home + "/projects/slug/after-clear.jsonl";
    put(old_file, R"({"type":"user","message":{"role":"user","content":"OLDCHAT"}})" "\n");
    put(home + "/sessions/.keep", "");
    const std::string fixture = root + "/clear.py";
    put(fixture, R"PY(import json, os, pathlib, sys, time, tty
home, root = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
tty.setraw(0)
def record(sid):
    (home / 'sessions' / (str(os.getpid()) + '.json')).write_text(json.dumps(
        {'pid': os.getpid(), 'sessionId': sid, 'cwd': '/', 'startedAt': int(time.time() * 1000)}))
record('before-clear')
(root / 'ready').touch()
def line():
    text = b''
    while not text.endswith(b'\r'):
        text += os.read(0, 1)
    return text[:-1].decode()
assert line() == '/clear'
new = home / 'projects' / 'slug' / 'after-clear.jsonl'
with new.open('w') as w:
    w.write(json.dumps({'type': 'user', 'message': {'role': 'user', 'content':
        '<command-name>/clear</command-name>\n<command-message>clear</command-message>\n<command-args></command-args>'}}) + '\n')
record('after-clear')
(root / 'cleared').touch()
prompt = line()
with new.open('a') as w:
    w.write(json.dumps({'type': 'user', 'message': {'role': 'user', 'content': prompt}}) + '\n')
    w.write(json.dumps({'type': 'assistant', 'message': {'id': 'm1', 'role': 'assistant',
        'content': [{'type': 'text', 'text': 'NEWANSWER'}]}}) + '\n')
(root / 'answered').touch()
os.read(0, 1)
)PY");
    LiveSession session;
    Launch l;
    l.agent = "claude"; l.cwd = project; l.session_id = "before-clear"; l.origin = "before-clear";
    l.argv = {"python3", fixture, home, root};
    session.start(l);
    App app;
    auto pane = make_session_pane(&session); pane->set_app(&app);
    Surface sf; sf.resize(100, 32); Painter p(sf, {0, 0, 100, 32});
    const auto wait_for = [&](const char* marker, const std::string& path) {
      for (int i = 0; i < 500; i++) {
        session.pump(); pane->render(p, true);
        if (std::filesystem::exists(root + "/" + marker) && session.transcript() == path) return true;
        if (session.exited()) return false;
        usleep(5000);
      }
      return false;
    };
    check(wait_for("ready", old_file), "claude clear: resumed chat initially attaches to its old transcript");
    for (int i = 0; i < 120; i++) { session.pump(); usleep(5000); }
    check(session.transcript() == old_file, "claude clear: the chat stays on its transcript while the process does");
    session.pty().write("/clear\r");
    check(wait_for("cleared", next_file) && session.session_id() == "after-clear" && session.origin().empty(),
          "claude clear: the pane follows the process to its new session");
    session.pty().write("FIRSTAFTERCLEAR\r");
    check(wait_for("answered", next_file), "claude clear: the first turn is delivered to the new chat");
    for (int i = 0; i < 40; i++) { session.pump(); pane->render(p, true); usleep(5000); }
    check(screen(sf).find("FIRSTAFTERCLEAR") != std::string::npos && screen(sf).find("NEWANSWER") != std::string::npos &&
              screen(sf).find("OLDCHAT") == std::string::npos,
          "claude clear: the new chat shows its prompt and answer, not the old conversation");
    session.pty().terminate();
  }

  // OMP /fork changes session files inside the existing PTY.
  {
    const std::string root = base + "/omp-fork";
    EnvScope agent_dir("PI_CODING_AGENT_DIR", root);
    EnvScope profile("OMP_PROFILE", "default");
    const std::string old_file = root + "/sessions/slug/old.jsonl";
    const std::string fork_file = root + "/sessions/slug/fork.jsonl";
    put(old_file, R"({"type":"session","id":"before-fork","cwd":)" + js::quote(project) + "}\n");
    const std::string fixture = root + "/fork.py";
    put(fixture, R"PY(import json, os, pathlib, sys, tty
old, new, cwd, root = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), sys.argv[3], pathlib.Path(sys.argv[4])
tty.setraw(0)
(root / 'ready').touch()
text = b''
while not text.endswith(b'\r'):
    text += os.read(0, 1)
assert text == b'/fork\r'
def write(path, records):
    path.write_text(''.join(json.dumps(r, separators=(',', ':')) + '\n' for r in records))
write(new.with_name('unrelated.jsonl'), [{'type':'session','id':'unrelated','cwd':cwd}])
write(new, [
    {'type':'session','id':'after-fork','cwd':cwd,'parentSession':'before-fork'},
    {'type':'message','message':{'role':'user','content':'INHERITED_FORK_PROMPT'}},
    {'type':'message','message':{'role':'assistant','stopReason':'stop','content':[{'type':'text','text':'FORK_ANSWER'}]}}
])
(root / 'forked').touch()
os.read(0, 1)
)PY");
    LiveSession session;
    Launch l;
    l.agent = "omp"; l.cwd = project; l.session_id = "before-fork"; l.origin = "before-fork";
    l.argv = {"python3", fixture, old_file, fork_file, project, root};
    session.start(l);
    session.set_geometry(100, 24);
    const auto wait_for = [&](const char* marker, const std::string& path) {
      for (int i = 0; i < 500; i++) {
        session.pump();
        if (std::filesystem::exists(root + "/" + marker) && session.transcript() == path) return true;
        if (session.exited()) return false;
        usleep(5000);
      }
      return false;
    };
    check(wait_for("ready", old_file), "omp fork: resume attaches to the original transcript");
    session.pty().write("/fork\r");
    check(wait_for("forked", fork_file) && session.session_id() == "after-fork",
          "omp fork: follows the fork and ignores unrelated new chats");
    ChatRenderer chat; chat.open(session.transcript(), &omp_adapter());
    Surface sf; sf.resize(100, 24); Painter p(sf, {0, 0, 100, 24});
    Theme theme; Filters filters;
    chat.render(p, theme, filters);
    check(screen(sf).find("INHERITED_FORK_PROMPT") != std::string::npos &&
              screen(sf).find("FORK_ANSWER") != std::string::npos,
          "omp fork: inherited history and the fork's answer render in chat");
    session.pty().terminate();
  }

  // OMP file attachments have their own message role and files array.
  {
    Arena arena;
    std::vector<Event> events;
    omp_adapter().parse(R"({"type":"message","message":{"role":"fileMention","files":[{"path":"src/example.cpp","content":"int example;\n"},{"path":"large.bin","skippedReason":"tooLarge"},{"path":"photo.png","image":{"type":"image"}}]}})", arena, events);
    check(events.size() == 3 && events[0].kind == EventKind::Notice &&
              arena.view(events[0].text) == "Attached file: src/example.cpp" &&
              arena.view(events[0].detail) == "int example;\n" &&
              arena.view(events[1].text) == "Attached file: large.bin (skipped: tooLarge)" &&
              arena.view(events[2].text) == "Attached file: photo.png (image)",
          "omp file mentions preserve paths, expandable content, and attachment status");
    events.clear();
    omp_adapter().parse(R"({"type":"message","message":{"role":"fileMention","files":[{}]}})", arena, events);
    check(events.size() == 1 && !events[0].ok && !events[0].detail.empty(),
          "malformed file mentions retain an inspectable warning");
  }

  // Harness configuration updates are inspectable context, not warnings.
  {
    Arena arena;
    std::vector<Event> events;
    const std::string payload = R"({"type":"configuration_update","reasoning":{"effort":"low"}})";
    codex_adapter().parse("{\"type\":\"response_item\",\"payload\":" + payload + "}", arena, events);
    check(events.size() == 1 && events[0].kind == EventKind::Meta &&
              arena.view(events[0].text) == "Configuration updated\n" + payload,
          "codex configuration updates preserve settings as context without a warning");
  }

  // Claude request blobs repeat screenshots from conversation records.
  {
    const std::string image = R"({"type":"image","source":{"type":"base64","media_type":"image/png","data":"aW1hZ2U="}})";
    const std::string message = "{\"content\":[" + image + "]}";
    const std::string user = "{\"type\":\"user\",\"message\":" + message + "}";
    const std::string blob = "{\"message\":" + message + ",\"type\":\"api-request-blob\"}";
    check(claude_adapter().owns_images(user) && !claude_adapter().owns_images(blob) &&
              claude_adapter().owns_images("{\"message\":" + message + ",\"type\":\"assistant\"}") &&
              !claude_adapter().owns_images("{\"type\":\"user\",\"message\":" + message + ",\"isCompactSummary\":true}"),
          "claude images belong to conversation messages, not request mirrors or compact summaries");
    const std::string path = base + "/claude-image-mirror.jsonl";
    put(path, user + "\n" + blob + "\n" + user + "\n");
    Conversation conv;
    conv.open(path, &claude_adapter());
    conv.grow_backwards(10);
    size_t images = 0;
    for (const auto& event : conv.events()) images += event.kind == EventKind::Image;
    check(images == 2, "claude request mirrors add no images while later genuine repeats remain visible");
  }

  // A picture zoomed into and let go puts the view back where it was. When
  // the line at the top of the view is the oldest one indexed, getting back
  // to it indexes older history, which renumbers every line: the one the
  // view goes back to has to move with them, or the view lands on older
  // turns (a long message under a screenshot-heavy transcript's 2 MB lines).
  {
    math::configure(math::Config{true, 10, 20, 0x56B6C2});
    const std::string png = math::png(math::draw("\\frac{1}{3}", true, 10, 20, 4.f), 0xFFFFFF);
    std::string b64;
    math::base64_encode(reinterpret_cast<const uint8_t*>(png.data()), png.size(), b64);
    std::string longer;
    for (int i = 0; i < 60; ++i) longer += "LONGLINE " + std::to_string(i) + "\\n\\n";
    const std::string path = base + "/zoom-back.jsonl";
    put(path, R"({"type":"user","message":{"role":"user","content":"OLDTURN"}})" "\n"
              R"({"type":"file-history-snapshot","pad":")" + std::string(2u << 20, 'x') + "\"}\n" +
              R"({"type":"assistant","message":{"role":"assistant","content":[{"type":"text","text":")" + longer +
              "\"}]}}\n" R"({"type":"user","message":{"role":"user","content":"LOOK"}})" "\n"
              R"({"type":"user","message":{"role":"user","content":[{"type":"image","source":{"type":"base64","media_type":"image/png","data":")" +
              b64 + "\"}}]}}\n" R"({"type":"assistant","message":{"role":"assistant","content":[{"type":"text","text":"AFTERPIC"}]}})" "\n");
    ChatRenderer chat;
    chat.open(path, &claude_adapter());
    Surface sf; sf.resize(80, 24);
    Painter painter(sf, {0, 0, 80, 24});
    const auto picture_at = [&] {
      for (int y = 0; y < sf.height(); ++y)
        for (int x = 0; x < sf.width(); ++x)
          if (sf.at(x, y).st.a & attr::kImage) return Point{x, y};
      return Point{-1, -1};
    };
    const auto click = [&](Point at) {
      chat.on_mouse(MouseEvent{MouseKind::Press, MouseButton::Left, at}, at);
      chat.on_mouse(MouseEvent{MouseKind::Release, MouseButton::Left, at}, at);
      chat.render(painter, Theme{}, Filters{});
    };
    chat.render(painter, Theme{}, Filters{});
    const std::string before = screen(sf);
    const Point pic = picture_at();
    check(pic.x >= 0 && before.find("LONGLINE") != std::string::npos && before.find("OLDTURN") == std::string::npos,
          "zoom fixture: the picture under the end of a long message");
    if (pic.x >= 0) {
      click(pic);
      check(!chat.zoomed().empty(), "a click on a picture zooms it");
      const Point zoomed = picture_at();
      if (zoomed.x >= 0) click(zoomed);
      check(chat.zoomed().empty() && screen(sf) == before,
            "a second click puts the view back where it was, though getting there indexed older history");
    }
    math::configure(math::Config{false, 10, 20, 0x56B6C2});
  }

  // Rewinds: the turns codex rolled back stay in its file and out of the chat.
  {
    const auto user = [](std::string_view t) {
      return R"({"type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":")" +
             std::string(t) + "\"}]}}\n";
    };
    const auto reply = [](std::string_view t) {
      return R"({"type":"response_item","payload":{"type":"message","role":"assistant","content":[{"type":"output_text","text":")" +
             std::string(t) + "\"}]}}\n";
    };
    const auto rollback = [](int n) {
      return R"({"type":"event_msg","payload":{"type":"thread_rolled_back","num_turns":)" + std::to_string(n) + "}}\n";
    };
    // The whole file read into the window, as what it shows.
    const auto shown = [](Conversation& c) {
      for (;;) {
        const size_t from = c.parsed_from();
        c.grow_backwards(100);
        if (c.parsed_from() == from) break;
      }
      std::string s;
      for (const Event& e : c.events())
        if (e.kind == EventKind::User || e.kind == EventKind::Assistant || e.kind == EventKind::Notice ||
            e.kind == EventKind::Peer)
          s += std::string(c.arena().view(e.text)) + "|";
      return s;
    };

    const std::string plain = base + "/rewind-plain.jsonl";
    put(plain, user("A") + reply("a") + user("B") + reply("b") + user("C") + reply("c") + rollback(2) + user("D") + reply("d"));
    {
      Conversation conv;
      conv.open(plain, &codex_adapter());
      check(shown(conv) == "A|a|Rolled back 2 turns|D|d|", "rewind: the turns a rollback dropped are left out");
      std::vector<OutlineEntry> outline;
      conv.outline(outline, 1000);
      std::string users;
      for (const auto& o : outline) if (o.kind == 'u') users += o.label;
      check(users == "AD", "rewind: the outline leaves out the dropped turns' messages");
    }

    const std::string nested = base + "/rewind-nested.jsonl";
    put(nested, user("A") + reply("a") + user("B") + reply("b") + rollback(1) + user("C") + reply("c") + rollback(2));
    {
      Conversation conv;
      conv.open(nested, &codex_adapter());
      check(shown(conv) == "Rolled back 2 turns|",
            "rewind: a turn an earlier rollback dropped is not counted again");
    }

    const std::string counted = base + "/rewind-counted.jsonl";
    put(counted, user("<environment_context>cwd</environment_context>") + user("A") + reply("a") +
                     R"({"type":"response_item","payload":{"type":"agent_message","author":"/root/w","content":[{"type":"input_text","text":"done"}]}})" "\n" +
                     reply("after") + rollback(1));
    {
      Conversation conv;
      conv.open(counted, &codex_adapter());
      check(shown(conv) == "A|a|Rolled back 1 turn|", "rewind: another agent's message starts a turn");
      size_t context = 0;
      for (const Event& e : conv.events()) context += e.kind == EventKind::Meta;
      check(context == 1, "rewind: context codex injected is no turn of the user's");
    }

    // Older history the walk back has to index for itself.
    const std::string far = base + "/rewind-far.jsonl";
    std::string pad;
    for (int i = 0; i < 6000; i++)
      pad += R"({"type":"event_msg","payload":{"type":"token_count","info":{"pad":")" + std::string(1000, 'x') + "\"}}}\n";
    put(far, user("A") + reply("a") + pad + user("B") + reply("b") + rollback(2) + user("C"));
    {
      Conversation conv;
      conv.open(far, &codex_adapter());
      check(!conv.dropped(conv.file().line_offset(conv.file().line_count() - 1)) && conv.file().complete(),
            "rewind: finding where a rollback begins indexes the history it needs");
      check(shown(conv) == "Rolled back 2 turns|C|", "rewind: a rollback reaches turns in an older slab");
    }

    // Live: a rollback arriving under turns already drawn takes them away.
    const std::string live = base + "/rewind-live.jsonl";
    put(live, user("Alpha question") + reply("Alpha answer") + user("Bravo question") + reply("Bravo answer"));
    ChatRenderer chat;
    chat.open(live, &codex_adapter());
    Surface sf; sf.resize(80, 20); Painter p(sf, {0, 0, 80, 20});
    Filters filters; Theme theme;
    chat.render(p, theme, filters);
    check(screen(sf).find("Bravo answer") != std::string::npos, "rewind: the turn is drawn before its rollback");
    put(live, rollback(1) + user("Charlie question"), true);
    chat.poll_growth();
    chat.render(p, theme, filters);
    const std::string after = screen(sf);
    check(after.find("Bravo") == std::string::npos && after.find("Alpha answer") != std::string::npos &&
              after.find("Rolled back 1 turn") != std::string::npos && after.find("Charlie question") != std::string::npos,
          "rewind: a live rollback removes the dropped turn from the chat");
  }

  // Untranslated content is visible even when tools and thinking are folded.
  {
    const std::string path = base + "/translation-warning.jsonl";
    const std::string original = R"({"type":"response_item","payload":{"type":"message","role":"assistant","phase":"final_answer","content":[{"type":"output_text","text":"Supported answer"},{"type":"future_audio","data":"RAW_UNKNOWN_MARKER"}]}})";
    put(path, original + "\n");
    ChatRenderer chat; chat.open(path, &codex_adapter());
    Surface sf; sf.resize(110, 24); Painter p(sf, {0, 0, 110, 24});
    Filters filters; Theme theme;
    chat.render(p, theme, filters);
    const auto shown = screen(sf);
    const size_t pos = shown.find("Warning: mico cannot display codex content block future_audio");
    check(pos != std::string::npos && shown.find("Supported answer") != std::string::npos,
          "translation: supported content and a warning both survive turn folding");
    if (pos != std::string::npos) {
      const int y = int(std::count(shown.begin(), shown.begin() + pos, '\n'));
      const auto menu = chat.context_menu({5, y});
      std::string toggle;
      bool copy = false;
      for (const auto& item : menu) {
        if (item.action.starts_with("toggle:")) toggle = item.action;
        if (item.action == "copy_raw") copy = true;
      }
      std::string copied;
      check(copy && chat.on_action("copy_raw", filters, &copied) && copied == original,
            "translation: the warning copies the complete original transcript record");
      check(!toggle.empty() && chat.on_action(toggle, filters, nullptr), "translation: a warning offers inspection");
      chat.render(p, theme, filters);
      check(screen(sf).find("RAW_UNKNOWN_MARKER") != std::string::npos,
            "translation: expanding the warning reveals the unsupported content");
    }
  }

  // A message's menu says when it was sent, in local time, whichever agent
  // wrote the transcript; a record without a timestamp offers nothing.
  {
    const std::string stamp = "2026-10-12T07:56:46.483Z";
    tm utc{};
    utc.tm_year = 2026 - 1900; utc.tm_mon = 9; utc.tm_mday = 12;
    utc.tm_hour = 7; utc.tm_min = 56; utc.tm_sec = 46;
    const time_t secs = timegm(&utc);
    tm local{};
    localtime_r(&secs, &local);
    char want[32];
    strftime(want, sizeof want, "%Y-%m-%d %H:%M:%S", &local);

    const auto sent = [&](const std::string& path, const Adapter* adapter, const std::string& needle) {
      ChatRenderer chat; chat.open(path, adapter);
      Surface sf; sf.resize(110, 24); Painter p(sf, {0, 0, 110, 24});
      Filters filters; Theme theme;
      chat.render(p, theme, filters);
      const auto shown = screen(sf);
      const size_t pos = shown.find(needle);
      if (pos == std::string::npos) return std::string("<not drawn>");
      const int y = int(std::count(shown.begin(), shown.begin() + pos, '\n'));
      for (const auto& item : chat.context_menu({5, y}))
        if (item.label == "Sent") return item.enabled ? "<selectable>" : item.detail;
      return std::string();
    };
    const std::string claude = base + "/menu-time-claude.jsonl";
    put(claude, "{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":\"timestamped question\"},\"timestamp\":\"" + stamp + "\"}\n"
                "{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":\"untimed question\"}}\n");
    const std::string got = sent(claude, &claude_adapter(), "timestamped question");
    if (!got.starts_with(want)) fprintf(stderr, "  message menu: got '%s', wanted '%s...'\n", got.c_str(), want);
    check(got.starts_with(want), "message menu: a claude message says when it was sent, in local time");
    check(sent(claude, &claude_adapter(), "untimed question").empty(), "message menu: a record with no timestamp offers no time");

    const std::string codex = base + "/menu-time-codex.jsonl";
    put(codex, "{\"timestamp\":\"" + stamp + "\",\"type\":\"response_item\",\"payload\":{\"type\":\"message\",\"role\":\"user\","
               "\"content\":[{\"type\":\"input_text\",\"text\":\"codex question\"}]}}\n");
    check(sent(codex, &codex_adapter(), "codex question").starts_with(want), "message menu: a codex message says when it was sent");
  }

  // Working-directory flags change the matched folder, while the original
  // launch folder is preserved for parsing other relative arguments.
  {
    const std::string root = base + "/agent-cwd";
    const std::string target = root + "/target \"quoted\"";
    std::filesystem::create_directories(root + "/launch");
    std::filesystem::create_directories(target);
    EnvScope home("HOME", root);
    EnvScope codex_home("CODEX_HOME", root + "/codex-home");
    EnvScope omp_profile("OMP_PROFILE", "environment-profile");
    EnvScope agent_dir("PI_CODING_AGENT_DIR", "");
    EnvScope session_dir("PI_CODING_AGENT_SESSION_DIR", "");
    EnvScope config_dir("PI_CONFIG_DIR", ".omp");
    EnvScope data_dir("XDG_DATA_HOME", "");
    for (const std::string agent : {"codex", "omp"}) {
      const std::string exe = root + "/bin/" + agent;
      put(exe, R"PY(#!/usr/bin/env python3
import json, os, pathlib, sys
if '--help' in sys.argv:
    print('--no-daemon')
    sys.exit(0)
def option(name):
    for i, arg in enumerate(sys.argv):
        if arg == name:
            return sys.argv[i + 1]
        if arg.startswith(name + '='):
            return arg.split('=', 1)[1]
agent = pathlib.Path(sys.argv[0]).name
root = pathlib.Path(os.environ['HOME'])
(root / ('spawn-' + agent)).write_text(os.getcwd())
os.chdir(option('--cd') if agent == 'codex' else option('--cwd'))
if agent == 'codex':
    path = pathlib.Path(os.environ['CODEX_HOME']) / 'sessions/2026/10/10/rollout-cwd.jsonl'
    record = {'type': 'session_meta', 'payload': {'id': 'cwd-codex', 'cwd': os.getcwd()}}
else:
    path = root / '.omp/profiles' / option('--profile') / 'agent/sessions/slug/cwd.jsonl'
    record = {'type': 'session', 'id': 'cwd-omp', 'cwd': os.getcwd()}
path.parent.mkdir(parents=True, exist_ok=True)
writer = path.open('w')
writer.write(json.dumps(record, separators=(',', ':')) + '\n')
writer.flush()
os.write(1, b'READY\r\n')
os.read(0, 1)
)PY");
      chmod(exe.c_str(), 0700);
      LiveSession session;
      Launch l;
      l.agent = agent; l.cwd = root + "/launch";
      if (agent == "codex") l.argv = {exe, "--cd", "../target \"quoted\""};
      else l.argv = {exe, "--cwd=../target \"quoted\"", "--profile", "cli-profile"};
      session.start(l);
      check(session.cwd() == target, "agent cwd: relative CLI flags update mico's working folder");
      session.set_geometry(80, 20);
      for (int i = 0; i < 600 && session.transcript().empty() && !session.exited(); i++) {
        session.pump(); usleep(5000);
      }
      check(session.session_id() == "cwd-" + agent && !session.transcript().empty(),
            "agent cwd: Codex and CLI-profile omp transcripts attach in the overridden folder");
      std::ifstream initial(root + "/spawn-" + agent);
      std::string launched; std::getline(initial, launched);
      check(launched == root + "/launch", "agent cwd: the PTY starts in the user's original launch folder");
      session.pty().terminate();
    }
  }

  // The permissions chip opens Codex's picker with paced input. A fixture
  // refuses an Enter coalesced with the command, then reports settings as
  // the CLI does, without starting a model turn.
  {
    const std::string root = base + "/codex-picker";
    const std::string home = root + "/codex-home";
    EnvScope codex_home("CODEX_HOME", home);
    const std::string transcript = home + "/sessions/2026/10/10/rollout-picker.jsonl";
    put(transcript, R"({"type":"session_meta","payload":{"id":"picker-fixture","cwd":)" + js::quote(root) + "}}\n" +
        R"({"type":"turn_context","payload":{"approval_policy":"on-request","sandbox_policy":{"type":"workspace-write"}}})" "\n");
    const std::string fixture = root + "/picker.py";
    put(fixture, R"PY(import json, os, pathlib, select, sys, time, tty
root, transcript = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
tty.setraw(0)
os.write(1, 'Ready\r\n› \r\n'.encode())
(root / 'ready').touch()
command = os.read(0, 1024)
if command != b'/permissions':
    (root / 'error').write_text(repr(command))
    sys.exit(1)
time.sleep(.06)
if select.select([0], [], [], 0)[0]:
    (root / 'error').write_text('Enter arrived before command completion redrew')
    sys.exit(1)
os.write(1, '\x1b[2J\x1b[HCOMMAND_COMPLETION\r\n› /permissions\r\n'.encode())
if os.read(0, 1024) != b'\r':
    (root / 'error').write_text('missing Enter')
    sys.exit(1)
os.write(1, '\x1b[2J\x1b[HPermissions\r\n› 1. Ask for approval\r\n  2. Full Access\r\n'.encode())
(root / 'menu').touch()
if os.read(0, 1024) != b'2':
    (root / 'error').write_text('wrong selection')
    sys.exit(1)
with transcript.open('a') as f:
    f.write(json.dumps({'type': 'event_msg', 'payload': {'type': 'thread_settings_applied',
        'thread_settings': {'approval_policy': 'never', 'permission_profile': {'type': 'disabled'}}}}) + '\n')
os.write(1, '\x1b[2J\x1b[HPermissions updated\r\n› \r\n'.encode())
(root / 'done').touch()
time.sleep(10)
)PY");
    App app;
    LiveSession session;
    Launch launch;
    launch.agent = "codex";
    launch.session_id = "picker-fixture";
    launch.cwd = root;
    launch.argv = {"python3", fixture, root, transcript};
    session.start(launch);
    auto pane = make_session_pane(&session);
    pane->set_app(&app);
    Surface sf; sf.resize(100, 30);
    Painter p(sf, {0, 0, 100, 30});
    const auto wait_for = [&](const char* name) {
      for (int i = 0; i < 800; i++) {
        session.pump();
        pane->render(p, true);
        if (std::filesystem::exists(root + "/" + name)) return true;
        if (session.exited()) return false;
        usleep(5000);
      }
      return false;
    };
    check(wait_for("ready"), "codex: picker fixture starts");
    pane->on_action("chipcmd:/permissions");
    check(wait_for("menu") && !std::filesystem::exists(root + "/error"),
          "codex: permissions picker receives the command and Enter on separate settled frames");
    for (int i = 0; i < 100 && session.answer_sending(); i++) { session.pump(); usleep(5000); }
    check(session.send_answer({"2"}) && wait_for("done"), "codex: its permission picker accepts a selection");
    pane->on_action("toggle_view");
    pane->render(p, true);
    check(screen(sf).find("permissions never") != std::string::npos &&
              screen(sf).find("danger-full-access") != std::string::npos,
          "codex: returning to chat shows the applied permission and sandbox immediately");
    session.pty().terminate();
  }

  // Current Codex closes final answers by phase, even when the separate
  // task_complete record has not landed before the next user message.
  {
    const std::string path = base + "/codex-phases.jsonl";
    put(path,
        R"({"type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"first request"}]}})" "\n"
        R"({"type":"response_item","payload":{"type":"message","role":"assistant","phase":"commentary","content":[{"type":"output_text","text":"PHASECOMMENT"}]}})" "\n"
        R"({"type":"response_item","payload":{"type":"function_call","name":"shell","call_id":"p1","arguments":"ls"}})" "\n"
        R"({"type":"response_item","payload":{"type":"message","role":"assistant","phase":"final_answer","content":[{"type":"output_text","text":"PHASEANSWER"}]}})" "\n"
        R"({"type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"next request"}]}})" "\n");
    ChatRenderer chat;
    chat.open(path, &codex_adapter());
    Surface sf; sf.resize(80, 24);
    Painter p(sf, {0, 0, 80, 24});
    chat.render(p, Theme{}, Filters{});
    const std::string shown = screen(sf);
    check(shown.find("PHASEANSWER") != std::string::npos && shown.find("PHASECOMMENT") == std::string::npos &&
              shown.find("1 comment") != std::string::npos && shown.find("next request") != std::string::npos,
          "codex: final_answer remains visible after a new user turn, with earlier work folded");
  }

  // A cancelled codex turn has no answer, so nothing folds.
  {
    const std::string path = base + "/turns_codex.jsonl";
    put(path,
        R"({"type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"go"}]}})" "\n"
        R"({"type":"response_item","payload":{"type":"message","role":"assistant","content":[{"type":"output_text","text":"Looking CXMARK."}]}})" "\n"
        R"({"type":"response_item","payload":{"type":"function_call","name":"shell","call_id":"c1","arguments":"{\"command\":\"ls\"}"}})" "\n"
        R"({"type":"response_item","payload":{"type":"message","role":"assistant","content":[{"type":"output_text","text":"Half a thought CXLAST"}]}})" "\n"
        R"({"type":"event_msg","payload":{"type":"turn_aborted"}})" "\n");
    ChatRenderer chat;
    chat.open(path, &codex_adapter());
    Surface sf; sf.resize(80, 20);
    Painter p(sf, Rect{0, 0, 80, 20});
    Theme theme; Filters filters;
    chat.render(p, theme, filters);
    const std::string shown = screen(sf);
    check(shown.find("CXMARK") != std::string::npos && shown.find("CXLAST") != std::string::npos &&
              shown.find("\xE2\x96\x8E") == std::string::npos,
          "a cancelled turn keeps its steps, and has no answer");
  }

  // A reply read off the screen is drawn under the chat while the agent writes
  // it, and gives way to the transcript's message once that lands: the text
  // is on screen once, never twice.
  {
    const std::string path = base + "/draft.jsonl";
    const std::string user =
        R"({"type":"user","message":{"role":"user","content":"explain slow start"}})" "\n";
    put(path, user);
    ChatRenderer chat;
    chat.open(path, &claude_adapter());
    Surface sf; sf.resize(80, 20);
    Painter p(sf, Rect{0, 0, 80, 20});
    Theme theme; Filters filters;
    auto count = [&](std::string_view what) {
      const std::string s = screen(sf);
      size_t n = 0;
      for (size_t at = 0; (at = s.find(what, at)) != std::string::npos; at += what.size()) n++;
      return n;
    };
    chat.set_draft("**TCP Slow Start**\nIt begins with a small DRAFTWINDOW and grows");
    chat.render(p, theme, filters);
    check(count("DRAFTWINDOW") == 1 && chat.draft_shown(), "a streaming reply is drawn under the chat");
    check(count("**") == 0, "the draft is rendered as markdown");
    chat.set_draft("**TCP Slow Start**\nIt begins with a small DRAFTWINDOW and grows each round trip.");
    chat.render(p, theme, filters);
    check(count("round trip") == 1, "the draft grows as the screen does");

    put(path, R"({"type":"assistant","message":{"id":"m1","content":[{"type":"text","text":"## TCP Slow Start\n\nIt begins with a small `DRAFTWINDOW` and grows each round trip."}]}})" "\n", true);
    chat.poll_growth();
    chat.render(p, theme, filters);
    check(!chat.draft_shown() && count("DRAFTWINDOW") == 1,
          "the transcript's message replaces the draft, not doubles it");

    chat.set_draft("## TCP Slow Start\n\nIt begins with a small DRAFTWINDOW and grows each round trip.\n\n"
                   "Reading /tmp/shot.png 41s\n/tmp/shot.png (40s)");
    chat.render(p, theme, filters);
    check(!chat.draft_shown() && count("DRAFTWINDOW") == 1,
          "a draft holding the message and then more is the message");

    chat.set_draft("Now something the transcript has NOTYET");
    chat.render(p, theme, filters);
    check(chat.draft_shown() && count("NOTYET") == 1 && count("DRAFTWINDOW") == 1,
          "a new block after a committed one is drawn as a draft");

    // Claude shows a thinking block with text in it as a reply line over the
    // command it runs; the transcript has it as thinking, not text. It is
    // held all the same, or it is drawn as a draft for as long as the
    // command runs.
    put(path, R"({"type":"assistant","message":{"id":"m2","content":[{"type":"thinking","thinking":"S05 and S06 are re-rendered, so I'm forcing THINKLINE and then reassembling.\n\n"}]}})" "\n"
              R"({"type":"assistant","message":{"id":"m2","content":[{"type":"tool_use","id":"t1","name":"Bash","input":{"command":"sleep 30"}}]}})" "\n", true);
    chat.poll_growth();
    chat.set_draft("S05 and S06 are re-rendered, so I'm forcing THINKLINE and then reassembling.");
    chat.render(p, theme, filters);
    check(!chat.draft_shown() && count("THINKLINE") == 1,
          "a thinking line shown on screen over a running command is held by the transcript, not drawn as a draft");

    put(path, user, true);
    chat.poll_growth();
    chat.set_draft("It begins with a small DRAFTWINDOW and grows each round trip.");
    chat.render(p, theme, filters);
    check(chat.draft_shown(), "a message from an earlier turn does not hold a new draft");
    chat.set_draft("");
    chat.render(p, theme, filters);
    check(!chat.draft_shown(), "an empty draft clears it");
  }

  {
    // Claude's diff panel, as 2.1.287 draws it: no rule, a column in its own
    // background beside every row, its diff lines in theirs.
    const auto pad = [](std::string t, int to) {
      while (text::str_width(t) < to) t += ' ';
      return t;
    };
    const std::string side = "\x1b[48;2;30;32;40m", added = "\x1b[48;2;20;60;30m", off = "\x1b[49m";
    const auto row = [&](const std::string& left, const std::string& panel, bool plus = false) {
      return pad(left, 60) + side + " " + (plus ? added : "") + pad(panel, 38) + side + " " + off + "\r\n";
    };
    std::string rule;
    for (int i = 0; i < 60; i++) rule += "\xE2\x94\x80";
    const std::string dot = "\x1b[38;2;255;255;255m\xE2\x97\x8F\x1b[39m ";
    const std::string screen =
        row("\xE2\x9D\xAF commit it", "1 file changed") + row("", "") +
        row(dot + "Tests pass, so I'll update the test to use codex_adapter()", "230 +  COMMAND ${Python3_EXECUTABLE}", true) +
        row("  for consistency with the rest of the file, then commit.", "+sts/daemon_restore.py", true) +
        row("", "231    foreach(check claude_questions") + row("", "") + row(rule, "") +
        row("\xE2\x9D\xAF ", "") + row(rule, "") + row("  \xE2\x8F\xB8 manual mode on", "");
    Vt vt;
    vt.resize(100, 14);
    vt.write(screen);
    check(claude_adapter().screen_reply(vt) ==
              "Tests pass, so I'll update the test to use codex_adapter() for consistency with the rest of the file, then commit.",
          "claude's reply beside its diff panel is read without it when the panel is only a background");

    Vt edit;  // an edit's diff in the conversation, coloured to the edge: not a panel
    edit.resize(100, 14);
    std::string diff = dot + "Done.\r\n";
    for (int i = 0; i < 4; i++) diff += "     1" + std::to_string(i) + " " + added + pad("+ int x = " + std::to_string(i) + ";", 91) + off + "\r\n";
    edit.write(diff + "\r\n" + rule + "\r\n\xE2\x9D\xAF \r\n" + rule + "\r\n");
    check(side_panel_edge(edit, 0, 5, 2) < 0, "a diff coloured to the right edge is not a panel");
  }

  {
    // Codex sets its approval policy from /permissions; /approvals is gone.
    SessionState cx;
    codex_adapter().seed_state(cx);
    const auto label = [&](std::string_view key) {
      for (const auto& f : cx.fields)
        if (f.key == key) return f.label;
      return std::string();
    };
    const ChipControl c = codex_adapter().chip_control("approval");
    check(label("approval") == "permissions" && c.picker == "/permissions" && c.values.size() == 4 &&
              c.steps.size() == 3 && c.steps[0] == "/permissions" &&
              codex_adapter().chip_control("sandbox").values == c.values,
          "codex: its approval policy is the permissions chip, set through /permissions' menu");
  }

  {
    // Emoji: as wide as terminals draw them, and kept whole however many
    // code points they are made of.
    check(text::str_width("✅") == 2 && text::str_width("⚡") == 2 && text::str_width("🟢") == 2,
          "emoji: emoji drawn as pictures are two columns");
    check(text::str_width("⚠") == 1 && text::str_width("⚠️") == 2 && text::str_width("🌡") == 1,
          "emoji: a symbol is one column until the selector asks for its picture");
    check(text::str_width("🇮🇹") == 2 && text::str_width("👍🏽") == 2 && text::str_width("👩‍💻") == 2 &&
              text::str_width("a⚠️b") == 4,
          "emoji: flags, skin tones and joined emoji are one glyph of two columns");
    std::vector<text::Span> spans;
    text::wrap_spans("👩‍💻👩‍💻👩‍💻", 4, spans);
    check(spans.size() == 2 && spans[0].off == 0 && spans[1].off == spans[0].len,
          "emoji: wrapping never splits a joined emoji");

    Surface sf;
    sf.resize(12, 1);
    Painter p(sf, Rect{0, 0, 12, 1});
    const int drawn = p.text(0, 0, "a⚠️b👩‍💻c", Style{});
    std::string glyph;
    text::encode(sf.at(1, 0).cp, glyph);
    check(drawn == 7 && sf.at(1, 0).width == 2 && glyph == "⚠️" && screen(sf).starts_with("a⚠️b👩‍💻c "),
          "emoji: a cell holds the whole sequence and draws it back whole");

    Surface front;
    std::string out;
    encode_frame(sf, front, out, true);
    check(out.find("⚠️\x1b[1;4H") != std::string::npos && out.find("👩‍💻\x1b[1;7H") != std::string::npos,
          "emoji: the cursor is placed again after a glyph a terminal may measure differently");

    Vt vt;
    vt.resize(20, 2);
    vt.write("x👩‍💻y⚠");
    vt.write("️z🇮");
    vt.write("🇹!́");
    std::string row;
    for (const Cell& c : vt.row(0))
      if (c.width) text::encode(c.cp, row);
    check(row.starts_with("x👩‍💻y⚠️z🇮🇹! ") && vt.cursor().x == 10,
          "emoji: an agent's emoji take the columns it gave them, across reads");
  }

  // A chat just started is sent nothing until its input box is up and has
  // stayed up. Claude keeps what is typed while it loads but loses the Enter:
  // a model chip clicked at once left "/model opus" in its box, and the first
  // message was written after it ("/model opusWhat is…"). Codex draws its box,
  // then opens its update dialog over it, whose cursor starts on "Update now":
  // an Enter meant for a message ran npm, and codex exited.
  {
    const std::string root = base + "/first-input";
    const auto read = [](const std::string& path) {
      std::ifstream f(path);
      return std::string(std::istreambuf_iterator<char>(f), {});
    };
    put(root + "/claude.py", R"PY(import os, pathlib, select, sys, time, tty
root = pathlib.Path(sys.argv[1])
tty.setraw(0)
early = b''
start = time.time()
banner = False
while time.time() < start + 0.6:  # loading: typing is kept, an Enter is lost
    if not banner and time.time() >= start + 0.3:
        os.write(1, b' Claude Code\r\n\r\n')  # drawn before its box is
        banner = True
    if select.select([0], [], [], 0.02)[0]:
        b = os.read(0, 1024)
        (root / 'early').open('ab').write(b)
        early += b.replace(b'\r', b'')
rule = ('─' * 40 + '\r\n').encode()
os.write(1, b'\x1b[?2004h' + rule + '❯ '.encode() + early + b'\r\n' + rule)
line = early
while True:
    b = os.read(0, 1024)
    line += b
    while b'\r' in line:
        msg, line = line.split(b'\r', 1)
        msg = msg.replace(b'\x1b[200~', b'').replace(b'\x1b[201~', b'')
        (root / 'submitted').open('ab').write(msg + b'\n')
    os.write(1, b'\x1b[2J\x1b[H' + rule + '❯\u00a0'.encode() + line + b'\r\n' + rule)
)PY");
    put(root + "/codex.py", R"PY(import os, pathlib, select, sys, time, tty
root = pathlib.Path(sys.argv[1])
tty.setraw(0)
box = '\x1b[2J\x1b[H  >_ OpenAI Codex\r\n\r\n› Ask Codex to do anything\r\n  ? for shortcuts\r\n'.encode()
os.write(1, box)
rows = ['Update now (runs `npm install -g @openai/codex`)', 'Skip', 'Skip until next version']
def dialog(cursor):
    out = '\x1b[2J\x1b[H  Update available · 0.172.0 → 0.173.0\r\n\r\n'
    for i, r in enumerate(rows):
        out += ('› ' if i == cursor else '  ') + f'{i + 1}. {r}\r\n'
    os.write(1, (out + '\r\n  enter continue · esc skip').encode())
end = time.time() + 0.3
while time.time() < end:  # its box, and then the dialog over it
    if select.select([0], [], [], 0.02)[0]:
        (root / 'before-dialog').open('ab').write(os.read(0, 1024))
cursor = 0
dialog(cursor)
while True:
    b = os.read(0, 1024)
    if b in (b'\x1b[B', b'\x1b[A'):
        cursor = max(0, min(2, cursor + (1 if b == b'\x1b[B' else -1)))
        dialog(cursor)
    elif b == b'\r':
        if cursor == 0:
            (root / 'updated').touch()
            sys.exit(1)
        break
    else:
        (root / 'into-dialog').open('ab').write(b)
os.write(1, box)
line = b''
while True:
    line += os.read(0, 1024)
    os.write(1, b'.')
    if b'\r' in line:
        msg = line.split(b'\r')[0].replace(b'\x1b[200~', b'').replace(b'\x1b[201~', b'')
        (root / 'submitted').write_bytes(msg + b'\n')
        time.sleep(10)
)PY");
    for (const char* agent : {"claude", "codex"}) {
      std::filesystem::remove(root + "/submitted");
      LiveSession session;
      Launch l;
      l.agent = agent;
      l.cwd = root;
      l.argv = {"python3", root + "/" + agent + ".py", root};
      session.start(l);
      session.set_geometry(80, 20);
      // At once, as a user picking a model in a new chat and sending.
      if (std::string_view(agent) == "claude") {
        std::string key, value;
        check(apply_chip_choice(session, "chipset:/model opus", &key, &value) == ChipApplied::Done,
              "first input: a chip is taken while the agent starts");
      }
      check(session.send_parts({MessagePart{false, "What is a kangaroo?"}}),
            "first input: a message is taken while the agent starts");
      const size_t want = std::string_view(agent) == "claude" ? 2 : 1;
      const auto submitted = [&] {
        const std::string got = read(root + "/submitted");
        return size_t(std::count(got.begin(), got.end(), '\n'));
      };
      for (int i = 0; i < 1600 && submitted() < want && !session.exited(); i++) {
        session.pump();
        usleep(5000);
      }
      const std::string got = read(root + "/submitted");
      if (std::string_view(agent) == "claude") {
        check(got == "/model opus\nWhat is a kangaroo?\n" && !session.answer_failed(),
              "first input: claude runs the chip's command, then gets the message, each with its Enter");
        check(!std::filesystem::exists(root + "/early"), "first input: nothing is typed while claude loads");
      } else {
        check(got == "What is a kangaroo?\n", "first input: codex gets the message once its update dialog is skipped");
        check(!std::filesystem::exists(root + "/updated") && !std::filesystem::exists(root + "/into-dialog") &&
                  !std::filesystem::exists(root + "/before-dialog"),
              "first input: nothing goes to codex before its dialog or into it");
      }
      session.pty().terminate();
    }
    // Spinner output precedes the echo. Between pickers Codex briefly
    // repaints the old screen, including another numbered list. A second
    // command or a queued message must never land in either one.
    put(root + "/picker.py", R"PY(import os, pathlib, sys, time, tty
root = pathlib.Path(sys.argv[1])
tty.setraw(0)
def draw(s):
    os.write(1, ('\x1b[2J\x1b[H' + s).encode())
def get():
    key = os.read(0, 1024)
    with (root / 'picker-keys').open('ab') as log:
        log.write(key)
    return key
box = '› Ask Codex to do anything\r\n  ? for shortcuts'
draw(box)
for i in range(2):
    if get() != b'/model': sys.exit(1)
    draw('› /mo')
    time.sleep(.25)
    draw('› /model')
    if get() != b'\r': sys.exit(2)
    draw('  3. Sol\r\n› 1. Unrelated menu')
    time.sleep(.25)
    draw('  Select Model and Effort\r\n› 1. Astra\r\n  2. Sol')
    if get() != b'2': sys.exit(3)
    draw('  Select Reasoning Level for Sol\r\n› 1. Low\r\n  2. Medium\r\n  3. High')
    if get() != b'3': sys.exit(4)
    draw('› /model')
    time.sleep(.25)
    draw(box)
def message():
    line = b''
    while not line.endswith(b'\r'):
        line += get()
        draw(box if line.endswith(b'\r') else '› ' + line.decode())
message()
if get() != b'/model': sys.exit(5)
draw('› /modelmodel')
if get() != b'\x1b': sys.exit(6)
draw(box)
message()
draw('  Update Codex?\r\n› 1. Update now\r\n  2. Skip\r\n  enter continue · esc skip')
while True: get()
)PY");
    LiveSession picker;
    Launch l;
    l.agent = "codex";
    l.cwd = root;
    l.argv = {"python3", root + "/picker.py", root};
    picker.start(l);
    picker.set_geometry(80, 20);
    const std::string action = "chipsteps:model|sol|/model\x1f\r\x1f\x01pick:Sol\x1f\x01pick:High";
    for (int n = 0; n < 2; ++n) {
      std::string key, value;
      check(apply_chip_choice(picker, action, &key, &value) == ChipApplied::Done &&
                apply_chip_choice(picker, action, &key, &value) == ChipApplied::Busy,
            "model picker: one selection at a time");
      if (n == 1) picker.send_parts({MessagePart{false, "hello"}});
      for (int i = 0; i < 1400 && (picker.answer_sending() || picker.message_sending()); i++) {
        picker.pump();
        usleep(5000);
      }
      check(!picker.answer_sending() && !picker.answer_failed(), "model picker: waited for each expected redraw");
    }
    for (int i = 0; i < 200; ++i) {
      picker.pump();
      if (read(root + "/picker-keys").ends_with("hello\r") && picker.driver().command_input(picker.vt(), {})) break;
      usleep(5000);
    }
    check(read(root + "/picker-keys") == "/model\r23/model\r23hello\r",
          "model picker: repeated changes and a queued prompt never overlap");
    std::string key, value;
    check(apply_chip_choice(picker, action, &key, &value) == ChipApplied::Done, "model picker: start a third change");
    for (int i = 0; i < 130; ++i) { picker.pump(); usleep(5000); }
    picker.cancel_answer();
    check(picker.command_blocked() && picker.command_failed() && !picker.takes_input() &&
              apply_chip_choice(picker, action, &key, &value) == ChipApplied::Busy,
          "model picker: wrong echo blocks Enter, retries and follow-on messages");
    picker.send_parts({MessagePart{false, "after"}});
    for (int i = 0; i < 30; ++i) { picker.pump(); usleep(5000); }
    check(read(root + "/picker-keys").ends_with("hello\r/model"),
          "model picker: an abandoned command cannot swallow a queued message");
    picker.pty().write("\x1b");  // the user clears the agent's prompt in F2
    for (int i = 0; i < 500 && !picker.startup_prompt(); ++i) {
      picker.pump();
      usleep(5000);
    }
    check(read(root + "/picker-keys").ends_with("hello\r/model\x1b" "after\r") && !picker.command_blocked(),
          "model picker: the held prompt is released once the terminal is clear");
    check(!picker.starting() && picker.startup_prompt() && picker.needs_input() && !picker.takes_input(),
          "a late update dialog remains visible and blocks messages after the first turn");
    picker.pty().terminate();
  }

  std::filesystem::remove_all(base);
  return failures;
}
}  // namespace mico
