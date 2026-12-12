// chatwin_acp.h —— 内嵌 ACP 客户端（stdio JSON-RPC 行协议）
//
// 只做 P1 需要的事：initialize / session/new / session/prompt / session/cancel
// 以及把 session/update 与 session/request_permission 转成 Qt 信号。
#pragma once
#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QProcess>
#include <QString>
#include <functional>

class AcpClient : public QObject {
    Q_OBJECT
public:
    explicit AcpClient(QObject *parent = nullptr);

    void start(const QString &cwd, const QString &resumeSid = QString());
    void restartWith(const QString &sid, const QString &cwd = QString());   // 换到另一条服务端会话（cwd 用该会话记录的）
    void prompt(const QString &text);
    void cancelTurn();
    // 关窗时用：先让子进程有机会自己退，退不掉再杀。直接随窗口析构会被 Qt
    // 警告 "QProcess: Destroyed while process is still running"，也可能留下孤儿。
    void shutdown();
    // 统一的应答入口：optionId 取自服务端 options 里的某一档（allow_once /
    // allow_always / reject_once / reject_always）。空串表示取消整个请求。
    // 旧签名把拒绝实现成 outcome=cancelled，语义上等于"用户中断了这轮"，
    // 比 reject_once 重得多，会把会话带偏，所以这里不再留旧路径。
    void answerPermission(qint64 id, const QString &optionId);
    void answerCancel(qint64 id);
    void setMode(const QString &modeId);
    void setConfig(const QString &configId, const QString &value);   // model / effort

    // 旁路用的扩展请求（目前只有 session/list）：不参与会话状态机，失败也不打扰用户。
    // 实测一次 1.0~1.5 秒，只能异步；ctx 销毁后回调不再触发，超时 15 秒。
    void listSessions(QObject *ctx, std::function<void(bool, const QJsonObject &)> cb);

    bool busy() const { return m_busy; }
    QString sessionId() const { return m_sid; }
    QString cwd() const { return m_cwd; }
    // 子进程 pid：权限卡要判断"这条 sudo 在这条通道里到底提不提得动"，
    // 得看真正执行命令的那个进程的 NoNewPrivs，而不是界面进程的。
    qint64 childPid() const { return m_proc.processId(); }
    QString mode() const { return m_mode; }
    // 进程池用：进程还活着才值得复用，否则宁可重起
    bool alive() const;
    // 停放中的实例拿不到 configChanged/modeChanged 的补发，切回来时直接读现值
    QJsonArray configOptions() const { return m_cfg; }
    QJsonArray modes() const { return m_modesAvail; }
    bool viaAsk() const { return m_viaAsk; }

signals:
    void ready(const QString &sid, const QString &cwd);
    void modeChanged(const QString &current, const QJsonArray &available);
    void configChanged(const QJsonArray &options);   // configOptions 原样透传（模型、强度、权限）
    void chunk(const QString &text);
    void thought(const QString &text);
    void toolCall(const QJsonObject &o);      // sessionUpdate=tool_call
    void toolUpdate(const QJsonObject &o);    // sessionUpdate=tool_call_update
    void permission(qint64 id, const QJsonObject &o);
    // 本次会话的决策通道：ask（经 acp-ask-proxy 转 Ask）/ local（自己应答）。
    // 启动时定一次，整场不变，供界面标注来源。
    void transportChanged(const QString &t);
    void turnDone(const QString &reason);     // end_turn / cancelled / error
    // 这条 prompt 根本没进管道（进程已死）。bridge 靠它把消息放回队列，
    // 否则 send() 静默 return，用户那条话就凭空消失了。
    void promptFailed(const QString &text);
    void note(const QString &text);           // 非致命提示（busy、错误码等）

private slots:
    void onRead();
    void onErr();
    void onProcFinished(int code, int status);

private:
    void send(const QJsonObject &o);
    // 会话没建起来时的补建入口：session/load 失败（-32002）和"没会话就发送"
    // 两条路都走它，内部保证同一时间只有一个 session/new 在飞。
    void sendSessionNew();
    void handle(const QJsonObject &m);
    void handleUpdate(const QJsonObject &u);

    QProcess m_proc;
    QByteArray m_buf;
    QHash<qint64, QString> m_pending;   // id -> method
    QHash<qint64, std::function<void(bool, const QJsonObject &)>> m_cbs;   // 旁路请求的回调
    qint64 m_next = 1;
    QString m_sid;
    QString m_cwd;
    QString m_resume;      // 非空则用 session/load 接回，而不是 session/new
    QString m_mode;        // default / auto / plan / bypass_permissions
    QJsonArray m_modesAvail;
    QJsonArray m_cfg;       // session 的 configOptions：_permissions / model / effort
    bool m_busy = false;
    bool m_restarting = false;   // 主动重启进程时，退出事件不算异常
    bool m_reconnectTried = false;  // 一次崩溃只自动接回一次，避免死循环重启
    bool m_viaAsk = false;       // 本次会话是否经 Ask
    qint64 m_promptId = -1;
    // 会话没就绪时被挡下的那句话：session/new 一回来就补发，不让用户重敲
    QString m_pendingPrompt;
    bool m_recoverTried = false;  // 一次 prompt 只自动补建一次会话，避免死循环
    bool m_initialized = false;   // initialize 是否已经握手完成（没过握手发 session/new 会被拒）
};
