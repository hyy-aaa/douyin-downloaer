/*
 * DouyinDownloaderCLI.cpp - 抖音下载器命令行版 v1.1.4
 *
 * 用法: DouyinDownloaderCLI <链接> [保存路径] [线程数]
 * 编译: g++ -mconsole -o DouyinDownloaderCLI.exe DouyinDownloaderCLI.cpp -O2 -std=c++17 -s
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cwchar>
#include <cstdlib>
#include "DouyinParse.h"
#include "DouyinDownload.h"

typedef int  (*PFN_Parse)(const wchar_t*, DouyinVideoInfo*);
typedef void (*PFN_ParseErr)(wchar_t*, int);
typedef int  (*PFN_Download)(const wchar_t*, const wchar_t*, int64_t, const DWD_Config*);

static int g_cancel = 0;
static int g_last_pct = -1;

static int progress_cb(int64_t done, int64_t total) {
    if (total > 0) {
        int pct = (int)(done * 100 / total);
        if (pct != g_last_pct) {
            g_last_pct = pct;
            printf("\r  [%3d%%] %.1f / %.1f MB", pct,
                done / 1048576.0, total / 1048576.0);
            if (pct >= 100) printf("\n");
            fflush(stdout);
        }
    }
    return 0;
}

static void thread_cb(int idx, int64_t done, int64_t total) {
    if (total > 0) {
        int pct = (int)(done * 100 / total);
        printf("\r  Thread %d: [%3d%%] %.1f / %.1f MB     ", idx+1, pct,
            done / 1048576.0, total / 1048576.0);
        fflush(stdout);
    }
}

static void log_cb(const wchar_t* msg) {
    wprintf(L"  %s\n", msg);
}

/* char* -> wchar_t* helper */
static wchar_t* to_wide(const char* s) {
    if (!s) return nullptr;
    int len = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    wchar_t* w = (wchar_t*)malloc(len * sizeof(wchar_t));
    if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, len);
    return w;
}

int main(int argc, char* argv[]) {
    SetConsoleOutputCP(CP_UTF8);

    if (argc < 2) {
        printf("DouyinDownloaderCLI v1.1.4 - by hyy-aaa\n\n");
        printf("Usage: DouyinDownloaderCLI <url> [save_path] [threads]\n");
        printf("  e.g. DouyinDownloaderCLI \"https://v.douyin.com/xxx/\"\n");
        printf("       DouyinDownloaderCLI \"https://v.douyin.com/xxx/\" out.mp4 8\n");
        return 1;
    }

    /* Load DLLs */
    HMODULE hParse = LoadLibraryW(L"DouyinParse.dll");
    HMODULE hDown  = LoadLibraryW(L"DouyinDownload.dll");
    if (!hParse || !hDown) {
        printf("ERROR: DouyinParse.dll or DouyinDownload.dll not found\n");
        return 1;
    }

    auto parseFn   = (PFN_Parse)GetProcAddress(hParse, "DouyinParse_Video");
    auto parseErr  = (PFN_ParseErr)GetProcAddress(hParse, "DouyinParse_GetLastError");
    auto downFn    = (PFN_Download)GetProcAddress(hDown, "DouyinDownload_Video");

    if (!parseFn || !downFn) {
        printf("ERROR: failed to get DLL exports\n");
        return 1;
    }

    /* Parse */
    wchar_t* wurl = to_wide(argv[1]);
    printf("Parsing: %s\n", argv[1]);

    DouyinVideoInfo info = {};
    int rc = parseFn(wurl, &info);
    free(wurl);

    if (rc != DP_OK) {
        wchar_t err[512] = {};
        if (parseErr) parseErr(err, 512);
        printf("FAILED: %S\n", err[0] ? err : L"unknown error");
        return 1;
    }

    printf("\nOK!\n");
    printf("  Title:  %S\n", info.title);
    printf("  Author: %S\n", info.author);
    printf("  Multi:  %s\n", info.supports_multithread ? "yes" : "no");
    if (info.file_size > 0)
        printf("  Size:   %.1f MB\n", info.file_size / 1048576.0);
    else
        printf("  Size:   unknown\n");

    /* Save path */
    wchar_t save_path[MAX_PATH] = {};
    if (argc >= 3) {
        wchar_t* wp = to_wide(argv[2]);
        wcscpy_s(save_path, wp);
        free(wp);
    } else {
        wchar_t safe[512];
        wcscpy_s(safe, info.title);
        for (int i = 0; safe[i]; i++)
            if (wcschr(L"\\/:*?\"<>|", safe[i])) safe[i] = L'_';
        _snwprintf(save_path, MAX_PATH, L"%s_%s.mp4", safe, info.video_id);
    }

    /* Threads */
    int threads = info.supports_multithread ? 4 : 1;
    if (argc >= 4) {
        threads = atoi(argv[3]);
        if (threads < 1) threads = 1;
        if (threads > 16) threads = 16;
    }

    printf("\nDownloading: %S\n", save_path);
    printf("  Threads: %d\n\n", threads);

    DWD_Config cfg = {};
    cfg.threads  = threads;
    cfg.chunk_kb = 64;
    cfg.timeout_sec = 30;
    cfg.cancel   = &g_cancel;
    cfg.on_progress = progress_cb;
    cfg.on_thread   = thread_cb;
    cfg.on_log      = log_cb;

    int drc = downFn(info.video_url, save_path, info.file_size, &cfg);

    printf("\n\n");
    if (drc == DWD_OK)
        printf("DONE: %S\n", save_path);
    else if (drc == DWD_ERR_CANCEL)
        printf("CANCELLED\n");
    else
        printf("FAILED (code=%d)\n", drc);

    FreeLibrary(hParse);
    FreeLibrary(hDown);
    return drc == DWD_OK ? 0 : 1;
}
