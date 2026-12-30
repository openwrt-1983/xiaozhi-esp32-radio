#include "helix_mp3_dec.h"

#include <cstring>
#include <new>

extern "C" {
#include "mp3dec.h"
}

// 【xg104】Helix HMP3DECODER 定点解码器适配层（与 4732 ESP32AudioI2S 同源）。
// 替代官方 esp_audio_codec 的 pvmp3，供 C3 无 PSRAM 平台 A/B 对比。
// 纯 C 定点、零软浮点、零 PSRAM 依赖；状态 MP3DecInfo 由 MP3InitDecoder() 在
// 内部堆 calloc（约 20~24KB，含 Huffman/IMDCT/Subband 工作区），比 pvmp3 的
// 1968B 状态大，但同样无需 51KB 连续块。
// 接口签名与 esp_mp3_dec_* 同构，复用 esp_audio_dec_* 数据类型，调用链零改动。
// MP3Decode 要求帧边界输入（useSize=0 表示按 bytesLeft 走内部 bit reservoir），
// mp3_player.cc 的 ParseMp3FrameHeader 已保证喂入完整 Layer III 帧。

namespace {
struct HelixMp3Dec {
    HMP3Decoder decoder;
    MP3FrameInfo last_info;
};

// MPEG1 Layer III 单帧 PCM 上限：1152 samples × 2 ch × 2B = 4608B
constexpr uint32_t kMaxFramePcmBytes = 1152 * 2 * sizeof(int16_t);
}  // namespace

esp_audio_err_t helix_mp3_dec_open(void *cfg, uint32_t cfg_sz, void **dec_handle) {
    if (!dec_handle) return ESP_AUDIO_ERR_INVALID_PARAMETER;
    *dec_handle = nullptr;
    (void)cfg;
    (void)cfg_sz;
    auto *ctx = new (std::nothrow) HelixMp3Dec();
    if (!ctx) return ESP_AUDIO_ERR_MEM_LACK;
    ctx->decoder = MP3InitDecoder();
    if (!ctx->decoder) {
        delete ctx;
        return ESP_AUDIO_ERR_MEM_LACK;
    }
    std::memset(&ctx->last_info, 0, sizeof(ctx->last_info));
    *dec_handle = ctx;
    return ESP_AUDIO_ERR_OK;
}

esp_audio_err_t helix_mp3_dec_decode(void *dec_handle,
                                     esp_audio_dec_in_raw_t *raw,
                                     esp_audio_dec_out_frame_t *frame,
                                     esp_audio_dec_info_t *dec_info) {
    if (!dec_handle || !raw || !frame || !raw->buffer || !frame->buffer) {
        return ESP_AUDIO_ERR_INVALID_PARAMETER;
    }
    if (frame->len < kMaxFramePcmBytes) {
        frame->needed_size = kMaxFramePcmBytes;
        return ESP_AUDIO_ERR_BUFF_NOT_ENOUGH;
    }
    auto *ctx = static_cast<HelixMp3Dec *>(dec_handle);
    unsigned char *inbuf = raw->buffer;
    int bytes_left = static_cast<int>(raw->len);
    // useSize=0：交给 Helix 内部 bit reservoir 处理，成功解一帧后推进 inbuf / bytesLeft
    int err = MP3Decode(ctx->decoder, &inbuf, &bytes_left,
                        reinterpret_cast<short *>(frame->buffer), 0);
    raw->consumed = static_cast<uint32_t>(raw->len) - static_cast<uint32_t>(bytes_left);
    if (err != ERR_MP3_NONE) {
        if (err == ERR_MP3_INDATA_UNDERFLOW || err == ERR_MP3_MAINDATA_UNDERFLOW) {
            return ESP_AUDIO_ERR_DATA_LACK;
        }
        return ESP_AUDIO_ERR_FAIL;
    }
    MP3GetLastFrameInfo(ctx->decoder, &ctx->last_info);
    const MP3FrameInfo &fi = ctx->last_info;
    // Helix outputSamps 已含声道数（MPEG1 stereo=2304）；bitsPerSample 固定 16
    frame->decoded_size = static_cast<uint32_t>(fi.outputSamps) * sizeof(int16_t);
    if (dec_info) {
        dec_info->sample_rate = static_cast<uint32_t>(fi.samprate);
        dec_info->bits_per_sample = static_cast<uint8_t>(fi.bitsPerSample);
        dec_info->channel = static_cast<uint8_t>(fi.nChans);
        dec_info->bitrate = static_cast<uint32_t>(fi.bitrate * 1000);  // kbps -> bps
        dec_info->frame_size = static_cast<uint32_t>(fi.outputSamps);
    }
    return ESP_AUDIO_ERR_OK;
}

esp_audio_err_t helix_mp3_dec_close(void *dec_handle) {
    if (!dec_handle) return ESP_AUDIO_ERR_OK;
    auto *ctx = static_cast<HelixMp3Dec *>(dec_handle);
    if (ctx->decoder) MP3FreeDecoder(ctx->decoder);
    delete ctx;
    return ESP_AUDIO_ERR_OK;
}
