#ifndef MP3_PLAYER_H
#define MP3_PLAYER_H

#include <string>
#include <functional>
#include "esp_audio_dec.h"

// MP3 直连流播放模块：esp_http_client 流式拉取 + minimp3 逐帧解码。
// minimp3 为公共域单头文件解码器（约 6.7KB 状态），自带帧同步 / ID3 跳过 /
// bit reservoir，无 PSRAM 的 C3 上比 esp_audio_codec 内置的 PVMP3 更省内存。
class Mp3Player {
public:
    static void Run(const std::string& url,
                    const std::function<void(std::vector<int16_t>&,
                                             const esp_audio_dec_info_t&)>& output,
                    unsigned generation);
};

#endif
