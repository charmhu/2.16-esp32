idf_component_register(
    SRCS
        "main.c"
        "bsp_i2c.c"
        "bsp_lcd.c"
        "bsp_touch.c"
        "selftest.c"
        "modbus_slave.c"
    INCLUDE_DIRS "."
)

# LVGL 需要这些编译选项（LVGL 9 官方要求）
target_compile_definitions(${COMPONENT_LIB} PRIVATE LV_CONF_INCLUDE_SIMPLE)
