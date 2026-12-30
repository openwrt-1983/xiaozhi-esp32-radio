#ifndef M3U8_PLAYER_H
#define M3U8_PLAYER_H

#include <string>
#include <functional>
#include "esp_audio_dec.h"

// HLS/m3u8 播放模块：m3u8 列表解析 + TS 分片流式解封装 + AAC 解码。
// 参考 trip5/ehRadio I2S_Audio 无 PSRAM 降级方案（processWebStreamTS + ts_parsePacket）。
class M3u8Player {
public:
    static void Run(const std::string& url,
                    const std::function<void(std::vector<int16_t>&,
                                             const esp_audio_dec_info_t&)>& output,
                    unsigned generation);
    // 【xg29】C3 无 PSRAM：在 EnterRadioMode 刚释放完 Opus/WakeNet、内部堆最连续时
    // 提前打开 AAC 解码器并缓存，供随后 M3u8Player::Run 复用，避开拉流探测切碎堆后
    // largest < 52KB 导致 "Skip AAC decoder" 无声。退出电台模式时释放缓存。
    static void PrimeAacDecoder();
    static void ReleaseAacDecoder();
};

#endif
