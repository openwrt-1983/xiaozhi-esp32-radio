#include "radio_player.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <esp_ae_rate_cvt.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "audio_codec.h"
#include "board.h"
#include "m3u8_player.h"
#include "mp3_player.h"
#include "m4a_player.h"
#include "flac_player.h"

#define TAG "RadioPlayer"

bool RadioPlayer_IsStopped(unsigned generation) {
    return RadioPlayer::GetInstance().IsStopped(generation);
}

RadioPlayer& RadioPlayer::GetInstance() {
    static RadioPlayer player;
    return player;
}

bool RadioPlayer::IsStopped(unsigned generation) const {
    return generation != generation_.load();
}

bool RadioPlayer::CheckStopped(unsigned generation) const {
    return IsStopped(generation);
}

namespace {
struct RadioTaskContext {
    RadioPlayer* player;
    unsigned generation;
    std::string name;
    std::string url;
};

// ---------------------------------------------------------------------------
// 【xg17】统一格式探测器（m3u8 / MP3 / AAC(ADTS/M4A) / FLAC）
// 旧实现的问题：
//   1) 只看 URL 字符串里有没有 ".mp3/.m3u8..." 子串，URL 无后缀或后缀与实际
//      内容不符就直接抓瞎/误判；
//   2) 无后缀时 SniffFormat 只读一次、只找 0xFF 同步字和任意 0x47（任何含
//      ASCII 'G' 的文本都会误判 M3U8），不认 #EXTM3U、ID3、fLaC、mp4 ftyp；
//   3) 不区分 ADTS(AAC) 与 MP3 的 0xFF 帧头：ADTS 先被 "FF E?" 粗匹配吞掉，
//      MP3 遇 ID3 标签头也可能误判；
//   4) 不看 HTTP Content-Type、不判 HTTP 状态、不循环读满（首包只到少量字节
//      就放弃）。
// 现在流程：URL 后缀仅作 hint；统一 GET 探测，先读响应头 Content-Type，再
// 循环读最多 4KB 正文，按「内容特征 > Content-Type > URL 后缀」判定：
//   #EXTM3U 文本 / Content-Type *mpegurl            -> M3U8
//   fLaC 魔数 / Content-Type *flac                  -> FLAC
//   ftyp(MP4/M4A) / ADTS 同步字+帧长校验            -> M4A
//   ID3 标签 / MPEG 音频帧头（版本/层/码率/采样率/
//   帧长校验，连续两帧确认）                        -> MP3
// ---------------------------------------------------------------------------
enum class Format { M3U8, MP3, M4A, FLAC, Unknown };

const char* FormatName(Format f) {
    switch (f) {
        case Format::M3U8: return "m3u8";
        case Format::MP3: return "mp3";
        case Format::M4A: return "aac/m4a";
        case Format::FLAC: return "flac";
        default: return "unknown";
    }
}

bool IEqualsNoCase(const char* a, const char* b) {
    while (*a && *b) {
        if (std::tolower((unsigned char)*a) != std::tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

std::string LowerString(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return out;
}

// URL 后缀提示：只看路径最后一段的扩展名（不会把域名/query 里的 ".mp3" 当后缀）
Format FormatFromUrl(const std::string& url) {
    std::string path = url;
    auto cut = path.find_first_of("?#");
    if (cut != std::string::npos) path.resize(cut);
    auto slash = path.rfind('/');
    std::string file = slash == std::string::npos ? path : path.substr(slash + 1);
    auto dot = file.rfind('.');
    if (dot == std::string::npos || dot + 1 >= file.size()) return Format::Unknown;
    std::string ext = LowerString(file.substr(dot + 1));
    if (ext == "m3u8") return Format::M3U8;
    if (ext == "mp3" || ext == "mp2" || ext == "mpga") return Format::MP3;
    if (ext == "m4a" || ext == "aac" || ext == "adts" || ext == "mp4") return Format::M4A;
    if (ext == "flac") return Format::FLAC;
    return Format::Unknown;
}

Format FormatFromContentType(const char* ct) {
    if (!ct || !*ct) return Format::Unknown;
    std::string s = LowerString(ct);
    auto semi = s.find(';');
    if (semi != std::string::npos) s.resize(semi);
    if (s.find("mpegurl") != std::string::npos || s.find("m3u") != std::string::npos) return Format::M3U8;
    if (s.find("flac") != std::string::npos) return Format::FLAC;
    if (s.find("aac") != std::string::npos || s.find("m4a") != std::string::npos ||
        s.find("mp4") != std::string::npos) return Format::M4A;
    // audio/mpeg、audio/mp3、audio/x-mpeg、audio/mpeg3 都是 MP3 的 MIME
    if (s.find("mpeg") != std::string::npos || s.find("mp3") != std::string::npos) return Format::MP3;
    return Format::Unknown;
}

struct ProbeCapture {
    char content_type[64] = {};
};

esp_err_t ProbeHttpEvent(esp_http_client_event_t* evt) {
    auto* cap = static_cast<ProbeCapture*>(evt->user_data);
    if (!cap) return ESP_OK;
    if (evt->event_id == HTTP_EVENT_ON_CONNECTED || evt->event_id == HTTP_EVENT_REDIRECT) {
        cap->content_type[0] = '\0';  // 重定向时清掉上一跳的 Content-Type
    } else if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key && evt->header_value) {
        if (IEqualsNoCase(evt->header_key, "Content-Type")) {
            size_t len = strlen(evt->header_value);
            if (len >= sizeof(cap->content_type)) len = sizeof(cap->content_type) - 1;
            memcpy(cap->content_type, evt->header_value, len);
            cap->content_type[len] = '\0';
        }
    }
    return ESP_OK;
}

// 文本 HLS 播放列表：跳过 UTF-8 BOM / 空白，前 64 字节内找 "#EXTM3U"
bool HasM3u8Magic(const uint8_t* d, int n) {
    int i = 0;
    if (n >= 3 && d[0] == 0xEF && d[1] == 0xBB && d[2] == 0xBF) i = 3;
    int lim = std::min(n, 64);
    for (; i + 7 <= lim; ++i) {
        if (memcmp(d + i, "#EXTM3U", 7) == 0) return true;
    }
    return false;
}

// ID3v2 标签总长度（头 10B + 标签体 + 可选 footer 10B）；非 ID3 返回 -1
int Id3TagTotal(const uint8_t* d, int n) {
    if (n < 10 || memcmp(d, "ID3", 3) != 0) return -1;
    if ((d[6] | d[7] | d[8] | d[9]) & 0x80) return -1;  // synchsafe 高位必须为 0
    int size = ((int)(d[6] & 0x7F) << 21) | ((int)(d[7] & 0x7F) << 14) |
               ((int)(d[8] & 0x7F) << 7) | (int)(d[9] & 0x7F);
    int total = 10 + size;
    if (d[5] & 0x10) total += 10;  // footer present
    return total;
}

// ADTS (AAC) 帧头校验 + 帧长；返回 false 表示不是合法 ADTS 头
bool ParseAdtsHeader(const uint8_t* p, int avail, int& frame_len) {
    if (avail < 7) return false;
    if (p[0] != 0xFF || (p[1] & 0xF6) != 0xF0) return false;
    int profile = (p[2] >> 6) & 0x03;
    int sr_idx = (p[2] >> 2) & 0x0F;
    int chan = ((p[2] & 0x01) << 2) | (p[3] >> 6);
    if (profile == 3 || sr_idx > 12 || chan > 7) return false;
    frame_len = ((int)(p[3] & 0x03) << 11) | ((int)p[4] << 3) | (p[5] >> 5);
    return frame_len >= 7;
}

// MPEG 音频（MP3）帧头校验 + 帧长：版本/层/码率/采样率/填充位/帧长全部校验
bool ParseMp3Header(const uint8_t* p, int avail, int& frame_len) {
    if (avail < 4) return false;
    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) return false;
    int ver = (p[1] >> 3) & 0x03;     // 0=MPEG2.5, 2=MPEG2, 3=MPEG1, 1=保留
    int layer = (p[1] >> 1) & 0x03;   // 1=Layer III, 2=Layer II, 3=Layer I, 0=保留
    if (ver == 1 || layer == 0) return false;
    int br_idx = (p[2] >> 4) & 0x0F;
    int sr_idx = (p[2] >> 2) & 0x03;
    int pad = (p[2] >> 1) & 0x01;
    if (br_idx == 0 || br_idx == 15 || sr_idx == 3) return false;  // free/bad 码率忽略
    static const int kBrV1L1[15] = {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448};
    static const int kBrV1L2[15] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384};
    static const int kBrV1L3[15] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static const int kBrV2L1[15] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256};
    static const int kBrV2L23[15] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    int kbps;
    if (ver == 3) {
        kbps = (layer == 3) ? kBrV1L1[br_idx] : (layer == 2 ? kBrV1L2[br_idx] : kBrV1L3[br_idx]);
    } else {
        kbps = (layer == 3) ? kBrV2L1[br_idx] : kBrV2L23[br_idx];
    }
    if (kbps <= 0) return false;
    static const int kSr[3][3] = {
        {44100, 48000, 32000},  // MPEG1
        {22050, 24000, 16000},  // MPEG2
        {11025, 12000, 8000},   // MPEG2.5
    };
    int row = (ver == 3) ? 0 : (ver == 2 ? 1 : 2);
    int sr = kSr[row][sr_idx];
    int len;
    if (layer == 3) {
        len = (12 * kbps * 1000 / sr + pad) * 4;              // Layer I
    } else if (layer == 1) {
        len = ((ver == 3) ? 144 : 72) * kbps * 1000 / sr + pad;  // Layer III
    } else {
        len = 144 * kbps * 1000 / sr + pad;                   // Layer II
    }
    if (len < 24) return false;
    frame_len = len;
    return true;
}

// MPEG-TS 封装的裸流/分片：包长 188，首字节及每个包起点都是 0x47。
// 必须在 ADTS 同步字扫描前识别，否则 TS 载荷里的随机 FF F? 会被误判成 AAC。
bool LooksLikeTsStream(const uint8_t* d, int n) {
    if (n < 188 * 2 || d[0] != 0x47) return false;
    int packets = std::min(n / 188, 5);
    for (int i = 1; i < packets; ++i) {
        if (d[i * 188] != 0x47) return false;
    }
    return true;
}

// 内容字节判定：只依据已读到的正文，不靠后缀。信息不足返回 Unknown。
Format ClassifyBytes(const uint8_t* d, int n) {
    if (n < 4) return Format::Unknown;
    if (HasM3u8Magic(d, n)) return Format::M3U8;
    // 裸 TS 流不是这四种裸流播放器的输入（HLS 的 TS 分片只会由 M3u8Player
    // 在解析 m3u8 列表后自行拉取），这里明确返回 Unknown，避免误判。
    if (LooksLikeTsStream(d, n)) return Format::Unknown;

    int start = 0;
    int id3_total = Id3TagTotal(d, n);
    if (id3_total > 0) {
        if (id3_total >= n) return Format::MP3;  // 整段都是 ID3 标签（标签体未读完），MP3 常见
        start = id3_total;
    }
    int left = n - start;
    if (left >= 4) {
        if (memcmp(d + start, "fLaC", 4) == 0) return Format::FLAC;
        if (start == 0 && n >= 12 && memcmp(d + 4, "ftyp", 4) == 0) return Format::M4A;  // MP4/M4A 容器
        if (memcmp(d + start, "OggS", 4) == 0) {
            // Ogg FLAC：Ogg 页前几十字节内会带 "fLaC" 映射
            int lim = std::min(n, 128);
            for (int i = start + 4; i + 4 <= lim; ++i) {
                if (memcmp(d + i, "fLaC", 4) == 0) return Format::FLAC;
            }
        }
    }
    // 在正文（跳过 ID3）里找第一个合法帧同步字；ADTS 先判（其 layer 位为 00，
    // 不会被后面的 MP3 解析接受），找到帧头后若缓冲里有下一帧则校验连续帧，
    // 过滤文本/随机数据里的伪同步字。
    for (int i = start; i + 7 <= n; ++i) {
        int flen = 0;
        if (ParseAdtsHeader(d + i, n - i, flen)) {
            if (i + flen + 7 <= n) {
                int next_len = 0;
                if (!ParseAdtsHeader(d + i + flen, n - i - flen, next_len)) continue;
            }
            return Format::M4A;
        }
        if (ParseMp3Header(d + i, n - i, flen)) {
            if (i + flen + 4 <= n) {
                int next_len = 0;
                if (!ParseMp3Header(d + i + flen, n - i - flen, next_len)) continue;
            }
            return Format::MP3;
        }
    }
    if (id3_total > 0) return Format::MP3;  // 有完整 ID3 头但正文还不足，按 MP3 处理
    return Format::Unknown;
}

struct ProbeResult {
    Format fmt = Format::Unknown;
    Format hint = Format::Unknown;
    int status = 0;
    int bytes = 0;
    const char* via = "none";
    char content_type[64] = {};
};

ProbeResult ProbeFormat(const std::string& url) {
    ProbeResult res;
    res.hint = FormatFromUrl(url);
    ProbeCapture cap;
    std::vector<uint8_t> buf(4096);  // 局部堆缓冲：快速切台时新旧任务不共用静态区

    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.timeout_ms = 1500;
    config.buffer_size = 2048;
    config.user_agent = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
    config.event_handler = ProbeHttpEvent;
    config.user_data = &cap;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        res.via = "init_fail";
    } else {
        if (esp_http_client_open(client, 0) == ESP_OK) {
            int64_t content_len = esp_http_client_fetch_headers(client);
            res.status = esp_http_client_get_status_code(client);
            memcpy(res.content_type, cap.content_type, sizeof(res.content_type));
            if (content_len >= 0 && (res.status == 200 || res.status == 206)) {
                int total = 0;
                int timeouts = 0;
                while (total < (int)buf.size()) {
                    int n = esp_http_client_read(client, (char*)buf.data() + total,
                                                 (int)(buf.size() - total));
                    if (n == -ESP_ERR_HTTP_EAGAIN) {
                        if (total > 0 || ++timeouts >= 2) break;
                        continue;
                    }
                    if (n <= 0) break;
                    total += n;
                    if (ClassifyBytes(buf.data(), total) != Format::Unknown) break;  // 已可判定，不必等满 4KB
                }
                res.bytes = total;
                if (total > 0) {
                    Format f = ClassifyBytes(buf.data(), total);
                    if (f != Format::Unknown) {
                        res.fmt = f;
                        res.via = "sniff";
                    }
                }
            } else {
                res.via = content_len < 0 ? "header_fail" : "http_status";
            }
        } else {
            res.via = "open_fail";
        }
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }

    if (res.fmt == Format::Unknown) {
        Format ct = FormatFromContentType(res.content_type);
        if (ct != Format::Unknown) {
            res.fmt = ct;
            res.via = "content-type";
        }
    }
    if (res.fmt == Format::Unknown && res.hint != Format::Unknown) {
        res.fmt = res.hint;
        res.via = "url-ext";
    }
    return res;
}
} // namespace

void RadioPlayer::Play(const std::string& name, const std::string& url) {
    if (url.empty()) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++generation_;
        paused_ = false;
        cv_.notify_all();
    }
    auto generation = generation_.load();
    auto* ctx = new RadioTaskContext{this, generation, name, url};
    ESP_LOGI(TAG, "Play: %s (%s), gen=%u", name.c_str(), url.c_str(), generation);
    if (xTaskCreate([](void* arg) {
            auto* ctx = static_cast<RadioTaskContext*>(arg);
            ctx->player->Run(ctx->generation, ctx->name, ctx->url);
            delete ctx;
            vTaskDelete(nullptr);
        }, "radio_play", 6144, ctx, 5, nullptr) != pdPASS) {
        delete ctx;
        ESP_LOGE(TAG, "Cannot create radio task");
    }
}

void RadioPlayer::Run(unsigned generation, const std::string& name, std::string url) {
    auto* codec = Board::GetInstance().GetAudioCodec();
    if (!codec) return;
    codec->EnableOutput(true);
    codec->Start();

    // 共享输出回调：暂停等待 + 立体声下混 + 重采样 + I2S
    esp_ae_rate_cvt_handle_t resampler = nullptr;
    auto output = [&](std::vector<int16_t>& pcm, const esp_audio_dec_info_t& info) {
        while (paused_.load() && !IsStopped(generation)) {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait_for(lock, std::chrono::milliseconds(100));
        }
        if (IsStopped(generation) || !codec->output_enabled() || pcm.empty()) return;
        if (info.channel == 2) {
            std::vector<int16_t> mono(pcm.size() / 2);
            for (size_t i = 0; i < mono.size(); ++i) {
                mono[i] = (int16_t)(((int32_t)pcm[i * 2] + pcm[i * 2 + 1]) / 2);
            }
            pcm = std::move(mono);
        }
        if (info.sample_rate != (uint32_t)codec->output_sample_rate()) {
            if (!resampler) {
                esp_ae_rate_cvt_cfg_t rate_cfg = {};
                rate_cfg.src_rate = info.sample_rate;
                rate_cfg.dest_rate = codec->output_sample_rate();
                rate_cfg.channel = 1;
                rate_cfg.bits_per_sample = 16;
                rate_cfg.complexity = 2;
                rate_cfg.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_MEMORY;
                esp_ae_rate_cvt_open(&rate_cfg, &resampler);
            }
            if (resampler) {
                uint32_t max_samples = 0;
                esp_ae_rate_cvt_get_max_out_sample_num(resampler, pcm.size(), &max_samples);
                std::vector<int16_t> converted(max_samples);
                uint32_t actual = max_samples;
                esp_ae_rate_cvt_process(resampler, (esp_ae_sample_t)pcm.data(), pcm.size(),
                                         (esp_ae_sample_t)converted.data(), &actual);
                converted.resize(actual);
                pcm = std::move(converted);
            }
        }
        if (!pcm.empty()) codec->OutputData(pcm);
    };

    ProbeResult probe = ProbeFormat(url);
    Format fmt = probe.fmt;
    ESP_LOGI(TAG, "Detected format: %s (via=%s, http=%d, bytes=%d, ct=%s, hint=%s)",
             FormatName(fmt), probe.via, probe.status, probe.bytes,
             probe.content_type[0] ? probe.content_type : "-", FormatName(probe.hint));
    bool ok = false;
    switch (fmt) {
        case Format::M3U8:
            M3u8Player::Run(url, output, generation);
            ok = true;
            break;
        case Format::MP3:
            Mp3Player::Run(url, output, generation);
            ok = true;
            break;
        case Format::M4A:
            M4aPlayer::Run(url, output, generation);
            ok = true;
            break;
        case Format::FLAC:
            FlacPlayer::Run(url, output, generation);
            ok = true;
            break;
        default:
            ESP_LOGE(TAG, "Unknown format for %s", url.c_str());
            break;
    }

    if (resampler) esp_ae_rate_cvt_close(resampler);
    if (!IsStopped(generation) && !ok) {
        ESP_LOGE(TAG, "Radio playback failed for %s", name.c_str());
    }
    if (!IsStopped(generation)) codec->EnableOutput(false);
}

void RadioPlayer::Pause() {
    std::lock_guard<std::mutex> lock(mutex_);
    paused_ = true;
}

void RadioPlayer::Resume() {
    std::lock_guard<std::mutex> lock(mutex_);
    paused_ = false;
    cv_.notify_all();
}

void RadioPlayer::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++generation_;
    paused_ = false;
    cv_.notify_all();
    if (auto* codec = Board::GetInstance().GetAudioCodec()) codec->EnableOutput(false);
}
RadioPlayer::RadioPlayer() = default;
