// baozi_ask.h —— Baozi 作为 Ask 渲染器的客户端
//
// 只做两件事：把守持进程推来的卡片交给页面画，把页面里的选择原样回传。
// 作用域、去重、票据、审计全部在 askd 里，这里不复制任何一份判断逻辑。
#pragma once

#include <QJsonObject>
#include <QLocalSocket>
#include <QObject>
#include <QTimer>

class AskRenderer : public QObject {
    Q_OBJECT
public:
    explicit AskRenderer(QObject *parent = nullptr);

    // 页面调：回原始选择（JSON 字符串，字段与 askd 的 raw 一致）
    Q_INVOKABLE void answer(const QString &ticket, const QString &rawJson);
    // 页面调：人把卡片关了。不是作答，askd 会把票转待答箱
    Q_INVOKABLE void cancel(const QString &ticket, const QString &reason = QStringLiteral("dismiss"));
    Q_INVOKABLE QString status() const { return m_status; }
    Q_INVOKABLE QString askdVersion() const { return m_askdVersion; }

signals:
    void askIn(const QString &ticket, const QString &payloadJson, int deadlineMs);
    void askClosed(const QString &ticket);
    void statusChanged(const QString &status);

private:
    void ensureConnected();
    void send(const QJsonObject &o);
    void setStatus(const QString &s);
    static QString sockPath();

    QLocalSocket m_sock;
    QTimer m_ping;
    QTimer m_retry;
    QString m_status = QStringLiteral("init");
    QString m_askdVersion;
    bool m_registered = false;
    int m_backoff = 5000;   // 抢不到 primary 时逐次拉长重试，别每 5 秒空转刷日志
};