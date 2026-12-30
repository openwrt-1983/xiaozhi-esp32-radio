#include "heap_trace.h"

#include <esp_heap_caps.h>
#include <esp_attr.h>      // RTC_NOINIT_ATTR 临时开关（掉电丢失）
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// 移植自 ats-mini-cn-net/ats-mini/HeapTrace.cpp（R560/R618/R647），
// 按 xiaozhi-esp32-radio（ESP-IDF 6.1，无Arduino依赖）适配：
//  - 去掉 NetRadio.h / netRadioTaskStack() 依赖，逐任务栈直接走 vTaskList；
//  - 开关存 RTC_NOINIT_ATTR 临时区，不进 NVS/配置导出导入文件；
//  - 关闭态全函数纯透传，零额外内存、行为与加钩子前完全一致。
#define HT_RTC_MAGIC 0x48545452ul  // "HTTR"
RTC_NOINIT_ATTR static uint32_t htRtcMagic;
RTC_NOINIT_ATTR static uint32_t htRtcFlag;

bool htRtcOn()
{
  return (htRtcMagic == HT_RTC_MAGIC) && (htRtcFlag != 0);
}

void htRtcSet(bool on)
{
  htRtcFlag = on ? 1 : 0;
  htRtcMagic = HT_RTC_MAGIC;  // 仅 Web 勾选写这里；永不写 NVS/配置文件
}

static bool s_htEnabled = false;  // 当前是否真正启用（登记簿已分配）

bool htEnabled()
{
  return s_htEnabled;
}

// 登记簿（勾选才从内部 SRAM 分配）。HT_SLOTS=256 够记常驻大头，
// 且把启用态开销从 6.5KB 压到 ~3.4KB（C3 无 PSRAM，内部堆紧张）。
static constexpr int HT_SLOTS = 256;
struct HtEntry {
  void   *ptr;
  size_t  size;
  uint8_t tag;
  uint8_t capIdx;   // 0 = internal, 1 = spiram
  bool    used;
};
struct HtStat {
  size_t   cur[2];
  size_t   peak[2];
  uint32_t count[2];
  uint32_t allocs[2];
};
static HtEntry *htEntries = nullptr;  // ~6144B，勾选才 malloc
static HtStat  *htStats   = nullptr;  // ~ 576B，勾选才 malloc
static portMUX_TYPE htMux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t htOverflow = 0;
static uint32_t htUntrackedFree = 0;
// 空闲槽游标：登记查找从 hint 起最多转一圈（命中即前移），
// 释放时把槽位记成下次优先复用位置。稳定态 O(1~2)，始终在 htMux 内读写。
static int s_freeHint = 0;

static const char *const kTagNames[HT_COUNT] = {
  "未归类",            // HT_UNKNOWN
  "电台流缓冲",        // HT_RADIO_STREAM
  "PCM环缓冲",         // HT_PCM_RING
  "重采样缓冲",        // HT_RESAMPLE
  "音频解码工作区",    // HT_AUDIO_DECODE
  "音频服务/唤醒词",   // HT_AUDIO_SERVICE
  "运行日志环",        // HT_LOG_RING
  "Web页面缓冲",       // HT_WEB_PAGE
  "显示缓冲/LVGL",     // HT_DISPLAY
  "语音资源/字体",     // HT_ASSETS
  "协议缓冲",          // HT_PROTOCOL
  "其他小块",          // HT_MISC
};

const char *htTagName(HeapTag tag)
{
  if (tag >= HT_COUNT) return "?";
  return kTagNames[tag];
}

static inline int capIndex(uint32_t caps)
{
  return (caps & MALLOC_CAP_SPIRAM) ? 1 : 0;
}

static void htAdd(HeapTag tag, int ci, size_t size)
{
  HtStat &s = htStats[tag];
  s.cur[ci] += size;
  s.count[ci]++;
  s.allocs[ci]++;
  if (s.cur[ci] > s.peak[ci]) s.peak[ci] = s.cur[ci];
}

static void htRemove(HeapTag tag, int ci, size_t size)
{
  HtStat &s = htStats[tag];
  if (s.cur[ci] >= size) s.cur[ci] -= size; else s.cur[ci] = 0;
  if (s.count[ci]) s.count[ci]--;
}

// 运行时启用：从内部 SRAM 分配登记簿（约7KB），仅勾选时调用一次。
// 分配失败保持关闭态（纯透传），绝不因调试钩子让播放受影响。
void htSetEnabled(bool on)
{
  if (on == s_htEnabled) return;
  if (on)
  {
    HtEntry *e = (HtEntry *)heap_caps_malloc(sizeof(HtEntry) * HT_SLOTS, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    HtStat  *s = (HtStat  *)heap_caps_malloc(sizeof(HtStat)  * HT_COUNT, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!e || !s)
    {
      if (e) heap_caps_free(e);
      if (s) heap_caps_free(s);
      return;  // 保持关闭：内部堆不够时不占、不崩
    }
    memset(e, 0, sizeof(HtEntry) * HT_SLOTS);
    memset(s, 0, sizeof(HtStat)  * HT_COUNT);
    s_freeHint = 0;
    htEntries = e;
    htStats = s;
    htOverflow = htUntrackedFree = 0;
    s_htEnabled = true;
  }
  else
  {
    // 运行期关闭：先释放登记簿（内部堆），再关开关。htEntry 里记的指针都只是账，
    // 绝非所有权，free 登记簿不会碰被统计的真实缓冲。
    if (htEntries) { heap_caps_free(htEntries); htEntries = nullptr; }
    if (htStats)   { heap_caps_free(htStats);   htStats   = nullptr; }
    s_htEnabled = false;
  }
}

void *htMalloc(HeapTag tag, size_t size, uint32_t caps)
{
  void *p = heap_caps_malloc(size, caps);
  if (!p || !s_htEnabled) return p;
  int ci = capIndex(caps);
  taskENTER_CRITICAL(&htMux);
  bool logged = false;
  for (int k = 0; k < HT_SLOTS; k++) {
    const int i = (s_freeHint + k) % HT_SLOTS;
    if (!htEntries[i].used) {
      htEntries[i].ptr = p;
      htEntries[i].size = size;
      htEntries[i].tag = (uint8_t)tag;
      htEntries[i].capIdx = (uint8_t)ci;
      htEntries[i].used = true;
      s_freeHint = (i + 1) % HT_SLOTS;
      logged = true;
      break;
    }
  }
  if (logged) htAdd(tag, ci, size); else htOverflow++;
  taskEXIT_CRITICAL(&htMux);
  return p;
}

void *htCalloc(HeapTag tag, size_t n, size_t size, uint32_t caps)
{
  void *p = heap_caps_calloc(n, size, caps);
  if (!p || !s_htEnabled) return p;
  int ci = capIndex(caps);
  size_t total = n * size;
  taskENTER_CRITICAL(&htMux);
  bool logged = false;
  for (int k = 0; k < HT_SLOTS; k++) {
    const int i = (s_freeHint + k) % HT_SLOTS;
    if (!htEntries[i].used) {
      htEntries[i].ptr = p;
      htEntries[i].size = total;
      htEntries[i].tag = (uint8_t)tag;
      htEntries[i].capIdx = (uint8_t)ci;
      htEntries[i].used = true;
      s_freeHint = (i + 1) % HT_SLOTS;
      logged = true;
      break;
    }
  }
  if (logged) htAdd(tag, ci, total); else htOverflow++;
  taskEXIT_CRITICAL(&htMux);
  return p;
}

void htTrack(void *ptr, size_t size, uint32_t caps, HeapTag tag)
{
  if (!ptr || !s_htEnabled) return;
  int ci = capIndex(caps);
  taskENTER_CRITICAL(&htMux);
  bool logged = false;
  for (int k = 0; k < HT_SLOTS; k++) {
    const int i = (s_freeHint + k) % HT_SLOTS;
    if (!htEntries[i].used) {
      htEntries[i].ptr = ptr;
      htEntries[i].size = size;
      htEntries[i].tag = (uint8_t)tag;
      htEntries[i].capIdx = (uint8_t)ci;
      htEntries[i].used = true;
      s_freeHint = (i + 1) % HT_SLOTS;
      logged = true;
      break;
    }
  }
  if (logged) htAdd(tag, ci, size); else htOverflow++;
  taskEXIT_CRITICAL(&htMux);
}

void htTrackStatic(HeapTag tag, size_t size, uint32_t caps)
{
  if (!s_htEnabled) return;
  taskENTER_CRITICAL(&htMux);
  htAdd(tag, capIndex(caps), size);
  taskEXIT_CRITICAL(&htMux);
}

void htUntrack(void *ptr)
{
  if (!ptr || !s_htEnabled) return;
  taskENTER_CRITICAL(&htMux);
  for (int i = 0; i < HT_SLOTS; i++) {
    if (htEntries[i].used && htEntries[i].ptr == ptr) {
      htRemove((HeapTag)htEntries[i].tag, htEntries[i].capIdx, htEntries[i].size);
      htEntries[i].used = false;
      s_freeHint = i;
      break;
    }
  }
  taskEXIT_CRITICAL(&htMux);
}

void htFree(void *ptr)
{
  if (!ptr || !s_htEnabled) {
    if (ptr) heap_caps_free(ptr);
    return;
  }
  taskENTER_CRITICAL(&htMux);
  bool found = false;
  for (int i = 0; i < HT_SLOTS; i++) {
    if (htEntries[i].used && htEntries[i].ptr == ptr) {
      htRemove((HeapTag)htEntries[i].tag, htEntries[i].capIdx, htEntries[i].size);
      htEntries[i].used = false;
      s_freeHint = i;
      found = true;
      break;
    }
  }
  if (!found) htUntrackedFree++;
  taskEXIT_CRITICAL(&htMux);
  heap_caps_free(ptr);
}

static void htAppend(char *buf, size_t cap, size_t &len, const char *fmt, ...)
{
  if (len >= cap - 1) return;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf + len, cap - len, fmt, ap);
  va_end(ap);
  if (n > 0) len += (size_t)n;
  if (len > cap - 1) len = cap - 1;
  buf[len] = 0;
}

size_t htReport(char *buf, size_t cap)
{
  if (!buf || cap < 2) return 0;
  if (!s_htEnabled)
  {
    snprintf(buf, cap,
      "=== 堆占用逐模块统计 ===\n"
      "堆统计调试钩子未启用。\n"
      "启用步骤：Web 调试页勾选「堆统计调试钩子」→ 立即生效，访问 /heap 查看。\n"
      "不写 NVS / 不进配置文件导出导入；每次启动默认关闭，不自动恢复（省内部堆）。\n"
      "仅调试用：启用后占约3.5KB内部SRAM；查完记得取消勾选关掉。\n");
    return strlen(buf);
  }
  size_t len = 0;
  buf[0] = 0;

  // 拷统计快照后再格式化，避免在 critical section 里做 snprintf。
  // 放 static（BSS）省 httpd 任务栈：实测 httpd 栈余量仅 ~1.2KB，576B 局部数组
  // 叠加格式化会让低栈时溢出（单 httpd 调用方已由 /heap 外层互斥串行化）。
  static HtStat snap[HT_COUNT];
  uint32_t overflow, untrackedFree;
  taskENTER_CRITICAL(&htMux);
  memcpy(snap, htStats, sizeof(HtStat) * HT_COUNT);
  overflow = htOverflow;
  untrackedFree = htUntrackedFree;
  taskEXIT_CRITICAL(&htMux);

  multi_heap_info_t hi, hp;
  heap_caps_get_info(&hi, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  heap_caps_get_info(&hp, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

  size_t taggedInt = 0, taggedSpi = 0;
  for (int t = 0; t < HT_COUNT; t++) {
    taggedInt += snap[t].cur[0];
    taggedSpi += snap[t].cur[1];
  }
  size_t sysInt = hi.total_allocated_bytes;
  size_t sysSpi = hp.total_allocated_bytes;
  size_t freeInt = taggedInt > sysInt ? 0 : sysInt - taggedInt;
  size_t freeSpi = taggedSpi > sysSpi ? 0 : sysSpi - taggedSpi;

  htAppend(buf, cap, len, "=== 堆占用逐模块统计 ===\n");
  htAppend(buf, cap, len, "固件 xiaozhi-esp32-radio\n");
  htAppend(buf, cap, len, "\n[系统总量]\n");
  htAppend(buf, cap, len, "内部堆 已用%.1fKB 空闲%.1fKB 最大连续%.1fKB 分配块%u 最低空闲%.1fKB 空闲块%u 总块%u\n",
           hi.total_allocated_bytes / 1024.0, hi.total_free_bytes / 1024.0,
           hi.largest_free_block / 1024.0, (unsigned)hi.allocated_blocks,
           hi.minimum_free_bytes / 1024.0, (unsigned)hi.free_blocks,
           (unsigned)hi.total_blocks);
  htAppend(buf, cap, len, "PSRAM  已用%.1fKB 空闲%.1fKB 最大连续%.1fKB 分配块%u 最低空闲%.1fKB 空闲块%u 总块%u\n",
           hp.total_allocated_bytes / 1024.0, hp.total_free_bytes / 1024.0,
           hp.largest_free_block / 1024.0, (unsigned)hp.allocated_blocks,
           hp.minimum_free_bytes / 1024.0, (unsigned)hp.free_blocks,
           (unsigned)hp.total_blocks);

  htAppend(buf, cap, len, "\n[打tag模块] 当前/峰值/块数/累计次数\n");
  htAppend(buf, cap, len, "%-16s %10s %10s %10s %10s\n",
           "模块", "内部当前", "内部峰值", "PS当前", "PS峰值");
  for (int t = 1; t < HT_COUNT; t++) {
    if (snap[t].cur[0] == 0 && snap[t].cur[1] == 0 &&
        snap[t].peak[0] == 0 && snap[t].peak[1] == 0) continue;
    htAppend(buf, cap, len, "%-16s %8.1fK %8.1fK %8.1fK %8.1fK\n",
             kTagNames[t],
             snap[t].cur[0] / 1024.0, snap[t].peak[0] / 1024.0,
             snap[t].cur[1] / 1024.0, snap[t].peak[1] / 1024.0);
  }

  htAppend(buf, cap, len, "\n[未归类差额 = 系统已用 - 打tag合计]\n");
  htAppend(buf, cap, len, "内部堆未归类 %.1fKB（栈/lwIP/库内部alloc/BSS，无法逐笔归因）\n", freeInt / 1024.0);
  htAppend(buf, cap, len, "PSRAM未归类  %.1fKB（同上，含tag之外的大块）\n", freeSpi / 1024.0);
  htAppend(buf, cap, len, "\n登记簿满未记 %u 次; 未配对free %u 次\n", overflow, untrackedFree);
  htAppend(buf, cap, len, "说明: '打tag模块'是板子实时实测; '未归类'是差额推算, 非逐笔实测.\n");

  htAppend(buf, cap, len, "\n[逐任务栈 — 板子实测, vTaskList]\n");
  htAppend(buf, cap, len, "格式: 名字 状态 优先级 剩余栈(字节) 序号\n");
  // 13 个任务约 520B，2048B 足够；低堆时申请失败则跳过表，不压垮内存
  char *taskBuf = (char *)heap_caps_malloc(2048, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!taskBuf) taskBuf = (char *)malloc(2048);
  if (taskBuf) {
    taskBuf[0] = 0;
    vTaskList(taskBuf);
    htAppend(buf, cap, len, "%s", taskBuf);
    free(taskBuf);
  } else {
    htAppend(buf, cap, len, "(无内存生成任务栈表)\n");
  }
  return len;
}
