/*
 * DouyinUpdate.h - 自动更新检查 DLL v1.1.4
 *
 * 从 https://dl.hyxse.cn/douyin/download/version.json 获取最新版本信息，
 * 与本地版本对比，提供更新状态、下载更新等功能。
 *
 * 典型调用:
 *   DouyinUpdate_Check(local_ver, &status)
 *       ↓  status.need_update == 1
 *   DouyinUpdate_Download(status.download_url, save_path, prog, cancel)
 *
 * 作者: hyy-aaa  |  许可证: MIT
 */

#ifndef DOUYIN_UPDATE_H
#define DOUYIN_UPDATE_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/* ── DLL 导出 ── */
#ifdef DOUYINUPDATE_EXPORTS
  #define DOUYINUPDATE_API __declspec(dllexport)
#else
  #define DOUYINUPDATE_API __declspec(dllimport)
#endif

/* ── 常量 ── */
#define DUD_MAX_URL      1024
#define DUD_MAX_PATH     512
#define DUD_MAX_NOTES    2048
#define DUD_MAX_VERSION  32

/* ── 返回码 ── */
#define DUD_OK              0
#define DUD_ERR_NET         1
#define DUD_ERR_PARSE       2
#define DUD_ERR_REMOTE      3

/* ── 更新状态 ── */
#define DUD_STATUS_UP_TO_DATE   0   /* 已是最新版 */
#define DUD_STATUS_UPDATE_AVAIL 1   /* 有新版本 */
#define DUD_STATUS_REMOTE_ERR   2   /* 无法连接远程 */
#define DUD_STATUS_PARSE_ERR    3   /* 远程数据格式错误 */

typedef struct {
    int     status;                         /* 状态码 */
    wchar_t remote_ver[DUD_MAX_VERSION];    /* 远程最新版本号 */
    wchar_t download_url[DUD_MAX_URL];      /* 下载地址 */
    wchar_t release_notes[DUD_MAX_NOTES];   /* 更新日志 */
    int64_t exe_size;                       /* 文件大小 (bytes), 0=未知 */
    wchar_t message[DUD_MAX_NOTES];         /* 可读状态描述 */
} DUD_UpdateInfo;

/* ── 进度回调 ── */
typedef int (*DUD_ProgressCB)(int64_t downloaded, int64_t total);

/* ═══════════════════════════════════════════════════════
 *  API
 * ═══════════════════════════════════════════════════════ */

/*
 * 检查更新
 *   local_ver : 本地版本字符串, 如 "1.1.3"
 *   info      : [out] 更新信息
 *   remote_url: 可选, version.json 地址, NULL 用默认
 *   timeout_sec: HTTP 超时, 0 用默认 15 秒
 * 返回: DUD_OK
 */
DOUYINUPDATE_API int DouyinUpdate_Check(
    const wchar_t*  local_ver,
    DUD_UpdateInfo* info,
    const wchar_t*  remote_url,    /* NULL = 默认 URL */
    int             timeout_sec    /* 0 = 默认 */
);

/*
 * 下载更新文件
 *   url   : 下载地址 (来自 info->download_url)
 *   path  : 保存路径
 *   prog  : 进度回调
 *   cancel: 取消标志
 * 返回: DUD_OK
 */
DOUYINUPDATE_API int DouyinUpdate_Download(
    const wchar_t* url,
    const wchar_t* path,
    DUD_ProgressCB prog,
    int*           cancel
);

DOUYINUPDATE_API const wchar_t* DouyinUpdate_Version(void);

#ifdef __cplusplus
}
#endif
#endif
