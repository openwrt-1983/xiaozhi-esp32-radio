#include "flac_player.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <esp_audio_dec.h>
#include <esp_audio_dec_default.h>
#include <esp_heap_caps.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "FlacPlayer"

void FlacPlayer::Run(const std::string& url,
                     const std::function<void(std::vector<int16_t>&,
                                              const esp_audio_dec_info_t&)>& output,
                     unsigned generation) {
    static std::once_flag register_once;
    std::call_once(register_once, [] { esp_audio_dec_register_default(); });

    // 开 FLAC 解码器
    esp_audio_dec_cfg_t cfg = {ESP_AUDIO_TYPE_FLAC, nullptr, 0};
    esp_audio_dec_handle_t decoder = nullptr;
    if (esp_audio_dec_open(&cfg, &decoder) != ESP_AUDIO_ERR_OK || !decoder) {
        ESP_LOGE(TAG, "Cannot open FLAC decoder");
        return;
    }

    auto is_stopped = [generation]() -> bool {
        extern bool RadioPlayer_IsStopped(unsigned gen);
        return RadioPlayer_IsStopped(generation);
    };

    // HTTP 连接
    esp_http_client_config_t hconfig = {};
    hconfig.url = url.c_str();
    hconfig.crt_bundle_attach = esp_crt_bundle_attach;  // 【xg74】HTTPS 根证书包
    hconfig.timeout_ms = 10000;
    hconfig.buffer_size = 4096;
    hconfig.user_agent = "xiaozhi-esp32-radio/1.0";
    esp_http_client_handle_t client = esp_http_client_init(&hconfig);
    if (!client || esp_http_client_open(client, 0) != ESP_OK) {
        if (client) { esp_http_client_close(client); esp_http_client_cleanup(client); }
        ESP_LOGE(TAG, "Cannot connect to %s", url.c_str());
        esp_audio_dec_close(decoder);
        return;
    }
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGW(TAG, "HTTP %d for %s", status, url.c_str());
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        esp_audio_dec_close(decoder);
        return;
    }
    ESP_LOGI(TAG, "Streaming %s (FLAC)", url.c_str());

    // 【xg81】4KB 读缓冲改播放期按需堆分配，退出即 free；待机不占 BSS DRAM。
    std::unique_ptr<uint8_t, void (*)(void*)> chunk(
        static_cast<uint8_t*>(heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        [](void* p) { heap_caps_free(p); });
    if (!chunk) {
        ESP_LOGW(TAG, "No heap for FLAC 4KB chunk, abort stream");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        esp_audio_dec_close(decoder);
        return;
    }
    while (!is_stopped()) {
        int n = esp_http_client_read(client, (char*)chunk.get(), 4096);
        if (n <= 0) break;

        esp_audio_dec_in_raw_t raw = {};
        raw.buffer = chunk.get();
        raw.len = n;
        std::vector<int16_t> pcm(8192);
        esp_audio_dec_out_frame_t frame = {};
        frame.buffer = (uint8_t*)pcm.data();
        frame.len = pcm.size() * sizeof(int16_t);
        esp_audio_dec_info_t info = {};
        while (raw.len > 0 && !is_stopped()) {
            frame.decoded_size = 0;
            esp_err_t ret = esp_audio_dec_process(decoder, &raw, &frame);
            if (ret == ESP_AUDIO_ERR_OK) {
                esp_audio_dec_get_info(decoder, &info);
                pcm.resize(frame.decoded_size / sizeof(int16_t));
                if (!pcm.empty()) output(pcm, info);
            } else if (ret != ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                ESP_LOGW(TAG, "FLAC decode failed: %d", ret);
                break;
            }
            if (raw.consumed == 0) break;
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    esp_audio_dec_close(decoder);
}
