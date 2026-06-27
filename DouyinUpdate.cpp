/*
 * DouyinUpdate.cpp - 基于 version.json 的自动更新检查 v1.1.4
 *
 * 从 https://dl.hyxse.cn/douyin/download/version.json 获取版本信息。
 *
 * 编译: g++ -shared -static -o DouyinUpdate.dll DouyinUpdate.cpp -lwinhttp -std=c++17 -O2 -s
 */

#define DOUYINUPDATE_EXPORTS
#include "DouyinUpdate.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <string>
#include <vector>
#include <algorithm>

#pragma comment(lib, "winhttp.lib")

/* ═══════════════════════════════════════════════════════
 *  默认配置
 * ═══════════════════════════════════════════════════════ */

static const wchar_t* DEFAULT_VERSION_URL =
    L"https://dl.hyxse.cn/douyin/download/version.json";
static const int DEFAULT_TIMEOUT_MS = 15000;

static const wchar_t* UA = L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
    L"AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";

/* ═══════════════════════════════════════════════════════
 *  工具
 * ═══════════════════════════════════════════════════════ */

static wchar_t g_err[512] = {};

static void seterr(const wchar_t* fmt, ...) {
    va_list a; va_start(a, fmt);
    _vsnwprintf(g_err, 512, fmt, a);
    va_end(a);
}

/*
 * 简单 JSON 字符串提取
 * JSON 字符串在双引号中, 返回解码后的值
 */
static std::wstring json_str(const std::wstring& s, size_t& pos) {
    while (pos < s.size() && s[pos] != L'"') pos++;
    if (pos >= s.size()) return L"";
    pos++; /* skip " */
    std::wstring r;
    while (pos < s.size() && s[pos] != L'"') {
        if (s[pos] == L'\\' && pos+1 < s.size()) {
            pos++;
            switch (s[pos]) {
                case L'"':  r += L'"';  break;
                case L'\\': r += L'\\'; break;
                case L'n':  r += L'\n'; break;
                case L'r':  r += L'\r'; break;
                case L't':  r += L'\t'; break;
                default:    r += s[pos]; break;
            }
        } else r += s[pos];
        pos++;
    }
    if (pos < s.size()) pos++; /* skip closing " */
    return r;
}

/*
 * 在 JSON 字符串中跳过到下一个 key 的值位置
 * 返回 key 的 value 起始位置, 找不到返回 npos
 */
static size_t json_val_of(const std::wstring& s, const wchar_t* key) {
    std::wstring k = L"\"" + std::wstring(key) + L"\"";
    size_t p = s.find(k);
    if (p == std::wstring::npos) return std::wstring::npos;
    p += k.size();
    /* 跳过冒号和空白 */
    while (p < s.size() && (s[p] == L':' || s[p] == L' ' || s[p] == L'\t' || s[p] == L'\n')) p++;
    return p;
}

/*
 * 比较两个版本号 (如 "1.1.4" vs "1.1.3")
 * 返回 >0 若 a > b, <0 若 a < b, 0 相等
 */
static int cmp_ver(const std::wstring& a, const std::wstring& b) {
    const wchar_t *pa = a.c_str(), *pb = b.c_str();
    while (*pa || *pb) {
        int na = 0, nb = 0;
        while (*pa >= L'0' && *pa <= L'9') { na = na*10 + (*pa - L'0'); pa++; }
        while (*pb >= L'0' && *pb <= L'9') { nb = nb*10 + (*pb - L'0'); pb++; }
        if (na != nb) return na - nb;
        if (*pa == L'.') pa++;
        if (*pb == L'.') pb++;
        /* 跳过非数字非点号字符 */
        while (*pa && *pa != L'.' && (*pa < L'0' || *pa > L'9')) pa++;
        while (*pb && *pb != L'.' && (*pb < L'0' || *pb > L'9')) pb++;
    }
    return 0;
}

/* ═══════════════════════════════════════════════════════
 *  HTTP GET (轻量, 仅用于获取 version.json)
 * ═══════════════════════════════════════════════════════ */

struct UrlP { std::wstring host, path; int port; bool https; };

static bool urlp(const wchar_t* u, UrlP& p) {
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

static int fetch_json(const wchar_t* url, std::wstring& body, int timeout_ms) {
    UrlP p; if (!urlp(url, p)) return DUD_ERR_NET;

    HINTERNET hS = WinHttpOpen(UA, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                nullptr, nullptr, 0);
    if (!hS) { seterr(L"WinHttpOpen 失败"); return DUD_ERR_NET; }
    WinHttpSetTimeouts(hS, timeout_ms, timeout_ms, timeout_ms, timeout_ms);

    HINTERNET hC = WinHttpConnect(hS, p.host.c_str(), p.port, 0);
    if (!hC) { WinHttpCloseHandle(hS); return DUD_ERR_NET; }

    DWORD fl = p.https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hR = WinHttpOpenRequest(hC, L"GET", p.path.c_str(),
        nullptr, nullptr, nullptr, fl);
    if (!hR) { WinHttpCloseHandle(hC); WinHttpCloseHandle(hS); return DUD_ERR_NET; }

    std::wstring hdr = L"Accept: application/json\r\nCache-Control: no-cache";
    WinHttpAddRequestHeaders(hR, hdr.c_str(), (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);

    if (!WinHttpSendRequest(hR, nullptr, 0, nullptr, 0, 0, 0)) {
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
        seterr(L"请求发送失败"); return DUD_ERR_REMOTE;
    }
    if (!WinHttpReceiveResponse(hR, nullptr)) {
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
        seterr(L"无响应"); return DUD_ERR_REMOTE;
    }

    DWORD st = 0, sz = sizeof(st);
    WinHttpQueryHeaders(hR, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        nullptr, &st, &sz, nullptr);
    if (st != 200) {
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
        seterr(L"服务器返回 HTTP %d", st); return DUD_ERR_REMOTE;
    }

    body.clear();
    std::vector<char> buf(4096);
    while (true) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hR, &avail) || avail == 0) break;
        if (avail > 4096) avail = 4096;
        DWORD rd = 0;
        if (!WinHttpReadData(hR, buf.data(), avail, &rd) || rd == 0) break;
        int wlen = MultiByteToWideChar(CP_UTF8, 0, buf.data(), rd, nullptr, 0);
        std::wstring chunk(wlen, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, buf.data(), rd, &chunk[0], wlen);
        body += chunk;
    }

    WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
    return DUD_OK;
}

/* ═══════════════════════════════════════════════════════
 *  检查更新
 * ═══════════════════════════════════════════════════════ */

int DouyinUpdate_Check(const wchar_t* local_ver, DUD_UpdateInfo* info,
                        const wchar_t* remote_url, int timeout_sec) {
    if (!local_ver || !info) return DUD_ERR_PARSE;
    memset(info, 0, sizeof(DUD_UpdateInfo));

    const wchar_t* rurl = (remote_url && remote_url[0]) ? remote_url : DEFAULT_VERSION_URL;
    int tmo = (timeout_sec > 0) ? timeout_sec * 1000 : DEFAULT_TIMEOUT_MS;

    /* ── 1. 获取 version.json ── */
    std::wstring json;
    int r = fetch_json(rurl, json, tmo);
    if (r != DUD_OK) {
        info->status = DUD_STATUS_REMOTE_ERR;
        wcsncpy_s(info->message, DUD_MAX_NOTES, g_err, _TRUNCATE);
        return DUD_OK; /* 远程不可达不是致命错误 */
    }

    /* ── 2. 解析 version.json ── */
    /* 提取 version */
    std::wstring remote_ver;
    {
        size_t p = json_val_of(json, L"version");
        if (p != std::wstring::npos) {
            remote_ver = json_str(json, p);
        }
    }
    if (remote_ver.empty()) {
        info->status = DUD_STATUS_PARSE_ERR;
        wcscpy_s(info->message, DUD_MAX_NOTES, L"version.json 中缺少 version 字段");
        return DUD_OK;
    }
    wcsncpy_s(info->remote_ver, DUD_MAX_VERSION, remote_ver.c_str(), _TRUNCATE);

    /* 提取 download.package_url */
    /* JSON 结构: "download": { "package_url": "..." } */
    {
        size_t dp = json_val_of(json, L"package_url");
        if (dp != std::wstring::npos) {
            std::wstring dl = json_str(json, dp);
            wcsncpy_s(info->download_url, DUD_MAX_URL, dl.c_str(), _TRUNCATE);
        }
    }

    /* 提取 release_notes */
    {
        size_t np = json_val_of(json, L"release_notes");
        if (np != std::wstring::npos) {
            std::wstring notes = json_str(json, np);
            wcsncpy_s(info->release_notes, DUD_MAX_NOTES, notes.c_str(), _TRUNCATE);
        }
    }

    /* 提取 exe_size */
    {
        size_t sp = json_val_of(json, L"exe_size");
        if (sp != std::wstring::npos) {
            std::wstring num;
            while (sp < json.size() && ((json[sp] >= L'0' && json[sp] <= L'9') || json[sp] == L'-')) {
                num += json[sp++];
            }
            info->exe_size = std::wcstoll(num.c_str(), nullptr, 10);
        }
    }

    /* ── 3. 比较版本 ── */
    std::wstring local(local_ver);
    if (cmp_ver(remote_ver, local) > 0) {
        info->status = DUD_STATUS_UPDATE_AVAIL;
        _snwprintf(info->message, DUD_MAX_NOTES,
            L"发现新版本 %s (当前 %s)", remote_ver.c_str(), local.c_str());
    } else {
        info->status = DUD_STATUS_UP_TO_DATE;
        _snwprintf(info->message, DUD_MAX_NOTES,
            L"已是最新版本 %s", local.c_str());
    }

    return DUD_OK;
}

/* ═══════════════════════════════════════════════════════
 *  下载更新
 * ═══════════════════════════════════════════════════════ */

int DouyinUpdate_Download(const wchar_t* url, const wchar_t* path,
                           DUD_ProgressCB prog, int* cancel, int depth = 0) {
    if (!url || !path) return DUD_ERR_NET;

    UrlP p; if (!urlp(url, p)) return DUD_ERR_NET;

    HINTERNET hS = WinHttpOpen(UA, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                nullptr, nullptr, 0);
    if (!hS) { seterr(L"WinHttpOpen 失败"); return DUD_ERR_NET; }
    WinHttpSetTimeouts(hS, 60000, 60000, 60000, 60000);

    HINTERNET hC = WinHttpConnect(hS, p.host.c_str(), p.port, 0);
    if (!hC) { WinHttpCloseHandle(hS); return DUD_ERR_NET; }

    DWORD fl = p.https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hR = WinHttpOpenRequest(hC, L"GET", p.path.c_str(),
        nullptr, nullptr, nullptr, fl);
    if (!hR) { WinHttpCloseHandle(hC); WinHttpCloseHandle(hS); return DUD_ERR_NET; }

    WinHttpAddRequestHeaders(hR, L"Accept: */*\r\n", (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);

    if (!WinHttpSendRequest(hR, nullptr, 0, nullptr, 0, 0, 0)) {
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
        return DUD_ERR_NET;
    }
    if (!WinHttpReceiveResponse(hR, nullptr)) {
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
        return DUD_ERR_NET;
    }

    /* 跟随 302 重定向 */
    DWORD st = 0, sz = sizeof(st);
    WinHttpQueryHeaders(hR, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        nullptr, &st, &sz, nullptr);
    if (st == 301 || st == 302 || st == 303 || st == 307 || st == 308) {
        wchar_t loc[4096] = {}; sz = sizeof(loc);
        WinHttpQueryHeaders(hR, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
            loc, &sz, WINHTTP_NO_HEADER_INDEX);
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
        if (loc[0]) {
            if (depth >= 10) return DUD_ERR_REMOTE;
            int r = DouyinUpdate_Download(loc, path, prog, cancel, depth + 1);
            return r;
        }
        return DUD_ERR_REMOTE;
    }

    /* Content-Length */
    int64_t total = 0;
    { DWORD cl = 0, sz = sizeof(cl);
      WinHttpQueryHeaders(hR, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
          nullptr, &cl, &sz, nullptr);
      total = cl; }

    HANDLE hFile = CreateFileW(path, GENERIC_WRITE, 0, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
        return DUD_ERR_REMOTE;
    }

    int64_t done = 0;
    std::vector<char> buf(65536);
    while (true) {
        if (cancel && *cancel) break;
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hR, &avail) || avail == 0) break;
        if (avail > 65536) avail = 65536;
        DWORD rd = 0;
        if (!WinHttpReadData(hR, buf.data(), avail, &rd) || rd == 0) break;
        DWORD wr = 0;
        WriteFile(hFile, buf.data(), rd, &wr, nullptr);
        done += wr;
        if (prog && prog(done, total)) { if (cancel) *cancel = 1; break; }
    }

    CloseHandle(hFile);
    WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);

    if (cancel && *cancel) return DUD_ERR_NET;
    if (prog) prog(total, total);
    return DUD_OK;
}

DOUYINUPDATE_API const wchar_t* DouyinUpdate_Version(void) { return L"1.1.4"; }
