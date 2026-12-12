// config.h —— Baozi 的本地配置（~/.config/baozi/config.json）
// 读：新文件优先，缺的键回退到 ask-gateway 的 config.json（早期版本把几何、
//     模型、主题都写在那份共享文件里，主题/装饰也由 Ask 那边维护）。
// 写：只写自己的文件，不再往 Ask 的配置里塞键。
#pragma once
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QStandardPaths>
#include <QString>

static inline QString cfgPath() {
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) + "/baozi/config.json";
}

static inline QString cfgLegacyPath() {
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) + "/ask-gateway/config.json";
}

static inline QJsonObject cfgReadFile(const QString &p) {
    QFile f(p);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}

static inline QJsonObject cfgLoad() {
    QJsonObject o = cfgReadFile(cfgLegacyPath());  // 兜底，只读不写
    const QJsonObject own = cfgReadFile(cfgPath());
    for (auto it = own.constBegin(); it != own.constEnd(); ++it) o[it.key()] = it.value();
    return o;
}

static inline bool cfgSave(const QJsonObject &o) {
    const QString p = cfgPath();
    QDir().mkpath(QFileInfo(p).absolutePath());
    QFile f(p);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    f.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
    f.close();
    QFile::setPermissions(p, QFile::ReadOwner | QFile::WriteOwner);
    return true;
}

static inline QJsonValue cfgGet(const QString &key, const QJsonValue &def = {}) {
    const QJsonObject o = cfgLoad();
    return o.contains(key) ? o.value(key) : def;
}

static inline void cfgSet(const QString &key, const QJsonValue &v) {
    // 只在新文件上改，避免把 Ask 那份整块读进来再写回去
    QJsonObject o = cfgReadFile(cfgPath());
    o[key] = v;
    cfgSave(o);
}