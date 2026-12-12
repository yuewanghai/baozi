// chatwin_bridge.h —— 页面与 C++ 之间的 QWebChannel 桥
//
// 页面只调一组方法；所有回推都走一个 ev(json) 信号，页面按 t 字段分派。
// 会话管理（列表 / 接回 / 删除 / 模式）在这一层汇合：ACP 管运行时，CLI 管服务端记录。
#pragma once
#include <functional>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QPair>
#include <QStringList>
#include <QThread>

class QTimer;

// 转录预填的读盘 + 解析放到工作线程：切会话时主线程只负责把骨架画出来。
// 一个会话一个 loader，读完发 loaded，主线程再决定要不要用（期间可能已经切走）。
class TranscriptLoader : public QThread {
    Q_OBJECT
public:
    TranscriptLoader(QObject *parent, QString path, int limit = 400);
    QJsonArray items;              // 只有 run() 结束后才安全读
    QString path() const { return m_path; }

signals:
    void loaded(TranscriptLoader *self);

protected:
    void run() override;

private:
    QString m_path;
    int m_limit;
};

class AcpClient;
class SessionRegistry;

class ChatBridge : public QObject {
    Q_OBJECT
public:
    explicit ChatBridge(AcpClient *acp, SessionRegistry *reg, QObject *parent = nullptr);

    // 对话
    Q_INVOKABLE void userSend(const QString &text);
    Q_INVOKABLE void userInterrupt(const QString &text);
    Q_INVOKABLE void stop();
    Q_INVOKABLE void interrupt();               // 打断本轮，队列保留
    Q_INVOKABLE void sendNow(const QString &text);   // 立即打断并发出这条
    Q_INVOKABLE void dropQueued(int index);     // 撤掉队列里的一条
    Q_INVOKABLE void permAnswer(const QString &rid, const QString &decision);
    // 真提权：ACP 子进程在 NoNewPrivs 沙箱里永远提不了权，所以这一类命令只能由
    // ChatWin 自己在宿主机上跑。单条、用户点击才触发、不记忆、不批量。
    Q_INVOKABLE void elevateRun(const QString &rid, const QString &cmd);

    // 会话管理
    Q_INVOKABLE void refreshSessions();
    Q_INVOKABLE void newSession();
    Q_INVOKABLE void openSession(const QString &uuid);
    // 忙碌期点到别的会话时，页面给的是二选一；用户选“打断并切过去”走这里。
    // 只有这一条路径允许主动放弃当前一轮，别的地方仍然默认拒绝。
    Q_INVOKABLE void switchNow(const QString &uuid, const QString &cwd);
    // 关窗守卫要问一句：这一轮是不是还在跑
    bool busy() const;
    Q_INVOKABLE QString currentSession() const { return m_current; }   // 供脚本/页面确认当前挂的是哪条
    Q_INVOKABLE void deleteSession(const QString &uuid);
    Q_INVOKABLE void renameSessionTo(const QString &uuid, const QString &title); // 改名：页面给输入框，这里落盘 + 同步服务端
    Q_INVOKABLE void copyText(const QString &text);        // 代码块“复制”走系统剪贴板
    // 产物预览：候选路径由页面从回答里提取，这里负责“是不是真有这个文件、在不在本会话目录里”
    Q_INVOKABLE QString probeFiles(const QString &jsonPaths);
    Q_INVOKABLE void openPreview(const QString &path);
    void setPreviewOpener(std::function<bool(const QString &)> f) { m_openPreview = std::move(f); }
    // 右侧预览面板：开合由页面按钮驱动，状态回推给页面点亮按钮
    void setPanelHooks(std::function<void()> toggle, std::function<bool()> isOpen) {
        m_panelToggle = std::move(toggle); m_panelIsOpen = std::move(isOpen); }
    Q_INVOKABLE bool panelToggle();
    Q_INVOKABLE bool panelSideOpen();
    Q_INVOKABLE void setMode(const QString &mode);
    Q_INVOKABLE void setConfig(const QString &configId, const QString &value);
    // 界面自己的偏好（侧栏折叠、上次缩放等）：只认 chatwin_ 前缀，别让页面改到别的键
    Q_INVOKABLE QString uiPref(const QString &key);
    Q_INVOKABLE void setUiPref(const QString &key, const QString &value);

    // 工作空间（cwd）
    Q_INVOKABLE void newSessionAt(const QString &cwd);          // 以这个目录开新会话
    Q_INVOKABLE void openSessionAt(const QString &uuid, const QString &cwd); // 用指定目录接回
    Q_INVOKABLE void setDefaultCwd(const QString &cwd);         // 只改默认，不动当前会话
    Q_INVOKABLE QString pickDir(const QString &start);          // 系统目录选择框
    // 导入文件：只返回选中文件的路径（JSON 数组），由页面插进输入框。
    // 不做上传——ACP prompt 目前只有 text 块，把路径交给模型让它自己读，
    // 比假装“已上传”诚实，读不读得到由权限卡回答。
    Q_INVOKABLE QString pickFiles();

    void push(const QJsonObject &ev);
    void flushStream();       // 把攒着的正文（chunk/thought）作为一条推出去
    void pushNow(const QJsonObject &ev);   // 真正的投递，不做合并
    void setAutoAllow(bool on) { m_autoAllow = on; }
    void setLogPath(const QString &p) { m_logPath = p; }
    void setReplay(const QJsonArray &a) { m_replay = a; }
    Q_INVOKABLE QString replay() const;
    void setCwd(const QString &cwd) { m_cwd = cwd; }
    void setHistDir(const QString &d) { m_histDir = d; }
    // 本次会话的决策通道：ask（经 Ask）或 local（本地询问）。只读，供页面标注来源。
    void setTransport(const QString &t) { m_transport = t; }
    Q_INVOKABLE QString transport() const { return m_transport; }
    // 页面挂载时问一次：事件推送拿不到“启动前的状态”，--autoallow 得能被看见
    Q_INVOKABLE bool autoAllow() const { return m_autoAllow; }
    // 权限台账：能授予却不能撤，等于只有半个开关
    Q_INVOKABLE QString permRules() const;          // JSON 数组 [{key,decision,hits,ts}]
    Q_INVOKABLE QString l3Receipts() const;         // 最近 L3 放行回执（JSON 数组，新的在前）
    Q_INVOKABLE bool permForget(const QString &key); // 撤掉一条，落盘返回是否成功

    void note(const QString &text);   // 启动期/外部代码往对话流里塞一条提示
    // 本地状态文件（登记簿 / 权限记忆）读盘出问题时，把原因摆到对话流里。
    // 这两份文件读失败以前是静默返回空，用户看到的是"会话全没了""规则全忘了"。
    // 页面就绪后调用一次；没有问题时什么也不发。
    void announceStoreIssues();
    // 每会话一个 AcpClient 常驻：切走不杀进程，切回就不用重走 initialize+session/load。
    // 关窗/退出时统一收摊（QProcess 随窗口析构会漏孤儿）。
    void shutdownAll();
    ~ChatBridge() override;

signals:
    void ev(const QString &json);
    void userSent();

private:
    void flushQueue();
    void pushQueue();
    QJsonArray queueItems() const;
    void emitSessions();
    void doBind();                                          // 排进延迟绑定队列（不再当场执行）
    void scheduleBind(const QString &uuid, const QString &cwd, const QString &firstText);
    void pumpBind();                                        // 空闲时才跑一条绑定，单飞
    void syncServerMeta();                                  // session/list 旁路校准
    void pruneGhostsSoon();                                 // 清掉无标题无 cwd 无转录的空壳
    void registerCurrent(const QString &firstText);          // 首句才登记这一行，空会话不占位
    void pushDir();
    void rememberDir(const QString &path);
    QString defaultCwd() const;
    void loadModelMeta();
    QJsonObject cfgEvent(const QJsonArray &opts) const;
    void runPendingSwitch();   // 打断确认落地后，真正执行那次切换

    // —— 进程池 ——
    void attachClient(AcpClient *c);       // 信号只接一次；非活动实例的信号一律丢弃
    AcpClient *spawnClient();              // 新建实例并接线
    void activate(AcpClient *c);           // 设为当前活动实例
    void parkActive(bool dirty = true);    // 当前实例按 sid 归档进池；没发过话的会话不值得占一个进程
    void trimPool();                       // 超上限时回收最久未用且空闲的
    void touchLru(const QString &sid);

    // —— 后台会话 ——
    // 切走时不打断：那条会话继续在自己的进程里跑，事件只落转录，不推 UI。
    // 侧栏靠 run/unread 两个点告诉用户“它还在跑”“跑完了没看”。
    struct BgState { bool running = false; bool unread = false; bool waiting = false; };
    QHash<QString, BgState> m_bg;
    QHash<QString, QString> m_permSid;   // rid -> sid，后台权限请求要等切回去再问
    QHash<QString, QString> m_firstBySid;   // sid -> 首句，后台结束时用它绑服务端 id
    void pushBgState(const QString &sid);
    void appendTranscript(const QString &sid, const QJsonObject &e);
    // 转录批量落盘：流式期间每秒几十个 chunk，逐个 open/write/close 会把主线程拖慢。
    // 先攒进内存，50ms 或 64KB 冲一次。
    void flushTranscript(const QString &sid);
    void flushAllTranscripts();
    QHash<QString, QByteArray> m_txBuf;
    QList<TranscriptLoader *> m_loaders;   // 在跑的转录 loader，析构时要等它们收工
    QString m_pendingPreload;              // 还没等到服务端回放的那条会话
    QTimer *m_txTimer = nullptr;
    // 流式正文合并：16ms 窗口内攒成一条再推，别的类型先冲刷保证顺序
    QString m_streamBuf;
    QString m_streamKind;
    QTimer *m_streamTimer = nullptr;
    int m_streamIn = 0;     // 收到多少条 chunk/thought
    int m_streamOut = 0;    // 实际推了多少条
    QString transcriptPathFor(const QString &sid) const;
    void replayPendingPerms(const QString &sid);

    AcpClient *m_acp;                      // 当前活动实例
    QHash<QString, AcpClient *> m_pool;    // sid -> 停放中的实例
    QStringList m_lru;                     // 最近使用在前
    int m_poolMax = 6;                     // 常驻上限（含当前活动）；CHATWIN_POOL 可覆盖
    SessionRegistry *m_reg;
    QStringList m_queue;
    QString m_pendingAfterCancel;   // 打断后要补发的那条
    // 忙碌期“打断并切过去”：打断请求发出去后，真正的切换在 turnDone 里做。
    // 和 m_pendingAfterCancel 互斥——一个是补发一条，一个是换一个会话。
    QString m_pendingSwitch;        // 目标 uuid；空且 m_pendingNewSession 为真表示新会话
    QString m_pendingSwitchCwd;
    bool m_pendingNewSession = false;
    bool m_cancelling = false;
    QTimer *m_cancelWatch = nullptr;   // 打断发出去后若迟迟没有 turnDone，把界面解锁
    bool m_autoAllow = false;
    QString m_logPath;
    QJsonArray m_replay;
    QHash<QString, QString> m_cmdById;
    QHash<QString, QJsonObject> m_permById;
    QHash<QString, QString> m_permLevel;   // rid -> L1/L2/L3，用于事后回执   // 未决权限请求：rid -> 原始 params（含 options）
    QString m_transport = QStringLiteral("ask");   // ask / local，用于面板上的来源标注
    QString m_cwd;
    QString m_histDir;
    std::function<bool(const QString &)> m_openPreview;
    std::function<void()> m_panelToggle;
    std::function<bool()> m_panelIsOpen;
    bool m_hasMsgs = false;   // 本会话是否已经发过话：决定工作空间是可选还是只读
    bool m_dirty = false;     // 本会话是否真的发过 prompt：空会话不需要常驻进程

    // 模型下拉的“真数据”补充：ACP 只给 name/value，档位与默认标记要从 CLI 取一次。
    QJsonObject m_modelMeta;        // { "<id>": {"e":[...], "d":1} }
    QJsonArray m_lastCfg;           // 最近一次 configOptions，meta 到位后补发
    QString m_modelLast;            // 本机最后一次主动选择的模型（跨会话记忆）

    // 绑定状态：首句发出去后拍快照差，只在第一轮结束时做一次
    QStringList m_snapshot;        // ready 时的 CLI 会话 id 集合
    QString m_current;             // 当前 ACP uuid
    QString m_firstText;
    bool m_snapshotReady = false;   // 会话列表快照是否已经异步取回

    // 绑定从"交互路径"挪到这里：不阻塞、不重试到用户面前、失败不弹提示。
    // 两套 ID 确实不通（CLI 数字串 vs ACP uuid，实测 50 条与 20 条零交集），
    // 所以绑定仍要做，但它是"补一条元数据"，不是"这条会话能不能用"的前提。
    QStringList m_bindQueue;                              // 待绑定的 uuid，先进先出
    QHash<QString, QPair<QString, QString>> m_bindMeta;   // uuid -> (cwd, 首句)
    QTimer *m_bindPump = nullptr;
    bool m_bindRunning = false;
    // session/list 旁路：只补标题与 cwd，不用它判死（它只回最近 20 条）
    QTimer *m_srvTimer = nullptr;
    bool m_srvBusy = false;
    bool m_storeAnnounced = false;   // 状态文件问题只报一次
};
