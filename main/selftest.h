/**
 * @file    selftest.h
 * @brief   上电屏幕自检（不依赖 LVGL，用于判断 QSPI/位序/窗口是否正确）
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/** 纯色 → 16 级灰阶 → 四角十字，全部按 40 行一段窗口写入 */
void selftest_run(void);

#ifdef __cplusplus
}
#endif
