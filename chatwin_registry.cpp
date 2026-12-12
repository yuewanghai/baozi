#include "chatwin_registry.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>
#include <memory>

#include "chatwin_agent.h"

QJsonObject RegEntry::toJson() const {
    return QJsonObject{{"uuid", uuid}, {"cli", cli}, {"title", title}, {"cwd", cwd},
                       {"created", created}, {"lastActive", lastActive}, {"mode", mode},
                       {"dead", dead}};
}

RegEntry RegEntry::fromJson(const QJsonObject &o) {
    RegEntry e;
    e.uuid = o.value("uuid").toString();
    e.cli = o.value("cli").toString();
    e.title = o.value("title").toString();
    e.cwd = o.value("cwd").toString();
    e.created = o.value("created").toString();
    e.lastActive = o.value("lastActive").toString();
    e.mode = o.value("mode").toString();
    e.dead = o.value("dead").toBool();
    return e;
}

// 会话转录与登记簿同放在 ~/.local/share/chatwin/ 下。
QString SessionRegistry::histDir() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
        + "/chatwin/sessions";
}

QString SessionRegistry::regPath() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
        + "/chatwin/registry.json";
}

SessionRegistry::SessionRegistry(QObject *parent) : QObject(parent) { reload(); }

void SessionRegistry::reload() {
    m_entries.clear();
    m_hidden.clear();
    m_loadIssue.clear();
    QFile f(regPath());
    if (!f.open(QIODevice::ReadOnly)) return;
    const QByteArray raw = f.readAll();
    f.close();
    if (raw.trimmed().isEmpty()) return;
    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &pe);
    // 半截文件（写到一半被 kill / 断电）以前会被静默读成空对象，
    // 结果侧栏归零、隐藏名单一起丢，用户只看到"会话全没了"。
    // 现在把坏文件留证据再重来，并把这件事报给上层。
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        const QString stamp = QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss");
        const QString bad = regPath() + ".bad-" + stamp;
        const bool moved = QFile::rename(regPath(), bad);
        m_loadIssue = moved
            ? QStringLiteral("侧栏记录损坏（%1），已备份为 %2。标题、顺序和隐藏名单需要重建")
                  .arg(pe.errorString(), QFileInfo(bad).fileName())
            : QStringLiteral("侧栏记录损坏（%1），且备份失败。这条会一直报，直到修好文件")
                  .arg(pe.errorString());
        return;
    }
    const QJsonObject root = doc.object();
    const QJsonArray a = root.value("sessions").toArray();
    m_hidden.clear();
    for (const QJsonValue &v : root.value("hidden").toArray()) m_hidden << v.toString();
    for (const QJsonValue &v : a) {
        const RegEntry e = RegEntry::fromJson(v.toObject());
        if (!e.uuid.isEmpty()) m_entries.append(e);
    }
}

void SessionRegistry::save() {
    const QString p = regPath();
    QDir().mkpath(QFileInfo(p).absolutePath());
    QJsonArray a;
    for (const RegEntry &e : m_entries) a.append(e.toJson());
    QJsonArray hid;
    for (const QString &u : m_hidden) hid.append(u);
    QJsonObject root{{"v", 1},
                     {"updated", QDateTime::currentDateTime().toString(Qt::ISODate)},
                     {"sessions", a},
                     {"hidden", hid}};
    // 必须先写临时文件再 rename：这条文件每次改名/换序都会重写，
    // 直接截断写意味着任何一次中断都会把整份记录变成半截 JSON。
    QSaveFile f(p);
    f.setDirectWriteFallback(true);   // 极少数文件系统不支持 rename 时不至于写不进去
    if (!f.open(QIODevice::WriteOnly)) return;
    f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    if (!f.commit()) return;
    QFile::setPermissions(p, QFile::ReadOwner | QFile::WriteOwner);
}

RegEntry SessionRegistry::findUuid(const QString &uuid) const {
    for (const RegEntry &e : m_entries)
        if (e.uuid == uuid) return e;
    return {};
}

RegEntry *SessionRegistry::findPtr(const QString &uuid) {
    for (RegEntry &e : m_entries)
        if (e.uuid == uuid) return &e;
    return nullptr;
}

// ---- CLI 侧 ----

QVector<CliSession> SessionRegistry::cliList(int limit) {
    QVector<CliSession> out;
    const QString bin = agentBin();
    if (bin.isEmpty()) return out;   // 没有 CLI 就是空列表，但至少不假装有
    QProcess p;
    p.start(bin, {"--list", "--limit", QString::number(limit)});
    if (!p.waitForFinished(20000)) {
        p.kill();
        return out;
    }
    const QString text = QString::fromUtf8(p.readAllStandardOutput());
    static const QRegularExpression re(QStringLiteral("^(\\d{6,})\\s{2}(.*)$"));
    for (const QString &ln : text.split('\n')) {
        const QRegularExpressionMatch m = re.match(ln);
        if (!m.hasMatch()) continue;
        out.append(CliSession{m.captured(1), m.captured(2).trimmed()});
    }
    return out;
}

QStringList SessionRegistry::cliIds(int limit) {
    QStringList ids;
    for (const CliSession &s : cliList(limit)) ids.append(s.id);
    ids.sort();
    return ids;
}

void SessionRegistry::cliIdsAsync(int limit, QObject *ctx, std::function<void(const QStringList &)> cb) {
    if (!ctx) return;
    auto *p = new QProcess(ctx);
    // 超时兜底：到点直接 kill，finished 仍会触发，回调拿到空表，
    // 而 syncDeadFromServer 对空表是 no-op，不会把会话误标成 dead。
    auto *guard = new QTimer(p);
    guard->setSingleShot(true);
    QObject::connect(guard, &QTimer::timeout, p, [p] {
        if (p->state() != QProcess::NotRunning) p->kill();
    });
    QObject::connect(p, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), ctx,
                     [p, guard, cb](int, QProcess::ExitStatus) {
                         guard->stop();
                         QStringList ids;
                         static const QRegularExpression re(QStringLiteral("^(\\d{6,})\\s{2}(.*)$"));
                         const QString text = QString::fromUtf8(p->readAllStandardOutput());
                         for (const QString &ln : text.split(QLatin1Char('\n'))) {
                             const QRegularExpressionMatch m = re.match(ln);
                             if (m.hasMatch()) ids.append(m.captured(1));
                         }
                         ids.sort();
                         p->deleteLater();
                         cb(ids);
                     });
    p->start(agentBin(), {QStringLiteral("--list"),
                                             QStringLiteral("--limit"), QString::number(limit)});
    guard->start(20000);
}

void SessionRegistry::cliListAsync(int limit, QObject *ctx,
                                   std::function<void(const QVector<CliSession> &)> cb) {
    if (!ctx) return;
    auto *p = new QProcess(ctx);
    auto *guard = new QTimer(p);
    guard->setSingleShot(true);
    QObject::connect(guard, &QTimer::timeout, p, [p] {
        if (p->state() != QProcess::NotRunning) p->kill();
    });
    QObject::connect(p, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), ctx,
                     [p, guard, cb](int, QProcess::ExitStatus) {
                         guard->stop();
                         QVector<CliSession> out;
                         static const QRegularExpression re(QStringLiteral("^(\\d{6,})\\s{2}(.*)$"));
                         const QString text = QString::fromUtf8(p->readAllStandardOutput());
                         for (const QString &ln : text.split(QLatin1Char('\n'))) {
                             const QRegularExpressionMatch m = re.match(ln);
                             if (m.hasMatch()) out.append(CliSession{m.captured(1), m.captured(2).trimmed()});
                         }
                         p->deleteLater();
                         cb(out);
                     });
    p->start(agentBin(), {QStringLiteral("--list"), QStringLiteral("--limit"), QString::number(limit)});
    guard->start(20000);
}

bool SessionRegistry::cliRename(const QString &cliId, const QString &title, QString *err) {
    if (cliId.isEmpty() || title.isEmpty()) return false;
    QProcess p;
    p.start(agentBin(), {"rename", cliId, title});
    if (!p.waitForFinished(20000)) {
        p.kill();
        if (err) *err = QStringLiteral("timeout");
        return false;
    }
    if (err) *err = QString::fromUtf8(p.readAllStandardError() + p.readAllStandardOutput()).trimmed();
    return p.exitCode() == 0;
}

bool SessionRegistry::cliDelete(const QString &cliId) {
    if (cliId.isEmpty()) return false;
    QProcess p;
    p.start(agentBin(), {"delete", cliId, "--yes"});
    if (!p.waitForFinished(30000)) {
        p.kill();
        return false;
    }
    return p.exitCode() == 0;
}

// ---- 绑定 ----

static QString norm(const QString &s) {
    QString t = s;
    t.remove(QRegularExpression(QStringLiteral("\\s+")));
    return t;
}

// 标题是首句的截断版本，用“短的那个是否等于长的那段前缀”来判同一句话。
static int titleScore(const QString &cliTitle, const QString &firstText) {
    const QString a = norm(cliTitle);
    const QString b = norm(firstText);
    if (a.isEmpty() || b.isEmpty()) return 0;
    if (a == b) return 100;
    if (b.startsWith(a)) return 90;     // CLI 截断了首句
    if (a.startsWith(b)) return 80;
    // 中文没有空格切词，退回按公共前缀长度打分
    int n = 0;
    while (n < a.size() && n < b.size() && a.at(n) == b.at(n)) ++n;
    if (n >= 6) return 40 + qMin(n, 30);
    return 0;
}

// 从一次 --list 的结果里挑出“新冒出来的那条”。纯函数，不碰状态，异步链路也能用。
static bool pickFresh(const QVector<CliSession> &list, const QStringList &before,
                      const QString &firstText, CliSession *out) {
    QVector<CliSession> fresh;
    for (const CliSession &s : list)
        if (!before.contains(s.id)) fresh.append(s);
    if (fresh.isEmpty()) return false;
    if (fresh.size() == 1) { *out = fresh.first(); return true; }
    int best = -1;
    CliSession pick;
    for (const CliSession &s : fresh) {
        const int sc = titleScore(s.title, firstText);
        if (sc > best) { best = sc; pick = s; }
    }
    if (best <= 0) return false;   // 多个候选且都对不上首句：宁可不绑，不错绑
    *out = pick;
    return true;
}

QString SessionRegistry::applyBind(const QString &uuid, const QString &cwd,
                                   const QString &firstText, const CliSession &pick) {
    const QString now = QDateTime::currentDateTime().toString(Qt::ISODate);
    if (RegEntry *slot = findPtr(uuid)) {
        slot->cli = pick.id;
        slot->title = pick.title.isEmpty() ? firstText.left(24) : pick.title;
        slot->cwd = cwd;
        slot->lastActive = now;
    } else {
        RegEntry ne;
        ne.uuid = uuid;
        ne.cli = pick.id;
        ne.title = pick.title.isEmpty() ? firstText.left(24) : pick.title;
        ne.cwd = cwd;
        ne.created = now;
        ne.lastActive = now;
        m_entries.prepend(ne);
    }
    save();
    emit changed();
    return pick.id;
}

QString SessionRegistry::bind(const QString &uuid, const QString &cwd, const QString &firstText,
                              const QStringList &before) {
    if (uuid.isEmpty()) return {};

    // 已有绑定就直接复用（同一会话第二句不该再绑一次）
    if (const RegEntry *e = findPtr(uuid); e && !e->cli.isEmpty()) return e->cli;

    QVector<CliSession> list;
    CliSession pick;
    // 首句刚发出去时服务端可能还没落库，轮询两次再定。
    for (int attempt = 0; attempt < 3; ++attempt) {
        list = cliList(50);
        if (pickFresh(list, before, firstText, &pick)) return applyBind(uuid, cwd, firstText, pick);
        QProcess::execute("/bin/sleep", {"1.2"});
    }
    return {};   // 没新东西：调用方据此写 note
}

// 异步绑定：不阻塞主线程，也不 sleep；三次尝试之间用定时器隔开。
void SessionRegistry::bindAsync(const QString &uuid, const QString &cwd, const QString &firstText,
                                const QStringList &before, QObject *ctx,
                                std::function<void(const QString &)> cb) {
    if (uuid.isEmpty() || !ctx) return;
    if (const RegEntry *e = findPtr(uuid); e && !e->cli.isEmpty()) { cb(e->cli); return; }

    auto tries = std::make_shared<int>(0);
    auto step = std::make_shared<std::function<void()>>();
    *step = [this, uuid, cwd, firstText, before, ctx, cb, tries, step] {
        cliListAsync(50, ctx, [this, uuid, cwd, firstText, before, ctx, cb, tries, step](
                                   const QVector<CliSession> &list) {
            CliSession pick;
            if (pickFresh(list, before, firstText, &pick)) {
                cb(applyBind(uuid, cwd, firstText, pick));
                return;
            }
            if (++*tries >= 3) { cb(QString()); return; }
            QTimer::singleShot(1200, ctx, [step] { (*step)(); });
        });
    };
    (*step)();
}

void SessionRegistry::touch(const QString &uuid, const QString &mode) {
    if (RegEntry *e = findPtr(uuid)) {
        e->lastActive = QDateTime::currentDateTime().toString(Qt::ISODate);
        if (!mode.isEmpty()) e->mode = mode;
        save();
        emit changed();
        return;
    }
    RegEntry e;
    e.uuid = uuid;
    e.created = e.lastActive = QDateTime::currentDateTime().toString(Qt::ISODate);
    e.mode = mode;
    m_entries.prepend(e);
    save();
    emit changed();
}

bool SessionRegistry::setCwd(const QString &uuid, const QString &cwd) {
    RegEntry *e = findPtr(uuid);
    if (!e || cwd.isEmpty() || e->cwd == cwd) return false;
    e->cwd = cwd;
    save();
    return true;
}

bool SessionRegistry::setTitle(const QString &uuid, const QString &title) {
    // 只落本地。服务端同步由 ChatBridge::renameSessionTo 负责：
    // 那边要区分 not_found（云端已删，是事实）和真正的失败（网络/权限），
    // 混在这里会让“改不了服务端就别改本地”把用户刚起的名字丢掉。
    RegEntry *e = findPtr(uuid);
    if (!e) return false;
    e->title = title;
    save();
    emit changed();
    return true;
}

int SessionRegistry::applyServerMeta(const QVector<SrvSession> &list) {
    if (list.isEmpty()) return 0;
    const QString now = QDateTime::currentDateTime().toString(Qt::ISODate);
    int n = 0;
    for (const SrvSession &s : list) {
        if (s.uuid.isEmpty()) continue;
        if (isHidden(s.uuid)) continue;   // 本地藏起来的，别再补回来
        if (RegEntry *e = findPtr(s.uuid)) {
            bool dirty = false;
            // 标题只补空：用户可能刚把名字改过，服务端那份还是首句截断。
            if (e->title.isEmpty() && !s.title.isEmpty()) { e->title = s.title; dirty = true; }
            if (e->cwd.isEmpty() && !s.cwd.isEmpty()) { e->cwd = s.cwd; dirty = true; }
            if (dirty) ++n;
            continue;
        }
        // 登记簿里没有、服务端有：多半是在别处（CLI / 豆包）建的会话，补一行，能点开。
        if (s.title.isEmpty()) continue;
        RegEntry ne;
        ne.uuid = s.uuid;
        ne.title = s.title;
        ne.cwd = s.cwd;
        // 时间戳必须换算成本地时间：服务端给 UTC（带 Z），本地记录都是本地 ISO，
        // 直接混排会让"今天/昨天"分组和关窗后接回哪条都错 8 小时。
        QString ts = now;
        if (!s.updatedAt.isEmpty()) {
            const QDateTime d = QDateTime::fromString(s.updatedAt, Qt::ISODate);
            if (d.isValid()) ts = d.toLocalTime().toString(Qt::ISODate);
        }
        ne.created = ne.lastActive = ts;
        m_entries.append(ne);
        ++n;
    }
    if (n) { save(); emit changed(); }
    return n;
}

int SessionRegistry::pruneGhosts(const QStringList &keep) {
    int n = 0;
    for (int i = m_entries.size() - 1; i >= 0; --i) {
        const RegEntry &e = m_entries.at(i);
        if (e.uuid.isEmpty() || keep.contains(e.uuid)) continue;
        if (!e.title.isEmpty() || !e.cli.isEmpty()) continue;
        // 有转录就说明真跑过，留着（用户可能正指望它接回去）。
        if (QFile::exists(histDir() + "/" + e.uuid + ".jsonl")) continue;
        m_entries.removeAt(i);
        ++n;
    }
    if (n) { save(); emit changed(); }
    return n;
}

bool SessionRegistry::setDead(const QString &uuid, bool dead) {
    RegEntry *e = findPtr(uuid);
    if (!e || e->dead == dead) return false;
    e->dead = dead;
    save();
    emit changed();
    return true;
}

int SessionRegistry::syncDeadFromServer(const QStringList &serverIds, QStringList *deadNow) {
    if (serverIds.isEmpty()) return 0;   // 列表拿不到就别乱标，宁可保持现状
    // --list 是有条数上限的（这台机器上实测 25 条）。比列表里最老的 id 还小，
    // 说明它压根不在这次窗口里，缺席不能当"已删"——否则会话一多，
    // 老记录会被整批误判，而下一步就是被清走。
    qint64 floorId = 0;
    bool hasFloor = false;
    for (const QString &s : serverIds) {
        // 只认长 id（16 位以上的会话 id）。列表里混着 12 位的旧式 id，
        // 把它算进下限会把门槛拉到极低，窗口判定等于失效。
        if (s.size() < 14) continue;
        bool ok = false;
        const qint64 v = s.toLongLong(&ok);
        if (!ok) continue;
        if (!hasFloor || v < floorId) { floorId = v; hasFloor = true; }
    }
    if (!hasFloor) return 0;   // 一条可信窗口都拿不到，这次不判死
    int n = 0;
    for (RegEntry &e : m_entries) {
        if (e.cli.isEmpty()) continue;
        bool ok = false;
        const qint64 v = e.cli.toLongLong(&ok);
        if (hasFloor && ok && v < floorId) continue;   // 窗口之外，判不了，保持原样
        const bool alive = serverIds.contains(e.cli);
        if (!alive && deadNow && !deadNow->contains(e.uuid)) *deadNow << e.uuid;
        if (alive == !e.dead) continue;
        e.dead = !alive;
        ++n;
    }
    if (n) { save(); emit changed(); }
    return n;
}

int SessionRegistry::reapDead(const QStringList &uuids) {
    if (uuids.isEmpty()) return 0;
    int n = 0;
    const QString logPath = QFileInfo(regPath()).absolutePath()
        + QStringLiteral("/reaped.jsonl");
    for (const QString &uuid : uuids) {
        RegEntry *e = findPtr(uuid);
        if (!e) continue;
        // 本地还有转录就留着文件，只把记录移出侧栏：转录是这类会话唯一的存底。
        const bool hasTx = QFile::exists(histDir() + "/" + uuid + ".jsonl");
        QFile log(logPath);
        if (log.open(QIODevice::Append)) {
            QJsonObject o{{"ts", QDateTime::currentDateTime().toString(Qt::ISODate)},
                          {"uuid", uuid}, {"cli", e->cli}, {"title", e->title},
                          {"keptTranscript", hasTx}};
            log.write(QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n');
            log.close();
        }
        if (!m_hidden.contains(uuid)) m_hidden << uuid;   // 服务端列表别再补回来
        for (int i = 0; i < m_entries.size(); ++i) {
            if (m_entries.at(i).uuid != uuid) continue;
            m_entries.removeAt(i);
            ++n;
            break;
        }
    }
    if (n) { save(); emit changed(); }
    return n;
}

void SessionRegistry::hide(const QString &uuid) {
    if (uuid.isEmpty()) return;
    if (!m_hidden.contains(uuid)) m_hidden << uuid;
    save();
}

bool SessionRegistry::forget(const QString &uuid, bool deleteOnServer) {
    RegEntry *e = findPtr(uuid);
    if (!e) return false;
    if (deleteOnServer && !e->cli.isEmpty()) {
        if (!cliDelete(e->cli)) return false;
    }
    const QString cli = e->cli;
    for (int i = 0; i < m_entries.size(); ++i) {
        if (m_entries[i].uuid == uuid) { m_entries.removeAt(i); break; }
    }
    // 本地转录一并清掉，避免 --resume 回放出已删除的会话
    if (!cli.isEmpty()) QFile::remove(histDir() + "/" + cli + ".jsonl");
    QFile::remove(histDir() + "/" + uuid + ".jsonl");
    save();
    emit changed();
    return true;
}
