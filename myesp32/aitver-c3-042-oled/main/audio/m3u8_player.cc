#include "m3u8_player.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <esp_audio_dec.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include "helix_aac_dec.h"
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "M3u8Player"

// 由 radio_player.cc 提供：当前播放代次是否已被切台/停止
extern bool RadioPlayer_IsStopped(unsigned gen);

namespace {
constexpr size_t kMaxPlaylist = 16384;

// 【xg31】Helix AAC-LC 低内存解码器缓存（仅 C3 无 PSRAM 路径使用）：
// 替代 esp_audio_codec 的 voaac（51.2KB 连续内存）后，Helix 状态仅 ~20.7KB，
// 不再需要 xg29 的「趁堆连续提前占块」绕法；保留 PrimeAacDecoder 接口语义不变，
// 仍在 EnterRadioMode 刚释放完 Opus/WakeNet 时预开解码器供 Run 复用，进一步抗碎片。
std::mutex g_aac_cache_mutex;
esp_audio_dec_handle_t g_primed_aac_decoder = nullptr;

void OpenAacDecoderOnce(esp_audio_dec_handle_t* out) {
    *out = nullptr;
    if (helix_aac_dec_open(out) != ESP_AUDIO_ERR_OK) *out = nullptr;
}
}  // namespace

void M3u8Player::PrimeAacDecoder() {
    std::lock_guard<std::mutex> lk(g_aac_cache_mutex);
    if (g_primed_aac_decoder) return;
    esp_audio_dec_handle_t decoder = nullptr;
    OpenAacDecoderOnce(&decoder);
    if (decoder) {
        g_primed_aac_decoder = decoder;
        ESP_LOGI(TAG, "Primed AAC decoder (free=%u, largest=%u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    } else {
        ESP_LOGW(TAG, "Prime AAC decoder failed (free=%u, largest=%u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
}

void M3u8Player::ReleaseAacDecoder() {
    std::lock_guard<std::mutex> lk(g_aac_cache_mutex);
    if (g_primed_aac_decoder) {
        helix_aac_dec_close(g_primed_aac_decoder);
        g_primed_aac_decoder = nullptr;
        ESP_LOGI(TAG, "Released primed AAC decoder");
    }
}

namespace {

std::string Trim(std::string value) {
    auto first = std::find_if_not(value.begin(), value.end(), [](unsigned char c) { return std::isspace(c); });
    auto last = std::find_if_not(value.rbegin(), value.rend(), [](unsigned char c) { return std::isspace(c); }).base();
    return first < last ? std::string(first, last) : std::string();
}

std::string ResolveUrl(const std::string& base, const std::string& ref) {
    // 【xg13】相对分片按“播放列表所在目录”解析，不能退回站点根目录。
    // 原实现用 rfind('/', path_start)，pos 含 path_start 本身 → 永远命中主机后第一个 '/'，
    // 把 http://ngcdn001.cnr.cn/live/zgzs/index.m3u8 + 428547.ts 解析成
    // http://ngcdn001.cnr.cn/428547.ts → 404。正确结果应为 .../live/zgzs/428547.ts。
    if (ref.rfind("http://", 0) == 0 || ref.rfind("https://", 0) == 0) return ref;
    auto scheme = base.find("://");
    if (scheme == std::string::npos) return ref;
    auto host_start = scheme + 3;
    auto base_end = base.find_first_of("?#", host_start);
    std::string clean = base_end == std::string::npos ? base : base.substr(0, base_end);
    auto path_start = clean.find('/', host_start);
    std::string origin = path_start == std::string::npos ? clean : clean.substr(0, path_start);
    if (!ref.empty() && ref[0] == '/') return origin + ref;
    if (path_start == std::string::npos) return origin + "/" + ref;
    auto slash = clean.rfind('/');
    return clean.substr(0, slash + 1) + ref;
}

// 解析 m3u8 文本：媒体序号、目标时长、分片引用列表
struct PlaylistInfo {
    long long media_sequence = -1;  // -1 表示播放列表未声明 #EXT-X-MEDIA-SEQUENCE
    int target_duration = 0;
    std::vector<std::string> refs;
};

bool ParsePlaylist(const std::vector<uint8_t>& bytes, PlaylistInfo& info) {
    info = PlaylistInfo{};
    std::string text(bytes.begin(), bytes.end());
    if (text.compare(0, 7, "#EXTM3U") != 0) return false;
    constexpr char kMediaSeq[] = "#EXT-X-MEDIA-SEQUENCE:";
    constexpr char kTargetDur[] = "#EXT-X-TARGETDURATION:";
    size_t pos = 0;
    while (pos < text.size()) {
        auto end = text.find('\n', pos);
        std::string line = Trim(text.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
        pos = end == std::string::npos ? text.size() : end + 1;
        if (line.empty()) continue;
        if (line[0] == '#') {
            if (line.compare(0, sizeof(kMediaSeq) - 1, kMediaSeq) == 0) {
                info.media_sequence = strtoll(line.c_str() + sizeof(kMediaSeq) - 1, nullptr, 10);
            } else if (line.compare(0, sizeof(kTargetDur) - 1, kTargetDur) == 0) {
                info.target_duration = atoi(line.c_str() + sizeof(kTargetDur) - 1);
            }
            continue;
        }
        info.refs.push_back(line);
    }
    return !info.refs.empty();
}

bool FetchPlaylist(const std::string& url, std::vector<uint8_t>& data) {
    data.clear();
    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.crt_bundle_attach = esp_crt_bundle_attach;  // 【xg74】HTTPS 根证书包
    // 【xg46】建连/读超时 1000→3000ms：实测 57216ms 出现 esp-tls [sock=53] select() timeout
    // （0x8006 ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT）→ open=28674（0x7002 ESP_ERR_HTTP_CONNECT），
    // 1s 在弱网/源站抖动时太短，连续 3 次即判死。放宽到 3s 抗抖动，配合外层退避重试自动续播。
    config.timeout_ms = 3000;
    config.buffer_size = 2048;  // 播放列表是短文本，2KB 缓冲省堆
    config.user_agent = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return false;
    // 【xg44】借鉴 4732(R739)：显式 Connection: close，避免源站 keep-alive 状态机
    // 把连接挂起/拖成空体，配合 xg43 熔断双保险；每请求全新连接，header 零堆开销。
    esp_http_client_set_header(client, "Connection", "close");
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "FetchPlaylist: open=%d url=%s", (int)err, url.c_str());
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }
    if (esp_http_client_fetch_headers(client) < 0) {
        ESP_LOGW(TAG, "FetchPlaylist: fetch_headers failed url=%s", url.c_str());
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }
    std::vector<uint8_t> chunk(1024);
    while (true) {
        int n = esp_http_client_read(client, reinterpret_cast<char*>(chunk.data()), chunk.size());
        if (n == -ESP_ERR_HTTP_EAGAIN) continue;  // 临时无数据，可重试（官方语义）
        if (n <= 0) break;
        if (data.size() + (size_t)n > kMaxPlaylist) break;
        data.insert(data.end(), chunk.begin(), chunk.begin() + n);
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return !data.empty();
}

bool SelectSegment(const std::string& playlist_url, std::string& segment_url) {
    std::vector<uint8_t> bytes;
    if (!FetchPlaylist(playlist_url, bytes)) return false;
    std::string text(bytes.begin(), bytes.end());
    if (text.compare(0, 7, "#EXTM3U") != 0) {
        ESP_LOGE(TAG, "Not an m3u8 playlist");
        return false;
    }
    std::vector<std::string> refs;
    size_t pos = 0;
    while (pos < text.size()) {
        auto end = text.find('\n', pos);
        std::string line = Trim(text.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
        pos = end == std::string::npos ? text.size() : end + 1;
        if (line.empty() || line[0] == '#') continue;
        refs.push_back(line);
    }
    if (refs.empty()) return false;
    segment_url = ResolveUrl(playlist_url, refs.back());
    return true;
}

// ---------------------------------------------------------------------------
// 【xg19】短分片 HLS（2 秒/片）预取缓冲
// 旧实现每播完一片才同步拉播放列表 + 下一片：2 秒音频一轮实际耗时 ~2.3s
//（两次 HTTP 建连 + 拉列表）。又总是取 refs.back()（最新一片），轮询每慢
// 0.3s、服务器每 2s 出一片，约每 8 片最新片号就跳 2（整片 2 秒音频被跳过）
// → 每 ~18s 卡一下；每片之间还固定多出 ~0.3s 空档（DMA 仅 60ms 兜不住）。
// 解法：独立低优先级任务提前把后续分片整片下到 PSRAM 环形槽，播放端从槽里
// 解码；下载与播放并行，并按 MEDIA-SEQUENCE 顺序逐片消费，不再跳片。
// 长分片（如中国之声 10s/片 ~250KB，2 槽 500KB 放不进 PSRAM）仍走原同步路径。
// ---------------------------------------------------------------------------

constexpr const char* kRadioUa =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";

enum SlotState : uint8_t { kSlotFree = 0, kSlotReady = 1, kSlotPlaying = 2 };

struct SegmentSlot {
    uint8_t* data = nullptr;
    size_t len = 0;
    size_t cap = 0;
    uint32_t caps = 0;
    std::string url;
    SlotState state = kSlotFree;
};

struct PrefetchContext {
    std::mutex mutex;
    std::condition_variable cv;
    static constexpr int kSlots = 2;  // 1 个在播 + 1 个就绪（约 4s 余量）
    SegmentSlot slots[kSlots];
    int read_idx = 0;
    int write_idx = 0;
    bool done = false;
    std::atomic<bool> stop{false};
};

struct ProducerArgs {
    std::string playlist_url;
    PrefetchContext* ctx;
    unsigned generation;
};

bool IsRadioStopped(unsigned generation) {
    return RadioPlayer_IsStopped(generation);
}

// 槽缓冲优先放 PSRAM（内部 SRAM 仅 ~140KB，两个 53KB 分片放内部太紧）；
// PSRAM 分配失败时退回内部堆。
bool EnsureSlotCapacity(SegmentSlot& slot, size_t need) {
    if (need <= slot.cap) return true;
#ifdef CONFIG_SPIRAM
    size_t cap = slot.cap ? slot.cap : 65536;
#else
    // 【C3 适配】无 PSRAM，内部堆紧张，初始槽降到 32KB 并按需增长
    size_t cap = slot.cap ? slot.cap : 32768;
#endif
    while (cap < need) cap += cap / 2;
    if (!slot.data) {
        slot.caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        uint8_t* p = (uint8_t*)heap_caps_malloc(cap, slot.caps);
        if (!p) {
            slot.caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
            p = (uint8_t*)heap_caps_malloc(cap, slot.caps);
        }
        if (!p) return false;
        slot.data = p;
        slot.cap = cap;
        return true;
    }
    uint8_t* p = (uint8_t*)heap_caps_realloc(slot.data, cap, slot.caps);
    if (!p) return false;
    slot.data = p;
    slot.cap = cap;
    return true;
}

bool DownloadSegment(const std::string& seg_url, SegmentSlot& slot,
                     const PrefetchContext& ctx, unsigned generation) {
    esp_http_client_config_t config = {};
    config.url = seg_url.c_str();
    config.crt_bundle_attach = esp_crt_bundle_attach;  // 【xg74】HTTPS 根证书包
    config.timeout_ms = 3000;  // 【xg46】同 FetchPlaylist，1000→3000ms 抗弱网抖动
    config.buffer_size = 2048;
    config.user_agent = kRadioUa;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return false;
    // 【xg44】显式 Connection: close（同 FetchPlaylist，防源站 keep-alive 挂起）
    esp_http_client_set_header(client, "Connection", "close");
    if (esp_http_client_open(client, 0) != ESP_OK) {
        esp_http_client_cleanup(client);
        return false;
    }
    if (esp_http_client_fetch_headers(client) < 0) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }
    slot.len = 0;
    bool ok = false;
    while (!ctx.stop.load() && !IsRadioStopped(generation)) {
        if (!EnsureSlotCapacity(slot, slot.len + 4096)) break;
        int n = esp_http_client_read(client, (char*)slot.data + slot.len, slot.cap - slot.len);
        if (n == -ESP_ERR_HTTP_EAGAIN) continue;  // 临时无数据，可重试（官方语义）
        if (n <= 0) { ok = slot.len > 0; break; }
        slot.len += (size_t)n;
        if (slot.len > 512 * 1024) {  // 异常超大响应保护
            ESP_LOGW(TAG, "Segment too large (>512KB): %s", seg_url.c_str());
            slot.len = 0;
            break;
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return ok && slot.len > 0 && !ctx.stop.load() && !IsRadioStopped(generation);
}

void PrefetchProducerTask(void* param) {
    ProducerArgs* args = static_cast<ProducerArgs*>(param);
    std::string playlist_url = args->playlist_url;
    PrefetchContext* ctx = args->ctx;
    unsigned generation = args->generation;
    delete args;

    long long last_seq = -1;
    std::string last_url;
    int fail_count = 0;

    while (!ctx->stop.load() && !IsRadioStopped(generation)) {
        std::vector<uint8_t> bytes;
        PlaylistInfo pl;
        if (!FetchPlaylist(playlist_url, bytes) || !ParsePlaylist(bytes, pl)) {
            vTaskDelay(pdMS_TO_TICKS(300));
            continue;
        }
        const bool seq_mode = pl.media_sequence >= 0;
        std::vector<std::string> urls;
        urls.reserve(pl.refs.size());
        for (const auto& ref : pl.refs) urls.push_back(ResolveUrl(playlist_url, ref));
        if (urls.empty()) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        int pick = -1;
        long long pick_seq = -1;
        if (seq_mode) {
            if (last_seq < 0) {
                // 起播落后直播边缘 2 片：窗口里后两片已就绪，能立刻填满预取槽，
                // 避免起播后第一片还得等服务器出新片。
                size_t start = urls.size() > 2 ? urls.size() - 3 : 0;
                pick = (int)start;
                pick_seq = pl.media_sequence + pick;
            } else {
                for (size_t i = 0; i < urls.size(); ++i) {
                    long long seq = pl.media_sequence + (long long)i;
                    if (seq > last_seq) {
                        pick = (int)i;
                        pick_seq = seq;
                        break;
                    }
                }
            }
        } else if (last_url.empty()) {
            pick = urls.size() > 2 ? (int)urls.size() - 3 : 0;
        } else {
            auto it = std::find(urls.begin(), urls.end(), last_url);
            if (it != urls.end()) {
                size_t idx = (size_t)(it - urls.begin());
                if (idx + 1 < urls.size()) pick = (int)(idx + 1);
            } else {
                pick = (int)urls.size() - 1;  // 上一片已滑出窗口，退回最新片
            }
        }
        if (pick < 0) {
            // 已追到最新片，等服务器生成下一片
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        // 等空槽（预取已满时播放端每 2s 消费一片才会空出来）
        bool got_slot = false;
        {
            std::unique_lock<std::mutex> lk(ctx->mutex);
            while (!ctx->stop.load() && !IsRadioStopped(generation)) {
                if (ctx->slots[ctx->write_idx].state == kSlotFree) {
                    got_slot = true;
                    break;
                }
                ctx->cv.wait_for(lk, std::chrono::milliseconds(100));
            }
        }
        if (!got_slot) break;

        int slot_idx = ctx->write_idx;
        SegmentSlot& slot = ctx->slots[slot_idx];
        std::string seg_url = urls[pick];
        if (!DownloadSegment(seg_url, slot, *ctx, generation)) {
            if (++fail_count >= 3) {
                ESP_LOGW(TAG, "Skip segment after 3 failed downloads: %s", seg_url.c_str());
                fail_count = 0;
                if (seq_mode) {
                    last_seq = pick_seq;
                } else {
                    last_url = seg_url;
                }
            }
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        fail_count = 0;
        {
            std::lock_guard<std::mutex> lk(ctx->mutex);
            slot.url = seg_url;
            slot.state = kSlotReady;
            ctx->write_idx = (ctx->write_idx + 1) % PrefetchContext::kSlots;
        }
        if (seq_mode) last_seq = pick_seq;
        last_url = seg_url;
        ESP_LOGI(TAG, "Selected segment: %s", seg_url.c_str());
        ctx->cv.notify_all();
    }

    {
        std::lock_guard<std::mutex> lk(ctx->mutex);
        ctx->done = true;
    }
    ctx->cv.notify_all();
    vTaskDelete(nullptr);
}

// 流式 TS 解码器：HTTP 响应增量读取，188 字节 TS 包边到边解析，
// 抽 AAC PES → 拆 ADTS 帧 → 喂解码器。不缓存整篇分片，PES 累积上限 12KB。
// 参考 trip5/ehRadio I2S_Audio 无 PSRAM 降级方案（processWebStreamTS + ts_parsePacket）。
// 【xg19】读数据抽象为 read 回调：HTTP 实时流与预取内存分片共用同一套 TS 解析。
// 【xg49】Helix AAC-LC 单帧最大输出 = 1024 samples * 2ch = 2048 int16（4096B），
// 原 pcm(8192)=16KB 连续堆是 4 倍冗余；进电台瞬间堆碎片（实测 largest 曾掉破 16KB）
// 导致 std::vector<int16_t> 分配失败抛 std::bad_alloc → __wrap___cxa_allocate_exception
// abort（addr2line 定位 m3u8_player.cc:445）。降到 4096 int16=8KB，留 2 倍余量，
// 连续块门槛砍半，规避 C3 无 PSRAM 的堆碎片 bad_alloc。
constexpr size_t kPcmBufSamples = 4096;
template <typename ReadFn>
void DecodeTsStream(const uint8_t* prefix, int prefix_len, ReadFn read,
                    esp_audio_dec_handle_t decoder,
                    const std::function<void(std::vector<int16_t>&,
                                           const esp_audio_dec_info_t&)>& output,
                    const std::function<bool()>& is_stopped) {
    uint16_t aac_pid = 0x1FFF;
    uint16_t pmt_pid = 0x1FFF;
    bool pmt_parsed = false;
    // 【xg81】播放期按需堆分配，退出 DecodeTsStream 即归还；待机不占 BSS DRAM。
    // 电台模式已释放 WakeNet/Opus/input/output（free~101KB/largest~27648），4KB 稳拿；
    // 唯一例外是极端碎片下拿不到，判空即退出本片、外层重拉清单，绝不 abort。
    uint8_t ts_packet[188];  // 188B 栈上即可，无需 static BSS
    int ts_ptr = 0;
    std::vector<uint8_t> pes;
    // 复用解码输出缓冲：旧写法每 ADTS 帧 new/free 一个 16KB vector（~21 帧/秒）
    // 【xg49】降到 kPcmBufSamples=4096（8KB），规避堆碎片时 bad_alloc abort
    std::vector<int16_t> pcm(kPcmBufSamples);
    // 【关键】pes_pos 必须声明在 lambda 外：它是跨 TS 包的消费进度，
    // 放 lambda 内会每次调用清零，导致重复解码同一批帧（音频重复/杂音）
    size_t pes_pos = 0;
    bool logged_format = false;

    auto decode_adts = [&]() {
        while (pes_pos + 7 <= pes.size()) {
            // 【xg15】无声音根因：PUSI 包载荷开头是 PES 头（00 00 01 c0 …），
            // 原实现只认同步字、遇到非 0xFF 就 break 且永不清掉，pes_pos 永远卡在
            // PES 头 → 一帧都不解码（日志仍只有 Streaming，无任何解码报错）。
            // 现在先向后扫描同步字（0xFF 0xF?）并丢弃前面的垃圾/PES 残留。
            if (pes[pes_pos] != 0xFF || (pes[pes_pos + 1] & 0xF6) != 0xF0) {
                size_t next = pes_pos + 1;
                while (next + 1 < pes.size() &&
                       !(pes[next] == 0xFF && (pes[next + 1] & 0xF6) == 0xF0)) {
                    ++next;
                }
                pes_pos = std::min(next, pes.size());
                continue;
            }
            size_t frame_len = ((size_t)(pes[pes_pos + 3] & 0x03) << 11) |
                               ((size_t)pes[pes_pos + 4] << 3) | (pes[pes_pos + 5] >> 5);
            if (frame_len < 7) { ++pes_pos; continue; }  // 伪同步字，跳过继续找
            if (pes_pos + frame_len > pes.size()) break;
            esp_audio_dec_in_raw_t raw = {};
            raw.buffer = const_cast<uint8_t*>(pes.data() + pes_pos);
            raw.len = frame_len;
            esp_audio_dec_out_frame_t frame = {};
            frame.buffer = (uint8_t*)pcm.data();
            frame.len = kPcmBufSamples * sizeof(int16_t);  // 常量满容量，resize 只收缩
            esp_audio_dec_info_t info = {};
            esp_audio_err_t ret = helix_aac_dec_process(decoder, &raw, &frame);
            if (ret == ESP_AUDIO_ERR_OK) helix_aac_dec_get_info(decoder, &info);
            if (ret != ESP_AUDIO_ERR_OK) { ESP_LOGW(TAG, "AAC decode failed: %d", ret); break; }
            size_t decoded = frame.decoded_size / sizeof(int16_t);
            if (decoded > 0) {
                if (!logged_format) {
                    logged_format = true;
                    ESP_LOGI(TAG, "AAC decode ok: %u Hz, %u ch, first pcm=%u samples",
                             (unsigned)info.sample_rate, (unsigned)info.channel, (unsigned)decoded);
                }
                pcm.resize(decoded);
                output(pcm, info);
                pcm.resize(kPcmBufSamples);  // 恢复尺寸复用（容量不变，无分配）
            }
            pes_pos += frame_len;
        }
        // compact：已消费前缀攒够 6KB，或未消费数据超 12KB 上限时一次清掉
        //（摊销 memmove；erase 后 pes_pos 归零，保持消费进度与缓冲起点对齐）
        size_t pending = pes.size() - pes_pos;
        if (pes_pos >= 6144 || (pes_pos > 0 && pending > 12288)) {
            pes.erase(pes.begin(), pes.begin() + pes_pos);
            pes_pos = 0;
        }
        // 兜底：pes_pos==0（无同步字垃圾）导致超限时截断尾部
        if (pes.size() - pes_pos > 12288) {
            pes.erase(pes.begin() + pes_pos, pes.begin() + pes_pos + (pes.size() - pes_pos - 12288));
        }
    };

    auto process_packet = [&](const uint8_t* p) {
        if (p[0] != 0x47) return;
        uint16_t pid = ((p[1] & 0x1F) << 8) | p[2];
        bool pusi = (p[1] & 0x40) != 0;
        int afc = (p[3] >> 4) & 0x03;
        int payload_start = 4;
        if (afc & 0x02) { int af_len = p[4]; payload_start = 5 + af_len; }
        if (payload_start >= 188) return;
        if (pid == 0 && pusi && pmt_pid == 0x1FFF) {
            int ss = payload_start + 1;
            if (ss + 12 > 188) return;
            int section_len = ((p[ss + 1] & 0x0F) << 8) | p[ss + 2];
            int section_end = std::min(ss + 3 + section_len, 188);
            // 【xg18】PAT 段末尾 4 字节是 CRC，不能当条目解析！
            // 旧循环无 break 且把 CRC 算进范围：唯一一条目 0x1001 被 CRC
            // 误读覆盖成 0x1905 → 真 PMT 包永远匹配不上 → aac_pid 恒 0x1FFF
            // → 一帧不解码（xg15 之后依然无声且无解码日志的真因）。
            int entries_end = section_end - 4;
            for (int i = ss + 8; i + 4 <= entries_end; i += 4) {
                uint16_t program = ((uint16_t)p[i] << 8) | p[i + 1];
                if (program == 0) continue;  // program 0 是 NIT，不是 PMT
                pmt_pid = ((p[i + 2] & 0x1F) << 8) | p[i + 3];
                break;  // 取第一个节目
            }
            return;
        }
        if (pid == pmt_pid && pusi && !pmt_parsed) {
            int ss = payload_start + 1;
            if (ss + 12 > 188) return;
            int section_len = ((p[ss + 1] & 0x0F) << 8) | p[ss + 2];
            int section_end = std::min(ss + 3 + section_len, 188);
            int entries_end = section_end - 4;  // 排除 4 字节 CRC
            int i = ss + 12;
            uint16_t info_len = ((p[ss + 10] << 8) | p[ss + 11]) & 0x0FFF;
            i += info_len;
            for (; i + 5 <= entries_end;) {
                uint8_t type = p[i];
                uint16_t es_pid = ((p[i + 1] & 0x1F) << 8) | p[i + 2];
                uint16_t es_info = ((p[i + 3] << 8) | p[i + 4]) & 0x0FFF;
                if (type == 0x0F) { aac_pid = es_pid; break; }
                i += 5 + es_info;
            }
            pmt_parsed = true;
            return;
        }
        if (pid == aac_pid && aac_pid != 0x1FFF && payload_start < 188) {
            // 【xg15】PUSI 包载荷以 PES 头开头：00 00 01 <stream_id> <len2>
            // <flags2> <hdr_len> + 可选头（PTS 等）。跳过 9 + hdr_len 字节只留 ES，
            // 否则 ADTS 同步字前面永远挡着 PES 头，解码器一帧都吃不到 → 无声。
            int es_start = payload_start;
            if (pusi && es_start + 9 <= 188 &&
                p[es_start] == 0x00 && p[es_start + 1] == 0x00 && p[es_start + 2] == 0x01) {
                es_start += 9 + p[es_start + 8];
            }
            if (es_start >= 188) return;
            // OOM 防御：同 mp3/m4a——碎片化堆上 insert 扩容失败直接 abort
            //（无日志）。扩容前预检最大连续块，拿不出先压缩已消费前缀，
            // 仍不够丢数据降级续播：宁可掉一段音频，不炸机。
            size_t pkt_len = 188 - es_start;
            size_t need = pes.size() + pkt_len;
            if (need > pes.capacity()) {
                if (pes_pos > 0) {
                    pes.erase(pes.begin(), pes.begin() + pes_pos);
                    pes_pos = 0;
                    need = pes.size() + pkt_len;
                }
                if (need > pes.capacity() &&
                    heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < need) {
                    size_t keep = std::max((size_t)12288, pes.capacity() - pkt_len);
                    size_t pending = pes.size();  // pes_pos 已归零
                    if (pending > keep) {
                        pes.erase(pes.begin(), pes.begin() + (pending - keep));
                        ESP_LOGW(TAG, "Heap fragmented: drop %u bytes, continue streaming",
                                 (unsigned)(pending - keep));
                    } else {
                        vTaskDelay(pdMS_TO_TICKS(20));
                        return;  // 本包不入缓冲，下个包继续
                    }
                }
            }
            pes.insert(pes.end(), p + es_start, p + 188);
            decode_adts();
        }
    };

    auto feed = [&](const uint8_t* data, int len) {
        int pos = 0;
        while (pos < len) {
            int space = 188 - ts_ptr;
            int take = std::min(space, len - pos);
            memcpy(ts_packet + ts_ptr, data + pos, take);
            ts_ptr += take;
            pos += take;
            if (ts_ptr < 188) continue;
            ts_ptr = 0;
            process_packet(ts_packet);
        }
    };

    feed(prefix, prefix_len);
    // 【xg63】4KB 读缓冲与 sconfig.buffer_size=4096 对齐，减少 lwIP recv 调用开销。
    // 【xg81】从 static BSS 改为播放期按需堆分配：待机（小智模式）时这 4KB 归还堆池，
    // 抬升 largest 治浏览器 IP 打不开；进电台后 WakeNet/Opus 已释放，堆充足，退出即 free。
    std::unique_ptr<uint8_t, void (*)(void*)> chunk(
        static_cast<uint8_t*>(heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        [](void* p) { heap_caps_free(p); });
    if (!chunk) {
        ESP_LOGW(TAG, "No heap for 4KB TS chunk, stop this segment");
        decode_adts();
        return;
    }
    while (!is_stopped()) {
        int n = read(chunk.get(), 4096);
        if (n <= 0) break;
        feed(chunk.get(), n);
    }
    decode_adts();
}
} // namespace

void M3u8Player::Run(const std::string& url,
                     const std::function<void(std::vector<int16_t>&,
                                              const esp_audio_dec_info_t&)>& output,
                     unsigned generation) {
    auto is_stopped = [generation]() -> bool {
        extern bool RadioPlayer_IsStopped(unsigned gen);
        return RadioPlayer_IsStopped(generation);
    };

    // 【xg31】优先复用 EnterRadioMode 预开的 Helix AAC-LC 解码器。
    // Helix 状态仅 ~20.7KB，不再需要 voaac 的 52KB 连续块预检；保留预开进一步抗碎片。
    esp_audio_dec_handle_t decoder = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_aac_cache_mutex);
        decoder = g_primed_aac_decoder;
        g_primed_aac_decoder = nullptr;  // 所有权移交本次 Run，末尾 helix_aac_dec_close 统一释放
    }
    if (decoder) {
        ESP_LOGI(TAG, "Reuse primed Helix AAC decoder");
    } else {
        // Helix AAC-LC 解码器：~20.7KB 状态，无需 52KB 预检；失败时打印堆诊断重试。
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (helix_aac_dec_open(&decoder) == ESP_AUDIO_ERR_OK && decoder) break;
            decoder = nullptr;
            if (attempt == 2 || is_stopped()) break;
            ESP_LOGW(TAG, "Cannot open Helix AAC decoder (attempt %d/3), free=%u largest=%u, retry in 800ms",
                     attempt + 1,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
            vTaskDelay(pdMS_TO_TICKS(800));
        }
        if (!decoder) {
            ESP_LOGE(TAG, "Cannot open Helix AAC decoder, free=%u largest=%u",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
            return;
        }
    }

    // 【xg19】短分片（TARGETDURATION ≤ 4s，典型 2s/片）走预取环形槽路径：
    // 后台任务按 MEDIA-SEQUENCE 顺序提前下载，播放端从内存解码，消除每片
    // ~0.3s 同步拉流空档与每 ~18s 跳一片的卡顿。长分片（如 10s/片）继续用
    // 原同步流式路径（单槽 250KB+，预取两槽放不进 PSRAM）。
    PlaylistInfo probe_pl;
    {
        std::vector<uint8_t> probe_bytes;
#ifdef CONFIG_SPIRAM
        bool prefetch_mode = FetchPlaylist(url, probe_bytes) && ParsePlaylist(probe_bytes, probe_pl) &&
                             probe_pl.target_duration > 0 && probe_pl.target_duration <= 4;
#else
        // 【xg30】C3 无 PSRAM 强制走同步流式单缓冲，禁用双槽预取：
        // xg29 预开 AAC 解码器成功后独占 51.2KB，剩余 ~51KB 堆被切碎
        // （真机日志 free=51496, largest=7680）。中国之声 target_duration<=4
        // 会走预取路径：2 个分片槽各 32KB + pcm 16KB + pes 12KB 合计 >100KB，
        // 第一片侥幸出声后第二片槽分配失败 → 播几秒即断流。
        // 同步流式路径边下边解、单缓冲，峰值约 30KB，能连续播放直播分片；
        // 代价是每片切换约 0.3s 拉流空档，但换来稳定不断流。
        (void)probe_bytes;
        (void)probe_pl;
        bool prefetch_mode = false;
#endif
        if (prefetch_mode) {
            PrefetchContext* ctx = new PrefetchContext();
            ProducerArgs* args = new ProducerArgs{url, ctx, generation};
            if (xTaskCreate(PrefetchProducerTask, "m3u8_prefetch", 8192, args, 4, nullptr) == pdPASS) {
                while (!is_stopped()) {
                    int idx = -1;
                    const uint8_t* data = nullptr;
                    size_t len = 0;
                    std::string seg_url;
                    {
                        std::unique_lock<std::mutex> lk(ctx->mutex);
                        ctx->cv.wait_for(lk, std::chrono::milliseconds(100), [&] {
                            return ctx->slots[ctx->read_idx].state == kSlotReady || ctx->done;
                        });
                        SegmentSlot& s = ctx->slots[ctx->read_idx];
                        if (s.state != kSlotReady) {
                            if (ctx->done) break;
                            continue;
                        }
                        idx = ctx->read_idx;
                        s.state = kSlotPlaying;
                        data = s.data;
                        len = s.len;
                        seg_url = s.url;
                        ctx->read_idx = (ctx->read_idx + 1) % PrefetchContext::kSlots;
                    }
                    if (len > 0 && data[0] == 0x47) {
                        ESP_LOGI(TAG, "Streaming %s", seg_url.c_str());
                        const uint8_t* ptr = data + 1;
                        size_t remain = len - 1;
                        auto mem_read = [&](uint8_t* buf, size_t n) -> int {
                            if (remain == 0) return 0;
                            size_t take = std::min(n, remain);
                            memcpy(buf, ptr, take);
                            ptr += take;
                            remain -= take;
                            return (int)take;
                        };
                        DecodeTsStream(data, 1, mem_read, decoder, output, is_stopped);
                    } else if (len > 0) {
                        // 短分片里偶见的裸 ADTS 分片（非 TS）
                        ESP_LOGI(TAG, "Streaming %s (raw ADTS)", seg_url.c_str());
                        esp_audio_dec_in_raw_t raw_in = {};
                        raw_in.buffer = const_cast<uint8_t*>(data);
                        raw_in.len = (uint32_t)len;
                        std::vector<int16_t> pcm(kPcmBufSamples);  // 【xg49】8KB 规避堆碎片 bad_alloc
                        esp_audio_dec_out_frame_t frame = {};
                        frame.buffer = (uint8_t*)pcm.data();
                        frame.len = pcm.size() * sizeof(int16_t);
                        esp_audio_dec_info_t info = {};
                        while (raw_in.len > 0 && !is_stopped()) {
                            frame.decoded_size = 0;
                            esp_audio_err_t ret = helix_aac_dec_process(decoder, &raw_in, &frame);
                            if (ret == ESP_AUDIO_ERR_OK) helix_aac_dec_get_info(decoder, &info);
                            if (ret != ESP_AUDIO_ERR_OK || raw_in.consumed == 0) break;
                            pcm.resize(frame.decoded_size / sizeof(int16_t));
                            output(pcm, info);
                            raw_in.buffer += raw_in.consumed;
                            raw_in.len -= raw_in.consumed;
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lk(ctx->mutex);
                        ctx->slots[idx].state = kSlotFree;
                        ctx->slots[idx].url.clear();
                    }
                    ctx->cv.notify_all();
                }
                // 停预取任务并等它退出（HTTP timeout 1s，最多等 5s）
                ctx->stop.store(true);
                ctx->cv.notify_all();
                bool finished = false;
                {
                    std::unique_lock<std::mutex> lk(ctx->mutex);
                    finished = ctx->cv.wait_for(lk, std::chrono::seconds(5), [&] { return ctx->done; });
                }
                if (finished) {
                    for (auto& s : ctx->slots) {
                        if (s.data) heap_caps_free(s.data);
                    }
                    delete ctx;
                } else {
                    // 极端情况（HTTP 卡死）：泄漏上下文而不是释放后仍被任务访问
                    ESP_LOGW(TAG, "Prefetch task stop timeout, context leaked");
                }
                helix_aac_dec_close(decoder);
                return;
            } else {
                delete args;
                delete ctx;
                ESP_LOGW(TAG, "Cannot create prefetch task, fallback to streaming");
            }
        }
    }

    // 【xg46】失败退避自动续播：旧实现连续 3 次失败就 break 退出 M3u8Player::Run，
    // 一次短暂网络抖动（esp-tls select timeout / ESP_ERR_HTTP_CONNECT）即永久静音，
    // 必须手动重新点播才能恢复。改为只要电台未停止(!is_stopped())就退避重试，
    // 退避 2s→4s→6s→8s→10s 封顶，避免高频打源站；网络一恢复即自动续播。
    std::string previous_segment;
    int failures = 0;
    int64_t last_wifi_reconnect_us = 0;
    // 【xg57】数据面存活心跳：每次真正解出一帧 PCM 都刷新。
    // 原 xg50/xg56 看门狗只数「连续 SelectSegment 失败次数」，存在真实漏洞：
    // 假连接期间只要偶发一次拉清单成功就把 failures 清零，而分片下载卡住
    // （Segment stalled）又完全不累加 failures，于是「拉到清单→分片卡死→再拉清单
    // 成功→清零」可以无限循环，实测能卡到二分钟都不触发重连。
    // 改为直接量测「距上次出声多久」，无论卡在拉清单/拉分片/读流哪一环都能兜住。
    int64_t last_audio_us = esp_timer_get_time();
    auto output_alive = [&](std::vector<int16_t>& pcm, const esp_audio_dec_info_t& info) {
        last_audio_us = esp_timer_get_time();
        output(pcm, info);
    };
    constexpr int64_t kReconnectCooldownUs = 60 * 1000000LL;
    constexpr int64_t kNoAudioWatchdogUs = 15000 * 1000LL;  // 连续 15s 无音频输出即判数据面僵死
    auto force_reconnect_if_stalled = [&](const char* reason) {
        int64_t now_us = esp_timer_get_time();
        if (now_us - last_wifi_reconnect_us < kReconnectCooldownUs) return;
        wifi_ap_record_t ap_info;
        // 仅 STA 仍报告 connected（假连接特征）时才强制断线；真断线由 WifiStation 自连
        if (esp_wifi_sta_get_ap_info(&ap_info) != ESP_OK) return;
        ESP_LOGW(TAG, "Network watchdog: STA link stalled (%s), force WiFi reconnect", reason);
        esp_wifi_disconnect();
        last_wifi_reconnect_us = now_us;
        failures = 0;
        last_audio_us = now_us;  // 重连后重新给宽限期，避免冷却刚过又立刻触发
    };
    // 【xg118】缓存清单 refs，不每片都拉：直播清单只在末尾追加，缓存 3 片再刷新
    // 省掉 2/3 的清单 HTTP 请求（每片省 ~100ms 空档）。缓存耗尽或 3 片后刷新。
    std::deque<std::string> url_cache;
    int segments_since_refresh = 0;
    auto refresh_cache = [&]() -> bool {
        std::vector<uint8_t> bytes;
        if (!FetchPlaylist(url, bytes)) return false;
        std::string text(bytes.begin(), bytes.end());
        if (text.compare(0, 7, "#EXTM3U") != 0) return false;
        url_cache.clear();
        size_t pos = 0;
        while (pos < text.size()) {
            auto end = text.find('\n', pos);
            std::string line = Trim(text.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
            pos = end == std::string::npos ? text.size() : end + 1;
            if (!line.empty() && line[0] != '#') {
                url_cache.push_back(ResolveUrl(url, line));
            }
        }
        segments_since_refresh = 0;
        return !url_cache.empty();
    };
    while (!is_stopped()) {
        // 心跳看门狗置于循环顶部：即使某些分支不累加 failures，只要持续无输出就会兜底
        if (esp_timer_get_time() - last_audio_us > kNoAudioWatchdogUs) {
            force_reconnect_if_stalled("no audio output >15s");
        }
        std::string segment;
        if (url_cache.empty() || segments_since_refresh >= 5 || url_cache.size() < 4) {
            if (!refresh_cache()) {
                int backoff_ms = std::min(2000 * (++failures), 10000);
                ESP_LOGW(TAG, "RefreshCache failed (%d), retry in %dms", failures, backoff_ms);
                if (failures >= 3) {
                    force_reconnect_if_stalled("3x RefreshCache failed");
                }
                vTaskDelay(pdMS_TO_TICKS(backoff_ms));
                continue;
            }
            failures = 0;
        }
        if (url_cache.empty()) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        segment = url_cache.front();
        url_cache.pop_front();
        segments_since_refresh++;
        ESP_LOGI(TAG, "Selected segment: %s", segment.c_str());
        // 【xg118】有缓存后不再每片重复拉清单：segment == previous_segment 说明清单
        // 还没追加新片，直接从缓存取下一个即可；缓存耗尽再 refresh_cache。
        if (segment == previous_segment) {
            if (!url_cache.empty()) {
                segment = url_cache.front();
                url_cache.pop_front();
                segments_since_refresh++;
                ESP_LOGI(TAG, "Selected segment (skip dup): %s", segment.c_str());
            } else {
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
        }
        if (segment == previous_segment) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        previous_segment = segment;

        esp_http_client_config_t sconfig = {};
        sconfig.url = segment.c_str();
        sconfig.crt_bundle_attach = esp_crt_bundle_attach;  // 【xg74】HTTPS 根证书包
        sconfig.timeout_ms = 3000;  // 【xg46】同 FetchPlaylist，1000→3000ms 抗弱网抖动
        sconfig.buffer_size = 4096;  // 【xg62】2→4KB：单次 recv 多收、减少 read 次数与 TCP 停顿概率；仅分片下载期临时占用，播电台 heap 42~65KB 充裕
        sconfig.user_agent = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
        esp_http_client_handle_t sclient = esp_http_client_init(&sconfig);
        if (sclient) {
            // 【xg44】显式 Connection: close（同 FetchPlaylist，防源站 keep-alive 挂起）
            esp_http_client_set_header(sclient, "Connection", "close");
        }
        if (!sclient || esp_http_client_open(sclient, 0) != ESP_OK ||
            esp_http_client_fetch_headers(sclient) < 0) {
            if (sclient) { esp_http_client_close(sclient); esp_http_client_cleanup(sclient); }
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        int sstatus = esp_http_client_get_status_code(sclient);
        if (sstatus != 200) {
            int backoff_ms = std::min(2000 * (++failures), 10000);
            ESP_LOGW(TAG, "Segment fetch failed: %s (status=%d), retry in %dms",
                     segment.c_str(), sstatus, backoff_ms);
            esp_http_client_close(sclient);
            esp_http_client_cleanup(sclient);
            // 【xg46】不再因连续 3 次失败 break 退出，退避后回外层重拉清单自动续播
            vTaskDelay(pdMS_TO_TICKS(backoff_ms));
            continue;
        }
        ESP_LOGI(TAG, "Streaming %s", segment.c_str());
        // 【xg43】分片读取熔断：C3 无 PSRAM 走同步流式单缓冲，若服务器把某条 TCP 连接
        // 拖成慢速滴答（实测 436188.ts 耗 90s、down 仅 162~2460 B/s，正常需 >16KB/s），
        // 原 http_read 遇 -ESP_ERR_HTTP_EAGAIN 无限 continue，播放器死守该片既不切分片
        // 也不重连 → PCM 缓冲见底造成卡断。加双层 watchdog：单片总时长 > 15s 或连续
        // 4s 无任何新字节即判该连接僵死，放弃本片、关连接、回外层重拉清单追直播边缘。
        // 正常 ~10s 分片在 1~3s 内下完，不会触发。
        int64_t seg_start_us = esp_timer_get_time();
        int64_t last_progress_us = seg_start_us;
        // 【xg62】配合 DYNAMIC_RX 4→8 / TCP_WND 5760→11520 提吞吐后适度放宽熔断，
        // 给慢片丢包重传恢复时间，减少误 abort 跳片；真僵死连接仍由 xg57 的
        // 15s 无音频输出看门狗强制 WiFi 重连兜底，不会回到 xg43 前的 90s 卡断。
        constexpr int64_t kSegmentMaxUs = 20000 * 1000LL;     // 单片总时长上限 20s（15→20）
        constexpr int64_t kNoProgressUs = 6000 * 1000LL;      // 连续无进展 6s（4→6）
        auto stalled = [&]() -> bool {
            int64_t now = esp_timer_get_time();
            if (now - seg_start_us > kSegmentMaxUs || now - last_progress_us > kNoProgressUs) {
                ESP_LOGW(TAG, "Segment stalled (no data or too slow), abort & resync: %s",
                         segment.c_str());
                return true;
            }
            return false;
        };
        // 【xg76】读首字节判 TS/AAC：esp_http_client_read 在 TLS 读失败/EOF 时返回 <=0
        // （实测 esp-tls read error -0x0087 -> transport_read -> -1=ESP_FAIL）。
        // 原代码把负数 prefix_len 直接喂给 std::vector(prefix, prefix + prefix_len) 与
        // DecodeTsStream，迭代器距离变负触发 __throw_length_error -> abort() 重启。
        // 这里遇 EAGAIN 走 stalled() 熔断重试，其余 <=0 一律关连接回外层重拉清单续播。
        uint8_t prefix[1] = {0};
        int prefix_len = 0;
        while (!is_stopped()) {
            prefix_len = esp_http_client_read(sclient, (char*)prefix, 1);
            if (prefix_len == -ESP_ERR_HTTP_EAGAIN) {
                if (stalled()) { prefix_len = 0; break; }
                continue;
            }
            break;
        }
        if (prefix_len <= 0) {
            ESP_LOGW(TAG, "Segment read failed (prefix_len=%d), close & resync: %s",
                     prefix_len, segment.c_str());
            esp_http_client_close(sclient);
            esp_http_client_cleanup(sclient);
            vTaskDelay(pdMS_TO_TICKS(300));
            continue;
        }
        bool is_ts = (prefix[0] == 0x47);
        if (is_ts) {
            auto http_read = [&](uint8_t* buf, size_t n) -> int {
                while (!is_stopped()) {
                    int r = esp_http_client_read(sclient, (char*)buf, n);
                    if (r == -ESP_ERR_HTTP_EAGAIN) {
                        if (stalled()) return 0;  // 熔断：结束本片，回外层重拉清单
                        continue;
                    }
                    if (r > 0) last_progress_us = esp_timer_get_time();
                    return r;
                }
                return 0;
            };
            DecodeTsStream(prefix, prefix_len, http_read, decoder, output_alive, is_stopped);
        } else {
            // 裸 AAC/ADTS 分片
            std::vector<uint8_t> raw(prefix, prefix + prefix_len);
            // 【xg81】同 TS 路径：4KB 读缓冲改播放期按需堆分配，退出作用域即归还
            std::unique_ptr<uint8_t, void (*)(void*)> rchunk(
                static_cast<uint8_t*>(heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                [](void* p) { heap_caps_free(p); });
            if (!rchunk) {
                ESP_LOGW(TAG, "No heap for 4KB ADTS chunk, close & resync");
                esp_http_client_close(sclient);
                esp_http_client_cleanup(sclient);
                vTaskDelay(pdMS_TO_TICKS(300));
                continue;
            }
            while (true) {
                int rn = esp_http_client_read(sclient, (char*)rchunk.get(), 4096);
                if (rn == -ESP_ERR_HTTP_EAGAIN) {
                    if (stalled()) break;
                    continue;
                }
                if (rn <= 0) break;
                last_progress_us = esp_timer_get_time();
                raw.insert(raw.end(), rchunk.get(), rchunk.get() + rn);
            }
            std::vector<int16_t> pcm(kPcmBufSamples);  // 【xg49】8KB 规避堆碎片 bad_alloc
            esp_audio_dec_in_raw_t raw_in = {};
            raw_in.buffer = raw.data();
            raw_in.len = raw.size();
            esp_audio_dec_out_frame_t frame = {};
            frame.buffer = (uint8_t*)pcm.data();
            frame.len = pcm.size() * sizeof(int16_t);
            esp_audio_dec_info_t info = {};
            while (raw_in.len > 0 && !is_stopped()) {
                frame.decoded_size = 0;
                esp_audio_err_t ret = helix_aac_dec_process(decoder, &raw_in, &frame);
                if (ret == ESP_AUDIO_ERR_OK) helix_aac_dec_get_info(decoder, &info);
                if (ret != ESP_AUDIO_ERR_OK || raw_in.consumed == 0) break;
                pcm.resize(frame.decoded_size / sizeof(int16_t));
                output_alive(pcm, info);
                raw_in.buffer += raw_in.consumed;
                raw_in.len -= raw_in.consumed;
            }
        }
        esp_http_client_close(sclient);
        esp_http_client_cleanup(sclient);
    }
    helix_aac_dec_close(decoder);
}
