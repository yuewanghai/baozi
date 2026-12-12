#include "chatwin_bridge.h"
#include "chatwin_acp.h"
#include "chatwin_registry.h"
#include "chatwin_permit.h"
#include "config.h"
#include "chatwin_preview.h"
#include "chatwin_agent.h"

#include <QDateTime>
#include <QTime>
#include <QFileDialog>
#include <QVector>
#include <QSet>
#include <QSaveFile>
#include <algorithm>
#include <QTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QLineEdit>
#include <QClipboard>
#include <QFileDialog>
#include <QFileInfo>
#include <QDir>
#include <QGuiApplication>
#include <QApplication>
#include <QScreen>
#include <QRegularExpression>
#include <unistd.h>
#include <QStandardPaths>

static const QStringList kReadOnly = {
    "ls", "cat", "head", "tail", "pwd", "wc", "stat", "file", "du", "df", "tree",
    "rg", "grep", "find", "which", "whoami", "date", "uname", "git status",
    "git log", "git diff", "git show", "git branch",
};

// 只读判定必须排除管道、重定向、命令串联，否则 "ls; rm -rf /" 会被误放行。
static bool looksReadOnly(const QString &cmd) {
    const QString t = cmd.trimmed();
    if (t.contains('|') || t.contains('>') || t.contains('<') || t.contains("&&")
        || t.contains(";") || t.contains("$(") || t.contains('`'))
        return false;
    for (const QString &k : kReadOnly)
        if (t == k || t.startsWith(k + " ")) return true;
    return false;
}

static bool transcriptWorthy(const QString &t);

// 这条命令是不是要提权（sudo/su/doas/pkexec），而当前进程提不了权。
// 实测：ACP 子进程跑在 NoNewPrivs=1 的沙箱里，pkexec 的 setuid 位直接被内核忽略，
// sudo 也一样被拒。也就是说这类命令"点了允许也一定失败"——卡片必须先把这件事说出来，
// 不能让人先授权、再看到一句"没有权限"。
static bool elevationBlocked(const QString &cmd, qint64 childPid = 0) {
    if (cmd.isEmpty()) return false;
    // 只看每段命令的开头，不做全文匹配：`grep sudo /etc/passwd` 里的 sudo 是参数，
    // 不是提权，按全文匹配会把它误判成"要 root"。
    bool wants = false;
    for (const QString &seg : cmd.split(QRegularExpression(QStringLiteral("[;&|\\n()]")))) {
        const QStringList w = seg.trimmed().split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
        if (w.isEmpty()) continue;
        const QString head = w.first();
        if (head == QLatin1String("sudo") || head == QLatin1String("pkexec")
            || head == QLatin1String("doas") || head == QLatin1String("su")) { wants = true; break; }
    }
    if (!wants) return false;
    if (::geteuid() == 0) return false;          // 本来就是 root，无需提权
    // 关键是谁在执行：命令跑在 ACP 子进程里，NoNewPrivs 得读它的。
    const QStringList cand = childPid > 0
        ? QStringList{QStringLiteral("/proc/%1/status").arg(childPid), QStringLiteral("/proc/self/status")}
        : QStringList{QStringLiteral("/proc/self/status")};
    for (const QString &p : cand) {
        QFile f(p);
        if (!f.open(QIODevice::ReadOnly)) continue;
        const QByteArray st = f.readAll();
        if (st.contains("NoNewPrivs:\t1") || st.contains("NoNewPrivs:\t 1")) return true;
        return false;   // 读到第一个有效结果就定论
    }
    return false;
}

static QString riskLevel(const QString &cmd, const QString &title = QString()) {
    // 有些工具（如内置删除）根本不带命令原文，只能靠工具标题判风险；
    // 标题里有删除/格式化/覆盖这类词，一律按 L3，不给“默认放行”的机会。
    static const QRegularExpression titleL3(
        QStringLiteral("删除|移除|格式化|覆盖|清空|重置|强制|force|delete|remove|wipe|truncate"));
    if (!title.isEmpty() && titleL3.match(title).hasMatch()) return QStringLiteral("L3");
    static const QRegularExpression l3(
        QStringLiteral("rm\\s+-[a-zA-Z]*[rf]|mkfs|dd\\s+if=|>\\s*/dev/(sd|nvme|hd)|chmod\\s+777"
                       "|git\\s+push\\s+--force|shutdown|reboot|trash"));
    if (l3.match(cmd).hasMatch()) return QStringLiteral("L3");
    static const QRegularExpression l2(
        QStringLiteral("rm |mv |cp |mkdir|touch|git\\s+(commit|push|reset|checkout)"
                       "|npm\\s+(install|publish)|pip\\s+install|apt|systemctl|kill "));
    if (l2.match(cmd).hasMatch()) return QStringLiteral("L2");
    return QStringLiteral("L1");
}

ChatBridge::ChatBridge(AcpClient *acp, SessionRegistry *reg, QObject *parent)
    : QObject(parent), m_acp(acp), m_reg(reg) {
    m_modelLast = cfgGet(QStringLiteral("chatwin_model_last")).toString();
    // 上限可被环境变量或界面配置覆盖，方便内存紧的机器降到 2
    bool ok = false;
    int want = qEnvironmentVariableIntValue("CHATWIN_POOL", &ok);
    if (!ok) want = cfgGet(QStringLiteral("chatwin_pool_max")).toInt();
    if (want >= 2 && want <= 12) m_poolMax = want;
    // 打断是个请求，不是命令：agent 卡在工具里时可能几分钟不回 cancelled。
    // 没有兜底的话页面会一直停在“打断中”，输入框看着能用、发什么都排队。
    m_cancelWatch = new QTimer(this);
    m_cancelWatch->setSingleShot(true);
    m_cancelWatch->setInterval(6000);
    connect(m_cancelWatch, &QTimer::timeout, this, [this] {
        if (!m_cancelling) return;
        m_cancelling = false;
        if (!m_pendingSwitch.isEmpty() || m_pendingNewSession) {
            m_pendingSwitch.clear(); m_pendingSwitchCwd.clear(); m_pendingNewSession = false;
            note(QStringLiteral("已请求打断，但 6 秒内没有回应，暂不切换。等它停下来再点一次"));
        }
        note(QStringLiteral("这一轮 6 秒没有响应。可以继续等，或者开一个新会话把活干完"
                            "（这个会话的历史不会丢）"));
        push(QJsonObject{{"t", "state"}, {"state", m_acp->busy() ? "running" : "idle"}});
    });
    loadModelMeta();   // 异步：拿到每个模型的档位与默认标记，不再卡主线程
    // 会话快照必须赶在首句之前拍，但又不能阻塞 ready（实测一次 868ms，
    // 慢机器上就是一秒白屏）。放到构造期异步做，ready 时多半已经好了。
    m_reg->cliIdsAsync(50, this, [this](const QStringList &ids) {
        m_snapshot = ids;
        m_snapshotReady = true;
    });
    // 绑定泵：单飞，空闲才跑。绑定只是补一条 cli 数字 id（重命名/删除服务端记录才用得到），
    // 不该占着用户正在打字的那条路径。
    m_bindPump = new QTimer(this);
    m_bindPump->setSingleShot(true);
    connect(m_bindPump, &QTimer::timeout, this, &ChatBridge::pumpBind);

    // session/list 旁路：60 秒一次，只补标题与 cwd。实测一次 1.0~1.5 秒，必须异步。
    m_srvTimer = new QTimer(this);
    m_srvTimer->setInterval(60000);
    connect(m_srvTimer, &QTimer::timeout, this, &ChatBridge::syncServerMeta);
    m_srvTimer->start();
    QTimer::singleShot(8000, this, &ChatBridge::syncServerMeta);   // 起来先校准一次
    QTimer::singleShot(6000, this, &ChatBridge::pruneGhostsSoon);

    attachClient(m_acp);
}

void ChatBridge::attachClient(AcpClient *c) {
    connect(c, &AcpClient::transportChanged, this, [this, c](const QString &t) {
        if (c != m_acp) return;   // 停放中的实例不推 UI
        m_transport = t;
        push(QJsonObject{{"t", "transport"}, {"value", t}});
    });
    connect(c, &AcpClient::ready, this, [this, c](const QString &sid, const QString &cwd) {
        if (c != m_acp) {
            // 后台实例重连完成：只更新它的状态，不动当前这屏
            if (!sid.isEmpty()) {
                m_reg->touch(sid, QString());
                m_reg->setCwd(sid, cwd);
                m_bg[sid].waiting = false;
                m_bg[sid].running = c->busy();
                pushBgState(sid);
            }
            return;
        }
        m_cwd = cwd;
        m_current = sid;
        m_logPath = transcriptPathFor(sid);
        // 切到已有会话：首句不再参与绑定判断（绑定只针对新会话）
        m_firstText.clear();
        // 服务端回来的 cwd 才是这条会话的真实工作区，顺手把旧记录纠正。
        // 只有登记簿里已经有这条时才写：空会话（还没发过话）不该先占一行"（未命名）"，
        // 它的登记推迟到第一句话发出去。
        if (!sid.isEmpty()) {
            m_reg->setCwd(sid, cwd);
            if (!m_reg->findUuid(sid).uuid.isEmpty()) m_reg->touch(sid, QString());
        }
        const RegEntry e = m_reg->findUuid(sid);
        push(QJsonObject{{"t", "ready"}, {"sid", sid}, {"cwd", cwd},
                         {"cli", e.cli}, {"title", e.title}, {"mode", m_acp->mode()}});
        emitSessions();
        pushDir();
        m_pendingPreload.clear();   // 服务端回放到了，晚到的本地预填就别再覆盖它
        m_bg[sid].unread = false;
        m_bg[sid].running = false;
        replayPendingPerms(sid);
        // 崩溃接回之后，队列里压着的那几条要接着发；否则用户看着“已恢复”
        // 却什么东西都没动。
        if (!m_queue.isEmpty()) {
            note(QStringLiteral("会话已接回，先把队列里剩下的 %1 条发出去").arg(m_queue.size()));
            flushQueue();
        }
    });
    connect(c, &AcpClient::modeChanged, this, [this, c](const QString &cur, const QJsonArray &av) {
        if (c != m_acp) return;   // 停放中的实例不推 UI
        push(QJsonObject{{"t", "mode"}, {"current", cur}, {"available", av}});
    });
    connect(c, &AcpClient::configChanged, this, [this, c](const QJsonArray &opts) {
        if (c != m_acp) return;   // 停放中的实例不推 UI
        m_lastCfg = opts;
        push(cfgEvent(opts));
    });
    connect(c, &AcpClient::chunk, this, [this, c](const QString &s) {
        if (c != m_acp) {
            appendTranscript(c->sessionId(), QJsonObject{{"t", "chunk"}, {"text", s}});
            return;
        }
        push(QJsonObject{{"t", "chunk"}, {"text", s}});
    });
    connect(c, &AcpClient::thought, this, [this, c](const QString &s) {
        if (c != m_acp) {
            appendTranscript(c->sessionId(), QJsonObject{{"t", "thought"}, {"text", s}});
            return;
        }
        push(QJsonObject{{"t", "thought"}, {"text", s}});
    });
    connect(c, &AcpClient::toolCall, this, [this, c](const QJsonObject &o) {
        const QJsonObject raw = o.value("rawInput").toObject();
        const QJsonObject ev = QJsonObject{{"t", "tool"},
                         {"id", o.value("toolCallId").toString()},
                         {"title", o.value("title").toString(QStringLiteral("工具"))},
                         {"kind", o.value("kind").toString()},
                         {"cmd", raw.value("command").toString(raw.value("path").toString())},
                         {"status", o.value("status").toString()},
                         {"ts", double(QDateTime::currentMSecsSinceEpoch())}};
        if (c != m_acp) appendTranscript(c->sessionId(), ev);
        else push(ev);
    });
    connect(c, &AcpClient::toolUpdate, this, [this, c](const QJsonObject &o) {
        QString out;
        for (const QJsonValue &v : o.value("content").toArray()) {
            const QJsonObject cc = v.toObject().value("content").toObject();
            if (cc.value("type").toString() == "text") out += cc.value("text").toString();
        }
        const QString tid = o.value("toolCallId").toString();
        const QString st = o.value("status").toString();
        const QJsonObject ev2 = QJsonObject{{"t", "toolupd"},
                         {"id", tid},
                         {"status", st},
                         {"out", out.left(2000)},
                         {"ts", double(QDateTime::currentMSecsSinceEpoch())}};
        if (c != m_acp) appendTranscript(c->sessionId(), ev2);
        else push(ev2);
        // 这个表只为“权限请求晚到、命令原文还没来时”兜底；调用结束了就没用了。
        // 不删的话一场长会话能攒几百条命令字符串。
        if (st == QLatin1String("completed") || st == QLatin1String("failed"))
            m_cmdById.remove(tid);
    });
    connect(c, &AcpClient::permission, this, [this, c](qint64 id, const QJsonObject &p) {
        const bool bg = (c != m_acp);
        const QJsonObject tc = p.value("toolCall").toObject();
        const QJsonObject raw = tc.value("rawInput").toObject();
        QString cmd = raw.value("command").toString(raw.value("path").toString());
        if (cmd.isEmpty() && !raw.isEmpty())
            cmd = QString::fromUtf8(QJsonDocument(raw).toJson(QJsonDocument::Compact)).left(400);
        const QString kind = tc.value("kind").toString();
        const QString tid = tc.value("toolCallId").toString();
        if (!cmd.isEmpty()) {
            if (!tid.isEmpty()) m_cmdById[tid] = cmd;
            if (!bg) push(QJsonObject{{"t", "cmd"}, {"id", tid}, {"cmd", cmd}});
        }

        // 从服务端给的 options 里按 kind 取 optionId。四档的实际字符串由服务端定，
        // 这里不硬编码，全部按 kind 匹配；取不到时退回同类里最接近的一档。
        auto pick = [&p](const QStringList &kinds) -> QString {
            const QJsonArray opts = p.value("options").toArray();
            for (const QString &k : kinds)
                for (const QJsonValue &v : opts) {
                    const QJsonObject o = v.toObject();
                    if (o.value("kind").toString() == k) return o.value("optionId").toString();
                }
            return {};
        };
        auto pickOr = [&pick](const QStringList &kinds, const QString &fallback) {
            const QString v = pick(kinds);
            return v.isEmpty() ? fallback : v;
        };

        // 决策通道自动放行：ask-gateway 的 MCP 工具本身就是“来问用户”的载体，
        // 再在前面套一层权限卡，等于让用户为“能不能来问我”又点一次，纯噪音。
        // 判据用 toolCallId 的 __ask 后缀或 title 里的 server 名，两者任一中即直通。
        const QString toolTitle = tc.value("title").toString();
        if (kind == "other"
            && (tid.contains(QStringLiteral("__ask"))
                || toolTitle.contains(QStringLiteral("ask-gateway")))) {
            c->answerPermission(id, pickOr({"allow_once", "allow_always"}, QStringLiteral("allow_once")));
            return;
        }

        // 本地记忆：同一操作问过一次就不再问。只对能定位到具体内容的请求生效——
        // 拿不到命令/路径时不记忆，否则会把不相干的操作一起吞掉。
        const QString pk = cmd.isEmpty() ? QString() : cwperm::key(kind, cmd);
        if (!pk.isEmpty()) {
            const QString memo = cwperm::lookup(pk);
            if (memo == QLatin1String("allow")) {
                cwperm::remember(pk, QStringLiteral("allow"));   // 命中也要计次，台账才看得出这条规则在用
                c->answerPermission(id, pickOr({"allow_once", "allow_always"}, QStringLiteral("allow_once")));
                if (!bg) push(QJsonObject{{"t", "note"},
                                 {"text", QString::fromUtf8("按本地记忆放行：%1").arg(cmd.left(80))}});
                return;
            }
            if (memo == QLatin1String("reject")) {
                cwperm::remember(pk, QStringLiteral("reject"));
                c->answerPermission(id, pickOr({"reject_once", "reject_always"}, QStringLiteral("reject_once")));
                if (!bg) push(QJsonObject{{"t", "note"},
                                 {"text", QString::fromUtf8("按本地记忆拒绝：%1").arg(cmd.left(80))}});
                return;
            }
        }

        // 只读自动放行：不打扰用户，但留一条系统提示，免得“为什么没弹窗”变成疑问。
        if (kind == "read" || looksReadOnly(cmd)) {
            c->answerPermission(id, pickOr({"allow_once", "allow_always"}, QStringLiteral("allow_once")));
            return;
        }
        if (m_autoAllow) {
            c->answerPermission(id, pickOr({"allow_once", "allow_always"}, QStringLiteral("allow_once")));
            return;
        }
        // 只在真正要弹卡时才留底：早退的路径已经应答完毕，留着只会让表越长越脏。
        // _permKey 随原请求一起存，供「以后都这样」落库时取用。
        QJsonObject rec = p;
        rec[QStringLiteral("_permKey")] = pk;
        m_permById[QString::number(id)] = rec;

        const QString lvl = riskLevel(cmd, tc.value("title").toString());
        const bool elevNo = elevationBlocked(cmd, c->childPid());
        m_permLevel[QString::number(id)] = lvl;
        if (bg) {
            // 后台会话要确认：卡片先压着，等用户切回这条会话再问
            m_permSid[QString::number(id)] = c->sessionId();
            m_bg[c->sessionId()].waiting = true;
            pushBgState(c->sessionId());
            return;
        }
        push(QJsonObject{{"t", "perm"},
                         {"rid", QString::number(id)},
                         {"title", tc.value("title").toString(QStringLiteral("工具调用"))},
                         {"cmd", cmd},
                         {"level", lvl},
                         {"kind", kind},
                         {"key", pk},
                         {"elevBlocked", elevNo},
                         // 提不了权的命令不给「以后都允许」：记下这条策略，等于把
                         // 一个必然失败的承诺存进表里，之后每遇到同类命令都自动
                         // 放行、然后失败，比当场问一句更糟。
                         {"canAlways", !elevNo && !pick({"allow_always"}).isEmpty()},
                         {"transport", m_transport},
                         {"option", pickOr({"allow_once", "allow_always"}, QStringLiteral("allow_once"))}});
    });
    connect(c, &AcpClient::promptFailed, this, [this, c](const QString &t) {
        if (c != m_acp) {   // 后台实例失败：不往当前会话的队列里塞
            appendTranscript(c->sessionId(), QJsonObject{{"t", "note"}, {"text", QStringLiteral("后台发消息失败：%1").arg(t)}});
            return;
        }
        if (c != m_acp) return;   // 停放中的实例不推 UI
        // 没进管道的消息放回队首：宁可多发一次，也不要让它无声消失。
        if (!m_queue.contains(t) && m_queue.size() < 5) m_queue.prepend(t);
        pushQueue();
        push(QJsonObject{{"t", "state"}, {"state", "idle"}});
    });
    connect(c, &AcpClient::turnDone, this, [this, c](const QString &reason) {
        if (c != m_acp) {
            const QString sid = c->sessionId();
            BgState &b = m_bg[sid];
            b.running = false;
            b.waiting = false;
            b.unread = (!sid.isEmpty() && reason != QLatin1String("cancelled"));
            appendTranscript(sid, QJsonObject{{"t", "done"}, {"reason", reason}});
            if (!sid.isEmpty()) {
                const RegEntry be = m_reg->findUuid(sid);
                if (be.cli.isEmpty())
                    scheduleBind(sid, c->cwd(), m_firstBySid.value(sid));
            }
            if (qEnvironmentVariableIsSet("CHATWIN_TIMING"))
                qWarning().noquote() << QStringLiteral("[bg] done %1 reason=%2").arg(sid.left(8)).arg(reason);
            if (!sid.isEmpty()) m_reg->touch(sid, QString());
            pushBgState(sid);
            return;
        }
        push(QJsonObject{{"t", "done"}, {"reason", reason}});
        if (m_cancelWatch) m_cancelWatch->stop();
        doBind();   // 只是排进延迟队列，不等它
        // 这一轮结束后顺手把服务端标题校准一次（旁路，1~1.5 秒，不挡任何操作）
        QTimer::singleShot(5000, this, &ChatBridge::syncServerMeta);
        // 这一轮是崩的：队列不能清，也不该趁机 flush（prompt 一定发不出去）。
        // 留着，等 ACP 自动接回后的 ready 再发。
        if (reason == QLatin1String("error")) {
            m_cancelling = false;
            m_pendingAfterCancel.clear();
            if (!m_pendingSwitch.isEmpty() || m_pendingNewSession) {
                m_pendingSwitch.clear(); m_pendingSwitchCwd.clear(); m_pendingNewSession = false;
                note(QStringLiteral("这一轮是异常结束的，没有切换；再点一次侧栏即可"));
            }
            if (!m_queue.isEmpty())
                note(QStringLiteral("本轮中断。队列里的 %1 条已保留，接回会话后自动发送").arg(m_queue.size()));
            push(QJsonObject{{"t", "state"}, {"state", "idle"}});
            return;
        }
        // 用户选了“打断并切过去”：这一轮已经停下，现在才动会话
        if (m_cancelling && (!m_pendingSwitch.isEmpty() || m_pendingNewSession)) {
            m_cancelling = false;
            runPendingSwitch();
            return;
        }
        if (m_cancelling && !m_pendingAfterCancel.isEmpty()) {
            const QString text = m_pendingAfterCancel;
            m_pendingAfterCancel.clear();
            m_cancelling = false;
            push(QJsonObject{{"t", "state"}, {"state", "running"}});
            m_dirty = true;
            m_acp->prompt(text);
            return;
        }
        m_cancelling = false;
        flushQueue();
        if (m_queue.isEmpty()) push(QJsonObject{{"t", "state"}, {"state", "idle"}});
    });
    connect(c, &AcpClient::note, this, [this, c](const QString &s) {
        if (c != m_acp) {
            appendTranscript(c->sessionId(), QJsonObject{{"t", "note"}, {"text", s}});
            return;
        }
        push(QJsonObject{{"t", "note"}, {"text", s}});
    });
}

// —— 进程池 ——
// 实测：一个 doubao acp serve 空转 104MB、跑完一轮 115MB；3 个并存约 345MB。
// 所以上限默认 6（约 690MB 封顶），只收“空闲且最久没用”的那条。
void ChatBridge::touchLru(const QString &sid) {
    if (sid.isEmpty()) return;
    m_lru.removeAll(sid);
    m_lru.prepend(sid);
}

AcpClient *ChatBridge::spawnClient() {
    auto *c = new AcpClient(this);
    attachClient(c);
    return c;
}

void ChatBridge::activate(AcpClient *c) {
    if (!c) return;
    m_acp = c;
    m_cancelling = false;
    if (m_cancelWatch) m_cancelWatch->stop();
}

void ChatBridge::parkActive(bool dirty) {
    AcpClient *c = m_acp;
    if (!c || !c->alive()) return;
    const QString sid = c->sessionId();
    // 没发过话的会话重连只要 300ms（session/new 而已），为它常驻一个 100MB 进程不值
    if (!dirty) { c->shutdown(); c->deleteLater(); return; }
    if (sid.isEmpty()) {   // 还没绑定会话：没有接回价值，直接收
        c->shutdown();
        c->deleteLater();
        return;
    }
    if (AcpClient *old = m_pool.value(sid)) {
        if (old != c) { old->shutdown(); old->deleteLater(); }
    }
    m_pool[sid] = c;
    touchLru(sid);
    if (c->busy()) { m_bg[sid].running = true; m_bg[sid].unread = false; }
    if (qEnvironmentVariableIsSet("CHATWIN_TIMING"))
        qWarning().noquote() << QStringLiteral("[bg] park %1 busy=%2 sid=%3")
                                    .arg(sid.left(8)).arg(c->busy()).arg(c->sessionId().left(8));
    trimPool();
}

void ChatBridge::trimPool() {
    int total = m_pool.size() + (m_acp && !m_acp->sessionId().isEmpty() ? 1 : 0);
    while (total > m_poolMax) {
        QString victim;
        for (int i = m_lru.size() - 1; i >= 0; --i) {
            const QString k = m_lru.at(i);
            AcpClient *v = m_pool.value(k);
            if (!v) { m_lru.removeAll(k); continue; }
            if (v->busy()) continue;          // 跑着的绝不回收
            victim = k;
            break;
        }
        if (victim.isEmpty()) break;          // 全在忙：宁可超限也不打断
        AcpClient *v = m_pool.take(victim);
        m_lru.removeAll(victim);
        if (v) { v->shutdown(); v->deleteLater(); }
        total = m_pool.size() + (m_acp && !m_acp->sessionId().isEmpty() ? 1 : 0);
    }
}

TranscriptLoader::TranscriptLoader(QObject *parent, QString path, int limit)
    : QThread(parent), m_path(std::move(path)), m_limit(limit) {}

void TranscriptLoader::run() {
    QFile f(m_path);
    if (!f.open(QIODevice::ReadOnly)) return;
    QJsonArray out;
    QVector<QByteArray> keep;
    int dropped = 0;
    for (const QByteArray &ln : f.readAll().split('\n')) {
        if (ln.trimmed().isEmpty()) continue;
        const QJsonObject o = QJsonDocument::fromJson(ln).object();
        if (o.isEmpty() || !transcriptWorthy(o.value(QStringLiteral("t")).toString())) { ++dropped; continue; }
        keep.append(ln);
        out.append(o);
        if (out.size() > m_limit) out.removeFirst();
    }
    const QString name = f.fileName();
    f.close();
    if (dropped > 0) {
        // 老版本写进去的 preload/sessions 会把文件养成几百 KB，这里一次性压实。
        QSaveFile sf(name);
        if (sf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            for (const QByteArray &ln : keep) sf.write(ln + '\n');
            sf.commit();
        }
    }
    items = out;
    emit loaded(this);
}

QString ChatBridge::transcriptPathFor(const QString &sid) const {
    if (sid.isEmpty()) return QString();
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
           + "/../chatwin/sessions/" + sid + ".jsonl";
}

// 后台会话的事件只落转录：切回来时这屏能看到它刚才干了什么。
void ChatBridge::appendTranscript(const QString &sid, const QJsonObject &e) {
    const QString path = transcriptPathFor(sid);
    if (path.isEmpty()) return;
    QJsonObject o = e;
    if (!o.contains(QStringLiteral("ts")))
        o.insert(QStringLiteral("ts"), double(QDateTime::currentMSecsSinceEpoch()));
    if (!transcriptWorthy(o.value(QStringLiteral("t")).toString())) return;
    const QByteArray wire = QJsonDocument(o).toJson(QJsonDocument::Compact);
    if (wire.size() > 256 * 1024) return;
    QByteArray &buf = m_txBuf[sid];
    buf.append(wire);
    buf.append('\n');
    if (!m_txTimer) {
        m_txTimer = new QTimer(this);
        m_txTimer->setInterval(50);
        connect(m_txTimer, &QTimer::timeout, this, [this] { flushAllTranscripts(); });
    }
    if (buf.size() >= 64 * 1024) flushTranscript(sid);
    else if (!m_txTimer->isActive()) m_txTimer->start();
}

void ChatBridge::flushTranscript(const QString &sid) {
    auto it = m_txBuf.find(sid);
    if (it == m_txBuf.end() || it.value().isEmpty()) return;
    const QString path = transcriptPathFor(sid);
    const QByteArray data = it.value();
    m_txBuf.erase(it);
    if (path.isEmpty()) return;
    QFile f(path);
    if (f.open(QIODevice::Append)) { f.write(data); f.close(); }
}

void ChatBridge::flushAllTranscripts() {
    const QStringList keys = m_txBuf.keys();
    for (const QString &k : keys) flushTranscript(k);
    if (m_txTimer && m_txTimer->isActive()) m_txTimer->stop();
}

ChatBridge::~ChatBridge() {
    flushStream();   // 窗口关掉前把还没推出去的那半句发完，别丢字
    flushAllTranscripts();
    // 工作线程还在读盘时析构 QThread 会崩：先断开回推，再等它收工。
    for (TranscriptLoader *ld : m_loaders) {
        if (!ld) continue;
        if (!ld->isFinished()) { ld->requestInterruption(); ld->wait(3000); }
    }
    m_loaders.clear();
}

void ChatBridge::pushBgState(const QString &sid) {
    Q_UNUSED(sid);
    emitSessions();   // 点状态都在会话列表里，推一次列表最省事也最一致
}

// 后台攒下的权限请求：切回这条会话时才弹卡，绝不替用户点。
void ChatBridge::replayPendingPerms(const QString &sid) {
    for (auto it = m_permById.begin(); it != m_permById.end(); ++it) {
        if (m_permSid.value(it.key()) != sid) continue;
        const QJsonObject p = it.value();
        const QJsonObject tc = p.value("toolCall").toObject();
        const QJsonObject raw = tc.value("rawInput").toObject();
        QString cmd = raw.value("command").toString(raw.value("path").toString());
        if (!cmd.isEmpty()) push(QJsonObject{{"t", "cmd"}, {"id", tc.value("toolCallId").toString()}, {"cmd", cmd}});
        push(QJsonObject{{"t", "perm"},
                         {"rid", it.key()},
                         {"title", tc.value("title").toString(QStringLiteral("工具调用"))},
                         {"cmd", cmd},
                         {"level", m_permLevel.value(it.key())},
                         {"kind", tc.value("kind").toString()},
                         {"key", p.value("_permKey").toString()},
                         {"canAlways", true},
                         {"transport", m_transport},
                         {"option", QString()}});
    }
}

void ChatBridge::shutdownAll() {
    flushStream();           // 流式缓冲先冲完，否则最后半句进不了转录
    flushAllTranscripts();   // 退出前把缓冲里的话写完，别丢最后一段
    const auto parked = m_pool.values();
    m_pool.clear();
    m_lru.clear();
    for (AcpClient *c : parked) { c->cancelTurn(); c->shutdown(); }
    if (m_acp) { m_acp->cancelTurn(); m_acp->shutdown(); }
}

QString ChatBridge::pickFiles() {
    const QStringList fs = QFileDialog::getOpenFileNames(
        nullptr, QStringLiteral("导入文件"), m_cwd);
    QJsonArray a;
    for (const QString &f : fs) a.append(f);
    return QString::fromUtf8(QJsonDocument(a).toJson(QJsonDocument::Compact));
}

static QString l3LogPath() {
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation)
           + QStringLiteral("/chatwin/l3-receipts.jsonl");
}

QString ChatBridge::l3Receipts() const {
    QFile f(l3LogPath());
    if (!f.open(QIODevice::ReadOnly)) return QStringLiteral("[]");
    QStringList lines = QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts);
    QJsonArray a;
    // 只取最后 40 条，文件长了也不把整个面板拖慢
    for (int i = lines.size() - 1; i >= 0 && a.size() < 40; --i) {
        const QJsonObject o = QJsonDocument::fromJson(lines.at(i).toUtf8()).object();
        if (!o.isEmpty()) a.append(o);
    }
    return QString::fromUtf8(QJsonDocument(a).toJson(QJsonDocument::Compact));
}

QString ChatBridge::permRules() const {
    const QJsonObject rules = cwperm::load().value(QStringLiteral("rules")).toObject();
    QVector<QJsonObject> rows;
    rows.reserve(rules.size());
    for (auto it = rules.begin(); it != rules.end(); ++it) {
        const QJsonObject e = it.value().toObject();
        rows.append(QJsonObject{{"key", it.key()},
                                {"decision", e.value("decision").toString()},
                                {"hits", e.value("hits").toInt(0)},
                                {"ts", e.value("ts").toString().toLongLong()}});
    }
    // 新的在前：刚记下的规则通常就是想改的那条
    std::sort(rows.begin(), rows.end(), [](const QJsonObject &x, const QJsonObject &y) {
        return x.value("ts").toDouble() > y.value("ts").toDouble();
    });
    QJsonArray a;
    for (const QJsonObject &r : rows) a.append(r);
    return QString::fromUtf8(QJsonDocument(a).toJson(QJsonDocument::Compact));
}

bool ChatBridge::permForget(const QString &key) {
    if (key.isEmpty()) return false;
    const bool ok = cwperm::forget(key);
    note(ok ? QStringLiteral("已撤销这条权限记忆：%1").arg(key.left(80))
            : QStringLiteral("撤销失败：权限文件写不进去"));
    return ok;
}

QString ChatBridge::replay() const {
    return QString::fromUtf8(QJsonDocument(m_replay).toJson(QJsonDocument::Compact));
}

// 转录只该记“对话本体”。preload / sessions / dir / config / mode / queue / state
// 都是传输层的瞬时事件，落盘毫无用处，而且 preload 会把整段历史再抄一遍：
// 下次打开又读回来、再包一层 preload 写回去——切换越多次文件越大（实测一个
// 13 行的会话被撑到 395KB，里面套了 5 层 preload）。切会话越来越卡就是这么来的。
static bool transcriptWorthy(const QString &t) {
    static const QSet<QString> ok{
        QStringLiteral("user"),   QStringLiteral("chunk"),  QStringLiteral("thought"),
        QStringLiteral("tool"),   QStringLiteral("toolupd"), QStringLiteral("cmd"),
        QStringLiteral("done"),   QStringLiteral("elevrun")};
    return ok.contains(t);
}

void ChatBridge::push(const QJsonObject &o) {
    // 正文是逐 token 推上来的，一条一个 WebChannel 事件：实测一轮回答能到几百条，
    // 每条都要 JSON 序列化 + 跨进程投递 + JS 侧分派。合并到 16ms 一帧，
    // 页面拿到的还是同一段文字（顺序不变），事件数掉一个量级。
    const QString kind = o.value(QStringLiteral("t")).toString();
    if (kind == QLatin1String("chunk") || kind == QLatin1String("thought")) {
        if (!m_streamBuf.isEmpty() && m_streamKind != kind) flushStream();
        if (m_streamBuf.isEmpty()) {
            m_streamKind = kind;
            if (!m_streamTimer) {
                m_streamTimer = new QTimer(this);
                m_streamTimer->setSingleShot(true);
                m_streamTimer->setInterval(16);
                connect(m_streamTimer, &QTimer::timeout, this, &ChatBridge::flushStream);
            }
            m_streamTimer->start();
        }
        m_streamBuf += o.value(QStringLiteral("text")).toString();
        ++m_streamIn;
        return;
    }
    // 其它事件（工具、权限、状态、done）必须先把它之前攒的正文推出去，否则顺序会乱。
    flushStream();
    pushNow(o);
}

void ChatBridge::flushStream() {
    if (m_streamBuf.isEmpty()) return;
    const QString kind = m_streamKind;
    const QString text = m_streamBuf;
    m_streamBuf.clear();
    m_streamKind.clear();
    if (m_streamTimer && m_streamTimer->isActive()) m_streamTimer->stop();
    ++m_streamOut;
    pushNow(QJsonObject{{"t", kind}, {"text", text}});
    // 一轮结束时把合并比打出来：正常应该 8~15 倍，接近 1 说明服务端本来就慢。
    if (kind == QLatin1String("chunk") && m_streamIn > 50 && m_streamIn % 200 == 0
        && qEnvironmentVariableIsSet("CHATWIN_TIMING"))
        qWarning().noquote() << QStringLiteral("[stream] %1 条 -> %2 次推送（%3x）")
                                    .arg(m_streamIn).arg(m_streamOut)
                                    .arg(double(m_streamIn) / qMax(1, m_streamOut), 0, 'f', 1);
}

void ChatBridge::pushNow(const QJsonObject &o) {
    // 每条事件都补本地收到时刻：页面的每轮耗时、每步耗时全靠它。
    // 这是“用户视角的墙钟”，含模型思考、审批等待、工具执行，不是工具自身的执行时长。
    QJsonObject e = o;
    if (!e.contains(QStringLiteral("ts")))
        e.insert(QStringLiteral("ts"), double(QDateTime::currentMSecsSinceEpoch()));
    const QByteArray wire = QJsonDocument(e).toJson(QJsonDocument::Compact);
    // 单条事件的落盘上限：真出现超大块，宁可只留在内存里给这一屏看，
    // 也不要写进转录把下次读取拖死。
    if (!m_logPath.isEmpty() && transcriptWorthy(e.value(QStringLiteral("t")).toString())
        && wire.size() <= 256 * 1024) {
        QFile f(m_logPath);
        if (f.open(QIODevice::Append)) {
            f.write(wire + "\n");
            f.close();
        }
    }
    emit ev(QString::fromUtf8(wire));
}

void ChatBridge::note(const QString &text) {
    push(QJsonObject{{"t", "note"}, {"text", text}});
}

void ChatBridge::announceStoreIssues() {
    if (m_storeAnnounced) return;   // 页面可能因为切 cwd 重载，只报一次
    m_storeAnnounced = true;
    // 权限库是懒加载的：这里主动读一次，才能在启动那一刻发现问题。
    cwperm::load();
    const QString permIssue = cwperm::lastError();
    const QString regIssue = m_reg ? m_reg->loadIssue() : QString();
    if (regIssue.isEmpty() && permIssue.isEmpty()) return;
    if (!regIssue.isEmpty()) push(QJsonObject{{"t", "issue"}, {"text", regIssue}});
    if (!permIssue.isEmpty()) push(QJsonObject{{"t", "issue"}, {"text", permIssue}});
    // 损坏之后重建是正常路径，不该让用户以为还得做点什么
    push(QJsonObject{{"t", "issue"},
                     {"text", QStringLiteral("以上文件已隔离保存，不会被覆盖；恢复备份后重启客户端即可。")}});
}

// ACP 的 model.options 只有 name/value；档位列表和“默认”标记只存在于 CLI，
// 所以启动时问一次 model list，合并进 config 事件给页面标标签。
// 拿不到就什么都不标，不编造。
void ChatBridge::loadModelMeta() {
    const QString exe = agentBin();
    if (exe.isEmpty()) return;
    auto *p = new QProcess(this);
    auto *guard = new QTimer(p);
    guard->setSingleShot(true);
    // 这条命令正常只要两三百毫秒；跑满 7 秒说明它卡住了，杀掉，绝不等人
    QObject::connect(guard, &QTimer::timeout, p, [p] {
        if (p->state() != QProcess::NotRunning) p->kill();
    });
    QObject::connect(p, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
                     [this, p, guard](int, QProcess::ExitStatus) {
        guard->stop();
        bool got = false;
        const QByteArray out = p->readAllStandardOutput();
        for (const QByteArray &line : out.split('\n')) {
            const QByteArray t = line.trimmed();
            if (!t.startsWith("{\"type\":\"result\"")) continue;
            const QJsonArray models = QJsonDocument::fromJson(t).object()
                                        .value(QStringLiteral("result")).toObject()
                                        .value(QStringLiteral("models")).toArray();
            for (const QJsonValue &v : models) {
                const QJsonObject m = v.toObject();
                QJsonObject one{{"e", m.value(QStringLiteral("efforts")).toArray()}};
                if (m.value(QStringLiteral("is_default")).toBool()) one.insert("d", 1);
                m_modelMeta.insert(m.value(QStringLiteral("id")).toString(), one);
            }
            got = true;
            break;
        }
        p->deleteLater();
        // 配置已经推到页面了，元数据后到就补推一次，标签才亮得起来
        if (got && !m_lastCfg.isEmpty()) push(cfgEvent(m_lastCfg));
    });
    QObject::connect(p, &QProcess::errorOccurred, this, [p, guard](QProcess::ProcessError) {
        guard->stop();
        p->deleteLater();
    });
    p->start(exe, {QStringLiteral("model"), QStringLiteral("list"),
                   QStringLiteral("--output-format"), QStringLiteral("json")});
    guard->start(7000);
}

QJsonObject ChatBridge::cfgEvent(const QJsonArray &opts) const {
    QJsonObject o{{"t", "config"}, {"items", opts}};
    if (!m_modelMeta.isEmpty()) o.insert("meta", m_modelMeta);
    if (!m_modelLast.isEmpty()) o.insert("last", m_modelLast);
    return o;
}

// ---- 会话管理 ----

void ChatBridge::emitSessions() {
    QJsonArray out;
    for (const RegEntry &e : m_reg->entries()) {
        out.append(QJsonObject{{"uuid", e.uuid},
                               {"cli", e.cli},
                               {"title", e.title},
                               {"cwd", e.cwd},
                               {"mode", e.mode},
                               {"lastActive", e.lastActive},
                               {"current", e.uuid == m_current},
                               {"bound", !e.cli.isEmpty()},
                               {"run", e.uuid != m_current && m_bg.value(e.uuid).running},
                               {"unread", e.uuid != m_current && m_bg.value(e.uuid).unread},
                               {"waiting", e.uuid != m_current && m_bg.value(e.uuid).waiting},
                               {"dead", e.dead}});
    }
    push(QJsonObject{{"t", "sessions"}, {"items", out}});
}

void ChatBridge::refreshSessions() { emitSessions(); }

void ChatBridge::newSession() {
    if (m_acp->busy() || m_cancelling) {
        note(QStringLiteral("本轮还在执行，先打断再开新会话"));
        return;
    }
    // 沿用当前工作空间；换目录走 newSessionAt
    newSessionAt(m_cwd);
}

void ChatBridge::registerCurrent(const QString &firstText) {
    if (m_current.isEmpty()) return;
    const RegEntry e = m_reg->findUuid(m_current);
    if (e.uuid.isEmpty()) m_reg->touch(m_current, QString());
    // 先用首句占个标题，避免侧栏先闪一行"（未命名）"；服务端那份更准，但差别只在截断位置。
    if (m_reg->findUuid(m_current).title.isEmpty())
        m_reg->setTitle(m_current, firstText.left(24));
    emitSessions();
}

void ChatBridge::doBind() {
    if (m_current.isEmpty()) return;
    scheduleBind(m_current, m_cwd, m_firstText);
}

// 绑定不再当场执行：先把 (uuid, cwd, 首句) 记进队列，等空闲了再跑。
// 它补的是 cli 数字 id（服务端 rename/delete 要用），跟"这条会话能不能打开"无关 ——
// 所以既不该占交互路径，也不该在失败时弹提示。
void ChatBridge::scheduleBind(const QString &uuid, const QString &cwd, const QString &firstText) {
    if (uuid.isEmpty()) return;
    const RegEntry e = m_reg->findUuid(uuid);
    if (!e.uuid.isEmpty() && !e.cli.isEmpty()) return;   // 已绑过
    // 首句没传进来时退回登记簿里的标题（两者都是同一句话的截断），
    // 否则后台会话会因为拿不到首句而永远绑不上。
    QString ft = firstText;
    if (ft.isEmpty()) ft = e.title;
    if (ft.isEmpty()) return;
    m_bindMeta[uuid] = qMakePair(cwd, ft);
    if (!m_bindQueue.contains(uuid)) m_bindQueue.append(uuid);
    if (qEnvironmentVariableIsSet("CHATWIN_TIMING"))
        qWarning().noquote() << QStringLiteral("[bind] 入队 %1 @%2")
                                    .arg(uuid.left(8), QTime::currentTime().toString("hh:mm:ss.zzz"));
    if (m_bindPump && !m_bindRunning) m_bindPump->start(4000);   // 先让这一轮彻底结束、界面静下来
}

void ChatBridge::pumpBind() {
    if (m_bindRunning || m_bindQueue.isEmpty()) return;
    // 用户正在跑一轮：不抢 --list 的进程（它要 1 秒、峰值 81MB）。等它结束再说。
    if ((m_acp && m_acp->busy()) || m_cancelling) { m_bindPump->start(3000); return; }
    const QString uuid = m_bindQueue.takeFirst();
    const QPair<QString, QString> meta = m_bindMeta.take(uuid);
    const RegEntry e = m_reg->findUuid(uuid);
    if (e.uuid.isEmpty()) { if (!m_bindQueue.isEmpty()) m_bindPump->start(800); return; }
    if (!e.cli.isEmpty()) { if (!m_bindQueue.isEmpty()) m_bindPump->start(800); return; }
    // before 用"启动快照 + 登记簿已知 id"的并集，而不是只有启动快照：
    // 这样先后绑定的多条会话不会把对方刚拿到的 id 当成"新冒出来的"。
    QStringList before = m_snapshot;
    for (const RegEntry &x : m_reg->entries())
        if (!x.cli.isEmpty() && !before.contains(x.cli)) before.append(x.cli);
    m_bindRunning = true;
    if (qEnvironmentVariableIsSet("CHATWIN_TIMING"))
        qWarning().noquote() << QStringLiteral("[bind] 开始 %1 @%2")
                                    .arg(uuid.left(8), QTime::currentTime().toString("hh:mm:ss.zzz"));
    m_reg->bindAsync(uuid, meta.first, meta.second, before, this,
                     [this, uuid](const QString &cli) {
        m_bindRunning = false;
        if (qEnvironmentVariableIsSet("CHATWIN_TIMING"))
            qWarning().noquote() << QStringLiteral("[bind] 结束 %1 -> %2 @%3")
                                        .arg(uuid.left(8),
                                             cli.isEmpty() ? QStringLiteral("未绑上") : cli,
                                             QTime::currentTime().toString("hh:mm:ss.zzz"));
        if (!cli.isEmpty()) emitSessions();
        if (!m_bindQueue.isEmpty()) m_bindPump->start(1500);
    });
}

// session/list 旁路：把服务端那份标题/cwd 补进登记簿。
// 只做"有则补齐"，绝不做"没在列表里就判死"—— 它只回最近 20 条，CLI 侧有 50 条。
void ChatBridge::syncServerMeta() {
    if (m_srvBusy || !m_acp || !m_acp->alive() || m_acp->busy() || m_cancelling) return;
    m_srvBusy = true;
    m_acp->listSessions(this, [this](bool ok, const QJsonObject &res) {
        m_srvBusy = false;
        if (!ok) return;
        QVector<SrvSession> v;
        for (const QJsonValue &x : res.value("sessions").toArray()) {
            const QJsonObject o = x.toObject();
            SrvSession s;
            s.uuid = o.value("sessionId").toString();
            s.title = o.value("title").toString();
            s.cwd = o.value("cwd").toString();
            s.updatedAt = o.value("updatedAt").toString();
            if (!s.uuid.isEmpty()) v.append(s);
        }
        const int changed = m_reg->applyServerMeta(v);
        if (changed) emitSessions();
        if (qEnvironmentVariableIsSet("CHATWIN_TIMING"))
            qWarning().noquote() << QStringLiteral("[srv] 服务端 %1 条，登记簿改动 %2 条")
                                        .arg(v.size()).arg(changed);
    });
}

void ChatBridge::pruneGhostsSoon() {
    QStringList keep;
    if (!m_current.isEmpty()) keep.append(m_current);
    for (auto it = m_bg.constBegin(); it != m_bg.constEnd(); ++it)
        if (it.value().running || it.value().waiting) keep.append(it.key());
    const int n = m_reg->pruneGhosts(keep);
    if (n && qEnvironmentVariableIsSet("CHATWIN_TIMING"))
        qWarning().noquote() << QStringLiteral("[reg] 清掉 %1 条空壳记录").arg(n);
    if (n) emitSessions();
}

void ChatBridge::openSession(const QString &uuid) {
    if (uuid.isEmpty() || uuid == m_current) return;
    if (m_cancelling) {
        note(QStringLiteral("上一轮还在打断中，等它停下来再切"));
        return;
    }
    if (qEnvironmentVariableIsSet("CHATWIN_TIMING"))
        qWarning().noquote() << QStringLiteral("[bg] switch -> %1；旧实例 busy=%2 sid=%3")
                                    .arg(uuid.left(8)).arg(m_acp->busy())
                                    .arg(m_acp->sessionId().left(8));
    if (m_acp->busy()) {
        // 有进程池之后不需要“二选一”了：切走不打断，那一轮在它自己的进程里继续跑。
        const RegEntry be = m_reg->findUuid(m_current);
        m_bg[m_current].running = true;
        emitSessions();
        note(QStringLiteral("「%1」还在后台跑，跑完侧栏会标点").arg(
            be.title.isEmpty() ? QStringLiteral("上一条会话") : be.title));
    }
    const RegEntry e = m_reg->findUuid(uuid);
    if (e.uuid.isEmpty()) { note(QStringLiteral("会话不在登记簿里")); return; }
    // 会话的 cwd 在创建时就绑死了，接回必须用它的，不能用窗口当前的。
    QString dir = e.cwd;
    if (dir.isEmpty()) dir = defaultCwd();
    if (!QDir(dir).exists()) {
        // 目录被删了：不硬接，交给页面问一句，免得服务端按一个不存在的目录解析
        push(QJsonObject{{"t", "dirmissing"}, {"uuid", uuid}, {"cwd", dir},
                         {"title", e.title}, {"fallback", defaultCwd()}});
        return;
    }
    openSessionAt(uuid, dir);
}

void ChatBridge::openSessionAt(const QString &uuid, const QString &cwd) {
    QElapsedTimer t_open; if (qEnvironmentVariableIsSet("CHATWIN_TIMING")) t_open.start();
    const RegEntry e = m_reg->findUuid(uuid);
    if (e.uuid.isEmpty()) return;
    if (!QDir(cwd).exists()) { note(QStringLiteral("目录不存在：%1").arg(cwd)); return; }
    const bool prevDirty = m_dirty;
    m_queue.clear();
    m_pendingAfterCancel.clear();
    pushQueue();
    m_cwd = cwd;
    m_dirty = true;   // 接回的是有历史的会话
    // 接回的是已经有内容的会话：工作空间从此只读，不能再当空会话那样下拉切换
    m_hasMsgs = true;
    push(QJsonObject{{"t", "switch"}, {"uuid", uuid}, {"title", e.title}});
    pushDir();   // 接回的是老会话：工作空间立刻转只读，别等 ready 才收下拉
    // 服务端 session/load 要走一次进程重启 + 服务端回放，实测 1-2 秒；先用本地
    // 转录把画面填上，等真正的历史到了再整体替换，点击就不会是“空白等两秒”。
    flushTranscript(uuid);   // 缓冲里的尾巴先落盘，否则预填会缺最后几句
    // 读盘 + 解析交给工作线程：几百 KB 的转录在主线程解析，正好卡在用户点下去的那一帧。
    m_pendingPreload = uuid;
    {
        TranscriptLoader *ld = new TranscriptLoader(this, transcriptPathFor(uuid));
        m_loaders.append(ld);
        connect(ld, &TranscriptLoader::loaded, this, [this](TranscriptLoader *self) {
            m_loaders.removeAll(self);
            const QString sid = QFileInfo(self->path()).completeBaseName();
            if (m_pendingPreload == sid) {
                m_pendingPreload.clear();
                if (!self->items.isEmpty())
                    push(QJsonObject{{"t", "preload"}, {"items", self->items}});
            }
            self->deleteLater();
        });
        ld->start();
    }
    if (qEnvironmentVariableIsSet("CHATWIN_TIMING"))
        qWarning().noquote() << QStringLiteral("[tm] switch 画完（预填转后台）+%1ms").arg(t_open.elapsed());
    m_reg->touch(uuid, e.mode);
    m_current = uuid;
    m_logPath = transcriptPathFor(uuid);   // 前台事件也要落盘，热切回来才完整
    m_bg[uuid].unread = false;   // 打开即视为已读
    m_bg[uuid].waiting = false;
    emitSessions();
    rememberDir(cwd);
    if (e.cli.isEmpty()) {
        // 没有服务端记录（纯本地演示/离线留档）：session/load 必然 not_found，
        // 上面已经用转录把画面填好了，这里就不用再起一个进程去撞一次错误。
        push(QJsonObject{{"t", "ready"}, {"sid", uuid}, {"cwd", cwd},
                         {"mode", e.mode.isEmpty() ? QStringLiteral("default") : e.mode}});
        return;
    }
    // 池里有这条会话的常驻实例：进程和 session 都还在，直接接管，零重启零回放。
    AcpClient *warm = m_pool.value(uuid);
    if (warm && warm->alive() && warm->sessionId() == uuid && !warm->busy()) {
        m_pool.remove(uuid);
        activate(warm);
        touchLru(uuid);
        push(QJsonObject{{"t", "ready"}, {"sid", uuid}, {"cwd", cwd},
                         {"cli", e.cli}, {"title", e.title}, {"mode", warm->mode()}});
        const QJsonArray cfg = warm->configOptions();
        if (!cfg.isEmpty()) { m_lastCfg = cfg; push(cfgEvent(cfg)); }
        replayPendingPerms(uuid);   // 它在后台攒下的确认，切回来才问
        const QJsonArray modes = warm->modes();
        if (!modes.isEmpty())
            push(QJsonObject{{"t", "mode"}, {"current", warm->mode()}, {"available", modes}});
        push(QJsonObject{{"t", "state"}, {"state", "idle"}});
        if (qEnvironmentVariableIsSet("CHATWIN_TIMING"))
            qWarning().noquote() << QStringLiteral("[tm] 热实例接管 +%1ms").arg(t_open.elapsed());
        return;
    }
    if (warm) {   // 池里那份已经死了：扔掉，别拿一个半死的进程去接
        m_pool.remove(uuid);
        m_lru.removeAll(uuid);
        warm->shutdown();
        warm->deleteLater();
    }
    parkActive(prevDirty);
    AcpClient *cold = spawnClient();
    activate(cold);
    cold->start(cwd, uuid);
    if (qEnvironmentVariableIsSet("CHATWIN_TIMING"))
        qWarning().noquote() << QStringLiteral("[tm] 冷启动派出 +%1ms").arg(t_open.elapsed());
}

void ChatBridge::switchNow(const QString &uuid, const QString &cwd) {
    // 页面上的“打断并切过去”落到这里。语义要说清：打断是请求，不是命令——
    // agent 卡在工具里时可能迟迟不回 cancelled，所以真正的切换挂在 turnDone 上，
    // 而不是在这里硬切（硬切就是丢上下文，跟这个功能的目的相反）。
    if (!m_acp->busy() && !m_cancelling) { openSession(uuid); return; }
    if (m_cancelling) { note(QStringLiteral("上一轮还在打断中，等它停下来再切")); return; }
    m_pendingSwitch = uuid;
    m_pendingSwitchCwd = cwd;
    m_pendingNewSession = uuid.isEmpty();
    m_pendingAfterCancel.clear();   // 换会话优先，别把待补发的消息塞进新会话
    m_cancelling = true;
    m_cancelWatch->start();
    push(QJsonObject{{"t", "interrupting"}, {"text", QString()}});
    m_acp->cancelTurn();
}

void ChatBridge::runPendingSwitch() {
    const bool isNew = m_pendingNewSession;
    const QString uuid = m_pendingSwitch;
    const QString cwd = m_pendingSwitchCwd;
    m_pendingSwitch.clear();
    m_pendingSwitchCwd.clear();
    m_pendingNewSession = false;
    if (isNew) newSessionAt(cwd.isEmpty() ? defaultCwd() : cwd);
    else openSession(uuid);
}

bool ChatBridge::busy() const {
    if (m_acp->busy() || m_cancelling) return true;
    for (const BgState &b : m_bg)
        if (b.running) return true;   // 后台还在跑：关窗照样会掐断
    return false;
}

void ChatBridge::newSessionAt(const QString &cwd) {
    if (cwd.isEmpty()) return;
    if (m_cancelling) {
        note(QStringLiteral("上一轮还在打断中，等它停下来再开新会话"));
        return;
    }
    if (m_acp->busy()) {
        const RegEntry be = m_reg->findUuid(m_current);
        m_bg[m_current].running = true;
        emitSessions();
        note(QStringLiteral("「%1」还在后台跑，跑完侧栏会标点").arg(
            be.title.isEmpty() ? QStringLiteral("上一条会话") : be.title));
    }
    if (!QDir(cwd).exists()) { note(QStringLiteral("目录不存在：%1").arg(cwd)); return; }
    const bool prevDirty = m_dirty;
    m_queue.clear();
    m_pendingAfterCancel.clear();
    pushQueue();
    m_dirty = false;
    m_logPath.clear();   // 新会话还没有 sid，等 ready 再挂上
    m_current.clear();
    m_firstText.clear();
    m_hasMsgs = false;
    m_cwd = cwd;
    rememberDir(cwd);
    push(QJsonObject{{"t", "switch"}, {"uuid", ""}, {"title", QStringLiteral("新会话")}});
    parkActive(prevDirty);
    AcpClient *fresh = spawnClient();
    activate(fresh);
    fresh->start(cwd, QString());
}

void ChatBridge::setDefaultCwd(const QString &cwd) {
    if (cwd.isEmpty() || !QDir(cwd).exists()) return;
    cfgSet(QStringLiteral("chatwin_cwd"), cwd);
    note(QStringLiteral("默认工作空间已设为 %1").arg(cwd));
    pushDir();
}

QString ChatBridge::defaultCwd() const {
    const QString d = cfgGet(QStringLiteral("chatwin_cwd")).toString();
    if (!d.isEmpty() && QDir(d).exists()) return d;
    return m_cwd;
}

QString ChatBridge::pickDir(const QString &start) {
    // 同步模态框：QWebChannel 的调用回到 Qt 主线程，这里可以安全地开原生选择器
    const QString d = QFileDialog::getExistingDirectory(
        nullptr, QStringLiteral("选择工作空间"),
        start.isEmpty() ? defaultCwd() : start,
        QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
    return d;
}

void ChatBridge::rememberDir(const QString &path) {
    if (path.isEmpty()) return;
    QJsonArray a = cfgGet(QStringLiteral("chatwin_cwd_history")).toArray();
    QJsonArray out;
    out.append(QJsonObject{{"path", path}, {"ts", QDateTime::currentDateTime().toString(Qt::ISODate)}});
    for (const QJsonValue &v : a) {
        const QString p = v.toObject().value(QStringLiteral("path")).toString();
        if (p == path) continue;
        out.append(v);
        if (out.size() >= 8) break;
    }
    cfgSet(QStringLiteral("chatwin_cwd_history"), out);
}

void ChatBridge::pushDir() {
    const QString home = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    QJsonArray recent = cfgGet(QStringLiteral("chatwin_cwd_history")).toArray();
    QJsonArray places;
    const auto addPlace = [&places](const QString &p, const QString &n) {
        if (!p.isEmpty() && QDir(p).exists())
            places.append(QJsonObject{{"path", p}, {"name", n},
                                      {"base", QDir(p).dirName().isEmpty() ? p : QDir(p).dirName()}});
    };
    addPlace(home, QStringLiteral("主目录"));
    addPlace(home + "/Desktop", QStringLiteral("桌面"));
    addPlace(home + "/Documents", QStringLiteral("文档"));
    addPlace(home + "/Downloads", QStringLiteral("下载"));
    addPlace(m_cwd, QStringLiteral("当前"));
    push(QJsonObject{{"t", "dir"},
                     {"cwd", m_cwd},
                     {"base", QDir(m_cwd).dirName().isEmpty() ? m_cwd : QDir(m_cwd).dirName()},
                     {"default", defaultCwd()},
                     {"cfg", cfgGet(QStringLiteral("chatwin_cwd")).toString()},
                     {"recent", recent},
                     {"places", places},
                     {"editable", !m_hasMsgs && m_queue.isEmpty()}});
}

void ChatBridge::deleteSession(const QString &uuid) {
    const RegEntry e = m_reg->findUuid(uuid);
    if (e.uuid.isEmpty()) { note(QStringLiteral("会话不在登记簿里")); return; }
    if (uuid == m_current) { note(QStringLiteral("当前会话不能删除；先接回别的会话再删")); return; }
    if (e.dead) {
        m_reg->forget(uuid, false);
        note(QStringLiteral("已从本地删除（云端本来就没有这条）"));
    } else if (e.cli.isEmpty()) {
        // 没有 cli id 就删不到服务端：`doubao delete` 只认数字 id，ACP 也没有删除方法。
        // 这种只能本地隐藏，并且让 applyServerMeta 别再把它补回来。
        m_reg->forget(uuid, false);
        m_reg->hide(uuid);
        note(QStringLiteral("已从侧栏移除并记住（服务端这条删不掉，不会再被同步回来）"));
    } else if (m_reg->forget(uuid, true)) {
        note(QStringLiteral("已删除服务端会话 %1").arg(e.cli));
    } else {
        note(QStringLiteral("删除失败：%1").arg(e.cli));
        return;
    }
    if (AcpClient *c = m_pool.take(uuid)) {
        m_lru.removeAll(uuid);
        c->shutdown();
        c->deleteLater();
    }
    emitSessions();
}

void ChatBridge::renameSessionTo(const QString &uuid, const QString &title) {
    const RegEntry e = m_reg->findUuid(uuid);
    if (e.uuid.isEmpty()) { note(QStringLiteral("会话不在登记簿里")); return; }
    const QString t = title.trimmed();
    if (t.isEmpty() || t == e.title) return;
    m_reg->setTitle(uuid, t);
    if (!e.cli.isEmpty()) {
        QString err;
        if (!SessionRegistry::cliRename(e.cli, t, &err)) {
            // not_found 不是错误，是事实：云端这条会话已经不在了。
            // 标成 dead 并让页面问一句“本地也删掉吗”，别把用户拉进技术细节里。
            if (err.contains(QStringLiteral("not_found"))
                || err.contains(QStringLiteral("不存在"))) {
                m_reg->setDead(uuid, true);
                push(QJsonObject{{"t", "dead"}, {"uuid", uuid}, {"title", t}});
                emitSessions();
                return;
            }
            note(QStringLiteral("改名没能同步到云端：%1").arg(err.section('\n', 0, 0)));
        }
    }
    emitSessions();
}

bool ChatBridge::panelToggle() {
    if (m_panelToggle) m_panelToggle();
    return m_panelIsOpen ? m_panelIsOpen() : false;
}

bool ChatBridge::panelSideOpen() {
    return m_panelIsOpen ? m_panelIsOpen() : false;
}

// ---------- 真提权：由 ChatWin 自己在宿主机执行单条命令 ----------
// 为什么非得在这儿做：ACP 子进程带 NoNewPrivs=1，sudo/pkexec 的 setuid 位会被内核
// 直接忽略，agent 那边无论怎么批准都跑不成。ChatWin 是桌面进程、不在这个沙箱里，
// 它能弹 polkit 授权框，也就能真的以 root 跑一条命令。
// 边界就三条：只跑用户点的那一条、跑完不记忆、结果只给用户看（agent 拿不到）。
static QString stripElevPrefix(const QString &cmd) {
    QStringList tok = cmd.trimmed().split(QRegularExpression(QStringLiteral("\\s+")),
                                         Qt::SkipEmptyParts);
    if (tok.isEmpty()) return QString();
    const QString head = tok.first();
    if (head != QLatin1String("sudo") && head != QLatin1String("pkexec")
        && head != QLatin1String("doas")) return cmd;
    tok.removeFirst();
    static const QSet<QString> withVal{QStringLiteral("-u"), QStringLiteral("-g"),
                                       QStringLiteral("-p"), QStringLiteral("-C"),
                                       QStringLiteral("--user"), QStringLiteral("--group")};
    while (!tok.isEmpty() && tok.first().startsWith(QLatin1Char('-'))) {
        const QString o = tok.takeFirst();
        if (withVal.contains(o) && !tok.isEmpty()) tok.removeFirst();
    }
    // pkexec sh -c "rm -rf …" 这种写法：再去掉一层 sh -c，否则真正执行时会变成
    // /bin/sh -c sh -c "…"，授权框上显示的也是对不上原文的怪命令。
    static const QSet<QString> shells{QStringLiteral("sh"), QStringLiteral("bash"),
                                      QStringLiteral("/bin/sh"), QStringLiteral("/bin/bash")};
    if (tok.size() >= 2 && shells.contains(tok.at(0)) && tok.at(1) == QLatin1String("-c"))
        tok = tok.mid(2);
    QString out = tok.join(QLatin1Char(' '));
    // 引号是给外层 shell 用的，到这里已经由我们自己 exec，留着会当一个字符进命令名。
    if (out.size() >= 2 && ((out.startsWith(QLatin1Char('"')) && out.endsWith(QLatin1Char('"')))
                            || (out.startsWith(QLatin1Char('\'')) && out.endsWith(QLatin1Char('\'')))))
        out = out.mid(1, out.size() - 2);
    return out;
}

void ChatBridge::elevateRun(const QString &rid, const QString &cmd) {
    const QString inner = stripElevPrefix(cmd);
    if (inner.trimmed().isEmpty()) {
        push(QJsonObject{{"t", "elevrun"}, {"rid", rid}, {"state", "done"},
                         {"ok", false}, {"code", -1},
                         {"out", QString::fromUtf8("命令为空，没执行。")}});
        return;
    }
    push(QJsonObject{{"t", "elevrun"}, {"rid", rid}, {"state", "start"}, {"cmd", inner}});
    auto *p = new QProcess(this);
    p->setProgram(QStringLiteral("pkexec"));
    p->setArguments({QStringLiteral("/bin/sh"), QStringLiteral("-c"), inner});
    p->setProcessChannelMode(QProcess::MergedChannels);
    // 授权框一直没被处理时别把进程挂在那里：3 分钟到点就收掉，并明确说是超时。
    auto *dog = new QTimer(p);
    dog->setSingleShot(true);
    QObject::connect(dog, &QTimer::timeout, p, [p] {
        if (p->state() != QProcess::NotRunning) { p->kill(); }
    });
    dog->start(180000);
    QObject::connect(p, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
                     [this, p, rid, inner](int code, QProcess::ExitStatus st) {
        const QString out = QString::fromUtf8(p->readAll());
        p->deleteLater();
        const bool ok = st == QProcess::NormalExit && code == 0;
        QJsonObject ev{{"t", "elevrun"}, {"rid", rid}, {"state", "done"}, {"ok", ok},
                       {"code", code}, {"cmd", inner},
                       {"out", out.left(20000)}};
        push(ev);
        appendTranscript(m_current, ev);   // 结果留在会话里，重开也看得见
    });
    QObject::connect(p, &QProcess::errorOccurred, this, [this, p, rid](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart) return;
        p->deleteLater();
        push(QJsonObject{{"t", "elevrun"}, {"rid", rid}, {"state", "done"}, {"ok", false},
                         {"code", -1},
                         {"out", QString::fromUtf8("pkexec 起不来：这台机器上找不到 polkit 授权代理。"
                                                   "可以改用「复制命令」到终端自己跑。")}});
    });
    p->start();
}

void ChatBridge::copyText(const QString &text) {
    if (QClipboard *cb = QGuiApplication::clipboard()) cb->setText(text);
}

// 产物卡的准入：文件必须真实存在、必须是普通文件、必须落在本会话工作目录里，
// 类型还必须是我们真能预览的那几种。回答里的 http 外链、示例路径、/etc 之类一律不认。
QString ChatBridge::probeFiles(const QString &jsonPaths) {
    QJsonArray out;
    const QString home = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    const QJsonArray arr = QJsonDocument::fromJson(jsonPaths.toUtf8()).array();
    const QString cwdCan = QFileInfo(m_cwd).canonicalFilePath();
    for (const QJsonValue &v : arr) {
        if (out.size() >= 6) break;
        QString p = v.toString().trimmed();
        if (p.startsWith("~/")) p = home + p.mid(1);
        if (!p.startsWith('/')) continue;
        while (!p.isEmpty() && QString::fromUtf8("，。；：、,.;:!?)」』\"'`*").contains(p.back()))
            p.chop(1);
        const QFileInfo fi(p);
        if (!fi.exists() || !fi.isFile()) continue;
        const QString can = fi.canonicalFilePath();
        if (can.isEmpty()) continue;
        if (!cwdCan.isEmpty() && can != cwdCan && !can.startsWith(cwdCan + "/")) continue;
        const QString kind = pv::kindOf(can);
        if (kind == "unknown") continue;
        out.append(QJsonObject{{"path", can}, {"name", fi.fileName()},
                               {"size", double(fi.size())}, {"kind", kind}});
    }
    return QString::fromUtf8(QJsonDocument(out).toJson(QJsonDocument::Compact));
}

void ChatBridge::openPreview(const QString &path) {
    if (m_openPreview) m_openPreview(path);
}

QString ChatBridge::uiPref(const QString &key) {
    if (!key.startsWith(QStringLiteral("chatwin_"))) return QString();
    const QJsonValue v = cfgGet(key);
    if (v.isString()) return v.toString();
    if (v.isBool()) return v.toBool() ? QStringLiteral("1") : QString();
    if (v.isDouble()) return QString::number(v.toInt());
    return QString();
}

void ChatBridge::setUiPref(const QString &key, const QString &value) {
    // 白名单前缀：页面能写的只有 chatwin_* 这一片，模型、主题这些配置仍走 setConfig
    if (!key.startsWith(QStringLiteral("chatwin_"))) return;
    cfgSet(key, value);
}

void ChatBridge::setConfig(const QString &configId, const QString &value) {
    // 记“上次主动选的模型”，用于新会话回落到 Auto 时给一条回去的线索。
    if (configId == "model" && !value.isEmpty()) {
        m_modelLast = value;
        cfgSet(QStringLiteral("chatwin_model_last"), value);
    }
    m_acp->setConfig(configId, value);
}

void ChatBridge::setMode(const QString &mode) {
    if (mode.isEmpty()) return;
    m_acp->setMode(mode);
    if (!m_current.isEmpty()) m_reg->touch(m_current, mode);
    note(QStringLiteral("权限模式切换为 %1").arg(mode));
}

// ---- 对话 ----

void ChatBridge::userSend(const QString &text) {
    const QString t = text.trimmed();
    if (t.isEmpty()) return;
    if (m_acp->busy() || m_cancelling) {
        if (m_queue.size() >= 5) { note(QStringLiteral("队列已满（5 条），等本轮结束再发")); return; }
        m_queue.append(t);
        pushQueue();
        return;
    }
    if (m_firstText.isEmpty()) m_firstText = t;   // 绑定要用首句判标题，这里只记不发请求
    // 后台结束时要靠这张表拿首句去绑服务端 id；只写在 sendNow 里的话，
    // 走普通发送的会话永远绑不上（0.9.0~0.9.4 一直如此）。
    if (!m_current.isEmpty() && !m_firstBySid.contains(m_current)) m_firstBySid[m_current] = t.left(200);
    registerCurrent(t);
    m_hasMsgs = true;
    emit userSent();
    pushDir();
    push(QJsonObject{{"t", "user"}, {"text", t}, {"mark", false}});
    push(QJsonObject{{"t", "state"}, {"state", "running"}});
    m_dirty = true;
    m_acp->prompt(t);
}

void ChatBridge::userInterrupt(const QString &text) {
    const QString t = text.trimmed();
    if (t.isEmpty()) return;
    if (!m_acp->busy()) { userSend(t); return; }
    if (m_firstText.isEmpty()) m_firstText = t;
    registerCurrent(t);
    m_pendingAfterCancel = t;
    emit userSent();
    push(QJsonObject{{"t", "user"}, {"text", t}, {"mark", true}});
    m_cancelling = true;
    m_cancelWatch->start();
    push(QJsonObject{{"t", "interrupting"}, {"text", t}});
    m_acp->cancelTurn();
}

void ChatBridge::stop() {
    m_queue.clear();
    m_pendingAfterCancel.clear();
    m_cancelling = false;
    pushQueue();
    if (m_acp->busy()) {
        m_cancelling = true;
        m_cancelWatch->start();
        m_acp->cancelTurn();
    }
}

void ChatBridge::permAnswer(const QString &rid, const QString &decision) {
    const qint64 id = rid.toLongLong();
    const QJsonObject p = m_permById.take(rid);

    // 页面上的旧按钮仍在用 allow / reject 两个词，统一映射到四档；
    // l3 是按住确认的结果，语义等同 allow_once。
    QString want = decision;
    if (decision == QLatin1String("allow") || decision == QLatin1String("l3"))
        want = QStringLiteral("allow_once");
    else if (decision == QLatin1String("reject"))
        want = QStringLiteral("reject_once");

    auto findOpt = [&p](const QString &kind) -> QString {
        for (const QJsonValue &v : p.value("options").toArray()) {
            const QJsonObject o = v.toObject();
            if (o.value("kind").toString() == kind) return o.value("optionId").toString();
        }
        return {};
    };

    const bool denying = want.startsWith(QLatin1String("reject"));
    QString opt = findOpt(want);
    if (opt.isEmpty())
        opt = findOpt(denying ? QStringLiteral("reject_once") : QStringLiteral("allow_once"));
    if (opt.isEmpty())
        opt = denying ? QStringLiteral("reject_once") : QStringLiteral("allow_once");

    const QString lv = m_permLevel.take(rid);
    m_acp->answerPermission(id, opt);
    // L3 是“按住也不该习惯性通过”的那一档：放行之后要留一条能回看的账
    if (lv == QLatin1String("L3") && !denying) {
        QDir().mkpath(QFileInfo(l3LogPath()).absolutePath());
        QFile f(l3LogPath());
        if (f.open(QIODevice::Append)) {
            const QJsonObject r{{"ts", double(QDateTime::currentMSecsSinceEpoch())},
                                {"level", lv},
                                {"decision", want},
                                {"cmd", p.value(QStringLiteral("toolCall")).toObject()
                                            .value(QStringLiteral("rawInput")).toObject()
                                            .value(QStringLiteral("command")).toString().left(300)},
                                {"sid", m_current}};
            f.write(QJsonDocument(r).toJson(QJsonDocument::Compact) + "\n");
            f.close();
        }
    }

    // 「以后都这样」只写 ChatWin 自己的库。Ask 不在线时做的决定，
    // 不该在 Ask 恢复后静默变成它的全局策略。
    if (want == QLatin1String("allow_always") || want == QLatin1String("reject_always")) {
        const QString k = p.value(QStringLiteral("_permKey")).toString();
        if (!k.isEmpty())
            cwperm::remember(k, denying ? QStringLiteral("reject") : QStringLiteral("allow"));
    }

    push(QJsonObject{{"t", "permdone"}, {"rid", rid}, {"decision", want}});
    push(QJsonObject{{"t", "state"}, {"state", m_acp->busy() ? "running" : "idle"}});
}

QJsonArray ChatBridge::queueItems() const {
    QJsonArray a;
    for (const QString &t : m_queue) a.append(t);
    return a;
}

void ChatBridge::pushQueue() {
    // 页面要按条渲染“排队灯”，所以不光给数量，把文本也带上。
    push(QJsonObject{{"t", "queue"}, {"n", m_queue.size()}, {"items", queueItems()}});
}

void ChatBridge::interrupt() {
    // 单按钮语义：运行中且输入框为空时按的就是“打断”。
    // 只取消当前轮，队列不动——取消完 flushQueue 会接着发。
    if (!m_acp->busy()) return;
    m_cancelling = true;
    m_cancelWatch->start();
    m_acp->cancelTurn();
}

void ChatBridge::sendNow(const QString &text) {
    const QString t = text.trimmed();
    if (t.isEmpty()) return;
    if (m_firstText.isEmpty()) m_firstText = t;
    registerCurrent(t);
    m_hasMsgs = true;
    if (!m_current.isEmpty() && !m_firstBySid.contains(m_current)) m_firstBySid[m_current] = t.left(200);
    if (!m_acp->busy() && !m_cancelling) {
        emit userSent();
        pushDir();
        push(QJsonObject{{"t", "user"}, {"text", t}, {"mark", true}});
        push(QJsonObject{{"t", "state"}, {"state", "running"}});
        m_dirty = true;
    m_acp->prompt(t);
        return;
    }
    // 正在跑：先取消，等 cancelled 再补发（对外表现为“打断并发送”）
    m_pendingAfterCancel = t;
    emit userSent();
    push(QJsonObject{{"t", "user"}, {"text", t}, {"mark", true}});
    push(QJsonObject{{"t", "interrupting"}, {"text", t}});
    if (!m_acp->busy()) {
        // 刚好在这一刻结束：直接发
        const QString s = m_pendingAfterCancel;
        m_pendingAfterCancel.clear();
        push(QJsonObject{{"t", "state"}, {"state", "running"}});
        m_dirty = true;
        m_acp->prompt(s);
        return;
    }
    m_cancelling = true;
    m_cancelWatch->start();
    m_acp->cancelTurn();
}

void ChatBridge::dropQueued(int index) {
    if (index < 0 || index >= m_queue.size()) return;
    m_queue.removeAt(index);
    pushQueue();
}

void ChatBridge::flushQueue() {
    if (m_queue.isEmpty()) return;
    const QString next = m_queue.takeFirst();
    pushQueue();
    // 队列里的消息发出去时，页面也要像手输一样出现一个用户气泡
    push(QJsonObject{{"t", "user"}, {"text", next}, {"mark", false}});
    push(QJsonObject{{"t", "state"}, {"state", "running"}});
    m_dirty = true;
    m_acp->prompt(next);
}
