#ifndef FLAC_PLAYER_H
#define FLAC_PLAYER_H

#include <string>
#include <functional>
#include "esp_audio_dec.h"

// FLAC 直连流播放模块：HTTP 连接 + FLAC 解码。
// 电台几乎不用 FLAC（码率太高），主要给本地文件播放用。
class FlacPlayer {
public:
    static void Run(const std::string& url,
                   const std::function<void(std::vector<int16_t>&,
                                            const esp_audio_dec_info_t&)>& output,
                   unsigned generation);
};

#endif
