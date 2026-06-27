/*
 * DouyinDownload.cpp - 多线程 Range 分片下载 + 单线程兜底 v1.1.4
 * 零外部依赖, 仅 WinHTTP + Windows API
 *
 * 编译: g++ -shared -static -o DouyinDownload.dll DouyinDownload.cpp -lwinhttp -std=c++17 -O2 -s
 */

#define DOUYINDOWNLOAD_EXPORTS
#include "DouyinDownload.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <string>
#include <thread>
#include <mutex>
#include <atomic>
#include <vector>
#include <cstdarg>

#pragma comment(lib, "winhttp.lib")

/* ═══════════════════════════════════════════════════════
 *  全局
 * ═══════════════════════════════════════════════════════ */

static wchar_t g_err[512] = {};
static void seterr(const wchar_t* fmt, ...) {
    va_list a; va_start(a, fmt);
    _vsnwprintf(g_err, 512, fmt, a);
    va_end(a);
}

static const wchar_t* UA = L"Mozilla/5.0 (iPhone; CPU iPhone OS 17_2 like Mac OS X) "
    L"AppleWebKit/605.1.15 (KHTML, like Gecko) EdgiOS/121.0.2277.107 Version/17.0 Mobile/15E148 Safari/604.1";

/* ═══════════════════════════════════════════════════════
 *  WinHTTP 工具
 * ═══════════════════════════════════════════════════════ */

struct Url { std::wstring host, path; int port; bool https; };

static bool parse_url(const wchar_t* u, Url& p) {
    std::wstring s(u);
    size_t e = s.find(L"://"); if (e == std::wstring::npos) return false;
    p.https = (e >= 5 && s.substr(e-5,5) == L"https");
    size_t h = e+3, q = s.find(L'/', h);
    std::wstring hp = (q == std::wstring::npos) ? s.substr(h) : s.substr(h, q-h);
    p.path = (q == std::wstring::npos) ? L"/" : s.substr(q);
    auto c = hp.find(L':');
    if (c != std::wstring::npos) { p.host = hp.substr(0,c); p.port = _wtoi(hp.substr(c+1).c_str()); }
    else { p.host = hp; p.port = p.https ? 443 : 80; }
    return true;
}

/*
 * 单个 Range 分片下载（含 302 跟随 + 流式进度）
 */
typedef void (*SegProgressCB)(int64_t done, int64_t total, void* ctx);

static int64_t download_segment(const wchar_t* url, int64_t start, int64_t end,
                                 HANDLE hFile, int timeout_ms, int* cancel,
                                 SegProgressCB seg_prog = nullptr, void* seg_ctx = nullptr,
                                 int depth = 0) {
    Url p; if (!parse_url(url, p)) return -1;

    HINTERNET hS = WinHttpOpen(UA, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                               nullptr, nullptr, 0);
    if (!hS) return -1;
    WinHttpSetTimeouts(hS, timeout_ms, timeout_ms, timeout_ms, timeout_ms);

    HINTERNET hC = WinHttpConnect(hS, p.host.c_str(), p.port, 0);
    if (!hC) { WinHttpCloseHandle(hS); return -1; }

    DWORD fl = p.https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hR = WinHttpOpenRequest(hC, L"GET", p.path.c_str(),
        nullptr, nullptr, nullptr, fl);
    if (!hR) { WinHttpCloseHandle(hC); WinHttpCloseHandle(hS); return -1; }

    /* Range 头 */
    wchar_t range[128];
    if (end >= 0)
        _snwprintf(range, 128, L"bytes=%lld-%lld", start, end);
    else
        _snwprintf(range, 128, L"bytes=%lld-", start);

    std::wstring hdr = L"Accept: */*\r\n";
    hdr += L"Accept-Language: zh-CN,zh;q=0.9\r\n";
    hdr += L"Referer: https://www.douyin.com/\r\n";
    hdr += L"Range: ";
    hdr += range;
    WinHttpAddRequestHeaders(hR, hdr.c_str(), (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);

    if (!WinHttpSendRequest(hR, nullptr, 0, nullptr, 0, 0, 0)) {
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS); return -1;
    }
    if (!WinHttpReceiveResponse(hR, nullptr)) {
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS); return -1;
    }

    /* 检查状态码 — 先处理 302 重定向 */
    DWORD st = 0, sz = sizeof(st);
    WinHttpQueryHeaders(hR, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        nullptr, &st, &sz, nullptr);

    if (st == 301 || st == 302 || st == 303 || st == 307 || st == 308) {
        wchar_t location[4096] = { 0 };
        sz = sizeof(location);
        WinHttpQueryHeaders(hR, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
            location, &sz, WINHTTP_NO_HEADER_INDEX);
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
        if (location[0]) {
            if (depth >= 10) return -1;
            int64_t r = download_segment(location, start, end, hFile, timeout_ms, cancel, seg_prog, seg_ctx, depth + 1);
            return r;
        }
        return -1;
    }

    if (st != 206 && st != 200) {
        /* 记录失败原因到线程局部存储 */
        wchar_t seg_err[256];
        _snwprintf(seg_err, 256, L"分片 [%lld-%lld] HTTP %d (非206/200)", start, end, (int)st);
        seterr(L"%s", seg_err);
        /* 如果也通过 log 回调通知 */
        if (cancel == nullptr && st != 0) {
            /* 回调在 download_segment 内不可用，仅记录 */
        }
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
        return -1;
    }

    int64_t written = 0;
    OVERLAPPED ov = {};
    ov.Offset = (DWORD)(start & 0xFFFFFFFF);
    ov.OffsetHigh = (DWORD)(start >> 32);

    std::vector<char> buf(65536);
    while (true) {
        if (cancel && *cancel) {
            WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
            return -2;
        }
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hR, &avail) || avail == 0) break;
        if (avail > (DWORD)buf.size()) avail = (DWORD)buf.size();
        DWORD rd = 0;
        if (!WinHttpReadData(hR, buf.data(), avail, &rd) || rd == 0) break;
        DWORD wr = 0;
        if (!WriteFile(hFile, buf.data(), rd, &wr, &ov) || wr != rd) {
            WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
            return -1;
        }
        ov.Offset += wr;
        if (ov.Offset < (DWORD)wr) ov.OffsetHigh++;
        written += wr;
        if (seg_prog) seg_prog(written, end >= 0 ? (end - start + 1) : 0, seg_ctx);
    }

    WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
    return written;
}

/* ═══════════════════════════════════════════════════════
 *  多线程下载
 * ═══════════════════════════════════════════════════════ */

int DouyinDownload_Multi(const wchar_t* url, const wchar_t* path,
                          int64_t size, int threads,
                          DWD_ProgressCB prog, DWD_ThreadProgressCB tprog,
                          int* cancel) {
    if (!url || !path || threads < 1 || threads > 16) return DWD_ERR_PARAM;
    if (size <= 0) return DWD_ERR_PARAM;

    /* ── 预分配文件 ── */
    HANDLE hFile = CreateFileW(path, GENERIC_WRITE, 0, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) { seterr(L"无法创建文件: %s", path); return DWD_ERR_IO; }

    LARGE_INTEGER li; li.QuadPart = size;
    SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN);
    SetEndOfFile(hFile);
    CloseHandle(hFile);

    /* ── 计算分片 ── */
    int64_t chunk = size / threads;
    std::vector<std::thread> workers;
    std::atomic<int64_t> total_done{ 0 };
    std::atomic<int> errors{ 0 };
    std::atomic<int> cancelled{ 0 };

    const wchar_t* mobile_ua = UA;
    (void)mobile_ua;

    for (int i = 0; i < threads; i++) {
        int64_t seg_start = i * chunk;
        int64_t seg_end = (i == threads - 1) ? (size - 1) : (seg_start + chunk - 1);

        workers.emplace_back([=, &total_done, &errors, &cancelled]() {
            HANDLE hf = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_WRITE, nullptr,
                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf == INVALID_HANDLE_VALUE) { errors.fetch_add(1); return; }

            struct SegCtx { int idx; int64_t seg_total; DWD_ThreadProgressCB cb; };
            SegCtx ctx = { i, seg_end - seg_start + 1, tprog };

            auto seg_prog = [](int64_t done, int64_t, void* ctx) {
                auto* c = (SegCtx*)ctx;
                if (c->cb) c->cb(c->idx, done, c->seg_total);
            };

            int64_t got = download_segment(url, seg_start, seg_end, hf, 30000, cancel,
                                           seg_prog, &ctx);
            CloseHandle(hf);

            if (got == -2) { cancelled.fetch_add(1); return; }
            if (got < 0)   { errors.fetch_add(1); return; }

            total_done.fetch_add(got);

            /* 总进度 */
            if (prog) {
                int cancel_req = prog(total_done.load(), size);
                if (cancel_req && cancel) *cancel = 1;
            }
        });
    }

    /* 等待所有线程 */
    for (auto& t : workers) t.join();

    if (cancelled.load() > 0) { seterr(L"下载已取消"); return DWD_ERR_CANCEL; }
    if (errors.load() > 0)    {
        seterr(L"%d/%d 个线程下载失败 (CDN不支持Range或链接过期)", (int)errors.load(), threads);
        return DWD_ERR_NET;
    }

    /* 最终进度回调 */
    if (prog) prog(size, size);
    return DWD_OK;
}

/* ═══════════════════════════════════════════════════════
 *  单线程下载
 * ═══════════════════════════════════════════════════════ */

int DouyinDownload_Single(const wchar_t* url, const wchar_t* path,
                           DWD_ProgressCB prog, int* cancel) {
    if (!url || !path) return DWD_ERR_PARAM;

    Url p; if (!parse_url(url, p)) { seterr(L"URL 解析失败"); return DWD_ERR_PARAM; }

    HINTERNET hS = WinHttpOpen(UA, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                nullptr, nullptr, 0);
    if (!hS) { seterr(L"WinHttpOpen 失败"); return DWD_ERR_NET; }
    WinHttpSetTimeouts(hS, 30000, 30000, 30000, 30000);

    HINTERNET hC = WinHttpConnect(hS, p.host.c_str(), p.port, 0);
    if (!hC) { WinHttpCloseHandle(hS); return DWD_ERR_NET; }

    DWORD fl = p.https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hR = WinHttpOpenRequest(hC, L"GET", p.path.c_str(),
        nullptr, nullptr, nullptr, fl);
    if (!hR) { WinHttpCloseHandle(hC); WinHttpCloseHandle(hS); return DWD_ERR_NET; }

    std::wstring hdr = L"Accept: */*\r\nAccept-Language: zh-CN,zh;q=0.9\r\nReferer: https://www.douyin.com/";
    WinHttpAddRequestHeaders(hR, hdr.c_str(), (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);

    if (!WinHttpSendRequest(hR, nullptr, 0, nullptr, 0, 0, 0)) {
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
        return DWD_ERR_NET;
    }
    if (!WinHttpReceiveResponse(hR, nullptr)) {
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
        return DWD_ERR_NET;
    }

    /* 取 Content-Length */
    int64_t total = 0;
    { DWORD cl = 0, sz = sizeof(cl);
      WinHttpQueryHeaders(hR, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
          nullptr, &cl, &sz, nullptr);
      total = cl; }

    HANDLE hFile = CreateFileW(path, GENERIC_WRITE, 0, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
        seterr(L"无法创建文件"); return DWD_ERR_IO;
    }

    int64_t done = 0;
    std::vector<char> buf(65536);
    while (true) {
        if (cancel && *cancel) break;
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hR, &avail) || avail == 0) break;
        if (avail > (DWORD)buf.size()) avail = (DWORD)buf.size();
        DWORD rd = 0;
        if (!WinHttpReadData(hR, buf.data(), avail, &rd) || rd == 0) break;
        DWORD wr = 0;
        WriteFile(hFile, buf.data(), rd, &wr, nullptr);
        done += wr;
        if (prog && prog(done, total)) { if (cancel) *cancel = 1; break; }
    }

    CloseHandle(hFile);
    WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);

    if (cancel && *cancel) { seterr(L"下载已取消"); return DWD_ERR_CANCEL; }
    if (prog) prog(total, total);
    return DWD_OK;
}

/* ═══════════════════════════════════════════════════════
 *  智能下载（自动选多/单线程）
 * ═══════════════════════════════════════════════════════ */

int DouyinDownload_Video(const wchar_t* url, const wchar_t* path,
                          int64_t size, const DWD_Config* cfg) {
    if (!url || !path || !cfg) return DWD_ERR_PARAM;

    int threads = (cfg->threads > 0 && cfg->threads <= 16) ? cfg->threads : 1;
    DWD_ProgressCB      prog  = cfg->on_progress;
    DWD_ThreadProgressCB tprog = cfg->on_thread;
    int*                cancel= cfg->cancel;

    /* 如果 size 未知，先 HEAD 探测 */
    if (size <= 0 && threads > 1) {
        Url p; if (parse_url(url, p)) {
            HINTERNET hS = WinHttpOpen(UA, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
            if (hS) {
                WinHttpSetTimeouts(hS, 10000, 10000, 10000, 10000);
                HINTERNET hC = WinHttpConnect(hS, p.host.c_str(), p.port, 0);
                if (hC) {
                    DWORD fl = p.https ? WINHTTP_FLAG_SECURE : 0;
                    HINTERNET hR = WinHttpOpenRequest(hC, L"HEAD", p.path.c_str(),
                        nullptr, nullptr, nullptr, fl);
                    if (hR) {
                        WinHttpAddRequestHeaders(hR, L"Referer: https://www.douyin.com/\r\n", (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);
                        if (WinHttpSendRequest(hR, nullptr, 0, nullptr, 0, 0, 0) &&
                            WinHttpReceiveResponse(hR, nullptr)) {
                            DWORD cl = 0, sz = sizeof(cl);
                            if (WinHttpQueryHeaders(hR, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                                nullptr, &cl, &sz, nullptr)) {
                                size = (int64_t)cl;
                                if (cfg->on_log) {
                                    wchar_t buf[128];
                                    _snwprintf(buf, 128, L"HEAD 探测到文件大小: %.1f MB", size / 1048576.0);
                                    cfg->on_log(buf);
                                }
                            }
                        }
                        WinHttpCloseHandle(hR);
                    }
                    WinHttpCloseHandle(hC);
                }
                WinHttpCloseHandle(hS);
            }
        }
    }

    if (size > 0 && threads > 1) {
        if (cfg->on_log) {
            wchar_t buf[128];
            _snwprintf(buf, 128, L"启动 %d 线程多线程下载, 文件 %.1f MB", threads, size / 1048576.0);
            cfg->on_log(buf);
        }
        int r = DouyinDownload_Multi(url, path, size, threads, prog, tprog, cancel);
        if (r == DWD_OK) return DWD_OK;
        if (r == DWD_ERR_CANCEL) return DWD_ERR_CANCEL;
        if (cfg->on_log) cfg->on_log(L"多线程失败 (CDN可能不支持Range), 回退到单线程...");
    }

    return DouyinDownload_Single(url, path, prog, cancel);
}

DOUYINDOWNLOAD_API const wchar_t* DouyinDownload_Version(void) { return L"1.1.4"; }

DOUYINDOWNLOAD_API void DouyinDownload_GetLastError(wchar_t* buf, int sz) {
    if (buf && sz > 0) wcsncpy(buf, g_err, sz);
}
