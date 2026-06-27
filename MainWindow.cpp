/*
 * MainWindow.cpp - 抖音视频下载器 Qt6 主窗口 v1.1.4
 * 界面完全复刻原 PyQt6 版本 (douyin_gui.py)
 */
#include "MainWindow.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFormLayout>
#include <QMessageBox>
#include <QFileDialog>
#include <QDesktopServices>
#include <QUrl>
#include <QFont>
#include <QIcon>
#include <QDateTime>
#include <QDir>
#include <QStandardPaths>
#include <QFileInfo>
#include <QElapsedTimer>
#include <QRegularExpression>
#include <QCoreApplication>
#include <QProcess>
#include <QFile>
#include <QStyleFactory>

static const QString APP_VERSION = "1.1.4";

/* ═══════════════════════════════════════════════
 *  ProgressWindow — 独立多线程进度窗口
 * ═══════════════════════════════════════════════ */

ProgressWindow::ProgressWindow(int threads, QWidget* parent)
    : QDialog(parent), m_autoClose(false), m_timer(nullptr)
{
    setWindowTitle(QString::fromUtf8("下载进度 — %1 线程").arg(threads));
    setMinimumWidth(400);
    setStyleSheet(
        "QDialog { background: #2b2b2b; }"
        "QLabel { color: #ccc; }"
        "QProgressBar { background: #3c3c3c; border: 1px solid #555; border-radius: 4px; text-align: center; color: #eee; }"
    );

    QVBoxLayout* lay = new QVBoxLayout(this);
    m_statusLabel = new QLabel(QString::fromUtf8("\xE2\x9A\xA1 多线程下载中..."));
    lay->addWidget(m_statusLabel);

    /* 每条线程一个进度条，用不同渐变色 */
    static const char* colors[] = {
        "#28a745", "#0d6efd", "#fd7e14", "#6f42c1",
        "#20c997", "#e83e8c", "#ffc107", "#17a2b8",
        "#dc3545", "#6610f2", "#198754", "#0dcaf0",
        "#d63384", "#fd7e14", "#6ea8fe", "#479f76"
    };

    for (int i = 0; i < threads; i++) {
        QProgressBar* bar = new QProgressBar();
        bar->setFormat(QString::fromUtf8("线程 %1 — 等待中...").arg(i + 1));
        bar->setStyleSheet(
            QString("QProgressBar::chunk { background: %1; }").arg(colors[i % 16]));
        lay->addWidget(bar);
        m_bars.append(bar);
    }

    m_timer = new QTimer(this);
    connect(m_timer, &QTimer::timeout, this, &QDialog::close);
}

void ProgressWindow::updateThread(int idx, qint64 done, qint64 total) {
    if (idx < 0 || idx >= m_bars.size()) return;
    QProgressBar* bar = m_bars[idx];
    if (total > 0) {
        bar->setRange(0, (int)total);
        bar->setValue((int)done);
        int pct = total > 0 ? (int)(done * 100 / total) : 0;
        double dn = done / 1048576.0;
        double tn = total / 1048576.0;
        bar->setFormat(QString::fromUtf8("线程 %1 — %2% (%3/%4 MB)")
            .arg(idx + 1).arg(pct).arg(dn, 0, 'f', 1).arg(tn, 0, 'f', 1));
    }
}

void ProgressWindow::setAutoClose(bool enabled) { m_autoClose = enabled; }

void ProgressWindow::finish(bool success) {
    m_statusLabel->setText(success
        ? QString::fromUtf8("\xE2\x9C\x85 下载完成！")
        : QString::fromUtf8("\xE2\x9D\x8C 下载失败"));

    if (m_autoClose && success) {
        close();
    }
}

/* ═══════════════════════════════════════════════
 *  ParseWorker
 * ═══════════════════════════════════════════════ */

ParseWorker::ParseWorker(PFN_Parse fn, const QString& url, QObject* parent)
    : QThread(parent), m_fn(fn), m_url(url), m_code(-1) {
    memset(&m_info, 0, sizeof(m_info));
    setStackSize(8 * 1024 * 1024); /* 8MB — 防止 regex 在默认小栈上溢出 */
}

void ParseWorker::run() {
    std::wstring wurl = m_url.toStdWString();
    m_code = m_fn(wurl.c_str(), &m_info);
    if (m_code != DP_OK) {
        wchar_t buf[DP_MAX_ERRMSG] = {};
        HMODULE h = GetModuleHandleW(L"DouyinParse.dll");
        if (h) {
            auto getErr = (PFN_ParseErr)GetProcAddress(h, "DouyinParse_GetLastError");
            if (getErr) { getErr(buf, DP_MAX_ERRMSG); }
        }
        m_err = QString::fromWCharArray(buf);
    }
    emit finished(m_code);
}

/* ═══════════════════════════════════════════════
 *  DownloadWorker
 * ═══════════════════════════════════════════════ */

static DownloadWorker* g_active_dw = nullptr;

/* ── 自动更新的进度上下文 ── */
static void* g_updCtx = nullptr;
static int g_updPartIdx = 0;
static QProgressBar* g_updBar = nullptr;

/* ── 下载回调：从 DLL 工作线程投递到主线程 ── */
static MainWindow* g_mainWindow = nullptr;

static int s_progress_cb(int64_t done, int64_t total) {
    if (g_mainWindow) {
        QMetaObject::invokeMethod(g_mainWindow, [done, total]() {
            g_mainWindow->onDownloadProgress(done, total);
        }, Qt::QueuedConnection);
    }
    return 0;
}

static void s_log_cb(const wchar_t* msg) {
    if (g_mainWindow) {
        QString m = QString::fromWCharArray(msg);
        QMetaObject::invokeMethod(g_mainWindow, [m]() {
            g_mainWindow->appendLog(m);
        }, Qt::QueuedConnection);
    }
}

static void s_thread_cb(int idx, int64_t done, int64_t total) {
    if (g_mainWindow && g_mainWindow->m_progressWin) {
        QMetaObject::invokeMethod(g_mainWindow, [idx, done, total]() {
            if (g_mainWindow->m_progressWin)
                g_mainWindow->m_progressWin->updateThread(idx, done, total);
        }, Qt::QueuedConnection);
    }
}

DownloadWorker::DownloadWorker(PFN_Download fn, const QString& url,
    const QString& path, int64_t size, int threads, QObject* parent)
    : QThread(parent), m_fn(fn), m_url(url), m_path(path),
      m_size(size), m_threads(threads), m_cancel(0) {}

void DownloadWorker::run() {
    DWD_Config cfg = {};
    cfg.threads  = m_threads;
    cfg.chunk_kb = 64;
    cfg.timeout_sec = 30;
    cfg.cancel   = (int*)&m_cancel;
    cfg.on_progress = s_progress_cb;
    cfg.on_log   = s_log_cb;
    cfg.on_thread = s_thread_cb;

    std::wstring wurl  = m_url.toStdWString();
    std::wstring wpath = m_path.toStdWString();
    int r = m_fn(wurl.c_str(), wpath.c_str(), m_size, &cfg);
    emit finished(r);
}

void DownloadWorker::cancel() { m_cancel = 1; }

/* ═══════════════════════════════════════════════
 *  UpdateChecker
 * ═══════════════════════════════════════════════ */

UpdateChecker::UpdateChecker(PFN_UpdateCheck fn, const QString& ver, QObject* parent)
    : QThread(parent), m_fn(fn), m_localVer(ver) { memset(&m_info, 0, sizeof(m_info)); }

void UpdateChecker::run() {
    std::wstring v = m_localVer.toStdWString();
    int r = m_fn(v.c_str(), &m_info, nullptr, 0);
    emit finished(r);
}

/* ═══════════════════════════════════════════════
 *  深色主题样式表 (完全复刻 douyin_gui.py)
 * ═══════════════════════════════════════════════ */

static const char* DARK_STYLE = R"(
    QMainWindow { background-color: #2b2b2b; }
    QGroupBox {
        color: #bbb; font-weight: bold;
        border: 1px solid #555; border-radius: 6px;
        margin-top: 10px; padding-top: 10px;
    }
    QGroupBox::title {
        subcontrol-origin: margin; left: 12px;
        padding: 0 6px; color: #88c0d0;
    }
    QLabel { color: #ccc; }
    QLineEdit {
        background: #3c3c3c; color: #eee;
        border: 1px solid #555; border-radius: 4px; padding: 5px;
    }
    QPushButton {
        background: #0d6efd; color: white;
        border: none; border-radius: 5px; padding: 5px 14px;
    }
    QPushButton:hover { background: #0b5ed7; }
    QPushButton:disabled { background: #555; color: #999; }
    QProgressBar {
        background: #3c3c3c; border: 1px solid #555;
        border-radius: 4px; text-align: center; color: #eee;
    }
    QProgressBar::chunk { background: #28a745; }
    QTextEdit {
        background: #1a1a1a; color: #d4d4d4;
        font-family: Consolas; border-radius: 4px;
    }
    QCheckBox {
        color: #bbb; spacing: 6px;
    }
    QCheckBox::indicator {
        width: 16px; height: 16px;
        border: 1px solid #555; border-radius: 3px;
        background: #3c3c3c;
    }
    QCheckBox::indicator:checked {
        background: #0d6efd; border-color: #0d6efd;
    }
    QSpinBox {
        background: #3c3c3c; color: #eee;
        border: 1px solid #555; border-radius: 4px; padding: 4px 8px;
    }
)";

static const char* TAB_STYLE = R"(
    QTabWidget::pane { border: 1px solid #555; border-radius: 4px; background: #2b2b2b; }
    QTabBar::tab {
        background: #333; color: #aaa; padding: 8px 20px;
        border-top-left-radius: 4px; border-top-right-radius: 4px;
    }
    QTabBar::tab:selected { background: #2b2b2b; color: #88c0d0; font-weight: bold; }
)";

/* ═══════════════════════════════════════════════
 *  MainWindow
 * ═══════════════════════════════════════════════ */

MainWindow::MainWindow(QWidget* parent) : QMainWindow(parent),
    m_hParse(nullptr), m_hDownload(nullptr), m_hUpdate(nullptr),
    m_parseWorker(nullptr), m_downloadWorker(nullptr), m_updateChecker(nullptr),
    m_fileSize(0)
{
    g_mainWindow = this;
    m_progressWin = nullptr;
    setWindowTitle(QString::fromUtf8("抖音视频下载器 v%1").arg(APP_VERSION));
    setMinimumSize(680, 600);
    setStyleSheet(DARK_STYLE);

    loadDlls();
    memset(&m_videoInfo, 0, sizeof(m_videoInfo));
    m_videoUrl.clear();
    m_savePath.clear();

    /* ── Central ── */
    QWidget* cw = new QWidget(this);
    QVBoxLayout* ml = new QVBoxLayout(cw);
    ml->setContentsMargins(0, 0, 0, 0);

    /* ── Title ── */
    QLabel* titleLabel = new QLabel(QString::fromUtf8(
        "\xF0\x9F\x8E\xAC 抖音无水印视频下载器 v%1").arg(APP_VERSION));
    titleLabel->setAlignment(Qt::AlignCenter);
    QFont tf = titleLabel->font(); tf.setPointSize(11); tf.setBold(true);
    titleLabel->setFont(tf);
    titleLabel->setStyleSheet("color: #88c0d0; padding: 6px;");
    ml->addWidget(titleLabel);

    /* ── Tabs ── */
    QTabWidget* tabs = new QTabWidget();
    tabs->setStyleSheet(TAB_STYLE);

    /* ════ Tab 1: 下载 ════ */
    QWidget* dTab = new QWidget();
    QVBoxLayout* dLay = new QVBoxLayout(dTab);

    /* Group: 视频链接 */
    QGroupBox* g1 = new QGroupBox("视频链接");
    QVBoxLayout* g1l = new QVBoxLayout(g1);
    QHBoxLayout* urlRow = new QHBoxLayout();
    urlRow->addWidget(new QLabel("链接/文本："));
    m_urlEdit = new QLineEdit();
    m_urlEdit->setPlaceholderText("粘贴抖音分享链接或页面链接...");
    urlRow->addWidget(m_urlEdit, 1);
    g1l->addLayout(urlRow);
    m_parseBtn = new QPushButton(QString::fromUtf8("\xF0\x9F\x94\x8D 解析信息"));
    g1l->addWidget(m_parseBtn);
    dLay->addWidget(g1);

    /* Save dir */
    QHBoxLayout* dirRow = new QHBoxLayout();
    dirRow->addWidget(new QLabel("保存目录："));
    m_pathEdit = new QLineEdit(".");
    m_browseBtn = new QPushButton(QString::fromUtf8("\xF0\x9F\x93\x81 选择"));
    dirRow->addWidget(m_pathEdit, 1);
    dirRow->addWidget(m_browseBtn);
    dLay->addLayout(dirRow);

    /* Info */
    m_infoLabel = new QLabel("视频信息：请点击「解析信息」获取");
    m_infoLabel->setWordWrap(true);
    m_infoLabel->setStyleSheet(
        "color: #999; padding: 6px; background: #1a1a1a; border-radius: 4px;");
    dLay->addWidget(m_infoLabel);

    /* Progress */
    m_progressBar = new QProgressBar();
    m_progressBar->setFormat("等待下载...");
    dLay->addWidget(m_progressBar);

    /* Log Group */
    QGroupBox* logGrp = new QGroupBox("运行日志");
    QVBoxLayout* logLay = new QVBoxLayout(logGrp);
    m_logEdit = new QTextEdit();
    m_logEdit->setReadOnly(true);
    logLay->addWidget(m_logEdit);
    dLay->addWidget(logGrp, 1);   /* 拉伸因子 */

    /* Buttons */
    QHBoxLayout* btnRow = new QHBoxLayout();
    btnRow->addStretch();
    m_downloadBtn = new QPushButton(QString::fromUtf8("\xE2\xAC\x87\xEF\xB8\x8F 开始下载"));
    m_downloadBtn->setStyleSheet("background: #28a745; font-weight: bold;");
    m_cancelBtn = new QPushButton(QString::fromUtf8("\xE2\x9D\x8C 取消"));
    m_cancelBtn->setEnabled(false);
    m_cancelBtn->setStyleSheet("background: #dc3545;");
    btnRow->addWidget(m_downloadBtn);
    btnRow->addWidget(m_cancelBtn);
    btnRow->addStretch();
    dLay->addLayout(btnRow);

    tabs->addTab(dTab, QString::fromUtf8("\xF0\x9F\x93\xA5 下载"));

    /* ════ Tab 2: 设置 ════ */
    QWidget* sTab = new QWidget();
    QVBoxLayout* sLay = new QVBoxLayout(sTab);

    /* Threads */
    QGroupBox* tGrp = new QGroupBox("多线程设置");
    QVBoxLayout* tGrpL = new QVBoxLayout(tGrp);
    QHBoxLayout* tRow = new QHBoxLayout();
    tRow->addWidget(new QLabel("下载线程数："));
    m_threadSpin = new QSpinBox();
    m_threadSpin->setRange(1, 16);
    m_threadSpin->setValue(4);
    m_threadSpin->setToolTip("多线程并发数（1~16，推荐 4~8）");
    m_threadSpin->setStyleSheet(
        "QSpinBox { background: #3c3c3c; color: #eee; "
        "border: 1px solid #555; border-radius: 4px; padding: 4px 8px; }");
    tRow->addWidget(m_threadSpin);
    tRow->addWidget(new QLabel("（1 = 单线程，最多 16）"));
    tRow->addStretch();
    tGrpL->addLayout(tRow);
    QLabel* hint = new QLabel(QString::fromUtf8("\xF0\x9F\x92\xA1 提示：线程数影响下载并发度。引擎自动探测 Range 支持。"));
    hint->setStyleSheet("color: #777; font-size: 12px;");
    tGrpL->addWidget(hint);
    sLay->addWidget(tGrp);

    /* Behavior */
    QGroupBox* eGrp = new QGroupBox("行为设置");
    QVBoxLayout* eGrpL = new QVBoxLayout(eGrp);
    m_showProgressCb = new QCheckBox("下载时显示独立进度窗口");
    m_showProgressCb->setChecked(true);
    eGrpL->addWidget(m_showProgressCb);
    m_autoCloseCb = new QCheckBox(QString::fromUtf8("下载完成后自动关闭进度窗口"));
    m_autoCloseCb->setChecked(true);
    eGrpL->addWidget(m_autoCloseCb);

    /* Update */
    m_autoUpdateCb = new QCheckBox("启动时自动检查更新");
    m_autoUpdateCb->setChecked(true);
    eGrpL->addWidget(m_autoUpdateCb);

    m_checkBtn = new QPushButton(QString::fromUtf8("\xF0\x9F\x94\x8D 检查更新"));
    eGrpL->addWidget(m_checkBtn);
    QLabel* hint3 = new QLabel("  从服务器获取最新版本，支持多线程下载更新");
    hint3->setStyleSheet("color: #777; font-size: 12px;");
    eGrpL->addWidget(hint3);

    sLay->addWidget(eGrp);
    sLay->addStretch();
    tabs->addTab(sTab, QString::fromUtf8("\xE2\x9A\x99\xEF\xB8\x8F 设置"));

    ml->addWidget(tabs);
    setCentralWidget(cw);

    /* ── flush DLL load logs ── */
    for (const QString& s : m_pendingLogs) { appendLog(s); }
    m_pendingLogs.clear();

    /* ── Connections ── */
    connect(m_parseBtn, &QPushButton::clicked, this, &MainWindow::onParse);
    connect(m_downloadBtn, &QPushButton::clicked, this, &MainWindow::onDownload);
    connect(m_cancelBtn, &QPushButton::clicked, this, &MainWindow::onCancel);
    connect(m_browseBtn, &QPushButton::clicked, this, &MainWindow::onBrowse);
    connect(m_checkBtn, &QPushButton::clicked, this, &MainWindow::onCheckUpdate);
    connect(m_urlEdit, &QLineEdit::returnPressed, this, &MainWindow::onParse);

    appendLog(QString::fromUtf8("DouyinVideoDownload v%1 已启动").arg(APP_VERSION));

    /* 启动时自动检查更新 */
    if (m_autoUpdateCb->isChecked()) {
        QTimer::singleShot(1000, this, &MainWindow::onCheckUpdate);
    }
}

MainWindow::~MainWindow() {
    if (m_downloadWorker && m_downloadWorker->isRunning()) {
        m_downloadWorker->cancel();
        m_downloadWorker->wait(3000);
    }
    if (m_hParse)    FreeLibrary(m_hParse);
    if (m_hDownload) FreeLibrary(m_hDownload);
    if (m_hUpdate)   FreeLibrary(m_hUpdate);
}

/* ── DLL 加载 ── */
void MainWindow::loadDlls() {
    QString base = QCoreApplication::applicationDirPath() + "/";

    m_hParse = LoadLibraryW((base + "DouyinParse.dll").toStdWString().c_str());
    if (m_hParse) {
        parseFn    = (PFN_Parse)   GetProcAddress(m_hParse, "DouyinParse_Video");
        parseErrFn = (PFN_ParseErr)GetProcAddress(m_hParse, "DouyinParse_GetLastError");
        m_pendingLogs << QString::fromUtf8("\xE2\x9C\x85 DouyinParse.dll OK");
    } else {
        m_pendingLogs << QString::fromUtf8("\xE2\x9D\x8C 无法加载 DouyinParse.dll");
    }

    m_hDownload = LoadLibraryW((base + "DouyinDownload.dll").toStdWString().c_str());
    if (m_hDownload) {
        downloadFn = (PFN_Download)GetProcAddress(m_hDownload, "DouyinDownload_Video");
        m_pendingLogs << QString::fromUtf8("\xE2\x9C\x85 DouyinDownload.dll OK");
    } else {
        m_pendingLogs << QString::fromUtf8("\xE2\x9D\x8C 无法加载 DouyinDownload.dll");
    }

    m_hUpdate = LoadLibraryW((base + "DouyinUpdate.dll").toStdWString().c_str());
    if (m_hUpdate) {
        updateCheckFn = (PFN_UpdateCheck)GetProcAddress(m_hUpdate, "DouyinUpdate_Check");
        updateDlFn    = (PFN_UpdateDl)   GetProcAddress(m_hUpdate, "DouyinUpdate_Download");
        m_pendingLogs << QString::fromUtf8("\xE2\x9C\x85 DouyinUpdate.dll OK");
    } else {
        m_pendingLogs << QString::fromUtf8("\xE2\x9D\x8C 无法加载 DouyinUpdate.dll");
    }
}

void MainWindow::setUiState(bool busy) {
    m_parseBtn->setEnabled(!busy);
    m_downloadBtn->setEnabled(!busy);
    m_cancelBtn->setEnabled(busy);
    m_urlEdit->setEnabled(!busy);
    m_browseBtn->setEnabled(!busy);
    m_pathEdit->setEnabled(!busy);
    m_checkBtn->setEnabled(!busy);
}

/* ── 解析 ── */
void MainWindow::onParse() {
    QString url = m_urlEdit->text().trimmed();
    if (url.isEmpty()) { QMessageBox::warning(this, "提示", "请先粘贴链接"); return; }
    if (!parseFn) return;

    m_logEdit->clear();
    m_parseBtn->setEnabled(false);
    m_infoLabel->setText("解析中...");
    appendLog(QString::fromUtf8("\xF0\x9F\x94\x8D 正在解析视频信息..."));

    m_parseWorker = new ParseWorker(parseFn, url, this);
    connect(m_parseWorker, &ParseWorker::finished, this, &MainWindow::onParseDone);
    m_parseWorker->start();
}

void MainWindow::onParseDone(int code) {
    if (!m_parseWorker) { m_parseBtn->setEnabled(true); return; }

    m_parseBtn->setEnabled(true);
    if (code == DP_OK) {
        /* 防御性拷贝 - 避免 worker 提前析构导致悬空引用 */
        DouyinVideoInfo info = m_parseWorker->result();
        m_parseWorker->deleteLater();
        m_parseWorker = nullptr;

        m_videoInfo  = info;
        m_videoUrl   = QString::fromWCharArray(info.video_url);
        m_fileSize   = info.file_size;

        /* 安全截断 - 防止未终止的宽字符串 */
        wchar_t safe_title[DP_MAX_TITLE];
        wchar_t safe_author[DP_MAX_AUTHOR];
        wchar_t safe_id[DP_MAX_ID];
        wcsncpy(safe_title, info.title, DP_MAX_TITLE - 1); safe_title[DP_MAX_TITLE - 1] = 0;
        wcsncpy(safe_author, info.author, DP_MAX_AUTHOR - 1); safe_author[DP_MAX_AUTHOR - 1] = 0;
        wcsncpy(safe_id, info.video_id, DP_MAX_ID - 1); safe_id[DP_MAX_ID - 1] = 0;

        QString title  = QString::fromWCharArray(safe_title);
        QString author = QString::fromWCharArray(safe_author);
        if (title.isEmpty()) title = QString::fromUtf8("(无标题)");
        if (author.isEmpty()) author = QString::fromUtf8("(未知)");
        bool mt = info.supports_multithread != 0;

        QString mtStr = mt ? QString::fromUtf8("\xE2\x9A\xA1 多线程")
                           : QString::fromUtf8("\xF0\x9F\x94\x84 单线程");
        QString sizeStr = m_fileSize > 0
            ? QString("%1 MB").arg(m_fileSize / 1048576.0, 0, 'f', 1)
            : "未知";

        m_infoLabel->setText(
            QString::fromUtf8("\xF0\x9F\x93\xBA 标题：%1\n\xF0\x9F\x91\xA4 作者：%2\n\xF0\x9F\x93\xA6 大小：%3  |  %4")
            .arg(title).arg(author).arg(sizeStr).arg(mtStr));

        /* 自动生成保存路径 */
        QString safe = title;
        safe.replace(QRegularExpression("[\\\\/:*?\"<>|]"), "_");
        safe = safe.trimmed();
        if (safe.isEmpty()) safe = "video";
        QString downloads = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
        m_savePath = downloads + "/" + safe + "_" + QString::fromWCharArray(safe_id) + ".mp4";
        m_pathEdit->setText(QDir::toNativeSeparators(m_savePath));

        appendLog(QString::fromUtf8(
            "\xE2\x9C\x85 解析成功！\n"
            "   标题: %1\n"
            "   作者: %2\n"
            "   多线程: %3\n"
            "   文件大小: %4")
            .arg(title).arg(author)
            .arg(mt ? "是" : "否").arg(sizeStr));
    } else {
        QString err = m_parseWorker->error();
        m_parseWorker->deleteLater();
        m_parseWorker = nullptr;
        if (err.isEmpty()) err = "解析失败";
        appendLog(QString::fromUtf8("\xE2\x9D\x8C 解析失败：%1").arg(err));
        m_infoLabel->setText("解析失败");
        QMessageBox::warning(this, "解析失败", err);
    }
}

/* ── 下载 ── */
void MainWindow::onDownload() {
    QString url = m_urlEdit->text().trimmed();
    if (url.isEmpty()) { QMessageBox::warning(this, "提示", "请先粘贴链接"); return; }
    if (!downloadFn || m_videoUrl.isEmpty()) {
        QMessageBox::warning(this, "提示", "请先解析视频链接"); return;
    }

    m_savePath = m_pathEdit->text().trimmed();
    if (m_savePath.isEmpty() || m_savePath == ".") {
        QMessageBox::warning(this, "提示", "请选择保存目录"); return;
    }
    /* 确保是文件路径而非目录 */
    QFileInfo fi(m_savePath);
    if (fi.isDir()) {
        QString fname = QString::fromWCharArray(m_videoInfo.title);
        fname.replace(QRegularExpression("[\\\\/:*?\"<>|]"), "_");
        m_savePath = fi.absoluteFilePath() + "/" + fname + ".mp4";
        m_pathEdit->setText(QDir::toNativeSeparators(m_savePath));
    }

    m_downloadBtn->setEnabled(false);
    m_cancelBtn->setEnabled(true);
    m_progressBar->setValue(0);
    m_progressBar->setFormat("准备下载...");
    appendLog(QString::fromUtf8("\xF0\x9F\x93\x8C 开始下载流程..."));

    int threads = m_threadSpin->value();
    appendLog(QString::fromUtf8("\xE2\x9A\xA1 多线程下载引擎（%1 线程）").arg(threads));
    appendLog(QString::fromUtf8("\xF0\x9F\x94\x97 CDN: %1").arg(m_videoUrl.left(120)));

    /* 独立进度窗口 */
    if (m_showProgressCb->isChecked()) {
        m_progressWin = new ProgressWindow(threads, this);
        m_progressWin->setAutoClose(m_autoCloseCb->isChecked());
        m_progressWin->show();
    }

    m_downloadWorker = new DownloadWorker(downloadFn, m_videoUrl, m_savePath,
        m_fileSize, threads, this);
    connect(m_downloadWorker, &DownloadWorker::finished, this, &MainWindow::onDownloadDone);
    m_downloadWorker->start();
}

void MainWindow::onDownloadProgress(qint64 done, qint64 total) {
    if (total > 0) {
        m_progressBar->setRange(0, (int)total);
        m_progressBar->setValue((int)done);
        int pct = total > 0 ? (int)(done * 100 / total) : 0;
        m_progressBar->setFormat(
            QString("%1%  %2/%3 MB")
            .arg(pct)
            .arg(done / 1048576.0, 0, 'f', 1)
            .arg(total / 1048576.0, 0, 'f', 1));
    } else {
        m_progressBar->setRange(0, 0);
        m_progressBar->setFormat(QString::fromUtf8("下载中… %1 MB")
            .arg(done / 1048576.0, 0, 'f', 1));
    }
}

void MainWindow::onDownloadLog(const QString& msg) { appendLog(msg); }

void MainWindow::onDownloadDone(int code) {
    m_downloadBtn->setEnabled(true);
    m_cancelBtn->setEnabled(false);
    if (code == DWD_OK) {
        if (m_progressWin) { m_progressWin->finish(true); }
        appendLog(QString::fromUtf8("\xE2\x9C\x85 视频已保存：%1").arg(m_savePath));
        m_progressBar->setValue(m_progressBar->maximum());
        QMessageBox::information(this, "完成",
            QString::fromUtf8("✅ 视频已保存：%1").arg(m_savePath));
    } else if (code == DWD_ERR_CANCEL) {
        if (m_progressWin) { m_progressWin->finish(false); m_progressWin->deleteLater(); m_progressWin = nullptr; }
        appendLog(QString::fromUtf8("\xE2\x9A\xA0\xEF\xB8\x8F 下载已取消"));
        m_progressBar->setFormat("等待下载...");
    } else {
        if (m_progressWin) { m_progressWin->finish(false); m_progressWin->deleteLater(); m_progressWin = nullptr; }
        appendLog(QString::fromUtf8("\xE2\x9D\x8C 下载失败"));
        m_progressBar->setFormat("等待下载...");
        QMessageBox::critical(this, "错误", "下载过程中发生错误");
    }
    m_downloadWorker->deleteLater();
    m_downloadWorker = nullptr;
}

void MainWindow::onCancel() {
    if (m_downloadWorker && m_downloadWorker->isRunning()) {
        m_downloadWorker->cancel();
        appendLog(QString::fromUtf8("\xE2\x9A\xA0\xEF\xB8\x8F 正在取消下载..."));
    }
    m_downloadBtn->setEnabled(true);
    m_cancelBtn->setEnabled(false);
}

void MainWindow::onBrowse() {
    QString dir = QFileDialog::getExistingDirectory(this, "选择目录",
        m_pathEdit->text());
    if (!dir.isEmpty()) {
        m_pathEdit->setText(QDir::toNativeSeparators(dir));
    }
}

/* ── 更新 ── */
void MainWindow::onCheckUpdate() {
    if (!updateCheckFn) {
        appendLog(QString::fromUtf8("\xE2\x9D\x8C 更新 DLL 未加载"));
        return;
    }
    appendLog(QString::fromUtf8("\xF0\x9F\x94\x8D 正在检查更新..."));

    m_updateChecker = new UpdateChecker(updateCheckFn, APP_VERSION, this);
    connect(m_updateChecker, &UpdateChecker::finished, this, &MainWindow::onUpdateDone);
    m_updateChecker->start();
}

void MainWindow::onUpdateDone(int code) {
    DUD_UpdateInfo* info = m_updateChecker->info();

    /* 网络/解析错误 - 弹窗告知用户 + 日志 */
    if (code != DUD_OK || info->status == DUD_STATUS_REMOTE_ERR || info->status == DUD_STATUS_PARSE_ERR) {
        QString errMsg = QString::fromWCharArray(info->message);
        if (errMsg.isEmpty()) errMsg = QString::fromUtf8("无法连接到更新服务器");
        appendLog(QString::fromUtf8("\xE2\x9D\x8C 检查更新失败：%1").arg(errMsg));
        QMessageBox::warning(this,
            QString::fromUtf8("检查更新失败"),
            QString::fromUtf8("无法获取更新信息：\n%1\n\n请检查网络连接后重试。").arg(errMsg));
        m_updateChecker->deleteLater();
        m_updateChecker = nullptr;
        return;
    }

    QString msg = QString::fromWCharArray(info->message);
    appendLog(msg);

    if (info->status == DUD_STATUS_UPDATE_AVAIL) {
        QString notes = QString::fromWCharArray(info->release_notes);
        QString downloadUrl = QString::fromWCharArray(info->download_url);
        m_updateUrl = downloadUrl;

        QMessageBox msgBox(this);
        msgBox.setWindowTitle("发现新版本");
        QString text = QString::fromUtf8("最新版本：%1\n当前版本：%2")
            .arg(QString::fromWCharArray(info->remote_ver)).arg(APP_VERSION);
        if (!notes.isEmpty()) text += "\n\n更新日志：\n" + notes;
        if (!downloadUrl.isEmpty()) text += "\n\n是否立即下载更新？";
        msgBox.setText(text);
        QPushButton* autoBtn = msgBox.addButton(QString::fromUtf8("\xE2\xAC\x87\xEF\xB8\x8F 自动下载"), QMessageBox::AcceptRole);
        msgBox.addButton("取消", QMessageBox::RejectRole);
        msgBox.setDefaultButton(autoBtn);
        msgBox.exec();
        if (msgBox.clickedButton() == autoBtn && !downloadUrl.isEmpty()) {
            onDownloadUpdate();
        } else if (msgBox.clickedButton() != autoBtn) {
            appendLog(QString::fromUtf8("\xE2\x8F\xAD\xEF\xB8\x8F 用户跳过更新"));
        }
    } else if (info->status == DUD_STATUS_UP_TO_DATE) {
        QMessageBox::information(this,
            QString::fromUtf8("\xE2\x9C\x85 已是最新"),
            QString::fromUtf8("当前已是最新版本（%1）").arg(APP_VERSION));
    } else {
        appendLog(QString::fromUtf8("\xE2\x9A\xA0\xEF\xB8\x8F 未知更新状态"));
    }
    m_updateChecker->deleteLater();
    m_updateChecker = nullptr;
}

void MainWindow::onDownloadUpdate() {
    if (!downloadFn) return;

    QString appDir  = QCoreApplication::applicationDirPath();
    QString tempDir = QDir::temp().absoluteFilePath("dy_upd");
    QDir().mkpath(tempDir);

    appendLog(QString::fromUtf8("\xF0\x9F\x93\xA5 正在下载更新（8线程, 4分片）..."));
    m_progressBar->setValue(0);
    m_progressBar->setFormat("准备下载...");
    g_updBar = m_progressBar;
    g_updPartIdx = 0;

    static const char* PART_URLS[] = {
        "https://dl.hyxse.cn/douyin/download/part1_core.zip",
        "https://dl.hyxse.cn/douyin/download/part2_qt_base.zip",
        "https://dl.hyxse.cn/douyin/download/part3_qt_extra.zip",
        "https://dl.hyxse.cn/douyin/download/part4_plugins.zip",
    };
    const int PN = 4;

    class AutoUpdater : public QThread {
    public:
        AutoUpdater(PFN_Download fn, QString dir, QString tdir, QObject* parent)
            : QThread(parent), m_fn(fn), m_dir(dir), m_tdir(tdir), m_ok(false) {}

        static int s_upd_progress(int64_t done, int64_t total) {
            if (g_updBar && total > 0) {
                int basePct = g_updPartIdx * (100 / 4);
                int partPct = (int)(done * (100 / 4) / total);
                int pct = basePct + partPct;
                if (pct > 100) pct = 100;
                QString fmt = QString("\xE5\x88\x86\xE7\x89\x87 %1/4 — %2%").arg(g_updPartIdx + 1).arg(partPct);
                QMetaObject::invokeMethod(g_updBar, "setValue", Qt::QueuedConnection, Q_ARG(int, pct));
                QMetaObject::invokeMethod(g_updBar, "setFormat", Qt::QueuedConnection, Q_ARG(QString, fmt));
            }
            return 0;
        }

        QString error() const { return m_err; }
        bool ok() const { return m_ok; }

        void run() override {
            g_updCtx = this;
            int cancel = 0;
            for (g_updPartIdx = 0; g_updPartIdx < 4; g_updPartIdx++) {
                QString dest = m_tdir + QString("/part%1.zip").arg(g_updPartIdx + 1);
                std::wstring u = QString::fromUtf8(PART_URLS[g_updPartIdx]).toStdWString();
                std::wstring p = dest.toStdWString();

                DWD_Config cfg = {};
                cfg.threads  = 8;
                cfg.chunk_kb = 256;
                cfg.timeout_sec = 30;
                cfg.cancel   = &cancel;
                cfg.on_progress = s_upd_progress;

                int r = m_fn(u.c_str(), p.c_str(), 0, &cfg);
                if (r != DWD_OK || QFileInfo(dest).size() < 1024) {
                    m_err = QString("\xE4\xB8\x8B\xE8\xBD\xBD\xE5\x88\x86\xE7\x89\x87 %1 \xE5\xA4\xB1\xE8\xB4\xA5").arg(g_updPartIdx + 1);
                    g_updCtx = nullptr;
                    return;
                }
            }

            /* 解压 */
            for (int i = 0; i < 4; i++) {
                QString zip = m_tdir + QString("/part%1.zip").arg(i + 1);
                QProcess proc;
                proc.start("powershell", {"-NoProfile", "-Command",
                    QString("Expand-Archive -Path '%1' -DestinationPath '%2' -Force").arg(zip).arg(m_tdir)});
                proc.waitForFinished(120000);
                if (proc.exitCode() != 0) { m_err = QString("\xE8\xA7\xA3\xE5\x8E\x8B\xE5\x88\x86\xE7\x89\x87 %1 \xE5\xA4\xB1\xE8\xB4\xA5").arg(i + 1); g_updCtx = nullptr; return; }
                QFile::remove(zip);
            }

            /* 替换脚本 — UTF-8 + chcp 65001 处理中文路径 */
            QString bat = QDir::temp().absoluteFilePath("dy_upd.bat");
            QFile f(bat);
            if (f.open(QIODevice::WriteOnly)) {
                f.write("@echo off\r\n");
                f.write("chcp 65001 >NUL\r\n");
                f.write("title Updating DouyinVideoDownload...\r\n");
                f.write("echo Waiting for app to close...\r\n");
                f.write(":loop\r\n");
                f.write("timeout /T 2 /NOBREAK >NUL\r\n");
                f.write("tasklist /FI \"IMAGENAME eq DouyinVideoDownload.exe\" 2>NUL | find /I \"DouyinVideoDownload.exe\" >NUL\r\n");
                f.write("if not errorlevel 1 goto loop\r\n");
                f.write("echo Copying files...\r\n");
                f.write(QString("xcopy /E /Y /Q \"%1\\*\" \"%2\\\" >NUL\r\n").arg(m_tdir).arg(m_dir).toUtf8());
                f.write("echo Cleanup...\r\n");
                f.write(QString("rmdir /S /Q \"%1\" 2>NUL\r\n").arg(m_tdir).toUtf8());
                f.write("echo Starting app...\r\n");
                f.write(QString("start \"\" \"%1\\DouyinVideoDownload.exe\"\r\n").arg(m_dir).toUtf8());
                f.write("del \"%~f0\"\r\n");
                f.close();
            } else { m_err = "\xE6\x97\xA0\xE6\xB3\x95\xE5\x88\x9B\xE5\xBB\xBA\xE6\x9B\xB4\xE6\x96\xB0\xE8\x84\x9A\xE6\x9C\xAC"; g_updCtx = nullptr; return; }
            m_ok = true;
            g_updCtx = nullptr;
        }

        PFN_Download m_fn; QString m_dir, m_tdir, m_err;
        bool m_ok;
    };

    auto* w = new AutoUpdater(downloadFn, appDir, tempDir, this);
    connect(w, &QThread::finished, this, [=]() {
        if (w->ok()) {
            appendLog(QString::fromUtf8("\xE2\x9C\x85 更新就绪"));
            QMessageBox::information(this,
                QString::fromUtf8("\xE2\xAC\x87\xEF\xB8\x8F 即将更新"),
                QString::fromUtf8("更新已下载并解压完毕。\n\n"
                    "点击确定后程序将自动关闭、替换文件并重新启动。"));
            QProcess::startDetached("cmd.exe", {"/C", QDir::temp().absoluteFilePath("dy_upd.bat")});
            QCoreApplication::quit();
        } else {
            appendLog(QString::fromUtf8("\xE2\x9D\x8C %1").arg(w->error()));
            m_progressBar->setFormat("等待下载...");
            QMessageBox::warning(this, "更新失败", w->error());
        }
        w->deleteLater();
    });
    w->start();
}

/* ── 工具 ── */
void MainWindow::appendLog(const QString& msg) {
    QString ts = QDateTime::currentDateTime().toString("hh:mm:ss");
    m_logEdit->append("[" + ts + "] " + msg);
}
