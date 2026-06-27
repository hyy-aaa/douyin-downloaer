/*
 * MainWindow.h - DouyinVideoDownload v1.1.4
 * 抖音视频下载器 Qt6 主窗口
 */

#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QMainWindow>
#include <QLineEdit>
#include <QPushButton>
#include <QProgressBar>
#include <QLabel>
#include <QTextEdit>
#include <QSpinBox>
#include <QTabWidget>
#include <QGroupBox>
#include <QThread>
#include <QMutex>
#include <QCheckBox>
#include <QStringList>
#include <QDialog>
#include <QVBoxLayout>
#include <QTimer>
#include <atomic>
#include <windows.h>

#include "DouyinParse.h"
#include "DouyinDownload.h"
#include "DouyinUpdate.h"

/* ────────── DLL 函数指针 ────────── */
typedef int  (*PFN_Parse)(const wchar_t*, DouyinVideoInfo*);
typedef void (*PFN_ParseErr)(wchar_t*, int);
typedef int  (*PFN_Download)(const wchar_t*, const wchar_t*, int64_t, const DWD_Config*);
typedef int  (*PFN_UpdateCheck)(const wchar_t*, DUD_UpdateInfo*, const wchar_t*, int);
typedef int  (*PFN_UpdateDl)(const wchar_t*, const wchar_t*, DUD_ProgressCB, int*);

/* ────────── 独立进度窗口 ────────── */
class ProgressWindow : public QDialog {
    Q_OBJECT
public:
    ProgressWindow(int threads, QWidget* parent = nullptr);
    void updateThread(int idx, qint64 done, qint64 total);
    void setAutoClose(bool enabled);
    void finish(bool success);
private:
    QVector<QProgressBar*> m_bars;
    QLabel* m_statusLabel;
    bool m_autoClose;
    QTimer* m_timer;
};

/* ────────── ParseWorker ────────── */
class ParseWorker : public QThread {
    Q_OBJECT
public:
    ParseWorker(PFN_Parse fn, const QString& url, QObject* parent = nullptr);
    void run() override;
    const DouyinVideoInfo& result() const { return m_info; }
    int    code()   const { return m_code; }
    QString error() const { return m_err; }
signals:
    void finished(int code);
private:
    PFN_Parse m_fn;
    QString   m_url;
    DouyinVideoInfo m_info;
    int    m_code;
    QString m_err;
};

/* ────────── DownloadWorker ────────── */
class DownloadWorker : public QThread {
    Q_OBJECT
public:
    DownloadWorker(PFN_Download fn, const QString& url, const QString& path,
                   int64_t size, int threads, QObject* parent = nullptr);
    void run() override;
    void cancel();
signals:
    void progress(qint64 done, qint64 total);
    void logMessage(const QString& msg);
    void finished(int code);
private:
    PFN_Download m_fn;
    QString  m_url, m_path;
    int64_t  m_size;
    int      m_threads;
    std::atomic<int> m_cancel;
};

/* ────────── UpdateChecker ────────── */
class UpdateChecker : public QThread {
    Q_OBJECT
public:
    UpdateChecker(PFN_UpdateCheck fn, const QString& localVer, QObject* parent = nullptr);
    void run() override;
    DUD_UpdateInfo* info() { return &m_info; }
signals:
    void finished(int code);
private:
    PFN_UpdateCheck m_fn;
    QString m_localVer;
    DUD_UpdateInfo m_info;
};

/* ────────── MainWindow ────────── */
class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow();
    /* 供 DLL 回调从任意线程安全调用 */
    void onDownloadProgress(qint64 done, qint64 total);
    void appendLog(const QString& msg);
    ProgressWindow* m_progressWin;  /* 独立进度窗口 */

private slots:
    void onParse();
    void onDownload();
    void onCancel();
    void onBrowse();
    void onCheckUpdate();
    void onDownloadUpdate();
    void onParseDone(int code);
    void onDownloadLog(const QString& msg);
    void onDownloadDone(int code);
    void onUpdateDone(int code);

private:
    void loadDlls();
    void setUiState(bool busy);

    /* DLL */
    HMODULE m_hParse, m_hDownload, m_hUpdate;
    PFN_Parse       parseFn;
    PFN_ParseErr    parseErrFn;
    PFN_Download    downloadFn;
    PFN_UpdateCheck updateCheckFn;
    PFN_UpdateDl    updateDlFn;

    /* Workers */
    ParseWorker*    m_parseWorker;
    DownloadWorker* m_downloadWorker;
    UpdateChecker*  m_updateChecker;

    /* Data */
    DouyinVideoInfo m_videoInfo;
    QString m_videoUrl;
    int64_t m_fileSize;
    QString m_savePath;
    QStringList m_pendingLogs;

    /* UI - Download Tab */
    QLineEdit*   m_urlEdit;
    QPushButton* m_parseBtn;
    QPushButton* m_downloadBtn;
    QPushButton* m_cancelBtn;
    QPushButton* m_browseBtn;
    QLineEdit*   m_pathEdit;
    QLabel*      m_infoLabel;
    QProgressBar*m_progressBar;
    QTextEdit*   m_logEdit;

    /* UI - Settings Tab */
    QSpinBox*    m_threadSpin;
    QCheckBox*   m_showProgressCb;
    QCheckBox*   m_autoCloseCb;
    QCheckBox*   m_autoUpdateCb;
    QPushButton* m_checkBtn;

    QString      m_updateUrl;
};

#endif
