idf_component_register(
    SRCS
        "main.c"
        "app_ui.c"
        "hjh_splash.c"
        "wifi_mgr.c"
        "bsp_i2c.c"
        "bsp_lcd.c"
        "bsp_touch.c"
        "selftest.c"
        "modbus_slave.c"
        "lv_font_zh20.c"
        "lv_font_zh24.c"
        "lv_font_zh32.c"
        "lv_font_zh_engine.c"
    INCLUDE_DIRS "."
)

# LVGL 需要这些编译选项（LVGL 9 官方要求）
target_compile_definitions(${COMPONENT_LIB} PRIVATE LV_CONF_INCLUDE_SIMPLE)
