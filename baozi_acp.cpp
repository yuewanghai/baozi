#include "baozi_acp.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QLocalSocket>
#include <QStandardPaths>
#include <QTimer>

#include "baozi_agent.h"

#include <unistd.h>
#include <QElapsedTimer>
#include <QDebug>

// 临时计时（BAOZI_TIMING=1 才开）：定位“切会话卡”到底卡在杀进程、起进程、
// 还是 session/load 的回放上。定位完在下一版收掉或保留为可开关的诊断。
static bool tmOn() { return qEnvironmentVariableIsSet("BAOZI_TIMING"); }
static QElapsedTimer g_sw;
static void tmMark(const QString &what) {
    if (!tmOn()) return;
    qWarning().noquote() << QStringLiteral("[tm] %1 +%2ms").arg(what).arg(g_sw.elapsed());
}

// ACP 允许客户端在 session/new 时声明 MCP 服务器，由 agent 侧以 stdio 拉起来。
// ask-gateway 就是个标准 stdio MCP server，这里把它挂上去，模型就多一个原生
// 决策工具，不必再用 bash 拼 heredoc。
//
// 查找顺序：BAOZI_ASKD → 工程内相对路径 → PATH。
// 设 BAOZI_NO_ASK_MCP=1 可显式关掉（排查问题时用）。
static QJsonArray askGatewayServers() {
    if (qEnvironmentVariableIsSet("BAOZI_NO_ASK_MCP")) return QJsonArray{};

    QString askd = qEnvironmentVariable("BAOZI_ASKD");
    if (askd.isEmpty()) {
        const QString inTree = QDir::homePath() +
            QStringLiteral("/Documents/Voice stack/work/vs300/tools/ask-gateway/askd");
        if (QFile::exists(inTree)) askd = inTree;
    }
    if (askd.isEmpty()) askd = QStandardPaths::findExecutable(QStringLiteral("askd"));
    if (askd.isEmpty() || !QFile::exists(askd)) return QJsonArray{};

    return QJsonArray{QJsonObject{
        {"name", QStringLiteral("ask-gateway")},
        {"command", askd},
        {"args", QJsonArray{QStringLiteral("--mcp")}},
        {"env", QJsonArray{}},
    }};
}

// Ask 是否在线。只看 socket 文件在不在不够——守护进程崩掉之后，
// 那个文件往往还留在 /run 里，连一次才知道真假。
static bool askdAlive(int ms) {
    const QString sock = askdSockPath();
    if (!QFile::exists(sock)) return false;
    QLocalSocket s;
    s.connectToServer(sock);
    const bool ok = s.waitForConnected(ms);
    s.abort();
    return ok;
}

AcpClient::AcpClient(QObject *parent) : QObject(parent) {
    QObject::connect(&m_proc, &QProcess::readyReadStandardOutput, this, &AcpClient::onRead);
    QObject::connect(&m_proc, &QProcess::readyReadStandardError, this, &AcpClient::onErr);
    QObject::connect(&m_proc, &QProcess::finished, this, &AcpClient::onProcFinished);
}

void AcpClient::start(const QString &cwd, const QString &resumeSid) {
    if (tmOn() && !g_sw.isValid()) g_sw.start();   // 启动那一次没有 restartWith 打底
    tmMark("start()");
    m_restarting = false;
    m_cwd = cwd;
    m_resume = resumeSid;
    m_proc.setWorkingDirectory(cwd);
    // 决策通道在会话启动时定下来，整场不变。
    // Ask 在线才走代理（它的排队、时效、台账才有意义）；Ask 不在就走直连，
    // 由 Baozi 自己的权限卡应答——这是协议义务，不能悬空。
    // 运行期不热切换：那要把"我超时了"跨进程回传再塞回 JSON-RPC 流，
    // 竞态点多，收益只是省一次重开。
    QString agent = qEnvironmentVariable("BAOZI_DOUBAO");
    bool viaAsk = false;
    if (agent.isEmpty()) {
        if (!qEnvironmentVariableIsSet("BAOZI_FORCE_LOCAL") && askdAlive(220)) {
            QString proxy = qEnvironmentVariable("BAOZI_ACP_PROXY");
            if (proxy.isEmpty()) {
                // 优先用装到 PATH 的 Rust 代理（DEB 安装到 /usr/bin/acp-ask-proxy）
                proxy = QStandardPaths::findExecutable(QStringLiteral("acp-ask-proxy"));
            }
            if (proxy.isEmpty()) {
                // 用户级安装（sudo 被 no_new_privs 挡住时的唯一选择）通常不在桌面环境的 PATH 里，
                // 所以这里得自己找一遍，否则「代理明明装了却退回豆包弹窗」。
                const QString p = QDir::homePath() + QStringLiteral("/.local/bin/acp-ask-proxy");
                if (QFile::exists(p)) proxy = p;
            }
            if (proxy.isEmpty()) {
                // 老版本留下的名字，还得认
                const QString p = QDir::homePath() + QStringLiteral("/.local/bin/doubao-acp");
                if (QFile::exists(p)) proxy = p;
            }
            if (!proxy.isEmpty()) {
                agent = proxy;
                viaAsk = true;
            }
        }
        if (agent.isEmpty()) {
            agent = agentBin();
            if (agent.isEmpty()) agent = QStringLiteral("doubao");
        }
    }
    m_viaAsk = viaAsk;
    emit transportChanged(viaAsk ? QStringLiteral("ask") : QStringLiteral("local"));
    m_proc.start(agent, {"acp", "serve", "-C", cwd});
    tmMark("proc.start() 发出");
    if (!m_proc.waitForStarted(5000)) {
        emit note(QStringLiteral("无法启动 doubao acp serve（%1）").arg(agent));
        return;
    }
    QJsonObject init{
        {"protocolVersion", 1},
        {"clientCapabilities", QJsonObject{}},
        {"clientInfo", QJsonObject{{"name", "baozi"}, {"version", "0.1"}}},
    };
    tmMark("waitForStarted 返回");
    const qint64 id = m_next++;
    m_pending[id] = "initialize";
    send(QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"method", "initialize"}, {"params", init}});
}

void AcpClient::shutdown() {
    if (m_proc.state() == QProcess::NotRunning) return;
    m_restarting = true;            // 主动收摊，别让 onProcFinished 当成崩溃去重连
    m_proc.closeWriteChannel();     // 关掉 stdin：ACP agent 的常规退出信号
    if (!m_proc.waitForFinished(800)) {
        m_proc.terminate();
        if (!m_proc.waitForFinished(800)) m_proc.kill();
    }
}

void AcpClient::restartWith(const QString &sid, const QString &cwd) {
    if (tmOn()) g_sw.start();
    // cwd 必须跟着会话走：ACP 在 session/new 时就把它绑死了，接回时传错目录，
    // 服务端会按新目录解析上下文，等于把会话塞进别人的工作区。
    if (!cwd.isEmpty()) m_cwd = cwd;
    if (m_proc.state() != QProcess::NotRunning) {
        m_restarting = true;   // 先立旗：这次退出是我们主动杀的，不算会话中断
        m_proc.kill();
        tmMark("kill 发出");
        m_proc.waitForFinished(3000);
        tmMark("旧进程已回收");
    }
    m_buf.clear();
    m_pending.clear();
    m_cbs.clear();   // 旁路请求跨重启没意义，直接作废（调用方拿不到结果也不会卡状态）
    m_sid.clear();
    m_busy = false;
    m_promptId = -1;
    m_initialized = false;
    m_resume = sid;
    start(m_cwd, sid);
}

bool AcpClient::alive() const {
    return m_proc.state() == QProcess::Running;
}

void AcpClient::send(const QJsonObject &o) {
    if (tmOn()) qWarning().noquote() << QStringLiteral("[acp>] %1 id=%2")
        .arg(o.value("method").toString()).arg(qint64(o.value("id").toDouble(-1)));
    if (m_proc.state() != QProcess::Running) return;
    m_proc.write(QJsonDocument(o).toJson(QJsonDocument::Compact) + "\n");
}

// session/list 是可选能力（server 的 agentCapabilities.sessionCapabilities.list 才有）。
// 它不参与会话状态机：失败就当没这条能力，连日志都不必打扰用户。
void AcpClient::listSessions(QObject *ctx, std::function<void(bool, const QJsonObject &)> cb) {
    if (!ctx) return;
    if (m_proc.state() != QProcess::Running) { cb(false, QJsonObject{}); return; }
    const qint64 id = m_next++;
    m_cbs[id] = cb;
    QJsonObject o{{"jsonrpc", QStringLiteral("2.0")}, {"id", id},
                  {"method", QStringLiteral("session/list")}, {"params", QJsonObject{}}};
    send(o);
    // 服务端没响应时不能留一个永不释放的回调：15 秒后按失败收尾。
    QTimer::singleShot(15000, ctx, [this, id] {
        auto it = m_cbs.find(id);
        if (it == m_cbs.end()) return;
        auto f = *it;
        m_cbs.erase(it);
        f(false, QJsonObject{});
    });
}

void AcpClient::onRead() {
    m_buf += m_proc.readAllStandardOutput();
    while (true) {
        const int idx = m_buf.indexOf('\n');
        if (idx < 0) break;
        QByteArray line = m_buf.left(idx).trimmed();
        m_buf.remove(0, idx + 1);
        if (line.isEmpty()) continue;
        QJsonParseError err{};
        const QJsonDocument d = QJsonDocument::fromJson(line, &err);
        if (err.error != QJsonParseError::NoError) continue;
        handle(d.object());
    }
}

void AcpClient::onErr() {
    const QByteArray e = m_proc.readAllStandardError();
    if (!e.isEmpty()) qInfo().noquote() << "[acp stderr]" << e.trimmed().left(400);
}

void AcpClient::onProcFinished(int code, int) {
    const bool wasBusy = m_busy;
    m_busy = false;
    m_promptId = -1;
    // 进程没了，挂在上面的旁路请求一律按失败收尾，别让回调等到 15 秒超时。
    if (!m_cbs.isEmpty()) {
        const auto cbs = m_cbs;
        m_cbs.clear();
        for (const auto &f : cbs) f(false, QJsonObject{});
    }
    if (m_restarting) { m_restarting = false; return; }   // 主动换会话时的退出，不打扰用户

    emit note(QStringLiteral("ACP 进程退出（code %1），会话中断").arg(code));
    if (wasBusy) emit turnDone(QStringLiteral("error"));

    // 会话上下文在服务端，进程死了不代表会话没了：拿 sessionId 走一次
    // session/load 就能接回来。不接的话用户只能新建会话——前面几百轮白跑。
    // 只试一次，且只在已有 sid 时试，否则会和真正的新会话互相打架。
    if (m_sid.isEmpty()) return;
    if (m_reconnectTried) {
        emit note(QStringLiteral("接回失败：ACP 反复退出。请新建会话，或检查 doubao 登录态"));
        return;
    }
    m_reconnectTried = true;
    emit note(QStringLiteral("正在接回会话…"));
    const QString sid = m_sid, cwd = m_cwd;
    QTimer::singleShot(800, this, [this, sid, cwd] {
        m_resume = sid;
        restartWith(sid, cwd);
    });
}

void AcpClient::handle(const QJsonObject &m) {
    // 服务端 -> 客户端的通知
    const QString method = m.value("method").toString();
    if (method == "session/update") {
        handleUpdate(m.value("params").toObject().value("update").toObject());
        return;
    }
    if (method == "session/request_permission") {
        emit permission(m.value("id").toInteger(-1), m.value("params").toObject());
        return;
    }

    // 响应
    const qint64 id = m.value("id").toInteger(-1);
    if (tmOn()) qWarning().noquote() << QStringLiteral("[acp<] id=%1 %2").arg(id)
        .arg(m.contains("error")
                 ? QStringLiteral("error: ") + m.value("error").toObject().value("message").toString()
                 : QStringLiteral("ok"));
    // 旁路请求（session/list）先认领，别让它落进会话状态机里报错。
    if (auto it = m_cbs.find(id); it != m_cbs.end()) {
        auto f = *it;
        m_cbs.erase(it);
        f(!m.contains("error"), m.value("result").toObject());
        return;
    }
    const QString sent = m_pending.take(id);
    if (sent.isEmpty()) return;

    if (m.contains("error")) {
        const QJsonObject e = m.value("error").toObject();
        const int code = e.value("code").toInt();
        // 服务端已经没有这条会话（-32002 Resource not found）：以前这里只弹一句提示就返回，
        // m_sid 仍是空的，之后每次发送都落到"会话还没就绪"，这条会话等于永久废掉。
        // 现在直接新开一条顶上，原记录还留在侧栏，不至于连历史都看不见。
        if (sent == "session/load") {
            // 任何 load 失败都不能只弹一句话就完：m_sid 空着，界面会永远停在「连接中」，
            // 之后每句话都被挡回输入框。统一兜底——新开一条顶上，旧记录留在侧栏。
            // 实测最常见的一种是 cwd 不匹配：session/load 回「The session belongs to a
            // different working directory」，说明接回时目录传错了，这时更要重建。
            const QString why = e.value("message").toString();
            emit note(code == -32002
                ? QStringLiteral("这条会话在服务端已经没有了，已新开一条继续（原来的记录还在侧栏）")
                : QStringLiteral("这条会话接不回来（%1），已新开一条继续（原来的记录还在侧栏）").arg(why));
            m_resume.clear();
            m_recoverTried = true;
            sendSessionNew();
            return;
        }
        emit note(QStringLiteral("%1 失败：%2（%3）")
                      .arg(sent, e.value("message").toString())
                      .arg(code));
        if (sent == "session/prompt") {
            m_busy = false;
            m_promptId = -1;
            emit turnDone(QStringLiteral("error"));
        }
        return;
    }
    const QJsonObject r = m.value("result").toObject();

    if (sent == "initialize") {
        tmMark("initialize 回来");
        m_initialized = true;
        if (!m_resume.isEmpty()) {
            const qint64 nid = m_next++;
            m_pending[nid] = "session/load";
            send(QJsonObject{{"jsonrpc", "2.0"}, {"id", nid}, {"method", "session/load"},
                             {"params", QJsonObject{{"sessionId", m_resume},
                                                    {"cwd", m_cwd},
                                                    {"mcpServers", askGatewayServers()}}}});
            // 回放没有响应时不能干等：界面上会永远停在「连接中」，用户只会以为卡死。
            // 12 秒没回来就当作这条会话在服务端接不上，按「服务端已经没有」同样处理——
            // 新开一条顶上，本地记录仍留在侧栏。晚到的响应会被 m_pending.take() 丢掉。
            QTimer::singleShot(12000, this, [this, nid] {
                if (!m_pending.contains(nid)) return;      // 已经回来了，正常路径
                m_pending.remove(nid);
                emit note(QStringLiteral("这条会话在服务端 12 秒没有响应，已重起进程、新开一条继续（原来的记录还在侧栏）"));
                // 只补发 session/new 不够：实测这条会话把服务端的 agent 进程占住了，
                // 同一个进程里 session/new 也一样没回应。所以必须换一个干净的进程。
                m_recoverTried = true;
                restartWith(QString(), m_cwd);
            });
            return;
        }
        sendSessionNew();
    } else if (sent == "session/load") {
        tmMark("session/load 回来（ready）");
        m_sid = r.value("sessionId").toString(m_resume);
        m_reconnectTried = false;
        const QJsonObject modes = r.value("modes").toObject();
        m_mode = modes.value("currentModeId").toString();
        m_modesAvail = modes.value("availableModes").toArray();
        m_cfg = r.value("configOptions").toArray();
        emit ready(m_sid, m_cwd);
        emit modeChanged(m_mode, m_modesAvail);
        emit configChanged(m_cfg);
    } else if (sent == "session/new") {
        m_sid = r.value("sessionId").toString();
        const QJsonObject modes = r.value("modes").toObject();
        m_mode = modes.value("currentModeId").toString();
        m_modesAvail = modes.value("availableModes").toArray();
        m_cfg = r.value("configOptions").toArray();
        emit ready(m_sid, m_cwd);
        emit modeChanged(m_mode, m_modesAvail);
        emit configChanged(m_cfg);
        m_recoverTried = false;
        // 刚才因为"会话没就绪"被挡下来的那句话，现在有会话了，替用户发出去，
        // 不用他再敲一遍（这是提示"留在输入框"之外的第二道兜底）。
        if (!m_pendingPrompt.isEmpty() && !m_sid.isEmpty()) {
            const QString t = m_pendingPrompt;
            m_pendingPrompt.clear();
            prompt(t);
        }
    } else if (sent == "session/set_config_option") {
        // 服务端每次都回全量 configOptions（换模型会改变 effort 的可用档位），直接覆盖
        m_cfg = r.value("configOptions").toArray();
        emit configChanged(m_cfg);
    } else if (sent == "session/set_mode") {
        emit modeChanged(m_mode, m_modesAvail);
    } else if (sent == "session/prompt") {
        m_busy = false;
        m_promptId = -1;
        emit turnDone(r.value("stopReason").toString(QStringLiteral("end_turn")));
    }
}

void AcpClient::handleUpdate(const QJsonObject &u) {
    const QString kind = u.value("sessionUpdate").toString();
    if (kind == "agent_message_chunk" || kind == "agent_thought_chunk") {
        const QJsonObject c = u.value("content").toObject();
        const QString ct = c.value("type").toString();
        if (ct == "text" || ct.isEmpty()) {
            const QString t = c.value("text").toString();
            if (kind == "agent_message_chunk") emit chunk(t);
            else emit thought(t);
            return;
        }
        // 除 text 以外的内容块以前是静默丢掉的。豆包 CLI 2.40.2 的正文只发 text
        // （图都在工具结果的 [Image](url) 里），但客户端不该假定它永远如此：
        // image 转成 data: URL 的图片行，交给已有的 Markdown 图片渲染；
        // resource_link 至少把 URL 露出来，不让内容凭空消失。
        if (kind != "agent_message_chunk") return;
        if (ct == "image") {
            const QString mt = c.value("mimeType").toString(QStringLiteral("image/png"));
            QString b64 = c.value("data").toString();
            const QString uri = c.value("uri").toString();
            if (b64.isEmpty() && uri.startsWith(QStringLiteral("data:image/"))) {
                const int comma = uri.indexOf(',');
                if (comma > 0) b64 = uri.mid(comma + 1);
            }
            if (b64.isEmpty()) return;
            if (b64.size() > 6 * 1024 * 1024) {
                emit note(QStringLiteral("有一张图超过 4 MB，已跳过不显示"));
                return;
            }
            emit chunk(QStringLiteral("\n\n[Image](data:%1;base64,%2)\n\n").arg(mt, b64));
            return;
        }
        if (ct == "resource_link") {
            const QString uri = c.value("uri").toString();
            if (uri.isEmpty()) return;
            const QString nm = c.value("name").toString(uri);
            emit chunk(QStringLiteral("\n\n[%1](%2)\n\n").arg(nm, uri));
            return;
        }
        return;
    }
    if (kind == "tool_call") { emit toolCall(u); return; }
    if (kind == "tool_call_update") { emit toolUpdate(u); return; }
}

void AcpClient::prompt(const QString &text) {
    if (m_sid.isEmpty()) {
        // 会话没建起来就发送：以前只是把话退回输入框，用户点一次弹一次，等于死循环。
        // 这里改成先补建一条会话，话先存着，session/new 回来立刻发出去。
        if (!m_recoverTried && m_proc.state() == QProcess::Running) {
            m_recoverTried = true;
            m_pendingPrompt = text;
            emit note(QStringLiteral("会话还没建起来，正在新开一条，这句话随后自动发出"));
            sendSessionNew();
            return;
        }
        emit note(QStringLiteral("会话还没就绪，这条先留在输入框"));
        emit promptFailed(text);
        return;
    }
    if (m_busy) { emit note(QStringLiteral("上一轮仍在执行")); emit promptFailed(text); return; }
    if (m_proc.state() != QProcess::Running) {
        emit note(QStringLiteral("ACP 进程不在，这条没发出去（已放回队列，等接回后重发）"));
        emit promptFailed(text);
        return;
    }
    m_busy = true;
    const qint64 id = m_next++;
    m_pending[id] = "session/prompt";
    m_promptId = id;
    send(QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"method", "session/prompt"},
                     {"params", QJsonObject{{"sessionId", m_sid},
                                            {"prompt", QJsonArray{QJsonObject{{"type", "text"}, {"text", text}}}}}}});
}

void AcpClient::sendSessionNew() {
    if (m_proc.state() != QProcess::Running) { m_pendingPrompt.clear(); return; }
    // 握手还没回来就发 session/new，服务端会回 -32600（"必须先 initialize"）。
    // 这时什么都不做，等 initialize 回来自然会把这条会话建起来，待发的那句话也跟着走。
    if (!m_initialized) return;
    for (auto it = m_pending.constBegin(); it != m_pending.constEnd(); ++it) {
        if (it.value() == QLatin1String("session/new")) return;   // 已经在建了，等它回来
    }
    const qint64 nid = m_next++;
    m_pending[nid] = "session/new";
    send(QJsonObject{{"jsonrpc", "2.0"}, {"id", nid}, {"method", "session/new"},
                     {"params", QJsonObject{{"cwd", m_cwd}, {"mcpServers", askGatewayServers()}}}});
}

void AcpClient::cancelTurn() {
    if (m_sid.isEmpty() || !m_busy) return;
    send(QJsonObject{{"jsonrpc", "2.0"}, {"method", "session/cancel"},
                     {"params", QJsonObject{{"sessionId", m_sid}}}});
}

void AcpClient::setMode(const QString &modeId) {
    if (m_sid.isEmpty() || modeId.isEmpty()) return;
    m_mode = modeId;
    const qint64 id = m_next++;
    m_pending[id] = "session/set_mode";
    send(QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"method", "session/set_mode"},
                     {"params", QJsonObject{{"sessionId", m_sid}, {"modeId", modeId}}}});
}

void AcpClient::setConfig(const QString &configId, const QString &value) {
    if (m_sid.isEmpty() || configId.isEmpty() || value.isEmpty()) return;
    const qint64 id = m_next++;
    m_pending[id] = "session/set_config_option";
    send(QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"method", "session/set_config_option"},
                     {"params", QJsonObject{{"sessionId", m_sid},
                                            {"configId", configId},
                                            {"value", value}}}});
}

void AcpClient::answerPermission(qint64 id, const QString &optionId) {
    if (optionId.isEmpty()) { answerCancel(id); return; }
    send(QJsonObject{{"jsonrpc", "2.0"}, {"id", id},
                     {"result", QJsonObject{{"outcome", QJsonObject{{"outcome", "selected"},
                                                                   {"optionId", optionId}}}}}});
}

void AcpClient::answerCancel(qint64 id) {
    send(QJsonObject{{"jsonrpc", "2.0"}, {"id", id},
                     {"result", QJsonObject{{"outcome", QJsonObject{{"outcome", "cancelled"}}}}}});
}
