/**
 * @file    app_ui.c
 * @brief   480x480 触摸界面：主界面 + 长按密码 + 设置界面
 *
 * 字号规范（480x480 屏，避免字太小）：
 *   zh32 —— 标题、主界面大按钮、版本号、WiFi 标题
 *   zh24 —— 设置页按钮、数字键、弹窗键盘、输入框
 *   zh20 —— 说明文字、状态文字、列表项
 *
 * 页面结构：
 *   主界面     深色圆角卡片 / 左右竖向胶囊 / 2x2 大按钮 / 中间两行小字
 *              长按卡片中心 5 秒 -> 密码框（hjh123）-> 设置界面
 *   设置界面   固件版本 + 检查更新 / 485 从站地址 / WiFi 扫描连接
 *
 * 所有 LVGL 操作都在 LVGL 任务里（定时器或事件回调），
 * WiFi / HTTP 的状态只通过定时器轮询读取，不存在跨任务刷 UI。
 */
#include <stdio.h>
#include <string.h>

#include "lvgl.h"

#include "app_ui.h"
#ifdef LCD216_DESKTOP
#include "desktop.h"
#else
#include "esp_log.h"
#include "bsp_lcd.h"
#endif
#include "modbus_slave.h"
#include "user_config.h"
#include "wifi_mgr.h"

LV_FONT_DECLARE(lv_font_zh32);
LV_FONT_DECLARE(lv_font_zh24);
LV_FONT_DECLARE(lv_font_zh20);
LV_FONT_DECLARE(lv_font_zh_engine);
LV_IMAGE_DECLARE(hjh_splash);

/* ---------------- 配色（与参考图一致） ---------------- */
#define C_BG        0x000000
#define C_CARD      0x15181C
#define C_CARD_BRD  0x252A30
#define C_BTN       0x21262C
#define C_BTN_BRD   0x333A42
#define C_BLUE      0x1E8BFF
#define C_TEXT      0xF2F5F8
#define C_DIM       0x5F666E
#define C_DIM2      0x8A929B     /* 主界面上稍亮的说明文字 */
#define C_GREEN     0x35D07F
#define C_RED       0xEF4444
#define C_CAP       0x1B2026     /* 胶囊底色 */

/* 弹窗类型 */
enum { DLG_SETTINGS_PWD = 0, DLG_WIFI_PASS = 1 };

static lv_obj_t *s_scr_main;
static lv_obj_t *s_scr_set;

/* 主界面 */
static lv_obj_t *s_main_btns[4];
static lv_obj_t *s_percent_bar[2];
static lv_obj_t *s_percent_label[2];
static lv_obj_t *s_press_zone;
static uint32_t  s_press_tick;
static bool      s_pressing;

/* 设置界面 */
static lv_obj_t *s_ver_status;
static lv_obj_t *s_addr_value;
static lv_obj_t *s_addr_status;
static lv_obj_t *s_engine_btn;
static uint8_t   s_pending_addr;
static bool      s_engine_selected;
static lv_obj_t *s_wifi_state;
static lv_obj_t *s_wifi_ip;
static lv_obj_t *s_ap_list;
static lv_obj_t *s_scan_hint;
static uint32_t  s_ap_gen_seen;

/* 弹窗 */
static lv_obj_t *s_overlay;
static lv_obj_t *s_dlg_title;
static lv_obj_t *s_ta;
static int       s_dlg_kind;
static char      s_pending_ssid[33];

static void open_settings_dialog(void);

/* =====================================================================
 * 通用小工具
 * ===================================================================== */

static lv_obj_t *card_create(lv_obj_t *parent, lv_coord_t w, lv_coord_t h)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, 24, 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_color(o, lv_color_hex(C_CARD_BRD), 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *label_create(lv_obj_t *parent, const char *txt, const lv_font_t *font,
                              uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    return l;
}

/* 文本没变就不重设，避免 300ms 定时器把整块区域反复标脏 */
static void label_set_if_changed(lv_obj_t *l, const char *txt)
{
    if (!l || !txt) {
        return;
    }
    const char *cur = lv_label_get_text(l);
    if (cur && strcmp(cur, txt) == 0) {
        return;
    }
    lv_label_set_text(l, txt);
}

static lv_obj_t *button_create(lv_obj_t *parent, lv_coord_t w, lv_coord_t h,
                               const char *txt, const lv_font_t *font, uint32_t bg)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_radius(b, 18, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_border_color(b, lv_color_hex(C_BTN_BRD), 0);
    lv_obj_set_style_shadow_width(b, 0, 0);

    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(C_TEXT), 0);
    lv_obj_center(l);
    return b;
}

static lv_obj_t *capsule_create(lv_obj_t *parent, lv_coord_t x, lv_coord_t y,
                                lv_coord_t w, lv_coord_t h, uint32_t color)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, w, h);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_style_bg_color(c, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, w / 2, 0);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_CLICKABLE);
    return c;
}

/* =====================================================================
 * 主界面
 * ===================================================================== */

static const char *k_main_txt[4] = { "启动左", "启动右", "同步", "停止" };

static void main_btn_event_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    ESP_LOGI("ui", "主界面按钮点击 idx=%d", idx);
    for (int i = 0; i < 4; i++) {
        uint32_t color = i == idx ? (idx == 3 ? 0xFF0000 : C_BLUE) : C_BTN;
        lv_obj_set_style_bg_color(s_main_btns[i], lv_color_hex(color), 0);
    }
}

static void percentage_refresh_cb(lv_timer_t *t)
{
    (void)t;
    int16_t values[2];
    modbus_slave_get_percentages(&values[0], &values[1]);
    for (int i = 0; i < 2; i++) {
        int value = values[i];
        char text[32];
        if (value > 0) {
            snprintf(text, sizeof(text), "前进%d%%", value);
        } else if (value < 0) {
            snprintf(text, sizeof(text), "后退%d%%", value);
        } else {
            snprintf(text, sizeof(text), "0%%");
        }
        label_set_if_changed(s_percent_label[i], text);

        if (value == 0) {
            lv_obj_add_flag(s_percent_bar[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        int magnitude = value > 0 ? value : -value;
        int height = (196 * magnitude + 99) / 100;
        lv_obj_set_size(s_percent_bar[i], 40, height);
        lv_obj_set_pos(s_percent_bar[i], i == 0 ? 12 : 412,
                       value > 0 ? 232 - height : 232);
        lv_obj_remove_flag(s_percent_bar[i], LV_OBJ_FLAG_HIDDEN);
    }
}

/* 长按中心 5 秒 -> 密码框 */
static void press_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_pressing) {
        return;
    }
    if (lv_tick_elaps(s_press_tick) >= APP_LONGPRESS_MS) {
        s_pressing = false;
        if (lv_screen_active() == s_scr_main) {
            open_settings_dialog();
        }
    }
}

static void press_zone_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        s_press_tick = lv_tick_get();
        s_pressing = true;
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_pressing = false;
    }
}

static void create_main_screen(void)
{
    s_scr_main = lv_obj_create(NULL);
    lv_obj_remove_style_all(s_scr_main);
    lv_obj_set_style_bg_color(s_scr_main, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(s_scr_main, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_scr_main, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *card = card_create(s_scr_main, 464, 464);
    lv_obj_set_style_bg_color(card, lv_color_hex(C_BG), 0);
    lv_obj_set_style_border_color(card, lv_color_hex(C_BG), 0);
    lv_obj_set_style_radius(card, 44, 0);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, 0);

    /* 左右两条竖向胶囊（40px 宽）。
     * 横向布局严格对称：12 | 胶囊40 | 12 | 按钮162 | 12 | 按钮162 | 12 | 胶囊40 | 12 = 464 */
    capsule_create(card, 12, 36, 40, 392, C_CAP);
    capsule_create(card, 412, 36, 40, 392, C_CAP);
    s_percent_bar[0] = capsule_create(card, 12, 232, 40, 1, C_BLUE);
    s_percent_bar[1] = capsule_create(card, 412, 232, 40, 1, C_BLUE);
    lv_obj_add_flag(s_percent_bar[0], LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_percent_bar[1], LV_OBJ_FLAG_HIDDEN);

    /* 2x2 大按钮（32px 字号） */
    const lv_coord_t bw = 162, bh = 168;
    const lv_coord_t bx[2] = { 64, 238 };
    const lv_coord_t by[2] = { 44, 268 };
    for (int i = 0; i < 4; i++) {
        uint32_t bg = (i == 1) ? C_BLUE : C_BTN;   /* 默认高亮"启动右"，与参考图一致 */
        lv_obj_t *b = button_create(card, bw, bh, k_main_txt[i], &lv_font_zh32, bg);
        lv_obj_set_style_radius(b, 30, 0);
        lv_obj_set_pos(b, bx[i % 2], by[i / 2]);
        lv_obj_add_event_cb(b, main_btn_event_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        s_main_btns[i] = b;
    }

    /* 中间两行小字（32px）：与按钮左右边缘对齐，在两排按钮缝隙里居中 */
    s_percent_label[0] = label_create(card, "0%", &lv_font_zh32, C_DIM2);
    lv_obj_set_pos(s_percent_label[0], 64, 220);
    s_percent_label[1] = label_create(card, "0%", &lv_font_zh32, C_DIM2);
    lv_obj_set_width(s_percent_label[1], 162);
    lv_obj_set_style_text_align(s_percent_label[1], LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(s_percent_label[1], 238, 220);

    /* 中心长按热区（透明，限制在两排按钮的缝隙内，避免抢按钮点击） */
    s_press_zone = lv_obj_create(card);
    lv_obj_remove_style_all(s_press_zone);
    lv_obj_set_size(s_press_zone, 150, 52);
    lv_obj_align(s_press_zone, LV_ALIGN_CENTER, 0, 8);
    lv_obj_add_flag(s_press_zone, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_press_zone, press_zone_event_cb, LV_EVENT_ALL, NULL);

    lv_screen_load(s_scr_main);
}

/* =====================================================================
 * 密码 / WiFi 密码 弹窗
 * ===================================================================== */

static void dialog_close(void)
{
    if (s_overlay) {
        /* 在事件回调里删自己所在的父对象，用 async 更安全 */
        lv_obj_delete_async(s_overlay);
        s_overlay = NULL;
    }
    s_ta = NULL;
    s_dlg_title = NULL;
}

static void dialog_keyboard_cb(lv_event_t *e)
{
    if (!s_overlay) {
        return;
    }
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_CANCEL) {
        dialog_close();
        return;
    }
    if (code != LV_EVENT_READY) {
        return;
    }

    const char *txt = s_ta ? lv_textarea_get_text(s_ta) : "";

    if (s_dlg_kind == DLG_SETTINGS_PWD) {
        if (strcmp(txt, APP_SETTINGS_PASSWORD) == 0) {
            dialog_close();
            lv_screen_load(s_scr_set);
        } else {
            lv_label_set_text(s_dlg_title, "密码错误");
            lv_obj_set_style_text_color(s_dlg_title, lv_color_hex(C_RED), 0);
            lv_textarea_set_text(s_ta, "");
        }
    } else {
        /* WiFi 密码：交给 wifi_mgr 异步连接，弹窗立即关掉 */
        wifi_mgr_connect_async(s_pending_ssid, txt);
        dialog_close();
    }
}

/* 键盘上的字母/数字键换成 24px，符号键保留默认字体（符号来自 Montserrat） */
static void keyboard_enlarge(lv_obj_t *kb, const lv_font_t *font)
{
    uint32_t n = lv_obj_get_child_count(kb);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *key = lv_obj_get_child(kb, (int32_t)i);
        uint32_t m = lv_obj_get_child_count(key);
        for (uint32_t j = 0; j < m; j++) {
            lv_obj_t *child = lv_obj_get_child(key, (int32_t)j);
            if (!lv_obj_check_type(child, &lv_label_class)) {
                continue;
            }
            const char *t = lv_label_get_text(child);
            if (t && t[0] && (unsigned char)t[0] < 0x80) {
                lv_obj_set_style_text_font(child, font, 0);
            }
        }
    }
}

static void dialog_open(const char *title, int kind, const char *sub_ssid)
{
    if (s_overlay) {
        dialog_close();
    }
    s_dlg_kind = kind;

    s_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_overlay);
    lv_obj_set_size(s_overlay, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_pos(s_overlay, 0, 0);
    lv_obj_set_style_bg_color(s_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_70, 0);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);   /* 挡住下面的点击 */

    lv_obj_t *card = card_create(s_overlay, 420, 220);
    lv_obj_set_style_radius(card, 28, 0);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, -70);

    s_dlg_title = label_create(card, title, &lv_font_zh32, C_TEXT);
    lv_obj_align(s_dlg_title, LV_ALIGN_TOP_MID, 0, 16);

    if (kind == DLG_WIFI_PASS && sub_ssid && sub_ssid[0]) {
        lv_obj_t *sub = label_create(card, sub_ssid, &lv_font_zh20, C_DIM);
        lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, 58);
    }

    s_ta = lv_textarea_create(card);
    lv_obj_set_size(s_ta, 344, 58);
    lv_obj_align(s_ta, LV_ALIGN_TOP_MID, 0, kind == DLG_WIFI_PASS ? 86 : 76);
    lv_textarea_set_one_line(s_ta, true);
    lv_textarea_set_password_mode(s_ta, true);
    lv_textarea_set_password_bullet(s_ta, "*");
    lv_obj_set_style_text_font(s_ta, &lv_font_zh24, 0);
    lv_obj_set_style_text_color(s_ta, lv_color_hex(C_TEXT), 0);
    lv_obj_set_style_border_color(s_ta, lv_color_hex(C_BTN_BRD), 0);
    lv_obj_set_style_radius(s_ta, 14, 0);

    lv_obj_t *kb = lv_keyboard_create(s_overlay);
    lv_obj_set_size(kb, 470, 190);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, -6);
    lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_keyboard_set_textarea(kb, s_ta);
    keyboard_enlarge(kb, &lv_font_zh24);
    lv_obj_add_event_cb(kb, dialog_keyboard_cb, LV_EVENT_ALL, NULL);
}

static void open_settings_dialog(void)
{
    dialog_open("输入密码", DLG_SETTINGS_PWD, NULL);
}

/* =====================================================================
 * 设置界面
 * ===================================================================== */

static void settings_back_cb(lv_event_t *e)
{
    (void)e;
    lv_screen_load(s_scr_main);
}

static void engine_select_cb(lv_event_t *e)
{
    (void)e;
    s_pending_addr = 2;
    s_engine_selected = true;
    lv_obj_set_style_bg_color(s_engine_btn, lv_color_hex(C_BLUE), 0);
    lv_label_set_text_fmt(s_addr_value, "%u", (unsigned)s_pending_addr);
    lv_label_set_text(s_addr_status, "未保存");
    lv_obj_set_style_text_color(s_addr_status, lv_color_hex(C_RED), 0);
}

static void addr_save_cb(lv_event_t *e)
{
    (void)e;
    if (!s_engine_selected) {
        lv_label_set_text(s_addr_status, "未保存");
        lv_obj_set_style_text_color(s_addr_status, lv_color_hex(C_RED), 0);
        return;
    }
    esp_err_t err = modbus_slave_set_address(s_pending_addr);
    if (err == ESP_OK) {
        lv_label_set_text(s_addr_status, "已保存");
        lv_obj_set_style_text_color(s_addr_status, lv_color_hex(C_GREEN), 0);
    } else {
        lv_label_set_text(s_addr_status, "保存失败");
        lv_obj_set_style_text_color(s_addr_status, lv_color_hex(C_RED), 0);
    }
}

static void version_check_cb(lv_event_t *e)
{
    (void)e;
    version_check_start();
}

static void scan_cb(lv_event_t *e)
{
    (void)e;
    lv_label_set_text(s_scan_hint, "正在扫描...");
    wifi_mgr_scan_start();
}

static void wifi_disc_cb(lv_event_t *e)
{
    (void)e;
    wifi_mgr_disconnect();
}

static void ap_row_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    wifi_ap_t ap;
    if (!wifi_mgr_scan_get(idx, &ap)) {
        return;
    }
    if (ap.secure) {
        snprintf(s_pending_ssid, sizeof(s_pending_ssid), "%s", ap.ssid);
        dialog_open("输入密码", DLG_WIFI_PASS, ap.ssid);
    } else {
        wifi_mgr_connect_async(ap.ssid, "");
    }
}

static void rebuild_ap_list(void)
{
    if (!s_ap_list) {
        return;
    }
    lv_obj_clean(s_ap_list);

    int n = wifi_mgr_scan_count();
    if (n == 0) {
        lv_obj_t *l = label_create(s_ap_list, "未发现网络", &lv_font_zh20, C_DIM);
        lv_obj_align(l, LV_ALIGN_TOP_LEFT, 6, 10);
        return;
    }

    for (int i = 0; i < n; i++) {
        wifi_ap_t ap;
        if (!wifi_mgr_scan_get(i, &ap)) {
            continue;
        }
        lv_obj_t *row = lv_obj_create(s_ap_list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, 384, 60);
        lv_obj_set_pos(row, 0, i * 66);
        lv_obj_set_style_bg_color(row, lv_color_hex(C_BTN), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(row, 14, 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(row, ap_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *name = label_create(row, ap.ssid, &lv_font_zh20, C_TEXT);
        lv_obj_set_width(name, 230);
        lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 16, 0);

        lv_obj_t *tag = label_create(row, ap.secure ? "加密" : "开放",
                                     &lv_font_zh20, ap.secure ? C_DIM : C_GREEN);
        lv_obj_align(tag, LV_ALIGN_RIGHT_MID, -16, 0);
    }
}

static void create_settings_screen(void)
{
    s_scr_set = lv_obj_create(NULL);
    lv_obj_remove_style_all(s_scr_set);
    lv_obj_set_style_bg_color(s_scr_set, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(s_scr_set, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_scr_set, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_scr_set, LV_DIR_VER);
    lv_obj_set_style_pad_bottom(s_scr_set, 30, 0);

    /* 顶部：返回 + 标题 */
    lv_obj_t *back = button_create(s_scr_set, 112, 52, "返回", &lv_font_zh24, C_BTN);
    lv_obj_set_pos(back, 16, 14);
    lv_obj_add_event_cb(back, settings_back_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *title = label_create(s_scr_set, "设置", &lv_font_zh32, C_TEXT);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 22);

    /* ---------- 卡片 1：固件版本 ---------- */
    lv_obj_t *c1 = card_create(s_scr_set, 448, 172);
    lv_obj_set_pos(c1, 16, 86);

    lv_obj_t *t1 = label_create(c1, "固件版本", &lv_font_zh20, C_DIM);
    lv_obj_set_pos(t1, 28, 22);

    lv_obj_t *ver = label_create(c1, APP_FW_VERSION, &lv_font_zh32, C_TEXT);
    lv_obj_set_pos(ver, 28, 50);

    lv_obj_t *chk = button_create(c1, 148, 54, "检查更新", &lv_font_zh24, C_BTN);
    lv_obj_set_pos(chk, 274, 22);
    lv_obj_add_event_cb(chk, version_check_cb, LV_EVENT_CLICKED, NULL);

    s_ver_status = label_create(c1, "未检查", &lv_font_zh20, C_DIM);
    lv_obj_set_width(s_ver_status, 392);
    lv_label_set_long_mode(s_ver_status, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_pos(s_ver_status, 28, 116);

    /* ---------- 卡片 2：485 从站地址 ---------- */
    lv_obj_t *c2 = card_create(s_scr_set, 448, 232);
    lv_obj_set_pos(c2, 16, 274);

    lv_obj_t *t2 = label_create(c2, "485 从站地址", &lv_font_zh20, C_DIM);
    lv_obj_set_pos(t2, 28, 20);

    s_pending_addr = modbus_slave_get_address();
    s_engine_selected = s_pending_addr == 2;

    s_addr_value = label_create(c2, "", &lv_font_zh32, C_BLUE);
    lv_label_set_text_fmt(s_addr_value, "%u", (unsigned)s_pending_addr);
    lv_obj_align(s_addr_value, LV_ALIGN_TOP_RIGHT, -30, 12);

    s_engine_btn = button_create(c2, 128, 52, "车钟", &lv_font_zh_engine,
                                 s_engine_selected ? C_BLUE : C_BTN);
    lv_obj_set_pos(s_engine_btn, 28, 62);
    lv_obj_add_event_cb(s_engine_btn, engine_select_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *save = button_create(c2, 128, 52, "保存", &lv_font_zh24, C_BTN);
    lv_obj_set_pos(save, 292, 128);
    lv_obj_add_event_cb(save, addr_save_cb, LV_EVENT_CLICKED, NULL);

    s_addr_status = label_create(c2, "", &lv_font_zh20, C_GREEN);
    lv_obj_set_pos(s_addr_status, 28, 142);

    /* ---------- 卡片 3：WiFi ---------- */
    lv_obj_t *c3 = card_create(s_scr_set, 448, 410);
    lv_obj_set_pos(c3, 16, 522);

    lv_obj_t *t3 = label_create(c3, "WiFi", &lv_font_zh32, C_TEXT);
    lv_obj_set_pos(t3, 28, 16);

    s_wifi_state = label_create(c3, "未连接", &lv_font_zh20, C_DIM);
    lv_obj_align(s_wifi_state, LV_ALIGN_TOP_RIGHT, -28, 28);

    s_wifi_ip = label_create(c3, "", &lv_font_zh20, C_DIM);
    lv_obj_align(s_wifi_ip, LV_ALIGN_TOP_RIGHT, -28, 56);

    lv_obj_t *scan = button_create(c3, 152, 54, "扫描网络", &lv_font_zh24, C_BTN);
    lv_obj_set_pos(scan, 28, 74);
    lv_obj_add_event_cb(scan, scan_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *disc = button_create(c3, 112, 54, "断开", &lv_font_zh24, C_BTN);
    lv_obj_set_pos(disc, 192, 74);
    lv_obj_add_event_cb(disc, wifi_disc_cb, LV_EVENT_CLICKED, NULL);

    s_scan_hint = label_create(c3, "", &lv_font_zh20, C_DIM);
    lv_obj_set_pos(s_scan_hint, 316, 90);

    s_ap_list = lv_obj_create(c3);
    lv_obj_remove_style_all(s_ap_list);
    lv_obj_set_size(s_ap_list, 392, 246);
    lv_obj_set_pos(s_ap_list, 28, 142);
    lv_obj_add_flag(s_ap_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_ap_list, LV_DIR_VER);
    lv_obj_set_style_bg_color(s_ap_list, lv_color_hex(0x0F1216), 0);
    lv_obj_set_style_bg_opa(s_ap_list, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_ap_list, 16, 0);
    lv_obj_set_style_pad_all(s_ap_list, 8, 0);

    s_ap_gen_seen = wifi_mgr_scan_generation();
}

/* =====================================================================
 * 定时刷新
 * ===================================================================== */

static void settings_refresh_cb(lv_timer_t *t)
{
    (void)t;
    if (lv_screen_active() != s_scr_set) {
        return;
    }

    /* 版本检查结果 */
    ver_state_t st = version_check_state();
    if (st != VER_IDLE) {
        label_set_if_changed(s_ver_status, version_check_msg());
    }
    uint32_t col = C_DIM;
    if (st == VER_LATEST) {
        col = C_GREEN;
    } else if (st == VER_NEW) {
        col = C_BLUE;
    } else if (st == VER_FAILED) {
        col = C_RED;
    }
    lv_obj_set_style_text_color(s_ver_status, lv_color_hex(col), 0);

    /* WiFi 状态 */
    label_set_if_changed(s_wifi_state, wifi_mgr_status_text());
    if (wifi_mgr_is_connected()) {
        lv_obj_set_style_text_color(s_wifi_state, lv_color_hex(C_GREEN), 0);
    } else if (wifi_mgr_is_connecting()) {
        lv_obj_set_style_text_color(s_wifi_state, lv_color_hex(C_BLUE), 0);
    } else {
        lv_obj_set_style_text_color(s_wifi_state, lv_color_hex(C_DIM), 0);
    }

    if (wifi_mgr_is_connected() && wifi_mgr_ssid()[0]) {
        static char ip_line[64];
        snprintf(ip_line, sizeof(ip_line), "%s  %s", wifi_mgr_ssid(), wifi_mgr_ip());
        label_set_if_changed(s_wifi_ip, ip_line);
    } else {
        label_set_if_changed(s_wifi_ip, "");
    }

    /* 扫描结果 */
    if (wifi_mgr_scan_busy()) {
        label_set_if_changed(s_scan_hint, "正在扫描...");
    } else if (s_ap_gen_seen != wifi_mgr_scan_generation()) {
        s_ap_gen_seen = wifi_mgr_scan_generation();
        label_set_if_changed(s_scan_hint, "");
        rebuild_ap_list();
    }
}

/* =====================================================================
 * 初始化
 * ===================================================================== */

static void splash_done_cb(lv_timer_t *timer)
{
    lv_obj_t *splash = lv_timer_get_user_data(timer);
    lv_screen_load(s_scr_main);
    lv_obj_delete_async(splash);
}

void app_ui_init(void)
{
    create_main_screen();
    create_settings_screen();

    lv_timer_create(press_timer_cb, 100, NULL);
    lv_timer_create(settings_refresh_cb, 300, NULL);
    percentage_refresh_cb(NULL);
    if (!lv_timer_create(percentage_refresh_cb, 200, NULL)) {
        ESP_LOGE("ui", "Failed to start percentage refresh timer");
    }

    lv_obj_t *splash = lv_obj_create(NULL);
    lv_obj_remove_style_all(splash);
    lv_obj_set_style_bg_color(splash, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(splash, LV_OPA_COVER, 0);
    lv_obj_t *image = lv_image_create(splash);
    lv_image_set_src(image, &hjh_splash);
    lv_obj_center(image);
    lv_screen_load(splash);
    lv_timer_t *timer = lv_timer_create(splash_done_cb, 3000, splash);
    if (timer) {
        lv_timer_set_repeat_count(timer, 1);
    } else {
        ESP_LOGE("ui", "Failed to start splash timer");
        lv_screen_load(s_scr_main);
        lv_obj_delete_async(splash);
    }
}
