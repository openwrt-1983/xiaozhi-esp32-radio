# ============================================================================
# libhelix_aac —— RealNetworks 定点 HE-AAC 解码器（vendored 本地组件）
# ----------------------------------------------------------------------------
# 来源：https://gitee.com/runxiu123/night-player-fake-pod-nano （components/libhelix-aac），
#       上游为 Helix DNA Technology 的 fixpt AAC 解码器（同 open-vela/external_libhelix-aac）。
# 许可证：RPSL-1.0 / RCSL-1.0 双许可；每个 vendored 源文件的 RealNetworks 版权头均原样保留。
#         **本组件不是 Apache-2.0，也不在项目 MIT 许可覆盖范围内**，商用前需留意。
#
# 只编译 AAC-LC 需要的核心源文件；SBR/PS 未开启（AAC_ENABLE_SBR 未定义）。
# 相较 esp_audio_codec 的 voaac（51.2KB 连续内存），Helix 状态约 20.7KB，
# 专为无 PSRAM 的 ESP32-C3 电台 AAC-LC 解码设计。
#
# -O2 保证解码实时性；-fno-strict-aliasing 防止定点代码类型双关被误优化；
# -w 屏蔽第三方老代码告警（IDF 默认 -Werror）。
# -DCONFIG_LIB_HELIX_AAC_PNS=1 打开 AAC-LC 的 PNS 工具（pns.c 实现由该宏保护）。
# -DUSE_DEFAULT_STDLIB=1 让 buffers.c 使用标准 <stdlib.h> 而非上游 hlxclib/stdlib.h。
# ============================================================================

# 仅 C3 / 经典 ESP32（WROOM-32U，无 PSRAM）目标注册；其他目标（如 S3）注册空组件。
# 纯 C 定点源码，Xtensa(esp32) 与 RISC-V(esp32c3) 均可编译，需导出 include 供 main/audio/helix_aac_dec.cc 使用。
if(NOT CONFIG_IDF_TARGET_ESP32C3 AND NOT CONFIG_IDF_TARGET_ESP32)
    idf_component_register()
    return()
endif()

set(HELIX_AAC_SRCS
    "src/aacdec.c"
    "src/aactabs.c"
    "src/bitstream.c"
    "src/buffers.c"
    "src/dct4.c"
    "src/decelmnt.c"
    "src/dequant.c"
    "src/fft.c"
    "src/filefmt.c"
    "src/huffman.c"
    "src/hufftabs.c"
    "src/imdct.c"
    "src/noiseless.c"
    "src/pns.c"
    "src/stproc.c"
    "src/tns.c"
    "src/trigtabs.c")

idf_component_register(
    SRCS ${HELIX_AAC_SRCS}
    INCLUDE_DIRS "include")

set_source_files_properties(${HELIX_AAC_SRCS} PROPERTIES
    COMPILE_OPTIONS "-O2;-fno-strict-aliasing;-w;-DCONFIG_LIB_HELIX_AAC_PNS=1;-DUSE_DEFAULT_STDLIB=1")
