// chatwin_registry.h —— ACP 会话与服务端会话的登记簿
//
// 两套 ID 不相通：ACP 给 uuid（进程内句柄，重启后靠 session/load 接回），
// CLI 给数字串（服务端会话的真实标识，--list/--export/delete/rename 都吃这个）。
// 这里负责把两者绑在一起，并落盘到 ~/.local/share/chatwin/registry.json。
#pragma once

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>
#include <functional>

struct CliSession {
    QString id;      // 数字串
    QString title;   // 服务端记录的首句标题
};

// session/list 回来的一条：uuid 与服务端是同一个（实测 20 条全是 uuid），
// 但只覆盖最近 20 条，而 CLI --list 能拿 50 条 —— 所以只能用来"有则校准"，
// 绝不能用"不在列表里"判会话已删。
struct SrvSession {
    QString uuid;
    QString title;
    QString cwd;
    QString updatedAt;   // 服务端给的是 UTC（...Z），入库前转本地，别和本地 ISO 混着排序
};

struct RegEntry {
    QString uuid;
    QString cli;
    QString title;
    QString cwd;
    QString created;    // ISO
    QString lastActive; // ISO
    QString mode;
    bool dead = false;   // 服务端已经没有这条会话了（本地还留着记录）

    QJsonObject toJson() const;
    static RegEntry fromJson(const QJsonObject &o);
    bool isEmpty() const { return uuid.isEmpty(); }
};

class SessionRegistry : public QObject {
    Q_OBJECT
public:
    explicit SessionRegistry(QObject *parent = nullptr);

    // 路径与读写
    static QString regPath();
    static QString histDir();
    void reload();
    // 启动时读盘遇到的问题（损坏、被备份）。空串表示一切正常。
    // 上层必须把它显式告诉用户：登记簿读不出来时侧栏会变空，
    // 沉默地空着会被当成"我的会话全丢了"。
    QString loadIssue() const { return m_loadIssue; }
    QVector<RegEntry> entries() const { return m_entries; }
    RegEntry findUuid(const QString &uuid) const;

    // CLI 侧（同步调用，单次约 0.4~0.6 s，只在会话边界用）
    static QVector<CliSession> cliList(int limit = 50);
    static QStringList cliIds(int limit = 50);
    // 异步版本：--list 要走一次服务端往返，实测 25s，绝不能阻塞主线程。
    // ctx 既当 QProcess 的父对象，也当回调的生存期锚点（ctx 销毁后回调不再触发）。
    static void cliIdsAsync(int limit, QObject *ctx, std::function<void(const QStringList &)> cb);
    // 同上，但把标题也带回来：绑定要靠标题判是不是同一条会话。
    static void cliListAsync(int limit, QObject *ctx,
                             std::function<void(const QVector<CliSession> &)> cb);
    static bool cliRename(const QString &cliId, const QString &title, QString *err = nullptr);
    static bool cliDelete(const QString &cliId);

    // 绑定：首句落库后做快照差分，新冒出的那个数字 ID 就是这条 uuid 的另一半。
    // before 是会话开始前拍下的 id 集合；返回空串表示没绑上（会写 note 说明原因）。
    QString bind(const QString &uuid, const QString &cwd, const QString &firstText,
                 const QStringList &before);
    // 异步版：bound 之前不能卡主线程，--list 要走服务端往返，同步版会冻界面 1~4 秒。
    // cb 拿到 cli id（空串表示没绑上），回调在主线程执行。
    void bindAsync(const QString &uuid, const QString &cwd, const QString &firstText,
                   const QStringList &before, QObject *ctx,
                   std::function<void(const QString &)> cb);
    QString applyBind(const QString &uuid, const QString &cwd, const QString &firstText,
                      const struct CliSession &pick);

    void touch(const QString &uuid, const QString &mode = QString());
    bool setTitle(const QString &uuid, const QString &title);
    bool setCwd(const QString &uuid, const QString &cwd);   // 服务端回读到的真实目录，用来修正旧记录
    // 旁路校准：只补空缺（标题为空、cwd 为空）和登记新出现的 uuid，不覆盖用户改过的名字，
    // 也不因为"它没在列表里"就标记 dead（列表只有最近 20 条）。返回改动的条数。
    int applyServerMeta(const QVector<SrvSession> &list);
    // 清空壳：没有标题、没有 cli、也没有转录文件的记录，多半是测试或崩溃留下的。
    // cwd 不算"有内容"——ready 时顺手写过的目录，不代表这条会话真跑过。
    // keep 里的 uuid 一律不动（当前会话、后台还在跑的）。返回删除条数。
    int pruneGhosts(const QStringList &keep);
    // 本地隐藏：服务端删不掉的会话（session/list 有、CLI delete 不认 uuid）只从侧栏藏起来，
    // 记住 uuid，applyServerMeta 不再把它补回来。
    bool isHidden(const QString &uuid) const { return m_hidden.contains(uuid); }
    void hide(const QString &uuid);
    bool forget(const QString &uuid, bool deleteOnServer);
    bool setDead(const QString &uuid, bool dead);

    // 服务端存在性同步：把 --list 里没有的本地记录标成 dead，重新出现的清掉标记。
    // 只认“在不在”，不动标题——标题是用户可能刚改过的，服务端那份是旧的。
    // deadNow（可选）只收“这次确认已删”的 uuid：都在列表 id 区间内、
    // 却不在列表里。列表是有条数上限的，比下限还老的 id 判不了，一律不动。
    int syncDeadFromServer(const QStringList &serverIds, QStringList *deadNow = nullptr);

    // 把这次确认删掉的记录直接清走：本地还有转录的先留着不删（转录是唯一存底），
    // 但同样从侧栏移出并记住 uuid，免得服务端列表把它又补回来。
    // 移除前写一行 reaped.jsonl，事后还能查“那条去哪了”。返回移除条数。
    int reapDead(const QStringList &uuids);

signals:
    void changed();

private:
    void save();
    RegEntry *findPtr(const QString &uuid);

    QVector<RegEntry> m_entries;
    QStringList m_hidden;
    QString m_loadIssue;
};
