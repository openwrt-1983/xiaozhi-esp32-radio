// minimp3 符号隔离包装头。
// espressif__esp_audio_codec v2.5.0 的 libesp_audio_codec.a(esp_mp3_dec.c.obj)
// 已内置同名全局符号 mp3dec_init / mp3dec_decode_frame / mp3dec_f32_to_s16，
// 直接编译官方 minimp3.h 会链接报 multiple definition，且无法保证与其 ABI 一致。
// 这里把我们要编译的这一份重命名为 radio_mp3dec_*，做到完全自洽、零冲突。
#ifndef MINIMP3_RADIO_H
#define MINIMP3_RADIO_H

#define mp3dec_init         radio_mp3dec_init
#define mp3dec_decode_frame radio_mp3dec_decode_frame
#define mp3dec_f32_to_s16   radio_mp3dec_f32_to_s16

#include "minimp3.h"

#endif
