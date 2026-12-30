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

#include <esp_audio_dec.h>
// 【xg113】解码器从官方 esp_audio_codec pvmp3 切回 Helix 定点 HMP3DECODER
// （vendored 组件 libhelix_mp3 + 同构适配层 helix_mp3_dec.*），其余路径不变。
// 备份：当前 pvmp3 xg112 版在 board backup/pvmp3_xg112/ + tag xg112-pvmp3。
#include "helix_mp3_dec.h"
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#define TAG "Mp3Player"

// 【xg89】MP3 解码器从浮点 minimp3 换为官方 esp_audio_codec 的 pvmp3 定点解码器。
// 反汇编 C3 库 libesp_audio_codec.a:esp_mp3_dec.c.obj 已钉死：esp_mp3_dec_decode
// 对 MPEG Layer III 走 pvmp3_framedecoder（纯定点，零 __addsf3/__mulsf3 软浮点调用）；
// 浮点 mp3dec_decode_frame 仅用于 Layer I/II，本路径只喂 Layer III。README 实测
// MP3 44100Hz 2ch 内存 28KB / CPU 8.17%（S3R8 240MHz；C3 160MHz 折算约 12~18%），
// 相比 minimp3 纯浮点把 160MHz 无 FPU 单核吃到 90%+ 下的 PCM underrun 颤音，属治本。
// 内存账（C3 实测反汇编）：open 仅 calloc 68B handle；首帧 decode 时才 lazy calloc
// pvmp3_decoderMemRequirements()=1968B 状态（C calloc，碎片下返回 NULL 非 abort）；
// 输出 PCM 单帧上限 1152×2×2=4608B。省掉 minimp3 的 16256B scratch + 6.7KB dec，
// 共释放约 23KB 连续堆，C3 三块 16KB 互斥（TLS 16749 / scratch / PCM）彻底缓解。
// 栈：pvmp3 各 obj 最大栈帧 ~1200B，远小于 radio_play 6144B 栈，无栈溢出风险。
// 依据官方 README「ESP Audio Decoder can only process audio frame data (input data is
// frame boundary)」及 C3 库无 esp_audio_simple_dec_* 符号，须由调用方做 MP3 帧边界
// 同步；下方 Mp3FrameSync 按 ISO/IEC 11172-3 帧头格式解析，与 m4a_player.cc 的 ADTS
// 帧同步同构，纯整数零浮点。

// ISO/IEC 11172-3 Layer III 帧头同步 + 帧长计算（纯整数，查表）
struct Mp3FrameHeader {
    uint32_t frame_len;       // 整帧字节数（含 4 字节头）
    uint32_t sample_rate;     // Hz
    uint32_t bitrate_kbps;
    uint8_t  channels;        // 1=mono, 2=stereo
    uint8_t  version;         // 3=MPEG1, 2=MPEG2, 0=MPEG2.5
    uint8_t  sr_index;
};

static const uint16_t kMp3BitrateMpeg1L3[16] = {
    0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0
};
static const uint16_t kMp3BitrateMpeg2L3[16] = {
    0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0
};
static const uint32_t kMp3SampleRate[4][4] = {
    {11025, 12000,  8000, 0},  // MPEG2.5 (version=0)
    {    0,     0,     0, 0},  // reserved (version=1)
    {22050, 24000, 16000, 0},  // MPEG2   (version=2)
    {44100, 48000, 32000, 0},  // MPEG1   (version=3)
};

static bool ParseMp3FrameHeader(const uint8_t* h, Mp3FrameHeader& out) {
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) return false;  // 11-bit 同步字
    uint8_t version = (h[1] >> 3) & 0x03;
    uint8_t layer    = (h[1] >> 1) & 0x03;
    uint8_t br_idx   = (h[2] >> 4) & 0x0F;
    uint8_t sr_idx   = (h[2] >> 2) & 0x03;
    uint8_t padding  = (h[2] >> 1) & 0x01;
    uint8_t ch_mode  = (h[3] >> 6) & 0x03;
    if (version == 1 || layer != 1 || br_idx == 0 || br_idx == 15 || sr_idx == 3) return false;
    uint32_t sr = kMp3SampleRate[version][sr_idx];
    uint32_t kbps = (version == 3) ? kMp3BitrateMpeg1L3[br_idx] : kMp3BitrateMpeg2L3[br_idx];
    if (sr == 0 || kbps == 0) return false;
    // Layer III: MPEG1 = 144000*kbps/sr + pad, MPEG2/2.5 = 72000*kbps/sr + pad
    uint32_t coeff = (version == 3) ? 144000 : 72000;
    out.frame_len = (coeff * kbps) / sr + padding;
    out.sample_rate = sr;
    out.bitrate_kbps = kbps;
    out.channels = (ch_mode == 3) ? 1 : 2;
    out.version = version;
    out.sr_index = sr_idx;
    return true;
}

// 线程安全字节环形缓冲：解耦「网络拉流」与「解码」。
// C3 单核 160MHz：旧实现 esp_http_client_read(4096) 阻塞读满后在当前任务
// 同步解码 + double 软浮点重采样，期间数十~上百 ms 不读 socket，
// LwIP TCP 窗口(5760B)迅速归零、服务器停发 → down_speed 只有几 KB/s。
// 拆出独立网络任务持续读 socket 填满本缓冲，让窗口保持打开、服务器匀速推流；
// 解码任务只管从缓冲取数，两者用条件变量背压（缓冲满才反压网络）。
// 容量 4KB（网络任务每次读 1KB，可缓冲 4 个 chunk，足以让 TCP 窗口常开）。
// 【xg81】底层缓冲从 BSS 静态区改为播放期堆上按需分配（构造 malloc / 析构 free）：
// 待机（小智模式）时这 4KB 归还内部堆池，抬升 largest 治浏览器 IP 打不开；
// 进电台后 WakeNet/Opus 已释放（free~101KB/largest~27648），4KB 稳拿；
// 极端碎片下拿不到则 buf_=nullptr，Push/Pop 直接退出，绝不 abort。
class ByteRing {
public:
    // 【xg99】plain_http(无 TLS 16749 连续块)时加大网络侧预取深度，缩小与 M3u8
    // 整段分片预取(64~100KB)的差距：320/256kbps http 台卡的根因是 ByteRing 仅 4KB
    // (4 个 1KB chunk)，缓冲满即背压→TCP 窗口归零→服务器停发→平均吞吐上不去，
    // 而 M3u8 靠双槽整段囤货让网络下载与解码彻底解耦。纯 HTTP 无 16749 刚性连续块，
    // 故分级加大到 16→12→8→4→2KB(16KB 可缓冲 16 个 chunk，背压频率降 4 倍)；
    // HTTPS 维持 xg94 的 4→2KB 稳定档，绝不挤爆 TLS 16749 / pvmp3 初始化。
    // 本环形缓冲在 esp_http_client_open 之后构造：plain_http 时须给后续 stream/
    // frame/pcm/chunk 留约 12K 余量，每档先按「申请后剩余 largest」校验，逐级降级，
    // 绝不因扩环失败或挤爆下游分配。
    // 【xg102】日志实证：xg99 的 16K 档在起播 largest=28672 时命中，与官方 MEMORY
    // 重采样器叠加把 largest 打散到 11264、down 塌到 1.6KB/s；而 xg100 那份 8K 档
    // + 低内存插值时 largest 稳 20480、down 稳 40KB/s。故纯 HTTP 档位收敛回
    // 8→4→2KB，绝不因堆偶尔宽裕误入 16K/12K 高档重演吞吐塌缩；配合 xg102 禁用
    // 官方重采样器，锁死回到 xg100 已验证的 40KB/s 稳定组合。
    // 【xg103】保持 xg102 的 8→4→2KB 收敛档不变：本轮实测 xg102 把 largest 稳在
    // 29696、down 仍剧振(3~35KB/s)，证明塌缩与 ByteRing 大小/连续块无关，而是
    // radio_net=7 抢占解码导致。故不放宽 ByteRing，仅回退 radio_net 优先级 7→6
    // 复现 xg100 档，避免再引入新变量；8K 档在 xg100 已验证足够支撑 40KB/s 稳定拉流。
    // 【xg113】切回 Helix 后恢复 xg105 Helix 版预算：Helix 定点状态需 malloc 约
    // 20~24KB（多次小块合计，非单一大块），pvmp3 仅 1968B，故 xg107 的 16→12→8
    // 加大档位(前提写明 pvmp3 仅 1968B)不再成立；纯 HTTP ByteRing 收敛回 8→4→2KB，
    // 余量校验维持 12K，给 Helix 状态与下游 stream/frame/chunk 留总堆。每档仍按
    // 「申请后剩余 largest」逐级降级；HTTPS 维持 4→2KB 稳定档不动。
    static constexpr size_t kCapPlain[] = {8 * 1024, 4 * 1024, 2 * 1024};
    explicit ByteRing(bool plain_http) {
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        size_t cap = 2 * 1024;
        if (plain_http) {
            for (size_t c : kCapPlain) {
                if (largest >= c + 12 * 1024) { cap = c; break; }
            }
        } else {
            cap = (largest >= 4 * 1024 + 8192) ? 4 * 1024 : 2 * 1024;
        }
        buf_ = static_cast<uint8_t*>(heap_caps_malloc(cap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        if (!buf_ && cap != 2 * 1024) {
            cap = 2 * 1024;
            buf_ = static_cast<uint8_t*>(heap_caps_malloc(cap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        }
        cap_ = buf_ ? cap : 0;
    }
    ~ByteRing() { heap_caps_free(buf_); }
    ByteRing(const ByteRing&) = delete;
    ByteRing& operator=(const ByteRing&) = delete;
    size_t capacity() const { return cap_; }
    // 【xg109】对标 4732 R681：按水位平滑取流，需查询当前已用量
    size_t size() {
        std::lock_guard<std::mutex> lock(mu_);
        return count_;
    }
    void Reset() {
        std::lock_guard<std::mutex> lock(mu_);
        head_ = tail_ = count_ = 0;
    }

    bool Push(const uint8_t* data, size_t n, const std::atomic<bool>& stop) {
        if (!buf_) return false;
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
        if (!buf_) return 0;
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
    uint8_t* buf_;       // 【xg81】播放期堆上缓冲，析构释放
    size_t cap_;
    size_t head_ = 0;
    size_t tail_ = 0;
    size_t count_ = 0;
    std::mutex mu_;
    std::condition_variable cv_not_full_;
    std::condition_variable cv_not_empty_;
};

void Mp3Player::Run(const std::string& url,
                     const std::function<void(std::vector<int16_t>&,
                                              const esp_audio_dec_info_t&)>& output,
                     unsigned generation,
                     const std::vector<uint8_t>& head_start) {
    // 【xg89】官方 pvmp3 定点解码器内存需求远小于 minimp3：open 时仅 68B handle，
    // 首帧 decode 时 lazy calloc 1968B 状态，输出 PCM 单帧上限 4608B。起播预检只需
    // 保证基本堆余量，不再需要 minimp3 的 16256B scratch 连续块（xg82/84 门槛作废）。
    const size_t free_heap = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (free_heap < 28 * 1024 || largest < 8 * 1024) {
        ESP_LOGW(TAG, "Skip MP3 start: low heap (free=%u, largest=%u)",
                 (unsigned)free_heap, (unsigned)largest);
        return;
    }

    auto is_stopped = [generation]() -> bool {
        extern bool RadioPlayer_IsStopped(unsigned gen);
        return RadioPlayer_IsStopped(generation);
    };

    // 【xg113】打开 Helix 定点 MP3 解码器（MP3InitDecoder，内部堆多次 malloc 合计
    // ~20-24KB 状态，无 PSRAM 依赖；接口与 esp_mp3_dec_* 同构）。3 次重试应对碎片堆。
    void* decoder = nullptr;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (helix_mp3_dec_open(nullptr, 0, &decoder) == ESP_AUDIO_ERR_OK && decoder) break;
        decoder = nullptr;
        if (attempt == 2 || is_stopped()) break;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (!decoder) {
        ESP_LOGW(TAG, "Cannot open Helix MP3 decoder (free=%u, largest=%u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        return;
    }
    auto close_dec = [&]() { if (decoder) helix_mp3_dec_close(decoder); };

    // 单帧 PCM 输出缓冲：1152 samples × 2ch × 2B = 4608B（MPEG1 Layer III 上限），
    // 堆上分配 + RAII 判空，避免占 radio_play 6144B 栈。
    static constexpr size_t kPcmBytes = 1152 * 2 * sizeof(int16_t);
    std::unique_ptr<uint8_t, void (*)(void*)> pcm(
        static_cast<uint8_t*>(heap_caps_malloc(kPcmBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        heap_caps_free);
    if (!pcm) {
        ESP_LOGW(TAG, "No heap for MP3 PCM buffer");
        close_dec();
        return;
    }

    // 用 esp_http_client 流式拉取（官方组件自动解 chunked 编码，不请求 ICY 元数据）
    esp_http_client_config_t hconfig = {};
    hconfig.url = url.c_str();
    hconfig.crt_bundle_attach = esp_crt_bundle_attach;  // 【xg74】HTTPS 根证书包
    hconfig.timeout_ms = 1000;
    hconfig.buffer_size = 2048;
    hconfig.user_agent = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
    esp_http_client_handle_t client = esp_http_client_init(&hconfig);
    if (!client || esp_http_client_open(client, 0) != ESP_OK) {
        if (client) { esp_http_client_close(client); esp_http_client_cleanup(client); }
        ESP_LOGE(TAG, "Cannot connect to %s", url.c_str());
        close_dec();
        return;
    }
    if (esp_http_client_fetch_headers(client) < 0) {
        ESP_LOGE(TAG, "Cannot fetch headers from %s", url.c_str());
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        close_dec();
        return;
    }
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGW(TAG, "HTTP %d for %s", status, url.c_str());
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        close_dec();
        return;
    }

    ESP_LOGI(TAG, "Streaming %s (helix mp3, split net/dec)", url.c_str());

    // 独立网络任务 + 字节环形缓冲（xg80/81 验证过的稳定结构，逻辑不变）。
    // 【关键所有权规则】client 由本任务 init/open/fetch_headers，也由本任务
    // 统一 close/cleanup；网络任务负责 esp_http_client_read 与断流重连
    // (close/open/fetch_headers)，但绝不 cleanup/释放句柄，Run() 在 net 任务
    // 退出后才统一 close/cleanup，无并发访问。
    // 【xg99】纯 http 明文(无 TLS 16749)才加大网络侧 ByteRing 预取；https 维持 xg94 4KB
    const bool plain_http = (url.rfind("http://", 0) == 0);
    ByteRing ring(plain_http);
    ring.Reset();
    ESP_LOGI(TAG, "MP3 ByteRing: %u bytes (plain_http=%d)", (unsigned)ring.capacity(), (int)plain_http);
    std::atomic<bool> net_done{false};   // 网络任务已结束（EOF / 出错 / 停止）
    std::atomic<bool> net_stop{false};   // 解码任务通知网络任务退出
    SemaphoreHandle_t net_done_sem = xSemaphoreCreateBinary();

    // 【xg114】播放前预填：探测阶段(ProbeFormat)已拉到的首段 body 直接灌进 ByteRing，
    // 解码任务起播即有数据可解，消除起播 underrun 阶梯(实测 1→21→41→61 每 2s +20)；
    // 跨境慢链(1~5KB/s)下还省掉一次完整建连往返(4KB 预填≈省 1~4s 空转)。
    // 只取不超过容量的部分：ByteRing 2KB 最小档也绝不因 Push 等空位而阻塞
    // （此刻网络任务尚未启动，满位等待无人放行）。数据与网络任务将读到的
    // 首段完全一致（同 URL body 头部），无重复无缺口，帧同步自会跳过 ID3。
    if (!head_start.empty() && ring.capacity() > 0) {
        size_t hs = std::min(head_start.size(), ring.capacity());
        if (ring.Push(head_start.data(), hs, net_stop)) {
            ESP_LOGI(TAG, "MP3 head start: %u bytes prefilled from probe", (unsigned)hs);
        }
    }

    struct NetCtx {
        esp_http_client_handle_t client;
        ByteRing* ring;
        std::atomic<bool>* stop;
        std::atomic<bool>* done;
        SemaphoreHandle_t done_sem;
    };
    auto* net_ctx = new NetCtx{client, &ring, &net_stop, &net_done, net_done_sem};
    TaskHandle_t net_task = nullptr;
    // 【xg101】radio_net 优先级 6→7（高于解码 radio_play=6、输出 radio_aout=5，
    // 仍远低于 WiFi/tcpip 内核任务）：320/256 贴边码率下 socket 数据到达瞬间优先搬进
    // ByteRing、及时腾开 TCP 接收窗口，减少「满→背压→窗口归零→服务器停发」的脉冲式
    // 停顿；ByteRing 满时任务阻塞在 cv_not_full_ 不会饿死解码，零内存增长、不加大缓冲。
    if (xTaskCreate([](void* arg) {
            auto* c = static_cast<NetCtx*>(arg);
            uint8_t* chunk = static_cast<uint8_t*>(
                heap_caps_malloc(1024, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
            if (chunk) {
                // 【xg108】对标 4732 R642/R747/R748「断流看护 + 限时自动重连续播」：
                // 直播源站每 ~10~45s 掐一次连接，esp_http_client_read 在 FIN 时返回 0、
                // 传输错误返回 ESP_FAIL(-1)，旧代码 n<=0 直接 break →网络任务永久退出
                // →net_done→解码侧 jitter buffer drained 停播，正是 320/256 偶发掉出/卡顿。
                // 改法：EAGAIN(timeout_ms=1000) 是正常等数据，连续 15 次(15s)无数据也判
                // 断流(对齐 4732 断流看护 15s)；其余 n<=0 视为断流，close→清残留响应→
                // open→fetch_headers 复用同一句柄重连，退避 300ms→2s，总窗口 90s(对齐
                // 4732 断流重试 90s)，成功继续 Push、超窗或 stop 才退出。纯逻辑零新增
                // 连续大块内存；client 所有权仍归本任务、Run() 在 net 退出后统一 cleanup。
                // 【xg110】撤销 xg109 令牌桶限速 + 加「低吞吐看护」主动甩半死连接：
                // 实测(192.168.1.42 /logs/text，AniSonFM(320) plain_http)：PCM24K+ByteRing16K
                // 全命中、空闲堆45K、largest=18432、RSSI-45、PC 同源 curl 稳 31.6KB/s，
                // 但设备 down=162~6122 B/s、up=901~5545 B/s(上行>下行=dup ACK/重传风暴)，
                // 每 15s 一条 `MP3 stream broken(-28679=-ESP_ERR_HTTP_EAGAIN)`→重连+880ms→又卡。
                // 结论：不是堆/缓冲/限速问题，是设备端 TCP 接收在境外突发流下丢包重传、
                // 连接进入「半死」态(零星字节清零 EAGAIN 计数、有效吞吐塌到<5KB/s)。
                // xg109 令牌桶主动 vTaskDelay 让出与「窗口常开、socket 持续排空」相悖，撤销；
                // 读循环回到 xg100 已实测稳 40KB/s 的全速 1024B + Push 背压。
                // 新增低吞吐看护：5s 窗口收 <25KB(<5KB/s，96/128/64kbps 台正常 8~16KB/s
                // 不误伤)即判半死连接，复用 xg108 重连流程主动 close→open 甩掉重传风暴连接，
                // 不再干等 15s EAGAIN + 持续 underrun。纯逻辑零新增连续大块内存。
                static constexpr uint32_t kReconnectWindowMs = 90000;
                static constexpr uint32_t kLowRateWindowMs = 5000;
                static constexpr uint32_t kLowRateMinBytes = 25 * 1024;  // <5KB/s 判半死
                TickType_t drop_start = 0;   // 0=尚未断流
                uint32_t eagain_streak = 0;  // 连续读超时次数(每次 1000ms)
                uint32_t backoff_ms = 300;
                TickType_t rate_win_start = xTaskGetTickCount();
                uint32_t rate_win_bytes = 0;
                uint32_t win_reads = 0, win_eagain = 0;  // 【xg115】5s 心跳诊断计数
                while (!c->stop->load()) {
                    TickType_t now = xTaskGetTickCount();
                    // 低吞吐看护：每 5s 结算一次。真停滞(<5KB/s)则**立刻**转入下方重连段。
                    // 【xg112】drop_start 置位后不再进读分支，直接落到重连段（旧写法
                    // 被 EAGAIN 的 continue 绕过，「force reconnect」从未真重连）。
                    if (!drop_start && (uint32_t)((now - rate_win_start) * portTICK_PERIOD_MS) >= kLowRateWindowMs) {
                        // 【xg115】心跳：无论是否触发重连都打一条，钉死「没数据来(EAGAIN 多)
                        // 还是缓冲满/读循环异常」——ring 水低+eagain 高=链路/窗口塌缩；
                        // ring 满+eagain 少=下游消费不动。与 Diag down= 交叉验证。
                        ESP_LOGI(TAG, "MP3 net 5s: +%u B (%u reads, %u eagain, ring=%u/%u)",
                                 (unsigned)rate_win_bytes, (unsigned)win_reads,
                                 (unsigned)win_eagain, (unsigned)c->ring->size(),
                                 (unsigned)c->ring->capacity());
                        // 【xg118】去掉低吞吐 force reconnect：丢包路径上吞吐天然低(4~5KB/s)，
                        // 重连不改善丢包率反而加 1s 断流间隙。只在 FIN/错误/15s EAGAIN 才重连。
                        rate_win_start = now;
                        rate_win_bytes = 0;
                        win_reads = 0;
                        win_eagain = 0;
                    }
                    if (!drop_start) {
                        int n = esp_http_client_read(c->client, (char*)chunk, 1024);
                        if (n > 0) {
                            rate_win_bytes += (uint32_t)n;
                            win_reads++;
                            eagain_streak = 0;
                            if (!c->ring->Push(chunk, (size_t)n, *c->stop)) break;
                            continue;
                        }
                        if (n == -ESP_ERR_HTTP_EAGAIN) {
                            win_eagain++;
                            // 正常等数据：连续 15 次(15s)一个字节都没来才判断流
                            if (++eagain_streak < 15) continue;
                        }
                        // 到这里：FIN/传输错误，或连续 15s 无数据 → 断流
                        drop_start = xTaskGetTickCount();
                        ESP_LOGW(TAG, "MP3 stream %s (ret=%d), auto-reconnect within %u ms",
                                 n == 0 ? "ended (FIN)" : "broken", n, (unsigned)kReconnectWindowMs);
                    }
                    // 断流/停滞 → 立即重连（不再被 EAGAIN 的 continue 绕过）
                    now = xTaskGetTickCount();
                    if ((uint32_t)((now - drop_start) * portTICK_PERIOD_MS) > kReconnectWindowMs) {
                        ESP_LOGE(TAG, "MP3 reconnect exhausted, give up");
                        break;
                    }
                    esp_http_client_close(c->client);
                    esp_http_client_clear_response_buffer(c->client);
                    esp_err_t err = esp_http_client_open(c->client, 0);
                    if (err == ESP_OK && esp_http_client_fetch_headers(c->client) >= 0 &&
                        esp_http_client_get_status_code(c->client) == 200) {
                        ESP_LOGI(TAG, "MP3 stream reconnected (+%u ms)",
                                 (unsigned)((xTaskGetTickCount() - drop_start) * portTICK_PERIOD_MS));
                        drop_start = 0;
                        eagain_streak = 0;
                        backoff_ms = 300;
                        rate_win_start = xTaskGetTickCount();
                        rate_win_bytes = 0;
                        continue;  // 重连成功，回到循环顶读新流
                    }
                    // 【xg112】以前失败是静默的，无法区分 DNS 慢/TCP 连不上/状态码非 200
                    ESP_LOGW(TAG, "MP3 reconnect failed (err=%d), retry in %u ms",
                             (int)err, (unsigned)backoff_ms);
                    esp_http_client_close(c->client);
                    vTaskDelay(pdMS_TO_TICKS(backoff_ms));
                    if (backoff_ms < 2000) backoff_ms = std::min<uint32_t>(backoff_ms + 300, 2000);
                }
                heap_caps_free(chunk);
            } else {
                ESP_LOGW(TAG, "No heap for MP3 net 1KB chunk");
            }
            c->done->store(true);
            c->ring->Wake();
            if (c->done_sem) xSemaphoreGive(c->done_sem);
            delete c;
            vTaskDelete(nullptr);
        // 【xg103】radio_net 优先级 7→6，回退 xg101 的提权：
        // 三份 320 日志交叉隔离——xg100(radio_net=6) down=40446/40392 稳 40KB/s；
        // xg101、xg102 唯一保留的网络差异是 radio_net=7，两份 down 分别塌到 1.6KB/s
        // 与 3~35KB/s 剧振(均值~15KB/s)，而 xg102 的 largest=29696 全程稳定、PC 侧同源
        // 实测 41.1KB/s 稳定，排除内存/源站/链路。C3 单核上 radio_net=7 高于解码
        // radio_play=6，收包任务抢占解码→ByteRing 掏空慢、长期满→背压→TCP 窗口归零
        // 时间变长→平均吞吐塌缩→PCM 缓冲反复见底→持续 underrun/噗噗声。
        // 回退到 6 与解码同级，精确复现 xg100 已验证 40KB/s 稳定档。
        }, "radio_net", 4096, net_ctx, 6, &net_task) != pdPASS) {
        delete net_ctx;
        if (net_done_sem) vSemaphoreDelete(net_done_sem);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        close_dec();
        ESP_LOGE(TAG, "Cannot create radio_net task");
        return;
    }

    // Helix decoder 要求帧边界输入：自己做 MP3 帧头同步，攒够完整一帧喂 helix_mp3_dec_decode。
    // pos 偏移记账，攒到 8KB 才一次性 compact（摊销 memmove），每帧无前缀搬移。
    // 【xg94】帧同步缓冲预分配回退 12→8KB(xg92 稳定档)：与 PCM/ByteRing 同属连续堆，
    // 给 TLS 动态 RX 16749B 让路（详见 ByteRing xg94 注释）。仍按 largest_now 自适应封顶。
    std::vector<uint8_t> stream;
    {
        size_t largest_now = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        size_t want = largest_now > 1024 ? std::min((size_t)8 * 1024, largest_now - 1024) : 0;
        if (want >= 1024) stream.reserve(want);
    }
    std::unique_ptr<uint8_t, void (*)(void*)> chunk(
        static_cast<uint8_t*>(heap_caps_malloc(1024, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        [](void* p) { heap_caps_free(p); });
    if (!chunk) {
        ESP_LOGW(TAG, "No heap for MP3 1KB chunk, abort stream");
        net_stop.store(true);
        ring.Wake();
        if (net_task) {
            if (xSemaphoreTake(net_done_sem, pdMS_TO_TICKS(2500)) != pdTRUE) {
                vTaskDelete(net_task);
            }
        }
        if (net_done_sem) vSemaphoreDelete(net_done_sem);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        close_dec();
        return;
    }
    size_t pos = 0;  // 已消费前缀字节数
    uint32_t frames = 0;
    uint32_t decode_errs = 0;  // 解码失败节流计数
    std::vector<int16_t> frame;  // 复用帧输出缓冲（output 内可能换底，扩容有 largest 兜底）
    {
        size_t largest_now = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        size_t want = largest_now > 1024 ? std::min((size_t)2304, largest_now - 1024) : 0;
        if (want >= 128) frame.reserve(want);
    }
    while (!is_stopped()) {
        size_t got = ring.Pop(chunk.get(), 1024, net_done);
        if (got == 0) {
            if (net_done.load()) break;
            continue;
        }
        // OOM 防御：碎片化堆上 vector 扩容 new 失败会直接 abort（项目关闭了异常）。
        size_t need = stream.size() + got;
        if (need > stream.capacity()) {
            if (pos > 0) {
                stream.erase(stream.begin(), stream.begin() + pos);
                pos = 0;
                need = stream.size() + got;
            }
            if (need > stream.capacity() &&
                heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < need) {
                size_t keep = std::max((size_t)8 * 1024, stream.capacity() - got);
                size_t pending = stream.size();
                if (pending > keep) {
                    stream.erase(stream.begin(), stream.begin() + (pending - keep));
                    ESP_LOGW(TAG, "Heap fragmented: drop %u bytes, continue streaming",
                             (unsigned)(pending - keep));
                } else {
                    vTaskDelay(pdMS_TO_TICKS(20));
                    continue;
                }
            }
        }
        stream.insert(stream.end(), chunk.get(), chunk.get() + got);

        // 帧同步 + 逐帧解码：跳过 ID3/无效字节，找到合法 Layer III 帧头并攒够整帧。
        while (pos + 4 <= stream.size() && !is_stopped()) {
            Mp3FrameHeader hdr;
            if (!ParseMp3FrameHeader(stream.data() + pos, hdr)) {
                ++pos;  // 非同步字，滑一字节继续搜
                continue;
            }
            if (pos + hdr.frame_len > stream.size()) break;  // 帧不完整，等下一块网络数据
            // 下一帧头一致性校验（防伪同步）：至少要多留 4 字节才能确认帧链。
            // 校验失败仅当「已能确认下一帧不是合法同格式帧」才判伪同步；数据还不足以
            // 看到下一帧头时先按当前帧试解，避免流尾/首包卡住。
            size_t next_pos = pos + hdr.frame_len;
            if (next_pos + 4 <= stream.size()) {
                Mp3FrameHeader next_hdr;
                if (!ParseMp3FrameHeader(stream.data() + next_pos, next_hdr) ||
                    next_hdr.version != hdr.version || next_hdr.sr_index != hdr.sr_index) {
                    ++pos;  // 伪同步，滑一字节
                    continue;
                }
            }

            esp_audio_dec_in_raw_t raw = {};
            raw.buffer = stream.data() + pos;
            raw.len = hdr.frame_len;
            esp_audio_dec_out_frame_t out_frame = {};
            out_frame.buffer = pcm.get();
            out_frame.len = kPcmBytes;
            esp_audio_dec_info_t info = {};
            esp_audio_err_t ret = helix_mp3_dec_decode(decoder, &raw, &out_frame, &info);
            // 解码成功按实际消费推进；失败时只滑一字节重新同步，避免伪同步帧
            // 一次吃掉整帧长度、错过真正的同步字。
            if (ret == ESP_AUDIO_ERR_OK) {
                size_t consumed = raw.consumed ? raw.consumed : hdr.frame_len;
                pos += consumed ? consumed : hdr.frame_len;
            } else {
                ++pos;
            }

            if (ret == ESP_AUDIO_ERR_OK && out_frame.decoded_size >= sizeof(int16_t)) {
                size_t samples = out_frame.decoded_size / sizeof(int16_t);
                // 与 xg85 相同兜底：output() 内可能 move 换掉 frame 底层缓冲，
                // 扩容前预检最大连续块，不足则丢本帧继续播，绝不 abort。
                const size_t need_frame = samples * sizeof(int16_t);
                if (need_frame > frame.capacity() &&
                    heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < need_frame + 512) {
                    if (frames % 50 == 0) {
                        ESP_LOGW(TAG, "Drop MP3 frame: low largest block (need=%u, frames=%u)",
                                 (unsigned)need_frame, (unsigned)frames);
                    }
                    ++frames;
                    continue;
                }
                frame.assign(reinterpret_cast<int16_t*>(pcm.get()),
                             reinterpret_cast<int16_t*>(pcm.get()) + samples);
                if (frames == 0) {
                    ESP_LOGI(TAG, "MP3 first frame (helix mp3): %lu Hz, %u ch, %lu kbps, %u samples",
                             (unsigned long)info.sample_rate, (unsigned)info.channel,
                             (unsigned long)(info.bitrate / 1000), (unsigned)samples);
                }
                ++frames;
                output(frame, info);
            } else if (ret != ESP_AUDIO_ERR_OK && ++decode_errs % 50 == 1) {
                ESP_LOGW(TAG, "Helix MP3 decode failed: %d (errs=%u, frames=%u)",
                         (int)ret, (unsigned)decode_errs, (unsigned)frames);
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

    // 通知网络任务退出并等待其自然结束（与 xg82~88 同构，绝不二次 vTaskDelete）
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
    close_dec();

    ESP_LOGI(TAG, "MP3 decoded %u frames (helix mp3)", frames);
}
