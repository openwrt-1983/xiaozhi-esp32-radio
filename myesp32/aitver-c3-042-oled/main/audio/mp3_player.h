#ifndef MP3_PLAYER_H
#define MP3_PLAYER_H

#include <string>
#include <functional>
#include "esp_audio_dec.h"

// MP3 直连流播放模块：esp_http_client 流式拉取 + 官方 esp_audio_codec pvmp3 定点解码。
// 【xg89】由浮点 minimp3 换为官方 esp_mp3_dec_*（C3 上 Layer III 走 pvmp3 定点，
// 零软浮点，README 28KB / CPU 8.17%），调用方按 ISO/IEC 11172-3 做帧边界同步；
// 网络拉流与解码用独立任务 + 字节环形缓冲解耦（xg80/81）。
class Mp3Player {
public:
    // 【xg114】head_start：探测阶段已拉到的首段 body（≤4096B），播放前预填进
    // ByteRing，省掉慢链上一次完整建连往返；空向量=无预填（行为同旧版）。
    static void Run(const std::string& url,
                    const std::function<void(std::vector<int16_t>&,
                                             const esp_audio_dec_info_t&)>& output,
                    unsigned generation,
                    const std::vector<uint8_t>& head_start = {});
};

#endif
