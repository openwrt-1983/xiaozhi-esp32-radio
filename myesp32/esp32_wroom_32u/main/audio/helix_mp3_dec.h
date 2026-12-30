#ifndef HELIX_MP3_DEC_H
#define HELIX_MP3_DEC_H

// Helix 定点 MP3 解码器适配器（vendored 组件 libhelix_mp3）：
// 接口与官方 esp_mp3_dec_open/decode/close 完全同构，复用 esp_audio_dec_* 数据类型，
// 使 mp3_player.cc 的调用链、帧同步与输出回调保持不变，仅一行切换解码内核。
#include <esp_audio_dec.h>

esp_audio_err_t helix_mp3_dec_open(void *cfg, uint32_t cfg_sz, void **dec_handle);
esp_audio_err_t helix_mp3_dec_decode(void *dec_handle, esp_audio_dec_in_raw_t *raw,
                                     esp_audio_dec_out_frame_t *frame,
                                     esp_audio_dec_info_t *dec_info);
esp_audio_err_t helix_mp3_dec_close(void *dec_handle);

#endif
