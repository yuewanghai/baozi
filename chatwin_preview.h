// chatwin_preview.h —— AI 产物的只读预览（面板形态 / 独立窗共用一套渲染）
//
// Markdown / HTML / PDF / 图片 / 纯文本直接渲染；Office 三件套先用系统里的
// LibreOffice 转成 PDF（按 路径+mtime+大小 缓存），再交给 Qt6Pdf 渲染。
// PDF 走 Qt6Pdf（QPdfDocument，底层 PDFium），进程内渲染，无临时文件。
#pragma once
#include <QCache>
#include <QPoint>
#include <QPointF>
#include <QWidget>
#include <QImage>
#include <QPixmap>
#include <QString>
#include <functional>

class QWebEngineView;
class QVBoxLayout;
class QLabel;
class QToolButton;
class QScrollArea;
class QPlainTextEdit;
class QTimer;

namespace pv {

// md / html / pdf / image / text / office / unknown
QString kindOf(const QString &path);

// 内容面板：只负责"把一份文件画出来"，不带窗口装饰。
// compact=true 时按窄栏排版：头部只留类型标签 + 文件名 + 两个图标，翻页/缩放挪到底栏。
class Preview : public QWidget {
public:
    Preview(QWebEngineView *chatView, bool compact, QWidget *parent = nullptr);

    // 打开一份文件；不存在或类型不支持时返回 false（调用方回退到"在系统打开"）
    bool showFile(const QString &path);
    void showPlaceholder();
    // 面板收起时调用：拆掉 WebEngine 页面，别常驻一个渲染进程
    void releaseHeavy();

    QString path() const { return m_path; }
    bool isFloating() const { return m_floating; }
    void floatIn();
    void floatOut();
    bool isBlank() const { return m_path.isEmpty(); }

    std::function<void()> onClose;   // 头部那个 ✕
    std::function<void(bool)> onFloating;   // 面板进出独立窗时通知宿主（沟槽显隐）

private:
    void rebuild();
    void buildHead();
    void buildBody();
    void buildFoot();
    void clearLayout();
    void setStatus(const QString &s);
    void relayoutFor(qreal zoom);

    void loadCurrent();
    bool eventFilter(QObject *o, QEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;

    // 手势：Ctrl+滚轮 / 触控板捏合 / 双击 / Ctrl+0 都汇到这几处。
    // zoomAt 以视口内某点为锚——不锚着鼠标，放大一次内容就跑到视野外去了。
    void zoomAt(qreal factor, const QPoint &vp);
    void zoomStep(qreal factor);
    void resetZoom();
    void zoomPrefLoad();
    void zoomPrefSave();
    qreal &curZoom();
    void applyWebZoom(qreal z);
    void paintEvent(QPaintEvent *e) override;   // 左缘 1px 分隔线 + 内侧渐隐阴影
    void closeEvent(QCloseEvent *e) override;
    void toggleFloat();

    void pdfOpen(const QString &pdfPath);
    void pdfGo(int delta);
    void pdfZoom(qreal step);
    void pdfSetZoom(qreal z);
    void loadViewer(const QString &mode, const QString &path);
    void officeOpen();
    // Office 有两种看法，不是两种引擎：
    //   read   —— 转 HTML 交给 WebEngine 重排。放弃版面还原，换字号可读、可选、可搜
    //   layout —— 转 PDF 交给 Qt6Pdf。保留页眉页码与分页，但整页缩进 415px 面板里只有 50dpi
    void officeReadOpen();
    void officeSheetOpen();          // xlsx -> 自己解析成带 sheet 标签页的 HTML
    void officeLayoutOpen();
    void officeReadLoad(const QString &html);

    void imgFit();
    void imgZoom(qreal step);

    QVBoxLayout *m_root = nullptr;
    QString m_path, m_pdfPath, m_kind;
    QString m_officeAs = QStringLiteral("layout");   // "read" 重排 / "layout" 版式
    bool m_compact = true;
    QWebEngineView *m_chat = nullptr;

    QLabel *m_kindTag = nullptr, *m_title = nullptr, *m_pathLbl = nullptr;
    QLabel *m_pageLbl = nullptr, *m_zoomLbl = nullptr, *m_status = nullptr;
    QToolButton *m_prev = nullptr, *m_next = nullptr, *m_zin = nullptr, *m_zout = nullptr;
    QToolButton *m_float = nullptr;
    bool m_floating = false;
    QWidget *m_homeParent = nullptr;
    QLayout *m_homeLayout = nullptr;
    int m_homeW = 468;
    QWidget *m_navBox = nullptr, *m_zoomBox = nullptr;

    QScrollArea *m_scroll = nullptr;
    QLabel *m_canv = nullptr;
    QWidget *m_holder = nullptr;
    QWebEngineView *m_web = nullptr;
    QPlainTextEdit *m_text = nullptr;
    QWidget *m_center = nullptr;

    int m_pageNo = 0, m_lastW = 0;
    qreal m_zoom = 1.0;

    QPixmap m_pix;
    qreal m_imgZoom = 1.0;
    qreal m_webZoom = 1.0;
    QPoint m_anchor;
    QPointF m_anchorFrac;
    bool m_anchorOn = false;
    bool m_appFilter = false;
    bool m_dragOn = false;
    QPoint m_dragStart;
    int m_dragHB = 0, m_dragVB = 0;   // md/html 的 Ctrl+滚轮要装到 app 级才收得到
};

} // namespace pv
