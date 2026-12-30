#include "m3u8_player.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include <esp_audio_dec.h>
#include <esp_audio_dec_default.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "M3u8Player"

// 由 radio_player.cc 提供：当前播放代次是否已被切台/停止
extern bool RadioPlayer_IsStopped(unsigned gen);

namespace {
constexpr size_t kMaxPlaylist = 16384;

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
    config.timeout_ms = 1000;
    config.buffer_size = 2048;  // 播放列表是短文本，2KB 缓冲省堆
    config.user_agent = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return false;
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
    size_t cap = slot.cap ? slot.cap : 65536;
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
    config.timeout_ms = 1000;
    config.buffer_size = 2048;
    config.user_agent = kRadioUa;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return false;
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
template <typename ReadFn>
void DecodeTsStream(const uint8_t* prefix, int prefix_len, ReadFn read,
                    esp_audio_dec_handle_t decoder,
                    const std::function<void(std::vector<int16_t>&,
                                           const esp_audio_dec_info_t&)>& output,
                    const std::function<bool()>& is_stopped) {
    uint16_t aac_pid = 0x1FFF;
    uint16_t pmt_pid = 0x1FFF;
    bool pmt_parsed = false;
    static uint8_t ts_packet[188];
    int ts_ptr = 0;
    std::vector<uint8_t> pes;
    // 复用解码输出缓冲：旧写法每 ADTS 帧 new/free 一个 16KB vector（~21 帧/秒）
    std::vector<int16_t> pcm(8192);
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
            frame.len = 8192 * sizeof(int16_t);  // 常量满容量，resize 只收缩
            esp_audio_dec_info_t info = {};
            esp_err_t ret = esp_audio_dec_process(decoder, &raw, &frame);
            if (ret == ESP_AUDIO_ERR_OK) esp_audio_dec_get_info(decoder, &info);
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
                pcm.resize(8192);  // 恢复尺寸复用（容量不变，无分配）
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
    static uint8_t chunk[1024];
    while (!is_stopped()) {
        int n = read(chunk, sizeof(chunk));
        if (n <= 0) break;
        feed(chunk, n);
    }
    decode_adts();
}
} // namespace

void M3u8Player::Run(const std::string& url,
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
    // 不足时直接放弃（实测 free=93KB 但 largest=18KB 时 open 必败），
    // 3 次徒劳的大块分配尝试只会加剧碎片。HLS 无 MP3 回退，此路径下无法出声，
    // 由上层断流重连循环定期重试（一旦碎片缓解即自动恢复）。
    if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 52 * 1024) {
        ESP_LOGW(TAG, "Skip AAC decoder: largest block < 52KB (free=%u, largest=%u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        return;
    }

    // 开 AAC 解码器：C3 无 PSRAM，voaac 初始化需一大块连续内存（官方 README：AAC-LC 需 51.2KB）。
    // aac_plus_enable 必须关：电台 HLS/ADTS 流均为 AAC-LC（实测中国之声 44.1kHz LC），
    // HE-AAC 的 SBR 缓冲会把内存需求推到 51KB 以上，碎片化堆里拿不出整块导致
    // "no enough memory for AAC buffer"（堆空闲 94KB 仍失败的真因）。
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
        return;
    }

    // 【xg19】短分片（TARGETDURATION ≤ 4s，典型 2s/片）走预取环形槽路径：
    // 后台任务按 MEDIA-SEQUENCE 顺序提前下载，播放端从内存解码，消除每片
    // ~0.3s 同步拉流空档与每 ~18s 跳一片的卡顿。长分片（如 10s/片）继续用
    // 原同步流式路径（单槽 250KB+，预取两槽放不进 PSRAM）。
    PlaylistInfo probe_pl;
    {
        std::vector<uint8_t> probe_bytes;
        bool prefetch_mode = FetchPlaylist(url, probe_bytes) && ParsePlaylist(probe_bytes, probe_pl) &&
                             probe_pl.target_duration > 0 && probe_pl.target_duration <= 4;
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
                        std::vector<int16_t> pcm(8192);
                        esp_audio_dec_out_frame_t frame = {};
                        frame.buffer = (uint8_t*)pcm.data();
                        frame.len = pcm.size() * sizeof(int16_t);
                        esp_audio_dec_info_t info = {};
                        while (raw_in.len > 0 && !is_stopped()) {
                            frame.decoded_size = 0;
                            esp_err_t ret = esp_audio_dec_process(decoder, &raw_in, &frame);
                            if (ret == ESP_AUDIO_ERR_OK) esp_audio_dec_get_info(decoder, &info);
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
                esp_audio_dec_close(decoder);
                return;
            } else {
                delete args;
                delete ctx;
                ESP_LOGW(TAG, "Cannot create prefetch task, fallback to streaming");
            }
        }
    }

    std::string previous_segment;
    int failures = 0;
    while (!is_stopped() && failures < 3) {
        std::string segment;
        if (!SelectSegment(url, segment)) {
            ESP_LOGW(TAG, "SelectSegment failed (%d/%d)", failures + 1, 3);
            if (++failures >= 3) break;
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        failures = 0;
        ESP_LOGI(TAG, "Selected segment: %s", segment.c_str());
        if (segment == previous_segment) {
            std::vector<uint8_t> list;
            if (FetchPlaylist(url, list)) {
                std::string text(list.begin(), list.end());
                std::vector<std::string> refs;
                size_t pos = 0;
                while (pos < text.size()) {
                    auto end = text.find('\n', pos);
                    auto line = Trim(text.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
                    pos = end == std::string::npos ? text.size() : end + 1;
                    if (!line.empty() && line[0] != '#') refs.push_back(line);
                }
                if (refs.size() >= 2 && segment == ResolveUrl(url, refs.back())) {
                    segment = ResolveUrl(url, refs[refs.size() - 2]);
                }
            }
        }
        if (segment == previous_segment) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        previous_segment = segment;

        esp_http_client_config_t sconfig = {};
        sconfig.url = segment.c_str();
        sconfig.timeout_ms = 1000;
        sconfig.buffer_size = 2048;  // TS 包 188B，2KB 缓冲足够省堆
        sconfig.user_agent = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
        esp_http_client_handle_t sclient = esp_http_client_init(&sconfig);
        if (!sclient || esp_http_client_open(sclient, 0) != ESP_OK ||
            esp_http_client_fetch_headers(sclient) < 0) {
            if (sclient) { esp_http_client_close(sclient); esp_http_client_cleanup(sclient); }
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        int sstatus = esp_http_client_get_status_code(sclient);
        if (sstatus != 200) {
            ESP_LOGW(TAG, "Segment fetch failed: %s (status=%d)", segment.c_str(), sstatus);
            failures++;
            esp_http_client_close(sclient);
            esp_http_client_cleanup(sclient);
            if (failures >= 3) break;
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        ESP_LOGI(TAG, "Streaming %s", segment.c_str());
        uint8_t prefix[1] = {0};
        int prefix_len = esp_http_client_read(sclient, (char*)prefix, 1);
        bool is_ts = (prefix_len == 1 && prefix[0] == 0x47);
        if (is_ts) {
            auto http_read = [&](uint8_t* buf, size_t n) -> int {
                while (!is_stopped()) {
                    int r = esp_http_client_read(sclient, (char*)buf, n);
                    if (r == -ESP_ERR_HTTP_EAGAIN) continue;  // 临时无数据，可重试
                    return r;
                }
                return 0;
            };
            DecodeTsStream(prefix, prefix_len, http_read, decoder, output, is_stopped);
        } else {
            // 裸 AAC/ADTS 分片
            std::vector<uint8_t> raw(prefix, prefix + prefix_len);
            static uint8_t rchunk[4096];
            while (true) {
                int rn = esp_http_client_read(sclient, (char*)rchunk, sizeof(rchunk));
                if (rn == -ESP_ERR_HTTP_EAGAIN) continue;  // 临时无数据，可重试
                if (rn <= 0) break;
                raw.insert(raw.end(), rchunk, rchunk + rn);
            }
            std::vector<int16_t> pcm(8192);
            esp_audio_dec_in_raw_t raw_in = {};
            raw_in.buffer = raw.data();
            raw_in.len = raw.size();
            esp_audio_dec_out_frame_t frame = {};
            frame.buffer = (uint8_t*)pcm.data();
            frame.len = pcm.size() * sizeof(int16_t);
            esp_audio_dec_info_t info = {};
            while (raw_in.len > 0 && !is_stopped()) {
                frame.decoded_size = 0;
                esp_err_t ret = esp_audio_dec_process(decoder, &raw_in, &frame);
                if (ret == ESP_AUDIO_ERR_OK) esp_audio_dec_get_info(decoder, &info);
                if (ret != ESP_AUDIO_ERR_OK || raw_in.consumed == 0) break;
                pcm.resize(frame.decoded_size / sizeof(int16_t));
                output(pcm, info);
                raw_in.buffer += raw_in.consumed;
                raw_in.len -= raw_in.consumed;
            }
        }
        esp_http_client_close(sclient);
        esp_http_client_cleanup(sclient);
    }
    esp_audio_dec_close(decoder);
}
