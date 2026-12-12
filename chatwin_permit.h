// chatwin_permit.h —— ChatWin 自己的权限记忆
//
// 与 ask-gateway 的 policy.json 严格分开：Ask 不在线时用户做的「以后都这样」，
// 不该在 Ask 恢复后静默变成全局规则。两份文件、两套语义、互不读写。
#pragma once
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QSaveFile>
#include <QStandardPaths>
#include <QString>

namespace cwperm {

static inline QString path() {
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) +
           QStringLiteral("/chatwin/permissions.json");
}

// 读盘出问题时留一句话给界面。空串表示正常。
// 用 inline 变量是因为这个头被多处包含，且调用点（lookup）没有返回值可以带错误。
static inline QString &lastError() {
    static QString s;
    return s;
}

static inline QJsonObject load() {
    QFile f(path());
    if (!f.open(QIODevice::ReadOnly)) return {};
    const QByteArray raw = f.readAll();
    f.close();
    if (raw.trimmed().isEmpty()) return {};
    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        // 只搬一次：lookup 会被高频调用，不能每次读失败都去 rename。
        static bool moved = false;
        const QString p = path();
        if (!moved) {
            moved = true;
            const QString bad = p + ".bad-"
                + QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss");
            if (QFile::rename(p, bad))
                lastError() = QStringLiteral("权限记忆损坏（%1），已备份为 %2。"
                                             "「以后都允许」的规则需要重新点一遍")
                                  .arg(pe.errorString(), QFileInfo(bad).fileName());
            else
                lastError() = QStringLiteral("权限记忆损坏（%1），且备份失败").arg(pe.errorString());
        }
        return {};
    }
    return doc.object();
}

static inline bool save(const QJsonObject &o) {
    const QString p = path();
    QDir().mkpath(QFileInfo(p).absolutePath());
    QSaveFile f(p);
    f.setDirectWriteFallback(true);
    if (!f.open(QIODevice::WriteOnly)) return false;
    f.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
    if (!f.commit()) return false;
    QFile::setPermissions(p, QFile::ReadOwner | QFile::WriteOwner);
    return true;
}

// key 由 kind 与命令/路径正文决定。参数不同就是不同操作，不做通配——
// 通配是 Ask 的职责，这里只承担"同一个东西别再问我第二遍"。
static inline QString key(const QString &kind, const QString &body) {
    QString b = body.trimmed();
    if (b.size() > 300) b = b.left(300);
    return kind + QLatin1Char('|') + b;
}

// 返回 "allow" / "reject" / 空串
static inline QString lookup(const QString &k) {
    const QJsonObject rules = load().value(QStringLiteral("rules")).toObject();
    if (!rules.contains(k)) return {};
    return rules.value(k).toObject().value(QStringLiteral("decision")).toString();
}

static inline bool remember(const QString &k, const QString &decision) {
    QJsonObject o = load();
    QJsonObject rules = o.value(QStringLiteral("rules")).toObject();
    QJsonObject e = rules.value(k).toObject();
    e[QStringLiteral("decision")] = decision;
    e[QStringLiteral("hits")] = e.value(QStringLiteral("hits")).toInt(0) + 1;
    e[QStringLiteral("ts")] = QString::number(QDateTime::currentSecsSinceEpoch());
    rules[k] = e;
    o[QStringLiteral("rules")] = rules;
    return save(o);
}

static inline bool forget(const QString &k) {
    QJsonObject o = load();
    QJsonObject rules = o.value(QStringLiteral("rules")).toObject();
    rules.remove(k);
    o[QStringLiteral("rules")] = rules;
    return save(o);
}

static inline int count() {
    return load().value(QStringLiteral("rules")).toObject().size();
}

}   // namespace cwperm