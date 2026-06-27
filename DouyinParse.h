/*
 * DouyinParse.h - 抖音视频直链解析 DLL 公共接口 v1.1.4
 *
 * 从抖音分享链接中提取最终 CDN 直链，并探测是否支持 Range 请求（多线程下载）。
 *
 * 三种调用方式（按场景选择）：
 *   (1) 同步阻塞    DouyinParse_Video(url, &info)
 *       最简单，调用即等待，适合单任务场景。
 *   (2) 异步回调    DouyinParse_VideoAsync(url, &callbacks)
 *       非阻塞，结果通过回调返回，适合 GUI 主线程。
 *   (3) 同步+进度    DouyinParse_VideoEx(url, &info, progress_cb)
 *       阻塞但有进度反馈，适合需要实时进度的场景。
 *
 * 作者: hyy-aaa
 * 许可证: MIT
 */

#ifndef DOUYIN_PARSE_H
#define DOUYIN_PARSE_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/* ────────── DLL 导出宏 ────────── */
#ifdef DOUYINPARSE_EXPORTS
  #define DOUYINPARSE_API __declspec(dllexport)
#else
  #define DOUYINPARSE_API __declspec(dllimport)
#endif

/* ────────── 字符串缓冲区大小 ────────── */
#define DP_MAX_TITLE    512    /* 视频标题 */
#define DP_MAX_AUTHOR   128    /* 作者昵称 */
#define DP_MAX_URL      4096   /* URL 最大长度（CDN 链接可能很长）*/
#define DP_MAX_ID       64     /* video_id */
#define DP_MAX_ERRMSG   512    /* 错误消息 */

/* ────────── 返回码 ────────── */
#define DP_OK              0   /* 成功 */
#define DP_ERR_INVALID_URL  1  /* 无效或不支持的链接 */
#define DP_ERR_NETWORK      2  /* 网络请求失败 */
#define DP_ERR_PARSE        3  /* 页面解析失败 */
#define DP_ERR_CDN          4  /* 无法获取 CDN 直链 */
#define DP_ERR_INTERNAL     5  /* 内部错误 */
#define DP_ERR_TIMEOUT      6  /* 请求超时 */

/* ────────── 结果结构体 ────────── */
typedef struct {
    wchar_t title[DP_MAX_TITLE];         /* 视频标题 */
    wchar_t author[DP_MAX_AUTHOR];       /* 作者昵称 */
    wchar_t video_id[DP_MAX_ID];         /* 视频数字 ID */
    wchar_t play_url[DP_MAX_URL];        /* 原始无水印播放地址（备用，单线程兜底） */
    wchar_t video_url[DP_MAX_URL];       /* 最终 CDN 直链（优先用于多线程） */
    int     supports_multithread;        /* 1 = 支持 Range / 多线程下载 */
    int64_t file_size;                   /* 文件总字节数，0 表示未知 */
} DouyinVideoInfo;

/* ────────── 回调函数类型 ────────── */

/*
 * 进度回调
 *   step_message : 当前步骤描述（如 "正在解析短链..."）
 *   step_no      : 当前步骤编号 1~5
 *   total_steps  : 总步骤数（固定为 5）
 *   返回值       : 返回 0 表示继续，返回非 0 表示取消操作
 *
 *   注意：回调可能在异步线程上执行，不要在回调中直接操作 UI，
 *         应在回调中向 UI 线程投递消息/信号。
 */
typedef int (*DouyinParseProgressCB)(const wchar_t* step_message, int step_no, int total_steps);

/*
 * 结果回调（异步模式）
 *   code  : 返回码，DP_OK 表示成功
 *   info  : 成功时填充的视频信息；失败时为 NULL
 *   error : 失败时的错误描述（code != 0 时有效）
 */
typedef void (*DouyinParseResultCB)(int code, const DouyinVideoInfo* info, const wchar_t* error);

/* ────────── 异步回调集合 ────────── */
typedef struct {
    DouyinParseProgressCB on_progress;   /* 进度更新（可为 NULL） */
    DouyinParseResultCB   on_result;     /* 最终结果（必填） */
} DouyinParseCallbacks;

/* ═══════════════════════════════════════════════════════════════
 *  导出的 API
 * ═══════════════════════════════════════════════════════════════ */

/*
 * 方式 1：同步阻塞解析
 *   share_url : 抖音分享链接（或视频页面链接）
 *   out_info  : [out] 解析成功时写入视频信息
 *   返回值    : 返回码（DP_OK 成功）
 *
 *   调用线程会阻塞直到解析完成。适合后台工作线程。
 */
DOUYINPARSE_API int DouyinParse_Video(const wchar_t* share_url, DouyinVideoInfo* out_info);

/*
 * 方式 2：同步+进度回调
 *   share_url   : 抖音分享链接
 *   out_info    : [out] 解析成功时写入视频信息
 *   progress_cb : 进度回调（可为 NULL）
 *   返回值      : 返回码（DP_OK 成功）
 *
 *   阻塞但有实时进度反馈。若 progress_cb 返回非 0 则取消操作。
 */
DOUYINPARSE_API int DouyinParse_VideoEx(const wchar_t* share_url, DouyinVideoInfo* out_info, DouyinParseProgressCB progress_cb);

/*
 * 方式 3：异步非阻塞解析
 *   share_url : 抖音分享链接
 *   callbacks  : 回调集合（on_result 必填，on_progress 可选）
 *   返回值    : 0 表示已成功启动异步任务，非 0 表示启动失败
 *
 *   立即返回，解析在后台线程执行，结果通过回调通知。
 *   注意：调用方需确保 callbacks 结构体在异步任务完成前保持有效。
 */
DOUYINPARSE_API int DouyinParse_VideoAsync(const wchar_t* share_url, const DouyinParseCallbacks* callbacks);

/*
 * 获取最后一次错误的详细消息（线程局部存储，仅同步 API 使用）
 */
DOUYINPARSE_API void DouyinParse_GetLastError(wchar_t* buffer, int buffer_size);

/*
 * 获取 DLL 版本字符串
 */
DOUYINPARSE_API const wchar_t* DouyinParse_Version(void);

/*
 * 释放异步任务（取消正在进行的异步解析）
 *   如果当前有运行中的异步任务会尝试取消；完成后资源自动回收。
 */
DOUYINPARSE_API void DouyinParse_CancelAsync(void);

/*
 * 初始化 / 清理（可选调用，首次 API 调用会自动初始化）
 */
DOUYINPARSE_API int  DouyinParse_Init(void);
DOUYINPARSE_API void DouyinParse_Cleanup(void);

#ifdef __cplusplus
}
#endif

#endif /* DOUYIN_PARSE_H */
