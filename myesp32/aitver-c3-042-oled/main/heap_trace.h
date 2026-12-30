#ifndef HEAP_TRACE_H
#define HEAP_TRACE_H

// 堆占用逐模块统计调试钩子（移植自 ats-mini-cn-net 的 HeapTrace.h/.cpp，R560/R618/R647）。
//
// 设计要点（与 ats 一致，安全优先，绝不把播放搞崩）：
//  1) 不改任何库代码、不改 malloc 实现、不装 IDF 的 trace hook
//     （本固件 CONFIG_HEAP_USE_HOOKS 关闭，用不了）。
//  2) 提供 htMalloc(tag, size, caps)：在真正分配成功后，把 (指针, tag, 大小,
//     caps) 登记进一张表；htFree(ptr) 销账。表容量固定，满了就只累计
//     计数不登记指针（统计略偏低，但绝不分配失败/崩溃）。
//  3) 没打 tag 的分配（库内部、栈、lwIP 等）拿不到，用「系统总量 - 已登记」
//     反推，标成「未归类差额」，并在报告里说明这是差额、不是逐笔实测。
//  4) 每个 tag 记录：当前字节、当前块数、峰值字节、累计分配次数；
//     内部堆(MALLOC_CAP_INTERNAL) 和 PSRAM(MALLOC_CAP_SPIRAM) 分开记。
//
// 开关（Web 勾选即启用，不写 NVS / 不进配置导出导入文件）：
//  - 开关存 RTC_NOINIT_ATTR 临时区：软件重启保留、掉电丢失、不落盘；
//  - 勾选后写 RTC 并立即 htSetEnabled(true) 分配登记簿（约 7KB 内部 SRAM），
//    启动时 main.cc 早期 htSetEnabled(htRtcOn()) 恢复；
//  - 关闭态所有 ht* 函数纯透传给 heap_caps_*，零额外内存、零开销。
//  - 仅调试用：查完请取消勾选关掉，避免长期占用内部堆。
//
// 用法：把某处 heap_caps_malloc(size, caps) 改成
//       htMalloc(HT_RADIO_STREAM, size, caps)，对应 free 改成 htFree(p)。
//       常驻、拿不到指针的大块用 htTrackStatic(tag, size, caps) 直接累加。

#include <stddef.h>
#include <stdint.h>

// 运行时开关（RTC 临时区，不进 NVS / 配置文件）
bool  htEnabled();            // 当前是否真正启用（登记簿已分配）
void  htSetEnabled(bool on);  // 运行时启用/关闭：分配/释放登记簿
bool  htRtcOn();              // 读 RTC 临时开关（启动早期用）
void  htRtcSet(bool on);      // 写 RTC 临时开关（Web 提交用，不落盘）

// tag 列表：大头优先，越细越好（与 xiaozhi 音频/网络结构对应）
enum HeapTag : uint8_t {
  HT_UNKNOWN = 0,
  HT_RADIO_STREAM,    // 电台流缓冲 (mp3/m4a/m3u8 stream)
  HT_PCM_RING,        // PCM 环形缓冲
  HT_RESAMPLE,        // 重采样缓冲
  HT_AUDIO_DECODE,    // 音频解码器工作区 (minimp3/AAC)
  HT_AUDIO_SERVICE,   // 音频服务/Opus/唤醒词
  HT_LOG_RING,        // 运行日志环
  HT_WEB_PAGE,        // Web 页面/配置缓冲
  HT_DISPLAY,         // 显示缓冲/LVGL
  HT_ASSETS,          // 语音资源/字体/模型
  HT_PROTOCOL,        // 协议缓冲 (WebSocket/MQTT)
  HT_MISC,            // 其他打过 tag 的小块
  HT_COUNT
};

const char *htTagName(HeapTag tag);

// 带 tag 的分配。caps 传 MALLOC_CAP_* 组合；size 为请求的可用字节数。
// 分配失败返回 nullptr（与 heap_caps_malloc 语义一致）。
void *htMalloc(HeapTag tag, size_t size, uint32_t caps);
void *htCalloc(HeapTag tag, size_t n, size_t size, uint32_t caps);

// 销账并释放。必须配对 htMalloc/htCalloc 返回的指针。
void htFree(void *ptr);

// 给「已经用别的方式分配好」的指针补登记（例如库内部返回的缓冲），
// 只记账不接管释放；对应销毁时用 htUntrack。
void htTrack(void *ptr, size_t size, uint32_t caps, HeapTag tag);
void htUntrack(void *ptr);

// 登记一个「常驻、拿不到指针或不需释放」的固定大小块。只累加统计，
// 不进指针表，因此不能用 htFree 销账——适合开机分配一次、活到重启的缓冲。
void htTrackStatic(HeapTag tag, size_t size, uint32_t caps);

// 生成 /heap 报告。buf 由调用方提供。返回写入字节数（不含结尾 0）。
size_t htReport(char *buf, size_t cap);

#endif // HEAP_TRACE_H
