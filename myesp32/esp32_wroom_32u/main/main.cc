#include <esp_log.h>
#include <esp_err.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <driver/gpio.h>
#include <esp_event.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_littlefs.h>

#include "application.h"
#include "wifi_configuration_ap.h"
#include "heap_trace.h"
#include "boards/aitver/myesp32/esp32_wroom_32u/bt_audio_manager.h"

#define TAG "main"

extern "C" void app_main(void)
{
    // Initialize NVS flash for WiFi configuration
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing NVS flash to fix corruption");
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // 【xg22】挂载 LittleFS 分区（lfs, 72K）到 /lfs，存放电台列表等运行时可写数据。
    // 首次启动分区为空白（全 0xFF），format_if_mount_failed 自动格式化；
    // 挂载失败只告警不 abort，避免影响设备启动（电台会退化为默认台）。
    esp_vfs_littlefs_conf_t lfs_conf = {
        .base_path = "/lfs",
        .partition_label = "lfs",
        .format_if_mount_failed = true,
        .dont_mount = false,
    };
    ret = esp_vfs_littlefs_register(&lfs_conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount LittleFS (/lfs): %s", esp_err_to_name(ret));
    } else {
        size_t total = 0, used = 0;
        if (esp_littlefs_info("lfs", &total, &used) == ESP_OK) {
            ESP_LOGI(TAG, "LittleFS mounted at /lfs: total=%u used=%u free=%u",
                     (unsigned)total, (unsigned)used, (unsigned)(total - used));
        }
    }

    // 尽早接管 ESP_LOG 输出：写入 RAM 环形缓冲，供配网页“运行日志”实时查看
    WifiConfigurationAp::InitLogCapture();

    // 堆统计调试钩子：默认永不自动启用，避免 6.5KB 登记簿常驻吃掉 C3 本就临界
    // 的内部堆。RTC 临时开关在启动时强制清零（不进 NVS/配置文件），只有用户在
    // Web 调试页主动勾选时才按需分配登记簿，取消勾选即释放。
    htRtcSet(false);
    htSetEnabled(false);
    WifiConfigurationAp::SetHeapTraceCallbacks(
        [](int value) {
            bool on = value != 0;
            htRtcSet(on);        // 写 RTC（不落盘）
            htSetEnabled(on);    // 立即生效，无需等重启
        },
        []() { return htRtcOn() ? 1 : 0; },
        [](char* buf, size_t cap) { return htReport(buf, cap); });

    // 纯蓝牙模式（NVS bt/mode = 1/2）：经典蓝牙常驻约 90KB 内部堆，与 WiFi + 小智云端 +
    // LVGL 在本板（4MB Flash、无 PSRAM）无法共存。蓝牙模式不初始化 Application（不连 WiFi、
    // 不跑小智云端/Opus/MCP），只跑蓝牙音频 + OLED 状态；长按 BOOT 3 秒写回 mode 0 重启
    // 回到小智 WiFi 模式（见 bt_audio_manager.cc BtAudioRunStandalone）。
    if (BtAudioSavedMode() != 0) {
        BtAudioRunStandalone();   // never returns
    }

    // Initialize and run the application
    auto& app = Application::GetInstance();
    app.Initialize();
    app.Run();  // This function runs the main event loop and never returns
}
