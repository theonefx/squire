#include "bsp/esp-bsp.h"  // 微雪板级支持包，用于初始化显示和触摸。
#include "dock_ble.h"  // 独立的蓝牙管理服务。
#include "dock_sessions.h"  // 会话快照使用 PSRAM，给蓝牙和界面留出内部内存。
#include "esp_brookesia.hpp"  // Brookesia 桌面和应用管理器。
#include "esp_attr.h"  // 将 LCD 刷新缓冲区放在可直接用于 DMA 的内部内存。
#include "esp_err.h"  // ESP-IDF 错误检查。
#include "esp_log.h"  // 通过串口记录桌面启动结果。
#include "esp_lv_adapter.h"  // LVGL 适配层及界面锁。
#include "systems/phone/stylesheets/default/dark/stylesheet.hpp"
#include "threads_app.h"  // Squire Dock 的显示名称。
#include "threads_brookesia.hpp"  // Squire Dock 安装入口。
#include "ui.h"

extern "C" void app_main(void)  // ESP-IDF 应用入口。
{
    // 沿用板级默认的显示和触摸方向，为桌面和应用共用的 LVGL 任务预留栈空间。
    bsp_display_cfg_t display = {
        .lv_adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG(),
        .rotation = ESP_LV_ADAPTER_ROTATE_0,
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
        .touch_flags = {.swap_xy = 1, .mirror_x = 0, .mirror_y = 1},
    };
    display.lv_adapter_cfg.task_stack_size = 16 * 1024;
    lv_display_t *screen = bsp_display_start_with_config(&display);
    ESP_ERROR_CHECK(screen != nullptr ? ESP_OK : ESP_FAIL);
    // DMA 发送上一块时，LVGL 可以在另一块继续绘制。
    constexpr size_t stripe_bytes = BSP_LCD_H_RES * 16 * BSP_LCD_BITS_PER_PIXEL / 8;
    alignas(64) static DMA_ATTR uint8_t draw_buffer_a[stripe_bytes];
    alignas(64) static DMA_ATTR uint8_t draw_buffer_b[stripe_bytes];
    ESP_ERROR_CHECK(esp_lv_adapter_lock(-1));
    lv_display_set_buffers(screen, draw_buffer_a, draw_buffer_b, stripe_bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
    esp_lv_adapter_unlock();
    dock_sessions_init();
    const esp_err_t ble_status = dock_ble_start();  // 初始化蓝牙，供桌面应用查询连接状态。
    if (ble_status != ESP_OK) {
        ESP_LOGE("dock", "Bluetooth unavailable: %s", esp_err_to_name(ble_status));  // 蓝牙失败时仍可进入桌面。
    }
    esp_brookesia::gui::LvLock::registerCallbacks([](int timeout_ms) {
        return esp_lv_adapter_lock(timeout_ms) == ESP_OK;  // 让桌面和 LVGL 任务使用同一把锁。
    }, []() {
        esp_lv_adapter_unlock();  // 将 LVGL 锁交还给刷新任务。
        return true;
    });

    const esp_brookesia::gui::LvLockGuard lock;  // 在应用入口操作界面时持有锁。
    threads_app_init_font();  // 启动时加载标题备用字库，供应用反复打开时复用。
    static esp_brookesia::systems::phone::Phone desktop(screen);  // 整个固件共用一个桌面。
    static constexpr auto desktop_style = [] {
        auto style = ESP_BROOKESIA_PHONE_DEFAULT_DARK_STYLESHEET();
        auto &status = style.display.status_bar.data;
        status.area.data[0].layout_column_start_offset = DOCK_FRAME_STATUS_SIDE;
        status.area.data[1].layout_column_start_offset = DOCK_FRAME_STATUS_SIDE;
        return style;
    }();
    ESP_ERROR_CHECK(desktop.addStylesheet(desktop_style) ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(desktop.begin() ? ESP_OK : ESP_FAIL);  // 启动应用列表和系统导航。

    std::vector<esp_brookesia::systems::base::Manager::RegistryAppInfo> apps;  // 存放官方示例注册的 App。
    ESP_ERROR_CHECK(desktop.initAppFromRegistry(apps) ? ESP_OK : ESP_FAIL);  // 加载 Squareline 等已注册项。
    ESP_ERROR_CHECK(desktop.installAppFromRegistry(apps) ? ESP_OK : ESP_FAIL);  // 将已注册项显示在桌面。
    ESP_ERROR_CHECK(install_threads_app(desktop) > 0 ? ESP_OK : ESP_FAIL);  // 安装同级的 Squire Dock。
    threads_app_start_unread_border(screen);  // 桌面和应用共用屏幕边缘的未读提醒。
    ESP_LOGI("dock", "Brookesia desktop ready; %u demo app(s) and " SQUIRE_DOCK_NAME, (unsigned)apps.size());
}
