// acp-ask-proxy —— ACP 中间人：把 doubao 的权限确认搬到本机桌面
//
// 夹在「ACP 客户端」与「doubao acp serve」之间：
//   server 发出的 session/request_permission 被拦下，转成本机 askd 弹窗，由人点选；
//   其余 JSON-RPC 消息原样双向透传。上游客户端不会收到这条请求。
//
// 与 Python 版的实质差别（不是简单移植）：
//   读线程只做「读一行、判类型、转发」，权限处理全部丢给独立线程。
//   原版在读线程里同步等弹窗，最长 90 秒，这期间客户端发来的 cancel/close
//   一个都读不到，容易出现「点了按钮但对话已经僵住」。
//
// 环境变量与 Python 版保持一致：
//   ASK_PROXY_BIN / ASK_PROXY_ASK / ASK_PROXY_TIMEOUT_S / ASK_PROXY_ON_TIMEOUT
//   ASK_PROXY_BACKEND / ASK_PROXY_KEY / ASK_PROXY_LOG

use serde_json::{json, Value};
use std::fs::OpenOptions;
use std::io::{self, BufRead, BufReader, Write};
use std::path::{Path, PathBuf};
use std::process::{ChildStdin, Command, Stdio};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

type SharedIn = Arc<Mutex<Option<ChildStdin>>>;
type SharedOut = Arc<Mutex<io::Stdout>>;

struct Job {
    msg_id: Value,
    raw: String,
    req: Value,
    key: String,
    timeout_s: u64,
    allow_id: Option<String>,
    reject_id: Option<String>,
}

fn main() {
    std::process::exit(run());
}

fn run() -> i32 {
    let mut argv: Vec<String> = std::env::args().skip(1).collect();
    if argv.first().map(|s| s.as_str()) == Some("--") {
        argv.remove(0);
    }

    let bin = std::env::var("ASK_PROXY_BIN").unwrap_or_else(|_| default_doubao());
    if !Path::new(&bin).is_file() {
        eprintln!("找不到 doubao 可执行文件：{bin}");
        return 3;
    }

    let mut cmd = Command::new(&bin);
    if argv.is_empty() {
        cmd.arg("acp").arg("serve");
    } else {
        cmd.args(&argv);
    }

    log(&format!(
        "start: {} {}",
        bin,
        if argv.is_empty() { "acp serve".to_string() } else { argv.join(" ") }
    ));

    let mut child = match cmd
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::inherit())
        .spawn()
    {
        Ok(c) => c,
        Err(e) => {
            log(&format!("spawn failed: {e}"));
            return 4;
        }
    };

    let cin: SharedIn = Arc::new(Mutex::new(child.stdin.take()));
    let cout: SharedOut = Arc::new(Mutex::new(io::stdout()));

    // 上游客户端 → doubao 子进程
    {
        let cin = cin.clone();
        std::thread::spawn(move || {
            let stdin = io::stdin();
            let mut lock = stdin.lock();
            let mut buf = Vec::new();
            loop {
                buf.clear();
                match lock.read_until(b'\n', &mut buf) {
                    Ok(0) => break,
                    Ok(_) => {}
                    Err(_) => break,
                }
                if buf.iter().all(|b| b.is_ascii_whitespace()) {
                    continue;
                }
                if !buf.ends_with(b"\n") {
                    buf.push(b'\n');
                }
                if !write_in(&cin, &buf) {
                    break;
                }
            }
            // 上游 EOF：给子进程发 EOF，让它自然收尾
            if let Ok(mut g) = cin.lock() {
                let _ = g.take();
            }
        });
    }

    // doubao 子进程 stdout → 上游（权限请求就地拦截）
    let mut reader = BufReader::new(child.stdout.take().expect("child stdout"));
    let mut buf = Vec::new();
    loop {
        buf.clear();
        let n = match reader.read_until(b'\n', &mut buf) {
            Ok(n) => n,
            Err(_) => 0,
        };
        if n == 0 {
            break;
        }
        let text = String::from_utf8_lossy(&buf);
        let raw = text.trim_end_matches(|c| c == '\n' || c == '\r');
        if raw.trim().is_empty() {
            continue;
        }

        let intercepted = match serde_json::from_str::<Value>(raw) {
            Ok(v) => maybe_intercept(v, raw.to_string(), &cin, &cout),
            Err(_) => false,
        };
        if !intercepted {
            write_out(&cout, raw);
        }
    }

    let rc = child.wait().map(|s| s.code().unwrap_or(-1)).unwrap_or(-1);
    log(&format!("exit rc={rc}"));
    ensure_service_alive();
    rc
}

fn maybe_intercept(msg: Value, raw: String, cin: &SharedIn, cout: &SharedOut) -> bool {
    if msg.get("method").and_then(|m| m.as_str()) != Some("session/request_permission") {
        return false;
    }
    if msg.get("id").is_none() {
        return false;
    }

    let job = build_request(&msg, raw);
    if job.allow_id.is_none() && job.reject_id.is_none() {
        let dump = serde_json::to_string(msg.get("params").unwrap_or(&Value::Null)).unwrap_or_default();
        log(&format!(
            "skip: no usable option ids {}",
            dump.chars().take(200).collect::<String>()
        ));
        return false;
    }

    let cin = cin.clone();
    let cout = cout.clone();
    std::thread::spawn(move || handle_permission(job, &cin, &cout));
    true
}

fn handle_permission(job: Job, cin: &SharedIn, cout: &SharedOut) {
    let t0 = Instant::now();
    let backend = std::env::var("ASK_PROXY_BACKEND").unwrap_or_else(|_| "askd".into());
    let (ans, why) = if backend == "askwin" {
        ask_via_askwin(&job.req, job.timeout_s)
    } else {
        ask_via_askd(&job.req, job.timeout_s)
    };
    let dt = t0.elapsed().as_millis();

    let ans = match ans {
        Some(a) => a,
        None => {
            // 拿不到答案就把原请求还给上游，让它按自己的 UI 弹窗（绝不静默放行）
            log(&format!("fallback upstream ({why}) key={}", job.key));
            write_out(cout, &job.raw);
            return;
        }
    };

    let mut status = ans.get("status").and_then(|s| s.as_str()).map(|s| s.to_string());
    let choice = ans.get("choice").and_then(|c| c.as_str()).map(|s| s.to_string());
    if status.is_none() && choice.is_some() {
        status = Some("ok".into()); // askwin 直接写答案文件，没有 status 包装
    }

    let (allowed, note) = match status.as_deref() {
        Some("denied") => (
            false,
            format!(
                "deny:{}",
                ans.get("reason").and_then(|r| r.as_str()).unwrap_or("")
            ),
        ),
        Some("ok") => (
            choice.as_deref() == Some("allow"),
            format!(
                "choice={:?} scope={:?}",
                choice,
                ans.get("scope").and_then(|s| s.as_str())
            ),
        ),
        other => {
            // 超时 / 重复 / 非法：按安全默认处理，不再往上游抛
            let allow_on_timeout = std::env::var("ASK_PROXY_ON_TIMEOUT")
                .map(|v| v == "allow")
                .unwrap_or(false);
            (
                allow_on_timeout,
                format!(
                    "status={:?} -> {}",
                    other,
                    if allow_on_timeout { "allow" } else { "reject" }
                ),
            )
        }
    };

    // 用户在弹窗里改写了命令：协议上没有「带参数批准」这种结果，
    // 唯一诚实的做法是拒绝原命令，再把改后的版本作为一条消息交回会话，
    // 让人能直接照着重发，而不是我们假装替他改了参数。
    let edited = ans
        .get("edited")
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .trim()
        .to_string();

    let oid = if !edited.is_empty() || !allowed {
        job.reject_id.clone()
    } else {
        job.allow_id.clone()
    };
    let oid = match oid {
        Some(o) => o,
        None => {
            log("no option id for decision, fallback upstream");
            write_out(cout, &job.raw);
            return;
        }
    };

    let mut result = json!({"outcome": {"outcome": "selected", "optionId": oid}});
    if !edited.is_empty() {
        result["_meta"] = json!({"edited": edited});
    }
    let reply = json!({
        "jsonrpc": "2.0",
        "id": job.msg_id.clone(),
        "result": result
    });
    let mut line = serde_json::to_string(&reply).unwrap_or_default();
    line.push('\n');
    write_in(cin, line.as_bytes());

    if !edited.is_empty() {
        // 拒绝之后会话不会自己继续，所以直接把「要按什么重发」推到界面上，
        // 免得人还得回头翻日志才知道刚才改的那行去哪了。
        let sid = job
            .req
            .get("session")
            .and_then(|s| s.as_str())
            .unwrap_or("")
            .trim_start_matches("acp-")
            .to_string();
        let text = format!(
            "原命令已拒绝。要按你改的版本执行，把下面这段发给我：\n\n```\n{}\n```",
            edited
        );
        let note = json!({
            "jsonrpc": "2.0",
            "method": "session/update",
            "params": {
                "sessionId": sid,
                "update": {
                    "sessionUpdate": "agent_message_chunk",
                    "content": {"type": "text", "text": text}
                }
            }
        });
        write_out(cout, &serde_json::to_string(&note).unwrap_or_default());
    }

    log(&format!(
        "permission kind={} key={} -> {} ({}, {}ms)",
        job.key, job.key, oid, note, dt
    ));
}

// ---------- 语义键：把一条命令压成「动作 + 目标」 ----------
// policy 规则要能表达「允许 rm -rf /tmp/build，但拒绝 rm -rf /home」。
// 只按 kind 生成 key（acp.execute）做不到，粒度太粗；
// 按整条命令做 hash 又不可读、没法通配。折中是 prog[.sub][.flags]:target。

fn shell_tokens(cmd: &str) -> Vec<String> {
    let mut out: Vec<String> = Vec::new();
    let mut cur = String::new();
    let mut quote: Option<char> = None;
    let mut it = cmd.chars();
    while let Some(c) = it.next() {
        if let Some(q) = quote {
            if c == q {
                quote = None;
            } else if c == '\\' && q == '"' {
                if let Some(n) = it.next() {
                    cur.push(n);
                }
            } else {
                cur.push(c);
            }
            continue;
        }
        match c {
            '\'' | '"' => quote = Some(c),
            '\\' => {
                if let Some(n) = it.next() {
                    cur.push(n);
                }
            }
            c if c.is_whitespace() => {
                if !cur.is_empty() {
                    out.push(std::mem::take(&mut cur));
                }
            }
            '>' | '|' | ';' | '&' => {
                if !cur.is_empty() {
                    out.push(std::mem::take(&mut cur));
                }
                out.push(c.to_string());
            }
            _ => cur.push(c),
        }
    }
    if !cur.is_empty() {
        out.push(cur);
    }
    out
}

#[derive(Default)]
struct CmdShape {
    verb: String,
    target: String,
}

fn shape_command(cmd: &str) -> CmdShape {
    let toks = shell_tokens(cmd);
    if toks.is_empty() {
        return CmdShape::default();
    }
    // 跳过 sudo / env / nohup / time 这类包装，以及它们的选项与 KEY=VALUE
    let mut i = 0usize;
    while i < toks.len() {
        let t = toks[i].as_str();
        if matches!(
            t,
            "sudo" | "env" | "nohup" | "time" | "command" | "builtin" | "exec"
        ) {
            i += 1;
        } else if i > 0 && (t.starts_with('-') || (t.contains('=') && !t.starts_with('/'))) {
            i += 1;
        } else {
            break;
        }
    }
    if i >= toks.len() {
        return CmdShape::default();
    }
    let prog_raw = &toks[i];
    let prog = prog_raw.rsplit('/').next().unwrap_or(prog_raw).to_string();

    let mut flags: Vec<String> = Vec::new();
    let mut pos: Vec<String> = Vec::new();
    let mut redirect = String::new();
    let mut j = i + 1;
    while j < toks.len() {
        let t = toks[j].clone();
        if t == ">" || t == ">>" {
            if j + 1 < toks.len() {
                redirect = toks[j + 1].clone();
                j += 2;
                continue;
            }
            j += 1;
            continue;
        }
        if t == "|" || t == ";" || t == "&" {
            j += 1;
            continue;
        }
        if t.len() > 1 && t.starts_with('-') {
            flags.push(t.trim_start_matches('-').to_string());
        } else {
            pos.push(t);
        }
        j += 1;
    }
    flags.sort();
    flags.dedup();

    const SUB: &[&str] = &[
        "git", "npm", "pnpm", "yarn", "cargo", "systemctl", "docker", "kubectl", "apt",
        "apt-get", "dnf", "pacman", "pip", "pip3", "uv", "go", "rustup",
    ];
    let mut parts: Vec<String> = vec![prog.clone()];
    let mut target = String::new();
    if SUB.contains(&prog.as_str()) && !pos.is_empty() {
        parts.push(pos[0].clone());
        if pos.len() > 1 {
            target = pos[1..].join("/");
        }
    } else if !pos.is_empty() {
        target = pos[0].clone();
    }
    if !flags.is_empty() {
        parts.push(flags.join(""));
    }
    if !redirect.is_empty() {
        parts.push("redirect".to_string());
        if target.is_empty() {
            target = redirect;
        }
    }
    let verb = parts.join(".");
    if target.len() > 1 && target.ends_with('/') {
        target.pop();
    }
    CmdShape { verb, target }
}

fn build_request(msg: &Value, raw: String) -> Job {
    let params = msg.get("params").cloned().unwrap_or(json!({}));
    let tc = params.get("toolCall").cloned().unwrap_or(json!({}));

    let kind = tc
        .get("kind")
        .and_then(|k| k.as_str())
        .map(|s| s.to_lowercase())
        .unwrap_or_else(|| "other".to_string());
    let title = tc
        .get("title")
        .and_then(|t| t.as_str())
        .map(|s| s.to_string())
        .unwrap_or_else(|| kind.clone());
    let raw_input = tc.get("rawInput").cloned().unwrap_or(json!({}));
    let locs: Vec<String> = tc
        .get("locations")
        .and_then(|l| l.as_array())
        .map(|a| {
            a.iter()
                .filter_map(|x| x.get("path").and_then(|p| p.as_str()).map(|s| s.to_string()))
                .collect()
        })
        .unwrap_or_default();

    let (verb, impact, reversible) = kind_text(&kind);

    // 语义键：policy 规则按这个匹配，`exec.rm.rf:/tmp/*` 这种写法才有意义。
    // ASK_PROXY_KEY=coarse 退回旧的粗粒度 key（acp.execute），兼容老规则。
    let coarse = std::env::var("ASK_PROXY_KEY")
        .map(|v| v == "coarse")
        .unwrap_or(false);
    let command = raw_input
        .get("command")
        .and_then(|v| v.as_str())
        .or_else(|| raw_input.get("cmd").and_then(|v| v.as_str()))
        .or_else(|| raw_input.get("script").and_then(|v| v.as_str()))
        .unwrap_or("")
        .to_string();
    let shape = if kind == "execute" {
        shape_command(&command)
    } else {
        CmdShape::default()
    };
    let path0 = locs.first().cloned().unwrap_or_default();

    let key = if coarse {
        format!("acp.{kind}")
    } else {
        match kind.as_str() {
            "execute" => {
                if shape.verb.is_empty() {
                    format!("acp.execute")
                } else if shape.target.is_empty() {
                    format!("exec.{}", shape.verb)
                } else {
                    format!("exec.{}:{}", shape.verb, shape.target)
                }
            }
            "write" | "edit" | "read" => {
                if path0.is_empty() {
                    format!("acp.{kind}")
                } else {
                    format!("{kind}:{path0}")
                }
            }
            "fetch" => {
                // 只留主机名：URL 的参数每次不同，用整串会让 key 永远漂移
                let host = path0
                    .split("://")
                    .nth(1)
                    .unwrap_or(path0.as_str())
                    .split('/')
                    .next()
                    .unwrap_or("");
                if host.is_empty() {
                    "acp.fetch".to_string()
                } else {
                    format!("fetch:{host}")
                }
            }
            _ => format!("acp.{kind}"),
        }
    };

    let target = locs
        .first()
        .cloned()
        .unwrap_or_else(|| "（未指明目标）".to_string());
    let base = Path::new(target.trim_end_matches('/'))
        .file_name()
        .map(|f| f.to_string_lossy().to_string())
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| target.clone());
    let headline = format!("豆包要{verb}：{base}");
    let detail = format!(
        "工具：{title}\n类型：{kind}\n目标：{}\n参数：{}",
        if locs.is_empty() { target.clone() } else { locs.join(", ") },
        serde_json::to_string(&raw_input)
            .unwrap_or_default()
            .chars()
            .take(800)
            .collect::<String>()
    );

    // askd 侧限定了 5–600 秒，超出会直接返回 bad_request 并让本条请求回退上游，
    // 所以在源头钳住，避免用户配了 3 秒这种值之后每次都被拒。
    let timeout_s = std::env::var("ASK_PROXY_TIMEOUT_S")
        .ok()
        .and_then(|v| v.parse::<u64>().ok())
        .unwrap_or(90)
        .clamp(5, 600);

    let options: Vec<Value> = params
        .get("options")
        .and_then(|o| o.as_array())
        .cloned()
        .unwrap_or_default();
    let allow_id = pick_option(&options, true);
    let reject_id = pick_option(&options, false);

    // 可改写：凡是会改动本机的（执行 / 写 / 改 / 删除...），都给一个可编辑的入口。
// 只读类（读文件、检索、访问网络、内部推理）没有可改的东西，不占地方。
// 豆包有时不带 rawInput（参数是空的），这时也不能把入口藏起来——
// 让人自己写一版，比逼他重开一轮强。
    let draft = raw_input
        .get("command")
        .and_then(|v| v.as_str())
        .or_else(|| raw_input.get("cmd").and_then(|v| v.as_str()))
        .or_else(|| raw_input.get("script").and_then(|v| v.as_str()))
        .unwrap_or("")
        .to_string();
    let editable = !matches!(kind.as_str(), "read" | "fetch" | "search" | "think");

    let req = json!({
        // 给 askd 的内置守选用：原文用来匹配危险模式，target 用来匹配路径规则
        "command": command.chars().take(2000).collect::<String>(),
        "target": if kind == "execute" { shape.target.clone() } else { path0.clone() },
        "op_class": match kind.as_str() {
            "read" | "fetch" | "search" | "think" => "readonly",
            "write" | "edit" => "mutate",
            "execute" => "exec",
            _ => "other",
        },
        "editable": editable,
        "draft": draft,
        "headline": headline.chars().take(200).collect::<String>(),
        "detail": detail.chars().take(4000).collect::<String>(),
        "why": "这次工具调用需要人拍板。原本的确认框弹在远端网页上，改到本机桌面。",
        "impact": impact,
        "reversible": reversible,
        "mode": "choice",
        "level": "L1",
        "key": key,
        "session": format!(
            "acp-{}",
            params.get("sessionId").and_then(|s| s.as_str()).unwrap_or("unknown")
        ),
        "timeout_s": timeout_s,
        "source": "acp-proxy",
        // 关掉 askd 的去重复用：用户选了「仅这一次」就该每次都问
        "dedup_window_s": 0,
        "blocks": [{
            "type": "choice_cards",
            "items": [
                {"id": "allow", "label": "允许这一次", "consequence": "立刻执行这次工具调用"},
                {"id": "reject", "label": "不执行", "consequence": "这次调用被拒，豆包会换个做法或停下来"}
            ]
        }]
    });

    Job {
        msg_id: msg.get("id").cloned().unwrap_or(Value::Null),
        raw,
        req,
        key,
        timeout_s,
        allow_id,
        reject_id,
    }
}

fn kind_text(kind: &str) -> (&'static str, &'static str, &'static str) {
    match kind {
        "read" => ("读取文件", "只读取内容，不改动任何东西。", "yes"),
        "edit" => ("修改文件", "写回文件内容，原内容会被覆盖。", "partial"),
        "write" => ("写入文件", "新建或覆盖目标文件。", "partial"),
        "execute" => ("执行命令", "在本机跑一条命令，影响范围取决于命令本身。", "partial"),
        "fetch" => ("访问网络", "向外部地址发起请求。", "yes"),
        "search" => ("检索内容", "只读检索，不改动任何东西。", "yes"),
        "think" => ("内部推理", "不触碰本机任何资源。", "yes"),
        _ => ("调用工具", "这一步会改动本机资源。", "partial"),
    }
}

fn pick_option(options: &[Value], allow: bool) -> Option<String> {
    let mut cands: Vec<(String, String)> = Vec::new();
    for o in options {
        let oid = o
            .get("optionId")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let kind = o
            .get("kind")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_lowercase();
        cands.push((oid, kind));
    }

    let order: [&str; 3] = if allow {
        ["allow_once", "allow_always", "allow"]
    } else {
        ["reject_once", "reject_always", "reject"]
    };
    for name in order {
        for (oid, kind) in &cands {
            if kind == name || oid == name {
                return Some(oid.clone());
            }
        }
    }
    let prefix = if allow { "allow" } else { "reject" };
    for (oid, kind) in &cands {
        if kind.starts_with(prefix) || oid.starts_with(prefix) {
            return Some(oid.clone());
        }
    }
    None
}

fn ask_via_askd(req: &Value, timeout_s: u64) -> (Option<Value>, String) {
    let askd = match find_askd() {
        Some(p) => p,
        None => return (None, "no-askd".to_string()),
    };

    let mut child = match Command::new(&askd)
        .args(["--send", "-"])
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .spawn()
    {
        Ok(c) => c,
        Err(e) => return (None, format!("spawn-askd:{e}")),
    };

    if let Some(mut si) = child.stdin.take() {
        let s = serde_json::to_string(req).unwrap_or_default();
        let _ = si.write_all(s.as_bytes());
        // si 在这里 drop，等价于关闭 askd 的 stdin
    }

    let (tx, rx) = std::sync::mpsc::channel();
    std::thread::spawn(move || {
        let _ = tx.send(child.wait_with_output());
    });

    match rx.recv_timeout(Duration::from_secs(timeout_s + 30)) {
        Ok(Ok(o)) => {
            let code = o.status.code().unwrap_or(-1);
            if code == 4 {
                return (None, "daemon-down".to_string());
            }
            let text = String::from_utf8_lossy(&o.stdout);
            let last = text.lines().filter(|l| !l.trim().is_empty()).last();
            match last.and_then(|l| serde_json::from_str::<Value>(l).ok()) {
                Some(v) => (Some(v), format!("rc={code}")),
                None => (None, format!("empty(rc={code})")),
            }
        }
        Ok(Err(e)) => (None, format!("wait:{e}")),
        Err(_) => (None, "askd-timeout".to_string()),
    }
}

fn ask_via_askwin(req: &Value, timeout_s: u64) -> (Option<Value>, String) {
    let bin = exe_dir().join("askwin");
    if !bin.is_file() {
        return (None, "no-askwin".to_string());
    }

    let stamp = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let dir = std::env::temp_dir();
    let rq = dir.join(format!("askreq-{}-{stamp}.json", std::process::id()));
    let an = dir.join(format!("askans-{}-{stamp}.json", std::process::id()));

    let _ = std::fs::write(&rq, serde_json::to_string(req).unwrap_or_default());
    let ok = Command::new(&bin)
        .arg(&rq)
        .arg(&an)
        .args(["--timeout", &timeout_s.to_string(), "--selftest"])
        .env("ASK_SELFTEST", "1")
        .env("ASK_REVOKE_MS", "0")
        .env("ASK_IGNORE_IDLE", "1")
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .status()
        .is_ok();

    let ans = if ok {
        std::fs::read_to_string(&an)
            .ok()
            .and_then(|s| serde_json::from_str::<Value>(&s).ok())
    } else {
        None
    };
    let _ = std::fs::remove_file(&rq);
    let _ = std::fs::remove_file(&an);

    match ans {
        Some(v) => (Some(v), "askwin".to_string()),
        None => (None, "askwin-fail".to_string()),
    }
}

fn ensure_service_alive() {
    let bin = std::env::var("ASK_PROXY_BIN").unwrap_or_else(|_| default_doubao());
    if !Path::new(&bin).is_file() {
        return;
    }
    let running = Command::new(&bin)
        .arg("--service-status")
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .output()
        .map(|o| String::from_utf8_lossy(&o.stdout).contains("运行中"))
        .unwrap_or(true);
    if running {
        return;
    }
    log("service not running, restarting");
    let _ = Command::new(&bin)
        .arg("--service-start")
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .status();
}

fn write_in(cin: &SharedIn, data: &[u8]) -> bool {
    let mut g = match cin.lock() {
        Ok(g) => g,
        Err(_) => return false,
    };
    match g.as_mut() {
        Some(si) => si.write_all(data).and_then(|_| si.flush()).is_ok(),
        None => false,
    }
}

fn write_out(cout: &SharedOut, line: &str) {
    if let Ok(mut o) = cout.lock() {
        let _ = o.write_all(line.as_bytes());
        let _ = o.write_all(b"\n");
        let _ = o.flush();
    }
}

fn find_askd() -> Option<PathBuf> {
    if let Ok(p) = std::env::var("ASK_PROXY_ASK") {
        let pb = PathBuf::from(&p);
        if pb.is_file() {
            return Some(pb);
        }
    }
    let local = exe_dir().join("askd");
    if local.is_file() {
        return Some(local);
    }
    if let Ok(paths) = std::env::var("PATH") {
        for d in paths.split(':') {
            let c = Path::new(d).join("askd");
            if c.is_file() {
                return Some(c);
            }
        }
    }
    None
}

fn exe_dir() -> PathBuf {
    std::env::current_exe()
        .ok()
        .and_then(|p| p.parent().map(|p| p.to_path_buf()))
        .unwrap_or_else(|| PathBuf::from("."))
}

fn default_doubao() -> String {
    let home = std::env::var("HOME").unwrap_or_else(|_| "/root".to_string());
    format!("{home}/.local/share/doubao_cli/app/current/doubao")
}

fn log_path() -> String {
    if let Ok(p) = std::env::var("ASK_PROXY_LOG") {
        if !p.is_empty() {
            return p;
        }
    }
    let home = std::env::var("HOME").unwrap_or_else(|_| "/root".to_string());
    format!("{home}/.local/share/ask-gateway/acp-proxy.log")
}

fn log(msg: &str) {
    let path = log_path();
    if let Some(dir) = Path::new(&path).parent() {
        let _ = std::fs::create_dir_all(dir);
    }
    if let Ok(mut f) = OpenOptions::new().create(true).append(true).open(&path) {
        let _ = writeln!(f, "{} {}", fmt_now(), msg);
    }
}

fn fmt_now() -> String {
    let secs = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0)
        + 8 * 3600; // 本地时区 UTC+8
    let days = secs.div_euclid(86400);
    let rem = secs.rem_euclid(86400);
    let (y, m, d) = civil_from_days(days);
    format!(
        "{:04}-{:02}-{:02}T{:02}:{:02}:{:02}",
        y,
        m,
        d,
        rem / 3600,
        (rem % 3600) / 60,
        rem % 60
    )
}

fn civil_from_days(z: i64) -> (i64, u32, u32) {
    let z = z + 719468;
    let era = if z >= 0 { z } else { z - 146096 } / 146097;
    let doe = (z - era * 146097) as u64;
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let y = yoe as i64 + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    (if m <= 2 { y + 1 } else { y }, m as u32, d as u32)
}