# Baozi

**A desktop window for the Doubao CLI agent — one window, one session, and the input box never locks while the agent is working.**

[English](README.md) | [简体中文](README.zh-CN.md)

Baozi is a Qt6/QWebEngine client that speaks the ACP (Agent Client Protocol) to an agent process over stdio. It exists because a terminal is a bad place to live with an agent for an hour: you cannot read a diff, you cannot see which tool is running, and a permission prompt is a `y/N` character that scrolls away.

It ships no model and no agent. The child process is launched as `doubao acp serve -C <cwd>`, so what you are driving is the Doubao CLI — not an arbitrary ACP implementation. Without the CLI installed, the first screen is a setup card with the install commands and a self-check, not an empty window.

```
Baozi (C++/Qt6) ──stdio ACP──▶ agent (doubao acp serve)
      │
      ├─▶ acp-ask-proxy (Rust) ──▶ ask-gateway ──▶ desktop dialog
      └─▶ WebEngine UI (HTML/CSS/JS in res/)
```

![Baozi: one window, one session, tool calls as steps](docs/screenshots/02-timeline.png)

## What it does

- **One window = one ACP session.** Session state, transcript header, model and reasoning level live in that window. Switching workspace kills the session and starts a new one — because a workspace *is* a session in ACP.
- **Input stays live during a turn.** Enter queues the message and sends it after `end_turn`; `Ctrl+Enter` cancels the current turn and then sends. The queue is a real queue, not a disabled textarea.
- **A live timeline.** Every tool call is a step with its own state, duration and collapsible output. Thought blocks longer than a screen collapse to one line; click to expand.
- **Permission cards with four answers, one of which is a hold.** `allow once / allow this task / deny / hold-to-confirm` — the last one is required for L3 (destructive) operations and is also where a recent-L3 ledger is shown, read-only.
- **Ask runs out of process.** When the agent needs a decision that is not a permission, Baozi routes it through `acp-ask-proxy` to `ask-gateway`, which owns its own window, its own time bar and its own scope model.
- **Elevation is done by the host, not the agent.** See below.

## The elevation boundary

An agent subprocess cannot escalate privilege, and that is not a bug to work around — it is the point. In practice the ACP child runs with `NoNewPrivs=1`, so `sudo`'s and `pkexec`'s setuid bit is **ignored by the kernel**; the prompt can appear and the command still fails with EPERM.

Baozi therefore splits the job:

1. The bridge detects `sudo / su / doas / pkexec` in a tool call *and* reads `NoNewPrivs` from the **agent child's** `/proc/<pid>/status` to confirm it really cannot escalate.
2. It hands the command to the host side, which runs `pkexec` itself (through `systemd-run --user` so the polkit dialog is owned by a live unit, not by the window that may be closing).
3. A watchdog closes the attempt after 180s if polkit never answers.
4. The result goes to the user and the transcript — **not** back into the agent's context as if the agent had run it.

Two consequences worth stating plainly: `allow` in a permission card can never grant root, and a command that needs root cannot be approved into working. It either goes through the host path or it does not happen.

## Requirements

- Linux with X11 (developed on Deepin 23 / Debian 13).
- Qt 6 runtime: Core, Gui, Widgets, Network, WebEngineWidgets, WebEngineCore, WebChannel; plus `libx11-6`, `libxss1`.
- To build: a C++17 compiler and Qt's `moc`. WebEngine headers are vendored under `.qt-headers/`, so `-dev` packages are not required.
- The Doubao CLI on `PATH`, invoked as `doubao acp serve -C <cwd>` (install: `npm i -g '@bytedance/doubao-cli'`), plus a logged-in Doubao account for real use.
- `BAOZI_DOUBAO=/path/to/binary` overrides the child, but that binary must accept the same `acp serve -C` command line.

## Build and run

```bash
./baozi_build.sh                     # → ./baozi
cd proxy-rs && cargo build --release   # → target/release/acp-ask-proxy

./package_deb.sh                       # → baozi_0.9.17_amd64.deb
sudo dpkg -i baozi_0.9.17_amd64.deb
```

Run from the tree:

```bash
./baozi --cwd "$HOME/project" --title "重构"
```

Optional flags: `--shot out.png --shot-delay 1200` renders the window and exits — used for visual regression.

If `acp-ask-proxy` is not on `PATH`, Baozi looks in `~/.local/bin`. Without it the window still works; it just cannot hand permission decisions to the desktop dialog and falls back to in-window cards.

## Layout of the repo

| Path | What |
|---|---|
| `baozi.cpp` | Window, HTML/CSS/JS UI, streaming render, queue, timeline |
| `baozi_acp.cpp/h` | ACP transport over stdio: spawn, JSON-RPC, session lifecycle, reconnect |
| `baozi_bridge.cpp/h` | Tool-call interception, policy, elevation detection and handoff |
| `baozi_preview.cpp/h` | Preview window: md / html / image / text / PDF (pdf.js) / docx / xlsx |
| `baozi_registry.cpp/h` | Session registry and transcript binding, `~/.local/share/baozi/registry.json` |
| `proxy-rs/` | `acp-ask-proxy` — ACP man-in-the-middle that turns permission prompts into desktop dialogs |
| `res/` | The web UI, plus vendored pdf.js, xlsx.js, mammoth.js |
| `assets/` | Icons |
| `tests/` | Regression scripts |

State lives in `~/.config/baozi/` (config) and `~/.local/share/baozi/` (registry, transcripts, `qwebchannel.js`).

## Limitations

- Linux/X11 only; no Wayland-native path yet.
- One window per session, and no multi-window tiling — that is a deliberate deferral, not an oversight.
- Attachments are passed as file paths in the prompt text; ACP currently has no `image` content block here, and Baozi does not pretend otherwise.
- No sandbox around tool execution beyond what the agent itself enforces.

## Try it without an account

```bash
baozi --demo
```

`--demo` swaps the agent for a bundled one (`tests/demo_agent.py`, installed to
`/usr/lib/baozi/demo_agent.py`). It speaks real ACP over stdio — same transport,
same UI — but the model is scripted. You get a timeline, a permission card and the
L3 hold without touching an account. `DEMO_MODE=permission` makes it stop at the
card; the default runs to the end of the turn.

## Related project

- **[ask-gateway](https://github.com/yuewanghai/ask-gateway)** — the decision gateway.
  When the agent needs *which one* rather than *may I*, Baozi hands the question to
  Ask, which owns its own window, time bar and scope rules. Both are MIT.

## Links

- Repository: https://github.com/yuewanghai/baozi
- Issues: https://github.com/yuewanghai/baozi/issues
- Screenshots: `docs/screenshots/`

## License

MIT — see [LICENSE](LICENSE). Copyright (c) 2026 yuewanghai.
