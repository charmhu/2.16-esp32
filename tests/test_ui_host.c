#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define LCD216_DESKTOP 1
#include "../main/app_ui.c"

static int16_t test_left;
static int16_t test_right;
static uint8_t test_address = 1;
static uint32_t test_tick;
static bool test_save_fails;

uint8_t modbus_slave_get_address(void) { return test_address; }
esp_err_t modbus_slave_set_address(uint8_t addr)
{
    if (test_save_fails) return ESP_ERR_INVALID_ARG;
    test_address = addr;
    return ESP_OK;
}
void modbus_slave_get_percentages(int16_t *left, int16_t *right)
{
    *left = test_left;
    *right = test_right;
}

void version_check_start(void) {}
ver_state_t version_check_state(void) { return VER_IDLE; }
const char *version_check_msg(void) { return ""; }
bool wifi_mgr_is_connected(void) { return false; }
bool wifi_mgr_is_connecting(void) { return false; }
const char *wifi_mgr_status_text(void) { return ""; }
const char *wifi_mgr_ssid(void) { return ""; }
const char *wifi_mgr_ip(void) { return ""; }
void wifi_mgr_scan_start(void) {}
uint32_t wifi_mgr_scan_generation(void) { return 0; }
bool wifi_mgr_scan_busy(void) { return false; }
int wifi_mgr_scan_count(void) { return 0; }
bool wifi_mgr_scan_get(int idx, wifi_ap_t *out) { (void)idx; (void)out; return false; }
void wifi_mgr_disconnect(void) {}
void wifi_mgr_connect_async(const char *ssid, const char *pass) { (void)ssid; (void)pass; }

static uint32_t ticks(void) { return test_tick; }
static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *pixels)
{
    (void)area;
    (void)pixels;
    lv_display_flush_ready(display);
}

int main(void)
{
    static uint16_t buffer[480 * 20];
    lv_init();
    lv_tick_set_cb(ticks);
    lv_display_t *display = lv_display_create(480, 480);
    assert(display);
    lv_display_set_buffers(display, buffer, NULL, sizeof(buffer), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);
    app_ui_init();

    assert(lv_screen_active() != s_scr_main);
    test_tick = 2999;
    lv_timer_handler();
    assert(lv_screen_active() != s_scr_main);
    test_tick = 3000;
    lv_timer_handler();
    assert(lv_screen_active() == s_scr_main);
    assert(lv_obj_has_flag(s_percent_bar[0], LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(s_percent_bar[1], LV_OBJ_FLAG_HIDDEN));

    test_left = 80;
    test_right = -50;
    percentage_refresh_cb(NULL);
    assert(strcmp(lv_label_get_text(s_percent_label[0]), "前进80%") == 0);
    assert(strcmp(lv_label_get_text(s_percent_label[1]), "后退-50%") == 0);
    assert(lv_obj_get_style_height(s_percent_bar[0], LV_PART_MAIN) == 157);
    assert(lv_obj_get_style_y(s_percent_bar[0], LV_PART_MAIN) == 75);
    assert(lv_obj_get_style_height(s_percent_bar[1], LV_PART_MAIN) == 98);
    assert(lv_obj_get_style_y(s_percent_bar[1], LV_PART_MAIN) == 232);

    test_left = -100;
    test_right = 100;
    percentage_refresh_cb(NULL);
    assert(lv_obj_get_style_height(s_percent_bar[0], LV_PART_MAIN) == 196);
    assert(lv_obj_get_style_y(s_percent_bar[0], LV_PART_MAIN) == 232);
    assert(lv_obj_get_style_height(s_percent_bar[1], LV_PART_MAIN) == 196);
    assert(lv_obj_get_style_y(s_percent_bar[1], LV_PART_MAIN) == 36);
    lv_obj_update_layout(s_scr_main);
    assert(lv_obj_get_width(s_percent_label[0]) <= 162);
    test_left = 1;
    percentage_refresh_cb(NULL);
    assert(lv_obj_get_style_height(s_percent_bar[0], LV_PART_MAIN) == 2);
    test_left = test_right = 0;
    percentage_refresh_cb(NULL);
    assert(lv_obj_has_flag(s_percent_bar[0], LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(s_percent_bar[1], LV_OBJ_FLAG_HIDDEN));

    lv_obj_send_event(s_main_btns[3], LV_EVENT_CLICKED, NULL);
    assert(lv_color_to_u32(lv_obj_get_style_bg_color(s_main_btns[3], LV_PART_MAIN)) == 0xFFFF0000);
    lv_obj_send_event(s_main_btns[0], LV_EVENT_CLICKED, NULL);
    assert((lv_color_to_u32(lv_obj_get_style_bg_color(s_main_btns[3], LV_PART_MAIN)) & 0xFFFFFF) == C_BTN);
    lv_obj_send_event(s_engine_btn, LV_EVENT_CLICKED, NULL);
    assert(s_pending_addr == 2 && test_address == 1);
    assert(strcmp(lv_label_get_text(s_addr_status), "未保存") == 0);
    test_save_fails = true;
    addr_save_cb(NULL);
    assert(test_address == 1 && strcmp(lv_label_get_text(s_addr_status), "保存失败") == 0);
    test_save_fails = false;
    addr_save_cb(NULL);
    assert(test_address == 2);

    lv_font_glyph_dsc_t glyph;
    assert(lv_font_get_glyph_dsc(&lv_font_zh_engine, &glyph, 0x8F66, 0));
    assert(lv_font_get_glyph_dsc(&lv_font_zh_engine, &glyph, 0x949F, 0));
    puts("UI host tests passed");
    return 0;
}
