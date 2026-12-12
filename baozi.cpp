// baozi —— ACP 会话窗（P1）
//
// 一个窗口 = 一个 ACP session。输入框在任务执行期间始终可用：
//   Enter / 发送     默认排队，本轮 end_turn 后自动发出
//   打断并发送       先 session/cancel，收到 cancelled 后补发
//   停止             清空队列并取消当前轮
// 工具调用先到 C++，只读的自动放行，其余渲染成权限卡等用户点。
//
// 用法：
//   baozi [--cwd DIR] [--title 名称] [--shot out.png] [--shot-delay ms]
#include <QApplication>
#include <QByteArray>
#include <QIcon>
#include <QPixmap>
#include <QDateTime>
#include <QFileInfo>
#include <QLocalSocket>
#include <unistd.h>

// 应用图标：编译期内嵌 128px PNG，不依赖安装路径下有没有图标文件
#include "baozi_agent.h"
#include "baozi_icon.h"
static QIcon appIcon() {
    const QByteArray raw = QByteArray::fromBase64(QByteArray(CW_ICON_B64));
    QPixmap pm;
    if (!pm.loadFromData(raw, "PNG")) return QIcon();
    return QIcon(pm);
}
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QStandardPaths>
#include <QCloseEvent>
#include <QDebug>
#include <memory>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QJsonObject>
#include <QLabel>
#include <QMouseEvent>
#include <QScreen>
#include <QHBoxLayout>
#include <QTimer>
#include <QPointer>
#include <QThread>
#include <QElapsedTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWebChannel>
#include <QWebEnginePage>
#include <QWebEngineView>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QContextMenuEvent>
#include <QWindow>
#include <QMessageBox>
#include <QPushButton>
#include <QSystemTrayIcon>
#include <QMenu>
#include <QAction>

#include "baozi_acp.h"
#include "baozi_bridge.h"
#include "baozi_ask.h"
#include "md_style.h"
#include "baozi_registry.h"
#include "config.h"
#include "baozi_preview.h"

// ---------- 主题 ----------
static QString themeVars(const QString &t) {
    if (t == "doubao-light")
        return "--bg:#ffffff;--side:#f7f8fa;--panel:#ffffff;--panel2:#f7f8fa;--line:#e9ebef;"
               "--txt:#1f2329;--dim:#8a919c;--acc:#4e6ef2;--accsoft:#eef1fe;"
               "--ok:#12a565;--warn:#e08a00;--bad:#d93b3b";
    if (t == "aurora")
        return "--bg:#0a0f1c;--panel:#121a2e;--panel2:#0e1524;--line:#22304c;"
               "--txt:#e8eeff;--dim:#8fa0c0;--acc:#6ea8ff;--ok:#3ddc97;--warn:#ffb45e;--bad:#ff6b7a";
    if (t == "cyber")
        return "--bg:#06060a;--panel:#0e0f18;--panel2:#080910;--line:#2a2440;"
               "--txt:#ece9ff;--dim:#8b86a8;--acc:#00e5ff;--ok:#3ddc97;--warn:#ff3ea5;--bad:#ff5c7a";
    if (t == "paper")
        return "--bg:#f6f3ec;--panel:#fffdf8;--panel2:#f2eee3;--line:#ddd6c8;"
               "--txt:#221f1a;--dim:#6f6a5f;--acc:#8a5a2b;--ok:#2f6b4f;--warn:#b8621f;--bad:#a3302c";
    // 未知主题名（例如早期版本写进配置的 graphite）回落到浅色。
    // 不要用一个过期字符串把整个界面拖进深色兜底——宁可退回默认，也不要莫名其妙变黑。
    return themeVars(QStringLiteral("doubao-light"));
}

static QString themeExtra(const QString &t) {
    if (t == "doubao-light")
        return "body{background:var(--bg)}";
    if (t == "aurora")
        return "body{background:radial-gradient(1200px 600px at 80% -10%,#152748 0%,var(--bg) 60%)}"
               "header{background:linear-gradient(90deg,#101a30,#0c1322)}"
               "footer{background:linear-gradient(180deg,#0d1524,#0a1120)}";
    if (t == "cyber")
        return "body{background-image:linear-gradient(rgba(0,229,255,.05) 1px,transparent 1px),"
               "linear-gradient(90deg,rgba(0,229,255,.05) 1px,transparent 1px);"
               "background-size:26px 26px,26px 26px;background-color:var(--bg)}";
    if (t == "paper")
        return "body{background:linear-gradient(180deg,#faf7f0,#f4efe4)}";
    return "";
}

struct Pal { QString bg, line, fg, acc; };
static Pal barPal(const QString &t) {
    if (t == "doubao-light") return {"#f7f8fa", "#e9ebef", "#1f2329", "#4e6ef2"};
    if (t == "aurora") return {"#101a33", "rgba(122,162,255,.28)", "#e8eeff", "#7aa6ff"};
    if (t == "cyber")  return {"#0d0e16", "#2a2440", "#ece9ff", "#00e5ff"};
    if (t == "paper")  return {"#efe9dc", "#ddd6c8", "#221f1a", "#8a5a2b"};
    return {"#14171e", "#2b313c", "#e7eaf0", "#5b8cff"};
}

// 右键在这里没有可用的原生动作（前进/后退/重载/复制链接），弹出只会打断阅读；
// 直接吃掉事件。Ctrl+C / Ctrl+A 仍是 WebEngine 自带的标准快捷键，不受影响。
// 窗口重新激活时补一次同步：定时器兜底，但真正需要新数据的是“切回来”那一刻
class ActivateSync : public QObject {
public:
    ActivateSync(QObject *parent, std::function<void()> f) : QObject(parent), m_f(std::move(f)) {}
protected:
    bool eventFilter(QObject *o, QEvent *e) override {
        if (e->type() == QEvent::WindowActivate) m_f();
        return QObject::eventFilter(o, e);
    }
private:
    std::function<void()> m_f;
};

class ChatView : public QWebEngineView {
public:
    using QWebEngineView::QWebEngineView;
    // 拖文件进窗口：ACP 的 prompt 只吃 text 块，所以这里只把本地路径交给页面，
    // 不假装上传。默认行为更糟——WebEngine 会把 file:// 当导航，整页被文件顶掉。
    void setPathSink(std::function<void(const QStringList &)> f) { m_sink = std::move(f); }
protected:
    void contextMenuEvent(QContextMenuEvent *e) override { if (e) e->accept(); }
    void dragEnterEvent(QDragEnterEvent *e) override {
        if (e && e->mimeData()->hasUrls()) { e->acceptProposedAction(); return; }
        QWebEngineView::dragEnterEvent(e);
    }
    void dragMoveEvent(QDragMoveEvent *e) override {
        if (e && e->mimeData()->hasUrls()) { e->acceptProposedAction(); return; }
        QWebEngineView::dragMoveEvent(e);
    }
    void dropEvent(QDropEvent *e) override {
        if (!e || !e->mimeData()->hasUrls()) { QWebEngineView::dropEvent(e); return; }
        QStringList paths;
        const QList<QUrl> urls = e->mimeData()->urls();
        for (const QUrl &u : urls)
            if (u.isLocalFile()) paths << u.toLocalFile();
        if (paths.isEmpty()) { QWebEngineView::dropEvent(e); return; }
        e->acceptProposedAction();
        if (m_sink) m_sink(paths);
    }
private:
    std::function<void(const QStringList &)> m_sink;
};

class TitleBar : public QWidget {
public:
    explicit TitleBar(const QString &title, const Pal &p, QWidget *parent = nullptr)
        : QWidget(parent), m_full(title) {
        setFixedHeight(36);
        setObjectName("bar");
        setStyleSheet(QString("QWidget#bar{background:%1;border-bottom:1px solid %2}"
                              "QLabel#ttl{color:%3;font-size:13px;font-weight:600}"
                              "QToolButton{color:%3;border:0;background:transparent;font-size:14px}"
                              "QToolButton:hover{color:%4}")
                          .arg(p.bg, p.line, p.fg, p.acc));
        auto *lay = new QHBoxLayout(this);
        lay->setContentsMargins(12, 0, 6, 0);
        lay->setSpacing(6);
        auto *t = new QLabel(this);
        t->setObjectName("ttl");
        t->setText(title);
        lay->addWidget(t, 1);
        auto *close = new QToolButton(this);
        close->setText(QString::fromUtf8("\u2715"));
        close->setFixedSize(26, 26);
        close->setCursor(Qt::PointingHandCursor);
        connect(close, &QToolButton::clicked, [this] { if (auto *w = window()) w->close(); });
        lay->addWidget(close, 0);
    }
protected:
    void mousePressEvent(QMouseEvent *e) override {
        if (e->button() == Qt::LeftButton)
            if (auto *h = window()->windowHandle()) h->startSystemMove();
    }
    void resizeEvent(QResizeEvent *) override {
        if (auto *lbl = findChild<QLabel *>("ttl"))
            lbl->setText(lbl->fontMetrics().elidedText(m_full, Qt::ElideRight, width() - 70));
    }
private:
    QString m_full;
};

// ---------- 页面 ----------

// CLI 依赖探测（P20）。只读：跑两条 CLI 命令，不写任何文件。
struct CliProbe { QString state, ver, user, err; };

static QString cliRun(const QString &bin, const QStringList &args, int ms, int *code, QString *err) {
    QProcess p;
    p.setProgram(bin);
    p.setArguments(args);
    p.start();
    if (!p.waitForStarted(ms)) { *code = -1; if (err) *err = p.errorString(); return QString(); }
    if (!p.waitForFinished(ms)) { p.kill(); p.waitForFinished(1000); *code = -2; return QString(); }
    *code = p.exitCode();
    if (err) *err = QString::fromUtf8(p.readAllStandardError());
    return QString::fromUtf8(p.readAllStandardOutput());
}

// 对外显示的品牌名。取"包子"——和豆包同族的面食，一眼能联想到它服务的对象，
// 又完全不落在对方商标上。内部标识（包名、~/.config/baozi、会话目录、
// 可执行文件名）全部保留 baozi：改显示名不该顺带把配置和历史会话弄丢。
#define BRAND_NAME "Baozi"

// agent 可执行文件：显式指定优先，其次 PATH，最后常见安装位置。
// 探测必须和真正启动会话时用同一个，否则 --doctor 绿、会话却起不来的情况会被漏掉。
static QString resolveDoubao() { return agentBin(); }

static CliProbe probeCli() {
    CliProbe r; r.state = QStringLiteral("missing");
    const QString path = resolveDoubao();
    if (path.isEmpty()) { r.err = QStringLiteral("找不到 doubao"); return r; }

    int code = -1;
    const QString out = cliRun(path, {QStringLiteral("--version")}, 5000, &code, &r.err);
    if (code != 0) {
        // 运行时缺失时 CLI 打印“已安装的运行时缺失或无效”并以 1 退出
        r.state = r.err.contains(QStringLiteral("运行时缺失"))
                      ? QStringLiteral("partial") : QStringLiteral("broken");
        return r;
    }
    r.ver = out.trimmed();

    int ac = -1;
    const QString aOut = cliRun(path, {QStringLiteral("auth"), QStringLiteral("status")},
                                 4000, &ac, &r.err);
    if (ac == 0) {
        r.state = QStringLiteral("authed");
        r.user = aOut.trimmed();
    } else if (ac == -2) {
        // 超时不等于未登录：auth status 每次都要联网校验一次账号，实测常超过 4s。
        // 回退到本地凭据探测：keys/ 下有 .key 就认为已登录，避免把慢网络误判成掉线。
        const QString keysDir = QDir::homePath() + QStringLiteral("/.local/share/doubao_cli/keys");
        const bool hasKey = !QDir(keysDir).entryList({QStringLiteral("*.key")}, QDir::Files).isEmpty();
        r.state = hasKey ? QStringLiteral("authed") : QStringLiteral("unauth");
        if (hasKey) r.user = QStringLiteral("本地凭据有效");
    } else {
        r.state = QStringLiteral("unauth");
    }
    return r;
}

// 真拉一次 ACP 通道。只看 --version 不够：版本号对、登录也在，
// 但 acp serve 起不来或者不回 initialize 的情况确实存在——旧版本、
// 被安全策略拦、跟代理配置打架，都会长成这个样子。
struct AcpProbe { bool ok = false; int ms = 0; QString err; };

static AcpProbe probeAcp(const QString &bin, int timeoutMs) {
    AcpProbe r;
    QProcess p;
    p.setProgram(bin);
    p.setArguments({QStringLiteral("acp"), QStringLiteral("serve"),
                    QStringLiteral("-C"), QDir::tempPath()});
    p.start();
    if (!p.waitForStarted(3000)) {
        r.err = QString::fromUtf8("进程起不来：%1").arg(p.errorString());
        return r;
    }
    QElapsedTimer t; t.start();
    const QJsonObject init{
        {"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"},
        {"params", QJsonObject{{"protocolVersion", 1},
                               {"clientCapabilities", QJsonObject{}},
                               {"clientInfo", QJsonObject{{"name", "baozi-probe"}, {"version", "1"}}}}}};
    p.write(QJsonDocument(init).toJson(QJsonDocument::Compact) + "\n");
    p.waitForBytesWritten(1000);

    QByteArray buf;
    while (t.elapsed() < timeoutMs) {
        if (p.state() == QProcess::NotRunning) break;
        if (!p.waitForReadyRead(200)) continue;
        buf += p.readAllStandardOutput();
        int idx;
        while ((idx = buf.indexOf('\n')) >= 0) {
            const QByteArray line = buf.left(idx).trimmed();
            buf.remove(0, idx + 1);
            if (line.isEmpty()) continue;
            const QJsonObject o = QJsonDocument::fromJson(line).object();
            if (!o.contains("result") && !o.contains("error")) continue;
            r.ms = int(t.elapsed());
            r.ok = o.contains("result");
            if (!r.ok)
                r.err = o.value("error").toObject().value("message")
                            .toString(QString::fromUtf8("initialize 返回错误"));
            p.kill(); p.waitForFinished(500);
            return r;
        }
    }
    r.ms = int(t.elapsed());
    const QString seTxt = QString::fromUtf8(p.readAllStandardError()).trimmed().left(200);
    r.err = p.state() == QProcess::NotRunning
                ? QString::fromUtf8("进程提前退出：%1").arg(seTxt)
                : QString::fromUtf8("initialize 超时（%1ms 无响应）").arg(timeoutMs);
    p.kill(); p.waitForFinished(500);
    return r;
}

// 把任意字符串塞进 runJavaScript 时要变成合法的 JS 字面量。
// 直接拼引号会在引号/换行/中文标点上炸掉整个脚本。
static QString jsLit(const QString &s) {
    const QByteArray j = QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact);
    return QString::fromUtf8(j.mid(1, j.size() - 2));
}

static QString buildHtml(const QString &theme, const QString &title,
                         const QString &cwd, const QString &channelJs) {
    QString html = QString::fromUtf8(R"CHAT(<!doctype html><html><head><meta charset="utf-8"><style>
:root{__VARS__}
*{box-sizing:border-box;margin:0}
html,body{height:100%}
__SCROLLCSS__
__EXTRA__
body{color:var(--txt);font:14px/1.6 "Noto Sans CJK SC","Source Han Sans",system-ui,sans-serif;display:flex;background:var(--bg);overflow:hidden}
aside{width:var(--sidew,218px);flex:0 0 auto;background:var(--side);border-right:1px solid var(--line);display:flex;flex-direction:column;overflow:hidden;transition:width .16s ease,opacity .12s ease}
body.sideoff aside{width:0;border-right:0;opacity:0;pointer-events:none}
#sideBtn{display:none;position:fixed;left:11px;top:12px;z-index:30}
body.sideoff #sideBtn{display:flex}
body.sideoff .top{padding-left:50px}
.sidefold{margin-left:auto;width:20px;height:20px;border:0;border-radius:5px;background:transparent;color:#b3b9c2;cursor:pointer;font-size:11px;line-height:1;display:flex;align-items:center;justify-content:center;padding:0;opacity:0;transition:opacity .12s}
aside:hover .sidefold{opacity:1}
.sidefold:hover{background:#eceff5;color:#4a5261}
.brand{height:46px;display:flex;align-items:center;gap:8px;padding:0 8px 0 14px;font-size:13px;font-weight:600;color:var(--txt);letter-spacing:.15px}
.brand .logo{width:20px;height:20px;flex:0 0 auto;object-fit:contain;display:block}
.brand .lg{position:relative;width:22px;height:22px;flex:0 0 auto}
.brand .lg img{width:22px;height:22px;display:block;object-fit:contain;filter:drop-shadow(0 1px 1.5px rgba(31,35,41,.10))}
.brand .nm{flex:0 1 auto;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
#brandSt{display:inline-block!important;width:7px!important;height:7px!important;min-width:7px;min-height:7px;padding:0;border-radius:50%;background:#ccd1d9;margin-left:3px;flex:none;transition:background .25s}
#brandSt.on{background:var(--ok)}
#brandSt.warn{background:var(--warn)}
#brandSt.bad{background:var(--bad)}
.newb{margin:4px 12px 12px;height:36px;border-radius:9px;border:1px solid var(--acc);background:var(--acc);color:#fff;font-size:13px;font-weight:600;cursor:pointer;display:flex;align-items:center;justify-content:center;gap:6px}
.newb:hover{filter:brightness(1.07)}
.slbl{padding:2px 14px 4px;font-size:11.5px;color:var(--dim)}
#list{flex:1;overflow-y:auto;padding:0 8px 12px}
.grp{padding:10px 6px 3px;font-size:11.5px;color:var(--dim)}
.srow{padding:8px 10px;border-radius:9px;cursor:pointer;position:relative}
.srow:hover{background:#edf0f6}
.srow.cur{background:var(--accsoft)}
.srow .t{font-size:13px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;padding-right:16px}
.sd{display:inline-block;width:6px;height:6px;border-radius:50%;margin-right:6px;vertical-align:1px}
.sd.run{background:#4e6ef2;animation:sdPulse 1.6s ease-in-out infinite}
.sd.un{background:#12a565}
.sd.wait{background:#e08a00}
@keyframes sdPulse{0%,100%{opacity:1}50%{opacity:.35}}
.srow.cur .t{color:var(--acc);font-weight:600}
.srow .m{margin-top:3px;font-size:11px;color:var(--dim);display:flex;gap:7px;white-space:nowrap;overflow:hidden}
.srow .del{position:absolute;right:6px;top:6px;color:var(--dim);font-size:12px;display:none;padding:1px 5px;border-radius:5px}
.srow:hover .del{display:block}
.srow .del:hover{color:var(--bad);background:#fdecec}
.pill{font-size:10.5px;border:1px solid #dfe4ea;border-radius:9px;padding:0 5px;color:#7a8290;background:#fff}
.pill.proj{color:var(--acc);border-color:#d5ddfb;background:#f5f7ff}
#main{flex:1;display:flex;flex-direction:column;min-width:0;position:relative}
.top{height:52px;flex:0 0 52px;display:flex;align-items:center;gap:9px;padding:0 18px;border-bottom:1px solid var(--line)}
.top h1{font-size:14.5px;font-weight:600;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;max-width:46%}
/* 空态整条顶栏不画：首页只有居中输入区，没有可说的身份信息 */
body.empty .top{display:none}
#meta{display:none}
.spacer{flex:1}
.dot{width:7px;height:7px;border-radius:4px;background:#c9cdd4}
.dot.run{background:var(--ok);box-shadow:0 0 0 3px rgba(18,165,101,.14)}
.chip{font-size:12px;color:var(--dim);border:1px solid var(--line);border-radius:20px;padding:2px 9px;background:#fff;white-space:nowrap}
.chip.warn{color:#a4650a;border-color:#ecd9b6;background:#fdf7ec}
.sel{position:relative}
.selbtn{display:inline-flex;align-items:center;gap:6px;font:12px/1.45 inherit;border:1px solid #eceef2;background:#f7f8fa;color:var(--txt);border-radius:8px;height:28px;padding:0 9px;outline:0;cursor:pointer;max-width:180px}
.selbtn:hover{border-color:#c7d2f7}
.selbtn.mb{font-weight:600;max-width:178px;background:#fff;border-color:var(--line)}
.selbtn:disabled{opacity:.45;cursor:default;border-color:var(--line)}
.selbtn .cv{width:9px;height:6px;fill:none;stroke:currentColor;stroke-width:1.4;opacity:.5;flex:0 0 auto}
.selbtn .tx{white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.menu{position:absolute;right:0;top:calc(100% + 6px);min-width:262px;max-height:368px;overflow:auto;background:#fff;border:1px solid var(--line);border-radius:12px;box-shadow:0 12px 32px rgba(20,28,45,.15);padding:6px;display:none;z-index:60}
.menu.on{display:block}
.menu.narrow{min-width:132px}
.mi{display:flex;align-items:center;gap:7px;padding:7px 9px;border-radius:8px;cursor:pointer;font-size:12.5px;color:var(--txt)}
.mi:hover{background:var(--panel2)}
.mi.on{background:var(--accsoft)}
.mi.on .nm2{color:var(--acc);font-weight:600}
.mi .nm2{flex:1;min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.mi .rng{font-size:10.5px;color:var(--dim);font-variant-numeric:tabular-nums;white-space:nowrap}
.mt{font-size:10px;line-height:1.5;padding:0 5px;border-radius:5px;border:1px solid var(--line);color:var(--dim);background:#fff;white-space:nowrap}
.mt.dft{color:#4e6ef2;border-color:#d5ddfb;background:#f5f7ff}
.mt.fast{color:#a4650a;border-color:#ecd9b6;background:#fdf7ec}
/* 一条竖线：正文、过程块、卡片、输入框共用 820px 列，左缘与右缘完全重合 */
main{flex:1;overflow-y:auto;padding:22px max(24px,calc((100% - 820px) / 2)) var(--padb,176px);
     display:flex;flex-direction:column;gap:14px}
.u{align-self:flex-end;max-width:70%;background:var(--accsoft);border:1px solid #dfe5fb;color:#26304d;padding:10px 14px;border-radius:12px 12px 4px 12px;white-space:pre-wrap;word-break:break-word}
.u.mark{background:#fdf1f3;border-color:#f2d7dd}
.a{max-width:100%;white-space:pre-wrap;word-break:break-word;line-height:1.72;margin-top:4px}
.a .name{font-size:11.5px;color:var(--dim);margin-bottom:4px}
 .thought{max-width:100%;color:var(--dim);font-size:12.5px;border-left:2px solid var(--line);padding-left:10px;white-space:pre-wrap}
 /* 接回老会话：本地没有转录时，1~2 秒里画面是空的。给一行状态，别让人
    把它当成“新建会话”或者卡死。 */
 .resume{max-width:100%;color:var(--dim);font-size:12.5px;padding:2px 0 2px 10px;border-left:2px solid var(--line)}
/* 模型有时把整段 diff/日志当思考吐出来：超过 240 字折成一行，点开才铺满 */
.thq{max-width:100%;border-left:2px solid var(--line);padding-left:10px}
.thq .th{display:flex;align-items:center;gap:7px;font-size:12.5px;color:var(--dim);cursor:pointer;user-select:none}
.thq .th .ar{font-size:10px;transition:transform .15s}
.thq.open .th .ar{transform:rotate(90deg)}
.thq .tb{display:none;color:var(--dim);font-size:12.5px;white-space:pre-wrap;margin-top:4px}
.thq.open .tb{display:block}
.thq .th .one{white-space:nowrap;overflow:hidden;text-overflow:ellipsis;max-width:520px}
.tool{border:1px solid var(--line);border-radius:10px;overflow:hidden;max-width:100%;background:#fbfcfd}
.tool .bar{display:flex;align-items:center;gap:8px;padding:8px 12px;border-bottom:1px solid var(--line);font:12.5px/1.4 "JetBrains Mono",Consolas,monospace;cursor:pointer}
.tag{font-size:11px;padding:1px 7px;border-radius:5px;border:1px solid var(--line);background:#fff;color:var(--dim);white-space:nowrap}
.tag.ok{color:#0f8a55;border-color:#bfe6d2;background:#f2fbf6}
.tag.bad{color:#c53434;border-color:#f2cfcf;background:#fdf3f3}
.tool pre{margin:0;padding:10px 12px;font:12px/1.55 "JetBrains Mono",Consolas,monospace;color:#33383f;background:#fff;max-height:200px;overflow:auto;white-space:pre-wrap}
.perm{border:1px solid #f0dfc2;border-left:3px solid #e5a13c;background:#fffdf7;border-radius:10px;padding:12px 14px;max-width:100%}
.perm.lv3{border-color:#f2d3d3;border-left-color:var(--bad);background:#fffafa}
.perm .hd{display:flex;align-items:center;gap:8px;font-size:13px;font-weight:600;color:#8a5c0d}
.perm.lv3 .hd{color:#b53030}
.perm .lv{font-size:10.5px;font-weight:600;padding:1px 7px;border-radius:5px;background:#f6e4c3;color:#8a5c0d}
.perm.lv3 .lv{background:#fadcdc;color:#b53030}
.perm code{display:block;margin:9px 0 8px;padding:9px 11px;border:1px solid #ede2cd;border-radius:8px;background:#fff;color:#3d3a33;font:12.5px/1.5 "JetBrains Mono",Consolas,monospace;white-space:pre-wrap;word-break:break-all}
.perm.lv3 code{border-color:#f0dede}
.perm p{font-size:12px;color:var(--dim);margin-bottom:10px}
.elevout{margin:10px 0 0;border:1px solid #e6e8ec;border-radius:10px;background:#fbfcfd;padding:10px 12px;max-width:100%}
.elevout.bad{border-color:#f2d3d3;background:#fffafa}
.elevout .elevhd{font-size:11.5px;color:#67707c;margin-bottom:6px}
.elevout.bad .elevhd{color:#b53030}
.elevout .elevcmd{font:11.5px/1.5 "JetBrains Mono",Consolas,monospace;color:#8a8f99;margin-bottom:6px;word-break:break-all}
.elevout pre{margin:0;white-space:pre-wrap;word-break:break-all;font:12px/1.55 "JetBrains Mono",Consolas,monospace;color:#3d3a33;max-height:260px;overflow:auto}
.perm .warn{font-size:12px;line-height:1.55;color:#8a4b06;background:#fff4e2;border:1px solid #f2ddbb;border-radius:8px;padding:8px 10px;margin:0 0 10px}
.perm .row{display:flex;gap:8px}
.perm .sub{display:flex;align-items:center;gap:14px;margin-top:9px;padding-top:8px;border-top:1px dashed #efe4d0}
.perm.lv3 .sub{border-top-color:#f2dede}
.perm .sub a{font-size:11.5px;color:var(--dim);cursor:pointer}
.perm .sub a:hover{color:var(--acc)}
.perm .src{margin-left:auto;font-size:10.5px;color:var(--dim);border:1px solid #e8e3d8;border-radius:5px;padding:1px 6px;white-space:nowrap}
.btn{border:1px solid var(--line);background:#fff;color:var(--txt);padding:7px 15px;border-radius:9px;font-size:13px;cursor:pointer}
.btn:hover{border-color:#cfd5de}
.btn.pri{background:var(--acc);border-color:var(--acc);color:#fff;font-weight:600}
.btn.pri:hover{filter:brightness(1.06);border-color:var(--acc)}
.btn.warn{border-color:#e9cfae;color:#a4650a;background:#fdf7ec}
.btn.dang{border-color:#e8b4b4;color:#c53434;background:#fff7f7}
.btn.mini{padding:5px 12px;font-size:12px;border-radius:8px}
.btn:disabled{opacity:.45;cursor:not-allowed}
.qbar{display:none;flex-direction:column;gap:6px;padding:0 18px 8px}
.qbar.on{display:flex}
.qpill{display:flex;align-items:center;gap:8px;border:1px solid #dfe5fb;background:#f5f7ff;border-radius:9px;padding:6px 10px;font-size:12.5px;color:#3a4a75}
.qpill .qt{flex:1;min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.qpill .qgo{font-size:12px;color:var(--acc);cursor:pointer;border:1px solid #d5ddfb;background:#fff;border-radius:6px;padding:2px 8px;white-space:nowrap}
.qpill .qdel{color:var(--dim);cursor:pointer;padding:0 3px}
.qpill .qdel:hover{color:var(--bad)}
.qdot{width:6px;height:6px;border-radius:3px;background:var(--acc);flex:0 0 6px}
.st{display:flex;align-items:center;gap:14px;padding:6px 18px 8px;font-size:11.5px;color:var(--dim)}
.st #cwd{max-width:60%;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;font:11.5px/1 "JetBrains Mono",Consolas,monospace}
.st.hidecwd #cwd{display:none}
.eye{cursor:pointer;border:1px solid var(--line);border-radius:6px;padding:1px 7px;background:#fff}
.eye.off{opacity:.45}
__MDCSS__
.md th{background:#f7f8fa;font-weight:600}
.md a{color:var(--acc);text-decoration:none}
.md strong{font-weight:600}

.wsbar{display:none;align-items:center;gap:8px;padding:6px 18px 2px}
.wsbar.on{display:flex}
.ws{position:relative}
.wsbtn{display:inline-flex;align-items:center;gap:7px;font-size:12px;color:#5a6270;background:#fbfcfd;border:1px solid var(--line);border-radius:8px;height:28px;padding:0 9px;cursor:pointer;max-width:220px}
.wsbtn:hover{background:#f2f4f8;border-color:#dfe3ea}
.wsbtn .tx{white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.wsbtn .cv{width:9px;height:6px;fill:none;stroke:currentColor;opacity:.5;flex:0 0 auto}
.menu.left{left:0;right:auto}
.menu.up{top:auto;bottom:calc(100% + 6px)}
.mlabel{font-size:10.5px;color:#a4abb6;padding:6px 8px 2px}
.msep{height:1px;background:var(--line);margin:5px 4px}
.mi .sub{font-size:10.5px;color:#a4abb6;margin-left:auto;max-width:52%;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;padding-left:8px}
.chip.ws{max-width:190px;overflow:hidden;text-overflow:ellipsis}
.phase{margin:2px 0}
.phead{display:flex;align-items:center;gap:7px;font-size:12px;color:#4a5261;padding:3px 6px;border-radius:6px;cursor:pointer;user-select:none}
.phead:hover{background:#f2f4f8}
.phead .par{font-size:10px;color:#b3b9c2;transition:transform .15s}
.phead.open .par{transform:rotate(90deg)}
.phead .pt{font-weight:600;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;max-width:68%}
.phead .pm{font-size:11px;color:#aeb4bd;white-space:nowrap}
.stages{padding-left:14px}
.psteps{position:relative;margin:1px 0 3px 0;padding-left:0}
.psteps::before{content:'';position:absolute;left:-7px;top:3px;bottom:3px;width:2px;background:#e7eaf0;border-radius:2px}
.psteps.flat::before{display:none}
.sout{margin:2px 0 6px 0;padding:8px 10px;border:1px solid var(--line);border-radius:8px;background:#f8f9fb;font:12px/1.5 "JetBrains Mono",Consolas,monospace;color:#555c66;white-space:pre-wrap;word-break:break-all;max-height:220px;overflow:auto}
.note{align-self:center;max-width:82%;font-size:12px;color:var(--dim);background:#f7f8fa;border:1px solid var(--line);padding:4px 11px;border-radius:14px;text-align:center}
.note.warn{color:#a4650a;background:#fdf7ec;border-color:#ecd9b6}
.note.bad{color:#c53434;background:#fdf3f3;border-color:#f2cfcf}
.caret{display:inline-block;width:2px;height:15px;background:var(--acc);vertical-align:-2px;animation:b 1s steps(2) infinite}
@keyframes b{50%{opacity:0}}
.turn{max-width:100%;align-self:flex-start}
.tbar{display:inline-flex;align-items:center;gap:6px;font-size:12px;color:#8a929e;padding:2px 4px 2px 2px;border-radius:6px;cursor:pointer;user-select:none}
.tbar:hover{background:#f2f4f8;color:#5a6270}
.tbar .arw{font-size:10px;color:#b3b9c2;transition:transform .15s}
.tbar.open .arw{transform:rotate(90deg)}
.steps{display:none;margin:3px 0 9px 7px;padding:3px 0 3px 10px;border-left:2px solid #dde2ea;max-height:280px;overflow:auto}
.tbar.open + .steps{display:block}
.step{display:flex;align-items:center;gap:7px;font-size:12.5px;color:#4a5261;padding:3px 8px 3px 6px;border-radius:6px;cursor:pointer}
.step:hover{background:#f2f4f8}
.step .ico{display:inline-flex;width:13px;height:13px;color:#8f97a3;flex:0 0 13px}
.step .nm{flex:1;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.step .nm.run{color:#6b7380}
.step .tm{font-size:11px;color:#aeb4bd}
.step .tg{font-size:10.5px;color:#8a929e;border:1px solid var(--line);border-radius:5px;padding:0 5px;background:#fff}
.step .tg.ok{color:#0f8a55;border-color:#bfe6d2;background:#f2fbf6}
.step .tg.bad{color:#c53434;border-color:#f2cfcf;background:#fdf3f3}
.step .tg.wait{color:#a4650a;border-color:#ecd9b6;background:#fdf7ec}
.step .tg.hist{color:#9aa1ad;border-color:#e6e9ee;background:#fbfcfd}
footer{position:absolute;left:0;right:0;bottom:0;z-index:6;padding:44px 0 14px;border-top:0;display:flex;flex-direction:column;align-items:center;
       background:linear-gradient(to bottom,rgba(255,255,255,0),#fff 52px)}
.dock{width:100%;max-width:820px;margin:0 auto}
.ehead{display:none}
.eh{font-size:21px;font-weight:650;letter-spacing:-.01em;text-align:center}
.es{font-size:12.5px;color:var(--dim);text-align:center;margin-top:6px}
body.empty main{display:none}
body.empty footer{position:static;flex:1;justify-content:center;background:transparent;padding:0 40px}
/* 空态与对话态必须同宽：发送第一句时 body.empty 被摘掉，700→820 会让输入框
   横向跳 120px，正是“刺眼”的来源。宽度只由 fitCol() 的 820 决定。 */
body.empty .dock{max-width:820px}
body.empty .ehead{display:block;margin-bottom:26px}
body.empty .box{border-radius:16px;border-color:#dfe2e8;box-shadow:0 10px 28px rgba(20,28,45,.08);padding:15px 15px 10px}
body.empty textarea{height:74px}
body.empty .tbw{display:flex}
.tip{display:none;font-size:11.5px;color:var(--dim);margin-top:11px;text-align:center}
body.empty .tip{display:block}
.box{border:1px solid rgba(20,28,45,.06);border-radius:14px;background:#fff;padding:10px 12px 8px;box-shadow:0 10px 28px rgba(20,28,45,.09),0 1px 4px rgba(20,28,45,.04)}
.box:focus-within{border-color:#c7d2f7;box-shadow:0 0 0 3px rgba(78,110,242,.08)}
textarea{width:100%;height:46px;resize:none;border:0;outline:0;background:transparent;color:var(--txt);font:14px/1.6 inherit}
.frow{display:flex;align-items:center;gap:7px;padding-top:3px}
.send{width:34px;height:34px;flex:0 0 34px;border-radius:50%;border:1px solid var(--acc);background:var(--acc);color:#fff;font-size:15px;line-height:1;display:flex;align-items:center;justify-content:center;cursor:pointer;margin-left:3px;padding:0}
.send:hover{filter:brightness(1.08)}
.send:disabled{opacity:.42;cursor:default;filter:none}
.send.busy{background:#fff;border-color:#f0d2d2;color:#c53434}
.send.busy:hover{background:#fdf4f4}
.tiny{font-size:11.5px;color:var(--dim)}
.jump{position:absolute;left:50%;transform:translateX(-50%);bottom:calc(var(--padb,176px) + 8px);z-index:7;
      display:none;align-items:center;gap:6px;height:30px;padding:0 12px;border-radius:15px;background:#fff;
      border:1px solid var(--line);box-shadow:0 6px 18px rgba(20,28,45,.10);font-size:12px;color:#5a6270;cursor:pointer}
.jump.on{display:inline-flex}
.toasts{position:absolute;left:50%;transform:translateX(-50%);bottom:calc(var(--padb,176px) + 46px);z-index:8;
        display:flex;flex-direction:column;align-items:center;gap:6px;pointer-events:none}
.toast{max-width:520px;font-size:12px;color:#4a5261;background:#fff;border:1px solid var(--line);border-radius:14px;
       padding:5px 13px;box-shadow:0 6px 18px rgba(20,28,45,.10);opacity:1;transition:opacity .25s, transform .25s}
.toast.out{opacity:0;transform:translateY(4px)}
/* 状态文件出问题时的常驻横幅：toast 三秒就没了，这种事必须留在屏幕上等用户看完 */
.isubar{display:none;align-items:flex-start;gap:8px;margin:10px 24px 0;padding:8px 12px;
        border:1px solid #f2cfcf;background:#fdf3f3;border-radius:10px;font-size:12px;color:#a33;line-height:1.6}
.isubar.on{display:flex}
.isubar .isutx{flex:1}
.isubar .isux{border:0;background:transparent;color:#c58;cursor:pointer;font-size:12px;line-height:1;padding:2px 4px}
.toast.act{max-width:460px;text-align:left;padding:11px 13px 9px}
.toast.act .sub{font-size:11.5px;color:#8a929e;margin-top:2px}
.toast.act .row{display:flex;gap:8px;justify-content:flex-end;margin-top:9px}
.srow.dead .t{color:#9aa1ad}
.pill.warn{color:#a4650a;border-color:#ecd9b6;background:#fdf7ec}
/* 产物卡：只认真的存在、且在本会话目录里的文件 */
.arts{display:flex;flex-wrap:wrap;gap:8px;margin-top:11px}
.art{display:flex;align-items:center;gap:9px;border:1px solid var(--line);border-radius:10px;
     padding:8px 11px;background:#fbfcfd;cursor:pointer;max-width:100%;transition:border-color .12s,background .12s}
.art:hover{border-color:#c7d2f7;background:#f8faff}
.art .ico{width:27px;height:27px;border-radius:7px;background:#eef1fe;color:#4e6ef2;
          display:flex;align-items:center;justify-content:center;font-size:10px;font-weight:700;flex:0 0 27px}
.art .ico.office{background:#fdf3e7;color:#a4650a}
.art .nm{font-size:12.5px;font-weight:600;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;max-width:320px}
.art .mt2{font-size:11px;color:var(--dim);margin-top:1px}
.art .go{margin-left:auto;font-size:11px;color:var(--acc);border:1px solid #d5ddfb;background:#fff;
         border-radius:6px;padding:1px 7px;flex:0 0 auto}
/* 图片：正文里的图与搜索工具卡里的缩略图墙。远程图懒加载，加载失败降级成文字，不留空白框 */
.md figure.fig{display:inline-block;max-width:238px;margin:2px 8px 8px 0;vertical-align:top}
.md figure.fig a{display:block;text-decoration:none}
.md figure.fig img{display:block;max-width:100%;max-height:220px;border-radius:9px;border:1px solid var(--line);
     background:#f6f7f9}
.md figure.fig figcaption{font-size:11.5px;color:var(--dim);margin-top:4px;line-height:1.45;
     display:-webkit-box;-webkit-line-clamp:2;-webkit-box-orient:vertical;overflow:hidden}
.md img.inl{max-width:238px;max-height:220px;border-radius:9px;border:1px solid var(--line);vertical-align:top;
     margin:2px 6px 2px 0;background:#f6f7f9}
/* 多图并排：统一裁成同高，图注才对得齐 */
.figrow{display:flex;flex-wrap:wrap;gap:8px;margin:2px 0 8px}
.figrow figure.fig{margin:0;max-width:calc(50% - 4px)}
.figrow figure.fig img{height:168px;width:auto;max-width:100%;object-fit:cover}
/* 正文配图带：正文自己没提图、但这一轮的工具确实搜回来图时，收成一条挂在末尾。
   标签写明来源，不伪装成正文的一部分 */
.turnfigs{margin-top:10px;padding-top:8px;border-top:1px dashed var(--line)}
.turnfigs .tflab{font-size:11px;color:var(--dim);margin-bottom:6px}
.turnfigs .tfrow{display:flex;gap:7px;overflow-x:auto;padding-bottom:4px}
.turnfigs .tfrow a{flex:0 0 auto;display:block}
.turnfigs .tfrow img{width:124px;height:84px;object-fit:cover;border-radius:8px;border:1px solid var(--line);
     background:#f6f7f9;display:block}
.imgwall{display:flex;flex-wrap:wrap;gap:8px;padding:9px 10px}
.imgwall .cell{width:132px;flex:0 0 auto}
.imgwall .cell a{display:block;text-decoration:none}
.imgwall img{width:132px;height:88px;object-fit:cover;border-radius:7px;border:1px solid var(--line);
     background:#f6f7f9;display:block}
.imgwall .cap{font-size:11px;color:var(--dim);margin-top:3px;line-height:1.35;max-height:2.7em;overflow:hidden}
.imgwall .bad{width:132px;height:88px;border-radius:7px;border:1px dashed var(--line);background:#fafbfc;
     display:flex;align-items:center;justify-content:center;font-size:11px;color:var(--dim);text-align:center;padding:0 6px}
/* 步骤里的代码块：默认收起，点和行一起展开 */
.scode{display:none;margin:2px 0 8px;border-radius:8px;overflow:hidden;border:1px solid var(--line);background:#fff}
.scode.on{display:block}
.clab{display:flex;align-items:center;gap:7px;padding:6px 9px;background:#f8f9fb;border-bottom:1px solid var(--line);font-size:11px;color:var(--dim)}
.clab .lg{font-size:10.5px;color:#5a6270;border:1px solid var(--line);border-radius:4px;padding:0 4px;background:#fff}
.clab .cp{margin-left:auto;cursor:pointer;padding:0 5px;border-radius:4px}
.clab .cp:hover{background:#eef0f4;color:#33383f}
.scode pre{margin:0;padding:8px 10px;font:12.5px/1.62 "JetBrains Mono",Consolas,monospace;color:#33383f;
           white-space:pre-wrap;word-break:break-all;max-height:190px;overflow:auto;border-bottom:1px solid var(--line)}
.scode pre:last-child{border-bottom:0}
.scode pre.out{color:#4a5261;background:#fff;max-height:130px}
.step .cv2{color:#b3b9c2;font-size:10px;flex:0 0 auto}
.step .has{font-size:10.5px;color:#7a8290;border:1px solid var(--line);border-radius:5px;padding:0 5px;background:#fff;flex:0 0 auto}
/* 侧栏搜索 */
.ssearch{margin:0 12px 6px;position:relative}
.ssearch input{width:100%;height:30px;border:1px solid var(--line);border-radius:8px;background:#fff;
               padding:0 10px;font:12.5px/1.4 inherit;color:var(--txt);outline:0}
.ssearch input:focus{border-color:#c7d2f7}
.srow .ren{position:absolute;right:26px;top:6px;color:var(--dim);font-size:12px;display:none;padding:1px 5px;border-radius:5px}
.srow:hover .ren{display:block}
.srow .ren:hover{color:var(--acc);background:#eef1ff}
.srow .del.off{display:none}
/* 底栏状态条撤掉：连接看顶栏 badge，目录看只读 chip 的 title；元素保留给事件回读写值 */
.st{display:none}
/* 顶栏右侧预览面板开关：图标按钮，开的时候染成主题色，和三个下拉的胶囊区分开 */
.pbtn{width:28px;height:26px;border:1px solid var(--line);background:#fff;color:var(--dim);
      border-radius:7px;cursor:pointer;font-size:13px;line-height:1;display:flex;
      align-items:center;justify-content:center;padding:0;flex:0 0 auto}
.pbtn:hover{color:var(--txt);border-color:#cdd4e2}
.pbtn.on{background:var(--accsoft);color:var(--acc);border-color:#c7d2f7}
/* 侧栏行内改名：标题原位变成输入框，不再弹一个没套主题的对话框 */
.renin{width:100%;height:20px;border:1px solid #c7d2f7;border-radius:5px;background:#fff;
       padding:0 5px;font:13px/1.5 inherit;color:var(--txt);outline:0}
#cli{display:none;margin:12px auto 0;width:820px;max-width:calc(100% - 72px);box-sizing:border-box;padding:12px 14px;border:1px solid rgba(127,127,127,.2);border-radius:10px;background:rgba(127,127,127,.06);font-size:13px;line-height:1.65}
#cli.on{display:block}
#cli .t{font-weight:600;margin-bottom:4px}
#cli .d{opacity:.72;margin-bottom:8px}
#cli .cmd{font-family:ui-monospace,Menlo,Consolas,monospace;font-size:12px;padding:8px 10px;border-radius:6px;background:rgba(0,0,0,.04);border:1px solid rgba(127,127,127,.16);white-space:pre-wrap;word-break:break-all;user-select:text}
#cli .row{display:flex;gap:8px;margin-top:8px}
#cli .btn{font-size:12px;padding:5px 11px;border-radius:6px;border:1px solid rgba(127,127,127,.25);background:transparent;color:inherit;cursor:pointer}
#cli .btn:hover{background:rgba(127,127,127,.1)}
#cli .err{font-size:12px;opacity:.6;margin-top:6px;max-height:90px;overflow:auto;white-space:pre-wrap}
/* 权限台账：一个居中卡片，别做成第二个窗口 */
.mask{position:fixed;inset:0;background:rgba(20,24,34,.26);display:none;align-items:center;justify-content:center;z-index:60}
.mask.on{display:flex}
.pcard{width:600px;max-height:72vh;display:flex;flex-direction:column;background:var(--panel);border:1px solid var(--line);border-radius:14px;box-shadow:0 18px 50px rgba(0,0,0,.16);overflow:hidden}
.pcard .ph{display:flex;align-items:center;gap:10px;padding:14px 16px;border-bottom:1px solid var(--line);font-weight:600}
.pcard .ph .tiny{margin-left:auto;font-weight:400}
.pcard .pb{overflow:auto;padding:6px 8px}
.pcard .pf{padding:10px 16px;border-top:1px solid var(--line);font-size:12px;color:var(--dim)}
.prow{display:flex;align-items:center;gap:10px;padding:9px 8px;border-radius:8px}
.prow:hover{background:rgba(127,127,127,.07)}
.prow .k{flex:1;min-width:0;font-family:ui-monospace,Menlo,Consolas,monospace;font-size:12px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.prow .tag{font-size:11px;padding:1px 7px;border-radius:9px;border:1px solid var(--line)}
.prow .tag.ok{color:#1a7f4b;border-color:#bfe3ce;background:#eefaf2}
.prow .tag.no{color:#b23b3b;border-color:#f0c9c9;background:#fdefef}
.prow .hit{font-size:11px;color:var(--dim);white-space:nowrap}
.prow a{cursor:pointer;font-size:12px;color:var(--acc);white-space:nowrap}
#ledgerChip{cursor:pointer}
#attachBtn{width:30px;justify-content:center;padding:0;font-size:15px;line-height:1;color:#5a6270}
#l3Body{max-height:190px;padding-bottom:4px}
.pcard .ph2{display:flex;align-items:center;gap:10px;padding:10px 16px 6px;border-top:1px solid var(--line);font-size:12.5px;font-weight:600}
.pcard .ph2 .tiny{margin-left:auto;font-weight:400}
</style></head><body>
<button class="pbtn" id="sideBtn" title="展开侧栏 Ctrl+B">☰</button>
<aside>
 <div class="brand"><span class="lg"><img class="logo" alt="" src="data:image/png;base64,__ICON__"></span><span class="nm" title="豆包 CLI 的 ACP 客户端">__BRAND__</span><span class="bstat" id="brandSt" title="连接状态"></span><button class="sidefold" id="sidefold" title="收起侧栏 Ctrl+B">⇤</button></div>
 <button class="newb" id="newBtn">＋ 新会话</button>
 <div class="ssearch"><input id="sq" placeholder="搜索会话"></div>
 <div class="slbl">最近</div>
 <div id="list"></div>
</aside>
<div id="main">
 <div class="top"><span class="dot" id="dot"></span><h1 id="ttl">__TITLE__</h1><span class="chip" id="badge">连接中</span><span class="chip" id="permBadge" style="display:none" title="本次会话的决策通道"></span><span class="chip" id="autoBadge" style="display:none;background:#FDECEC;color:#C0392B;border-color:#F3C6C6" title="启动参数带 --autoallow：所有权限请求自动允许，不再弹卡">全自动放行</span><span class="chip" id="ledgerChip" style="display:none" title="查看/撤销 Baozi 自己记下的「以后都」规则">权限 0</span><span class="spacer"></span><span class="chip ws" id="wsChip" style="display:none"></span><button class="pbtn" id="pbtn" title="打开预览面板">▤</button><span class="tiny" id="meta">__CWD__</span></div>
 <div id="cli"></div>
 <div class="isubar" id="isuBar"><span class="isutx" id="isuTx"></span><button class="isux" id="isuX" title="知道了">✕</button></div>
 <main id="tl"></main>
 <div class="jump" id="jump">↓ 回到底部</div>
 <div class="toasts" id="toasts"></div>
 <footer>
  <div class="dock">
   <div class="ehead"><div class="eh">想让它做什么？</div><div class="es">选好工作空间和模型，直接发第一句就行</div></div>
   <div class="qbar" id="qbar"></div>
   <div class="box">
    <textarea id="inp" placeholder="描述你想做的事，Enter 发送 / Shift+Enter 换行"></textarea>
    <div class="frow">
     <button class="selbtn" id="attachBtn" title="导入文件" aria-label="导入文件">＋</button>
     <div class="ws" id="wsBox"><span class="wsbtn" id="wsBtn"><span class="tx" id="wsTx">工作空间</span><svg class="cv" viewBox="0 0 10 6"><path d="M1 1l4 4 4-4"/></svg></span><div class="menu left up" id="wsMenu"></div></div>
     <div class="sel"><button class="selbtn" id="modeBtn"><span class="tx" id="modeTxt">Always ask</span><svg class="cv" viewBox="0 0 10 6"><path d="M1 1l4 4 4-4"/></svg></button><div class="menu narrow up" id="modeMenu"></div></div>
     <span class="spacer"></span>
     <div class="sel" id="modelWrap" style="display:none"><button class="selbtn mb" id="modelBtn"><span class="tx" id="modelTxt"></span><svg class="cv" viewBox="0 0 10 6"><path d="M1 1l4 4 4-4"/></svg></button><div class="menu up" id="modelMenu"></div></div>
     <div class="sel" id="effortWrap" style="display:none"><button class="selbtn" id="effortBtn"><span class="tx" id="effortTxt"></span><svg class="cv" viewBox="0 0 10 6"><path d="M1 1l4 4 4-4"/></svg></button><div class="menu narrow up" id="effortMenu"></div></div>
     <button class="send" id="actBtn" title="发送">↑</button>
    </div>
   </div>
   <div class="tip" id="hint">Enter 发送 · Shift+Enter 换行</div>
  </div>
 </footer>
 <div class="mask" id="permMask">
  <div class="pcard">
   <div class="ph">权限台账<span class="tiny">Baozi 本地记录 · Ask 不在线时才生效</span></div>
   <div class="pb" id="permBody"></div>
   <div class="pf">这些是你点过「以后都允许 / 以后都拒绝」的操作。撤销后，下一次同类操作会重新问你。</div>
   <div class="ph2">最近 L3 放行<span class="tiny">按住确认过的高危操作 · 只读</span></div>
   <div class="pb" id="l3Body"></div>
  </div>
 </div>
 <div class="st"><span id="conn">连接中</span><span id="cwd">__CWD__</span></div>
</div>
<script>__JS__</script>
<script>
let chat=null, curA=null, tools={}, perms={}, replaying=false, preloading=false, transportMode='';
// 本地转录里有“用户说过什么”，服务端 session/load 只回放助手侧内容；
// 两者同时存在时以本地为准，否则接回会话会看不到提问。
let keepLocal=false;
// anchor：这一轮的内容该插在哪个节点之后。历史回放里没有 user 事件，只能靠它把折叠条放回去。
let anchor=null;
const tl=document.getElementById('tl'), inp=document.getElementById('inp');
const jumpEl=document.getElementById('jump'), mainEl=document.getElementById('main');
const footerEl=document.querySelector('footer'), sqEl=document.getElementById('sq');
const toastBox=document.getElementById('toasts');
const badge=document.getElementById('badge'), dot=document.getElementById('dot');
const hint=document.getElementById('hint');
const listEl=document.getElementById('list');
const modelWrap=document.getElementById('modelWrap'), modelBtn=document.getElementById('modelBtn'), modelTxt=document.getElementById('modelTxt'), modelMenu=document.getElementById('modelMenu');
const effortWrap=document.getElementById('effortWrap'), effortBtn=document.getElementById('effortBtn'), effortTxt=document.getElementById('effortTxt'), effortMenu=document.getElementById('effortMenu');
const modeBtn=document.getElementById('modeBtn'), modeTxt=document.getElementById('modeTxt'), modeMenu=document.getElementById('modeMenu');
let state='idle', current=null;
// 空态：还没有任何一句用户消息时，输入区居中成首页，而不是吊在窗口底部
let hasTalk=false;
// 期望的会话配置：换工作空间等于重建会话，服务端会把模型/强度/权限打回默认，这里负责自动复原
let want={model:null,effort:null,mode:null}, tried={};

new QWebChannel(qt.webChannelTransport, ch => {
  chat = ch.objects.chat;
  window.askHost = ch.objects.askHost;
  chat.ev.connect(s => onEvt(JSON.parse(s)));
  // 冷启动侧栏：C++ 侧只在 ready / 绑定完成后推 sessions，页面挂载往往比它晚，
  // 于是开机后侧栏一直显示“还没有会话”，直到跑完一轮才刷新。挂载时主动要一次。
  try{ chat.refreshSessions(); }catch(_){}
  // 页面可能比 transport 事件晚挂上，主动取一次当前值，免得徽标空着
  Promise.resolve(chat.transport()).then(v => {
    if(v){ transportMode=v; const b=document.getElementById('permBadge');
           if(b){ b.textContent = v==='ask'?'Ask':'本地'; b.style.display=''; } }
  }).catch(()=>{});
  Promise.resolve(chat.autoAllow()).then(on => {
    // --autoallow 是调试开关，全放行却没有任何标记，等于把风险藏起来
    if(!on) return;
    const b=document.getElementById('autoBadge'); if(b) b.style.display='';
    sys('注意：本次以 --autoallow 启动，所有权限请求都会自动允许','bad');
  }).catch(()=>{});
  refreshLedger();
  Promise.resolve(chat.replay()).then(v => {
    const items = JSON.parse(v || '[]');
    if(items.length){ sys('以上为历史记录（只读），本轮为新建会话','warn'); renderHistory(items); }
  }).catch(e => sys('回放失败：'+e.message,'bad'));
});

// ---- 导入文件 ----
// 不假装“上传”：ACP prompt 目前只有 text 块，能做的就是把这些路径交给模型，
// 让它用自己的读文件工具去读。读得到读不到，会由权限卡给答案。
function insertPaths(list){
  if(!list || !list.length) return;
  const q=p=>/[ \t]/.test(p) ? '"'+p+'"' : p;
  const add=list.map(q).join(' ');
  inp.value=(inp.value ? inp.value.replace(/\s+$/,'')+' ' : '')+add+' ';
  fitInp(); inp.focus(); syncAct();
}
const attachBtn=document.getElementById('attachBtn');
if(attachBtn) attachBtn.onclick=()=>{
  if(!chat) return;
  Promise.resolve(chat.pickFiles()).then(v=>{
    let a=[]; try{ a=JSON.parse(v||'[]'); }catch(_){ a=[]; }
    insertPaths(a);
  }).catch(()=>{});
};
// 拖拽兜底：C++ 侧会拦下 QDropEvent，但页面自己也别把 file:// 当成导航
['dragover','drop'].forEach(t=>document.addEventListener(t,e=>e.preventDefault()));

// ---- 权限台账 ----
const ledgerChip=document.getElementById('ledgerChip'), permMask=document.getElementById('permMask'), permBody=document.getElementById('permBody');
function renderL3(){
  const box=document.getElementById('l3Body'); if(!box) return;
  Promise.resolve(chat.l3Receipts()).then(v=>{
    let rows=[]; try{ rows=JSON.parse(v||'[]'); }catch(_){ rows=[]; }
    box.innerHTML='';
    if(!rows.length){ box.appendChild(el('p','tiny','还没有 L3 放行记录。')); return; }
    rows.forEach(r=>{
      const row=el('div','prow');
      row.appendChild(el('span','tag no','L3 放行'));
      const k=el('span','k', r.cmd || '（无命令原文）'); k.title=r.cmd||''; row.appendChild(k);
      const d=new Date(r.ts||0);
      const hh=('0'+d.getHours()).slice(-2)+':'+('0'+d.getMinutes()).slice(-2);
      row.appendChild(el('span','hit', hh));
      box.appendChild(row);
    });
  }).catch(()=>{});
}
function refreshLedger(){
  renderL3();
  Promise.resolve(chat.permRules()).then(v=>{
    let rows=[]; try{ rows=JSON.parse(v||'[]'); }catch(_){ rows=[]; }
    ledgerChip.textContent='权限 '+rows.length;
    ledgerChip.style.display=rows.length?'':'none';
    permBody.innerHTML='';
    if(!rows.length){ permBody.appendChild(el('p','tiny','还没有记下任何规则。')); return; }
    rows.forEach(r=>{
      const key=r.key||'', bar=key.indexOf('|');
      const kind=bar>0?key.slice(0,bar):'', body=bar>0?key.slice(bar+1):key;
      const row=el('div','prow');
      row.appendChild(el('span','tag '+(r.decision==='allow'?'ok':'no'), r.decision==='allow'?'允许':'拒绝'));
      const k=el('span','k', body||kind); k.title=key; row.appendChild(k);
      row.appendChild(el('span','hit', (kind?kind+' · ':'')+(r.hits||0)+' 次'));
      const a=el('a',null,'撤销');
      a.onclick=()=>{ Promise.resolve(chat.permForget(key)).then(()=>refreshLedger()); };
      row.appendChild(a);
      permBody.appendChild(row);
    });
  }).catch(()=>{});
}
ledgerChip.onclick=()=>{ permMask.classList.add('on'); refreshLedger(); };
permMask.onclick=ev=>{ if(ev.target===permMask) permMask.classList.remove('on'); };
document.addEventListener('keydown', ev=>{ if(ev.key==='Escape') permMask.classList.remove('on'); });

// 滚动跟随：贴底才跟，用户上翻就别把人拽回来
let stick=true, unseen=0;
function contentEnd(){
  const last=tl.lastElementChild; if(!last) return 0;
  return last.getBoundingClientRect().bottom - tl.getBoundingClientRect().top + tl.scrollTop;
}
function atBottom(){ return tl.scrollTop + tl.clientHeight >= contentEnd() - 12; }
function paintJump(){ jumpEl.classList.toggle('on', !stick); }
function scroll(){
  if(stick){ tl.scrollTop = tl.scrollHeight; }
  else { unseen++; }
  paintJump();
}
jumpEl.onclick=()=>{ stick=true; unseen=0; tl.scrollTop=tl.scrollHeight; paintJump(); };
tl.addEventListener('scroll',()=>{ const b=atBottom(); if(b!==stick){ stick=b; if(b) unseen=0; paintJump(); } });
// 输入区高度是变的（排队灯、多行输入），正文的底部留白必须跟着量，不能写死
function fitDock(){
  // 空态的 footer 是 flex:1（整块撑满），它的高度不是“卡片高度”，不能拿来算底部留白
  if(document.body.classList.contains('empty')){ mainEl.style.setProperty('--padb','24px'); return; }
  const h=footerEl.offsetHeight+10;
  mainEl.style.setProperty('--padb', h+'px');
}
// 输入框要和正文落在同一条竖线上：滚动条宽度由 WebEngine 自己算，不能靠 CSS 百分比猜，
// 所以直接量 #tl 的内容盒，再把 dock 平移过去（空态不参与，仍按居中旧规则）。
function fitCol(){
  const dock=document.querySelector('.dock'); if(!dock) return;
  if(document.body.classList.contains('empty')){ dock.style.maxWidth=''; dock.style.transform='none'; return; }
  const cs=getComputedStyle(tl);
  const pl=parseFloat(cs.paddingLeft)||0, pr=parseFloat(cs.paddingRight)||0;
  const inner=tl.clientWidth-pl-pr;
  const w=Math.min(820, inner);
  const x=pl+Math.max(0,(inner-w)/2);
  const fw=footerEl.clientWidth;
  const dx=(fw-w)/2-x;
  dock.style.maxWidth=w+'px';
  dock.style.transform='translateX('+(-dx)+'px)';
}
if(window.ResizeObserver){ new ResizeObserver(fitDock).observe(footerEl); }
window.addEventListener('resize',()=>{ fitDock(); fitCol(); });
function syncHint(){
  hint.textContent = document.body.classList.contains('empty')
    ? '发第一句之前可以改工作空间；发出后锁定，模型和模式随时能换'
    : (state==='awaiting' ? '等待你确认权限；直接发送会排在下一轮'
      : (state==='running' ? '运行中：直接发送会排队，输入框空时按钮变成「打断」'
        : 'Enter 发送 · Shift+Enter 换行'));
}
function syncEmpty(){
  // 只有“真的一无所有”才算空态：灰条提示、目录丢失卡这类内容不该把输入框拽回底部
  const hasBody = !!tl.querySelector('.u,.a,.perm,.tool');
  document.body.classList.toggle('empty', !hasTalk && !hasBody);
  // 空态连顶栏一起收，面板开着就跟着收，不然一屏空白右边挂一块预览
  if(!hasTalk && !hasBody && typeof pbtn!=='undefined' && pbtn && chat &&
     pbtn.classList.contains('on')) Promise.resolve(chat.panelToggle()).then(v=>panelState(!!v));
  syncHint();
  fitDock();
}
function el(tag, cls, text){ const d=document.createElement(tag); if(cls) d.className=cls; if(text!==undefined) d.textContent=text; return d; }
// 切到一条已有会话时，服务端 session/load 要 1~2 秒（进程重启 + 历史回传）。
// 本地有转录就先铺上，没有就先给一行“正在接回”，别让画面停在空白上——
// 空白的观感就是“卡了”，更糟的是会被当成刚新建的空会话。
let resumeNode=null, resumeTimer=null;
function showResume(){
  hideResume();
  resumeNode=el('div','resume','正在接回这条会话的历史…');
  tl.appendChild(resumeNode);
  resumeTimer=setTimeout(function(){
    if(resumeNode) resumeNode.textContent='历史还在回传，可以先继续发消息';
  },3000);
}
function hideResume(){
  if(resumeTimer){ clearTimeout(resumeTimer); resumeTimer=null; }
  if(resumeNode){ resumeNode.remove(); resumeNode=null; }
}
// 思考块：短的一行铺开，长的折起来（模型会把 diff 整段塞进 thought，铺开会淹没正文）
function addThought(text){
  const t=(text||'').trim(); if(!t) return;
  const node=document.createElement('div');
  if(t.length<=240 && (t.split('\n').length<=4)){
    node.className='thought'; node.textContent=t;
  } else {
    node.className='thq';
    const hd=el('div','th');
    hd.appendChild(el('span','ar','›'));
    // 折叠条的标题不能直接拿首行：diff/JSON 的首行是 "--- /dev/null" 这种机器话
    const one=t.split('\n')[0];
    const lab=/^(---|\+\+\+|diff |@@|\{|\[)/.test(one) ? '原始输出' : (one.length>90? one.slice(0,90)+'…' : one);
    hd.appendChild(el('span','one', lab));
    hd.appendChild(el('span','tiny', t.split('\n').length+' 行 · '+t.length+' 字'));
    const bd=el('div','tb',t);
    hd.onclick=()=>{ node.classList.toggle('open'); fitDock(); };
    node.appendChild(hd); node.appendChild(bd);
  }
  tl.appendChild(node);
  return node;
}
function sys(text, kind){ const n=el('div','note'+(kind?' '+kind:''),text); tl.appendChild(n); scroll(); }
function user(text, mark){ const d=el('div','u'+(mark?' mark':''),text); tl.appendChild(d); curA=null;
  TURN_IMGS=[];   // 新的一轮：上一轮的工具配图不能漏到这一轮来
  scroll(); }

// —— 最小 Markdown 渲染：不做完整方言，只覆盖模型实际会输出的那些 ——
function escHtml(s){ return s.replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;'); }
// 图片地址只放行 http(s) 与 data:image，别的（javascript:、file:）一律当普通文字
function imgSrc(u){ return /^(https?:|data:image\/)/i.test(u||'') ? u : ''; }
function attr(s){ return String(s||'').replace(/"/g,'&quot;').replace(/</g,'&lt;').replace(/>/g,'&gt;'); }
function figHtml(img,cap,src,defer){
  const u=imgSrc(img); if(!u) return '';
  const isData=/^data:/i.test(u);   // 内联图没有可跳转的页面，别包一层无效链接
  const href=isData ? '' : ((src && imgSrc(src)) ? src : u);
  // defer：先把地址放在 data-src，插入后再错峰拉。一次插六张同时发请求会撞 CDN 限流
  const inner='<img '+(defer?'data-src':'src')+'="'+attr(u)+'" alt="'+attr(cap)+'" loading="lazy" referrerpolicy="no-referrer">';
  return '<figure class="fig">'
       + (href? '<a href="'+attr(href)+'" target="_blank" rel="noopener">'+inner+'</a>' : inner)
       + (cap? '<figcaption>'+cap+'</figcaption>' : '') + '</figure>';
}
// —— 正文配图 ——
// ACP 的正文通道只有文字：模型把图交给工具结果（[Image](url) 成对结构），正文里只写
// “上图为……”这类指代。官方客户端的图文混排是它自己拼的，协议里没有这条。所以这里
// 反过来做：这一轮工具搜回来哪些图，就按顺序补进正文；正文不提图就收成末尾一条配图带。
let TURN_IMGS=[];
function pushTurnImgs(items){
  (items||[]).forEach(it=>{
    const u=imgSrc(it&&it.img); if(!u) return;
    if(TURN_IMGS.some(x=>x.img===u)) return;
    TURN_IMGS.push({img:u,cap:(it.cap||''),src:(it.src||'')});
  });
}
// 只认明确指向图片的说法；“图片”“图”这种泛词不算，否则正文里随便一句都会插图。
// 下行指代常见写法是“下面先放几张实拍图”，所以把“几张…图/照片”也算进来。
const FIG_REF=/(?:上|下)(?:图|面(?:这|那)?张)|如(?:图|下)|配图|图中|这(?:张|几[张幅])图|几[张幅][^。！？\n]{0,8}(?:实拍|参考|相关|实景)?(?:图|照片)/;
const FIG_PLURAL=/几[张幅]|这些|以下|如下|下面|一组/;
// 一批图同时设 src 会撞上图片 CDN 的瞬时并发限制，表现是"只有头一两张出来，其余空白"。
// 所以错峰设地址，失败再补两次，全失败就先留空（不画裂图框）。
function loadStaggered(root){
  const ims=Array.prototype.slice.call(root.querySelectorAll('img[data-src]'));
  ims.forEach((im,idx)=>{
    const src=im.getAttribute('data-src');
    im.removeAttribute('data-src');
    if(!src) return;
    let tries=0, dead=false;
    im.onerror=()=>{
      if(dead) return;
      if(++tries<3){
        setTimeout(()=>{ if(dead) return; im.removeAttribute('src');
          setTimeout(()=>{ if(!dead) im.src=src; }, 160*tries); }, 700*tries);
        return;
      }
      dead=true;
    };
    im.onload=()=>{ tries=0; };
    setTimeout(()=>{ if(!dead) im.src=src; }, Math.min(idx*90, 1200));
  });
}
// 搜索结果标题常是「主题-主题-素材-站点」的堆叠，原样当图注会把一长串站点名铺在图上
function cleanCap(s){
  let t=String(s||'').trim();
  if(!t) return '';
  const parts=t.split(/[-–—|｜_]/).map(x=>x.trim()).filter(Boolean);
  if(parts.length>1) t=parts[0];
  t=t.replace(/[（(]\s*[)）]/g,'').trim();
  if(t.length>32) t=t.slice(0,31)+'…';
  return t;
}
// 按字面相关度挑图：正文说“三潭印月”，就别把“断桥”那张放上去。
// 用 2 字组合求交集，够粗但足够把明显无关的候选排到后面；都没命中就按顺序取。
function pickFig(txt){
  const norm=x=>String(x||'').replace(/[^\u4e00-\u9fa5A-Za-z0-9]/g,'');
  const grams=x=>{ const t=norm(x), m={}; for(let i=0;i+1<t.length;i++){ const g=t.substr(i,2); m[g]=(m[g]||0)+1; } return m; };
  const tg=grams(txt);
  let best=-1, bestScore=0;
  TURN_IMGS.forEach((it,i)=>{
    if(it.used) return;
    const ig=grams(it.cap);
    let sc=0; Object.keys(ig).forEach(g=>{ if(tg[g]) sc++; });
    if(sc>bestScore){ bestScore=sc; best=i; }
  });
  if(best<0) best=TURN_IMGS.findIndex(it=>!it.used);
  if(best<0) return null;
  TURN_IMGS[best].used=true;
  return TURN_IMGS[best];
}
function spliceTurnFigs(body){
  if(!body || !TURN_IMGS.length) return;
  if(body.querySelector('figure.fig,img.inl')) return;   // 正文自己带了图，不重复添
  TURN_IMGS.forEach(it=>{ it.used=false; });
  const kids=Array.prototype.slice.call(body.children);
  let placed=0;
  kids.forEach(k=>{
    if(!/^(P|LI|BLOCKQUOTE|H[1-6])$/.test(k.tagName)) return;
    const txt=k.textContent||'';
    if(!FIG_REF.test(txt)) return;
    // “放几张”“如下图这组”说的是多张，只补一张会显得图文不符
    const take=FIG_PLURAL.test(txt) ? 3 : 1;
    let html='', n=0;
    for(let i=0;i<take;i++){
      const it=pickFig(txt); if(!it) break;
      html+=figHtml(it.img,cleanCap(it.cap),it.src,true); n++;
    }
    if(!html) return;
    // 多张并排时统一高度，否则竖图横图混在一起图注会高低错位
    k.insertAdjacentHTML('afterend', n>1 ? '<div class="figrow">'+html+'</div>' : html);
    placed+=n;
  });
  if(placed){ loadStaggered(body); return; }
  const rest=TURN_IMGS.filter(it=>!it.used).slice(0,6);
  if(!rest.length) return;
  let h='<div class="turnfigs"><div class="tflab">本轮配图 · 来自工具搜索结果</div><div class="tfrow">';
  rest.forEach(it=>{
    h+='<a href="'+attr(it.src||it.img)+'" target="_blank" rel="noopener" title="'+attr(cleanCap(it.cap))+'">'
      +'<img data-src="'+attr(it.img)+'" alt="'+attr(cleanCap(it.cap))+'" loading="lazy" referrerpolicy="no-referrer"></a>';
  });
  h+='</div></div>';
  body.insertAdjacentHTML('beforeend',h);
  loadStaggered(body);
}
function inlineMd(s){
  return s
    .replace(/!\[([^\]]*)\]\(((?:https?:\/\/|data:image\/)[^)\s]+)\)/g,
             (m,a,u)=>'<img class="inl" src="'+attr(u)+'" alt="'+attr(a)+'" loading="lazy" referrerpolicy="no-referrer">')
    .replace(/\[Image\]\(((?:https?:\/\/|data:image\/)[^)\s]+)\)/gi,
             (m,u)=>'<img class="inl" src="'+attr(u)+'" alt="" loading="lazy" referrerpolicy="no-referrer">')
    .replace(/`([^`]+)`/g, (m,a)=>'<code>'+a+'</code>')
    .replace(/\*\*([^*]+)\*\*/g, '<strong>$1</strong>')
    .replace(/\*([^*\n]+)\*/g, '<em>$1</em>')
    .replace(/~~([^~]+)~~/g, '<del>$1</del>')
    .replace(/\[([^\]]+)\]\((https?:\/\/[^)\s]+)\)/g, '<a href="$2" target="_blank" rel="noopener">$1</a>');
}
function mdBlocks(src){
  const lines = src.split('\n'), out=[];
  let para=[], list=null, quote=[], tbl=[];
  const flushPara=()=>{ if(para.length){ out.push('<p>'+inlineMd(para.join('<br>'))+'</p>'); para=[]; } };
  const flushList=()=>{ if(list){ out.push('<'+list.tag+'>'+list.items.map(i=>'<li>'+inlineMd(i)+'</li>').join('')+'</'+list.tag+'>'); list=null; } };
  const flushQuote=()=>{ if(quote.length){ out.push('<blockquote>'+inlineMd(quote.join('<br>'))+'</blockquote>'); quote=[]; } };
  const flushTbl=()=>{
    if(!tbl.length) return;
    const rows=tbl.filter(r=>!/^\s*\|?\s*:?-{2,}/.test(r));
    const cells=r=>r.replace(/^\s*\||\|\s*$/g,'').split('|').map(c=>inlineMd(c.trim()));
    out.push('<table><thead><tr>'+cells(rows[0]).map(c=>'<th>'+c+'</th>').join('')+'</tr></thead><tbody>'+
      rows.slice(1).map(r=>'<tr>'+cells(r).map(c=>'<td>'+c+'</td>').join('')+'</tr>').join('')+'</tbody></table>');
    tbl=[];
  };
  for(let i=0;i<lines.length;i++){
    const ln=lines[i];
    if(/^\s*\|/.test(ln)){ flushPara(); flushList(); flushQuote(); tbl.push(ln); continue; }
    if(tbl.length) flushTbl();
    if(!ln.trim()){ flushPara(); flushList(); flushQuote(); continue; }
    // 独占一行的 [Image](url)：豆包搜索结果的图片就是这种写法，后面一行是 [标题](页面) 或 [Source](页面)。
    // 标题当图注，Source 只当跳转链接；两行合成一张图，不吃掉别的段落。
    const im=ln.trim().match(/^\[Image\]\(((?:https?:\/\/|data:image\/)[^)\s]+)\)$/i);
    if(im){
      flushPara(); flushList(); flushQuote();
      let cap='', src='', j=i+1;
      while(j<lines.length && !lines[j].trim()) j++;
      if(j<lines.length && j<=i+2){
        const cm=lines[j].trim().match(/^\[([^\]]+)\]\((https?:\/\/[^)\s]+)\)$/);
        if(cm && !/^Image$/i.test(cm[1])){
          src=cm[2];
          if(!/^(Source|来源|图片源)$/i.test(cm[1])) cap=cm[1];
          i=j;
        }
      }
      const f=figHtml(im[1],cap,src);
      if(f) out.push(f); else out.push('<p>'+inlineMd(ln.trim())+'</p>');
      continue;
    }
    const h=ln.match(/^#{1,4} (.*)$/);
    if(h){ flushPara(); flushList(); flushQuote(); const lv=h[0].match(/^#+/)[0].length; out.push('<h'+lv+'>'+inlineMd(h[1])+'</h'+lv+'>'); continue; }
    if(/^---+$/.test(ln.trim())||/^\*\*\*+$/.test(ln.trim())){ flushPara(); flushList(); flushQuote(); out.push('<hr>'); continue; }
    const q=ln.match(/^&gt; |^> (.*)$/) || ln.match(/^>\s?(.*)$/);
    if(q){ flushPara(); flushList(); quote.push(q[1]); continue; }
    const li=ln.match(/^(\s*)([-*]|\d+\.)\s+(.*)$/);
    if(li){
      flushPara(); flushQuote();
      const tag = /\d/.test(li[2]) ? 'ol' : 'ul';
      if(!list || list.tag!==tag){ flushList(); list={tag,items:[]}; }
      list.items.push(li[3]); continue;
    }
    if(list || quote.length) { if(list) flushList(); if(quote.length) flushQuote(); }
    para.push(ln);
  }
  flushPara(); flushList(); flushQuote(); flushTbl();
  return out.join('');
}
function mdToHtml(src){
  // 代码块单独切：未闭合的最后一截也按代码块渲染，流式过程中不会突然跳样式
  const parts = src.split('```');
  let html='';
  parts.forEach((pt,i)=>{
    if(i%2===1){
      const nl=pt.indexOf('\n');
      const body = nl>=0 ? pt.slice(nl+1) : pt;
      html += '<pre><code>'+escHtml(body.replace(/\n$/,''))+'</code></pre>';
    } else {
      html += mdBlocks(escHtml(pt));
    }
  });
  return html;
}
let mdTimer=null;
function paintAgent(final){
  if(!curA) return;
  const body=curA.querySelector('.md');
  if(body) body.innerHTML = mdToHtml(curA._raw||'');
  // 配图只在收尾时补：流式过程中每 110ms 全量重绘 innerHTML，这时候插图会反复重新加载
  if(final && body) spliceTurnFigs(body);
  scroll();
}
function agent(text){
  if(!curA){
    curA=el('div','a');
    curA.appendChild(el('div','md'));
    curA._raw='';
    tl.appendChild(curA);
  }
  curA._raw = (curA._raw||'') + text;
  if(mdTimer) clearTimeout(mdTimer);
  mdTimer=setTimeout(()=>{ mdTimer=null; paintAgent(); },110);
  scroll();
}
function flushAgent(){ if(mdTimer){ clearTimeout(mdTimer); mdTimer=null; } paintAgent(true); }

// —— 产物卡 ——
// 只把“真的存在、且落在本会话工作目录里的文件”画成可点卡片。
// 普通外链、示例路径、/etc 之类由 C++ 侧复核，复核不过就不出现。
const ART_SEEN=new Set();
const ART_LABEL={md:'MD',html:'HTML',pdf:'PDF',image:'IMG',text:'TXT',office:'DOC'};
// 徽标按扩展名细分：都是 office 也不该全叫 DOC，表格、胶片得说自己是表格、胶片
function artLabel(p,k){
  const e=((p||'').match(/\.([A-Za-z0-9]+)$/)||[])[1]||'';
  const x=e.toLowerCase();
  if(['xls','xlsx','xlsm','ods','csv','tsv'].includes(x)) return 'XLS';
  if(['ppt','pptx','odp'].includes(x)) return 'PPT';
  if(['doc','docx','odt','rtf'].includes(x)) return 'DOC';
  return ART_LABEL[k]||'FILE';
}
// Write/Edit 这类工具给的是 JSON 参数，不是命令行：直接铺原文会把一屏填满
function prettyCmd(s){
  const t=(s||'').trim();
  if(!(t.startsWith('{') && t.endsWith('}'))) return t;
  try{ return JSON.stringify(JSON.parse(t), null, 2); }catch(_){ return t; }
}
function fmtSize(n){
  if(n===undefined||n===null) return '';
  if(n<1024) return n+' B';
  if(n<1048576) return (n/1024).toFixed(n<10240?1:0)+' KB';
  return (n/1048576).toFixed(1)+' MB';
}
function artCands(text){
  // 路径后面常紧跟中文（“/a/b.md的内容”），所以先锚定扩展名再回溯，不能靠空白切词
  const out=[];
  const re=/(?:~|\/)[^\s`'"()\[\]{}<>，。；：、！？「」『』《》]*?\.(?:md|markdown|html?|pdf|docx?|xlsx?|pptx?|od[stp]|png|jpe?g|webp|bmp|gif|txt|log|csv|tsv|json|yaml|yml|ini|conf|sh|py|c|h|cpp|js|ts|rs|go|java|css)(?![A-Za-z0-9_-])/gi;
  let m; while((m=re.exec(text))) out.push(m[0]);
  return out;
}
function sweepArtifacts(){
  tl.querySelectorAll('.a').forEach(node=>{
    if(node._artsDone || !node._raw) return;
    node._artsDone=1;
    const cands=artCands(node._raw).filter(p=>!ART_SEEN.has(p));
    if(!cands.length) return;
    cands.forEach(p=>ART_SEEN.add(p));
    Promise.resolve(chat.probeFiles(JSON.stringify(cands))).then(v=>{
      let items=[]; try{ items=JSON.parse(v||'[]'); }catch(_){}
      if(!items.length) return;
      const wrap=el('div','arts');
      items.forEach(a=>{
        const c=el('div','art');
        c.appendChild(el('span','ico'+(a.kind==='office'?' office':''), artLabel(a.path||a.p,a.kind)));
        const col=el('div');
        col.appendChild(el('div','nm', a.name));
        col.appendChild(el('div','mt2', fmtSize(a.size)+' · 点击预览'));
        c.appendChild(col);
        c.title=a.path;
        c.onclick=()=>{ if(chat) chat.openPreview(a.path); };
        wrap.appendChild(c);
      });
      node.appendChild(wrap);
      fitDock(); scroll();
    });
  });
}

// —— 每轮时间线：轮次 → 阶段 → 步骤 ——
// ACP 不提供层级：session/update 里没有 plan，tool_call 也没有 parentToolCallId。
// 所以硬数据只有“轮次”和“工具步骤”两级，中间那层“阶段”用模型在两批工具调用
// 之间输出的大段叙述当锚点切分；没有叙述就合并成一组，标题退化成“执行 N 步”。
// 绝不按语义猜“这是第几步”。
let turn=null, tick=null, stepMap={}, stepOrder=[];
const ICONS={
  read:'<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.25"><path d="M4 2.2h5l3 3v8.6H4z"/><path d="M9 2.2v3h3"/></svg>',
  execute:'<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.25"><rect x="2.2" y="3" width="11.6" height="10" rx="2"/><path d="M5 6.6l2 1.6-2 1.6M8.8 10h2.6"/></svg>',
  edit:'<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.25"><path d="M3 13l.8-2.6 6.9-6.9 1.8 1.8-6.9 6.9L3 13z"/></svg>',
  delete:'<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.25"><path d="M3 4.2h10M6 4.2V2.9h4v1.3M4.4 4.2l.5 8.9h6.2l.5-8.9"/></svg>',
  search:'<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.25"><circle cx="7" cy="7" r="3.4"/><path d="M10 10l3.2 3.2"/></svg>',
  other:'<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.25"><circle cx="8" cy="8" r="4"/><path d="M8 6v4"/></svg>'
};
function icon(kind, title){
  const t=title||'';
  if(kind==='read'||/读取|查看|read/i.test(t)) return ICONS.read;
  if(kind==='execute'||/执行|命令|shell|bash|run/i.test(t)) return ICONS.execute;
  if(kind==='edit'||/编辑|修改|写入|edit|write/i.test(t)) return ICONS.edit;
  if(kind==='delete'||/删除|移除|delete|remove/i.test(t)) return ICONS.delete;
  if(kind==='search'||/搜索|查找|search|grep/i.test(t)) return ICONS.search;
  return ICONS.other;
}
function fmtDur(ms){
  if(!isFinite(ms)||ms<0) return '—';
  const s=Math.round(ms/1000);
  if(s<1) return '不到 1 秒';
  if(s<60) return s+' 秒';
  const m=Math.floor(s/60), r=s%60;
  return r? m+' 分 '+r+' 秒' : m+' 分';
}
function turnText(t, now){
  const n=t.steps.length;
  // 服务端回放不带时间戳，算出来的“用时”全是 0，别拿 0 秒冒充真实耗时
  if(t.hist) return '历史记录 · '+n+' 步';
  const d=now-((t.end!==null&&t.end)?t.end:t.t0||now);
  if(t.end!==null) return '共用时 '+fmtDur(t.end-t.t0)+(n?' · '+n+' 步':'');
  return '进行中'+(n?' · '+n+' 步':'')+' · '+fmtDur(now-(t.t0||now));
}
// 折叠条一开始不建：本轮没有任何工具、也没有思考时，整条时间线不该出现。
function ensureBar(t){
  if(t.bar.style.display!=='none') return;
  t.bar.style.display='';
  if(tick) clearInterval(tick);
  tick=setInterval(()=>{ if(t.end===null){ t.ttxt.textContent=turnText(t, Date.now()); } },500);
}
let autoTurns=[];
function beginTurn(ts){
  // 上一轮的自动摊开在下一轮开始时收起，历史就不会越积越长
  autoTurns.forEach(t=>{ if(t.auto && t.open){ t.open=false; t.bar.className='tbar'; t.stages.style.display='none'; } });
  autoTurns.length=0;
  endTurn(null);
  const wrap=el('div','turn');
  const bar=el('div','tbar');
  bar.style.display='none';
  bar.appendChild(el('span','arw','▸'));
  const ttxt=el('span','ttx','进行中');
  bar.appendChild(ttxt);
  wrap.appendChild(bar);
  const stages=el('div','stages');
  stages.style.display='none';
  wrap.appendChild(stages);
  tl.appendChild(wrap);
  // 历史回放时这一轮先到的是回答文本：折叠条必须插在这轮内容之前，不能吊在答案下面
  if(anchor && anchor.parentNode===tl && wrap.previousElementSibling!==anchor){
    anchor.insertAdjacentElement('afterend', wrap);
  }
  anchor=null;
  // 用 self 而不是全局 turn：轮次结束后 turn 会被置空，折叠条仍要能点开
  const self={wrap,bar,ttxt,stages,phases:[],steps:[],open:false,auto:false,
              t0:ts||Date.now(),end:null,narr:'',cur:null};
  autoTurns.push(self);
  turn=self;
  bar.onclick=()=>{
    self.open=!self.open;
    bar.className='tbar'+(self.open?' open':'');
    stages.style.display=self.open?'':'none';
  };
  scroll();
}
// 从叙述里取阶段标题：去 Markdown 标记、取第一句、截断。太短的不当锚点。
function narrTitle(txt){
  let t=(txt||'').replace(/```[\s\S]*?```/g,' ').replace(/[`*_>#\-]/g,' ').replace(/\s+/g,' ').trim();
  if(t.length<6) return '';
  const cut=t.search(/[。！？；:：!?;]/);
  if(cut>6 && cut<40) t=t.slice(0,cut);
  if(t.length>30) t=t.slice(0,30)+'…';
  return t;
}
function newPhase(t, title){
  const ph=el('div','phase');
  const head=el('div','phead'+(title?' open':''));
  head.appendChild(el('span','par','▸'));
  const ptEl=el('span','pt', title||'');
  head.appendChild(ptEl);
  const pm=el('span','pm','');
  head.appendChild(pm);
  if(!title) head.style.display='none';
  const box=el('div','psteps'+(title?'':' flat'));
  ph.appendChild(head); ph.appendChild(box);
  t.stages.appendChild(ph);
  const o={title,head,pt:ptEl,pm,box,steps:[],open:!!title};
  head.onclick=()=>{ o.open=!o.open; head.className='phead'+(o.open?' open':''); box.style.display=o.open?'':'none'; };
  t.phases.push(o); t.cur=o;
  return o;
}
function phaseMeta(ph){
  if(!ph || !ph.title) return;
  const d=ph.steps.reduce((a,s)=>a+((s.dur!=null)?s.dur:(Date.now()-s.t0)),0);
  ph.pm.textContent=ph.steps.length+' 步 · '+fmtDur(d);
}
function endTurn(ts){
  if(!turn) return;
  const self=turn;
  if(tick){ clearInterval(tick); tick=null; }
  if(self.steps.length===0){
    // 没有工具也没有思考：纯问答轮，不要塞一条“开始/4 秒”的占位条
    self.wrap.remove();
    turn=null;
    return;
  }
  const lastT=self.steps.reduce((a,s)=>Math.max(a,s.t0||0),0);
  if(ts && lastT && ts<lastT) ts=lastT;
  if(self.end===null && self.t0) self.end=(ts && ts>self.t0) ? ts : Date.now();
  // 服务端回放里只有 tool_call 没有 tool_call_update：没有回传状态不等于还在跑
  self.steps.forEach(st=>{
    if(st.dur===null){
      st.dur=Math.max(0,(self.end||0)-(st.t0||0));
      st.nm.className='nm'; st.tg.className='tg'; st.tg.textContent='结束';
      st.tg.title='服务端未回传这一步的结束状态';
      st.tm.textContent=fmtDur(st.dur);
    }
  });
  self.phases.forEach(phaseMeta);
  self.ttxt.textContent=turnText(self, self.end);
  self.phases.forEach(phaseMeta);
  turn=null;
}
function stepLabel(e){
  // 模型自拟的标题经常是“继续处理任务中”这类过程语，导航价值低；
  // 有命令/路径时优先用“动词 + 实际操作对象”，没有再用原标题。
  const cmd=(e.cmd||'').trim().replace(/\s+/g,' ');
  const t=e.title||'';
  const generic=/继续|处理中|任务中|正在|准备/.test(t);
  if(cmd && (generic || !t)){
    const base=cmd.length>44? cmd.slice(0,44)+'…' : cmd;
    // CLI 把只读 bash 也归到 kind=read，这里按“命令行还是路径”再分一次，
    // 否则 “uname -a” 会被写成“读取 uname -a”，语义是错的。
    const shell=/\s/.test(cmd)||/^(ls|cat|date|uname|whoami|pwd|echo|grep|find|ps|df|du|git|npm|python3?|bash|sh|node|curl)\b/.test(cmd);
    if(shell) return '执行 '+base;
    if(/read/i.test(e.kind)||/读取|查看/.test(t)) return '读取 '+base;
    if(/execute/i.test(e.kind)) return '执行 '+base;
    if(/delete/i.test(e.kind)) return '删除 '+base;
    if(/edit/i.test(e.kind)||/write/i.test(e.kind)) return '编辑 '+base;
    if(/search/i.test(e.kind)) return '搜索 '+base;
    return base;
  }
  return t || cmd || e.kind || '工具';
}
function addStep(e){
  if(!turn) beginTurn(e.ts);
  ensureBar(turn);
  const nt=narrTitle(turn.narr);
  if(!turn.cur || nt) newPhase(turn, nt);
  turn.narr='';
  const row=el('div','step');
  const ic=el('span','ico'); ic.innerHTML=icon(e.kind, e.title);
  const nm=el('span','nm run', stepLabel(e));
  const tm=el('span','tm','');
  const tg=el('span','tg','运行中');
  const cv=el('span','cv2','›');
  cv.style.display='none';
  const hb=el('span','has','代码');
  hb.style.display='none';
  row.append(ic,nm,tm,hb,cv,tg);
  const box=el('div','scode');
  // t0 必须在这里落下：toolupd 那边是 (e.ts||Date.now())-s.t0，
  // 少了它整条时间线的耗时全是 NaN。
  const st={id:e.id,kind:e.kind,title:e.title,row,nm,tm,tg,cv,hb,box,code:null,out:null,cmd:'',open:false,
            t0:(e.ts||Date.now()),dur:null};
  if(e.id) stepMap[e.id]=st;
  stepOrder.push(st);
  row.onclick=()=>{
    if(!st.cmd && !st.out) return;
    st.open=!st.open;
    st.box.classList.toggle('on', st.open);
    st.cv.textContent=st.open?'⌄':'›';
    st.tg.title=st.open?'收起代码与输出':'展开代码与输出';
  };
  turn.cur.box.appendChild(row);
  turn.cur.box.appendChild(box);
  if(!turn.open){ turn.open=true; turn.auto=true; turn.bar.className='tbar open'; turn.stages.style.display=''; }
  turn.cur.steps.push(st);
  turn.steps.push(st);
  if(st.cmd) renderStepCode(st);
  phaseMeta(turn.cur);
  turn.ttxt.textContent=turnText(turn, Date.now());
  if(turn.phases.length>1 && !turn.open){ turn.open=true; turn.bar.className='tbar open'; turn.stages.style.display=''; }
  return st;
}
function renderStepCode(st){
  if(!st || (!st.cmd && !st.out)) return;
  st.box.innerHTML='';
  const lb=el('div','clab');
  lb.appendChild(el('span','lg', st.cmd?'shell':'out'));
  lb.appendChild(el('span',null, st.cmd? '命令原文':'工具输出'));
  if(st.out && st.cmd) lb.appendChild(el('span','tiny', st.out.split('\n').length+' 行输出'));
  if(st.cmd){
    const cp=el('span','cp','复制');
    cp.onclick=ev=>{ ev.stopPropagation(); if(chat) chat.copyText(st.cmd); cp.textContent='已复制';
                     setTimeout(()=>{cp.textContent='复制';},1200); };
    lb.appendChild(cp);
  }
  st.box.appendChild(lb);
  if(st.cmd) st.box.appendChild(el('pre',null,prettyCmd(st.cmd)));
  if(st.out){
    // 搜索类工具的输出里，图是 [Image](图地址) + 下一行 [标题](页面) 这样的成对结构。
    // 全塞进 <pre> 就只能看到一串链接，所以先把图对挑出来铺成缩略图墙，剩下的文字再进 <pre>。
    const mv=mediaFromOut(st.out);
    pushTurnImgs(mv.items);   // 正文收尾时按这批图补位（回放同样收，切回历史会话图才不消失）
    if(mv.items.length){
      const wall=el('div','imgwall');
      // 一次搜索能回来二十多张图，全部同时拉会撞上 CDN 的瞬时并发限制，
      // 表现是"头一张就裂"。所以错峰设 src，失败再补一次，两次都失败才降级成占位。
      mv.items.slice(0,30).forEach((it,idx)=>{
        const cell=el('div','cell');
        const a=document.createElement('a');
        a.href=(imgSrc(it.src)||imgSrc(it.img));
        a.target='_blank'; a.rel='noopener'; a.title=it.cap||it.img;
        const im=document.createElement('img');
        im.loading='lazy'; im.referrerPolicy='no-referrer';
        let tries=0, dead=false;
        im.onerror=()=>{
          if(dead) return;
          if(++tries<3){
            setTimeout(()=>{ if(dead) return; im.removeAttribute('src'); setTimeout(()=>{ if(!dead) im.src=it.img; },150); }, 800*tries);
            return;
          }
          dead=true;
          const b=el('div','bad','加载失败 · 点开原图');
          if(a.parentNode===cell) cell.replaceChild(b,a);
        };
        im.onload=()=>{ tries=0; };
        a.appendChild(im); cell.appendChild(a);
        if(it.cap) cell.appendChild(el('div','cap',it.cap));
        wall.appendChild(cell);
        setTimeout(()=>{ if(!dead) im.src=it.img; }, Math.min(idx*70, 1400));
      });
      st.box.appendChild(wall);
      if(mv.rest) st.box.appendChild(el('pre','out',mv.rest));
      // 有图的步骤默认摊开一次：否则图藏在折叠里，等于没修
      if(!st.autoOpened){ st.autoOpened=1; st.open=true; st.box.classList.add('on'); st.cv.textContent='⌄'; }
    } else {
      st.box.appendChild(el('pre','out',st.out));
    }
  }
  st.hb.style.display='';
  st.cv.style.display='';
}
// 把工具输出拆成「图片对」和「其余文本」
function mediaFromOut(out){
  const lines=(out||'').split('\n'), items=[], rest=[];
  for(let i=0;i<lines.length;i++){
    const t=lines[i].trim();
    const m=t.match(/^\[Image\]\((https?:\/\/[^)\s]+)\)$/i);
    if(m && imgSrc(m[1])){
      let cap='', src='', j=i+1;
      while(j<lines.length && !lines[j].trim()) j++;
      if(j<lines.length && j<=i+2){
        const cm=lines[j].trim().match(/^\[([^\]]+)\]\((https?:\/\/[^)\s]+)\)$/);
        if(cm && !/^Image$/i.test(cm[1])){
          src=cm[2];
          if(!/^(Source|来源|图片源)$/i.test(cm[1])) cap=cm[1];
          i=j;
        }
      }
      items.push({img:m[1],cap,src});
      continue;
    }
    rest.push(lines[i]);
  }
  return {items, rest:rest.join('\n').replace(/\n{3,}/g,'\n\n').trim()};
}
function findStep(id){
  if(!turn) return null;
  return turn.steps.find(s=>s.id===id) || null;
}
function setState(s){
  state=s;
  // 空闲是默认态，不是一个需要汇报的事件：不画。运行/等待确认/连接中才占位。
  const map={idle:['',''],running:['运行中','run'],awaiting:['等待确认','warn'],connecting:['连接中','']};
  const [label,cls]=map[s]||['',''];
  const show=!!label;
  badge.textContent=label; badge.className='chip '+(cls==='warn'?'warn':'');
  badge.style.display=show?'':'none';
  dot.className='dot '+(cls==='run'?'run':'');
  dot.style.display=show?'':'none';
  // 侧栏那颗小灯跟顶栏语义走：连上绿、等你拍板黄、没连上灰
  const bs=document.getElementById('brandSt');
  if(bs) bs.className='bstat '+(s==='connecting'?'':s==='awaiting'?'warn':'on');
  // 模型/强度只在本轮结束后可改：运行中改模型服务端行为未定义，不给用户埋这个坑
  modelBtn.disabled = effortBtn.disabled = (s==='running'||s==='awaiting');
  syncHint();
  syncAct();
}
function ago(iso){
  if(!iso) return '刚刚';
  const d=new Date(iso); if(isNaN(d)) return iso;
  const s=Math.floor((Date.now()-d.getTime())/1000);
  if(s<60) return '刚刚';
  if(s<3600) return Math.floor(s/60)+' 分钟前';
  if(s<86400) return Math.floor(s/3600)+' 小时前';
  return Math.floor(s/86400)+' 天前';
}
function dayKey(iso){
  const d=new Date(iso||''); if(isNaN(d)) return '更早';
  const t=new Date(); const y=new Date(); y.setDate(t.getDate()-1);
  const same=(a,b)=>a.getFullYear()===b.getFullYear()&&a.getMonth()===b.getMonth()&&a.getDate()===b.getDate();
  if(same(d,t)) return '今天'; if(same(d,y)) return '昨天';
  if((t-d)/86400000 < 7) return '本周';
  return '更早';
}
function isProject(c){ return c && !/^\/(home|root)\/[^/]*\/?$/.test(c) && c!=='/'; }
function pathBase(p){ if(!p) return ''; const a=String(p).split('/').filter(Boolean); return a.length?a[a.length-1]:p; }
// 会话清单：搜索过滤；工作空间只在与会话默认目录不同时才标一行小字
let SESS_ITEMS=[], DEF_CWD='';
function sessMatch(it, q){ if(!q) return true;
  return ((it.title||'')+' '+(it.cwd||'')).toLowerCase().indexOf(q.toLowerCase())>=0; }
// 会话行按 uuid 复用（keyed diff）：只改变化的那几行。
// 动机不是毫秒数（24 行全量重建实测仅 0.3ms），而是：
// 每一轮结束、每 60 秒的校准都会推一次 sessions，全量重建会把侧栏滚动位置弹回顶部，
// 正在改名的输入框也会被替换掉。
const SROW=new Map();    // uuid -> {row, tx, ag, pil, dot, del, it, sig}
const SGRP=new Map();    // 分组名 -> 标题元素
let SROW_DEF='';         // 上次渲染时的默认目录，变了就重算 pill
function srowSig(it){
  return [it.title||'', it.mode||'', it.dead?1:0, it.current?1:0, it.cwd||'',
          it.waiting?1:0, it.run?1:0, it.unread?1:0].join('\u0001');
}
function srowBuild(){
  const row=el('div','srow');
  const tt=el('div','t');
  const dot=el('span','sd'); dot.style.display='none'; tt.appendChild(dot);
  const tx=document.createElement('span'); tt.appendChild(tx);
  row.appendChild(tt);
  const m=el('div','m');
  const ag=el('span',null,''); m.appendChild(ag);
  const pil=el('span',null,''); m.appendChild(pil);
  row.appendChild(m);
  const ren=el('span','ren','✎'); ren.title='重命名';
  const del=el('span','del','🗑');
  row.appendChild(ren); row.appendChild(del);
  const rec={row,tx,ag,pil,dot,del,it:null,sig:''};
  row.__rec=rec;
  ren.onclick=ev=>{ ev.stopPropagation();
    const cur=rec.it; if(!cur) return;
    const box=document.createElement('input'); box.className='renin'; box.value=cur.title||'';
    rec.tx.replaceWith(box); box.focus(); box.select();
    let don=false;
    const finish=(ok)=>{ if(don) return; don=true;
      const v=box.value.trim();
      box.replaceWith(rec.tx);
      // 输入框换回文本节点后行结构已恢复，只让标题重算，不要丢缓存
      // ——丢了缓存会在旁边多长出一条重复的行
      rec.sig='';
      if(ok && v && v!==cur.title){ cur.title=v; if(chat) Promise.resolve(chat.renameSessionTo(cur.uuid,v)); }
      renderSessions(SESS_ITEMS); };
    box.onkeydown=e=>{ if(e.key==='Enter'){ e.preventDefault(); finish(true); }
                       else if(e.key==='Escape'){ e.preventDefault(); finish(false); } };
    box.onblur=()=>finish(true);
  };
  del.onclick=ev=>{ ev.stopPropagation();
    const cur=rec.it; if(cur && !cur.current && chat) chat.deleteSession(cur.uuid); };
  row.onclick=()=>{ const cur=rec.it; if(cur && chat) chat.openSession(cur.uuid); };
  return rec;
}
function srowUpdate(rec,it){
  const sig=srowSig(it);
  if(sig!==rec.sig){
    rec.sig=sig; rec.it=it;
    rec.row.className='srow'+(it.current?' cur':'')+(it.dead?' dead':'');
    rec.row.dataset.uuid=it.uuid||'';
    rec.tx.textContent=it.title||'(未命名)';
    const cls=!it.current&&(it.waiting||it.run||it.unread)
      ? 'sd'+(it.waiting?' wait':it.run?' run':' un') : 'sd';
    if(rec.dot.className!==cls) rec.dot.className=cls;
    rec.dot.style.display = cls==='sd' ? 'none' : '';
    rec.dot.title = it.waiting?'这条会话在等一个权限确认':it.run?'后台运行中':'跑完了，还没看';
    rec.pil.innerHTML='';
    const base=pathBase(it.cwd);
    if(base && DEF_CWD && it.cwd!==DEF_CWD) rec.pil.appendChild(el('span','pill',base));
    if(it.mode && it.mode!=='default') rec.pil.appendChild(el('span','pill','MODE_NAME'[it.mode]||it.mode));
    if(it.dead) rec.pil.appendChild(el('span','pill warn','云端已删除'));
    if(it.current){ rec.del.className='del off'; rec.del.title='当前会话不能删；先接回别的会话再删'; }
    else { rec.del.className='del';
           rec.del.title=it.dead?'从本地删除（云端已没有）':'删除（含服务端记录）'; }
  }
  rec.it=it;
  const a=ago(it.lastActive);
  if(rec.ag.textContent!==a) rec.ag.textContent=a;   // 时间会自然变，单独更新
}
function renderSessions(items){
  SESS_ITEMS=items||[];
  const q=(sqEl&&sqEl.value||'').trim();
  current=(items||[]).find(x=>x.current)||null;
  const shown=(items||[]).filter(it=>sessMatch(it,q));
  // 搜索态或分组变了才需要动结构；否则原地更新
  if(!shown.length){
    listEl.textContent='';
    SROW.clear(); SGRP.clear();
    listEl.appendChild(el('div','tiny', q?'没有匹配「'+q+'」的会话':'还没有会话。发出第一句后会自动登记。'));
    return;
  }
  if(SROW_DEF!==DEF_CWD){ // 默认目录变了，所有 pill 都要重算
    SROW_DEF=DEF_CWD;
    SROW.forEach(r=>{ r.sig=''; });
  }
  const order=['今天','昨天','本周','更早'];
  const groups={};
  shown.forEach(it=>{ const k=dayKey(it.lastActive); (groups[k]=groups[k]||[]).push(it); });
  const keep=new Set(shown.map(x=>x.uuid));
  SROW.forEach((rec,u)=>{ if(!keep.has(u)){ rec.row.remove(); SROW.delete(u); } });
  order.forEach(k=>{
    if(!groups[k]) return;
    let g=SGRP.get(k);
    if(!g){ g=el('div','grp',k); SGRP.set(k,g); }
    listEl.appendChild(g);   // appendChild 对已有节点就是移动，顺序立刻对上
    groups[k].forEach(it=>{
      // 没有 uuid 的记录（理论上不该有）用一个序号占位，否则会全塌成同一行
      const u=it.uuid||('#'+groups[k].indexOf(it));
      let rec=SROW.get(u);
      if(!rec){ rec=srowBuild(); SROW.set(u,rec); }
      srowUpdate(rec,it);
      listEl.appendChild(rec.row);
    });
  });
  SGRP.forEach((g,k)=>{ if(!groups[k]){ g.remove(); SGRP.delete(k); } });
}
const MODE_NAME={default:'Always ask',auto:'Ask when risky',plan:'Plan',bypass_permissions:'Allow all'};
const EFFORT_NAME={low:'Low',medium:'Medium',high:'High',xhigh:'XHigh',max:'Max'};
const pbtn=document.getElementById('pbtn');
function panelState(on){ if(!pbtn) return;
  pbtn.classList.toggle('on', !!on);
  pbtn.title=on?'收起预览面板':'打开预览面板'; }
if(pbtn) pbtn.onclick=()=>{ if(chat) Promise.resolve(chat.panelToggle()).then(v=>panelState(!!v)); };
document.getElementById('newBtn').onclick=()=>{ if(chat) chat.newSession(); };
sqEl.addEventListener('input',()=>renderSessions(SESS_ITEMS));

// —— 顶栏三个下拉：自定义面板，才能把真实字段（默认/高速/上次/档位范围）标出来 ——
let CFG={}, META={}, MODEL_LAST='', modeCur='default';
function closeMenus(){ [modelMenu,effortMenu,modeMenu].forEach(m=>m.classList.remove('on')); }
document.addEventListener('click', ev=>{ if(!ev.target.closest || !ev.target.closest('.sel')) closeMenus(); }, true);
document.addEventListener('keydown', ev=>{ if(ev.key==='Escape') closeMenus(); });
function toggleMenu(menu){ const on=menu.classList.contains('on'); closeMenus(); if(!on) menu.classList.add('on'); }
function effRange(list){
  if(!list || !list.length) return '';
  const f=EFFORT_NAME[list[0]]||list[0], l=EFFORT_NAME[list[list.length-1]]||list[list.length-1];
  return f===l ? f : (list.length===2 ? f+'/'+l : f+'–'+l);
}
function pick(o, menu, onPick){
  const it=el('div','mi'+(o.on?' on':''));
  it.appendChild(el('span','nm2',o.name));
  (o.tags||[]).forEach(t=>it.appendChild(el('span','mt'+(t[1]?' '+t[1]:''),t[0])));
  if(o.right) it.appendChild(el('span','rng',o.right));
  it.onclick=ev=>{ ev.stopPropagation(); closeMenus(); if(!o.on) onPick(); };
  menu.appendChild(it);
}
function buildModelMenu(){
  modelMenu.innerHTML='';
  const m=CFG.model; if(!m||!m.options) return;
  m.options.forEach(o=>{
    const meta=META[o.value]||{};
    const nm=o.name||o.value;
    pick({name:nm, on:o.value===m.currentValue,
          tags:[[meta.d?'默认':'', meta.d?'dft':''], [/高速|highspeed/i.test(nm+' '+o.value)?'高速':'', 'fast'],
                [MODEL_LAST && o.value===MODEL_LAST ? '上次':'', '']].filter(t=>t[0]),
          right:effRange(meta.e)},
         modelMenu, ()=>{ tried={}; want.model=o.value; if(chat) chat.setConfig('model', o.value); });
  });
}
function buildEffortMenu(){
  effortMenu.innerHTML='';
  const e=CFG.effort; if(!e||!e.options) return;
  e.options.forEach(o=>{
    const nm=EFFORT_NAME[o.value]||o.name||o.value;
    pick({name:nm, on:o.value===e.currentValue}, effortMenu, ()=>{ tried={}; want.effort=o.value; if(chat) chat.setConfig('effort', o.value); });
  });
}
function buildModeMenu(){
  modeMenu.innerHTML='';
  Object.entries(MODE_NAME).forEach(([v,n])=>{
    pick({name:n, on:v===modeCur}, modeMenu, ()=>{ tried={}; want.mode=v; if(chat) chat.setMode(v); });
  });
}
modelBtn.onclick=ev=>{ ev.stopPropagation(); if(!modelBtn.disabled){ buildModelMenu(); toggleMenu(modelMenu); } };
effortBtn.onclick=ev=>{ ev.stopPropagation(); if(!effortBtn.disabled){ buildEffortMenu(); toggleMenu(effortMenu); } };
modeBtn.onclick=ev=>{ ev.stopPropagation(); buildModeMenu(); toggleMenu(modeMenu); };
function setMode(id){
  modeCur=id||'default';
  modeTxt.textContent=MODE_NAME[modeCur]||modeCur;
  buildModeMenu();
}
function renderConfig(opts, meta, last){
  // 服务端每次回全量：换模型会连带改 effort 的可用档位，所以两个都重填
  if(meta) META=meta;
  if(typeof last==='string') MODEL_LAST=last;
  const cfg={}; (opts||[]).forEach(c=>cfg[c.id||c.configId||'']=c);
  CFG=cfg;
  const m=cfg.model, e=cfg.effort;
  if(m && m.options){
    modelWrap.style.display='';
    const cur=(m.options||[]).find(o=>o.value===m.currentValue);
    modelTxt.textContent=(cur&&cur.name)||m.currentValue||'模型';
    modelTxt.title=modelTxt.textContent;
  } else modelWrap.style.display='none';
  if(e && e.options){
    effortWrap.style.display='';
    effortTxt.textContent=EFFORT_NAME[e.currentValue]||e.currentValue||'强度';
  } else effortWrap.style.display='none';
  buildModelMenu(); buildEffortMenu();
  reapplyWant();
}
// 服务端 session/new 会把配置打回默认：把用户刚才选的重新贴回去，只试一次，避免和服务端互相拉扯
function reapplyWant(){
  if(!CFG.model) return;
  const m=CFG.model, e=CFG.effort;
  if(want.model && m.currentValue!==want.model && tried.model!==want.model){
    tried.model=want.model; if(chat) chat.setConfig('model',want.model); return; }
  if(want.effort && e && e.currentValue!==want.effort && tried.effort!==want.effort){
    tried.effort=want.effort; if(chat) chat.setConfig('effort',want.effort); return; }
  if(want.mode && modeCur!==want.mode && tried.mode!==want.mode){
    tried.mode=want.mode; if(chat) chat.setMode(want.mode); }
}
function toolCard(e){
  let card=tools[e.id];
  if(!card){
    card=el('div','tool'); const bar=el('div','bar');
    bar.style.cursor='pointer';
    const tag=el('span','tag',e.title||'工具');
    const cmdEl=el('span',null,e.cmd||''); cmdEl.style.opacity='.85';
    bar.appendChild(tag); bar.appendChild(cmdEl); bar.appendChild(el('span','spacer'));
    const fold=el('span','tag','展开'); bar.appendChild(fold);
    const st=el('span','tag','运行中'); bar.appendChild(st);
    card.appendChild(bar);
    const out=el('pre'); out.style.display='none'; card.appendChild(out);
    tl.appendChild(card);
    const rec={card,out,st,fold,cmdEl,open:false};
    bar.addEventListener('click',()=>{ rec.open=!rec.open; out.style.display=rec.open?'block':'none';
      fold.textContent=rec.open?'收起':'展开'; });
    tools[e.id]=rec;
  }
  return tools[e.id];
}
// 历史渲染：启动时的本地回放、以及点击历史会话时的本地预载，都走这里
function renderHistory(items){
  replaying=true;
  items.forEach(it => {
    if(it.t==='note' && /ACP 进程退出/.test(it.text||'')) return;
    if(it.t==='tool' && !it.title && !it.cmd) return;
    if(it.t==='done' && it.reason==='error') return;   // 关窗导致的传输层报错，不是真的执行失败
    if(['user','chunk','thought','tool','toolupd','cmd','done'].includes(it.t)) onEvt(it);
  });
  // 历史里如果最后一轮没有 done（进程被杀、日志开得晚），
  // 折叠条会永远停在“进行中”；收口成“未收尾”，不留假象。
  if(turn){
    if(tick){ clearInterval(tick); tick=null; }
    if(turn.steps.length===0){
      turn.wrap.remove();
    } else {
      // session/load 不重放 tool_call_update：这些步骤的结局我们没拿到。
      // 说“未记录”是诚实，说“运行中”是撒谎（它们早就停了）
      turn.steps.forEach(st=>{
        if(!st.tg || st.tg.textContent!=='运行中') return;
        st.tg.className='tg hist'; st.tg.textContent='未记录';
        st.tg.title='接回会话时服务端没有回传这一步的结束状态';
        st.tm.textContent='';
      });
      turn.ttxt.textContent='上一轮 · 未记录收尾';
      // 老日志里的工具是“卡片”形态（不是步骤条），同样没有回传结局
      Object.keys(tools||{}).forEach(id=>{
        const rec=tools[id];
        if(rec && rec.st && rec.st.textContent==='运行中'){
          rec.st.textContent='未记录';
          rec.st.title='接回会话时服务端没有回传这一步的结束状态';
        }
      });
    }
    turn=null;
  }
  // 存档里最后一轮常常没有 done（进程被杀、日志开得晚）。正文的配图是在收尾时补的，
  // 不在这里补一次，切回历史会话就会看到“正文该有图却没图”。
  if(curA) flushAgent();
  replaying=false;
  hasTalk = items.some(it=>it.t==='user');
  syncEmpty();
  const last = tl.lastElementChild;
  if(last) last.scrollIntoView(false);
  // 接回历史一律停在最新一条；上面的回到底部浮钮此时不该亮
  stick=true; unseen=0; tl.scrollTop=tl.scrollHeight; paintJump();
  sweepArtifacts();
}
// 本地预载只是“先给你看”，服务端历史一到就整块换掉，避免两份内容叠在一起
function dropPreload(){
  preloading=false;
  tl.innerHTML=''; tools={}; perms={}; curA=null; turn=null;
  stepMap={}; stepOrder=[]; anchor=null; ART_SEEN.clear();
}
function onEvt(e){
  switch(e.t){
    case 'ready':
      preloading=false; keepLocal=false; hideResume();
      // 接回老会话时服务端会先把历史 update 灌下来、再 ready：到这里这一轮已经结束了
      if(turn){ turn.hist=true; endTurn(e.ts); }
      document.getElementById('conn').textContent='已连接 doubao acp';
      // session id 对用户没有意义，只留作 hover 线索
      if(e.cli) document.getElementById('ttl').title='session #'+e.cli;
      document.getElementById('cwd').textContent=e.cwd;
      if(!wsState || !wsState.cwd) renderWs({cwd:e.cwd,editable:true,recent:[],places:[]});
      if(e.title) document.getElementById('ttl').textContent=e.title;
      setMode(e.mode||'default');
      closeMenus();
      setState('idle'); syncEmpty(); fitDock(); fitCol(); break;
    case 'sessions': {
      renderSessions(e.items||[]); fitCol();
      const cur=(e.items||[]).find(x=>x.current);
      if(cur && cur.cli) document.getElementById('ttl').title='session #'+cur.cli;
      if(cur && cur.title) document.getElementById('ttl').textContent=cur.title;
      break; }
    case 'switch':
      tl.innerHTML=''; tools={}; perms={}; curA=null; turn=null; stepMap={}; stepOrder=[];
      anchor=null; preloading=false; keepLocal=false; ART_SEEN.clear();
      hideResume();
      if(tick){ clearInterval(tick); tick=null; }
      document.getElementById('ttl').textContent=e.title||'新会话';
      document.getElementById('meta').textContent='';
      closeWs(); closeMenus();
      // e.uuid 非空 = 接回一条已经有内容的会话：这里绝不能退回“想让它做什么？”
      // 空态，否则点一下老会话先看到的是新建页，1~2 秒后才出现内容，观感就是卡。
      hasTalk=!!e.uuid; syncEmpty();
      if(e.uuid) showResume();
      // 不弹“已新建/已接回”提示：标题、侧栏高亮、只读 chip 已经把状态说清楚了，
      // 多一条灰条只会让人以为出了状况（此前新建会话时就被误读成“会话中断”）。
      break;
    case 'mode': if(e.current) setMode(e.current); break;
    case 'config': renderConfig(e.items||[], e.meta, e.last); break;
    case 'chunk':
      if(keepLocal && !replaying) break;   // 服务端历史与本地转录重复，以本地为准
      if(preloading && !replaying) dropPreload();
      if(!turn && !anchor) anchor=tl.lastElementChild;
      if(turn) turn.narr+=e.text; agent(e.text); break;
    case 'thought': { if(keepLocal && !replaying) break;
      if(preloading && !replaying) dropPreload();
      if(!turn && !anchor) anchor=tl.lastElementChild;
      if(turn) turn.narr+=e.text;
      addThought(e.text); curA=null; scroll(); break; }
    case 'tool': {
      if(keepLocal && !replaying) break;
      if(preloading && !replaying) dropPreload();
      if(!turn && !anchor) anchor=tl.lastElementChild;
      addStep(e);
      scroll(); break; }
    case 'toolupd': {
      const s=findStep(e.id);
      if(s){
        if(e.status==='completed'){ s.dur=(e.ts||Date.now())-s.t0; s.nm.className='nm'; s.tg.className='tg ok'; s.tg.textContent='完成'; }
        else if(e.status==='failed'){ s.dur=(e.ts||Date.now())-s.t0; s.nm.className='nm'; s.tg.className='tg bad'; s.tg.textContent='失败'; }
        if(s.dur!==null) s.tm.textContent=fmtDur(s.dur);
        if(e.out){
          s.out=e.out; renderStepCode(s);
          if(e.status==='failed'){ s.open=true; s.box.classList.add('on'); s.cv.textContent='⌄'; }
        }
        if(turn){ phaseMeta(turn.cur); turn.ttxt.textContent=turnText(turn, Date.now()); }
      }
      scroll(); break; }
    case 'perm': {
      // 权限卡对应的那一步标成“待确认”，让时间线上能看出卡在哪
      if(turn){
        const s=turn.steps.filter(x=>x.dur===null).pop();
        if(s){ s.tg.className='tg wait'; s.tg.textContent='待确认'; }
      }
      renderPerm(e); setState('awaiting'); break; }
    case 'elevrun': {
      // 真提权的执行结果。start 只是「授权框弹出来了」，done 才有退出码和输出。
      const card=perms[e.rid];
      if(e.state==='start'){
        if(card) card.appendChild(el('p','warn','系统授权框已弹出，输完密码就会在本机执行这一条。'));
        break;
      }
      const box=el('div','elevout'+(e.ok?'':' bad'));
      box.appendChild(el('div','elevhd', (e.ok?'已在本机执行 · 退出码 0':'执行失败 · 退出码 '+e.code)
        + '（Baozi 代跑，agent 看不到这次结果）'));
      if(e.cmd) box.appendChild(el('div','elevcmd', e.cmd));
      box.appendChild(el('pre',null,(e.out||'（没有输出）').slice(0,8000)));
      // 这句只会在一种情况下出现：Baozi 本身被塞进了带 NoNewPrivs 的环境里
      // （从某些终端/容器启动），pkexec 的 setuid 也被内核忽略。说清楚，别让人以为密码错了。
      if((e.out||'').indexOf('must be setuid root')>=0)
        box.appendChild(el('p','warn','这次失败跟密码无关：Baozi 自己被启动在了一个禁 setuid 的环境里。'
          + '从桌面图标/启动器重新打开它，这条就能正常弹授权框。'));
      tl.appendChild(box); scroll();
      break;
    }
    case 'permdone': {
      const c=perms[e.rid]; if(c) c.querySelectorAll('button').forEach(b=>b.disabled=true);
      const denied=(e.decision||'').indexOf('reject')===0;
      if(turn){
        const s=turn.steps.filter(x=>x.tg.classList.contains('wait')).pop();
        if(s && denied){ s.tg.className='tg bad'; s.tg.textContent='已拒绝'; }
        else if(s){ s.tg.className='tg'; s.tg.textContent='已允许'; }
      }
      if(e.decision==='allow_always'||e.decision==='reject_always') refreshLedger();
      if(e.decision==='allow_always') sys('已允许，之后同类操作不再询问','ok');
      else if(e.decision==='reject_always') sys('已拒绝，之后同类操作自动拒绝','warn');
      else if(denied) sys('已拒绝该操作','warn');
      else sys('已允许一次');
      delete perms[e.rid]; break; }
    case 'cmd': {
      // 命令原文往往比工具事件晚到一步：拿到后用它把“继续处理任务中”这类标签换成真实动作
      const sp=stepMap[e.id] || stepOrder[stepOrder.length-1];
      if(sp){
        const lab=stepLabel({kind:sp.kind,title:sp.title,cmd:e.cmd}); if(lab!==sp.nm.textContent) sp.nm.textContent=lab;
        if(e.cmd && e.cmd!==sp.cmd){ sp.cmd=e.cmd; renderStepCode(sp); }
      }
      break; }
    case 'user': user(e.text, e.mark); hasTalk=true; syncEmpty(); anchor=tl.lastElementChild; beginTurn(e.ts); break;
    case 'autoallow': {
      const b=document.getElementById('autoBadge');
      if(b) b.style.display=e.on?'':'none';
      if(e.on) sys('注意：本次以 --autoallow 启动，所有权限请求都会自动允许','bad');
      break; }
    case 'queue': renderQueue(e.items||[]); syncAct(); break;
    case 'interrupting': sys(e.text ? '已请求打断，等这一轮停下再发' : '已请求打断，停下后就切过去'); break;
    case 'done':
      // 这一轮已经结束，还挂在页面上的权限卡都是废的：再点会往一个
      // 已作废的 JSON-RPC id 回响应，服务端要么丢弃要么报错。
      Object.keys(perms).forEach(rid=>{
        const c=perms[rid]; if(!c) return;
        c.querySelectorAll('button').forEach(b=>b.disabled=true);
        c.style.opacity=.55;
      });
      perms={};
      if(e.reason==='cancelled') sys('已中断上一轮（副作用不回滚）','warn');
      else if(e.reason==='error') sys('本轮出错终止','bad');
      if(e.reason!=='end_turn') setState('idle');
      flushAgent();
      curA=null;
      endTurn(e.ts);
      sweepArtifacts();
      break;
    case 'preload': {
      const items=e.items||[];
      hideResume();
      if(!items.length) break;
      keepLocal=true;
      renderHistory(items);
      preloading=true;   // renderHistory 会清掉旗标，这里要重新立起来
      break; }
    case 'dir': renderWs(e); break;
    case 'dirmissing': dirmiss(e); break;
    case 'state': setState(e.state); break;
    case 'note': toast(e.text); break;
    case 'issue': addIssue(e.text); break;
    case 'transport': {
      // 会话启动时定下决策通道，整场不变。界面只需要知道"这次是谁在问"。
      transportMode=e.value||'';
      const b=document.getElementById('permBadge');
      if(b){ b.textContent = transportMode==='ask' ? 'Ask' : '本地'; b.style.display=''; }
      break; }
    case 'dead': deadAsk(e.uuid, e.title); break;
    case 'busy_choice': busyChoice(e); break;
  }
}
// 瞬时提示：浮在输入区上方，3 秒自己走，最多叠 3 条——不写进对话，也不该被当成一轮内容
// 云端已没有这条会话：这是状态，不是错误。给两个出口，别让用户自己猜
function busyChoice(e){
  // 忙碌期点侧栏：以前只有一句“先打断再切”，等于把决定权和操作步骤都丢回给用户。
  // 这里给二选一，默认安全项（等它跑完）在前，破坏性的那个明确写“会丢掉本轮”。
  const t=el('div','toast act');
  const txt=el('div','tx','这一轮还在跑，切到「'+(e.title||'另一条会话')+'」会丢掉它的上下文。');
  txt.appendChild(el('div','sub','等它跑完再切，或者现在打断并切过去（副作用不回滚）。'));
  const row=el('div','row');
  const wait=el('button','btn','等它跑完');
  const cut=el('button','btn dang','打断并切过去');
  const close=()=>{ t.classList.add('out'); setTimeout(()=>t.remove(),260); };
  wait.onclick=close;
  cut.onclick=()=>{ close(); if(chat) chat.switchNow(e.uuid||'', e.cwd||''); };
  row.append(wait,cut);
  t.appendChild(txt); t.appendChild(row);
  toastBox.appendChild(t);
  while(toastBox.children.length>3) toastBox.removeChild(toastBox.firstElementChild);
  setTimeout(()=>{ if(t.parentNode){ t.classList.add('out'); setTimeout(()=>t.remove(),260); } }, 12000);
}

function deadAsk(uuid, title){
  const t=el('div','toast act');
  const txt=el('div','tx','这条会话在云端已经不存在了（可能被别的客户端删掉）。');
  txt.appendChild(el('div','sub','本地记录还留着，要不要一起清掉？'));
  const row=el('div','row');
  const keep=el('button','btn','保留本地记录');
  const gone=el('button','btn pri','本地也删掉');
  keep.onclick=()=>{ t.classList.add('out'); setTimeout(()=>t.remove(),260); };
  gone.onclick=()=>{ if(chat) Promise.resolve(chat.deleteSession(uuid)); t.classList.add('out'); setTimeout(()=>t.remove(),260); };
  row.appendChild(keep); row.appendChild(gone);
  t.appendChild(txt); t.appendChild(row);
  toastBox.appendChild(t);
  while(toastBox.children.length>3) toastBox.removeChild(toastBox.firstElementChild);
  setTimeout(()=>{ if(t.parentNode){ t.classList.add('out'); setTimeout(()=>t.remove(),260); } }, 9000);
}
function addIssue(text){
  // 常驻横幅：同一条只显示一次，多条按行堆，用户点 ✕ 才算看过
  const bar=document.getElementById('isuBar'), tx=document.getElementById('isuTx');
  if(!bar||!tx||!text) return;
  for(const d of tx.children) if(d.textContent===text) return;
  tx.appendChild(el('div','',text));
  bar.classList.add('on');
}
(function(){
  const x=document.getElementById('isuX');
  if(x) x.onclick=()=>{ const b=document.getElementById('isuBar'); if(b) b.classList.remove('on'); };
})();
function toast(text){
  if(!text) return;
  const t=el('div','toast',text);
  toastBox.appendChild(t);
  while(toastBox.children.length>3) toastBox.removeChild(toastBox.firstElementChild);
  setTimeout(()=>{ t.classList.add('out'); setTimeout(()=>t.remove(), 260); }, 3000);
}
function renderPerm(e){
  const card=el('div','perm'+(e.level==='L3'?' lv3':''));
  card._lvl=e.level;
  const hd=el('div','hd');
  hd.appendChild(el('span',null,e.title||'需要你确认'));
  hd.appendChild(el('span','lv',e.level+' · '+e.kind));
  card.appendChild(hd);
  card.appendChild(el('code',null,e.cmd||'（该工具没有给出命令原文，只能按工具名判断）'));
  // 要提权、但沙箱里提不了权的命令：先把「允许也没用」说明白，再给一条能自己跑的路。
  // 之前是照常给「允许」，点完才看到「pkexec 没有 setuid 权限」——先许诺再打脸，
  // 比一开始就说清楚差。
  const elev=!!e.elevBlocked;
  const byAsk0=(e.transport||transportMode)==='ask';
  if(elev){
    const w=el('p','warn', '这条要 sudo / pkexec 提权，但命令跑在 NoNewPrivs 沙箱里，setuid 提权会被内核'
      + '直接忽略——「允许」也只会换来一句没有权限。真要清就复制到终端自己跑；或者拒绝，让它换个不需要提权的做法。');
    card.appendChild(w);
  }
  // 来源要说清：Ask 在线时请求是经它转来的，有排队、时效和台账；Ask 不在线时
  // 这里直接应答，没有跨会话记忆。同一个操作在两种模式下被问的次数不一样。
  const byAsk=(e.transport||transportMode)==='ask';
  if(!elev) card.appendChild(el('p',null, byAsk
    ? '请求经 Ask 转来。允许则本轮继续；拒绝则该步骤跳过，之后可在待答箱补答。'
    : '本地应答（Ask 未在线）。选「以后都」记在 Baozi 自己的一份表里，不影响 Ask 的策略。'));
  const row=el('div','row');
  if(elev){
    // agent 那边的进程提不了权，这条只能由 Baozi 自己在宿主机上跑——点一下才跑，
    // 跑完不记忆，结果只给用户看。不点就什么都不发生。
    const run=el('button','btn pri','用管理员权限执行');
    run.onclick=()=>{ run.disabled=true; run.textContent='等待系统授权…'; if(chat) chat.elevateRun(e.rid, e.cmd); };
    const cp=el('button','btn','复制命令');
    cp.onclick=()=>{ if(chat) chat.copyText(e.cmd); cp.textContent='已复制'; };
    const skip=el('button','btn','跳过这条');
    skip.onclick=()=>{ card.classList.add('done'); chat.permAnswer(e.rid,'reject'); };
    const tip=el('span','tiny','沙箱里没有「允许」；要跑就走宿主机');
    tip.style.marginLeft='auto';
    row.append(run,cp,skip,tip);
    card.appendChild(row);
    card.appendChild(el('p',null, byAsk0
      ? '请求经 Ask 转来。这条跨不出沙箱，Ask 也帮不上忙——拒绝这一步最省事。'
      : '本地应答（Ask 未在线）。这条跨不出沙箱——拒绝这一步，让它换个不需要提权的做法。'));
    tl.appendChild(card); perms[e.rid]=card; scroll();
    return;
  }
  const allow=el('button','btn pri','允许一次'), rej=el('button','btn','拒绝'), l3=el('button','btn dang','按住确认 · L3');
  let hold=null, t0=0;
  const fireHold=()=>{ if(hold){ clearInterval(hold); hold=null; } l3.textContent='按住确认 · L3'; };
  l3.addEventListener('mousedown', ev=>{
    if(e.level!=='L3') return;
    t0=Date.now(); hold=setInterval(()=>{
      const p=Math.min(1,(Date.now()-t0)/1200);
      l3.textContent=p>=1?'已确认':'按住 '+Math.round(p*100)+'%';
      if(p>=1){ fireHold(); chat.permAnswer(e.rid,'l3'); }
    },60);
  });
  ['mouseup','mouseleave'].forEach(k=>l3.addEventListener(k,()=>{ if(hold){ fireHold(); } }));
  if(e.level!=='L3'){ l3.style.opacity=.4; l3.title='仅 L3 需要按住确认'; }
  else {
    // 键盘早就不认 L3 的 Y，按钮却能一点就过——同一条确认两条路径两种摩擦。
    // 这里把普通按钮也关掉，只剩按住这一条路。
    allow.disabled=true; allow.style.opacity=.35; allow.title='L3 只能按住确认';
  }
  allow.onclick=()=>{ if(e.level==='L3') return; chat.permAnswer(e.rid,'allow'); };
  rej.onclick=()=>chat.permAnswer(e.rid,'reject');
  const kb=el('span','tiny', e.level==='L3'?'N 拒绝（L3 仍须按住或点按钮）':'Y 允许 · N 拒绝');
  kb.style.marginLeft='auto';
  row.append(allow,rej,l3,kb); card.appendChild(row);
  // 次要行：「以后都」只在服务端确实提供了这一档时才出现，
  // 免得按钮点了没反应——那种失效比不显示更糟。
  if(e.canAlways){
    const sub=el('div','sub');
    const a1=el('a',null,'以后都允许'), a2=el('a',null,'以后都拒绝');
    a1.onclick=()=>{ a1.textContent='已记下'; chat.permAnswer(e.rid,'allow_always'); };
    a2.onclick=()=>{ a2.textContent='已记下'; chat.permAnswer(e.rid,'reject_always'); };
    sub.append(a1,a2);
    sub.appendChild(el('span','src', byAsk?'Ask':'本地'));
    card.appendChild(sub);
  }
  tl.appendChild(card); perms[e.rid]=card; scroll();
}
function takeText(){ return inp.value.trim(); }
// 用户气泡一律由 C++ 推回来的 user 事件渲染：页面自己也画一遍就会重复两条。
function doSend(){
  const t=takeText(); if(!t) return; inp.value=''; fitInp();
  if(chat) chat.userSend(t);
  syncAct();
}

const actBtn=document.getElementById('actBtn'), qbar=document.getElementById('qbar');
function busyState(){ return state==='running'||state==='awaiting'; }
// 一个按钮两副面孔，和主流一致：有字就是发送（发送中也可以发，排在这一轮之后），
// 没字而这一轮在跑就是打断。不额外占一个位置——多摆一个 ■ 只是把同一个动作放两遍。
function syncAct(){
  const has = takeText().length>0, busy = busyState();
  const stopping = !has && busy;
  actBtn.className = 'send' + (stopping ? ' busy' : '');
  actBtn.textContent = stopping ? '■' : '↑';
  actBtn.title = stopping ? '打断这一轮 · Esc 停止并清空队列'
                : (busy ? '发送（排在这一轮之后）' : '发送');
  actBtn.disabled = !has && !busy;
}
actBtn.onclick=()=>{
  if(!chat) return;
  if(!takeText().length && busyState()){ actBtn.disabled=true; chat.interrupt(); return; }
  doSend();
};
function fitInp(){
  inp.style.height='auto';
  inp.style.height=Math.min(inp.scrollHeight,150)+'px';
}
inp.addEventListener('input',()=>{ syncAct(); fitInp(); });

function renderQueue(items){
  qbar.innerHTML='';
  (items||[]).forEach((t,i)=>{
    const p=el('div','qpill');
    p.appendChild(el('span','qdot'));
    p.appendChild(el('span','qt','排队 '+(i+1)+' · '+t));
    const go=el('span','qgo','立即打断发送');
    go.onclick=()=>{ if(chat) chat.sendNow(t); };
    const del=el('span','qdel','✕'); del.title='撤销这条';
    del.onclick=()=>{ if(chat) chat.dropQueued(i); };
    p.append(go,del);
    qbar.appendChild(p);
  });
  qbar.className='qbar'+((items||[]).length?' on':'');
}

// 工作目录显示开关：本地记住，不占服务端配置
const wsBox=document.getElementById('wsBox'), wsBtn=document.getElementById('wsBtn'),
      wsTx=document.getElementById('wsTx'), wsMenu=document.getElementById('wsMenu'),
      wsChip=document.getElementById('wsChip');
let wsState=null;
// 目录切换只在“还没说话”的空态出现：ACP 的 cwd 在 session/new 时绑死，
// 给已有内容的会话留一个能点的下拉，等于骗用户以为能原地换目录。
function wsBase(p){ if(!p) return ''; const a=String(p).split('/').filter(Boolean); return a.length? a[a.length-1] : p; }
function closeWs(){ wsMenu.className='menu left up'; }
function wsItem(label, sub, fn){
  const it=el('div','mi');
  it.appendChild(el('span',null,label));
  if(sub) it.appendChild(el('span','sub',sub));
  it.onclick=(ev)=>{ ev.stopPropagation(); fn(); };
  return it;
}
function renderWs(e){
  wsState=e;
  // 会话默认工作空间一旦知道，侧栏就只给“跑在别处”的会话挂小字
  if(e.cfg && e.cfg!==DEF_CWD){ DEF_CWD=e.cfg; renderSessions(SESS_ITEMS); }
  const base=wsBase(e.cwd)||'选择工作空间';
  wsTx.textContent=base; wsBtn.title=e.cwd||'';
  wsChip.textContent=base;
  wsChip.title=(e.cwd||'')+(e.editable?'':'（本会话工作目录，会话内不可更改）');
  // 目录只在一处出现：能改的时候在输入框里，锁定之后只留顶栏的身份 chip
  wsChip.parentNode && (wsChip.style.display=e.editable?'none':'');
  wsBox.style.display=e.editable?'':'none';
  if(!e.editable) closeWs();
}
function openWs(){
  if(!wsState||!wsState.editable) return;
  wsMenu.innerHTML='';
  const cur=wsState.cwd;
  wsMenu.appendChild(el('div','mlabel','最近使用'));
  const rec=(wsState.recent||[]).map(r=>r.path).filter(p=>p&&p!==cur).slice(0,5);
  if(rec.length) rec.forEach(p=>wsMenu.appendChild(wsItem(wsBase(p), p, ()=>pickWs(p))));
  else wsMenu.appendChild(el('div','mlabel','（还没有记录）'));
  wsMenu.appendChild(el('div','mlabel','常用位置'));
  (wsState.places||[]).forEach(pl=>{ if(pl.path===cur) return;
    wsMenu.appendChild(wsItem(pl.name, pl.path+(pl.path===wsState.default?'   · 默认':''), ()=>pickWs(pl.path))); });
  wsMenu.appendChild(el('div','msep'));
  wsMenu.appendChild(wsItem('浏览其他目录…','按目录层级挑',browseWs));
  if((wsState.cfg||'')!==cur) wsMenu.appendChild(wsItem('把当前设为默认','下次启动用它',()=>{
    closeWs(); Promise.resolve(chat.setDefaultCwd(cur));
  }));
  wsMenu.className='menu left up on';
}
function pickWs(p){ closeWs(); Promise.resolve(chat.newSessionAt(p)); inp.focus();
syncEmpty(); syncAct(); }
function browseWs(){
  closeWs();
  Promise.resolve(chat.pickDir(wsState.cwd)).then(v=>{ if(v) chat.newSessionAt(v); });
}
wsBtn.onclick=(ev)=>{ ev.stopPropagation(); if(/\bon\b/.test(wsMenu.className)) closeWs(); else openWs(); };
document.addEventListener('click',ev=>{ if(!wsMenu.contains(ev.target)&&ev.target!==wsBtn) closeWs(); });
function dirmiss(e){
  const card=el('div','perm'); const hd=el('div','hd');
  hd.appendChild(el('span',null,'这条会话的原工作目录已不存在'));
  hd.appendChild(el('span','lv','目录'));
  card.appendChild(hd);
  card.appendChild(el('code',null,e.cwd||''));
  card.appendChild(el('p',null,'工作目录在会话创建时就绑定了。选一个新目录接回，或直接改用默认目录；不会静默替你换掉。'));
  const row=el('div','row');
  const b1=el('button','btn pri','选择其它目录'), b2=el('button','btn','用默认目录接回');
  b1.onclick=()=>{ Promise.resolve(chat.pickDir(e.cwd)).then(v=>{ if(v){ card.remove(); chat.openSessionAt(e.uuid,v); } }); };
  b2.onclick=()=>{ card.remove(); chat.openSessionAt(e.uuid,e.fallback); };
  row.append(b1,b2); card.appendChild(row);
  tl.appendChild(card); scroll();
}

document.addEventListener('keydown', ev=>{
  if(state!=='awaiting') return;
  const tag=(document.activeElement&&document.activeElement.tagName)||'';
  if(tag==='INPUT'||tag==='TEXTAREA') return;
  const ids=Object.keys(perms); if(!ids.length) return;
  const rid=ids[ids.length-1], card=perms[rid]; if(!card) return;
  const k=(ev.key||'').toLowerCase();
  if(k==='y'){ ev.preventDefault(); if(card._lvl!=='L3') chat.permAnswer(rid,'allow'); }
  if(k==='n'){ ev.preventDefault(); chat.permAnswer(rid,'reject'); }
});
inp.addEventListener('focus', ()=>closeMenus());
inp.addEventListener('keydown', ev=>{
  if(ev.key==='Enter'&&!ev.shiftKey){ ev.preventDefault(); doSend(); }
  if(ev.key==='Escape'){ ev.preventDefault(); if(chat) chat.stop(); }
});
// 侧栏折叠：和窗口几何一样落在 config.json 里，重启后还是收起的样子。
// 收起后「新会话」按钮跟着一起走，所以顶栏最左边要有一个回来的入口。
const sideBtn=document.getElementById('sideBtn'), sideFold=document.getElementById('sidefold');
function applySide(off){ document.body.classList.toggle('sideoff', !!off); }
function toggleSide(){
  const off=!document.body.classList.contains('sideoff');
  applySide(off); if(chat) chat.setUiPref('baozi_side_collapsed', off?'1':'0');
}
if(sideBtn) sideBtn.onclick=toggleSide;
if(sideFold) sideFold.onclick=toggleSide;
document.addEventListener('keydown', ev=>{
  if((ev.ctrlKey||ev.metaKey) && (ev.key==='b'||ev.key==='B')){ ev.preventDefault(); toggleSide(); }
});
if(chat) Promise.resolve(chat.uiPref('baozi_side_collapsed')).then(v=>applySide(v==='1'));
inp.focus();
if(pbtn && chat) Promise.resolve(chat.panelSideOpen()).then(v=>panelState(!!v));
// 四态卡（P20）：missing / partial / broken / unauth；authed 时收起
function cliCard(s, extra){
  const c=document.getElementById('cli'); if(!c) return;
  const T={
    missing:{t:'未检测到豆包 CLI',d:'baozi 需要本机的 doubao 命令行。复制下面两条命令执行：第一条要求管理员认证，只装启动器；第二条不需要认证，把运行时下到你自己的目录。',
      cmd:"pkexec sh -c \"npm i -g '@bytedance/doubao-cli' --registry=https://registry.npmjs.org/ --ignore-scripts\"\nnode /usr/local/lib/node_modules/@bytedance/doubao-cli/scripts/install.cjs"},
    partial:{t:'豆包 CLI 已安装，运行时缺失',d:'启动器在，运行时没装好。补一条命令即可，不需要管理员权限。',
      cmd:'node /usr/local/lib/node_modules/@bytedance/doubao-cli/scripts/install.cjs'},
    broken:{t:'豆包 CLI 无法启动',d:'命令存在，但执行时报错。下面是原始错误。',cmd:''},
    unauth:{t:'豆包 CLI 未登录',d:'需要扫码登录之后才能开始会话。',cmd:''},
    acpfail:{t:'豆包 CLI 无法建立 ACP 通道',d:'命令能跑、登录也正常，但 acp serve 没完成 initialize 握手。常见原因：CLI 版本过旧、被安全策略拦住、或与代理配置打架。先单独跑下面这条，看它报什么：',cmd:'doubao acp serve -C /tmp'}
  };
  const v=T[s];
  if(!v){ c.className=''; c.innerHTML=''; return; }
  c.className='on'; c.innerHTML='';
  c.appendChild(el('div','t',v.t));
  c.appendChild(el('div','d',v.d));
  if(v.cmd){
    c.appendChild(el('div','cmd',v.cmd));
    const row=el('div','row');
    const cp=el('button','btn','复制命令');
    cp.onclick=()=>{
      const a=document.createElement('textarea'); a.value=v.cmd;
      document.body.appendChild(a); a.select();
      try{ document.execCommand('copy'); cp.textContent='已复制'; setTimeout(()=>cp.textContent='复制命令',1200); }catch(e){}
      document.body.removeChild(a);
    };
    row.appendChild(cp); c.appendChild(row);
  }
  if(extra) c.appendChild(el('div','err',String(extra)));
}
window.cliState=cliCard;
</script>
<style>
/* ---- Ask 卡片：引擎出数据，这里只负责画。视觉跟正文同一套浅色变量 ---- */
#askLayer{position:fixed;inset:0;z-index:60;display:none;align-items:center;justify-content:center;
  background:rgba(24,28,36,.28);backdrop-filter:blur(1.5px)}
#askLayer.on{display:flex}
.ask-card{width:min(560px,calc(100vw - 80px));max-height:calc(100vh - 80px);overflow:auto;
  background:var(--bg,#fff);border:1px solid var(--line,#e5e8ee);border-radius:14px;
  box-shadow:0 18px 48px rgba(24,28,36,.18);padding:18px 20px 14px;position:relative}
.ask-head{display:flex;align-items:flex-start;gap:8px;margin-bottom:6px}
.ask-lv{flex:none;font-size:11px;line-height:18px;padding:0 7px;border-radius:9px;
  background:#eef3ff;color:#3a63c8;border:1px solid #d9e3fb;margin-top:2px}
.ask-hl{flex:1;font-size:16px;font-weight:600;color:var(--txt,#1f2329);line-height:1.45}
.ask-x{flex:none;width:24px;height:24px;border:0;background:transparent;color:#9aa2ae;
  border-radius:6px;cursor:pointer;font-size:13px;line-height:1}
.ask-x:hover{background:#f0f2f6;color:#4a5261}
.ask-det{color:#5c6472;font-size:13px;line-height:1.65;margin:2px 0 10px;white-space:pre-wrap}
.ask-note{font-size:12.5px;color:#6b7381;background:#f7f8fa;border:1px solid #eceef3;
  border-radius:8px;padding:7px 10px;margin:0 0 8px;line-height:1.6}
.ask-note b{color:#4a5261;font-weight:600;margin-right:6px}
.ask-body{display:flex;flex-direction:column;gap:8px;margin-bottom:12px}
.ask-opt{display:flex;gap:10px;align-items:flex-start;border:1px solid var(--line,#e5e8ee);
  background:#fff;border-radius:10px;padding:10px 12px;cursor:pointer;transition:.12s}
.ask-opt:hover{border-color:#c9d6f5;background:#fbfcff}
.ask-opt.on{border-color:#3a63c8;background:#f4f7ff;box-shadow:inset 0 0 0 1px #3a63c8}
.ask-opt .k{flex:none;width:18px;height:18px;border-radius:50%;border:1.5px solid #cdd3dc;
  margin-top:2px;display:flex;align-items:center;justify-content:center;font-size:11px;color:#fff}
.ask-opt.on .k{background:#3a63c8;border-color:#3a63c8}
.ask-opt .t{flex:1;min-width:0}
.ask-opt .lb{font-size:13.5px;color:#1f2329;font-weight:500}
.ask-opt .cs{font-size:12px;color:#78808e;margin-top:2px;line-height:1.55}
.ask-opt .rec{font-size:11px;color:#2f7d4f;background:#eaf6ee;border:1px solid #cfe9d8;
  border-radius:8px;padding:0 6px;margin-left:6px}
.ask-foot{display:flex;align-items:center;gap:8px;border-top:1px solid #f0f2f5;padding-top:10px}
.ask-t{flex:1;font-size:12px;color:#9aa2ae}
.ask-btn{border:1px solid var(--line,#e5e8ee);background:#fff;color:#3d4553;border-radius:8px;
  padding:6px 14px;font-size:13px;cursor:pointer}
.ask-btn:hover{background:#f5f7fa}
.ask-btn.pri{background:#3a63c8;border-color:#3a63c8;color:#fff}
.ask-btn.pri:hover{background:#3358b2}
.ask-btn:disabled{opacity:.45;cursor:not-allowed}
.ask-inp{width:100%;border:1px solid var(--line,#e5e8ee);border-radius:8px;padding:8px 10px;
  font:13px/1.5 inherit;color:#1f2329;resize:vertical;min-height:56px}
</style>
<div id="askLayer" aria-hidden="true">
 <div class="ask-card" role="dialog" aria-modal="true" aria-labelledby="askHl">
  <div class="ask-head"><span class="ask-lv" id="askLv" style="display:none"></span>
   <span class="ask-hl" id="askHl"></span>
   <button class="ask-x" id="askX" title="关闭（这张票会转待答箱）">✕</button></div>
  <div class="ask-det" id="askDet"></div>
  <div id="askNotes"></div>
  <div class="ask-body" id="askBody"></div>
  <div class="ask-foot"><span class="ask-t" id="askT"></span>
   <button class="ask-btn" id="askUnsure">我不确定</button>
   <button class="ask-btn pri" id="askOk" disabled>确定</button></div>
 </div>
</div>
<script>
// Ask 卡片渲染：只认 payload 里的结构化字段，不猜语义。
// 回答原样回传（choice / picks / custom / unsure），作用域与去重都在 askd 里。
(function(){
  var st = null, tick = null;
  var L=document.getElementById('askLayer'), HL=document.getElementById('askHl'),
      LV=document.getElementById('askLv'), DET=document.getElementById('askDet'),
      NOTES=document.getElementById('askNotes'), BODY=document.getElementById('askBody'),
      TT=document.getElementById('askT'), OK=document.getElementById('askOk'),
      UN=document.getElementById('askUnsure'), X=document.getElementById('askX');

  function esc(s){ return String(s==null?'':s).replace(/[&<>"]/g, function(c){
    return {'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]; }); }

  function tone(){ if(!st) return; var ms=st.deadline-Date.now();
    if(ms<0) ms=0; var s=Math.round(ms/1000);
    TT.textContent = s>0 ? ('还有 '+Math.floor(s/60)+':'+String(s%60).padStart(2,'0')+' 就会转待答箱') : '已到期，正在转待答箱';
  }

  function pick(id){
    st.sel = (st.sel===id)? null : id;
    [].forEach.call(BODY.querySelectorAll('.ask-opt'), function(el){
      el.classList.toggle('on', el.getAttribute('data-id')===st.sel);
    });
    syncOk();
  }

  // 有选项块就必须选；只有文字/表单块时，必须真的写了东西才让提交。
  // 空提交会把"没作答"当成"同意"，这一步不能省。
  function syncOk(){
    var inp = document.getElementById('askInp');
    if(st.hasPick){ OK.disabled = !(st.sel || st.picks.size); return; }
    OK.disabled = inp ? !String(inp.value||'').trim() : false;
  }

  function block(b){
    var t=b.type||'';
    if(t==='choice_cards'||t==='cards'||t==='choice'){
      (b.items||[]).forEach(function(it){
        var el=document.createElement('div');
        el.className='ask-opt'; el.setAttribute('data-id', it.id||'');
        el.innerHTML='<span class="k">✓</span><span class="t"><span class="lb">'+esc(it.label||it.id)
          +(it.recommended?'<span class="rec">推荐</span>':'')+'</span>'
          +(it.consequence?'<div class="cs">'+esc(it.consequence)+'</div>':'')+'</span>';
        el.onclick=function(){ pick(it.id||''); };
        BODY.appendChild(el);
      });
      return true;
    }
    if(t==='multi_list'||t==='list'){
      (b.items||[]).forEach(function(it){
        var el=document.createElement('label');
        el.className='ask-opt'; el.setAttribute('data-id', it.id||'');
        el.innerHTML='<input type="checkbox" style="margin-top:3px">'
          +'<span class="t"><span class="lb">'+esc(it.label||it.id)+'</span>'
          +(it.consequence?'<div class="cs">'+esc(it.consequence)+'</div>':'')+'</span>';
        var cb=el.querySelector('input');
        cb.onchange=function(){
          if(cb.checked) st.picks.add(it.id); else st.picks.delete(it.id);
          if(b.max && st.picks.size>b.max){ cb.checked=false; st.picks.delete(it.id); }
          el.classList.toggle('on', cb.checked); syncOk();
        };
        BODY.appendChild(el);
      });
      return true;
    }
    if(t==='text'||t==='markdown'||t==='note'){
      var d=document.createElement('div'); d.className='ask-note'; d.textContent=b.text||b.value||'';
      BODY.appendChild(d); return true;
    }
    if(t==='form'||t==='input'){
      var ta=document.createElement('textarea'); ta.className='ask-inp'; ta.id='askInp';
      ta.placeholder=(b.fields&&b.fields[0]&&b.fields[0].placeholder)||'在这里写你的想法';
      ta.oninput=syncOk; BODY.appendChild(ta); return true;
    }
    return false;
  }

  window.askShow = function(ticket, payloadJson, deadlineMs){
    var p={}; try{ p=JSON.parse(payloadJson); }catch(_){}
    st={ticket:ticket, ask:p, sel:null, picks:new Set(), deadline:Date.now()+(deadlineMs||90000)};
    HL.textContent=p.headline||'需要你拍板';
    if(p.level){ LV.textContent=p.level; LV.style.display=''; } else LV.style.display='none';
    DET.textContent=p.detail||'';
    var notes='';
    if(p.why) notes+='<div class="ask-note"><b>为什么问</b>'+esc(p.why)+'</div>';
    if(p.impact) notes+='<div class="ask-note"><b>影响</b>'+esc(p.impact)+'</div>';
    NOTES.innerHTML=notes;
    BODY.innerHTML='';
    var drawn=0, hasPick=false;
    (p.blocks||[]).forEach(function(b){
      var t=b.type||'';
      if(block(b)){
        drawn++;
        if(b.items && (t==='choice_cards'||t==='cards'||t==='choice'||t==='multi_list'||t==='list'))
          hasPick = true;
      }
    });
    st.hasPick = hasPick;
    if(!drawn && p.mode!=='form' && p.mode!=='text'){
      var d=document.createElement('div'); d.className='ask-note';
      d.textContent='这张卡里的块 Baozi 还画不了，直接写你的选择，或到 Ask 窗口里看。';
      BODY.appendChild(d);
      var ta=document.createElement('textarea'); ta.className='ask-inp'; ta.id='askInp';
      ta.placeholder='直接写你的选择'; ta.oninput=syncOk; BODY.appendChild(ta);
    }
    if(p.allow_unsure===false){ UN.style.display='none'; } else UN.style.display='';
    syncOk();
    L.classList.add('on'); L.setAttribute('aria-hidden','false');
    tone(); clearInterval(tick); tick=setInterval(tone, 1000);
    setTimeout(function(){ try{ OK.focus(); }catch(_){} }, 30);
  };

  window.askHide = function(ticket){
    if(st && ticket && st.ticket!==ticket) return;   // 别关掉别人的卡
    st=null; clearInterval(tick);
    L.classList.remove('on'); L.setAttribute('aria-hidden','true');
  };

  OK.onclick=function(){
    if(!st) return;
    var inp=document.getElementById('askInp');
    var raw={choice:st.sel||'', picks:Array.from(st.picks),
             custom: inp?inp.value:'', event:'pick', scope:'once'};
    try{ window.askHost.answer(st.ticket, JSON.stringify(raw)); }catch(e){}
    window.askHide(st.ticket);
  };
  UN.onclick=function(){
    if(!st) return;
    try{ window.askHost.answer(st.ticket, JSON.stringify({unsure:true, scope:'once'})); }catch(e){}
    window.askHide(st.ticket);
  };
  X.onclick=function(){
    if(!st) return;
    try{ window.askHost.cancel(st.ticket, 'dismiss'); }catch(e){}
    window.askHide(st.ticket);
  };
  document.addEventListener('keydown', function(e){
    if(!st) return;
    if(e.key==='Escape'){ X.click(); }
    if(e.key==='Enter' && (e.metaKey||e.ctrlKey) && !OK.disabled){ OK.click(); }
  });
})();
</script>
</body></html>)CHAT");
    html = html.replace("__VARS__", themeVars(theme))
        .replace("__ICON__", QString::fromUtf8(CW_ICON_B64))
        .replace("__BRAND__", QStringLiteral(BRAND_NAME))
        .replace("__MDCSS__", mdCoreCss())
        .replace("__SCROLLCSS__", uiScrollCss())
        .replace("__EXTRA__", themeExtra(theme))
        .replace("__TITLE__", title)
        .replace("__CWD__", cwd)
        .replace("__JS__", channelJs);
    return html;
}

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    QStringList args = app.arguments();

    // 环境自检：把「为什么起不来」一次问清楚，别让人靠猜。
    // 三类失败（没装 / 没登录 / acp serve 起不来）各有各的下一步；
    // 另外两项是实际踩过的坑：NoNewPrivs 挡住 sudo、qwebchannel.js 静默加载失败。
    if (args.contains("--doctor")) {
        const auto line = [](const QString &ok, const QString &k, const QString &v) {
            printf("%s %-20s %s\n", ok.toUtf8().constData(), k.toUtf8().constData(), v.toUtf8().constData());
        };
        // 与真正启动会话共用 agentBin()：诊断和运行不许用两套解析
        const QString bin = agentBin();
        const QString src = qEnvironmentVariableIsSet("BAOZI_DOUBAO") ? QStringLiteral("BAOZI_DOUBAO")
                                                                        : QStringLiteral("自动解析");
        line(bin.isEmpty() ? QStringLiteral("✗") : QStringLiteral("✓"), QStringLiteral("doubao"),
             bin.isEmpty() ? QString::fromUtf8("未找到：装 CLI，或把它放进 PATH")
                           : bin + "  (" + src + ")");
        if (!bin.isEmpty()) {
            int code = -1; QString err;
            const QString ver = cliRun(bin, {QStringLiteral("--version")}, 5000, &code, &err);
            line(code == 0 ? QStringLiteral("✓") : QStringLiteral("✗"), QStringLiteral("doubao --version"),
                 code == 0 ? ver.trimmed()
                           : QString::fromUtf8("退出码 %1  %2").arg(code).arg(err.trimmed().left(120)));
        }
        const CliProbe pr = probeCli();
        QString loginTxt = pr.state;
        if (pr.state == QStringLiteral("authed") && !pr.user.isEmpty())
            loginTxt += "  " + pr.user.split('\n').first().trimmed();
        line(pr.state == QStringLiteral("authed") ? QStringLiteral("✓")
              : (pr.state == QStringLiteral("missing") ? QStringLiteral("✗") : QStringLiteral("!")),
             QStringLiteral("登录态"), loginTxt);

        // 版本对、登录也在，acp serve 仍可能起不来。这一项才是真冒烟。
        if (pr.state == QStringLiteral("authed") && !bin.isEmpty()) {
            const AcpProbe ap = probeAcp(bin, 6000);
            line(ap.ok ? QStringLiteral("✓") : QStringLiteral("✗"), QStringLiteral("ACP 握手"),
                 ap.ok ? QString::fromUtf8("initialize 成功  %1ms").arg(ap.ms)
                       : ap.err.left(160));
        }

        QString proxy = QStandardPaths::findExecutable(QStringLiteral("acp-ask-proxy"));
        if (proxy.isEmpty()) {
            const QString p = QStandardPaths::writableLocation(QStandardPaths::HomeLocation)
                              + "/.local/bin/acp-ask-proxy";
            if (QFileInfo::exists(p)) proxy = p;
        }
        line(proxy.isEmpty() ? QStringLiteral("!") : QStringLiteral("✓"), QStringLiteral("acp-ask-proxy"),
             proxy.isEmpty() ? QString::fromUtf8("未找到：权限请求会退回豆包自己的弹窗") : proxy);

        {
            QLocalSocket s;
            s.connectToServer(askdSockPath());
            const bool ok = s.waitForConnected(600);
            line(ok ? QStringLiteral("✓") : QStringLiteral("!"), QStringLiteral("askd.sock"),
                 ok ? askdSockPath() + QString::fromUtf8(" 可连接")
                    : askdSockPath() + QString::fromUtf8(" 连不上：决策会退回豆包自己的弹窗"));
            s.disconnectFromServer();
        }

        {
            const QStringList cands{QCoreApplication::applicationDirPath() + "/qwebchannel.js",
                                    QStringLiteral("/usr/lib/baozi/qwebchannel.js"),
                                    QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/baozi/qwebchannel.js"};
            QString found;
            for (const QString &p : cands)
                if (QFileInfo::exists(p)) { found = p; break; }
            line(found.isEmpty() ? QStringLiteral("✗") : QStringLiteral("✓"), QStringLiteral("qwebchannel.js"),
                 found.isEmpty() ? cands.join(QStringLiteral(" | ")) : found);
        }

        {
            QString nnp = QStringLiteral("未知");
            QFile f(QStringLiteral("/proc/self/status"));
            if (f.open(QIODevice::ReadOnly))
                for (const QByteArray &ln : f.readAll().split('\n'))
                    if (ln.startsWith("NoNewPrivs:")) { nnp = QString::fromUtf8(ln.mid(11)).trimmed(); break; }
            line(nnp == QStringLiteral("0") ? QStringLiteral("✓") : QStringLiteral("!"), QStringLiteral("NoNewPrivs"),
                 nnp == QStringLiteral("0")
                     ? QString::fromUtf8("0（sudo / pkexec 可用）")
                     : QString::fromUtf8("%1（sudo 会被拒；GUI 程序要用 systemd-run --user 起）").arg(nnp));
        }

        {
            const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/sessions";
            const bool ok = QDir().mkpath(dir) && QFileInfo(dir).isWritable();
            line(ok ? QStringLiteral("✓") : QStringLiteral("✗"), QStringLiteral("会话目录"),
                 ok ? dir : QString::fromUtf8("不可写：") + dir);
        }
        fflush(stdout);
        return 0;
    }

    // 启动目录优先级：显式 --cwd > 用户设的默认工作空间 > 主目录
    QString cwd = args.contains("--cwd") ? args.value(args.indexOf("--cwd") + 1)
                        : (cfgGet("baozi_cwd").toString().isEmpty()
                               ? QString::fromUtf8(qgetenv("HOME"))
                               : cfgGet("baozi_cwd").toString());
    // 目录不存在时 CLI 会一直连不上（顶栏永远停在“连接中”，一句解释都没有）。
    // 这里退回主目录，并把原因说出来，别让用户对着“连接中”猜。
    bool cwdFallback = false;
    if (!QFileInfo(cwd).isDir()) {
        cwdFallback = true;
        cwd = QString::fromUtf8(qgetenv("HOME"));
    }
    // --demo：把 agent 换成随包分发的演示体（真 ACP，假模型）。
    // 目的是让没有 doubao 账号的人（例如商店审核）也能看到完整链路，
    // 而不是靠截图。只影响本次进程，不写任何全局配置。
    const bool demoMode = args.contains(QStringLiteral("--demo"));
    if (demoMode) {
        const QStringList cands = {
            QCoreApplication::applicationDirPath() + QStringLiteral("/demo_agent.py"),
            QStringLiteral("/usr/lib/baozi/demo_agent.py"),
            QCoreApplication::applicationDirPath() + QStringLiteral("/tests/demo_agent.py"),
            QDir::currentPath() + QStringLiteral("/tests/demo_agent.py"),
        };
        for (const QString &p : cands) {
            if (QFileInfo(p).isFile()) { qputenv("BAOZI_DOUBAO", p.toUtf8()); break; }
        }
        // 演示不需要 Ask 中转，走本地，权限卡才是本窗口自己画的
        qputenv("BAOZI_FORCE_LOCAL", "1");
    }
    const QString title = args.contains("--title") ? args.value(args.indexOf("--title") + 1)
                                                   : (demoMode ? QString::fromUtf8(BRAND_NAME " · 演示")
                                                               : QStringLiteral(BRAND_NAME));
    std::shared_ptr<bool> autoPromptOnce, autoPrompt2Once;
    const QString autoPrompt = args.contains("--autoprompt") ? args.value(args.indexOf("--autoprompt") + 1) : QString();
    const QString autoPrompt2 = args.contains("--autoprompt2") ? args.value(args.indexOf("--autoprompt2") + 1) : QString();
    int ap2Delay = 3000;
    if (args.contains("--ap2-delay")) ap2Delay = args.value(args.indexOf("--ap2-delay") + 1).toInt();
    const bool ap2Interrupt = args.contains("--ap2-interrupt");
    QString shot;
    int shotDelay = 1500;
    for (int i = 1; i + 1 < args.size(); ++i) {
        if (args[i] == "--shot") shot = args[i + 1];
        if (args[i] == "--shot-delay") shotDelay = args[i + 1].toInt();
    }

    const QString theme = cfgGet("theme", "doubao-light").toString();
    const QString decor = cfgGet("decor", "integrated").toString();
    const bool integrated = decor != "native";

    QFile jsf(QCoreApplication::applicationDirPath() + "/qwebchannel.js");
    // 装到 /usr/bin 之后同目录没有这个脚本，按标准安装位置回退
    if (!jsf.exists()) jsf.setFileName(QStringLiteral("/usr/lib/baozi/qwebchannel.js"));
    if (!jsf.exists()) jsf.setFileName(QDir::homePath() + QStringLiteral("/.local/share/baozi/qwebchannel.js"));
    const QString channelJs = jsf.open(QIODevice::ReadOnly) ? QString::fromUtf8(jsf.readAll()) : QString();

    QWidget win;
    win.setObjectName("root");
    win.setWindowTitle(BRAND_NAME);
    win.setWindowIcon(appIcon());
    auto *lay = new QVBoxLayout(&win);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(0);
    if (integrated) {
        win.setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
        lay->addWidget(new TitleBar(title, barPal(theme), &win), 0);
    }

    ChatView view(&win);
    view.setPathSink([&view](const QStringList &paths) {
        QJsonArray a;
        for (const QString &p : paths) a.append(p);
        view.page()->runJavaScript(
            QStringLiteral("insertPaths(%1)")
                .arg(QString::fromUtf8(QJsonDocument(a).toJson(QJsonDocument::Compact))));
    });
    // 用平铺容器而不是 QSplitter：面板里的 WebEngine 最小宽会把中缝拖动搅乱，定宽更稳
    QWidget *body = new QWidget(&win);
    auto *hl = new QHBoxLayout(body);
    hl->setContentsMargins(0, 0, 0, 0);
    hl->setSpacing(0);
    hl->addWidget(&view, 1);
    pv::Preview *pane = new pv::Preview(&view, true, body);
    pane->hide();
    // 对话区与预览面板之间的竖向沟槽。两边都是白，靠一条线分不开；
    // 用一条 9px 的浅灰沟（VS Code 分栏 / 印刷 gutter 的老办法），结构感不依赖阴影
    QWidget *gtr = new QWidget(body);
    gtr->setObjectName("gtr");
    gtr->setFixedWidth(9);
    gtr->setStyleSheet(QStringLiteral("QWidget#gtr{background:#eef1f5;"
                                      "border-left:1px solid #dfe3ea;border-right:1px solid #dfe3ea}"));
    gtr->hide();
    hl->addWidget(gtr, 0);
    hl->addWidget(pane, 0);
    auto *channel = new QWebChannel(&win);
    AcpClient *acp = new AcpClient(&win);
    SessionRegistry *reg = new SessionRegistry(&win);
    ChatBridge *bridge = new ChatBridge(acp, reg, &win);
    // Ask 渲染器：askd 认得我们就把卡片画在这个窗口里；没有 askd 就静默待命，不影响原有功能
    auto *askHost = new AskRenderer(&win);
    channel->registerObject(QStringLiteral("askHost"), askHost);
    // 卡片来了就把窗口提到前面：它在屏幕外等于没问。
    QObject::connect(askHost, &AskRenderer::askIn, &win,
                     [&win, &view](const QString &tk, const QString &payload, int dl) {
                         view.page()->runJavaScript(QStringLiteral("askShow(%1,%2,%3)")
                                                        .arg(jsLit(tk), jsLit(payload))
                                                        .arg(dl));
                         if (win.isMinimized()) win.showNormal();
                         win.raise();
                         win.activateWindow();
                     });
    QObject::connect(askHost, &AskRenderer::askClosed, &win, [&view](const QString &tk) {
        view.page()->runJavaScript(QStringLiteral("askHide(%1)").arg(jsLit(tk)));
    });
    // 池里可能挂着好几个 ACP 子进程；退出时必须一并收摊，否则留孤儿
    QObject::connect(qApp, &QCoreApplication::aboutToQuit, bridge, [bridge] { bridge->shutdownAll(); });
    // 状态文件（登记簿/权限记忆）读盘出问题时，必须让用户看见原因。
    // 这条和上面 cwd 提示同理：页面与 WebChannel 都就绪之后才发得出去。
    QObject::connect(view.page(), &QWebEnginePage::loadFinished, bridge,
                     [bridge](bool ok) {
                         if (!ok) return;
                         QTimer::singleShot(700, bridge, [bridge] {
                             bridge->announceStoreIssues();
                         });
                     });
    // 这条提示要等页面和 WebChannel 都就绪才发得出去；启动瞬间发会被丢掉
    if (cwdFallback) {
        QObject::connect(view.page(), &QWebEnginePage::loadFinished, bridge,
                         [bridge](bool ok) {
                             if (!ok) return;
                             QTimer::singleShot(600, bridge, [bridge] {
                                 bridge->note(QStringLiteral(
                                     "指定的目录不存在，已退回主目录。换目录请点左下角「工作空间」。"));
                             });
                         });
    }
    bridge->setCwd(cwd);
    // 面板开合：宽度记在 config；收起时把预览里的 WebEngine 拆掉，别常驻一个渲染进程
    const int panelW = qBound(360, cfgGet(QStringLiteral("baozi_panel_w"), 468).toInt(), 620);
    bool paneGrown = false;          // 面板是不是靠"把窗口往右撑开"腾的位
    int widthBeforeGrow = 0;         // 撑开前的窗口宽度，收起时缩回去
    std::function<void(bool, const QString &)> applyPanel =
        [&pane, &view, &win, gtr, panelW, &paneGrown, &widthBeforeGrow](bool on, const QString &file) {
            const int gutterW = 9;   // 分界沟的宽度，算窗口撑开量时要一起算进去
            if (!on) {
                qWarning("PVD close paneW=%d grown=%d winW=%d", pane->width(), paneGrown, win.width());
                const int pw = pane->width() + gutterW;
                pane->releaseHeavy();
                pane->hide();
                gtr->hide();
                // 只有"窗口宽度还是我撑出来的那个"才缩回；用户自己调过就不动他的窗口
                if (paneGrown && win.width() == widthBeforeGrow + pw) win.resize(widthBeforeGrow, win.height());
                paneGrown = false;
            } else {
                if (!file.isEmpty()) pane->showFile(file);
                else if (pane->isBlank()) pane->showPlaceholder();
                else pane->showFile(pane->path());
                const bool already = pane->isVisible();
                qWarning("PVD enter already=%d paneGrown=%d winW=%d dpr=%f", already, paneGrown, win.width(), win.devicePixelRatioF());
                // 先决定"能不能往右撑"：能撑就不用挤对话列，面板可以直接用满宽度
                if (!already && !paneGrown) {
                    const QScreen *sc = QGuiApplication::screenAt(win.frameGeometry().center());
                    const QRect avail = sc ? sc->availableGeometry() : QRect();
                    const int room = avail.isValid() ? avail.right() - (win.x() + win.width()) : 0;
                    if (room >= panelW + gutterW) {
                        widthBeforeGrow = win.width();
                        win.resize(win.width() + panelW + gutterW, win.height());
                        if (win.width() == widthBeforeGrow + panelW + gutterW) paneGrown = true;
                        qWarning("PVD grow before=%d after=%d room=%d panelW=%d grown=%d",
                                 widthBeforeGrow, win.width(), room, panelW, paneGrown);
                    }
                }
                // 撑开了：对话列宽度没变，面板直接用满；没撑开（屏幕不够或窗口管理器拦了）：对话列至少留 560
                const int w = paneGrown ? panelW : qMin(panelW, qMax(360, win.width() - 778));
                pane->setFixedWidth(w);
                gtr->show();
                pane->show();
            }
            view.page()->runJavaScript(QStringLiteral("panelState(%1)").arg(on ? "true" : "false"));
        };
    pane->onClose = [applyPanel] { applyPanel(false, QString()); };
    pane->onFloating = [gtr](bool f) { if (f) gtr->hide(); else gtr->show(); };
    // 自动化验证：BAOZI_FLOAT=1 时预览打开后自动弹出，省得靠模拟点击按钮
    if (qEnvironmentVariableIsSet("BAOZI_FLOAT"))
        {
        auto *ft = new QTimer(pane);
        ft->setInterval(700);
        QObject::connect(ft, &QTimer::timeout, pane, [pane, ft] {
            if (pane->isVisible() && !pane->isFloating()) {
                ft->stop();
                pane->floatOut();
                if (qEnvironmentVariable("BAOZI_FLOAT") == QStringLiteral("2"))
                    QTimer::singleShot(6000, pane, [pane] { pane->floatIn(); });
            }
        });
        ft->start();
    }
    // 与服务端对齐“存在性”：5 分钟兜底，窗口重新激活时顺手补一次。
    // 只校正“在不在”，标题以本地为准——用户刚改的名字不能被服务端的旧标题盖回去
    QTimer *syncT = new QTimer(&win);
    syncT->setInterval(5 * 60 * 1000);
    QDateTime lastSync;
    auto syncNow = [&reg, &bridge, &lastSync, &win] {
        if (lastSync.isValid() && lastSync.secsTo(QDateTime::currentDateTime()) < 20) return;  // 防抖
        lastSync = QDateTime::currentDateTime();
        // --list 要走一次服务端往返，实测 25s。这里绝不阻塞主线程：
        // 界面先用本地 registry 渲染，id 集合异步回来后再校正「还在不在」。
        SessionRegistry::cliIdsAsync(200, &win, [&reg, &bridge](const QStringList &ids) {
            QStringList deadNow;
            const int d = reg->syncDeadFromServer(ids, &deadNow);
            // 云端已经没有的，直接从侧栏清走，不再挂一条"云端已删除"让用户自己点。
            const int r = reg->reapDead(deadNow);
            if (d > 0 || r > 0) bridge->refreshSessions();
        });
    };
    QObject::connect(syncT, &QTimer::timeout, &win, syncNow);
    syncT->start();
    win.installEventFilter(new ActivateSync(&win, syncNow));

    bridge->setPanelHooks([&pane, applyPanel] { applyPanel(!pane->isVisible(), QString()); },
                          [&pane] { return pane->isVisible(); });
    bridge->setPreviewOpener([applyPanel](const QString &p) {
        if (pv::kindOf(p) == "unknown") return false;
        if (!QFileInfo::exists(p)) return false;
        applyPanel(true, p);
        return true;
    });
    channel->registerObject(QStringLiteral("chat"), bridge);
    view.page()->setWebChannel(channel);
    lay->addWidget(body, 1);

    // 几何：位置 + 尺寸都记；校验窗口至少有 30% 落在某块屏幕里，否则回退居中。
    const QJsonObject geo = cfgGet("baozi_geometry").toObject();
    QSize want(1040, 700);
    QPoint at;
    bool placed = false;
    if (geo.contains("x") && geo.contains("y")) {
        want = QSize(qMax(820, geo.value("w").toInt(1040)), qMax(540, geo.value("h").toInt(700)));
        const QRect g(geo.value("x").toInt(), geo.value("y").toInt(), want.width(), want.height());
        for (const QScreen *sc : QGuiApplication::screens()) {
            const QRect inter = sc->availableGeometry().intersected(g);
            if (inter.width() * inter.height() >= 0.3 * g.width() * g.height()) {
                at = g.topLeft(); placed = true; break;
            }
        }
    }
    win.resize(want);
    if (placed) win.move(at);
    else if (const QScreen *sc = QGuiApplication::primaryScreen())
        win.move(sc->availableGeometry().center() - QPoint(want.width() / 2, want.height() / 2));

    QTimer geoTimer;
    geoTimer.setSingleShot(true);
    geoTimer.setInterval(600);
    QObject::connect(&geoTimer, &QTimer::timeout, [&win, &paneGrown, &widthBeforeGrow] {
        // 面板撑开的那一段宽度不写进配置：否则下次启动会以"已经撑开"的宽度起手，再撑一次就叠了
        const int wSave = (paneGrown && widthBeforeGrow > 0) ? widthBeforeGrow : win.width();
        cfgSet("baozi_geometry", QJsonObject{{"x", win.x()}, {"y", win.y()},
                                                {"w", wSave}, {"h", win.height()}});
    });
    struct Watch : QObject {
        QTimer *t = nullptr;
        bool eventFilter(QObject *, QEvent *e) override {
            if (e->type() == QEvent::Move || e->type() == QEvent::Resize) t->start();
            return false;
        }
    };
    static Watch watch;
    watch.t = &geoTimer;
    win.installEventFilter(&watch);

    view.setHtml(buildHtml(theme, title, cwd, channelJs), QUrl("baozi://local/"));
    if (!autoPrompt2.isEmpty()) {
        // 同样只发一次：崩溃接回后 ready 会再来，重发会让“队列保住”看起来像发了两遍
        autoPrompt2Once = std::make_shared<bool>(false);
        QObject::connect(acp, &AcpClient::ready, bridge, [bridge, autoPrompt2, ap2Delay, ap2Interrupt, autoPrompt2Once](const QString &, const QString &) {
            if (*autoPrompt2Once) return;
            *autoPrompt2Once = true;
            QTimer::singleShot(ap2Delay, bridge, [bridge, autoPrompt2, ap2Interrupt] {
                if (ap2Interrupt) bridge->userInterrupt(autoPrompt2);
                else bridge->userSend(autoPrompt2);
            });
        });
    }
    if (!autoPrompt.isEmpty()) {
        // 只发第一条 ready：换会话时 ready 会再来一次，冒烟prompt 不该重复打进新会话
        autoPromptOnce = std::make_shared<bool>(false);
        QObject::connect(acp, &AcpClient::ready, bridge, [bridge, autoPrompt, autoPromptOnce](const QString &, const QString &) {
            if (*autoPromptOnce) return;
            *autoPromptOnce = true;
            QTimer::singleShot(400, bridge, [bridge, autoPrompt] { bridge->userSend(autoPrompt); });
        });
    }
    const QString evalJs = args.contains("--eval") ? args.value(args.indexOf("--eval") + 1) : QString();
    if (!evalJs.isEmpty()) {
        QObject::connect(acp, &AcpClient::ready, bridge, [&view, evalJs](const QString &, const QString &) {
            QTimer::singleShot(2500, [&view, evalJs] { view.page()->runJavaScript(evalJs); });
        });
    }
    QString resumeLive = args.contains("--resume-live")
        ? args.value(args.indexOf("--resume-live") + 1) : QString();
    // 接回指定会话时必须用它自己的工作目录：服务端把 cwd 和会话绑死了，传错了
    // session/load 直接回「The session belongs to a different working directory」，
    // 界面就永远停在「连接中」。以前这里用了默认工作空间，必错。
    if (!resumeLive.isEmpty() && !args.contains("--cwd")) {
        QFile rf(QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
                 + QStringLiteral("/baozi/registry.json"));
        if (rf.open(QIODevice::ReadOnly)) {
            const QJsonArray arr = QJsonDocument::fromJson(rf.readAll())
                                       .object().value("sessions").toArray();
            for (const QJsonValue &v : arr) {
                const QJsonObject o = v.toObject();
                if (o.value("uuid").toString() != resumeLive) continue;
                const QString c = o.value("cwd").toString();
                if (!c.isEmpty()) cwd = c;
                break;
            }
        }
    }
    // 没显式指定时接回最近一条会话：关掉窗口再打开能接着聊，而不是回到空态。
    // --new 强制开新会话；--cwd 显式给了目录，也当作要开新的。
    if (resumeLive.isEmpty() && !args.contains("--new") && !args.contains("--cwd")) {
        QFile rf(QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
                 + QStringLiteral("/baozi/registry.json"));
        if (rf.open(QIODevice::ReadOnly)) {
            const QJsonArray arr = QJsonDocument::fromJson(rf.readAll())
                                       .object().value("sessions").toArray();
            QString best, bdir, bt;
            QString alt, adir, at;   // 兜底：有 uuid 但还没拿到 cli 的（0.9.4 起绑定是延迟的）
            for (const QJsonValue &v : arr) {
                const QJsonObject o = v.toObject();
                if (o.value("dead").toBool()) continue;
                const QString u = o.value("uuid").toString();
                const QString c = o.value("cwd").toString();
                const QString t = o.value("lastActive").toString();
                // 没有服务端数字 id 不代表会话是假的：uuid 本身就是服务端句柄，
                // session/load 认的是它。CLI 的 id 只用于更名/删除，所以先拿有 cli 的，
                // 一条都没有时退而用最近的 uuid 会话，否则"关掉再开"就接不上了。
                if (o.value("cli").toString().isEmpty()) {
                    if (t > at) { at = t; alt = u; adir = c; }
                    continue;
                }
                if (t > bt) { bt = t; best = u; bdir = c; }
            }
            if (best.isEmpty() && !alt.isEmpty()) { best = alt; bdir = adir; }
            if (!best.isEmpty() && !bdir.isEmpty() && QDir(bdir).exists()) {
                resumeLive = best;
                cwd = bdir;
            }
        }
    }
    // —— 托盘 + 关窗守卫 ——
    // 以前点 X 就是直接退出：ACP 子进程跟着窗口一起死，正在跑的那一轮当场没了，
    // 而且没有任何提示。现在分两种：空闲时照旧直接关；有回合在跑时给三个选项，
    // 「后台继续」要求有托盘可用，否则隐藏窗口就等于把应用弄丢（只能 kill）。
    const bool trayOk = QSystemTrayIcon::isSystemTrayAvailable();
    QSystemTrayIcon *tray = nullptr;
    QAction *actShow = nullptr, *actQuit = nullptr;
    if (trayOk) {
        tray = new QSystemTrayIcon(appIcon(), &win);
        tray->setToolTip(BRAND_NAME);
        auto *tm = new QMenu(&win);
        actShow = tm->addAction(QStringLiteral("显示主窗口"));
        tm->addSeparator();
        actQuit = tm->addAction(QStringLiteral("退出"));
        tray->setContextMenu(tm);
        tray->show();
    }
    struct CloseGuard : QObject {
        ChatBridge *br = nullptr;
        QWidget *w = nullptr;
        AcpClient *acp = nullptr;
        QSystemTrayIcon *tray = nullptr;
        QAction *actQuit = nullptr;
        bool quitting = false;
        bool eventFilter(QObject *o, QEvent *e) override {
            if (e->type() != QEvent::Close || o != w) return false;
            if (quitting || !br || !br->busy()) return false;   // 空闲：照旧直接关
            QMessageBox box(w);
            box.setWindowTitle(QStringLiteral("这一轮还在跑"));
            box.setIcon(QMessageBox::Question);
            box.setText(QStringLiteral("当前会话还有一步没跑完，关窗口会连带结束 ACP 进程。"));
            box.setInformativeText(QStringLiteral("副作用不会回滚；这一轮的内容会停在本地转录里。"));
            QPushButton *bg = tray ? box.addButton(QStringLiteral("后台继续"), QMessageBox::AcceptRole) : nullptr;
            QPushButton *quit = box.addButton(QStringLiteral("打断并退出"), QMessageBox::DestructiveRole);
            box.addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
            box.exec();
            e->ignore();
            if (bg && box.clickedButton() == bg) {
                w->hide();
                if (tray) tray->showMessage(BRAND_NAME, QStringLiteral("还在跑，点托盘图标可以叫回来"),
                                            QSystemTrayIcon::Information, 3000);
            } else if (box.clickedButton() == quit) {
                quitting = true;
                // 先收摊再关窗：QProcess 随窗口析构会被 Qt 警告，也可能留孤儿进程
                if (br) br->shutdownAll();
                QTimer::singleShot(120, w, [this] { w->close(); });
            }
            return true;
        }
    };
    CloseGuard guard;
    guard.br = bridge; guard.w = &win; guard.acp = acp; guard.tray = tray; guard.actQuit = actQuit;
    win.installEventFilter(&guard);
    if (tray) {
        QObject::connect(tray, &QSystemTrayIcon::activated, [&win, &guard](QSystemTrayIcon::ActivationReason r) {
            if (r == QSystemTrayIcon::Trigger || r == QSystemTrayIcon::DoubleClick) {
                win.showNormal(); win.raise(); win.activateWindow(); guard.quitting = false;
            }
        });
        QObject::connect(actShow, &QAction::triggered, [&win, &guard] {
            win.showNormal(); win.raise(); win.activateWindow(); guard.quitting = false;
        });
        QObject::connect(actQuit, &QAction::triggered, [&win, &guard] {
            guard.quitting = true; win.close();
        });
    }

    acp->start(cwd, resumeLive);
    win.show();

    if (!shot.isEmpty()) {
        QTimer::singleShot(shotDelay, [&win, shot] { win.grab().save(shot); qInfo() << "shot" << shot; qApp->quit(); });
    }
    return app.exec();
}
