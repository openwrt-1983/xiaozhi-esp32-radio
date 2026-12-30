#ifndef HELIX_AAC_DEC_H
#define HELIX_AAC_DEC_H

// Helix AAC-LC 定点解码器适配器：接口与 esp_audio_dec_* 同构，复用其数据类型，
// 使 m3u8_player / radio_player 的回调签名与调用链保持不变。
// 状态约 20.7KB，替代 esp_audio_codec 的 voaac（51.2KB 连续内存），适配无 PSRAM 的 ESP32-C3。
#include <esp_audio_dec.h>

esp_audio_err_t helix_aac_dec_open(esp_audio_dec_handle_t* out);
esp_audio_err_t helix_aac_dec_process(esp_audio_dec_handle_t decoder,
                                      esp_audio_dec_in_raw_t* raw,
                                      esp_audio_dec_out_frame_t* frame);
esp_audio_err_t helix_aac_dec_get_info(esp_audio_dec_handle_t decoder,
                                       esp_audio_dec_info_t* info);
void helix_aac_dec_close(esp_audio_dec_handle_t decoder);

#endif
