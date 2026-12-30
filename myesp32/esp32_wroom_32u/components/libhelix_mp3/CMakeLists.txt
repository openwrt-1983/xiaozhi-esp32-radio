# ============================================================================
# libhelix_mp3 —— RealNetworks Helix 定点 MP3 解码器（vendored 本地组件）
# ----------------------------------------------------------------------------
# 来源：chmorgan/esp-libhelix-mp3（Arduino ESP32 core 预编译
#       libchmorgan__esp-libhelix-mp3.a，esp32c3 RISC-V RVC soft-float ABI），
#       与 4732 ESP32AudioI2S/src/mp3_decoder 同源 Helix HMP3DECODER 定点内核。
# 许可证：RPSL-1.0 / RCSL-1.0 双许可；mp3dec.h 保留 RealNetworks 版权头。
#         同 libhelix_aac，本组件非 Apache-2.0，商用前需留意。
#
# 纯 C 定点、零 PSRAM 依赖，供无 PSRAM 的 ESP32-C3 替换官方 esp_audio_codec
# 的 pvmp3 做 A/B 对比。仅 C3 目标注册；S3 空组件不影响。
#
# 用 target_link_libraries 直接链入预编译 .a（IDF 6 idf_component_register
# 无 PREBUILT_LIBRARIES 参数）；INTERFACE 让依赖本组件的 main 链接时带上 .a。
# ============================================================================

# 仅 C3 / 经典 ESP32（WROOM-32U）目标注册；其他目标（如 S3）注册空组件。
# lib/ 内为 Xtensa(esp32) 版预编译库，与 include/mp3dec.h 符号一致，供 helix_mp3_dec.cc 使用。
if(NOT CONFIG_IDF_TARGET_ESP32C3 AND NOT CONFIG_IDF_TARGET_ESP32)
    idf_component_register()
    return()
endif()

idf_component_register(
    INCLUDE_DIRS "include")

target_link_libraries(${COMPONENT_LIB} INTERFACE
    "${CMAKE_CURRENT_LIST_DIR}/lib/libchmorgan__esp-libhelix-mp3.a")
