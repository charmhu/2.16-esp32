#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* =====================================================================
 * WiFi（STA）+ 版本检查
 * ---------------------------------------------------------------------
 * 本模块只维护状态，不碰任何 UI 对象；界面用定时器轮询这里的状态文本。
 * 所有对外函数都可以从 LVGL 任务里调用，耗时的连接/扫描/HTTP 都在
 * 独立任务里做。
 * ===================================================================== */

typedef struct {
    char    ssid[33];
    int8_t  rssi;
    bool    secure;
} wifi_ap_t;

/* 初始化 STA、注册事件、读取 NVS 里保存的凭据并尝试自动重连。 */
esp_err_t wifi_mgr_init(void);

bool        wifi_mgr_is_connected(void);
bool        wifi_mgr_is_connecting(void);
const char *wifi_mgr_status_text(void);   /* "未连接" / "连接中" / "已连接" */
const char *wifi_mgr_ssid(void);          /* 已连接时的 SSID，否则空串 */
const char *wifi_mgr_ip(void);            /* 已连接时的 IP，否则空串 */

/* 保存凭据到 NVS 并异步连接。ssid 为空表示只断开不保存。 */
void wifi_mgr_connect_async(const char *ssid, const char *pass);
void wifi_mgr_disconnect(void);
/* 断开并删除 NVS 里的凭据。 */
void wifi_mgr_forget(void);

/* 扫描热点：异步，结果通过 scan_generation() 变化通知界面重建列表。 */
void     wifi_mgr_scan_start(void);
bool     wifi_mgr_scan_busy(void);
uint32_t wifi_mgr_scan_generation(void);
int      wifi_mgr_scan_count(void);
bool     wifi_mgr_scan_get(int idx, wifi_ap_t *out);

/* 版本检查（OTA 后续再做，这里只查最新版本号） */
typedef enum {
    VER_IDLE = 0,
    VER_RUNNING,
    VER_LATEST,     /* 已是最新 */
    VER_NEW,        /* 服务器上有更新 */
    VER_FAILED,
} ver_state_t;

void        version_check_start(void);
ver_state_t version_check_state(void);
const char *version_check_msg(void);      /* 直接可显示的整句 */
const char *version_check_latest(void);   /* 服务器上的版本号（可能为空） */
