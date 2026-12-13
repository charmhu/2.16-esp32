/**
 * @file    wifi_mgr.c
 * @brief   WiFi STA 连接管理 + 从 www.thehjh.cn 检查固件版本
 *
 * 设计原则：
 *   - 所有对外接口都可在 LVGL 任务里调用，不会长时间阻塞；
 *   - 连接、扫描、HTTP 全部放到独立任务里；
 *   - 不碰任何 LVGL 对象，界面靠定时器轮询状态 -> 天然避免跨任务刷 UI。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include "user_config.h"
#include "wifi_mgr.h"

static const char *TAG = "wifi";

#define NVS_NS_APP      "appcfg"
#define NVS_KEY_SSID    "ssid"
#define NVS_KEY_PASS    "pass"

/* 连接状态：0 未连接 / 1 连接中 / 2 已连接 / 3 连接失败 */
enum { WST_IDLE = 0, WST_CONNECTING, WST_CONNECTED, WST_FAILED };

static volatile int      s_state = WST_IDLE;
static volatile bool     s_want_connect;
static volatile bool     s_scan_busy;
static volatile uint32_t s_scan_gen;

static char s_ssid[33];
static char s_ip[16];

static SemaphoreHandle_t s_lock;
static esp_timer_handle_t s_timeout_timer;
static esp_netif_t *s_netif;

static wifi_ap_t s_aps[APP_WIFI_MAX_AP];
static int       s_ap_count;

/* ---------------- 版本检查状态 ---------------- */
static volatile ver_state_t s_ver_state = VER_IDLE;
static char s_ver_msg[64] = "";
static char s_ver_latest[24] = "";

/* =====================================================================
 * 小工具
 * ===================================================================== */

static void lock(void)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void unlock(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

static void creds_load(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    ssid[0] = '\0';
    pass[0] = '\0';

    nvs_handle_t h;
    if (nvs_open(NVS_NS_APP, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = ssid_len;
    nvs_get_str(h, NVS_KEY_SSID, ssid, &len);
    len = pass_len;
    nvs_get_str(h, NVS_KEY_PASS, pass, &len);
    nvs_close(h);
}

static void creds_save(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_APP, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "打开 appcfg 失败");
        return;
    }
    nvs_set_str(h, NVS_KEY_SSID, ssid);
    nvs_set_str(h, NVS_KEY_PASS, pass ? pass : "");
    nvs_commit(h);
    nvs_close(h);
}

static void creds_erase(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_APP, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_erase_key(h, NVS_KEY_SSID);
    nvs_erase_key(h, NVS_KEY_PASS);
    nvs_commit(h);
    nvs_close(h);
}

/* =====================================================================
 * 事件处理
 * ===================================================================== */

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "WiFi 断开");
        s_state = s_want_connect ? WST_FAILED : WST_IDLE;
        if (s_timeout_timer) {
            esp_timer_stop(s_timeout_timer);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        lock();
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        unlock();
        s_state = WST_CONNECTED;
        s_want_connect = false;
        if (s_timeout_timer) {
            esp_timer_stop(s_timeout_timer);
        }
        ESP_LOGI(TAG, "已连接，IP=%s", s_ip);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        s_state = WST_CONNECTING;   /* 等 DHCP 拿到 IP 才算成功 */
    }
}

static void on_connect_timeout(void *arg)
{
    (void)arg;
    if (s_state == WST_CONNECTING) {
        ESP_LOGW(TAG, "连接超时");
        s_state = WST_FAILED;
        s_want_connect = false;
        esp_wifi_disconnect();
    }
}

/* =====================================================================
 * 连接
 * ===================================================================== */

typedef struct {
    char ssid[33];
    char pass[65];
} conn_req_t;

static void connect_task(void *arg)
{
    conn_req_t *req = (conn_req_t *)arg;
    char ssid[33];
    char pass[65];
    strlcpy(ssid, req->ssid, sizeof(ssid));
    strlcpy(pass, req->pass, sizeof(pass));
    free(req);

    if (ssid[0] == '\0') {
        vTaskDelete(NULL);
        return;
    }

    creds_save(ssid, pass);

    wifi_config_t cfg = { 0 };
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password));
    cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;

    s_want_connect = true;
    s_state = WST_CONNECTING;
    lock();
    strlcpy(s_ssid, ssid, sizeof(s_ssid));
    s_ip[0] = '\0';
    unlock();

    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_connect: %s", esp_err_to_name(err));
        s_state = WST_FAILED;
        s_want_connect = false;
    } else if (s_timeout_timer) {
        esp_timer_stop(s_timeout_timer);
        esp_timer_start_once(s_timeout_timer, (uint64_t)APP_WIFI_CONNECT_MS * 1000);
        ESP_LOGI(TAG, "正在连接 %s", ssid);
    }

    vTaskDelete(NULL);
}

void wifi_mgr_connect_async(const char *ssid, const char *pass)
{
    if (!ssid || ssid[0] == '\0') {
        return;
    }

    conn_req_t *req = calloc(1, sizeof(conn_req_t));
    if (!req) {
        return;
    }
    strlcpy(req->ssid, ssid, sizeof(req->ssid));
    strlcpy(req->pass, pass ? pass : "", sizeof(req->pass));

    if (xTaskCreate(connect_task, "wifi_conn", 4096, req, 5, NULL) != pdPASS) {
        free(req);
        ESP_LOGE(TAG, "创建连接任务失败");
    }
}

void wifi_mgr_disconnect(void)
{
    s_want_connect = false;
    if (s_timeout_timer) {
        esp_timer_stop(s_timeout_timer);
    }
    esp_wifi_disconnect();
    s_state = WST_IDLE;
    lock();
    s_ip[0] = '\0';
    unlock();
}

void wifi_mgr_forget(void)
{
    wifi_mgr_disconnect();
    creds_erase();
    lock();
    s_ssid[0] = '\0';
    unlock();
}

/* =====================================================================
 * 扫描
 * ===================================================================== */

static void scan_task(void *arg)
{
    (void)arg;

    wifi_scan_config_t sc = { 0 };
    sc.show_hidden = false;
    esp_err_t err = esp_wifi_scan_start(&sc, true);   /* 阻塞直到扫描完成 */

    if (err == ESP_OK) {
        uint16_t num = APP_WIFI_MAX_AP;
        wifi_ap_record_t *recs = calloc(num, sizeof(wifi_ap_record_t));
        if (recs) {
            if (esp_wifi_scan_get_ap_records(&num, recs) == ESP_OK) {
                /* 按信号强度从强到弱排序（简单选择排序，量很小） */
                for (int i = 0; i < num; i++) {
                    int best = i;
                    for (int j = i + 1; j < num; j++) {
                        if (recs[j].rssi > recs[best].rssi) {
                            best = j;
                        }
                    }
                    if (best != i) {
                        wifi_ap_record_t t = recs[i];
                        recs[i] = recs[best];
                        recs[best] = t;
                    }
                }

                lock();
                s_ap_count = 0;
                for (int i = 0; i < num && s_ap_count < APP_WIFI_MAX_AP; i++) {
                    if (recs[i].ssid[0] == '\0') {
                        continue;
                    }
                    strlcpy(s_aps[s_ap_count].ssid, (const char *)recs[i].ssid,
                            sizeof(s_aps[0].ssid));
                    s_aps[s_ap_count].rssi = recs[i].rssi;
                    s_aps[s_ap_count].secure = (recs[i].authmode != WIFI_AUTH_OPEN);
                    s_ap_count++;
                }
                unlock();
            }
            free(recs);
        }
    } else {
        ESP_LOGW(TAG, "扫描失败: %s", esp_err_to_name(err));
    }

    s_scan_busy = false;
    s_scan_gen++;
    vTaskDelete(NULL);
}

void wifi_mgr_scan_start(void)
{
    if (s_scan_busy) {
        return;
    }
    s_scan_busy = true;
    if (xTaskCreate(scan_task, "wifi_scan", 4096, NULL, 4, NULL) != pdPASS) {
        s_scan_busy = false;
        ESP_LOGE(TAG, "创建扫描任务失败");
    }
}

bool wifi_mgr_scan_busy(void)
{
    return s_scan_busy;
}

uint32_t wifi_mgr_scan_generation(void)
{
    return s_scan_gen;
}

int wifi_mgr_scan_count(void)
{
    lock();
    int n = s_ap_count;
    unlock();
    return n;
}

bool wifi_mgr_scan_get(int idx, wifi_ap_t *out)
{
    bool ok = false;
    lock();
    if (idx >= 0 && idx < s_ap_count && out) {
        *out = s_aps[idx];
        ok = true;
    }
    unlock();
    return ok;
}

/* =====================================================================
 * 状态查询
 * ===================================================================== */

bool wifi_mgr_is_connected(void)
{
    return s_state == WST_CONNECTED;
}

bool wifi_mgr_is_connecting(void)
{
    return s_state == WST_CONNECTING;
}

const char *wifi_mgr_status_text(void)
{
    switch (s_state) {
    case WST_CONNECTED:  return "已连接";
    case WST_CONNECTING: return "连接中";
    case WST_FAILED:     return "连接失败";
    default:             return "未连接";
    }
}

const char *wifi_mgr_ssid(void)
{
    return s_ssid;
}

const char *wifi_mgr_ip(void)
{
    return s_ip;
}

/* =====================================================================
 * 版本检查
 * ===================================================================== */

/* 把 "V1.0.3" 这类字符串拆成 3 个整数，忽略 V 前缀和多余字符 */
static void ver_parse(const char *s, int out[3])
{
    out[0] = out[1] = out[2] = 0;
    int part = 0;
    const char *p = s;
    while (*p && part < 3) {
        if (*p >= '0' && *p <= '9') {
            out[part] = out[part] * 10 + (*p - '0');
        } else if (*p == '.') {
            part++;
        }
        p++;
    }
}

/* 从响应体里取版本号：优先 JSON 的 "version" 字段，否则把整段当纯文本 */
static bool ver_extract(const char *body, char *out, size_t out_len)
{
    const char *p = strstr(body, "\"version\"");
    if (p) {
        p = strchr(p, ':');
        if (p) {
            p++;
            while (*p == ' ' || *p == '\t' || *p == '"') {
                p++;
            }
            size_t i = 0;
            while (*p && *p != '"' && *p != ',' && *p != '}' && *p != '\r' && *p != '\n'
                   && i + 1 < out_len) {
                out[i++] = *p++;
            }
            out[i] = '\0';
        }
    }

    if (out[0] == '\0') {
        /* 纯文本兜底 */
        const char *b = body;
        while (*b == ' ' || *b == '\t' || *b == '\r' || *b == '\n') {
            b++;
        }
        size_t i = 0;
        while (*b && *b != '\r' && *b != '\n' && *b != ' ' && i + 1 < out_len) {
            out[i++] = *b++;
        }
        out[i] = '\0';
    }
    return out[0] != '\0';
}

static void version_task(void *arg)
{
    (void)arg;

    if (!wifi_mgr_is_connected()) {
        snprintf(s_ver_msg, sizeof(s_ver_msg), "未连接网络");
        s_ver_state = VER_FAILED;
        vTaskDelete(NULL);
        return;
    }

    char body[512] = { 0 };

    esp_http_client_config_t cfg = {
        .url = APP_VERSION_URL,
        .timeout_ms = APP_VERSION_TIMEOUT_MS,
        .buffer_size = 1024,
        .buffer_size_tx = 256,
        .crt_bundle_attach = esp_crt_bundle_attach,   /* http/https 都兼容 */
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        snprintf(s_ver_msg, sizeof(s_ver_msg), "检查失败");
        s_ver_state = VER_FAILED;
        vTaskDelete(NULL);
        return;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    int len = 0;
    int status = 0;
    if (err == ESP_OK) {
        esp_http_client_fetch_headers(client);
        status = esp_http_client_get_status_code(client);
        while (len < (int)sizeof(body) - 1) {
            int r = esp_http_client_read(client, body + len,
                                         (int)(sizeof(body) - 1 - (size_t)len));
            if (r <= 0) {
                break;
            }
            len += r;
        }
        esp_http_client_close(client);
    } else {
        ESP_LOGW(TAG, "HTTP open 失败: %s", esp_err_to_name(err));
    }
    esp_http_client_cleanup(client);
    body[len] = '\0';

    char latest[24] = { 0 };
    if (err != ESP_OK || status != 200 || !ver_extract(body, latest, sizeof(latest))) {
        ESP_LOGW(TAG, "版本检查失败: err=%s status=%d body=%.80s",
                 esp_err_to_name(err), status, body);
        snprintf(s_ver_msg, sizeof(s_ver_msg), "检查失败");
        s_ver_state = VER_FAILED;
        vTaskDelete(NULL);
        return;
    }

    snprintf(s_ver_latest, sizeof(s_ver_latest), "%s", latest);

    int cur[3], newv[3];
    ver_parse(APP_FW_VERSION, cur);
    ver_parse(latest, newv);

    bool newer = (newv[0] > cur[0]) ||
                 (newv[0] == cur[0] && newv[1] > cur[1]) ||
                 (newv[0] == cur[0] && newv[1] == cur[1] && newv[2] > cur[2]);

    if (newer) {
        snprintf(s_ver_msg, sizeof(s_ver_msg), "发现新版本 %s", latest);
        s_ver_state = VER_NEW;
    } else {
        snprintf(s_ver_msg, sizeof(s_ver_msg), "已是最新版本 %s", latest);
        s_ver_state = VER_LATEST;
    }
    ESP_LOGI(TAG, "当前 %s，服务器 %s", APP_FW_VERSION, latest);

    vTaskDelete(NULL);
}

void version_check_start(void)
{
    if (s_ver_state == VER_RUNNING) {
        return;
    }
    s_ver_state = VER_RUNNING;
    snprintf(s_ver_msg, sizeof(s_ver_msg), "正在检查...");
    if (xTaskCreate(version_task, "ver_chk", 6144, NULL, 4, NULL) != pdPASS) {
        snprintf(s_ver_msg, sizeof(s_ver_msg), "检查失败");
        s_ver_state = VER_FAILED;
    }
}

ver_state_t version_check_state(void)
{
    return s_ver_state;
}

const char *version_check_msg(void)
{
    return s_ver_msg;
}

const char *version_check_latest(void)
{
    return s_ver_latest;
}

/* =====================================================================
 * 初始化
 * ===================================================================== */

esp_err_t wifi_mgr_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t nerr = esp_netif_init();
    if (nerr != ESP_OK && nerr != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init: %s", esp_err_to_name(nerr));
        return nerr;
    }
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "事件循环创建失败: %s", esp_err_to_name(err));
        return err;
    }

    if (!s_netif) {
        s_netif = esp_netif_create_default_wifi_sta();
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init: %s", esp_err_to_name(err));
        return err;
    }

    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, NULL);

    esp_wifi_set_storage(WIFI_STORAGE_RAM);   /* 凭据由本模块自己存 NVS，避免双份 */
    esp_wifi_set_mode(WIFI_MODE_STA);
    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start: %s", esp_err_to_name(err));
        return err;
    }

    const esp_timer_create_args_t targs = {
        .callback = on_connect_timeout,
        .name = "wifi_tmo",
    };
    esp_timer_create(&targs, &s_timeout_timer);

    /* 用 NVS 里的凭据自动重连 */
    char ssid[33];
    char pass[65];
    creds_load(ssid, sizeof(ssid), pass, sizeof(pass));
    if (ssid[0] != '\0') {
        ESP_LOGI(TAG, "自动连接已保存的热点: %s", ssid);
        wifi_mgr_connect_async(ssid, pass);
    } else {
        ESP_LOGI(TAG, "没有保存的 WiFi 凭据");
    }

    return ESP_OK;
}
