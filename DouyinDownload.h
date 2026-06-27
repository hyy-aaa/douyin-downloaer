/*
 * DouyinDownload.h - 抖音视频下载引擎 DLL v1.1.4
 *
 * 多线程 Range 分片下载 / 单线程流式下载。
 * 配合 DouyinParse.dll：先解析拿到 video_url + file_size，再用本 DLL 下载。
 *
 * 典型调用:
 *   DouyinParse_Video(share_url, &info)
 *       ↓
 *   DouyinDownload_Video(info.video_url, save_path, info.file_size, &cfg)
 *
 * 作者: hyy-aaa  |  许可证: MIT
 */

#ifndef DOUYIN_DOWNLOAD_H
#define DOUYIN_DOWNLOAD_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/* ── DLL 导出 ── */
#ifdef DOUYINDOWNLOAD_EXPORTS
  #define DOUYINDOWNLOAD_API __declspec(dllexport)
#else
  #define DOUYINDOWNLOAD_API __declspec(dllimport)
#endif

/* ── 常量 ── */
#define DWD_MAX_PATH  512
#define DWD_MAX_URL   4096

/* ── 返回码 ── */
#define DWD_OK            0
#define DWD_ERR_NET       1   /* 网络错误 */
#define DWD_ERR_IO        2   /* 文件 I/O */
#define DWD_ERR_CANCEL    3   /* 用户取消 */
#define DWD_ERR_RANGE     4   /* 服务端不支持 Range */
#define DWD_ERR_PARAM     5   /* 参数错误 */

/* ── 回调 ── */

/* 总进度: downloaded/total 字节, 返回非 0 取消 */
typedef int (*DWD_ProgressCB)(int64_t downloaded, int64_t total);

/* 线程进度: thread 0..n-1 各线程进度 */
typedef void (*DWD_ThreadProgressCB)(int thread_no, int64_t downloaded, int64_t total);

/* 日志 */
typedef void (*DWD_LogCB)(const wchar_t* msg);

/* ── 下载配置 ── */
typedef struct {
    int    threads;              /* 线程数 1~16 */
    int    chunk_kb;             /* 块大小 KB, 默认 64 */
    int    timeout_sec;          /* HTTP 超时秒, 默认 30 */
    int*   cancel;               /* 外部取消标志, 设非 0 取消 */
    DWD_ProgressCB      on_progress;
    DWD_ThreadProgressCB on_thread;
    DWD_LogCB           on_log;
} DWD_Config;

/* ═══════════════════════════════════════════════════════
 *  API
 * ═══════════════════════════════════════════════════════ */

/* 智能下载 (自动选多/单线程) */
DOUYINDOWNLOAD_API int DouyinDownload_Video(
    const wchar_t*     url,
    const wchar_t*     path,
    int64_t            size,
    const DWD_Config*  cfg
);

/* 多线程 Range 分片 */
DOUYINDOWNLOAD_API int DouyinDownload_Multi(
    const wchar_t* url, const wchar_t* path,
    int64_t size, int threads,
    DWD_ProgressCB prog, DWD_ThreadProgressCB tprog,
    int* cancel
);

/* 单线程流式 */
DOUYINDOWNLOAD_API int DouyinDownload_Single(
    const wchar_t* url, const wchar_t* path,
    DWD_ProgressCB prog, int* cancel
);

DOUYINDOWNLOAD_API const wchar_t* DouyinDownload_Version(void);

/* 获取最后错误消息 */
DOUYINDOWNLOAD_API void DouyinDownload_GetLastError(wchar_t* buf, int sz);

#ifdef __cplusplus
}
#endif
#endif
