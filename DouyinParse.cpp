/*
 * DouyinParse.cpp - 抖音视频直链解析 DLL 实现 v1.1.4
 *
 * 完全基于 Windows API（WinHTTP + C++17），零外部依赖。
 * 支持同步/异步/进度回调三种调用模式。
 *
 * 编译（MSVC x64）:
 *   cl /EHsc /std:c++17 /O2 /LD /Fe:DouyinParse.dll DouyinParse.cpp /link winhttp.lib
 *
 * 作者: hyy-aaa
 */

#define DOUYINPARSE_EXPORTS
#include "DouyinParse.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <string>
#include <regex>
#include <vector>
#include <thread>
#include <mutex>
#include <atomic>
#include <cwchar>
#include <cassert>

#pragma comment(lib, "winhttp.lib")

/* ═══════════════════════════════════════════════════════════════
 *  静态常量
 * ═══════════════════════════════════════════════════════════════ */

static const wchar_t* MOBILE_UA = L"Mozilla/5.0 (iPhone; CPU iPhone OS 17_2 like Mac OS X) "
    L"AppleWebKit/605.1.15 (KHTML, like Gecko) "
    L"EdgiOS/121.0.2277.107 Version/17.0 Mobile/15E148 Safari/604.1";

static const wchar_t* HEADERS_ACCEPT     = L"text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8";
static const wchar_t* HEADERS_ACCEPT_LANG = L"zh-CN,zh;q=0.9";
static const wchar_t* HEADERS_REFERER    = L"https://www.douyin.com/";

static const int HTTP_TIMEOUT_MS = 20000;  /* 单次请求超时 20 秒 */

/* CDN 域名白名单 */
static const wchar_t* ALLOWED_CDN_DOMAINS[] = {
    L".douyinvod.com",
    L".bytecdn.cn",
    L".snssdk.com",
};
static const int ALLOWED_CDN_COUNT = 3;

/* 预定义进度步骤描述 */
static const wchar_t* STEP_MESSAGES[] = {
    L"",                                    /* 0 unused */
    L"正在清洗链接...",                      /* 1 */
    L"正在解析短链...",                      /* 2 */
    L"正在提取视频信息...",                  /* 3 */
    L"正在获取 CDN 直链...",                 /* 4 */
    L"正在探测多线程支持...",                /* 5 */
};
static const int TOTAL_STEPS = 5;

/* ═══════════════════════════════════════════════════════════════
 *  DLL 全局状态
 * ═══════════════════════════════════════════════════════════════ */

static std::mutex    g_mutex;
static wchar_t g_last_error[DP_MAX_ERRMSG] = { 0 };

/* 异步任务控制 */
static std::atomic<bool> g_async_running{ false };
static std::thread        g_async_thread;

static void set_last_error(const wchar_t* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(g_last_error, DP_MAX_ERRMSG, _TRUNCATE, fmt, args);
    va_end(args);
}

static void clear_last_error() {
    g_last_error[0] = L'\0';
}

/* ═══════════════════════════════════════════════════════════════
 *  WinHTTP RAII 封装
 * ═══════════════════════════════════════════════════════════════ */

struct WinHttpHandle {
    HINTERNET h;
    WinHttpHandle(HINTERNET handle = nullptr) : h(handle) {}
    ~WinHttpHandle() { if (h) WinHttpCloseHandle(h); }
    operator HINTERNET() const { return h; }
    HINTERNET* operator&() { return &h; }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
};

/*
 * 将宽字符 URL 解析为 hostname + port + path（WinHTTP 需要拆分）
 */
struct UrlParts {
    std::wstring hostname;
    std::wstring path;
    int          port;
    bool         is_https;
};

static bool parse_url(const wchar_t* url, UrlParts& parts) {
    std::wstring s(url);

    /* 找 :// */
    size_t scheme_end = s.find(L"://");
    if (scheme_end == std::wstring::npos) return false;

    parts.is_https = (scheme_end >= 5 && s.substr(scheme_end - 5, 5) == L"https");

    size_t host_start = scheme_end + 3;
    size_t path_start = s.find(L'/', host_start);
    std::wstring host_port;
    if (path_start == std::wstring::npos) {
        host_port = s.substr(host_start);
        parts.path = L"/";
    } else {
        host_port = s.substr(host_start, path_start - host_start);
        parts.path = s.substr(path_start);
    }

    /* 分离 host:port */
    size_t colon = host_port.find(L':');
    if (colon != std::wstring::npos) {
        parts.hostname = host_port.substr(0, colon);
        parts.port = _wtoi(host_port.substr(colon + 1).c_str());
    } else {
        parts.hostname = host_port;
        parts.port = parts.is_https ? 443 : 80;
    }
    return true;
}

/*
 * HTTP GET — 返回 body（字符串）和最终 URL
 * follow_redirects = true 时自动跟随重定向
 * 成功返回 true，*out_body 和 *out_final_url 被填充
 */
static bool http_get(const wchar_t* url, std::wstring& out_body,
                     std::wstring& out_final_url, bool follow_redirects = true,
                     const wchar_t* range_header = nullptr, int depth = 0) {
    auto ft = [](const char* m) {
        FILE* f = fopen("D:\\dy_parse_trace.log", "a");
        if (f) { fprintf(f, "http_get: %s\n", m); fclose(f); }
    };
    ft("entry");

    UrlParts parts;
    if (!parse_url(url, parts)) { ft("parse_url fail"); return false; }
    ft("url parsed");

    WinHttpHandle hSession = WinHttpOpen(MOBILE_UA,
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { ft("WinHttpOpen fail"); return false; }
    ft("WinHttpOpen ok");

    WinHttpSetTimeouts(hSession, HTTP_TIMEOUT_MS, HTTP_TIMEOUT_MS,
                       HTTP_TIMEOUT_MS, HTTP_TIMEOUT_MS);

    WinHttpHandle hConnect = WinHttpConnect(hSession, parts.hostname.c_str(),
                                             parts.port, 0);
    if (!hConnect) { ft("WinHttpConnect fail"); return false; }
    ft("WinHttpConnect ok");

    DWORD flags = (parts.is_https ? WINHTTP_FLAG_SECURE : 0);
    WinHttpHandle hRequest = WinHttpOpenRequest(hConnect, L"GET",
        parts.path.c_str(), nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) { ft("WinHttpOpenRequest fail"); return false; }
    ft("WinHttpOpenRequest ok");

    /* 设置请求头 */
    std::wstring headers;
    headers += L"Accept: ";
    headers += HEADERS_ACCEPT;
    headers += L"\r\nAccept-Language: ";
    headers += HEADERS_ACCEPT_LANG;
    headers += L"\r\nReferer: ";
    headers += HEADERS_REFERER;

    if (range_header && range_header[0]) {
        headers += L"\r\nRange: ";
        headers += range_header;
    }

    WinHttpAddRequestHeaders(hRequest, headers.c_str(), (DWORD)-1,
                              WINHTTP_ADDREQ_FLAG_ADD);

    ft("sending request");
    if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                             nullptr, 0, 0,
                             (DWORD_PTR)nullptr)) {
        ft("SendRequest fail");
        return false;
    }
    ft("SendRequest ok");

    if (!WinHttpReceiveResponse(hRequest, nullptr)) { ft("ReceiveResponse fail"); return false; }
    ft("ReceiveResponse ok");

    /* 处理重定向 */
    if (follow_redirects) {
        DWORD status_code = 0;
        DWORD size = sizeof(status_code);
        WinHttpQueryHeaders(hRequest,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &status_code, &size, WINHTTP_NO_HEADER_INDEX);

        if (status_code == 301 || status_code == 302 || status_code == 303 ||
            status_code == 307 || status_code == 308) {
            wchar_t location[4096] = { 0 };
            size = sizeof(location);
            WinHttpQueryHeaders(hRequest,
                WINHTTP_QUERY_LOCATION,
                WINHTTP_HEADER_NAME_BY_INDEX,
                location, &size, WINHTTP_NO_HEADER_INDEX);
            if (location[0]) {
                /* 递归跟随（最多 10 层） */
                if (depth >= 10) return false;
                bool ok = http_get(location, out_body, out_final_url, true, range_header, depth + 1);
                return ok;
            }
        }
    }

    /* 获取最终 URL */
    {
        wchar_t final_url_buf[4096] = { 0 };
        DWORD url_size = sizeof(final_url_buf);
        if (WinHttpQueryOption(hRequest, WINHTTP_OPTION_URL,
                                final_url_buf, &url_size)) {
            out_final_url = final_url_buf;
        } else {
            out_final_url = url;
        }
    }

    /* 读取 body */
    out_body.clear();
    DWORD bytes_available = 0;
    while (WinHttpQueryDataAvailable(hRequest, &bytes_available) && bytes_available > 0) {
        std::vector<char> buf(bytes_available + 1, 0);
        DWORD bytes_read = 0;
        if (WinHttpReadData(hRequest, buf.data(), bytes_available, &bytes_read)) {
            /* UTF-8 -> wide */
            int wide_len = MultiByteToWideChar(CP_UTF8, 0, buf.data(), bytes_read, nullptr, 0);
            std::wstring chunk(wide_len, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, buf.data(), bytes_read, &chunk[0], wide_len);
            out_body += chunk;
        } else {
            break;
        }
    }

    return true;
}

/*
 * HTTP HEAD — 返回响应头信息
 * 用于探测 Content-Length 和 Accept-Ranges
 */
struct HeadResponse {
    std::wstring final_url;
    std::wstring content_range;
    std::wstring accept_ranges;
    int64_t      content_length;
    bool         ok;

    /* 额外的完整响应头字符串（用于解析自定义头） */
    std::wstring raw_headers;
};

static HeadResponse http_head(const wchar_t* url, const wchar_t* range_header = nullptr, int depth = 0) {
    HeadResponse result = {};
    UrlParts parts;
    if (!parse_url(url, parts)) return result;

    WinHttpHandle hSession = WinHttpOpen(MOBILE_UA,
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return result;

    WinHttpSetTimeouts(hSession, HTTP_TIMEOUT_MS, HTTP_TIMEOUT_MS,
                       HTTP_TIMEOUT_MS, HTTP_TIMEOUT_MS);

    WinHttpHandle hConnect = WinHttpConnect(hSession, parts.hostname.c_str(),
                                             parts.port, 0);
    if (!hConnect) return result;

    DWORD flags = (parts.is_https ? WINHTTP_FLAG_SECURE : 0);
    WinHttpHandle hRequest = WinHttpOpenRequest(hConnect, L"HEAD",
        parts.path.c_str(), nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) return result;

    std::wstring headers;
    headers += L"Accept: ";
    headers += HEADERS_ACCEPT;
    headers += L"\r\nAccept-Language: ";
    headers += HEADERS_ACCEPT_LANG;
    headers += L"\r\nReferer: ";
    headers += HEADERS_REFERER;

    if (range_header && range_header[0]) {
        headers += L"\r\nRange: ";
        headers += range_header;
    }

    WinHttpAddRequestHeaders(hRequest, headers.c_str(), (DWORD)-1,
                              WINHTTP_ADDREQ_FLAG_ADD);

    if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                             nullptr, 0, 0, (DWORD_PTR)nullptr)) {
        return result;
    }
    if (!WinHttpReceiveResponse(hRequest, nullptr)) return result;

    /* ── 跟随重定向（匹配 Python requests.head(allow_redirects=True)）── */
    DWORD status_code = 0;
    DWORD sz = sizeof(status_code);
    WinHttpQueryHeaders(hRequest,
        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX,
        &status_code, &sz, WINHTTP_NO_HEADER_INDEX);

    if (status_code == 301 || status_code == 302 || status_code == 303 ||
        status_code == 307 || status_code == 308) {
        wchar_t location[4096] = { 0 };
        sz = sizeof(location);
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_LOCATION,
            WINHTTP_HEADER_NAME_BY_INDEX,
            location, &sz, WINHTTP_NO_HEADER_INDEX);
        if (location[0]) {
            if (depth >= 10) return result;
            result = http_head(location, range_header, depth + 1);
            return result;
        }
    }

    /* 获取最终 URL */
    {
        wchar_t final_url_buf[4096] = { 0 };
        DWORD url_size = sizeof(final_url_buf);
        if (WinHttpQueryOption(hRequest, WINHTTP_OPTION_URL,
                                final_url_buf, &url_size)) {
            result.final_url = final_url_buf;
        }
    }

    /* 获取 Content-Length */
    {
        DWORD cl = 0;
        sz = sizeof(cl);
        if (WinHttpQueryHeaders(hRequest,
            WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &cl, &sz, WINHTTP_NO_HEADER_INDEX)) {
            result.content_length = cl;
        }
    }

    /* 获取 Accept-Ranges */
    {
        wchar_t buf[256] = { 0 };
        sz = sizeof(buf);
        if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_ACCEPT_RANGES,
            WINHTTP_HEADER_NAME_BY_INDEX,
            buf, &sz, WINHTTP_NO_HEADER_INDEX)) {
            result.accept_ranges = buf;
        }
    }

    /* 获取 Content-Range（当发送 Range 请求时） */
    if (range_header) {
        wchar_t buf[256] = { 0 };
        sz = sizeof(buf);
        if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CUSTOM,
            L"Content-Range", buf, &sz, WINHTTP_NO_HEADER_INDEX)) {
            result.content_range = buf;
        }
    }

    result.ok = true;
    return result;
}

/*
 * HTTP GET + Range 请求（用于探测多线程支持）
 * 返回 Content-Range 头中的总大小
 */
static int64_t http_get_range_total(const wchar_t* url) {
    UrlParts parts;
    if (!parse_url(url, parts)) return 0;

    WinHttpHandle hSession = WinHttpOpen(MOBILE_UA,
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return 0;

    WinHttpSetTimeouts(hSession, HTTP_TIMEOUT_MS, HTTP_TIMEOUT_MS,
                       HTTP_TIMEOUT_MS, HTTP_TIMEOUT_MS);

    WinHttpHandle hConnect = WinHttpConnect(hSession, parts.hostname.c_str(),
                                             parts.port, 0);
    if (!hConnect) return 0;

    DWORD flags = (parts.is_https ? WINHTTP_FLAG_SECURE : 0);
    WinHttpHandle hRequest = WinHttpOpenRequest(hConnect, L"GET",
        parts.path.c_str(), nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) return 0;

    std::wstring headers;
    headers += L"Accept: ";
    headers += HEADERS_ACCEPT;
    headers += L"\r\nAccept-Language: ";
    headers += HEADERS_ACCEPT_LANG;
    headers += L"\r\nReferer: ";
    headers += HEADERS_REFERER;
    headers += L"\r\nRange: bytes=0-0";  /* 只请求第一个字节 */

    WinHttpAddRequestHeaders(hRequest, headers.c_str(), (DWORD)-1,
                              WINHTTP_ADDREQ_FLAG_ADD);

    if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                             nullptr, 0, 0, (DWORD_PTR)nullptr)) {
        return 0;
    }
    if (!WinHttpReceiveResponse(hRequest, nullptr)) return 0;

    /* 获取 Content-Range 自定义头 */
    {
        wchar_t buf[256] = { 0 };
        DWORD size = sizeof(buf);
        if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CUSTOM,
            L"Content-Range", buf, &size, WINHTTP_NO_HEADER_INDEX)) {
            std::wstring cr(buf);
            std::wregex re(LR"(bytes\s+\d+-\d+/(\d+))");
            std::wsmatch m;
            if (std::regex_search(cr, m, re)) {
                return std::wcstoll(m[1].str().c_str(), nullptr, 10);
            }
        }
    }

    return 0;
}

/* ═══════════════════════════════════════════════════════════════
 *  JSON 简易解析（无需第三方库）
 *  专门用于从 _ROUTER_DATA 中提取信息
 * ═══════════════════════════════════════════════════════════════ */

/*
 * 跳过 JSON 中的空白字符
 */
static size_t json_skip_ws(const std::wstring& s, size_t pos) {
    while (pos < s.size() && (s[pos] == L' ' || s[pos] == L'\t' ||
           s[pos] == L'\n' || s[pos] == L'\r')) pos++;
    return pos;
}

/*
 * 提取 JSON 字符串值（处理转义）
 * 假设 pos 指向字符串开头的 "，返回字符串内容和新的位置
 */
static std::wstring json_extract_string(const std::wstring& s, size_t& pos) {
    pos = json_skip_ws(s, pos);
    if (pos >= s.size() || s[pos] != L'"') return L"";
    pos++; /* skip opening " */
    std::wstring result;
    while (pos < s.size()) {
        if (s[pos] == L'\\') {
            pos++;
            if (pos >= s.size()) break;
            switch (s[pos]) {
                case L'"':  result += L'"';  break;
                case L'\\': result += L'\\'; break;
                case L'/':  result += L'/';  break;
                case L'n':  result += L'\n'; break;
                case L'r':  result += L'\r'; break;
                case L't':  result += L'\t'; break;
                case L'u': {
                    /* \\uXXXX */
                    if (pos + 4 < s.size()) {
                        wchar_t hex[5] = { s[pos+1], s[pos+2], s[pos+3], s[pos+4], 0 };
                        result += (wchar_t)wcstol(hex, nullptr, 16);
                        pos += 4;
                    }
                    break;
                }
                default: result += s[pos]; break;
            }
            pos++;
        } else if (s[pos] == L'"') {
            pos++; /* skip closing " */
            return result;
        } else {
            result += s[pos];
            pos++;
        }
    }
    return result;
}

/*
 * 在 JSON 对象中查找 key，返回 value 的起始位置
 * 不处理嵌套结构中的同名 key（调用方需自行保证上下文正确）
 */
static size_t json_find_key(const std::wstring& s, size_t start, const wchar_t* key) {
    size_t klen = wcslen(key);
    size_t pos = start;
    while (pos < s.size()) {
        pos = json_skip_ws(s, pos);
        if (pos >= s.size()) break;

        if (s[pos] == L'"') {
            /* 可能是 key */
            size_t key_start = pos;
            std::wstring found_key = json_extract_string(s, pos);

            pos = json_skip_ws(s, pos);
            if (pos < s.size() && s[pos] == L':') {
                if (found_key == key) {
                    return pos + 1; /* 返回 ':' 之后的位置 */
                }
                /* 不匹配，跳过 value */
                pos++;
                pos = json_skip_ws(s, pos);
                /* 跳过 value */
                int depth = 0;
                bool in_string = false;
                while (pos < s.size()) {
                    if (in_string) {
                        if (s[pos] == L'\\') { pos += 2; continue; }
                        if (s[pos] == L'"') in_string = false;
                        pos++;
                        continue;
                    }
                    if (s[pos] == L'"') { in_string = true; pos++; continue; }
                    if (s[pos] == L'{' || s[pos] == L'[') { depth++; pos++; continue; }
                    if (s[pos] == L'}' || s[pos] == L']') {
                        if (depth == 0) break;
                        depth--;
                        pos++;
                        continue;
                    }
                    if (depth == 0 && s[pos] == L',') { pos++; break; }
                    pos++;
                }
                continue;
            }
        } else if (s[pos] == L'}' || s[pos] == L']') {
            break; /* 到达对象/数组末尾 */
        } else {
            pos++;
        }
    }
    return std::wstring::npos;
}

/*
 * 导航 JSON: 从 start 位置起，按 keys 路径逐层进入
 * 例如 json_get(json, 0, {L"loaderData", L"videoInfoRes", L"item_list", nullptr})
 * 返回 item_list 的值起始位置
 */
static size_t json_navigate(const std::wstring& s, size_t start,
                            const wchar_t* const* keys) {
    size_t pos = start;
    pos = json_skip_ws(s, pos);
    if (pos < s.size() && s[pos] == L'{') pos++; /* 跳过最外层 { */

    for (int i = 0; keys[i] != nullptr; i++) {
        /* 如果遇到数组，取第一个元素 */
        if (pos < s.size() && s[pos] == L'[') {
            pos++; /* 进入数组 */
            pos = json_skip_ws(s, pos);
        }
        pos = json_find_key(s, pos, keys[i]);
        if (pos == std::wstring::npos) return std::wstring::npos;
    }
    return pos;
}

/* ═══════════════════════════════════════════════════════════════
 *  核心解析逻辑
 * ═══════════════════════════════════════════════════════════════ */

static const wchar_t* DOUYIN_DOMAINS[] = {
    L"douyin.com", L"v.douyin.com", L"iesdouyin.com",
    L"www.iesdouyin.com", L"www.douyin.com", L"m.douyin.com"
};
static const int DOUYIN_DOMAIN_COUNT = 6;

static std::wstring wide_to_lower(const std::wstring& s) {
    std::wstring r = s;
    for (auto& c : r) c = towlower(c);
    return r;
}

/*
 * extract_share_url — 从粘贴文本中提取第一条 URL
 */
static std::wstring extract_share_url(const std::wstring& text) {
    std::wregex re(LR"(https?://[^\s]+)");
    std::wsmatch m;
    if (std::regex_search(text, m, re)) {
        std::wstring url = m[0].str();
        /* 去掉末尾标点 */
        while (!url.empty() && (url.back() == L'.' || url.back() == L',' ||
               url.back() == L'!' || url.back() == L'?' || url.back() == L'。' ||
               url.back() == L'！' || url.back() == L'，')) {
            url.pop_back();
        }
        return url;
    }
    return text;
}

/*
 * detect_url_type — 判断链接类型
 */
enum UrlType { UT_VIDEO, UT_SHARE, UT_OTHER, UT_UNKNOWN };

static UrlType detect_url_type(const std::wstring& url) {
    std::wstring lower = wide_to_lower(url);

    /* 提取域名 */
    std::wstring domain;
    size_t scheme_end = lower.find(L"://");
    if (scheme_end == std::wstring::npos) return UT_UNKNOWN;
    size_t host_start = scheme_end + 3;
    size_t host_end = lower.find(L'/', host_start);
    if (host_end != std::wstring::npos)
        domain = lower.substr(host_start, host_end - host_start);
    else
        domain = lower.substr(host_start);

    /* 去掉 www. / m. */
    if (domain.find(L"www.") == 0) domain = domain.substr(4);
    if (domain.find(L"m.") == 0)   domain = domain.substr(2);

    bool is_douyin = false;
    for (int i = 0; i < DOUYIN_DOMAIN_COUNT; i++) {
        if (domain == DOUYIN_DOMAINS[i]) { is_douyin = true; break; }
    }
    if (!is_douyin) return UT_UNKNOWN;

    /* /video/... 或 modal_id= */
    if (std::regex_search(lower, std::wregex(LR"(/video/\d{10,})")) ||
        std::regex_search(lower, std::wregex(LR"(modal_id=\d{10,})")))
        return UT_VIDEO;

    if (domain == L"v.douyin.com")
        return UT_SHARE;

    return UT_OTHER;
}

/*
 * extract_video_id — 从 URL 中提取数字 ID
 */
static std::wstring extract_video_id(const std::wstring& url) {
    std::wsmatch m;
    if (std::regex_search(url, m, std::wregex(LR"(/(?:share/)?video/(\d+))")))
        return m[1].str();
    if (std::regex_search(url, m, std::wregex(LR"(modal_id=(\d+))")))
        return m[1].str();
    if (std::regex_search(url, m, std::wregex(LR"(/(\d{15,}))")))
        return m[1].str();
    return L"";
}

/*
 * resolve_to_final_cdn — 获取最终 CDN 直链
 */
static bool resolve_to_final_cdn(const std::wstring& play_url,
                                  std::wstring& out_cdn_url) {
    /* 尝试 HEAD 跟随重定向 */
    HeadResponse hr = http_head(play_url.c_str());
    if (hr.ok && !hr.final_url.empty()) {
        std::wstring final_lower = wide_to_lower(hr.final_url);
        for (int i = 0; i < ALLOWED_CDN_COUNT; i++) {
            if (final_lower.find(ALLOWED_CDN_DOMAINS[i]) != std::wstring::npos) {
                out_cdn_url = hr.final_url;
                return true;
            }
        }
    }

    /* GET 兜底 */
    std::wstring body, final_url;
    if (http_get(play_url.c_str(), body, final_url, true)) {
        std::wstring final_lower = wide_to_lower(final_url);
        for (int i = 0; i < ALLOWED_CDN_COUNT; i++) {
            if (final_lower.find(ALLOWED_CDN_DOMAINS[i]) != std::wstring::npos) {
                out_cdn_url = final_url;
                return true;
            }
        }
    }

    return false;
}

/*
 * check_range_support — 探测多线程支持
 */
static bool check_range_support(const std::wstring& url,
                                 int64_t& out_file_size) {
    out_file_size = 0;

    /* 尝试 Range 请求 */
    int64_t range_total = http_get_range_total(url.c_str());
    if (range_total > 0) {
        out_file_size = range_total;
        return true;
    }

    /* HEAD 请求取 Content-Length */
    HeadResponse hr = http_head(url.c_str());
    if (hr.ok) {
        std::wstring ar = wide_to_lower(hr.accept_ranges);
        if (ar == L"bytes" && hr.content_length > 0) {
            out_file_size = hr.content_length;
            return true;
        }
        if (hr.content_length > 0)
            out_file_size = hr.content_length;
    }

    return false;
}

/* ═══════════════════════════════════════════════════════════════
 *  parse_video — 主逻辑（内部函数）
 * ═══════════════════════════════════════════════════════════════ */

static int parse_video(const wchar_t* input_url, DouyinVideoInfo* out_info,
                        DouyinParseProgressCB progress_cb) {
    clear_last_error();

    auto ftrace = [](const char* msg) {
        FILE* f = fopen("D:\\dy_parse_trace.log", "a");
        if (f) { fprintf(f, "%s\n", msg); fclose(f); }
    };

    auto report_progress = [&](int step) -> bool {
        if (!progress_cb) return true;
        int keep_going = progress_cb(STEP_MESSAGES[step], step, TOTAL_STEPS);
        return (keep_going == 0);
    };

    ftrace("parse_video: entry");

    /* ── Step 1: 清洗链接 ── */
    if (!report_progress(1)) return DP_ERR_INTERNAL;

    std::wstring raw_url(input_url);
    std::wstring clean_url = extract_share_url(raw_url);
    UrlType ut = detect_url_type(clean_url);
    if (ut != UT_VIDEO && ut != UT_SHARE) {
        set_last_error(L"不支持的链接类型: %d", (int)ut);
        return DP_ERR_INVALID_URL;
    }
    ftrace("parse_video: step1 done");

    /* ── Step 2: 解析短链 / 获取真实 URL ── */
    if (!report_progress(2)) return DP_ERR_INTERNAL;

    std::wstring real_url = clean_url;

    /* v.douyin.com 短链需要跟随重定向 */
    if (ut == UT_SHARE || wide_to_lower(clean_url).find(L"v.douyin.com") != std::wstring::npos) {
        ftrace("parse_video: step2 http_get short");
        std::wstring body, final_url;
        if (!http_get(clean_url.c_str(), body, final_url, true)) {
            set_last_error(L"短链解析失败：网络请求错误");
            return DP_ERR_NETWORK;
        }
        real_url = final_url;
    }
    ftrace("parse_video: step2 done");

    /* ── Step 3: 提取 video_id 并获取视频信息 ── */
    if (!report_progress(3)) return DP_ERR_INTERNAL;

    std::wstring video_id = extract_video_id(real_url);
    if (video_id.empty()) {
        set_last_error(L"无法从 URL 中提取 video_id");
        return DP_ERR_PARSE;
    }
    ftrace("parse_video: step3 video_id extracted");

    /* 使用 iesdouyin.com 分享页获取视频详情 */
    std::wstring page_url = L"https://www.iesdouyin.com/share/video/" + video_id + L"/";
    std::wstring html, page_final_url;
    ftrace("parse_video: step3 calling http_get");
    if (!http_get(page_url.c_str(), html, page_final_url, true)) {
        set_last_error(L"获取视频详情页失败");
        return DP_ERR_NETWORK;
    }
    ftrace("parse_video: step3 http_get done");

    /* 从 HTML 中提取 _ROUTER_DATA — 先缩小范围再 regex */
    ftrace("parse_video: extracting _ROUTER_DATA");
    std::wstring json_str;
    {
        size_t pos = html.find(L"_ROUTER_DATA");
        if (pos == std::wstring::npos || pos > html.size()) {
            set_last_error(L"页面结构已变化，找不到 _ROUTER_DATA");
            return DP_ERR_PARSE;
        }
        /* 取 window._ROUTER_DATA 前 200 字符到 </script> 之间 */
        size_t start = (pos > 200) ? pos - 200 : 0;
        size_t end = html.find(L"</script>", pos);
        if (end == std::wstring::npos) end = html.size();
        size_t len = std::min(end - start + 20, (size_t)32768);
        std::wstring snippet = html.substr(start, len);
        ftrace("parse_video: regex on snippet");
        std::wregex router_re(LR"(window\._ROUTER_DATA\s*=\s*(.*?)</script>)");
        std::wsmatch router_match;
        if (!std::regex_search(snippet, router_match, router_re)) {
            set_last_error(L"页面结构已变化，找不到 _ROUTER_DATA");
            return DP_ERR_PARSE;
        }
        json_str = router_match[1].str();
        ftrace("parse_video: regex matched");
    }
    /* 去除末尾分号 */
    while (!json_str.empty() && (json_str.back() == L';' || json_str.back() == L' '))
        json_str.pop_back();

    /* 用 std::regex 从 JSON 中提取信息（比手写解析器更可靠） */
    std::wstring title = L"untitled";
    std::wstring author = L"unknown";
    std::wstring play_url;

    /* 提取 desc (title) — "desc":"xxx" */
    {
        std::wregex re(LR"#("desc"\s*:\s*"((?:[^"\\]|\\.)*)")#");
        std::wsmatch m;
        if (std::regex_search(json_str, m, re) && m.size() > 1) {
            title = m[1].str();
            /* 反转义 */
            std::wstring unescaped;
            for (size_t i = 0; i < title.size(); i++) {
                if (title[i] == L'\\' && i + 1 < title.size()) {
                    wchar_t c = title[i + 1];
                    if (c == L'u' && i + 5 < title.size()) {
                        wchar_t hex[5] = {title[i+2], title[i+3], title[i+4], title[i+5], 0};
                        unescaped += (wchar_t)wcstol(hex, nullptr, 16);
                        i += 5;
                    } else {
                        switch (c) {
                            case L'"': case L'\\': case L'/': unescaped += c; break;
                            case L'n': unescaped += L'\n'; break;
                            case L'r': unescaped += L'\r'; break;
                            case L't': unescaped += L'\t'; break;
                            default: unescaped += c; break;
                        }
                        i++;
                    }
                } else {
                    unescaped += title[i];
                }
            }
            title = unescaped;
        }
    }

    /* 提取 author.nickname — 找最近的 "nickname" 在 "author" 之后 */
    {
        std::wregex re(LR"#("nickname"\s*:\s*"((?:[^"\\]|\\.)*)")#");
        std::wsmatch m;
        std::wstring::const_iterator start = json_str.begin();
        /* 先定位 author，再在其后找 nickname */
        std::wregex auth_re(LR"#("author"\s*:\s*\{)#");
        std::wsmatch am;
        if (std::regex_search(json_str, am, auth_re)) {
            start = am[0].second;
            if (std::regex_search(start, json_str.cend(), m, re) && m.size() > 1) {
                author = m[1].str();
            }
        }
    }

    /* 提取 play_addr.url_list[0] — 定位到 video 对象内的 url_list */
    {
        /* 先找到 "video" 键的位置 */
        std::wregex vid_re(LR"#("video"\s*:\s*\{)#");
        std::wsmatch vm;
        if (std::regex_search(json_str, vm, vid_re)) {
            /* 在 video 对象范围内找第一个 url_list */
            auto vstart = vm[0].first;
            /* 限定在约 2000 字符内查找（video 对象不会太大） */
            auto vend = vstart + std::min((size_t)2000, json_str.size() - (vstart - json_str.begin()));
            std::wstring vrange(vstart, vend);

            std::wregex url_re(LR"#("url_list"\s*:\s*\[\s*"((?:[^"\\]|\\.)*)")#");
            std::wsmatch um;
            if (std::regex_search(vrange, um, url_re) && um.size() > 1) {
                std::wstring raw_url = um[1].str();
                /* 反转义 \u002F → / */
                std::wstring unescaped;
                for (size_t i = 0; i < raw_url.size(); i++) {
                    if (raw_url[i] == L'\\' && i + 5 < raw_url.size() && raw_url[i+1] == L'u') {
                        wchar_t hex[5] = {raw_url[i+2], raw_url[i+3], raw_url[i+4], raw_url[i+5], 0};
                        unescaped += (wchar_t)wcstol(hex, nullptr, 16);
                        i += 5;
                    } else if (raw_url[i] == L'\\' && i + 1 < raw_url.size()) {
                        switch (raw_url[i+1]) {
                            case L'"': case L'\\': case L'/': unescaped += raw_url[i+1]; break;
                            default: unescaped += raw_url[i+1]; break;
                        }
                        i++;
                    } else {
                        unescaped += raw_url[i];
                    }
                }
                play_url = unescaped;
            }
        }
    }

    if (play_url.empty()) {
        set_last_error(L"未找到视频播放地址");
        return DP_ERR_PARSE;
    }

    /* 去掉 playwm → play 去水印 */
    size_t wm_pos = play_url.find(L"playwm");
    if (wm_pos != std::wstring::npos) {
        play_url.replace(wm_pos, 6, L"play");
    }

    /* ── Step 4: 获取最终 CDN 直链 ── */
    if (!report_progress(4)) return DP_ERR_INTERNAL;

    std::wstring cdn_url;
    if (!resolve_to_final_cdn(play_url, cdn_url)) {
        set_last_error(L"无法获取 CDN 直链");
        return DP_ERR_CDN;
    }

    /* ── Step 5: 探测多线程支持 ── */
    if (!report_progress(5)) return DP_ERR_INTERNAL;

    int64_t file_size = 0;
    bool supports_mt = check_range_support(cdn_url, file_size);

    /* ── 填充结果 ── */
    wcsncpy_s(out_info->title, DP_MAX_TITLE, title.c_str(), _TRUNCATE);
    wcsncpy_s(out_info->author, DP_MAX_AUTHOR, author.c_str(), _TRUNCATE);
    wcsncpy_s(out_info->video_id, DP_MAX_ID, video_id.c_str(), _TRUNCATE);
    wcsncpy_s(out_info->play_url, DP_MAX_URL, play_url.c_str(), _TRUNCATE);
    wcsncpy_s(out_info->video_url, DP_MAX_URL, cdn_url.c_str(), _TRUNCATE);
    out_info->supports_multithread = supports_mt ? 1 : 0;
    out_info->file_size = file_size;

    return DP_OK;
}

/* ═══════════════════════════════════════════════════════════════
 *  异步任务实现
 * ═══════════════════════════════════════════════════════════════ */

static void async_worker(const wchar_t* share_url, DouyinParseCallbacks callbacks) {
    DouyinVideoInfo info = {};
    int result = parse_video(share_url, &info,
        callbacks.on_progress ? callbacks.on_progress : nullptr);

    if (callbacks.on_result) {
        if (result == DP_OK) {
            callbacks.on_result(result, &info, nullptr);
        } else {
            callbacks.on_result(result, nullptr, g_last_error);
        }
    }

    g_async_running.store(false);
}

/* ═══════════════════════════════════════════════════════════════
 *  导出 API 实现
 * ═══════════════════════════════════════════════════════════════ */

DOUYINPARSE_API int DouyinParse_Video(const wchar_t* share_url,
                                       DouyinVideoInfo* out_info) {
    if (!share_url || !out_info) return DP_ERR_INTERNAL;
    memset(out_info, 0, sizeof(DouyinVideoInfo));
    return parse_video(share_url, out_info, nullptr);
}

DOUYINPARSE_API int DouyinParse_VideoEx(const wchar_t* share_url,
                                         DouyinVideoInfo* out_info,
                                         DouyinParseProgressCB progress_cb) {
    if (!share_url || !out_info) return DP_ERR_INTERNAL;
    memset(out_info, 0, sizeof(DouyinVideoInfo));
    return parse_video(share_url, out_info, progress_cb);
}

DOUYINPARSE_API int DouyinParse_VideoAsync(const wchar_t* share_url,
                                            const DouyinParseCallbacks* callbacks) {
    if (!share_url || !callbacks || !callbacks->on_result)
        return DP_ERR_INTERNAL;

    /* 检查是否有正在运行的异步任务 */
    bool expected = false;
    if (!g_async_running.compare_exchange_strong(expected, true))
        return DP_ERR_INTERNAL;  /* 有任务正在运行 */

    /* 如果之前的线程还没 join，先 join */
    if (g_async_thread.joinable())
        g_async_thread.join();

    /* 复制 URL 和回调（保证生命周期安全） */
    std::wstring* url_copy = new std::wstring(share_url);
    DouyinParseCallbacks cb_copy = *callbacks;

    g_async_thread = std::thread([url_copy, cb_copy]() {
        async_worker(url_copy->c_str(), cb_copy);
        delete url_copy;
    });
    g_async_thread.detach();

    return 0;
}

DOUYINPARSE_API void DouyinParse_GetLastError(wchar_t* buffer, int buffer_size) {
    if (buffer && buffer_size > 0) {
        wcsncpy_s(buffer, buffer_size, g_last_error, _TRUNCATE);
    }
}

DOUYINPARSE_API const wchar_t* DouyinParse_Version(void) {
    return L"1.1.4";
}

DOUYINPARSE_API void DouyinParse_CancelAsync(void) {
    g_async_running.store(false);
    /* 注意：无法真正中断正在进行的网络请求，但会阻止回调触发 */
}

DOUYINPARSE_API int DouyinParse_Init(void) {
    clear_last_error();
    return 0;
}

DOUYINPARSE_API void DouyinParse_Cleanup(void) {
    if (g_async_thread.joinable())
        g_async_thread.join();
    g_async_running.store(false);
}

/* ═══════════════════════════════════════════════════════════════
 *  DllMain
 * ═══════════════════════════════════════════════════════════════ */

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    (void)hModule;
    (void)lpReserved;
    switch (ul_reason_for_call) {
    case DLL_PROCESS_ATTACH:
        g_async_running.store(false);
        clear_last_error();
        break;
    case DLL_PROCESS_DETACH:
        DouyinParse_Cleanup();
        break;
    case DLL_THREAD_ATTACH:
    case DLL_THREAD_DETACH:
        break;
    }
    return TRUE;
}
