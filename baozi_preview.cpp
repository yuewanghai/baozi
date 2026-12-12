// baozi_preview.cpp —— 产物预览实现（面板 / 独立窗共用）
#include "baozi_preview.h"
#include "config.h"
#include "md_style.h"

#include <QApplication>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QCursor>
#include <QDesktopServices>
#include <QDir>
#include <QEvent>
#include <QKeyEvent>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNativeGestureEvent>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPainter>
#include <QPointer>
#include <QProcess>
#include <QScreen>
#include <QScrollArea>
#include <QUrlQuery>
#include <QScrollBar>
#include <QSizeGrip>
#include <QStandardPaths>
#include <QTimer>
#include <QToolButton>
#include <QWheelEvent>
#include <QUrl>
#include <QVBoxLayout>
#include <QWebEnginePage>
#include <QWebEngineProfile>
#include <QWebEngineSettings>
#include <QWebEngineUrlRequestInfo>
#include <QWebEngineUrlRequestInterceptor>
#include <QWebEngineView>

namespace pv {

QString mdCss();

namespace {

const char *C_BG = "#ffffff";
const char *C_PANEL = "#f7f8fa";
const char *C_LINE = "#e9ebef";
const char *C_TXT = "#1f2329";
const char *C_DIM = "#8a919c";
const char *C_ACC = "#4e6ef2";

QString humanSize(qint64 n) {
    if (n < 1024) return QString::number(n) + " B";
    if (n < 1024 * 1024) return QString::number(n / 1024.0, 'f', n < 10240 ? 1 : 0) + " KB";
    return QString::number(n / 1048576.0, 'f', 1) + " MB";
}

// 预览里的一切外网一律拦掉：AI 写的 HTML 常引 CDN，放开等于让预览随便联网。
class NetBlock : public QWebEngineUrlRequestInterceptor {
public:
    bool allow = false;
    void interceptRequest(QWebEngineUrlRequestInfo &info) override {
        const QString s = info.requestUrl().scheme();
        if (s == "http" || s == "https") { if (!allow) info.block(true); return; }
        if (s == "file" || s == "data" || s == "about" || s == "blob") return;
        info.block(true);
    }
};

QToolButton *tbtn(const QString &text, const QString &tip, QWidget *parent, bool filled = false) {
    auto *b = new QToolButton(parent);
    b->setText(text);
    b->setToolTip(tip);
    b->setCursor(Qt::PointingHandCursor);
    if (filled)
        b->setStyleSheet(QString("QToolButton{border:1px solid %1;background:%1;color:#fff;"
                                 "border-radius:8px;padding:0 14px;height:32px;"
                                 "font-size:13px;font-weight:600}")
                             .arg(C_ACC));
    else
        b->setStyleSheet(QString("QToolButton{border:1px solid %1;background:#fff;color:%2;"
                                 "border-radius:7px;padding:0 8px;height:26px;font-size:12px}"
                                 "QToolButton:hover{border-color:#c7d2f7;color:%3}"
                                 "QToolButton:disabled{color:#c4c9d2}")
                             .arg(C_LINE, C_TXT, C_ACC));
    return b;
}

QToolButton *ibtn(const QString &text, const QString &tip, QWidget *parent) {
    auto *b = new QToolButton(parent);
    b->setText(text);
    b->setToolTip(tip);
    b->setCursor(Qt::PointingHandCursor);
    b->setFixedSize(26, 26);
    b->setStyleSheet(QString("QToolButton{border:0;background:transparent;color:%1;"
                             "border-radius:7px;font-size:13px}"
                             "QToolButton:hover{background:#eceff5;color:%2}")
                         .arg(C_DIM, C_TXT));
    return b;
}

// Office → PDF 的缓存键：内容变了才重转，改个名字不会白花 600ms
QString cacheRoot() {
    const QString d = QStandardPaths::writableLocation(QStandardPaths::CacheLocation)
                      + QStringLiteral("/office");
    QDir().mkpath(d);
    return d;
}

QString officePdfFor(const QString &src) {
    QFileInfo fi(src);
    // 键里带上导出方式：表格换成 SinglePageSheets 之后，旧的 A4 版缓存不能再被复用
    const QString mode = fi.suffix().toLower().startsWith("xls") || fi.suffix().toLower() == "ods"
                             || fi.suffix().toLower() == "csv" ? QStringLiteral("|sheet1") : QString();
    const QByteArray key = (fi.absoluteFilePath() + "|"
                            + QString::number(fi.lastModified().toMSecsSinceEpoch()) + "|"
                            + QString::number(fi.size()) + mode).toUtf8();
    return cacheRoot() + "/"
           + QString::fromLatin1(QCryptographicHash::hash(key, QCryptographicHash::Md5).toHex())
           + ".pdf";
}

// Office 阅读视图的覆盖样式。LibreOffice 导出的 HTML 自带三样必须压掉的东西：
//   1) 每个西文片段被 <font face="DejaVu Serif, serif"> 包住，中英两套字形混排；
//   2) 段落内联 style="margin-bottom:0cm"、align="left"，会顶掉我们的行距与段距；
//   3) <style> 里 body/table 的 font-size:x-small，415px 面板里约 10px。
// 内联 style 的优先级高于普通规则，所以这些一律 !important。
QString docHtmlCss() {
    return QStringLiteral(
        "html,body{margin:0!important;background:#fff;color:#1f2329!important}"
        "body{padding:20px 20px 46px!important;"
        "font:15px/1.85 \"Noto Sans CJK SC\",\"Source Han Sans SC\",system-ui,sans-serif!important}"
        "body *{font-family:\"Noto Sans CJK SC\",\"Source Han Sans SC\",system-ui,sans-serif!important;"
        "font-size:inherit!important;line-height:inherit!important;color:#1f2329!important}"
        "h1{font-size:21px!important;line-height:1.5!important;margin:0 0 16px!important;"
        "font-weight:700!important}"
        "h2{font-size:16.5px!important;line-height:1.55!important;margin:26px 0 10px!important;"
        "font-weight:700!important}"
        "h3,h4,h5{font-size:15px!important;margin:18px 0 8px!important;font-weight:700!important}"
        "p{margin:0 0 12px!important;text-indent:2em;text-align:left!important}"
        "li p,td p,th p{margin:0!important;text-indent:0!important}"
        "ul,ol{margin:4px 0 14px!important;padding-left:22px!important}"
        "li{margin:0 0 6px!important}"
        "table{border-collapse:collapse!important;width:100%!important;"
        "margin:12px 0 18px!important;font-size:13.5px!important}"
        "td,th{border:1px solid #e3e7ee!important;padding:6px 9px!important;"
        "vertical-align:top!important}"
        "img{max-width:100%!important;height:auto!important}"
        "a{color:#4e6ef2}");
}

QString firstHtmlIn(const QString &dir) {
    const QStringList hs = QDir(dir).entryList(QStringList{QStringLiteral("*.html")}, QDir::Files);
    return hs.isEmpty() ? QString() : dir + "/" + hs.first();
}

// Office HTML 缓存的单位是目录：LO 转 HTML 时把图片拆进同名 _files 目录，
// 单缓存一个 html 文件会让图全裂。
QString officeHtmlDir(const QString &src) {
    QFileInfo fi(src);
    const QByteArray key = (fi.absoluteFilePath() + "|"
                            + QString::number(fi.lastModified().toMSecsSinceEpoch()) + "|"
                            + QString::number(fi.size()) + "|html").toUtf8();
    return cacheRoot() + "/html/"
           + QString::fromLatin1(QCryptographicHash::hash(key, QCryptographicHash::Md5).toHex());
}

// 表格 HTML 的缓存目录：一份 xlsx 出 index.html 一张，但目录独立
QString sheetHtmlDir(const QString &src) {
    QFileInfo fi(src);
    const QByteArray key = (fi.absoluteFilePath() + "|"
                            + QString::number(fi.lastModified().toMSecsSinceEpoch()) + "|"
                            + QString::number(fi.size()) + "|sheets").toUtf8();
    return cacheRoot() + "/sheets/"
           + QString::fromLatin1(QCryptographicHash::hash(key, QCryptographicHash::Md5).toHex());
}

} // namespace

// ---------------------------------------------------------------- 构造与骨架
Preview::Preview(QWebEngineView *chatView, bool compact, QWidget *parent)
    : QWidget(parent), m_compact(compact), m_chat(chatView) {
    m_root = new QVBoxLayout(this);
    m_root->setContentsMargins(0, 0, 0, 0);
    m_root->setSpacing(0);
    // 只给外壳上底色，边框和阴影在 paintEvent 里画：用 QWidget 通配选择器会把边框刷到每个子控件
    setObjectName("pvShell");
    setStyleSheet(QStringLiteral("QWidget#pvShell{background:#ffffff}"));
    // 键盘手势（Ctrl+0 / +=/-）要有焦点落点；点过预览区就归它，不抢输入框
    setFocusPolicy(Qt::StrongFocus);
    setAttribute(Qt::WA_StyledBackground, true);
    m_root->setContentsMargins(0, 0, 0, 0);
    showPlaceholder();
}

void Preview::toggleFloat() {
    if (m_floating) floatIn();
    else floatOut();
}

void Preview::floatOut() {
    qWarning("FLOATOUT enter floating=%d parent=%p vis=%d", m_floating, (void*)parentWidget(), isVisible());
    if (m_floating || !parentWidget()) return;
    m_homeParent = parentWidget();
    m_homeLayout = m_homeParent->layout();
    m_homeW = qMax(440, width());
    if (m_homeLayout) m_homeLayout->removeWidget(this);
    hide();
    setParent(nullptr);
    setWindowFlags(Qt::Window);
    // applyPanel 用 setFixedWidth 把内嵌面板锁在 468；弹出时得把上下限都放开，
    // 否则 resize(820,1000) 会被夹回 468（实测就是这样）
    setMinimumWidth(360);
    setMaximumWidth(QWIDGETSIZE_MAX);
    setWindowTitle(QStringLiteral("预览 · ") + QFileInfo(m_path).fileName());
    const QScreen *sc = QGuiApplication::screenAt(QCursor::pos());
    const QRect avail = sc ? sc->availableGeometry() : QRect(0, 0, 1920, 1080);
    const int w = qMin(820, qMax(560, avail.width() / 2));
    const int h = qMin(1000, avail.height() - 60);
    resize(w, h);
    move(avail.right() - w - 28, avail.top() + 56);
    show();
    raise();
    activateWindow();
    m_floating = true;
    if (onFloating) onFloating(true);
    if (m_float) {
        m_float->setText(QString::fromUtf8("\u21B2"));
        m_float->setToolTip(QStringLiteral("收回到侧栏"));
    }
}

void Preview::floatIn() {
    if (!m_floating) return;
    hide();
    if (m_homeParent) setParent(m_homeParent);
    setWindowFlags(Qt::Widget);
    if (auto *box = qobject_cast<QBoxLayout *>(m_homeLayout)) box->addWidget(this, 0);
    setFixedWidth(m_homeW);
    show();
    m_floating = false;
    if (onFloating) onFloating(false);
    setWindowTitle(QStringLiteral("baozi"));
    if (m_float) {
        m_float->setText(QString::fromUtf8("\u21B1"));
        m_float->setToolTip(QStringLiteral("弹出为独立窗口"));
    }
}

void Preview::closeEvent(QCloseEvent *e) {
    if (m_floating) {
        e->ignore();
        floatIn();
        if (onClose) onClose();
        return;
    }
    QWidget::closeEvent(e);
}

void Preview::paintEvent(QPaintEvent *) {
    // 分界交给窗口里的竖向沟槽（见 baozi.cpp 的 gtr），这里只铺白底：
    // 面板自己再画一条线，会和沟槽的边框叠成两条，看着像缝了两针
    QPainter p(this);
    p.fillRect(rect(), QColor("#ffffff"));
}

void Preview::clearLayout() {
    while (QLayoutItem *it = m_root->takeAt(0)) {
        if (QWidget *w = it->widget()) { w->setParent(nullptr); w->deleteLater(); }
        delete it;
    }
    if (m_appFilter) { qApp->removeEventFilter(this); m_appFilter = false; }
    m_kindTag = m_title = m_pathLbl = nullptr;
    m_pageLbl = m_zoomLbl = m_status = nullptr;
    m_prev = m_next = m_zin = m_zout = nullptr;
    m_float = nullptr;
    m_navBox = m_zoomBox = nullptr;
    m_scroll = nullptr; m_canv = nullptr; m_web = nullptr;
    m_text = nullptr; m_center = nullptr;
}

void Preview::showPlaceholder() {
    clearLayout();
    m_path.clear();
    m_kind = "none";
    rebuild();
}

void Preview::releaseHeavy() {
    m_pix = QPixmap();
    clearLayout();
    auto *w = new QWidget(this);
    w->setStyleSheet(QString("QWidget{background:%1}").arg(C_BG));
    m_root->addWidget(w, 1);   // 收起时留一块空白，重开按 m_path 重建
    m_kind.clear();
}

bool Preview::showFile(const QString &path) {
    QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile()) return false;
    const QString k = kindOf(fi.absoluteFilePath());
    if (k == "unknown") return false;
    m_path = fi.absoluteFilePath();
    m_kind = k;
    if (k == "office") {
        const QString suf = fi.suffix().toLower();
        // Word 是流式文档，文件里根本没有"第几页"——页面是 Word 引擎现场排的。
        // Linux 上没有 Word 引擎，所以"按原版式渲染"只能整页缩到位图，字号被面板宽度锁死。
        // 阅读视图改走 HTML 重排：丢分页换字号，这才是"能读"。
        // PPT 反过来：母版、图文位置就是它的内容，重排等于毁掉它，所以仍走版式。
        m_officeAs = (suf == "docx" || suf == "doc" || suf == "odt"
                      || suf == "xlsx" || suf == "xls" || suf == "ods") ? "read" : "layout";
    } else {
        m_officeAs = "layout";
    }
    m_pdfPath.clear();
    m_pageNo = 0;
    m_zoom = 1.0;
    m_imgZoom = 1.0;
    m_webZoom = 1.0;
    zoomPrefLoad();          // 同类文件沿用上次的比例：每次都回到"整页适应"就得反复点 +
    rebuild();
    loadCurrent();
    return true;
}

// 内容载入：rebuild() 已经把控件建好，这里只负责往里填
void Preview::loadCurrent() {
    if (m_kind == "none") return;
    if (m_kind == "pdf") { pdfOpen(m_path); return; }
    if (m_kind == "office") { officeOpen(); return; }
    if (m_kind == "image") {
        m_pix = QPixmap(m_path);
        if (m_pix.isNull()) { setStatus(QStringLiteral("这张图读不出来")); return; }
        imgFit();
        if (m_zin) m_zin->setEnabled(true);
        if (m_zout) m_zout->setEnabled(true);
        setStatus(QStringLiteral("%1 · %2×%3").arg(humanSize(QFileInfo(m_path).size()))
                      .arg(m_pix.width()).arg(m_pix.height()));
        return;
    }
    if (m_kind == "text") {
        QFile f(m_path);
        if (!f.open(QIODevice::ReadOnly)) { setStatus(QStringLiteral("读不了这个文件")); return; }
        const QByteArray all = f.read(8 * 1024 * 1024);
        m_text->setPlainText(QString::fromUtf8(all));
        setStatus(QStringLiteral("%1%2").arg(humanSize(QFileInfo(m_path).size()))
                      .arg(f.size() > all.size() ? QStringLiteral(" · 只显示前 8 MB") : QString()));
        return;
    }
    if (m_kind == "html") {
        m_web->load(QUrl::fromLocalFile(m_path));
        setStatus(QStringLiteral("已拦截外部网络请求"));
        return;
    }
    if (m_kind == "md") {
        QFile f(m_path);
        if (!f.open(QIODevice::ReadOnly)) { setStatus(QStringLiteral("读不了这个文件")); return; }
        const QString raw = QString::fromUtf8(f.readAll());
        QPointer<Preview> self(this);
        if (!m_chat) {
            m_web->setHtml(QStringLiteral("<pre style='font:13px monospace;padding:24px;"
                                          "white-space:pre-wrap'>")
                           + raw.toHtmlEscaped() + QStringLiteral("</pre>"),
                           QUrl::fromLocalFile(QFileInfo(m_path).absolutePath() + "/"));
        } else {
            // 借用对话页的 mdToHtml：排版与对话窗同源，不维护第二套 Markdown 方言
            const QByteArray arr = QJsonDocument(QJsonArray{raw}).toJson(QJsonDocument::Compact);
            const QString lit = QString::fromUtf8(arr.mid(1, arr.size() - 2));
            m_chat->page()->runJavaScript(QStringLiteral("mdToHtml(") + lit + QStringLiteral(")"),
                                          [self](const QVariant &v) {
                if (!self || !self->m_web) return;
                const QString doc = QStringLiteral("<!doctype html><meta charset='utf-8'><style>")
                                    + mdCss() + QStringLiteral("</style><body><div class='wrap'>")
                                    + QStringLiteral("<div class='md'>") + v.toString()
                                    + QStringLiteral("</div></div></body>");
                self->m_web->setHtml(doc,
                                     QUrl::fromLocalFile(QFileInfo(self->m_path).absolutePath()
                                                         + "/"));
            });
        }
        setStatus(QStringLiteral("%1 · 只读").arg(humanSize(QFileInfo(m_path).size())));
        return;
    }
}

void Preview::rebuild() {
    clearLayout();
    buildHead();
    buildBody();
    buildFoot();
    const bool hasPages = (m_kind == "pdf" || m_kind == "office");
    if (m_navBox) m_navBox->setVisible(false);
    if (m_zoomBox) m_zoomBox->setVisible(false);
    Q_UNUSED(hasPages);
}

// ---------------------------------------------------------------- 头部
void Preview::buildHead() {
    const bool compact = m_compact;
    if (m_kind == "none") return;
    auto *head = new QWidget(this);
    head->setFixedHeight(compact ? 52 : 54);
    // 和对话页顶栏同材质：白底、只有一条极淡的底线。原来用 #f7f8fa 灰带，
    // 左边白右边灰，两栏顶上一眼就是两种东西
    head->setStyleSheet(QStringLiteral("QWidget{background:#ffffff;border-bottom:1px solid #eff1f4}"));
    auto *lay = new QHBoxLayout(head);
    lay->setContentsMargins(compact ? 11 : 14, 0, compact ? 6 : 8, 0);
    lay->setSpacing(compact ? 7 : 9);

    m_kindTag = new QLabel(head);
    QString tag = m_kind.toUpper();
    if (m_kind == "office") {
        const QString suf = QFileInfo(m_path).suffix().toLower();
        tag = (suf.startsWith("xls") || suf == "ods") ? QStringLiteral("XLS")
            : (suf.startsWith("ppt") || suf == "odp") ? QStringLiteral("PPT")
            : QStringLiteral("DOC");
    }
    m_kindTag->setText(tag);
    m_kindTag->setStyleSheet(QString("QLabel{background:#eef1fe;color:%1;border:1px solid #d5ddfb;"
                                     "border-radius:6px;padding:2px 6px;font-size:10.5px;"
                                     "font-weight:600}")
                                 .arg(C_ACC));
    lay->addWidget(m_kindTag, 0, Qt::AlignVCenter);

    if (compact) {
        m_title = new QLabel(head);
        m_title->setStyleSheet(QString("QLabel{color:%1;font-size:12.5px;font-weight:600}")
                                   .arg(C_TXT));
        m_title->setMinimumWidth(0);
        m_title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        m_title->setProperty("full", QFileInfo(m_path).fileName());
        m_title->setText(QFileInfo(m_path).fileName());
        m_title->setToolTip(QDir::toNativeSeparators(m_path));
        m_title->installEventFilter(this);
        lay->addWidget(m_title, 1, Qt::AlignVCenter);
    } else {
        auto *col = new QWidget(head);
        auto *cl = new QVBoxLayout(col);
        cl->setContentsMargins(0, 0, 0, 0);
        cl->setSpacing(1);
        m_title = new QLabel(QFileInfo(m_path).fileName(), head);
        m_title->setStyleSheet(QString("QLabel{color:%1;font-size:13px;font-weight:600}").arg(C_TXT));
        m_pathLbl = new QLabel(QDir::toNativeSeparators(QFileInfo(m_path).absolutePath()), head);
        m_pathLbl->setStyleSheet(QString("QLabel{color:%1;font-size:11px}").arg(C_DIM));
        cl->addWidget(m_title);
        cl->addWidget(m_pathLbl);
        lay->addWidget(col, 1, Qt::AlignVCenter);
    }

    // Word 的两个视图要能当场对比：阅读看字号，版式看页眉、页码和分页。
    // 只有 Word 有这一对；PPT 的母版位置就是内容，表格后面另走表格视图。
    if (m_kind == "office") {
        const QString suf = QFileInfo(m_path).suffix().toLower();
        if (suf == "docx" || suf == "doc" || suf == "odt") {
            auto *vb = tbtn(m_officeAs == "read" ? QStringLiteral("版式") : QStringLiteral("阅读"),
                            QStringLiteral("切换阅读 / 版式视图"), head);
            QObject::connect(vb, &QToolButton::clicked, [this] {
                m_officeAs = (m_officeAs == "read") ? QStringLiteral("layout")
                                                    : QStringLiteral("read");
                m_pageNo = 0;
                rebuild();
                loadCurrent();
            });
            lay->addWidget(vb, 0, Qt::AlignVCenter);
        }
    }

    // 弹出为独立窗口：同一个控件、同一个 WebEngine，换个顶层身份，
    // 系统边框接管拖动与缩放，不再被 468px 的定宽锁住。
    m_float = compact ? ibtn(QString::fromUtf8("\u21B1"), QStringLiteral("弹出为独立窗口"), head)
                      : tbtn(QString::fromUtf8("\u21B1"), QStringLiteral("弹出为独立窗口"), head);
    QObject::connect(m_float, &QToolButton::clicked, [this] { toggleFloat(); });
    lay->addWidget(m_float, 0, Qt::AlignVCenter);

    auto *openBtn = compact ? ibtn(QStringLiteral("\u2197"), QStringLiteral("在系统打开"), head)
                            : tbtn(QStringLiteral("在系统打开"), QStringLiteral("交给系统默认程序"), head);
    QObject::connect(openBtn, &QToolButton::clicked, [this] {
        QDesktopServices::openUrl(QUrl::fromLocalFile(m_path));
    });
    auto *closeBtn = compact ? ibtn(QString::fromUtf8("\u2715"), QStringLiteral("收起预览"), head)
                             : tbtn(QString::fromUtf8("\u2715"), QStringLiteral("关闭 (Esc)"), head);
    if (!compact) closeBtn->setFixedWidth(30);
    QObject::connect(closeBtn, &QToolButton::clicked, [this] {
        if (onClose) onClose(); else close();
    });
    lay->addWidget(openBtn, 0, Qt::AlignVCenter);
    lay->addWidget(closeBtn, 0, Qt::AlignVCenter);
    m_root->addWidget(head, 0);
}

// ---------------------------------------------------------------- 内容
void Preview::buildBody() {
    auto *body = new QWidget(this);
    auto *bl = new QVBoxLayout(body);
    bl->setContentsMargins(0, 0, 0, 0);
    bl->setSpacing(0);

    if (m_kind == "image") {
        m_scroll = new QScrollArea(body);
        m_scroll->setWidgetResizable(false);
        m_scroll->setFrameShape(QFrame::NoFrame);
        // 左对齐而不是居中：页面比面板宽时（72dpi 下限的代价），居中会把左右两边一起切掉，
        // 看起来像"内容被裁了"，左对齐至少左边永远完整，右边靠横向滚动条看
        m_scroll->setAlignment(Qt::AlignLeft | Qt::AlignTop);
        m_scroll->setStyleSheet(
            "QScrollArea{background:#f2f4f7;border:0}"
            "QScrollBar:vertical{background:transparent;width:9px;margin:0}"
            "QScrollBar:horizontal{background:transparent;height:9px;margin:0}"
            "QScrollBar::handle:vertical{background:#d3d8e0;border-radius:4px;min-height:28px;margin:2px}"
            "QScrollBar::handle:horizontal{background:#d3d8e0;border-radius:4px;min-width:28px;margin:2px}"
            "QScrollBar::add-line,QScrollBar::sub-line{width:0;height:0;border:0;background:none}"
            "QScrollBar::add-page,QScrollBar::sub-page{background:transparent}"
            "QScrollBar::corner{background:#f2f4f7;border:0}");
        m_canv = new QLabel;
        m_canv->setStyleSheet("QLabel{background:#fff}");
        // 手型拖动平移：纸面类内容（PDF/Office/图片）没有可选文本，左键拖动直接当平移用。
        // 窄面板里放大到 200% 必然横向超出，没有拖动就只能去抠那 9px 的滚动条。
        // QScrollArea 没有 setDragMode（那是 QAbstractItemView 的），左键拖动自己实现：
        // 试过 QScroller::LeftMouseButtonGesture，带惯性——在这个 468 的面板里一拖就滑到纸外，
        // 满屏只剩灰底，比不能拖还难受。阅读位置需要"手指停在哪就停在哪"，所以按像素跟手。
        m_scroll->viewport()->setCursor(Qt::OpenHandCursor);
        // 给纸套一层容器，让 QVBoxLayout 去算容器尺寸。
        // 直接把 QLabel 交给 setWidget 时，滚动范围按 pixmap 的 sizeHint 算、
        // 而 QLabel 的实际几何由 QScrollArea 自己摆，两者会打架：放大后滚一半就滚出白纸，
        // 下面整片是滚动区底色（实测 201% 时下沿 190px 全是灰）。交给布局就没有这个错位。
        m_holder = new QWidget;
        // 容器自己也得有底色：纸比视口窄时，右边露出的那块以前是滚动区的灰，
        // 换成容器后没人涂，直接露 viewport 的默认黑（实测右侧一条 30px 黑边）。
        m_holder->setObjectName(QStringLiteral("cwHolder"));
        m_holder->setStyleSheet(QStringLiteral("#cwHolder{background:#f2f4f7}"));
        auto *hl = new QVBoxLayout(m_holder);
        hl->setContentsMargins(0, 0, 0, 0);
        hl->setSpacing(0);
        hl->addWidget(m_canv, 0, Qt::AlignLeft | Qt::AlignTop);
        // 没有这条，容器会缩成视口大小、把纸整张裁掉（实测开预览是一片白，只剩滚动条）
        hl->setSizeConstraint(QLayout::SetMinimumSize);
        m_scroll->setWidget(m_holder);
        bl->addWidget(m_scroll, 1);
        if (m_kind == "image") m_canv->setStyleSheet("QLabel{background:#f2f4f7}");
        m_scroll->viewport()->installEventFilter(this);
    } else if (m_kind == "pdf" || m_kind == "html" || m_kind == "md"
               || m_kind == "office") {
        auto *prof = new QWebEngineProfile(body);
        auto *block = new NetBlock;
        block->setParent(prof);
        prof->setUrlRequestInterceptor(block);
        m_web = new QWebEngineView(body);
        // Chromium 自带的右键菜单（后退/前进/重新加载/另存为）和这套浅色主题完全不是一回事
        m_web->setContextMenuPolicy(Qt::NoContextMenu);
        m_web->setPage(new QWebEnginePage(prof, m_web));
        m_web->settings()->setAttribute(QWebEngineSettings::LocalContentCanAccessFileUrls, true);
        // 用户自己写的 HTML 不能改源码，加载完再把滚动条样式注进去。
        // Office 阅读视图还要多注一层：LO 导出的 <style> 是 x-small + 绝对字体名，
        // 不压掉的话 415px 面板里正文仍是 10px 那档。
        const QString scrollCss = uiScrollCss();
        QObject::connect(m_web, &QWebEngineView::loadFinished, m_web,
                         [web = QPointer<QWebEngineView>(m_web), scrollCss](bool ok) {
                             if (!ok || !web || !web->page()) return;
                             QJsonArray a{scrollCss};
                             const QByteArray lit = QJsonDocument(a).toJson(QJsonDocument::Compact);
                             web->page()->runJavaScript(
                                 QStringLiteral("(function(){if(document.getElementById('cw-scroll'))return;"
                                                "var s=document.createElement('style');s.id='cw-scroll';"
                                                "s.textContent=")
                                 + QString::fromUtf8(lit.mid(1, lit.size() - 2))
                                 + QStringLiteral(";document.documentElement.appendChild(s);})()"));
                         });

        if (m_web->page())
            QObject::connect(m_web->page(), &QWebEnginePage::titleChanged, this,
                             [this](const QString &t) {
                                 const QStringList f = t.split(QLatin1Char('|'));
                                 if (f.size() < 5 || f.at(0) != QStringLiteral("cv")) return;
                                 if (m_pageLbl && f.at(2).toInt() > 0)
                                     m_pageLbl->setText(QStringLiteral("%1/%2")
                                                            .arg(f.at(2)).arg(f.at(3)));
                                 if (m_zoomLbl && m_kind != QStringLiteral("docx"))
                                     m_zoomLbl->setText(QStringLiteral("%1%").arg(f.at(4)));
                             });
        bl->addWidget(m_web, 1);
        // md 的 Ctrl+滚轮收不到（滚轮在 WebEngine 内部的子控件上），装一层 app 级过滤认领，
        // 判据只有一条：鼠标此刻确实压在本预览页上。
        if (!m_appFilter) { qApp->installEventFilter(this); m_appFilter = true; }
        if (m_zoomLbl) m_zoomLbl->setText(QStringLiteral("100%"));
    } else if (m_kind == "text") {
        m_text = new QPlainTextEdit(body);
        m_text->setReadOnly(true);
        m_text->setContextMenuPolicy(Qt::NoContextMenu);
        m_text->setFrameShape(QFrame::NoFrame);
        m_text->setLineWrapMode(QPlainTextEdit::WidgetWidth);
        QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont);
        mono.setPointSizeF(10.5);
        m_text->setFont(mono);
        m_text->setStyleSheet(QString("QPlainTextEdit{background:#fff;color:%1;padding:%2}")
                                  .arg(C_TXT, m_compact ? QStringLiteral("12px")
                                                        : QStringLiteral("14px 18px")));
        bl->addWidget(m_text, 1);
    } else if (m_kind == "none") {
        auto *ph = new QWidget(body);
        auto *l = new QVBoxLayout(ph);
        l->setAlignment(Qt::AlignCenter);
        auto *t = new QLabel(QStringLiteral("点对话里的产物卡\n在这里看预览"), ph);
        t->setAlignment(Qt::AlignCenter);
        t->setStyleSheet(QString("QLabel{color:%1;font-size:12.5px;line-height:1.9}").arg(C_DIM));
        l->addWidget(t);
        bl->addWidget(ph, 1);
    } else {
        m_center = new QWidget(body);
        m_center->setStyleSheet("QWidget{background:#fff}");
        auto *cl = new QVBoxLayout(m_center);
        cl->setAlignment(Qt::AlignCenter);
        auto *ico = new QLabel(QStringLiteral("FILE"), m_center);
        ico->setAlignment(Qt::AlignCenter);
        ico->setStyleSheet(QString("QLabel{font-size:11px;font-weight:600;color:%1;"
                                   "border:1px solid %2;border-radius:8px;padding:3px 9px}")
                               .arg(C_DIM, C_LINE));
        auto *t1 = new QLabel(QFileInfo(m_path).fileName(), m_center);
        t1->setAlignment(Qt::AlignCenter);
        t1->setWordWrap(true);
        t1->setStyleSheet(QString("QLabel{font-size:14px;font-weight:600;color:%1;margin-top:14px}")
                              .arg(C_TXT));
        auto *t2 = new QLabel(QStringLiteral("这种类型没有内置预览。"), m_center);
        t2->setAlignment(Qt::AlignCenter);
        t2->setWordWrap(true);
        t2->setMaximumWidth(m_compact ? 320 : 520);
        t2->setStyleSheet(QString("QLabel{font-size:12.5px;color:%1;margin-top:8px}").arg(C_DIM));
        cl->addWidget(ico, 0, Qt::AlignHCenter);
        cl->addWidget(t1);
        cl->addWidget(t2);
        bl->addWidget(m_center, 1);
    }
    m_root->addWidget(body, 1);
}

// ---------------------------------------------------------------- 底栏
void Preview::buildFoot() {
    if (m_kind == "none") return;
    auto *foot = new QWidget(this);
    foot->setFixedHeight(m_compact ? 28 : 30);
    foot->setStyleSheet(QStringLiteral("QWidget{background:#ffffff;border-top:1px solid #eff1f4}"));
    auto *lay = new QHBoxLayout(foot);
    lay->setContentsMargins(m_compact ? 11 : 14, 0, m_compact ? 8 : 6, 0);
    lay->setSpacing(5);

    m_status = new QLabel(foot);
    m_status->setStyleSheet(QString("QLabel{font-size:11.5px;color:%1}").arg(C_DIM));
    m_status->setMinimumWidth(0);
    m_status->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    lay->addWidget(m_status, 1);

    if (m_compact
        && (m_kind == "pdf" || m_kind == "image"
            || (m_kind == "office" && m_officeAs == "layout"))) {
        // 窄栏：翻页与缩放放这里，头部只留文件名，不然 460px 里文件名会被挤没
        m_prev = tbtn(QString::fromUtf8("\u2039"), QStringLiteral("上一页"), foot);
        m_next = tbtn(QString::fromUtf8("\u203A"), QStringLiteral("下一页"), foot);
        m_zout = tbtn(QStringLiteral("\u2212"), QStringLiteral("缩小"), foot);
        m_zin = tbtn(QStringLiteral("+"), QStringLiteral("放大"), foot);
        for (auto *b : {m_prev, m_next, m_zout, m_zin}) b->setFixedWidth(24);
        m_pageLbl = new QLabel(foot);
        m_pageLbl->setStyleSheet(QString("QLabel{color:%1;font-size:11.5px}").arg(C_TXT));
        m_pageLbl->setAlignment(Qt::AlignCenter);
        m_pageLbl->setMinimumWidth(36);
        m_zoomLbl = new QLabel(foot);
        m_zoomLbl->setStyleSheet(QString("QLabel{color:%1;font-size:11.5px}").arg(C_DIM));
        m_zoomLbl->setAlignment(Qt::AlignCenter);
        m_zoomLbl->setMinimumWidth(34);
        lay->addWidget(m_prev, 0, Qt::AlignVCenter);
        lay->addWidget(m_pageLbl, 0, Qt::AlignVCenter);
        lay->addWidget(m_next, 0, Qt::AlignVCenter);
        lay->addSpacing(5);
        lay->addWidget(m_zout, 0, Qt::AlignVCenter);
        lay->addWidget(m_zoomLbl, 0, Qt::AlignVCenter);
        lay->addWidget(m_zin, 0, Qt::AlignVCenter);
        m_prev->setEnabled(false); m_next->setEnabled(false);
        m_zin->setEnabled(false); m_zout->setEnabled(false);
        if (m_kind == "image") {
            m_prev->hide(); m_next->hide(); m_pageLbl->hide();
            QObject::connect(m_zin, &QToolButton::clicked, [this] { imgZoom(1.2); });
            QObject::connect(m_zout, &QToolButton::clicked, [this] { imgZoom(1 / 1.2); });
        } else {
            QObject::connect(m_prev, &QToolButton::clicked, [this] { pdfGo(-1); });
            QObject::connect(m_next, &QToolButton::clicked, [this] { pdfGo(1); });
            QObject::connect(m_zin, &QToolButton::clicked, [this] { pdfZoom(1.15); });
            QObject::connect(m_zout, &QToolButton::clicked, [this] { pdfZoom(1 / 1.15); });
        }
    } else if (!m_compact) {
        lay->addWidget(new QSizeGrip(foot), 0, Qt::AlignBottom | Qt::AlignRight);
    }
    m_root->addWidget(foot, 0);
}

void Preview::setStatus(const QString &s) {
    if (m_status) m_status->setText(s);
}

// ---------------------------------------------------------------- PDF
void Preview::pdfOpen(const QString &pdfPath) {
    if (!pdfPath.isEmpty()) m_pdfPath = pdfPath;
    if (m_prev) m_prev->setEnabled(true);
    if (m_next) m_next->setEnabled(true);
    if (m_zin) m_zin->setEnabled(true);
    if (m_zout) m_zout->setEnabled(true);
    setStatus(QStringLiteral("正在打开…"));
    loadViewer(QStringLiteral("pdf"), m_pdfPath.isEmpty() ? m_path : m_pdfPath);
}

void Preview::pdfGo(int delta) {
    if (!m_web || !m_web->page()) return;
    QPointer<Preview> self(this);
    m_web->page()->runJavaScript(QStringLiteral("CV.gotoPage(%1)").arg(delta),
                                 [self](const QVariant &) {
        if (self && self->m_zoomLbl)
            self->m_zoomLbl->setText(QStringLiteral("%1%").arg(int(self->m_zoom * 100)));
    });
}

void Preview::pdfSetZoom(qreal z) {
    m_zoom = qBound(0.4, z, 4.0);
    if (m_web && m_web->page())
        m_web->page()->runJavaScript(QStringLiteral("CV.setZoom(%1)").arg(m_zoom));
    if (m_zoomLbl) m_zoomLbl->setText(QStringLiteral("%1%").arg(int(m_zoom * 100)));
}

void Preview::pdfZoom(qreal step) {
    pdfSetZoom(m_zoom * step);
    zoomPrefSave();
}

// viewer.html 统一承载三件事：pdf.js 排 PDF、mammoth 读 docx、SheetJS 兜底 xls。
// 三个库都是浏览器构建的静态文件，跟二进制一起发，不需要任何系统进程。
void Preview::loadViewer(const QString &mode, const QString &path) {
    if (!m_web) { setStatus(QStringLiteral("预览控件没准备好")); return; }
    const QString html = QCoreApplication::applicationDirPath()
                         + QStringLiteral("/res/preview/viewer.html");
    if (!QFileInfo::exists(html)) {
        setStatus(QStringLiteral("缺 res/preview/viewer.html"));
        return;
    }
    QUrl u = QUrl::fromLocalFile(html);
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("m"), mode);
    q.addQueryItem(QStringLiteral("f"), QUrl::fromLocalFile(path).toString());
    u.setQuery(q);
    m_web->load(u);
    if (mode == "pdf")
        setStatus(QStringLiteral("%1 · %2").arg(QFileInfo(path).fileName(),
                                                humanSize(QFileInfo(path).size())));
    else if (mode == "docx")
        setStatus(QStringLiteral("%1 · 阅读视图").arg(QFileInfo(path).fileName()));
    else
        setStatus(QStringLiteral("%1 · 表格视图").arg(QFileInfo(path).fileName()));
}

// ---------------------------------------------------------------- Office
// 表格类必须单独处理：默认导出会按整张 A4 排版，内容缩在左上角一小块（52dpi 下几乎看不见）。
// SinglePageSheets 让每张工作表按"实际用到的单元格范围"导出成一页，纸就是表格本身那么大，
// 面板里适应宽度后等于放大了两三倍，字是能读的。文字类文档不开这个选项，否则会强行压成一页。
static QString pdfFilterFor(const QString &path) {
    const QString suf = QFileInfo(path).suffix().toLower();
    if (suf.startsWith("xls") || suf == "ods" || suf == "csv")
        return QStringLiteral("pdf:calc_pdf_Export:{\"SinglePageSheets\":{\"type\":\"boolean\",\"value\":\"true\"}}");
    return QStringLiteral("pdf");
}

void Preview::officeOpen() {
    if (m_officeAs == "read") { officeReadOpen(); return; }
    officeLayoutOpen();
}

// 阅读视图：LibreOffice 转 HTML，交给 WebEngine 按面板宽度重排。
// 这条路的取舍写在设计文档里：丢分页、页眉页脚、字号固定，换 15px 正文 + 可选中可搜索。
void Preview::officeReadOpen() {
    m_pageNo = 0;
    const QString suf = QFileInfo(m_path).suffix().toLower();
    // docx/doc/odt 交给页面里的 mammoth（JS 直接解 OOXML）：它不还原版面，
    // 只还原"结构"——标题层级、列表、表格、图片，正文可选中可搜索。
    // 阅读视图要的就是这个；瞬时完成，没有子进程、没有缓存目录、不撞 LibreOffice 的 profile。
    if (suf == "docx" || suf == "doc" || suf == "odt") {
        loadViewer(QStringLiteral("docx"), m_path);
        return;
    }
    // 表格：xlsx 仍走自己那套 OOXML 解析（列宽、填充色、合并单元格都保留），
    // 老二进制格式 xls/ods 交给页面里的 SheetJS。
    if (suf == "xlsx") { officeSheetOpen(); return; }
    if (suf.startsWith("xls") || suf == "ods") {
        loadViewer(QStringLiteral("sheet"), m_path);
        return;
    }
    const QString dir = officeHtmlDir(m_path);
    const QString have = firstHtmlIn(dir);
    if (!have.isEmpty() && QFileInfo(have).lastModified() >= QFileInfo(m_path).lastModified()) {
        officeReadLoad(have);
        return;
    }
    const QString soffice = QStandardPaths::findExecutable("soffice");
    if (soffice.isEmpty()) {
        setStatus(QStringLiteral("没找到 LibreOffice；用系统程序打开"));
        return;
    }
    QDir(dir).removeRecursively();
    QDir().mkpath(dir);
    setStatus(QStringLiteral("正在转成可读版…"));
    QPointer<Preview> self(this);
    auto *proc = new QProcess(this);
    proc->setProgram(soffice);
    proc->setArguments({QStringLiteral("--headless"), QStringLiteral("--norestore"),
                        QStringLiteral("--nolockcheck"), QStringLiteral("--nologo"),
                        // 独立 profile：和你正开着的 LO 实例撞上会静默失败
                        QStringLiteral("-env:UserInstallation=")
                            + QUrl::fromLocalFile(QStandardPaths::writableLocation(
                                                      QStandardPaths::CacheLocation)
                                                  + QStringLiteral("/lo-profile")).toString(),
                        QStringLiteral("--convert-to"), QStringLiteral("html"),
                        QStringLiteral("--outdir"), dir, m_path});
    QObject::connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                     [self, this, dir, proc](int code, QProcess::ExitStatus) {
                         proc->deleteLater();
                         if (!self) return;
                         if (self->m_kind != "office" || self->m_officeAs != "read") return;
                         const QString html = firstHtmlIn(dir);
                         if (html.isEmpty()) {
                             self->setStatus(code != 0
                                                 ? QStringLiteral("转换失败；用系统程序打开吧")
                                                 : QStringLiteral("转换没出结果；用系统程序打开吧"));
                             return;
                         }
                         self->officeReadLoad(html);
                     });
    QObject::connect(proc, &QProcess::errorOccurred, [self, this, proc](QProcess::ProcessError) {
        proc->deleteLater();
        if (self) setStatus(QStringLiteral("转换进程起不来；用系统程序打开吧"));
    });
    // soffice 遇到损坏文件会一直转，不设上限就是永远停在“正在转成可读版…”
    QTimer::singleShot(60000, proc, [self, proc] {
        if (proc->state() == QProcess::NotRunning) return;
        proc->kill();
        if (self) self->setStatus(QStringLiteral("转换超时（60 秒）；用系统程序打开吧"));
    });
    proc->start();
}

void Preview::officeSheetOpen() {
    const QString dir = sheetHtmlDir(m_path);
    const QString idx = dir + "/index.html";
    if (QFileInfo::exists(idx)
        && QFileInfo(idx).lastModified() >= QFileInfo(m_path).lastModified()) {
        officeReadLoad(idx);
        return;
    }
    const QString py = QStandardPaths::findExecutable("python3");
    // 安装态在 /usr/lib/baozi，源码树在程序同级目录
    QString script;
    for (const QString &c : {QCoreApplication::applicationDirPath() + QStringLiteral("/xlsx2html.py"),
                             QStringLiteral("/usr/lib/baozi/xlsx2html.py")}) {
        if (QFileInfo::exists(c)) { script = c; break; }
    }
    if (py.isEmpty() || script.isEmpty()) {
        // 缺解析器就退回版式：宁可看 52dpi 的整页，也别留一块空白
        m_officeAs = "layout";
        rebuild();
        officeLayoutOpen();
        return;
    }
    QDir(dir).removeRecursively();
    QDir().mkpath(dir);
    setStatus(QStringLiteral("正在解析表格…"));
    QPointer<Preview> self(this);
    auto *proc = new QProcess(this);
    proc->setProgram(py);
    proc->setArguments({script, m_path, dir});
    QObject::connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                     [self, this, dir, proc](int code, QProcess::ExitStatus) {
                         proc->deleteLater();
                         if (!self) return;
                         if (self->m_kind != "office" || self->m_officeAs != "read") return;
                         const QString idx = dir + "/index.html";
                         if (!QFileInfo::exists(idx)) {
                             self->setStatus(code != 0
                                                 ? QStringLiteral("表格解析失败；看版式吧")
                                                 : QStringLiteral("表格解析没出结果；看版式吧"));
                             return;
                         }
                         self->officeReadLoad(idx);
                     });
    QObject::connect(proc, &QProcess::errorOccurred, [self, this, proc](QProcess::ProcessError) {
        proc->deleteLater();
        if (self) setStatus(QStringLiteral("解析进程起不来；看版式吧"));
    });
    // 表格解析是外部脚本，同样不能无限等
    QTimer::singleShot(30000, proc, [self, proc] {
        if (proc->state() == QProcess::NotRunning) return;
        proc->kill();
        if (self) self->setStatus(QStringLiteral("表格解析超时（30 秒）；用系统程序打开吧"));
    });
    proc->start();
}

void Preview::officeReadLoad(const QString &html) {
    if (!m_web) return;
    // load 文件本身而不是 setHtml：baseUrl 自动就是文档所在目录，
    // LO 拆出来的 _files 图片目录才能按相对路径解析到。
    m_web->load(QUrl::fromLocalFile(html));
    const bool isSheet = QFileInfo(m_path).suffix().toLower() == "xlsx";
    setStatus(QStringLiteral("%1 · %2").arg(humanSize(QFileInfo(m_path).size()))
                  .arg(isSheet ? QStringLiteral("表格视图") : QStringLiteral("阅读视图")));
}

void Preview::officeLayoutOpen() {
    const QString soffice = QStandardPaths::findExecutable("soffice");
    if (soffice.isEmpty()) {
        setStatus(QStringLiteral("没找到 LibreOffice；用系统程序打开"));
        return;
    }
    const QString out = officePdfFor(m_path);
    if (QFileInfo::exists(out) && QFileInfo(out).lastModified() >= QFileInfo(m_path).lastModified()) {
        pdfOpen(out);
        return;
    }
    // LibreOffice 只会按源文件的 basename 出 PDF，所以先转到临时目录，再改成缓存键名
    const QString jobDir = cacheRoot() + "/job";
    QDir(jobDir).removeRecursively();
    QDir().mkpath(jobDir);
    setStatus(QStringLiteral("正在用 LibreOffice 转换…"));
    QPointer<Preview> self(this);
    auto *proc = new QProcess(this);
    proc->setProgram(soffice);
    proc->setArguments({QStringLiteral("--headless"), QStringLiteral("--norestore"),
                        QStringLiteral("--nolockcheck"), QStringLiteral("--nologo"),
                        // 独立 profile：不然会撞上你正开着的 LO 实例，静默失败
                        QStringLiteral("-env:UserInstallation=")
                            + QUrl::fromLocalFile(QStandardPaths::writableLocation(
                                                      QStandardPaths::CacheLocation)
                                                  + QStringLiteral("/lo-profile")).toString(),
                        QStringLiteral("--convert-to"), pdfFilterFor(m_path),
                        QStringLiteral("--outdir"), jobDir, m_path});
    QObject::connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                     [self, this, out, jobDir, proc](int code, QProcess::ExitStatus) {
                         proc->deleteLater();
                         if (!self) return;
                         const QString made = jobDir + "/"
                                              + QFileInfo(self->m_path).completeBaseName()
                                              + QStringLiteral(".pdf");
                         if (QFileInfo::exists(made)) {
                             QFile::remove(out);
                             if (QFile::rename(made, out) || QFile::copy(made, out)) {
                                 QDir(jobDir).removeRecursively();
                                 pdfOpen(out);
                                 return;
                             }
                         }
                         QDir(jobDir).removeRecursively();
                         setStatus(code != 0 ? QStringLiteral("转换失败；用系统程序打开吧")
                                             : QStringLiteral("转换没出结果；用系统程序打开吧"));
                     });
    QObject::connect(proc, &QProcess::errorOccurred, [self, this, proc](QProcess::ProcessError) {
        proc->deleteLater();
        if (self) setStatus(QStringLiteral("转换进程起不来；用系统程序打开吧"));
    });
    // soffice 遇到损坏文件会一直转，不设上限就是永远停在“正在转成可读版…”
    QTimer::singleShot(60000, proc, [self, proc] {
        if (proc->state() == QProcess::NotRunning) return;
        proc->kill();
        if (self) self->setStatus(QStringLiteral("转换超时（60 秒）；用系统程序打开吧"));
    });
    proc->start();
}

// ---------------------------------------------------------------- 图片
void Preview::imgFit() {
    if (m_pix.isNull() || !m_scroll || !m_canv) return;
    const int w = qMax(80, int((m_scroll->viewport()->width() - (m_compact ? 22 : 40)) * m_imgZoom));
    const QPixmap scaled = m_pix.scaledToWidth(w, Qt::SmoothTransformation);
    m_canv->setPixmap(scaled);
    m_canv->setFixedSize(scaled.size());
    if (m_anchorOn) {
        m_anchorOn = false;
        m_scroll->horizontalScrollBar()->setValue(
            qRound(m_anchorFrac.x() * scaled.width()) - m_anchor.x());
        m_scroll->verticalScrollBar()->setValue(
            qRound(m_anchorFrac.y() * scaled.height()) - m_anchor.y());
    } else {
        m_scroll->horizontalScrollBar()->setValue(0);
    }
    if (m_zoomLbl) m_zoomLbl->setText(QStringLiteral("%1%").arg(int(m_imgZoom * 100)));
}

void Preview::imgZoom(qreal step) {
    m_imgZoom = qBound(0.2, m_imgZoom * step, 6.0);
    imgFit();
    zoomPrefSave();
}

// ---------------------------------------------------------------- 手势
// 一套手势四个入口（Ctrl+滚轮 / 触控板捏合 / 双击 / 键盘），全部汇到 zoomAt，
// 免得每个入口各自算一套边界和锚点。
qreal &Preview::curZoom() {
    if (m_kind == "image") return m_imgZoom;
    // Word 阅读视图也是网页缩放：它和 md 共用一条 WebEngine 分支，比例自然共用一个变量
    if (m_kind == "md" || m_kind == "html"
        || (m_kind == "office" && m_officeAs == "read")) return m_webZoom;
    return m_zoom;
}

void Preview::applyWebZoom(qreal z) {
    if (!m_web) return;
    m_webZoom = qBound(0.5, z, 4.0);
    m_web->setZoomFactor(m_webZoom);
    if (m_zoomLbl) m_zoomLbl->setText(QStringLiteral("%1%").arg(int(m_webZoom * 100)));
    zoomPrefSave();
}

void Preview::zoomAt(qreal factor, const QPoint &vp) {
    if (m_kind == "md" || m_kind == "html"
        || (m_kind == "office" && m_officeAs == "read")) {
        applyWebZoom(m_webZoom * factor);
        return;
    }
    if (m_kind == "image") {
        if (!m_scroll || !m_canv) return;
        const QSize old = m_canv->size();
        if (old.isEmpty()) return;
        m_anchor = vp;
        m_anchorFrac = QPointF(double(m_scroll->horizontalScrollBar()->value() + vp.x()) / old.width(),
                               double(m_scroll->verticalScrollBar()->value() + vp.y()) / old.height());
        m_anchorOn = true;
        m_imgZoom = qBound(0.2, m_imgZoom * factor, 6.0);
        imgFit();
        zoomPrefSave();
        return;
    }
    if (m_kind != "pdf" && m_kind != "office") return;
    if (!m_scroll || !m_canv) return;
    const QSize old = m_canv->size();
    if (old.isEmpty()) return;
    m_anchor = vp;
    m_anchorFrac = QPointF(double(m_scroll->horizontalScrollBar()->value() + vp.x()) / old.width(),
                           double(m_scroll->verticalScrollBar()->value() + vp.y()) / old.height());
    m_anchorOn = true;
    pdfZoom(factor);   // 边界在 pdfZoom 里统一夹到 40%–400%
    zoomPrefSave();
}

void Preview::zoomStep(qreal factor) {
    if (m_kind == "pdf" || (m_kind == "office" && m_officeAs == "layout")) {
        pdfZoom(factor);
        return;
    }
    if (m_scroll && m_canv) zoomAt(factor, m_scroll->viewport()->rect().center());
    else zoomAt(factor, QPoint());
}

void Preview::resetZoom() {
    if (m_kind == "md" || m_kind == "html"
        || (m_kind == "office" && m_officeAs == "read")) {
        applyWebZoom(1.0);
        return;
    }
    if (m_anchorOn) m_anchorOn = false;
    if (m_kind == "image") { m_imgZoom = 1.0; imgFit(); }
    else if (m_kind == "pdf" || (m_kind == "office" && m_officeAs == "layout")) {
        m_zoom = 1.0;
        pdfSetZoom(1.0);
    }
    zoomPrefSave();
}

// 按类型记：PDF 记住上次比例、图片记住上次比例。文字类（md）不记——
// 那是网页，比例记忆反而会让"打开就是 170%"这种莫名其妙的状态出现。
static QString zoomKeyFor(const QString &kind) {
    if (kind == "image") return QStringLiteral("baozi_zoom_img");
    if (kind == "pdf" || kind == "office") return QStringLiteral("baozi_zoom_pdf");
    return QString();
}

void Preview::zoomPrefLoad() {
    // 阅读视图是网页比例，和 PDF 那个 baozi_zoom_pdf 不是一回事，不读也不写
    if (m_kind == "office" && m_officeAs == "read") return;
    const QString k = zoomKeyFor(m_kind);
    if (k.isEmpty()) return;
    const double v = cfgGet(k).toDouble(1.0);
    if (v < 0.4 || v > 4.0) return;
    if (m_kind == "image") m_imgZoom = v; else m_zoom = v;
}

void Preview::zoomPrefSave() {
    if (m_kind == "office" && m_officeAs == "read") return;
    const QString k = zoomKeyFor(m_kind);
    if (!k.isEmpty()) cfgSet(k, curZoom());
}

void Preview::keyPressEvent(QKeyEvent *e) {
    if (e->modifiers().testFlag(Qt::ControlModifier)) {
        const int k = e->key();
        if (k == Qt::Key_0) { resetZoom(); e->accept(); return; }
        if (k == Qt::Key_Equal || k == Qt::Key_Plus) { zoomStep(1.2); e->accept(); return; }
        if (k == Qt::Key_Minus) { zoomStep(1 / 1.2); e->accept(); return; }
    }
    QWidget::keyPressEvent(e);
}

bool Preview::eventFilter(QObject *o, QEvent *e) {
    // 按住左键拖动平移（只给纸面类：PDF/Office/图片。md 要能选字复制，不参与）
    if (m_scroll && m_canv && o == m_scroll->viewport()
        && (m_kind == "pdf" || m_kind == "office" || m_kind == "image")) {
        if (e->type() == QEvent::MouseButtonPress) {
            auto *me = static_cast<QMouseEvent *>(e);
            if (me->button() == Qt::LeftButton) {
                m_dragOn = true;
                m_dragStart = me->globalPosition().toPoint();
                m_dragHB = m_scroll->horizontalScrollBar()->value();
                m_dragVB = m_scroll->verticalScrollBar()->value();
                m_scroll->viewport()->setCursor(Qt::ClosedHandCursor);
                return true;
            }
        }
        if (e->type() == QEvent::MouseMove && m_dragOn) {
            auto *me = static_cast<QMouseEvent *>(e);
            const QPoint d = me->globalPosition().toPoint() - m_dragStart;
            m_scroll->horizontalScrollBar()->setValue(m_dragHB - d.x());
            m_scroll->verticalScrollBar()->setValue(m_dragVB - d.y());
            return true;
        }
        if (e->type() == QEvent::MouseButtonRelease && m_dragOn
            && static_cast<QMouseEvent *>(e)->button() == Qt::LeftButton) {
            m_dragOn = false;
            m_scroll->viewport()->setCursor(Qt::OpenHandCursor);
            return true;
        }
    }
    // 滚轮：按住 Ctrl 才是缩放，裸滚轮永远留给滚动——
    // 读长文档时滚轮是唯一顺手的连续翻动手段，被缩放占掉等于把阅读变成拖窗口。
    if (e->type() == QEvent::Wheel) {
        auto *we = static_cast<QWheelEvent *>(e);
        if (we->modifiers().testFlag(Qt::ControlModifier)) {
            const int dy = we->angleDelta().y();
            if (dy != 0) {
                const qreal f = dy > 0 ? 1.15 : 1 / 1.15;
                if (m_scroll && m_canv && o == m_scroll->viewport()) {
                    zoomAt(f, we->position().toPoint());
                    return true;
                }
                // WebEngine 的滚轮落在内部的 RenderWidgetHost 上，只能从 app 级过滤里认领：
                // 条件是"鼠标确实在预览页里"，别的控件上的 Ctrl+滚轮一律放行。
                if (m_appFilter && m_web && m_web->isVisible()
                    && !(m_kind == "pdf" || (m_kind == "office" && m_officeAs == "layout"))
                    && m_web->rect().contains(m_web->mapFromGlobal(we->globalPosition().toPoint()))) {
                    applyWebZoom(m_webZoom * f);
                    return true;
                }
            }
        }
    }
    // 触控板双指捏合：Qt 把这类手势作为 NativeGesture 送进来，增量是"变化的比例"
    if (e->type() == QEvent::NativeGesture) {
        auto *g = static_cast<QNativeGestureEvent *>(e);
        if (g->gestureType() == Qt::ZoomNativeGesture) {
            const qreal f = 1.0 + g->value();
            if (f > 0.01) {
                if (m_appFilter && m_web && m_web->isVisible()
                    && !(m_kind == "pdf" || (m_kind == "office" && m_officeAs == "layout"))
                    && m_web->rect().contains(m_web->mapFromGlobal(g->globalPosition().toPoint()))) {
                    applyWebZoom(m_webZoom * f);
                    return true;
                }
                if (m_scroll && m_canv) {
                    zoomAt(f, m_scroll->viewport()->mapFromGlobal(g->globalPosition().toPoint()));
                    return true;
                }
            }
        }
    }
    // 双击：适应宽度 ↔ 175%，一次到位的复位
    if (e->type() == QEvent::MouseButtonDblClick && m_scroll && m_canv
        && o == m_scroll->viewport()) {
        if (curZoom() > 1.05) resetZoom();
        else zoomAt(1.75, static_cast<QMouseEvent *>(e)->position().toPoint());
        return true;
    }
    if (e->type() == QEvent::Resize) {
        if (m_scroll && o == m_scroll->viewport()) {
            if (m_kind == "image") imgFit();
        } else if (o == m_title && m_title) {
            const QString full = m_title->property("full").toString();
            m_title->setText(m_title->fontMetrics().elidedText(full, Qt::ElideMiddle,
                                                               m_title->width()));
        }
    }
    return QWidget::eventFilter(o, e);
}

QString mdCss() {
    // 排版全部来自 md_style.h，与对话正文同一套字号；预览只补一个窄栏合适的外边距。
    return QStringLiteral("html,body{margin:0;background:#fff;color:#1f2329;"
                          "font:14px/1.6 \"Noto Sans CJK SC\",\"Source Han Sans\",system-ui,sans-serif}")
           + uiScrollCss()
           + QStringLiteral(".wrap{padding:18px 22px 40px}")
           + mdCoreCss();
}

QString kindOf(const QString &path) {
    const QString suf = QFileInfo(path).suffix().toLower();
    if (suf == "md" || suf == "markdown" || suf == "mdown") return "md";
    if (suf == "html" || suf == "htm") return "html";
    if (suf == "pdf") return "pdf";
    if (suf == "png" || suf == "jpg" || suf == "jpeg" || suf == "webp" || suf == "bmp"
        || suf == "gif") return "image";
    if (suf == "txt" || suf == "log" || suf == "csv" || suf == "tsv" || suf == "json"
        || suf == "yaml" || suf == "yml" || suf == "ini" || suf == "conf" || suf == "sh"
        || suf == "py" || suf == "c" || suf == "h" || suf == "cpp" || suf == "js"
        || suf == "ts" || suf == "rs" || suf == "go" || suf == "java" || suf == "css")
        return "text";
    if (suf == "docx" || suf == "doc" || suf == "xlsx" || suf == "xls" || suf == "pptx"
        || suf == "ppt" || suf == "odt" || suf == "ods" || suf == "odp") return "office";
    return "unknown";
}

} // namespace pv
