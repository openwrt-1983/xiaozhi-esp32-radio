#ifndef M4A_PLAYER_H
#define M4A_PLAYER_H

#include <string>
#include <functional>
#include "esp_audio_dec.h"

// M4A/ADTS 直连流播放模块：HTTP 连接 + ADTS 帧同步 + AAC 解码。
// M4A 在电台场景就是裸 ADTS/AAC 流，没有 TS 封装层，比 m3u8 简单。
// 返回值：是否成功起播（解码器打开 + HTTP 连上）。false 供 RadioPlayer
// 判断是否回退按 MP3 重试——无后缀 URL 嗅探有误判可能，
// 且 AAC 解码器在低内存窗口（刚切换模式/旧任务内存未回收完）会打开失败。
class M4aPlayer {
public:
    static bool Run(const std::string& url,
                    const std::function<void(std::vector<int16_t>&,
                                             const esp_audio_dec_info_t&)>& output,
                    unsigned generation);
};

#endif
