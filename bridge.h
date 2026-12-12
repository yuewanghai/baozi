// bridge.h —— QWebChannel 桥对象（单独成头，moc 不啃 .cpp 里的长 raw string）
#pragma once
#include <QDateTime>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QTimer>
#include <QApplication>
#include <QDebug>

extern QString g_answerPath;

class Bridge : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;

    Q_INVOKABLE void submit(const QString &json) {
        QJsonObject d = QJsonDocument::fromJson(json.toUtf8()).object();
        d["ts"] = QString::number(QDateTime::currentSecsSinceEpoch());
        d["bridge"] = "webchannel";
        QFile f(g_answerPath);
        if (!f.open(QIODevice::WriteOnly)) { qCritical() << "写答案失败"; return; }
        f.write(QJsonDocument(d).toJson(QJsonDocument::Indented));
        f.close();
        qInfo().noquote() << "ANSWER " << QJsonDocument(d).toJson(QJsonDocument::Compact);
        QTimer::singleShot(60, qApp, &QApplication::quit);
    }

    Q_INVOKABLE QString ping() { return "pong"; }
};
