#include "m4a_player.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <esp_audio_dec.h>
#include <esp_audio_dec_default.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "M4aPlayer"

bool M4aPlayer::Run(const std::string& url,
                     const std::function<void(std::vector<int16_t>&,
                                              const esp_audio_dec_info_t&)>& output,
                     unsigned generation) {
    static std::once_flag register_once;
    std::call_once(register_once, [] { esp_audio_dec_register_default(); });

    auto is_stopped = [generation]() -> bool {
        extern bool RadioPlayer_IsStopped(unsigned gen);
        return RadioPlayer_IsStopped(generation);
    };

    // AAC 预检：voaac 需 ~51.2KB 连续内存（官方 README）。碎片化堆中最大连续块
    // 不足时直接跳过（实测 free=93KB 但 largest=18KB 时 open 必败），
    // 3 次徒劳的大块分配尝试只会加剧碎片，不如直接让上层回退 MP3。
    if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 52 * 1024) {
        ESP_LOGW(TAG, "Skip AAC decoder: largest block < 52KB (free=%u, largest=%u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        return false;  // 供上层回退 MP3
    }

    // 开 AAC 解码器：C3 无 PSRAM，voaac 初始化需一大块连续内存（AAC-LC 官方需求 51.2KB）。
    // aac_plus_enable 必须关：电台 ADTS 流均为 AAC-LC，HE-AAC 的 SBR 缓冲会把
    // 内存需求推高，碎片化堆里拿不出整块（堆空闲 94KB 仍失败的真因）。
    // 延迟重试避开刚切模式时的内存低容窗口（实测失败时堆余 38K，几秒后恢复到 90K+）。
    esp_aac_dec_cfg_t aac_cfg = {};
    aac_cfg.aac_plus_enable = false;
    esp_audio_dec_cfg_t cfg = {ESP_AUDIO_TYPE_AAC, &aac_cfg, sizeof(aac_cfg)};
    esp_audio_dec_handle_t decoder = nullptr;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (esp_audio_dec_open(&cfg, &decoder) == ESP_AUDIO_ERR_OK && decoder) break;
        decoder = nullptr;
        if (attempt == 2 || is_stopped()) break;
        // 打印堆诊断：空闲总量 + 最大连续块，区分「堆不够」与「碎片化」
        ESP_LOGW(TAG, "Cannot open AAC decoder (attempt %d/3), free=%u largest=%u, retry in 800ms",
                 attempt + 1,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        vTaskDelay(pdMS_TO_TICKS(800));
    }
    if (!decoder) {
        ESP_LOGE(TAG, "Cannot open AAC decoder, free=%u largest=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        return false;  // 供上层回退 MP3
    }

    // HTTP 连接
    esp_http_client_config_t hconfig = {};
    hconfig.url = url.c_str();
    hconfig.crt_bundle_attach = esp_crt_bundle_attach;  // 【xg74】HTTPS 根证书包
    // 超时 1s：与 mp3_player 一致，避免长阻塞拖住切流等待
    hconfig.timeout_ms = 1000;
    hconfig.buffer_size = 2048;  // AAC 帧小（~1KB），2KB 缓冲省堆
    hconfig.user_agent = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
    esp_http_client_handle_t client = esp_http_client_init(&hconfig);
    if (!client || esp_http_client_open(client, 0) != ESP_OK) {
        if (client) { esp_http_client_close(client); esp_http_client_cleanup(client); }
        ESP_LOGE(TAG, "Cannot connect to %s", url.c_str());
        esp_audio_dec_close(decoder);
        return false;
    }
    // 必须 fetch_headers 解析响应头，否则 status_code 无效且 read 读不到 body
    if (esp_http_client_fetch_headers(client) < 0) {
        ESP_LOGE(TAG, "Cannot fetch headers from %s", url.c_str());
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        esp_audio_dec_close(decoder);
        return false;
    }
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGW(TAG, "HTTP %d for %s", status, url.c_str());
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        esp_audio_dec_close(decoder);
        return false;
    }
    ESP_LOGI(TAG, "Streaming %s", url.c_str());

    // 流式读取 ADTS 帧并解码。
    // pos 偏移记账：每帧解码只推进 pos，攒到阈值才 compact 一次，
    // 避免旧写法每帧 erase 前缀的 O(n) memmove；pcm 缓冲提到循环外复用。
    // 【关键】pos 必须声明在外层循环外：它是跨 read 轮次的消费进度，
    // 放循环内会每轮清零导致重复解码同一批帧（音频重复/杂音）。
    std::vector<uint8_t> stream;
    stream.reserve(8 * 1024);   // 稳态 pending 仅一个帧块，8KB 足够且省 8KB 连续堆
    // 【xg81】1KB 读缓冲改播放期按需堆分配，退出即 free；待机不占 BSS DRAM。
    std::unique_ptr<uint8_t, void (*)(void*)> chunk(
        static_cast<uint8_t*>(heap_caps_malloc(1024, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        [](void* p) { heap_caps_free(p); });
    if (!chunk) {
        ESP_LOGW(TAG, "No heap for M4A 1KB chunk, abort stream");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        esp_audio_dec_close(decoder);
        return true;  // 流中断不算失败，不触发上层回退
    }
    std::vector<int16_t> pcm(8192);  // 复用：esp_audio_dec 每帧覆写，容量恒定
    size_t pos = 0;  // 已消费前缀字节数（跨 read 轮次保持）
    while (!is_stopped()) {
        int n = esp_http_client_read(client, (char*)chunk.get(), 1024);
        if (n == -ESP_ERR_HTTP_EAGAIN) continue;  // 临时无数据，可重试（官方语义）
        if (n <= 0) break;
        // OOM 防御：同 mp3_player——碎片化堆上 vector 扩容 new 失败会直接
        // abort（无日志）。扩容前预检最大连续块，拿不出先压缩已消费前缀，
        // 仍不够就丢未消费数据降级续播：宁可掉一段音频，不炸机。
        size_t need = stream.size() + (size_t)n;
        if (need > stream.capacity()) {
            if (pos > 0) {  // 先压缩已消费前缀（数据已无用）
                stream.erase(stream.begin(), stream.begin() + pos);
                pos = 0;
                need = stream.size() + (size_t)n;
            }
            if (need > stream.capacity() &&
                heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < need) {
                size_t keep = std::max((size_t)8 * 1024, stream.capacity() - (size_t)n);
                size_t pending = stream.size();  // pos 已归零
                if (pending > keep) {
                    stream.erase(stream.begin(), stream.begin() + (pending - keep));
                    ESP_LOGW(TAG, "Heap fragmented: drop %u bytes, continue streaming",
                             (unsigned)(pending - keep));
                } else {
                    // 缓冲几乎全是待解码帧：短等一拍让解码消化，丢弃本块网络数据
                    vTaskDelay(pdMS_TO_TICKS(20));
                    continue;
                }
            }
        }
        stream.insert(stream.end(), chunk.get(), chunk.get() + n);

        while (pos + 7 <= stream.size()) {
            // ADTS 帧头同步字 0xFF 0xF
            if (stream[pos] != 0xFF || (stream[pos + 1] & 0xF6) != 0xF0) {
                // 没找到同步字，丢弃一个字节继续搜
                pos++;
                continue;
            }
            size_t frame_len = ((size_t)(stream[pos + 3] & 0x03) << 11) |
                               ((size_t)stream[pos + 4] << 3) | (stream[pos + 5] >> 5);
            if (frame_len < 7 || pos + frame_len > stream.size()) break; // 帧不完整，等更多数据

            esp_audio_dec_in_raw_t raw = {};
            raw.buffer = stream.data() + pos;
            raw.len = frame_len;
            esp_audio_dec_out_frame_t frame = {};
            frame.buffer = (uint8_t*)pcm.data();
            frame.len = 8192 * sizeof(int16_t);  // 用满容量，resize 只收缩
            esp_audio_dec_info_t info = {};
            esp_err_t ret = esp_audio_dec_process(decoder, &raw, &frame);
            if (ret == ESP_AUDIO_ERR_OK) {
                esp_audio_dec_get_info(decoder, &info);
                size_t decoded = frame.decoded_size / sizeof(int16_t);
                if (decoded > 0) {
                    // 只把已解码部分交给 output（resize 收缩不缩容，下帧继续复用）
                    pcm.resize(decoded);
                    output(pcm, info);
                    pcm.resize(8192);
                }
            } else {
                ESP_LOGW(TAG, "AAC decode failed: %d", ret);
            }
            pos += frame_len;
        }
        // compact：已消费前缀攒够 16KB，或未消费数据超上限时，
        // 把已消费前缀一次清掉（摊销 memmove）。erase 多少 pos 就减多少。
        size_t pending = stream.size() - pos;
        if (pos >= 16 * 1024 || (pos > 0 && pending > 65536)) {
            size_t drop = pos;  // 只丢已消费的，未消费帧不能丢
            stream.erase(stream.begin(), stream.begin() + drop);
            pos = 0;
        }
        // 兜底：pos==0（无同步字垃圾流）导致缓冲超限时截断尾部
        pending = stream.size() - pos;
        if (pending > 65536) {
            stream.erase(stream.begin() + pos, stream.begin() + pos + (pending - 32768));
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    esp_audio_dec_close(decoder);
    return true;  // 已起播（流中断返回不算失败，不触发上层回退）
}
