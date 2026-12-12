#include "baozi_ask.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QDebug>
#include <QJsonArray>
#include <unistd.h>

#ifndef BAOZI_VERSION
#define BAOZI_VERSION "0.0.0"
#endif

AskRenderer::AskRenderer(QObject *parent) : QObject(parent) {
    m_ping.setInterval(10000);
    connect(&m_ping, &QTimer::timeout, this, [this] {
        if (m_sock.state() == QLocalSocket::ConnectedState)
            send(QJsonObject{{"op", "renderer.ping"}});
    });

    m_retry.setInterval(5000);
    connect(&m_retry, &QTimer::timeout, this, [this] { ensureConnected(); });

    connect(&m_sock, &QLocalSocket::connected, this, [this] {
        // 版本区间 + 能力声明：对方不认识就拒绝注册，我们退回自己的空状态，不硬画
        send(QJsonObject{{"op", "renderer.hello"},
                         {"client", "baozi"},
                         {"version", BAOZI_VERSION},
                         {"pid", double(QCoreApplication::applicationPid())},
                         {"proto_min", 1},
                         {"proto_max", 1},
                         {"caps", QJsonArray{"choice_cards", "multi_list", "form",
                                             "scorecard", "diff", "compare", "table",
                                             "text", "markdown"}},
                         {"visible", true}});
        m_ping.start();
    });

    connect(&m_sock, &QLocalSocket::disconnected, this, [this] {
        m_registered = false;
        m_ping.stop();
        setStatus(QStringLiteral("offline"));
        // 被别的宿主占着的时候，askd 会在回 busy 之后断开这条连接；对端每 5 秒问一次
        // 只会把日志刷满。连接本来就不稳，这里也逐次拉长间隔，成功注册才回到 5 秒。
        m_backoff = qMin(m_backoff * 2, 60000);
        m_retry.setInterval(m_backoff);
        m_retry.start();
    });

    connect(&m_sock, &QLocalSocket::errorOccurred, this,
            [this](QLocalSocket::LocalSocketError) {
                if (m_sock.state() != QLocalSocket::ConnectedState) {
                    m_registered = false;
                    setStatus(QStringLiteral("offline"));
                    m_backoff = qMin(m_backoff * 2, 60000);
                    m_retry.setInterval(m_backoff);
                    m_retry.start();
                }
            });

    connect(&m_sock, &QLocalSocket::readyRead, this, [this] {
        while (m_sock.canReadLine()) {
            const QJsonObject m = QJsonDocument::fromJson(m_sock.readLine()).object();
            const QString st = m.value("status").toString();
            const QString ev = m.value("event").toString();
            if (ev == "ask") {
                const QString tk = m.value("ticket").toString();
                const QJsonObject payload = m.value("payload").toObject();
                const int dl = m.value("deadline_ms").toInt(90000);
                if (!m_registered) {           // 有的实现只在首包里回 role，这里以能否收到 ask 为准
                    m_registered = true;
                    setStatus(QStringLiteral("ready"));
                }
                emit askIn(tk, QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact)), dl);
            } else if (ev == "close") {
                emit askClosed(m.value("ticket").toString());
            } else if (st == "ok" && m.contains("role")) {
                m_registered = true;
                m_backoff = 5000;
                m_retry.setInterval(m_backoff);
                m_retry.stop();
                m_askdVersion = m.value("askd_version").toString();
                setStatus(QStringLiteral("ready"));
            } else if (st == "busy") {
                // 另一个宿主已经在画卡（常见于开了第二个窗口）。不抢，但也不能每 5 秒问一次：
                // 退避到 1 分钟一轮，等它退出再接管。
                m_registered = false;
                setStatus(QStringLiteral("busy"));
                m_backoff = qMin(m_backoff * 2, 60000);
                m_retry.setInterval(m_backoff);
                m_retry.start();
            } else if (st == "error") {
                qWarning().noquote() << "ASK 渲染器注册失败：" << m.value("code").toString()
                                     << m.value("note").toString();
                setStatus(QStringLiteral("error"));
                m_backoff = qMin(m_backoff * 2, 60000);
                m_retry.setInterval(m_backoff);
                m_retry.start();
            }
        }
    });

    ensureConnected();
}

QString AskRenderer::sockPath() {
    const QString rtd = QProcessEnvironment::systemEnvironment().value("XDG_RUNTIME_DIR");
    if (!rtd.isEmpty()) return rtd + "/askd.sock";
    return QStringLiteral("/run/user/%1/askd.sock").arg(static_cast<int>(getuid()));
}

void AskRenderer::ensureConnected() {
    if (m_sock.state() != QLocalSocket::UnconnectedState) return;
    const QString p = sockPath();
    if (!QFile::exists(p)) {          // askd 没装或没起：安静地待着，装上之后自动接上
        setStatus(QStringLiteral("no-daemon"));
        m_retry.start();
        return;
    }
    m_retry.stop();
    m_sock.connectToServer(p);
}

void AskRenderer::send(const QJsonObject &o) {
    if (m_sock.state() != QLocalSocket::ConnectedState) return;
    m_sock.write(QJsonDocument(o).toJson(QJsonDocument::Compact) + "\n");
    m_sock.flush();
}

void AskRenderer::setStatus(const QString &s) {
    if (m_status == s) return;
    m_status = s;
    emit statusChanged(s);
}

void AskRenderer::answer(const QString &ticket, const QString &rawJson) {
    QJsonObject raw = QJsonDocument::fromJson(rawJson.toUtf8()).object();
    if (raw.isEmpty()) raw = QJsonObject{{"choice", rawJson}};   // 容错：只给了个 id
    send(QJsonObject{{"op", "renderer.answer"}, {"ticket", ticket}, {"raw", raw}});
}

void AskRenderer::cancel(const QString &ticket, const QString &reason) {
    send(QJsonObject{{"op", "renderer.cancel"}, {"ticket", ticket}, {"reason", reason}});
}