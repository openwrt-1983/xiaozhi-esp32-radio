#include "mp3_player.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "minimp3_radio.h"
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#define TAG "Mp3Player"

// 线程安全字节环形缓冲：解耦「网络拉流」与「解码」。
// C3 单核 160MHz：旧实现 esp_http_client_read(4096) 阻塞读满后在当前任务
// 同步解码 + double 软浮点重采样，期间数十~上百 ms 不读 socket，
// LwIP TCP 窗口(5760B)迅速归零、服务器停发 → down_speed 只有几 KB/s。
// 拆出独立网络任务持续读 socket 填满本缓冲，让窗口保持打开、服务器匀速推流；
// 解码任务只管从缓冲取数，两者用条件变量背压（缓冲满才反压网络）。
// 容量 4KB（网络任务每次读 1KB，可缓冲 4 个 chunk，足以让 TCP 窗口常开），
// 底层缓冲放 BSS 静态区：C3 无 PSRAM，内部堆碎片化时最大连续块常仅 7.5KB，
// 16KB 的堆上 vector 根本拿不到连续块，且会与解码器抢本就紧张的堆。
class ByteRing {
public:
    static constexpr size_t kCap = 4 * 1024;
    ByteRing() : buf_(s_buf), cap_(kCap) {}
    void Reset() {
        std::lock_guard<std::mutex> lock(mu_);
        head_ = tail_ = count_ = 0;
    }

    bool Push(const uint8_t* data, size_t n, const std::atomic<bool>& stop) {
        for (size_t off = 0; off < n; ) {
            std::unique_lock<std::mutex> lock(mu_);
            cv_not_full_.wait(lock, [&]() { return count_ < cap_ || stop.load(); });
            if (stop.load()) return false;
            size_t take = std::min(cap_ - count_, n - off);
            size_t first = std::min(take, cap_ - head_);
            if (first > 0) {
                memcpy(buf_ + head_, data + off, first);
                head_ = (head_ + first) % cap_;
            }
            size_t second = take - first;
            if (second > 0) {
                memcpy(buf_ + head_, data + off + first, second);
                head_ = (head_ + second) % cap_;
            }
            count_ += take;
            off += take;
            cv_not_empty_.notify_one();
        }
        return true;
    }

    size_t Pop(uint8_t* out, size_t max_n, const std::atomic<bool>& done) {
        std::unique_lock<std::mutex> lock(mu_);
        cv_not_empty_.wait(lock, [&]() { return count_ > 0 || done.load(); });
        size_t take = std::min(count_, max_n);
        size_t first = std::min(take, cap_ - tail_);
        if (first > 0) {
            memcpy(out, buf_ + tail_, first);
            tail_ = (tail_ + first) % cap_;
        }
        size_t second = take - first;
        if (second > 0) {
            memcpy(out + first, buf_, second);
            tail_ = (tail_ + second) % cap_;
        }
        count_ -= take;
        cv_not_full_.notify_one();
        return take;
    }

    void Wake() {
        cv_not_full_.notify_all();
        cv_not_empty_.notify_all();
    }

private:
    static uint8_t s_buf[kCap];  // BSS 静态区，不占内部堆
    uint8_t* buf_;
    size_t cap_;
    size_t head_ = 0;
    size_t tail_ = 0;
    size_t count_ = 0;
    std::mutex mu_;
    std::condition_variable cv_not_full_;
    std::condition_variable cv_not_empty_;
};
uint8_t ByteRing::s_buf[ByteRing::kCap];

void Mp3Player::Run(const std::string& url,
                     const std::function<void(std::vector<int16_t>&,
                                              const esp_audio_dec_info_t&)>& output,
                     unsigned generation) {
    // 起播前堆预检：C3 无 PSRAM，-fno-exceptions 下 std::vector 拿不到连续块会
    // 直接 abort（无任何日志）。本路径固定需要约 24KB 内部堆（dec 6.7K + pcm
    // 4.6K + stream 8K + client 2K + frame 4.6K），最大连续块不足则明确拒绝，
    // 由上层 RadioPlayer 等待后重连，绝不因为强行起播把设备打崩。
    const size_t free_heap = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (free_heap < 28 * 1024 || largest < 8 * 1024) {
        ESP_LOGW(TAG, "Skip MP3 start: low heap (free=%u, largest=%u)",
                 (unsigned)free_heap, (unsigned)largest);
        return;
    }

    // minimp3 解码器：公共域单头文件实现，约 6.7KB 状态，自带帧同步 /
    // ID3 跳过 / bit reservoir 处理。放堆上避免占用 radio_play 任务栈。
    auto dec = std::make_unique<mp3dec_t>();
    mp3dec_init(dec.get());
    // 单帧最大 1152 样本 × 2 声道 = 2304 个 int16（MINIMP3_MAX_SAMPLES_PER_FRAME）
    std::vector<int16_t> pcm(MINIMP3_MAX_SAMPLES_PER_FRAME);

    auto is_stopped = [generation]() -> bool {
        extern bool RadioPlayer_IsStopped(unsigned gen);
        return RadioPlayer_IsStopped(generation);
    };

    // 用 esp_http_client 流式拉取：官方组件自动解 chunked 传输编码，
    // 且不请求 ICY 元数据，服务器不会在音频流中插入元数据块。
    // 按官方调用顺序 init -> open -> fetch_headers -> get_status_code -> read。
    esp_http_client_config_t hconfig = {};
    hconfig.url = url.c_str();
    // 超时 1s：网络任务读循环不能长时间阻塞，否则退出时解码任务等不到它自然
    // 结束，只能强杀 → client/socket 泄漏（官方 vTaskDelete 不回收任务内堆资源）。
    hconfig.timeout_ms = 1000;
    hconfig.buffer_size = 2048;
    hconfig.user_agent = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
    esp_http_client_handle_t client = esp_http_client_init(&hconfig);
    if (!client || esp_http_client_open(client, 0) != ESP_OK) {
        if (client) { esp_http_client_close(client); esp_http_client_cleanup(client); }
        ESP_LOGE(TAG, "Cannot connect to %s", url.c_str());
        return;
    }
    if (esp_http_client_fetch_headers(client) < 0) {
        ESP_LOGE(TAG, "Cannot fetch headers from %s", url.c_str());
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return;
    }
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGW(TAG, "HTTP %d for %s", status, url.c_str());
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return;
    }

    ESP_LOGI(TAG, "Streaming %s (minimp3, split net/dec)", url.c_str());

    // 独立网络任务 + 字节环形缓冲：网络读与解码解耦。
    // 【关键所有权规则】client 由本任务 init/open/fetch_headers，也由本任务
    // 统一 close/cleanup；网络任务只调用 esp_http_client_read，绝不持有/释放句柄。
    // 这样即使极端情况网络任务超时的确需要强杀，本任务仍能成对释放 client，
    // 不会像旧版那样跳过 close/cleanup 泄漏 socket 与 2KB rx 缓冲。
    ByteRing ring;
    ring.Reset();
    std::atomic<bool> net_done{false};   // 网络任务已结束（EOF / 出错 / 停止）
    std::atomic<bool> net_stop{false};   // 解码任务通知网络任务退出
    SemaphoreHandle_t net_done_sem = xSemaphoreCreateBinary();

    struct NetCtx {
        esp_http_client_handle_t client;
        ByteRing* ring;
        std::atomic<bool>* stop;
        std::atomic<bool>* done;
        SemaphoreHandle_t done_sem;
    };
    auto* net_ctx = new NetCtx{client, &ring, &net_stop, &net_done, net_done_sem};
    TaskHandle_t net_task = nullptr;
    if (xTaskCreate([](void* arg) {
            auto* c = static_cast<NetCtx*>(arg);
            static uint8_t chunk[1024];  // 静态缓冲省任务栈；1KB 凑块快、窗口常开
            while (!c->stop->load()) {
                int n = esp_http_client_read(c->client, (char*)chunk, sizeof(chunk));
                // 官方 esp_http_client.h：-ESP_ERR_HTTP_EAGAIN 表示超时前无数据，
                // 是可重试的瞬时状态，不是流结束，直接 break 会误判断流重连。
                if (n == -ESP_ERR_HTTP_EAGAIN) continue;
                if (n <= 0) break;
                if (!c->ring->Push(chunk, (size_t)n, *c->stop)) break;
            }
            c->done->store(true);
            c->ring->Wake();  // 唤醒可能因等数据而阻塞的解码任务
            if (c->done_sem) xSemaphoreGive(c->done_sem);
            delete c;
            vTaskDelete(nullptr);  // 网络任务自删，解码任务不再碰它的 TCB
        }, "radio_net", 4096, net_ctx, 6, &net_task) != pdPASS) {
        // 创建失败：清理 client 与上下文，退回直接在本任务拉流（保持可用）
        delete net_ctx;
        if (net_done_sem) vSemaphoreDelete(net_done_sem);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        ESP_LOGE(TAG, "Cannot create radio_net task");
        return;
    }

    // minimp3 官方逐帧解码流程：
    //   samples = mp3dec_decode_frame(&dec, buf, buf_size, pcm, &info)
    //   info.frame_bytes 为已消费字节数，无论 samples 是否为 0 都要从缓冲移除；
    //   samples==0 且 frame_bytes>0 表示跳过了 ID3/无效数据；
    //   samples==0 且 frame_bytes==0 表示数据不足，等下一块。
    // 缓冲管理用 pos 偏移记账，解码始终从 stream.data()+pos 开始；
    // pos 攒到 8KB 才一次性 compact——旧写法每帧 erase(begin, begin+consumed)
    // 都把整段缓冲 memmove 一次（192kbps 38 帧/秒 × 32KB ≈ 1.2MB/s 无谓搬移，
    // 在 160MHz 无 FPU 的 C3 上可观），摊销后每帧只有指针加法。
    std::vector<uint8_t> stream;
    stream.reserve(8 * 1024);  // 稳态 pending 仅 2~4KB（一个 chunk + 帧余量），
                               // 8KB 已是 2 倍余量；过大 reserve 会锁死内存
    static uint8_t chunk[1024];
    size_t pos = 0;  // 已消费前缀字节数
    uint32_t frames = 0;
    // 复用帧输出缓冲：旧写法每帧 new 一个 vector（38 次/秒），稳态零分配
    std::vector<int16_t> frame;
    frame.reserve(MINIMP3_MAX_SAMPLES_PER_FRAME);
    while (!is_stopped()) {
        // 从网络缓冲取一块；网络任务已结束且缓冲耗尽时跳出
        size_t got = ring.Pop(chunk, sizeof(chunk), net_done);
        if (got == 0) {
            if (net_done.load()) break;
            continue;
        }
        // OOM 防御：碎片化堆上 vector 扩容 new 失败会直接 abort（项目关闭了
        // C++ 异常，无任何日志）——实测 MP3 电台起播 47s 后 stream 扩到 32KB
        // 连续块失败炸机。扩容前预检最大连续块，拿不出就先压缩已消费前缀，
        // 仍不够就丢未消费数据降级续播：宁可掉一段音频，不炸机。
        size_t need = stream.size() + got;
        if (need > stream.capacity()) {
            if (pos > 0) {  // 先压缩已消费前缀（数据已无用）
                stream.erase(stream.begin(), stream.begin() + pos);
                pos = 0;
                need = stream.size() + got;
            }
            if (need > stream.capacity() &&
                heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < need) {
                size_t keep = std::max((size_t)8 * 1024, stream.capacity() - got);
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
        stream.insert(stream.end(), chunk, chunk + got);

        while (stream.size() > pos && !is_stopped()) {
            mp3dec_frame_info_t finfo = {};
            int samples = mp3dec_decode_frame(dec.get(), stream.data() + pos,
                                              (int)(stream.size() - pos), pcm.data(), &finfo);
            if (finfo.frame_bytes <= 0) break;  // 数据不足，保留缓冲等下一块
            pos += (size_t)finfo.frame_bytes;
            if (samples > 0) {
                esp_audio_dec_info_t info = {};
                info.sample_rate = (uint32_t)finfo.hz;
                info.bits_per_sample = 16;
                info.channel = (uint8_t)finfo.channels;
                info.bitrate = (uint32_t)finfo.bitrate_kbps * 1000;
                frame.assign(pcm.begin(), pcm.begin() + samples * finfo.channels);
                if (frames == 0) {
                    ESP_LOGI(TAG, "MP3 first frame: %u Hz, %d ch, %d kbps, %d samples",
                             info.sample_rate, (int)info.channel, finfo.bitrate_kbps, samples);
                }
                ++frames;
                output(frame, info);
            }
        }
        // 攒够 8KB 已消费数据才 compact 一次（摊销 memmove）
        if (pos >= 8 * 1024) {
            stream.erase(stream.begin(), stream.begin() + pos);
            pos = 0;
        }
        // 防止异常流导致缓冲无限增长（保留 8KB 供帧同步）
        size_t pending = stream.size() - pos;
        if (pending > 32 * 1024) {
            size_t drop = pending - 16 * 1024;
            stream.erase(stream.begin() + pos, stream.begin() + pos + drop);
        }
    }

    // 通知网络任务退出并等待它自然结束（timeout_ms=1000，给 2500ms 余量）。
    // 正常路径网络任务自己删除 TCB，此处只等信号量，绝不二次 vTaskDelete；
    // 仅当极端超时未退出时才强杀并告警。client 的 close/cleanup 无论如何
    // 都由本任务（句柄所有者）执行，杜绝 client/socket 泄漏。
    net_stop.store(true);
    ring.Wake();
    if (net_task) {
        if (xSemaphoreTake(net_done_sem, pdMS_TO_TICKS(2500)) != pdTRUE) {
            ESP_LOGE(TAG, "radio_net did not exit in 2.5s, force delete");
            vTaskDelete(net_task);
        }
    }
    if (net_done_sem) vSemaphoreDelete(net_done_sem);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    ESP_LOGI(TAG, "MP3 decoded %u frames", frames);
}
