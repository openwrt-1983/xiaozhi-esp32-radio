#include "helix_aac_dec.h"

#include <cstring>
#include <new>

extern "C" {
#include "aacdec.h"
}

// Helix AAC-LC 定点解码器（vendored 组件 libhelix_aac）到 esp_audio_dec_* 的适配层。
// 状态约 20.7KB，替代 esp_audio_codec 的 voaac（51.2KB 连续内存），
// 让无 PSRAM 的 ESP32-C3 在电台模式下有足够堆余量，不再因 largest < 52KB 断流/崩溃。
// 只用于 C3 板级 main 组件；S3 仍走官方 esp_audio_dec_*，互不影响。

namespace {
struct HelixAacDec {
    HAACDecoder decoder;
    AACFrameInfo last_info;
};

// 一帧 AAC-LC 解码输出上限：1024 samples * 2 ch * 2 bytes = 4096B（SBR 未开启）
constexpr uint32_t kMaxFramePcmBytes = AAC_MAX_NSAMPS * AAC_MAX_NCHANS * sizeof(int16_t);
}  // namespace

esp_audio_err_t helix_aac_dec_open(esp_audio_dec_handle_t* out) {
    if (!out) return ESP_AUDIO_ERR_INVALID_PARAMETER;
    *out = nullptr;
    auto* ctx = new (std::nothrow) HelixAacDec();
    if (!ctx) return ESP_AUDIO_ERR_MEM_LACK;
    ctx->decoder = AACInitDecoder();
    if (!ctx->decoder) {
        delete ctx;
        return ESP_AUDIO_ERR_MEM_LACK;
    }
    // HLS/TS 分片里的 AAC 均为 ADTS 封装；显式固定格式，避免首帧自动探测分支
    if (AACSetFormat(ctx->decoder, AAC_FF_ADTS) != ERR_AAC_NONE) {
        AACFreeDecoder(ctx->decoder);
        delete ctx;
        return ESP_AUDIO_ERR_FAIL;
    }
    std::memset(&ctx->last_info, 0, sizeof(ctx->last_info));
    *out = ctx;
    return ESP_AUDIO_ERR_OK;
}

esp_audio_err_t helix_aac_dec_process(esp_audio_dec_handle_t handle,
                                      esp_audio_dec_in_raw_t* raw,
                                      esp_audio_dec_out_frame_t* frame) {
    if (!handle || !raw || !frame || !raw->buffer || !frame->buffer) {
        return ESP_AUDIO_ERR_INVALID_PARAMETER;
    }
    if (frame->len < kMaxFramePcmBytes) {
        frame->needed_size = kMaxFramePcmBytes;
        return ESP_AUDIO_ERR_BUFF_NOT_ENOUGH;
    }
    auto* ctx = static_cast<HelixAacDec*>(handle);
    unsigned char* inbuf = raw->buffer;
    int bytes_left = static_cast<int>(raw->len);
    // AACDecode 仅在整帧成功时推进 inbuf/bytesLeft；UNDERFLOW 时保持不变
    int err = AACDecode(ctx->decoder, &inbuf, &bytes_left,
                        reinterpret_cast<short*>(frame->buffer));
    raw->consumed = static_cast<uint32_t>(raw->len) - static_cast<uint32_t>(bytes_left);
    if (err != ERR_AAC_NONE) {
        if (err == ERR_AAC_INDATA_UNDERFLOW || err == ERR_AAC_INDATA_HEADER_UNDERFLOW) {
            return ESP_AUDIO_ERR_DATA_LACK;
        }
        return ESP_AUDIO_ERR_FAIL;
    }
    AACGetLastFrameInfo(ctx->decoder, &ctx->last_info);
    frame->decoded_size = static_cast<uint32_t>(ctx->last_info.outputSamps) * sizeof(int16_t);
    return ESP_AUDIO_ERR_OK;
}

esp_audio_err_t helix_aac_dec_get_info(esp_audio_dec_handle_t handle,
                                       esp_audio_dec_info_t* info) {
    if (!handle || !info) return ESP_AUDIO_ERR_INVALID_PARAMETER;
    auto* ctx = static_cast<HelixAacDec*>(handle);
    const AACFrameInfo& fi = ctx->last_info;
    info->sample_rate = static_cast<uint32_t>(fi.sampRateOut);
    info->bits_per_sample = static_cast<uint8_t>(fi.bitsPerSample);
    info->channel = static_cast<uint8_t>(fi.nChans);
    info->bitrate = static_cast<uint32_t>(fi.bitRate);
    info->frame_size = static_cast<uint32_t>(fi.outputSamps);
    return ESP_AUDIO_ERR_OK;
}

void helix_aac_dec_close(esp_audio_dec_handle_t handle) {
    if (!handle) return;
    auto* ctx = static_cast<HelixAacDec*>(handle);
    if (ctx->decoder) AACFreeDecoder(ctx->decoder);
    delete ctx;
}
