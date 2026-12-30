#include "radio_player.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <esp_ae_rate_cvt.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/stream_buffer.h>
#include <freertos/task.h>

#include "audio_codec.h"
#include "board.h"
#include "m3u8_player.h"
#include "mp3_player.h"
#include "m4a_player.h"
#include "flac_player.h"
#include "settings.h"

#define TAG "RadioPlayer"

// 【xg53】重采样策略：优先官方 esp_ae_rate_cvt，失败自动回退低内存插值。
// 官方库文档(README_RATE_CVT_CN.md)内存表：44100→16000Hz 在 complexity=1 时 <42k，
// complexity=2 时 <118k；而 C3 无 PSRAM 最大连续块仅 ~22528B。实测 complexity=2 +
// PERF_TYPE_MEMORY 仍要 46084B 连续堆(timevary_filter_init)，必然失败 → resampler NULL，
// 44100Hz PCM 原样灌进 16kHz I2S 会变速变调、缓冲暴涨、背压触发 Segment stalled。
// 因此先尝试官方库最低内存档 complexity=1 + PERF_TYPE_MEMORY；若仍放不下(仅失败一次，
// 不每帧重试刷日志)，回退到下面的自实现流式插值：只留 3 点历史 + 相位累加，零大块
// 连续堆分配；resample_hermite 开关（NVS audio/resample_hermite）选线性 / Hermite 插值。
// 【xg88】低内存插值 CPU 减负：旧 Process 每输出一个样本都要做 64 位乘 + 64 位除 +
// 64 位取模 + 浮点转换/插值，C3 无硬件 FPU、160MHz 单核下软浮点与 64 位除法开销可观
// （891 实测 cpu 88~100%）。改为精确整数余数递推：把 k*src/dst 的商 cur_i 与余数 rem
// 用「rem += src; while(rem>=dst){rem-=dst; ++cur_i;}」递推（src/dst 常 <6，最多减几次），
// 零除法、零累加误差、逐样本精确等价旧实现。线性插值 v = a + ((b-a)*rem)/dst；特别地
// 48000→16000 恰好 3:1，rem 恒为 0 → 直接 v=a，连插值乘除都省掉，只剩整数加减。
// 不扩内存、不动解码器与其他格式；输出时序/相位锁定/插值窗口与旧实现完全一致。
struct LowMemResampler {
    uint32_t src_rate = 0;
    uint32_t dest_rate = 0;
    bool hermite = false;
    int16_t hist[3] = {0, 0, 0};   // 最近 3 个输入采样，hist[2] 最新
    uint64_t in_total = 3;         // 已接收输入样本总数（含 3 个初始零历史）
    uint64_t out_total = 0;        // 已输出样本总数（全局输出序号 k）
    uint64_t cur_i = 0;            // 下一个输出样本对应的全局输入索引 = floor(k*src/dst)
    uint32_t rem = 0;              // 下一个输出样本的余数 = (k*src) % dst，[0, dst)
    std::vector<int16_t> seq;      // 复用缓冲：hist[3] + 当前帧

    void Reset(uint32_t src, uint32_t dst, bool hermite_mode) {
        src_rate = src;
        dest_rate = dst;
        hermite = hermite_mode;
        hist[0] = hist[1] = hist[2] = 0;
        in_total = 3;
        out_total = 0;
        cur_i = 0;
        rem = 0;
        seq.clear();
        seq.shrink_to_fit();
    }

    std::vector<int16_t> Process(const std::vector<int16_t>& pcm) {
        const size_t n = pcm.size();
        if (n == 0 || src_rate == 0 || dest_rate == 0) return {};
        const uint64_t in_base = in_total - 3;  // seq[0] 对应的全局输入索引
        seq.resize(3 + n);
        seq[0] = hist[0];
        seq[1] = hist[1];
        seq[2] = hist[2];
        std::copy(pcm.begin(), pcm.end(), seq.begin() + 3);
        hist[0] = seq[n];
        hist[1] = seq[n + 1];
        hist[2] = seq[n + 2];
        in_total += n;

        auto at = [&](int64_t g) -> int32_t {
            int64_t idx = g - static_cast<int64_t>(in_base);
            if (idx < 0) idx = 0;
            if (idx >= static_cast<int64_t>(seq.size())) idx = static_cast<int64_t>(seq.size()) - 1;
            return seq[idx];
        };
        // 只生成插值窗口完全落在已知样本内的输出：i + 2 <= in_total - 1。
        // 每帧一次 64 位除法算 k_end（与旧实现完全相同的窗口上界），逐样本仅做
        // 整数余数递推，零 64 位除法、零软浮点。
        const uint64_t k_end = (static_cast<uint64_t>(in_total - 3) * dest_rate) / src_rate;
        std::vector<int16_t> out;
        if (k_end <= out_total) return out;
        out.reserve(static_cast<size_t>(k_end - out_total));
        while (out_total < k_end) {
            const int32_t a = at(static_cast<int64_t>(cur_i));
            const int32_t b = at(static_cast<int64_t>(cur_i) + 1);
            int32_t v;
            if (rem == 0) {
                v = a;  // 整数倍采样率（如 48000→16000）直接取点，零插值运算
            } else if (hermite) {
                const int32_t p0 = at(static_cast<int64_t>(cur_i) - 1);
                const int32_t p3 = at(static_cast<int64_t>(cur_i) + 2);
                const float f = static_cast<float>(rem) / static_cast<float>(dest_rate);
                const float f2 = f * f, f3 = f2 * f;
                const float vf = 0.5f * ((2.0f * a) + (-p0 + b) * f +
                                         (2.0f * p0 - 5.0f * a + 4.0f * b - p3) * f2 +
                                         (-p0 + 3.0f * a - 3.0f * b + p3) * f3);
                v = static_cast<int32_t>(std::clamp<float>(vf, -32768.0f, 32767.0f));
            } else {
                // 纯整数线性插值：v = a + (b - a) * rem / dst，无软浮点、无 64 位除法
                v = a + static_cast<int32_t>((static_cast<int64_t>(b - a) * rem) / dest_rate);
            }
            out.push_back(static_cast<int16_t>(std::clamp<int32_t>(v, -32768, 32767)));
            uint32_t next_rem = rem + src_rate;
            while (next_rem >= dest_rate) {
                next_rem -= dest_rate;
                ++cur_i;
            }
            rem = next_rem;
            ++out_total;
        }
        return out;
    }
};

// 【xg70】只读流信息上报：供 Web「正在播放」面板显示码率/编码，零播放逻辑改动。
// 由 RadioPlayer::Run 在探测到格式/首帧解码时更新，Play/Stop 时清零；
// 通过 C 链接函数暴露给 wifi_configuration_ap 组件（weak 声明兜底，不影响其它板级）。
namespace {
std::atomic<uint32_t> s_last_bitrate_kbps{0};   // 解码码率 kbps（0=未知）
std::atomic<int> s_last_codec_kind{0};          // 0=未知 1=MP3 2=AAC 3=FLAC
std::atomic<uint32_t> s_last_sample_rate{0};    // 采样率 Hz（0=未知）
}
extern "C" void RadioPlayer_GetStreamInfo(uint32_t* bitrate_kbps, int* codec_kind,
                                          uint32_t* sample_rate) {
    if (bitrate_kbps) *bitrate_kbps = s_last_bitrate_kbps.load();
    if (codec_kind) *codec_kind = s_last_codec_kind.load();
    if (sample_rate) *sample_rate = s_last_sample_rate.load();
}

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
    // 【xg114】探测阶段已拉到的首段 body（≤4096B），播放前直接预填给 MP3 路径，
    // 省掉慢链上一次完整建连往返；非 MP3 路径不使用。
    std::vector<uint8_t> data;
};

ProbeResult ProbeFormat(const std::string& url) {
    ProbeResult res;
    res.hint = FormatFromUrl(url);
    ProbeCapture cap;
    std::vector<uint8_t> buf(4096);  // 局部堆缓冲：快速切台时新旧任务不共用静态区

    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.crt_bundle_attach = esp_crt_bundle_attach;  // 【xg74】HTTPS 根证书包
    config.timeout_ms = 2500;  // 【xg46】1500→2500ms 抗弱网建连抖动，避免点播探测误判 open_fail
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
                    res.data.assign(buf.data(), buf.data() + total);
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
    // 起播清零上一首的码率/编码，避免新流还没解出首帧时显示旧值
    s_last_bitrate_kbps.store(0);
    s_last_codec_kind.store(0);
    s_last_sample_rate.store(0);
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
        // 【xg88】解码生产者优先级 5→6：与 radio_net(6) 同级、高于输出消费者
        // radio_aout(5)，修 xg87 引入的「消费者优先于生产者」倒置（CPU 90%+ 下
        // 高优先级消费者抢先抽空 8KB 缓冲，反而加剧欠载）。生产者填满缓冲后会在
        // enqueue 背压阻塞让出 CPU，I2S 输出不会被饿死，缓冲平均水位更高、欠载更少。
        }, "radio_play", 6144, ctx, 6, nullptr) != pdPASS) {
        delete ctx;
        ESP_LOGE(TAG, "Cannot create radio task");
    }
}

void RadioPlayer::Run(unsigned generation, const std::string& name, std::string url) {
    auto* codec = Board::GetInstance().GetAudioCodec();
    if (!codec) return;
    codec->EnableOutput(true);
    codec->Start();

    // 【xg86】格式探测提前到抖动缓冲分配之前：MP3 走 minimp3，除常规解码缓冲外
    // 还常驻 16.3KB scratch + 每帧 4.6KB frame，与 xg78 TLS 16KB record 动态缓冲
    // (16.7KB) 争抢 C3 碎片堆，需按格式单独选更小的抖动缓冲；探测提前才能决策。
    ProbeResult probe = ProbeFormat(url);
    Format fmt = probe.fmt;
    ESP_LOGI(TAG, "Detected format: %s (via=%s, http=%d, bytes=%d, ct=%s, hint=%s)",
             FormatName(fmt), probe.via, probe.status, probe.bytes,
             probe.content_type[0] ? probe.content_type : "-", FormatName(probe.hint));
    // 【xg114】探测数据留存：MP3 路径播放前预填进 ByteRing（省一次慢链建连往返）。
    std::vector<uint8_t> head_start = std::move(probe.data);

    // 【xg99】所有网络播放统一「先 HTTP 测试，不行再 HTTPS」（xg97 仅 MP3 → xg98 全格式
    // → xg99 修正 plain_http 判定）：
    // 每次 HTTPS 建连，mbedtls 动态 RX 缓冲按 16384 record + 352 头开销申请 16749B
    // 连续块（esp_mbedtls_add_rx_buffer），与 PCM 抖动缓冲争抢同一 largest，是把
    // 16→32KB 整块(xg93)/分块(xg95)全部顶死的元凶。实测 891 源
    // http://live.fm891.net/96k.aac 直接 200 OK / audio/mpeg / icy-br:96 / 48000Hz，
    // 同一电台同一路 96kbps 内容，明文 HTTP 即可播且完全不分配 TLS 16749。
    // plain_http 表示「最终播放 URL 为明文 http（无 TLS 16749 连续块）」：
    //   - 原 URL 本来就 http:// → 天然无 TLS，直接 plain_http=true（xg98 漏判，导致
    //     320kbps http 台被错误套上 HTTPS 的 16749+2048 守卫与 16KB 缓冲，实测大量
    //     PCM underrun 1→21→41→…→181，本版修正）；
    //   - 原 URL 为 https:// → 对所有格式先试同源 http 探测，成功(200/206 且格式一致)
    //     则改用 http 并置 plain_http=true；不支持则无损退回原 https（plain_http=false，
    //     MP3 维持 xg94 16KB 稳定档）。plain_http 的收益由 PCM 缓冲改投到 MP3 网络侧
    //     ByteRing 预取加大（见 mp3_player.cc xg99），治 320/256kbps 贴边网络卡顿。
    // 快速切台(IsStopped)时放弃探测结果。本降级只影响播放时临时 URL，不改用户保存的
    // 原始链接/搜索页复制连接；m3u8 若 playlist 内含绝对 https 分片，分片仍按原协议拉流。
    bool plain_http = (url.rfind("http://", 0) == 0);
    // 本板 classic ESP32（ESP32-WROOM-32U）与 C3 同属无 PSRAM 机型，沿用同一套低内存电台适配
    // （明文 HTTP 降级、PCM 抖动缓冲、低内存插值重采样），不要再把这些分支只限定在 C3。
#if defined(CONFIG_IDF_TARGET_ESP32C3) || defined(CONFIG_IDF_TARGET_ESP32)
    if (url.rfind("https://", 0) == 0) {
        std::string http_url = "http://" + url.substr(8);
        ProbeResult hp = ProbeFormat(http_url);
        if (!IsStopped(generation) && hp.fmt == fmt &&
            (hp.status == 200 || hp.status == 206)) {
            url = http_url;
            plain_http = true;
            head_start = std::move(hp.data);  // 【xg114】降级后预填改用 http 探测数据
            ESP_LOGI(TAG, "HTTP downgrade: %s (via=%s, http=%d, fmt=%s, no TLS 16749 buf)",
                     http_url.c_str(), hp.via, hp.status, FormatName(hp.fmt));
        }
    }
#endif

    // 【xg90】EnterRadioMode 无条件预置的 Helix AAC decoder（~20.7KB 连续块）只为
    // m3u8 电台抢碎片化前的连续堆；891 等 MP3/M4A/FLAC 路径完全用不到它，却让它常驻
    // 到 ExitRadioMode。xg89 换官方 pvmp3 后 CPU 已从 88~100% 降到 12~13%、颤音根治，
    // 但实测播 ~6.5s 后 mbedtls 动态 RX 缓冲中途重分配 alloc(16749 bytes) 失败 →
    // read error -0x008D → HTTP 断流「掉出来」：首帧时 largest 已跌到 7680 < 16749，
    // 堆碎片化后拿不出第二块 16.7KB 连续块。此处非 m3u8 路径主动释放这份闲置的
    // 20.7KB 连续块，把 largest 抬回 ~28KB 稳定覆盖 TLS 16749/44063 中途重分配；
    // m3u8 路径保留预置零回退，若后续切到 m3u8 电台，M3u8Player::Run 自带兜底 open。
    if (fmt != Format::M3U8) {
        M3u8Player::ReleaseAacDecoder();
    }

    // 共享输出回调：暂停等待 + 立体声下混 + 官方/低内存重采样 + 输出
    LowMemResampler resampler;
    esp_ae_rate_cvt_handle_t official_resampler = nullptr;
    uint32_t official_src = 0, official_dst = 0;
    bool official_unavailable = false;  // 官方库放不下时置位，只试一次、不每帧重试
    bool use_hermite = false;
#if defined(CONFIG_IDF_TARGET_ESP32C3) || defined(CONFIG_IDF_TARGET_ESP32)
    {
        Settings audio_settings("audio", false);
        use_hermite = audio_settings.GetInt("resample_hermite", 0) != 0;
    }
#endif

#if defined(CONFIG_IDF_TARGET_ESP32C3) || defined(CONFIG_IDF_TARGET_ESP32)
    // 【xg33】C3 无 PSRAM 电台「播一秒卡一秒」根治：加 PCM 抖动环形缓冲，
    // 把「HTTP 拉流 + Helix 解码」与「I2S 播放」解耦为生产者/消费者双任务。
    // xg30 同步流式零缓冲时，每解一帧(21.3ms)就阻塞写 I2S 21.3ms，DMA 仅 90ms，
    // 网络突发/切片空档直接欠载 -> 周期性卡顿。缓冲 @16kHz 单声道吸收网络抖动与切片切换空档。
    // 仅 C3 板级此份 radio_player.cc 生效；S3 用自己的 radio_player.cc，行为零变化。
    // 【xg58】实测电台播放时内部堆「已用205/空闲62 KiB」，利用空闲把抖动缓冲从 16KB
    // 提到 32KB（≈1s，抗网络空档能力翻倍）。但 C3 无 PSRAM 堆碎片严重（largest 常
    // 12~22KB，最低见过 2796B），xStreamBufferCreate 需一整块连续内存，直接要 32KB
    // 大概率失败 -> 起播无声（xg49 曾因 16KB 连续块不足 bad_alloc abort）。故按
    // 32→24→16KB 逐级降级申请，任一级成功即用，仅在三级全失败时才报错返回，
    // 保证任何碎片状态下都不会因扩缓冲把原本能播的电台改坏。
    constexpr size_t kTriggerBytes = 512;  // 16ms PCM，低延迟启动、避免零碎写 I2S
    // 【xg87】MP3 路径触发阈值 512→2048B(64ms)：891 实测 8KB(256ms) 缓冲在 CPU 81~93%
    // + 网络 down 7~24KB/s(96kbps≈12KB/s) 波动下偶发欠载 → 一颤一颤。抬高「攒够再读」
    // 水位让缓冲平均蓄得更满，显著降低见底概率（不增加缓冲容量、不动 TLS/scratch）；
    // 其余格式维持 512B 不变，启动延迟零回退。trigger 必须 ≤ caps[i]，MP3 最小 4KB 满足。
    // 【xg96】评估过 2048→4096 后放弃：trigger 是「缓冲见底后重新攒够才放行」的门槛，
    // 贴边网络凹陷期门槛越高越难攒够、反而更易超时补静音，故维持 2048 不动。
    const size_t trigger_bytes = (fmt == Format::MP3) ? 2048 : kTriggerBytes;
    // 【xg86】MP3 路径单独用小抖动缓冲：891 实测 24KB 抖动缓冲 + minimp3 16.3KB
    // scratch + TLS 16KB record 动态缓冲(16.7KB) 三块大连续内存同时在线，把 largest
    // 从起播 ~23552 压到 3072 → frame.assign(4608) 全被 xg85 兜底丢弃、TLS
    // alloc(16749) 失败(read error -0x008D) 断流。MP3 是连续 HTTP 流(非 m3u8 分片)，
    // 8KB≈256ms 缓冲足以吸收一般网络抖动，优先 8KB、逐级降 8→4KB，腾出 ~16KB
    // 连续块让 largest 稳定覆盖 frame 4608 与 TLS 16749；其余格式(m3u8/AAC/m4a/flac)
    // 维持 32→24→16KB 不变，抗网络空档能力零回退。绝不因降级 abort。
    // 【xg92】MP3 缓冲恢复加大：xg89 移除 minimp3 16.3KB scratch、xg90 释放预置 AAC
    // 20.7KB 后，xg86 时代「24KB 抖动 + 16.3KB scratch + 16.7KB TLS」三块 16KB 互斥
    // 已解除，实测稳态 largest 15360~22528（xg86 时仅 3072~7680）。CPU 已治好
    // (36~44%)、TLS 已稳，但 8KB(256ms) 缓冲在 96kbps(≈12KB/s) 贴边波动网络下
    // 每 ~550ms 见底一次（PCM underrun 21→41→61 规律性补 16ms 静音 = 规律性卡顿）。
    // 改按 16→12→8→4KB 分级自适应加大，并用「申请后仍给 TLS 16749 留足余量」实测
    // 校验（TLS 缓冲此时尚未分配，在 Mp3Player::Run 建连时才申请），不满足即删除降级，
    // 保证绝不因扩缓冲把原本能播的电台改坏。其余格式维持 32→24→16KB 不变。
    // 【xg94】回退 xg93 的 32KB 整块连续缓冲，恢复 xg92 已验证稳定档位：
    // xg93 实测日志钉死——PCM 32768 整块建好后 largest 仅剩 27648(85326)，随后
    // Mp3Player::Run 建连时 TLS 动态 RX 16749B + ByteRing 8K + stream 12K + pcm 4608
    // 等连续分配把 largest 压到 8704，连 TLS 16749/8054 与 ESP_MP3_DEC 初始化(ret 10)
    // 都失败 → read error -0x008D → 仅解 31 帧即 drained 退出（播几秒掉出来）。
    // 根因：C3 无 PSRAM，TLS 动态 RX 缓冲 16749B(CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=16384)
    // 是绕不开的最大连续块硬需求，与 xStreamBuffer 一整块连续 PCM 缓冲争抢同一 largest，
    // 简单加大连续缓冲必然挤爆 TLS。16KB 已是 TLS 16384 约束下的安全上限：
    // 16K 建好后 largest≈44032，扣后续 ByteRing4K+stream8K+pcm4.6K+frame2.3K+chunks2K
    // ≈21K + TLS 16749 ≈37.7K，仍有余量；32K 则 27648 < 37.7K 必崩。
    // 恢复 xg92 优先档 {16K,12K,8K}+TLS 留余量 16749+2048，保底 {8K,4K}，绝不更差。
    // 若确需为 320kbps 更大缓冲，须降 CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN(全量编译、影响
    // 全部 TLS)或改用非连续分块缓冲，另行评估，不在本次报障修复内。
    // 【xg99】plain_http(无 TLS 16749 连续块)时把连续块额度优先让给「网络侧 ByteRing
    // 预取」而非继续堆 PCM：实测 320/256kbps http 台卡的根因是 Mp3Player 网络侧
    // ByteRing 仅 4KB(4 个 chunk)，频繁背压→TCP 窗口归零→平均吞吐上不去，而 M3u8
    // 流畅靠的是 64~100KB 整段分片预取。PCM 与 ByteRing 争抢同一 ~44KB 连续块，
    // 若 PCM 贪 32KB，ByteRing 只能退到 2KB 反而不如原来；故 plain_http 时 PCM
    // 收敛到已验证的 16KB 稳档(留 14K 给 ByteRing+后续)，由 ByteRing 分级加大到
    // 12~16KB(见 mp3_player.cc)。HTTPS MP3 维持 xg94 稳定档不变。
    // 其余格式维持 32→24→16KB 不变。
    // 【xg113】切回 Helix 后恢复 xg105 Helix 版预算：xg107 的 24→20→16 加大档前提是
    // 「官方 pvmp3 状态仅 1968B」，而 Helix 定点状态需 malloc 约 20~24KB(总堆占用)，
    // 必须把连续块/总堆让给解码器；故 plain_http PCM 档收敛回 16→12→8KB、
    // pcm_margin 回 14K，配合 mp3_player.cc ByteRing 8→4→2KB(+12K 校验)。
    // 否则 PCM24K+ByteRing12K 只剩十几 KB，Helix MP3InitDecoder 会因堆不足打不开。
    // 每档仍按「分配后剩余 largest」校验、逐级降级；HTTPS/其余格式不动。
    static constexpr size_t kPcmBufCapsMp3[] = {16 * 1024, 12 * 1024, 8 * 1024};
    static constexpr size_t kPcmBufCapsMp3Fallback[] = {8 * 1024, 4 * 1024};
    static constexpr size_t kPcmBufCapsOther[] = {32 * 1024, 24 * 1024, 16 * 1024};
    StreamBufferHandle_t pcm_stream = nullptr;
    size_t pcm_buf_bytes = 0;
    auto try_caps = [&](const size_t* caps, size_t caps_n, size_t margin) {
        for (size_t i = 0; i < caps_n; ++i) {
            if (trigger_bytes > caps[i]) continue;  // 触发阈值不得超过缓冲容量
            StreamBufferHandle_t trial = xStreamBufferCreate(caps[i], trigger_bytes);
            if (!trial) continue;
            if (margin) {
                // 预留后续连续分配余量：HTTPS 含 TLS 动态 RX 16749B；plain_http
                // 不含 TLS，留 14K 给 ByteRing + 下游刚性分配
                size_t left = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                if (left < margin) {
                    vStreamBufferDelete(trial);
                    continue;
                }
            }
            pcm_stream = trial;
            pcm_buf_bytes = caps[i];
            return true;
        }
        return false;
    };
    if (fmt == Format::MP3) {
        // plain_http 留 14K(ByteRing + 后续分配，Helix 状态另占总堆 ~20-24K)，HTTPS 留 16749+2048
        const size_t pcm_margin = plain_http ? 14 * 1024 : (16749 + 2048);
        if (!try_caps(kPcmBufCapsMp3, 3, pcm_margin)) {
            try_caps(kPcmBufCapsMp3Fallback, 2, 0);
        }
    } else {
        try_caps(kPcmBufCapsOther, 3, 0);
    }
    if (pcm_stream) {
        // @16kHz 单声道 = 32000 B/s，bytes/32 ≈ 毫秒
        ESP_LOGI(TAG, "PCM jitter buffer: %u bytes (~%u ms @16kHz mono)",
                 (unsigned)pcm_buf_bytes, (unsigned)(pcm_buf_bytes / 32));
    }
    SemaphoreHandle_t aout_done_sem = xSemaphoreCreateBinary();
    if (!pcm_stream || !aout_done_sem) {
        ESP_LOGE(TAG, "Cannot create PCM jitter buffer");
        if (pcm_stream) vStreamBufferDelete(pcm_stream);
        if (aout_done_sem) vSemaphoreDelete(aout_done_sem);
        if (!IsStopped(generation)) codec->EnableOutput(false);
        return;
    }
    std::atomic<bool> producer_done{false};
    struct AoutCtx {
        RadioPlayer* player;
        unsigned generation;
        StreamBufferHandle_t stream;
        AudioCodec* codec;
        std::atomic<bool>* producer_done;
        SemaphoreHandle_t done_sem;
    } aout_ctx{this, generation, pcm_stream, codec, &producer_done, aout_done_sem};
    if (xTaskCreate([](void* arg) {
            auto* c = static_cast<AoutCtx*>(arg);
            std::vector<uint8_t> buf(1024);  // 512 samples，单次写 I2S 16~32ms
            // 【xg87】欠载计数：用于日志节流，确认颤音是否为缓冲见底所致
            unsigned underruns = 0;
            // 【xg88】欠载补静音平滑淡出：记住上一次真实输出的末采样，欠载时前 32 样本
            // 从它线性淡出到 0 再接静音，避免「有信号→硬切 0」的阶跃爆音/咔哒感
            // 【xg101】补上对称淡入：4732 收音机 Utils.cpp:muteOn()/volumeFade() 早已查明
            // 「电平阶跃才是功放发出 thump/咔嚓声的根因，短斜坡把它变成柔和淡变」，解除静音
            // 后还 delay(20) 等功放输入稳定再用软斜坡拉回。本板 xg88 只做了进入欠载的淡出，
            // 恢复时静音 0 直接跳回真实波形仍是电平阶跃 → 320/256 贴边网络每 ~150ms 欠载
            // 一次就「咔嚓」一声、连成持续咔嚓声。这里欠载补静音后置位 need_fade_in，下一块
            // 真实 PCM 开头从 0 线性淡入，构成「淡出→静音→淡入」完整对称斜坡，根治咔嚓声。
            int16_t last_sample = 0;
            bool need_fade_in = false;
            constexpr size_t kFadeSamples = 80;  // 80 samples @16kHz = 5ms 斜坡（对齐 xiaoling 5ms 淡变）
            while (true) {
                if (c->player->IsStopped(c->generation)) break;
                size_t got = xStreamBufferReceive(c->stream, buf.data(), buf.size(), pdMS_TO_TICKS(100));
                if (got >= 2) {
                    // 暂停时停播并保留缓冲内容，恢复后接着播
                    while (c->player->IsPaused() && !c->player->IsStopped(c->generation)) {
                        vTaskDelay(pdMS_TO_TICKS(100));
                    }
                    if (c->player->IsStopped(c->generation)) break;
                    got &= ~size_t(1);  // 对齐到偶数字节
                    std::vector<int16_t> pcm(reinterpret_cast<int16_t*>(buf.data()),
                                             reinterpret_cast<int16_t*>(buf.data() + got));
                    if (need_fade_in) {
                        // 【xg101】欠载恢复淡入：从 0 线性升到真实首采样，消除「静音→起音」阶跃
                        const size_t fade = kFadeSamples < pcm.size() ? kFadeSamples : pcm.size();
                        for (size_t i = 0; i < fade; ++i) {
                            pcm[i] = static_cast<int16_t>(static_cast<int32_t>(pcm[i]) * (int)i / (int)fade);
                        }
                        need_fade_in = false;
                    }
                    last_sample = pcm.back();
                    c->codec->OutputData(pcm);
                } else if (c->producer_done->load()) {
                    break;
                } else {
                    // 【xg87】抖动缓冲见底（100ms 无数据且生产者仍在）：891 在 CPU 81~93%
                    // + 网络 down 7~24KB/s 波动下，8KB(256ms) 缓冲偶发欠载，旧代码空转不写
                    // I2S，MAX98357A DMA 读空/重复末采样造成一颤一颤的断续感。这里补一小段
                    // 静音维持 I2S 连续（不占额外大块内存），避免硬断流爆音；每 20 次打一条
                    // 日志便于确认欠载频率。
                    // 【xg88】补静音改 2ms 线性淡出 + 14ms 静音，消除硬切阶跃；配合 xg88
                    // 整数余数递推重采样减负 + 优先级倒置修正，欠载频率应显著下降。若仍
                    // 频繁则需换定点解码器（方案1），而非继续扩缓冲（8KB 已是 TLS 16749 上限）。
                    // 【xg101】淡出由 2ms 加长到 5ms(kFadeSamples)，与恢复淡入对称；并置位
                    // need_fade_in 触发下一块真实 PCM 淡入，两端斜坡共同消除咔嚓 thump。
                    if (++underruns % 20 == 1) {
                        ESP_LOGW(TAG, "PCM underrun: %u (pad 16ms silence)", underruns);
                    }
                    std::vector<int16_t> pad(256, 0);  // 256 samples @16kHz = 16ms
                    const size_t fade = kFadeSamples < pad.size() ? kFadeSamples : pad.size();
                    for (size_t i = 0; i < fade; ++i) {
                        pad[i] = static_cast<int16_t>(static_cast<int32_t>(last_sample) * (int)(fade - i) / (int)fade);
                    }
                    c->codec->OutputData(pad);
                    need_fade_in = true;
                }
            }
            xSemaphoreGive(c->done_sem);
            vTaskDelete(nullptr);
        }, "radio_aout", 4096, &aout_ctx, 5, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Cannot create radio aout task");
        vStreamBufferDelete(pcm_stream);
        vSemaphoreDelete(aout_done_sem);
        if (!IsStopped(generation)) codec->EnableOutput(false);
        return;
    }

    // 生产者入队：缓冲满时阻塞等待消费者腾空间（自然背压），每 100ms 检查停止
    auto enqueue = [&](std::vector<int16_t>& pcm) {
        const uint8_t* ptr = reinterpret_cast<const uint8_t*>(pcm.data());
        size_t left = pcm.size() * sizeof(int16_t);
        while (left > 0 && !IsStopped(generation)) {
            size_t sent = xStreamBufferSend(pcm_stream, ptr, left, pdMS_TO_TICKS(100));
            ptr += sent;
            left -= sent;
        }
    };
#endif

    auto output = [&](std::vector<int16_t>& pcm, const esp_audio_dec_info_t& info) {
        while (paused_.load() && !IsStopped(generation)) {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait_for(lock, std::chrono::milliseconds(100));
        }
        if (IsStopped(generation) || !codec->output_enabled() || pcm.empty()) return;
        // 【xg70】只读记录解码出的码率/采样率（首帧及后续变化），供 Web 面板显示
        if (info.bitrate > 0) {
            uint32_t kbps = info.bitrate / 1000;
            if (kbps > 0) s_last_bitrate_kbps.store(kbps);
        }
        if (info.sample_rate > 0) s_last_sample_rate.store(info.sample_rate);
        if (info.channel == 2) {
            std::vector<int16_t> mono(pcm.size() / 2);
            for (size_t i = 0; i < mono.size(); ++i) {
                mono[i] = (int16_t)(((int32_t)pcm[i * 2] + pcm[i * 2 + 1]) / 2);
            }
            pcm = std::move(mono);
        }
        const uint32_t dst_rate = (uint32_t)codec->output_sample_rate();
        if (info.sample_rate != dst_rate) {
            bool used_official = false;
#if defined(CONFIG_IDF_TARGET_ESP32C3) || defined(CONFIG_IDF_TARGET_ESP32)
            // 【xg53】优先官方 esp_ae_rate_cvt：complexity=1(最低内存档) + PERF_TYPE_MEMORY。
            // 官方库对 44100->16000 需 <42k，仍可能超 C3 最大连续块 22528B；
            // 打不开就置 official_unavailable 回退插值，绝不每帧重试刷 46084 错误。
            // 【xg85】官方库 open 成功也会一次性吃掉 ~16KB 连续块：891 MP3(48000->16000)
            // 起播时官方 resampler 打开后 largest 从 ~21504 掉到 5120，下一帧 Mp3Player
            // frame.assign(4608B) 的 operator new 失败 -> bad_alloc -> abort（ELF 8fc55e54a）。
            // 故 open 前预检当前最大连续块：连「官方所需 + 解码/输出余量」都拿不出时，
            // 直接跳过官方回退零大块的低内存插值，绝不因装官方 resampler 把堆打空。
            // 【xg102】C3 无 PSRAM 下彻底禁用官方 esp_ae_rate_cvt(MEMORY 档)：
            // 日志实证（对比 xg100 与 xg101 固件两份 320kbps 日志）：起播瞬间 largest
            // 若较充裕(28672≥26624)，官方 MEMORY 重采样器会打开并常驻吃掉 ~10KB 连续块，
            // 叠加 16K ByteRing 把 largest 从 21504 打散到 11264，网络侧连续块分配受阻、
            // down 从 40KB/s 一路塌到 1.6KB/s、PCM underrun 持续；而 xg100 跳过官方重采样、
            // 走低内存整数插值 + 8K ByteRing 时 largest 稳在 20480、down 稳在 40KB/s。
            // 故 C3 一律强制走零大块的低内存整数插值重采样，不再因堆偶尔宽裕误入高档分支。
            // 下方原实现保留以便日后若加 PSRAM 一键恢复（把 false 改 true）。
            constexpr bool kAllowOfficialResamplerOnC3 = false;
            if (kAllowOfficialResamplerOnC3 && !official_unavailable) {
                if (official_resampler && (official_src != info.sample_rate || official_dst != dst_rate)) {
                    esp_ae_rate_cvt_close(official_resampler);
                    official_resampler = nullptr;
                }
                if (!official_resampler) {
                    const size_t largest_now =
                        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                    // 官方 complexity=1 需约 16KB 连续块 + 每帧解码/输出缓冲约 8KB 余量
                    if (largest_now < 26 * 1024) {
                        official_unavailable = true;
                        ESP_LOGW(TAG, "Skip official resampler: low largest block (%u < 26624), use low-mem interpolation",
                                 (unsigned)largest_now);
                    }
                }
                if (!official_resampler && !official_unavailable) {
                    esp_ae_rate_cvt_cfg_t rate_cfg = {};
                    rate_cfg.src_rate = info.sample_rate;
                    rate_cfg.dest_rate = dst_rate;
                    rate_cfg.channel = 1;
                    rate_cfg.bits_per_sample = 16;
                    rate_cfg.complexity = 1;
                    rate_cfg.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_MEMORY;
                    esp_ae_err_t err = esp_ae_rate_cvt_open(&rate_cfg, &official_resampler);
                    if (err == ESP_AE_ERR_OK && official_resampler) {
                        official_src = info.sample_rate;
                        official_dst = dst_rate;
                        ESP_LOGI(TAG, "Official resampler: %lu -> %lu Hz (complexity=1, MEMORY)",
                                 (unsigned long)info.sample_rate, (unsigned long)dst_rate);
                    } else {
                        official_resampler = nullptr;
                        official_unavailable = true;
                        ESP_LOGW(TAG, "Official resampler open failed (%d), fallback to low-mem interpolation",
                                 (int)err);
                    }
                }
                if (official_resampler) {
                    uint32_t max_samples = 0;
                    if (esp_ae_rate_cvt_get_max_out_sample_num(official_resampler, pcm.size(), &max_samples) == ESP_AE_ERR_OK
                        && max_samples > 0) {
                        std::vector<int16_t> converted(max_samples);
                        uint32_t actual = max_samples;
                        esp_ae_err_t err = esp_ae_rate_cvt_process(official_resampler,
                                              (esp_ae_sample_t)pcm.data(), pcm.size(),
                                              (esp_ae_sample_t)converted.data(), &actual);
                        if (err == ESP_AE_ERR_OK && actual > 0) {
                            converted.resize(actual);
                            pcm = std::move(converted);
                            used_official = true;
                        } else {
                            esp_ae_rate_cvt_close(official_resampler);
                            official_resampler = nullptr;
                            official_unavailable = true;
                            ESP_LOGW(TAG, "Official resampler process failed (%d), fallback to low-mem interpolation",
                                     (int)err);
                        }
                    }
                }
            }
#endif
            if (!used_official) {
                if (resampler.src_rate != info.sample_rate || resampler.dest_rate != dst_rate ||
                    resampler.hermite != use_hermite) {
                    resampler.Reset(info.sample_rate, dst_rate, use_hermite);
                    ESP_LOGI(TAG, "Low-mem resampler: %lu -> %lu Hz (%s)",
                             (unsigned long)info.sample_rate, (unsigned long)dst_rate,
                             use_hermite ? "Hermite" : "linear");
                }
                pcm = resampler.Process(pcm);
            }
        }
        if (!pcm.empty()) {
#if defined(CONFIG_IDF_TARGET_ESP32C3) || defined(CONFIG_IDF_TARGET_ESP32)
            enqueue(pcm);
#else
            codec->OutputData(pcm);
#endif
        }
    };

    // 【xg86】probe/fmt 已提前到函数开头（抖动缓冲分配之前），此处直接用
    bool ok = false;
    // 【xg70】记录编码类型（与探测格式一致）：1=MP3 2=AAC 3=FLAC
    switch (fmt) {
        case Format::M3U8:
            s_last_codec_kind.store(2);  // HLS 分片为 AAC
            M3u8Player::Run(url, output, generation);
            ok = true;
            break;
        case Format::MP3:
            s_last_codec_kind.store(1);
            Mp3Player::Run(url, output, generation, head_start);
            ok = true;
            break;
        case Format::M4A:
            s_last_codec_kind.store(2);
            M4aPlayer::Run(url, output, generation);
            ok = true;
            break;
        case Format::FLAC:
            s_last_codec_kind.store(3);
            FlacPlayer::Run(url, output, generation);
            ok = true;
            break;
        default:
            ESP_LOGE(TAG, "Unknown format for %s", url.c_str());
            break;
    }

#if defined(CONFIG_IDF_TARGET_ESP32C3) || defined(CONFIG_IDF_TARGET_ESP32)
    // 生产者已结束：置位让消费者排空缓冲后退出，再销毁资源
    producer_done = true;
    xSemaphoreTake(aout_done_sem, pdMS_TO_TICKS(3000));
    vSemaphoreDelete(aout_done_sem);
    vStreamBufferDelete(pcm_stream);
    ESP_LOGI(TAG, "PCM jitter buffer drained, aout stopped");
#endif
    if (official_resampler) esp_ae_rate_cvt_close(official_resampler);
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
    s_last_bitrate_kbps.store(0);
    s_last_codec_kind.store(0);
    s_last_sample_rate.store(0);
    cv_.notify_all();
    if (auto* codec = Board::GetInstance().GetAudioCodec()) codec->EnableOutput(false);
}
RadioPlayer::RadioPlayer() = default;
