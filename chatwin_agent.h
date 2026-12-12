// chatwin_agent.h —— 外部依赖路径的唯一解析入口
//
// 启动会话、--list / rename / delete、--doctor 必须共用这一个函数。
// 以前是四处各写一套：registry 写死 /usr/local/bin/doubao，启动走 PATH 兜底，
// doctor 又走第三套。结果就是 doubao 装在用户目录时，会话能跑、会话列表永远空，
// 而诊断全绿——最糟的一种分叉。
#pragma once
#include <QFile>
#include <QStandardPaths>
#include <QString>
#include <unistd.h>

// 顺序：CHATWIN_DOUBAO → PATH → /usr/local/bin/doubao → ~/.local/bin/doubao
static inline QString agentBin() {
    const QString env = qEnvironmentVariable("CHATWIN_DOUBAO");
    if (!env.isEmpty() && QFile::exists(env)) return env;
    QString p = QStandardPaths::findExecutable(QStringLiteral("doubao"));
    if (!p.isEmpty()) return p;
    const QStringList cands{
        QStringLiteral("/usr/local/bin/doubao"),
        QStandardPaths::writableLocation(QStandardPaths::HomeLocation) + QStringLiteral("/.local/bin/doubao"),
    };
    for (const QString &c : cands)
        if (QFile::exists(c)) return c;
    return {};
}

// askd 的 socket：ASKD_SOCK 覆盖 > XDG_RUNTIME_DIR > /run/user/<uid>。
// 与 ask-gateway 0.9.4 保持一致；写死 /run/user/1000 会在非默认 runtime dir
// 的会话里静默判成“Ask 不在线”，用户从界面上看不出原因。
static inline QString askdSockPath() {
    const QString s = qEnvironmentVariable("ASKD_SOCK");
    if (!s.isEmpty()) return s;
    const QString rt = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (!rt.isEmpty()) return rt + QStringLiteral("/askd.sock");
    return QStringLiteral("/run/user/%1/askd.sock").arg(static_cast<unsigned>(::getuid()));
}