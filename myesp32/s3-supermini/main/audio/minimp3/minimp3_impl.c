// minimp3 实现单元（公共域单头文件解码器，lieff/minimp3 @ 0dd168c43a41）
// 按官方 README：MINIMP3_IMPLEMENTATION 只在恰好一个源文件里定义。
// MINIMP3_ONLY_MP3 去掉 MP1/MP2 解码代码，缩小 flash 占用。
#define MINIMP3_ONLY_MP3
#define MINIMP3_IMPLEMENTATION
#include "minimp3_radio.h"
