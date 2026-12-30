#include "wifi_configuration_ap.h"
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <esp_err.h>
#include <esp_event.h>
#include <esp_wifi.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_http_client.h>
#include <esp_netif.h>
#include <esp_system.h>
#include <esp_heap_caps.h>
#include <esp_app_desc.h>
#include <esp_timer.h>
#include "sdkconfig.h"
#if CONFIG_SOC_TEMP_SENSOR_SUPPORTED
#include "driver/temperature_sensor.h"
#endif
#include <lwip/ip_addr.h>
#include <lwip/netif.h>
#include <lwip/pbuf.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <cJSON.h>
#if !CONFIG_IDF_TARGET_ESP32P4
#include <esp_smartconfig.h>
#endif
#include "ssid_manager.h"

// ---------------- 经典蓝牙音频（板级 bt_audio_manager.cc 提供，弱符号；缺省时返回不可用） ----------------
extern "C" {
int bt_audio_status_json(char* buf, int cap) __attribute__((weak));
int bt_audio_devices_json(char* buf, int cap) __attribute__((weak));
int bt_audio_set_mode(int mode) __attribute__((weak));
int bt_audio_start_scan(void) __attribute__((weak));
int bt_audio_stop_scan(void) __attribute__((weak));
int bt_audio_connect_mac(const char* mac) __attribute__((weak));
int bt_audio_disconnect(void) __attribute__((weak));
int bt_audio_remove_bond_mac(const char* mac) __attribute__((weak));
}

static bool BtReadJsonBody(httpd_req_t* req, char* buf, size_t cap)
{
    if (req->content_len == 0 || req->content_len >= cap) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
        return false;
    }
    int ret = httpd_req_recv(req, buf, req->content_len);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive request");
        return false;
    }
    buf[ret] = '\0';
    return true;
}

static esp_err_t BtSendJson(httpd_req_t* req, const char* body)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t BtSendResult(httpd_req_t* req, int rc)
{
    if (rc == 0) {
        return BtSendJson(req, "{\"success\":true}");
    }
    return BtSendJson(req, "{\"success\":false,\"error\":\"bt unavailable or busy\"}");
}

#define TAG "WifiConfigurationAp"

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

extern const char index_html_start[] asm("_binary_wifi_configuration_html_start");
extern const char advanced_js_start[] asm("_binary_wifi_config_group_js_start");
extern const char done_html_start[] asm("_binary_wifi_configuration_done_html_start");
// 构建脚本（build.sh）每次编译前用 gzip -9 生成的压缩版本，发送时带
// Content-Encoding: gzip，由浏览器自动解压；170KB 首页 → 约 43KB，
// 大幅缩短 ESP32-C3 上 httpd 单任务阻塞时间，解决连上 WiFi 后配置页打开慢/打不开。
extern const char index_html_gz_start[] asm("_binary_wifi_configuration_html_gz_start");
extern const char index_html_gz_end[] asm("_binary_wifi_configuration_html_gz_end");
extern const char advanced_js_gz_start[] asm("_binary_wifi_config_group_js_gz_start");
extern const char advanced_js_gz_end[] asm("_binary_wifi_config_group_js_gz_end");
extern const char done_html_gz_start[] asm("_binary_wifi_configuration_done_html_gz_start");
extern const char done_html_gz_end[] asm("_binary_wifi_configuration_done_html_gz_end");

// 请求头是否支持 gzip（浏览器均带 Accept-Encoding: gzip）
static bool RequestAcceptsGzip(httpd_req_t* req)
{
    char buf[96];
    if (httpd_req_get_hdr_value_str(req, "Accept-Encoding", buf, sizeof(buf)) == ESP_OK) {
        return strstr(buf, "gzip") != nullptr;
    }
    return false;
}

// 【xg35】低堆下把大静态资源分块发出：C3 无 PSRAM、唤醒词加载后 free sram 仅
// 4~6KB，lwIP TCP 发送窗口 CONFIG_LWIP_TCP_SND_BUF_DEFAULT=5760，而首页 gzip
// 仍有 50.6KB。httpd_resp_send() 一次发整块会撑爆发送缓冲、卡满
// send_wait_timeout=15s -> httpd_sock_err: error in send : 11 / uri handler failed。
// 用 1KB 栈缓冲 + httpd_resp_send_chunk 逐块发送，每块都在 TCP 窗口内，
// 零额外堆分配；首块调用时 httpd 自动补 Transfer-Encoding: chunked。
static esp_err_t SendBinaryChunked(httpd_req_t* req, const char* data, size_t len)
{
    char piece[1024];
    size_t sent = 0;
    size_t chunks = 0;
    while (sent < len) {
        size_t want = std::min(sizeof(piece), len - sent);
        memcpy(piece, data + sent, want);
        if (httpd_resp_send_chunk(req, piece, want) != ESP_OK) {
            return ESP_FAIL;
        }
        sent += want;
        // 【xg55】C3 单核 160MHz，首页 51KB gzip 连续分块发送（~50 次）若不让出 CPU，
        // 会长时间饿死同优先级的 radio_play/radio_aout/m3u8_prefetch，导致电台拉流
        // esp_http_client 3s 建连超时（esp-tls select() timeout / open=28674）与
        // Segment stalled，即「播电台时刷新配网页电台立马卡死」。每 4 块让出 1 tick，
        // 让电台解码/拉流与 lwIP 定时器得到调度；首页总耗时仅增加几十 ms，页面无感。
        if ((++chunks % 4) == 0) {
            vTaskDelay(1);
        }
    }
    return httpd_resp_send_chunk(req, nullptr, 0);  // 结束 chunked 响应
}

// ---------------- 运行日志环形缓冲（Web 调试页“运行日志”查看） ----------------
// 静态 BSS（链接期定死，不占堆，但会直接缩小运行时堆池 largest）。
// 【xg81】8KB→4KB：小智待机唤醒词常驻时内部堆仅 ~7KB、largest ~1.3KB，是浏览器
// IP 打不开的根因。缩到 4KB 直接把 4KB 连续 DRAM 还回堆池；容量 ~45 行仍够排查，
// /logs/text 分块直读直发（见下）。
static constexpr size_t kLogRingSize = 4 * 1024;
static char s_log_ring[kLogRingSize];
static size_t s_log_head = 0;
static size_t s_log_size = 0;
static portMUX_TYPE s_log_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_log_capture_installed = false;
static vprintf_like_t s_prev_vprintf = nullptr;

static void LogRingAppend(const char* data, size_t len)
{
    if (len == 0) {
        return;
    }
    if (len > kLogRingSize) {
        data += len - kLogRingSize;
        len = kLogRingSize;
    }
    portENTER_CRITICAL(&s_log_lock);
    for (size_t i = 0; i < len; ++i) {
        s_log_ring[s_log_head] = data[i];
        s_log_head = (s_log_head + 1) % kLogRingSize;
    }
    s_log_size = std::min(kLogRingSize, s_log_size + len);
    portEXIT_CRITICAL(&s_log_lock);
}

static int LogCaptureVprintf(const char* fmt, va_list args)
{
    va_list copy;
    va_copy(copy, args);
    char buf[192];   // 尽量小，避免在日志调用任务的小栈上占用过多栈空间
    int n = vsnprintf(buf, sizeof(buf), fmt, copy);
    va_end(copy);
    if (n > 0) {
        size_t len = (static_cast<size_t>(n) < sizeof(buf)) ? static_cast<size_t>(n) : sizeof(buf) - 1;
        // 原地去掉 ANSI 颜色转义序列（写指针不会超过读指针），浏览器里可直接阅读
        size_t w = 0;
        for (size_t i = 0; i < len; ++i) {
            if (buf[i] == '\x1b' && i + 1 < len && buf[i + 1] == '[') {
                i += 2;
                while (i < len && !(buf[i] >= '@' && buf[i] <= '~')) {
                    ++i;
                }
                continue;
            }
            buf[w++] = buf[i];
        }
        LogRingAppend(buf, w);
    }
    if (s_prev_vprintf != nullptr) {
        va_list fwd;
        va_copy(fwd, args);
        int r = s_prev_vprintf(fmt, fwd);
        va_end(fwd);
        return r;
    }
    return vprintf(fmt, args);
}

// 分块从环形缓冲直读日志（替代原整块快照，省 16KB 静态内存）：
// 返回起点 start 与长度 n，由调用者在临界区内逐块拷出发送。
static void LogRingPos(size_t* start, size_t* n)
{
    portENTER_CRITICAL(&s_log_lock);
    *n = s_log_size;
    *start = (s_log_head + kLogRingSize - *n) % kLogRingSize;
    portEXIT_CRITICAL(&s_log_lock);
}

// 把环形缓冲中 [start + offset, start + offset + want) 的数据拷到 out。
// 每次调用临时进临界区，块间并发写入日志可能造成跨块轻微错位，诊断用途可接受。
static void LogRingCopy(char* out, size_t start, size_t offset, size_t want)
{
    portENTER_CRITICAL(&s_log_lock);
    size_t pos = (start + offset) % kLogRingSize;
    size_t first = std::min(want, kLogRingSize - pos);
    memcpy(out, s_log_ring + pos, first);
    if (first < want) {
        memcpy(out + first, s_log_ring, want - first);
    }
    portEXIT_CRITICAL(&s_log_lock);
}

// ---------------- 电台/播客/收藏列表（LittleFS /lfs/radio.json 持久化，内置默认台：中国之声） ----------------
// 【xg22】旧版把整个列表序列化成单个字符串塞进 NVS 的 "radio"/"list" 键，
// 而 NVS 字符串不分块、单键上限 992 字节，连 11 个电台都存不下（且返回值未检查，
// 超长静默失败）。改存 LittleFS 文件后无单条上限，几百上千条电台可持久化；
// 首次启动若 /lfs/radio.json 不存在，会尝试从旧 NVS "list" 迁移一次。
// 【xg23】扩展为单个 JSON 对象，容纳 4 类列表（电台/播客/电台收藏/播客收藏），
// 让导入配置里的 [电台]/[播客]/[收藏] 及日常增删改全部落盘；兼容 xg22 旧纯数组格式。
#define RADIO_JSON_PATH "/lfs/radio.json"
#define RADIO_JSON_TMP  "/lfs/radio.json.tmp"

struct RadioStation {
    std::string name;
    std::string url;
};

struct RadioLibrary {
    std::vector<RadioStation> stations;
    std::vector<RadioStation> podcasts;
    std::vector<RadioStation> favs;
    std::vector<RadioStation> podcast_favs;
};

static void ParseStationArray(cJSON* arr, std::vector<RadioStation>& list)
{
    if (!arr || !cJSON_IsArray(arr)) return;
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, arr) {
        cJSON* name = cJSON_GetObjectItemCaseSensitive(item, "name");
        cJSON* url  = cJSON_GetObjectItemCaseSensitive(item, "url");
        if (name && url && cJSON_IsString(name) && cJSON_IsString(url)) {
            list.push_back({name->valuestring, url->valuestring});
        }
    }
}

static void ParseRadioArray(const std::string& json, RadioLibrary& lib)
{
    cJSON* root = cJSON_Parse(json.c_str());
    if (!root) return;
    if (cJSON_IsArray(root)) {
        // 兼容 xg22 旧格式：纯数组即 stations
        ParseStationArray(root, lib.stations);
    } else if (cJSON_IsObject(root)) {
        ParseStationArray(cJSON_GetObjectItemCaseSensitive(root, "stations"), lib.stations);
        ParseStationArray(cJSON_GetObjectItemCaseSensitive(root, "podcasts"), lib.podcasts);
        ParseStationArray(cJSON_GetObjectItemCaseSensitive(root, "favs"), lib.favs);
        ParseStationArray(cJSON_GetObjectItemCaseSensitive(root, "podcast_favs"), lib.podcast_favs);
    }
    cJSON_Delete(root);
}

static cJSON* BuildStationArray(const std::vector<RadioStation>& list)
{
    cJSON* arr = cJSON_CreateArray();
    for (const auto& s : list) {
        cJSON* item = cJSON_CreateObject();
        if (!item) continue;
        cJSON_AddStringToObject(item, "name", s.name.c_str());
        cJSON_AddStringToObject(item, "url", s.url.c_str());
        cJSON_AddItemToArray(arr, item);
    }
    return arr;
}

static void SaveLibrary(const RadioLibrary& lib)
{
    cJSON* root = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "stations", BuildStationArray(lib.stations));
    cJSON_AddItemToObject(root, "podcasts", BuildStationArray(lib.podcasts));
    cJSON_AddItemToObject(root, "favs", BuildStationArray(lib.favs));
    cJSON_AddItemToObject(root, "podcast_favs", BuildStationArray(lib.podcast_favs));
    char* out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) return;
    // 原子写：先写临时文件再 rename，避免掉电写到一半导致文件损坏
    FILE* f = fopen(RADIO_JSON_TMP, "w");
    if (f) {
        size_t n = strlen(out);
        size_t w = fwrite(out, 1, n, f);
        int cr = fclose(f);
        if (w == n && cr == 0) {
            rename(RADIO_JSON_TMP, RADIO_JSON_PATH);
        } else {
            remove(RADIO_JSON_TMP);
            ESP_LOGW(TAG, "SaveLibrary write failed (w=%u/%u, cr=%d)", (unsigned)w, (unsigned)n, cr);
        }
    } else {
        ESP_LOGW(TAG, "SaveLibrary cannot open %s", RADIO_JSON_TMP);
    }
    cJSON_free(out);
}

static RadioLibrary LoadLibrary()
{
    RadioLibrary lib;
    FILE* f = fopen(RADIO_JSON_PATH, "r");
    if (f) {
        if (fseek(f, 0, SEEK_END) == 0) {
            long sz = ftell(f);
            // 72K LittleFS 分区，单文件上限保守设 512KB，防异常超大文件吃光堆
            if (sz > 0 && sz < 512 * 1024 && fseek(f, 0, SEEK_SET) == 0) {
                std::string json((size_t)sz, '\0');
                if (fread(json.data(), 1, (size_t)sz, f) == (size_t)sz) {
                    ParseRadioArray(json, lib);
                }
            }
        }
        fclose(f);
    }
    // 迁移旧 NVS "radio"/"list"（仅当 LFS 文件不存在/解析为空时读一次）
    if (lib.stations.empty()) {
        nvs_handle_t nvs;
        if (nvs_open("radio", NVS_READONLY, &nvs) == ESP_OK) {
            size_t len = 0;
            if (nvs_get_str(nvs, "list", nullptr, &len) == ESP_OK && len > 1) {
                std::string json(len - 1, '\0');
                if (nvs_get_str(nvs, "list", json.data(), &len) == ESP_OK) {
                    RadioLibrary old;
                    ParseRadioArray(json, old);
                    if (!old.stations.empty()) {
                        lib.stations = old.stations;
                        ESP_LOGI(TAG, "Migrated %u stations from NVS to /lfs/radio.json", (unsigned)lib.stations.size());
                        SaveLibrary(lib);
                    }
                }
            }
            nvs_close(nvs);
        }
    }
    if (lib.stations.empty()) {
        // 首次启动：写入内置默认台——中国之声
        lib.stations.push_back({"中国之声", "http://ngcdn001.cnr.cn/live/zgzs/index.m3u8"});
        SaveLibrary(lib);
    }
    return lib;
}

// 兼容包装：现有 /radio/save、/radio/delete、/radio/list 端点只操作 stations
static std::vector<RadioStation> LoadRadioList()
{
    return LoadLibrary().stations;
}

static void SaveRadioList(const std::vector<RadioStation>& list)
{
    RadioLibrary lib = LoadLibrary();
    lib.stations = list;
    SaveLibrary(lib);
}

// 播放状态（音频实际播放由后续阶段接入，这里先记录状态供前端同步）
static std::string s_radio_playing_name;
static std::string s_radio_playing_url;
static std::string s_radio_state = "idle";   // idle / playing / paused / stopped
static portMUX_TYPE s_radio_lock = portMUX_INITIALIZER_UNLOCKED;

// 【xg70】只读流信息（码率 kbps / 编码类型 1=MP3 2=AAC 3=FLAC / 采样率 Hz），
// 由 main 组件的 RadioPlayer 提供强符号；weak 空实现兜底，避免组件单独链接时未定义。
extern "C" __attribute__((weak))
void RadioPlayer_GetStreamInfo(uint32_t* bitrate_kbps, int* codec_kind, uint32_t* sample_rate) {
    if (bitrate_kbps) *bitrate_kbps = 0;
    if (codec_kind) *codec_kind = 0;
    if (sample_rate) *sample_rate = 0;
}

void WifiConfigurationAp::InitLogCapture()
{
    if (s_log_capture_installed) {
        return;
    }
    s_log_capture_installed = true;
    s_prev_vprintf = esp_log_set_vprintf(LogCaptureVprintf);
}

// 截图包含 LVGL 快照与 JPEG 编码，不能放在 HTTP server 的 4KB 栈任务里同步执行，
// 否则会栈溢出/触发 LVGL 断言导致设备重启。改由独立任务完成，HTTP handler 只等待结果。
struct ScreenshotTaskContext {
    EventGroupHandle_t event = nullptr;
    std::function<bool(std::string&)> callback;
    std::string jpeg;
    bool ok = false;
};

static constexpr EventBits_t SCREENSHOT_DONE_BIT = BIT0;
static std::atomic<bool> s_screenshot_busy{false};

static void ScreenshotTask(void* arg)
{
    std::shared_ptr<ScreenshotTaskContext>* holder =
        static_cast<std::shared_ptr<ScreenshotTaskContext>*>(arg);
    auto ctx = std::move(*holder);
    delete holder;
    if (!ctx) {
        s_screenshot_busy.store(false);
        vTaskDelete(nullptr);
        return;
    }

    ctx->ok = ctx->callback && ctx->callback(ctx->jpeg) && !ctx->jpeg.empty();
    if (ctx->ok) {
        ESP_LOGI(TAG, "Screenshot captured: %u bytes", (unsigned)ctx->jpeg.size());
    } else {
        ESP_LOGW(TAG, "Screenshot capture failed");
    }

    if (ctx->event) {
        xEventGroupSetBits(ctx->event, SCREENSHOT_DONE_BIT);
        vEventGroupDelete(ctx->event);
        ctx->event = nullptr;
    }
    s_screenshot_busy.store(false);
    vTaskDelete(nullptr);
}

std::function<void(const std::string&, const std::string&)> WifiConfigurationAp::radio_play_callback_ = nullptr;
std::function<void(const std::string&)> WifiConfigurationAp::radio_control_callback_ = nullptr;
std::function<bool(std::string&)> WifiConfigurationAp::screen_capture_callback_ = nullptr;
std::function<void(int)> WifiConfigurationAp::screen_brightness_setter_ = nullptr;
std::function<int()> WifiConfigurationAp::screen_brightness_getter_ = nullptr;
std::function<void(int)> WifiConfigurationAp::mic_gain_setter_ = nullptr;
std::function<int()> WifiConfigurationAp::mic_gain_getter_ = nullptr;
std::function<void(int)> WifiConfigurationAp::screen_flip_setter_ = nullptr;
std::function<int()> WifiConfigurationAp::screen_flip_getter_ = nullptr;
std::function<void(int)> WifiConfigurationAp::wake_on_sleep_setter_ = nullptr;
std::function<int()> WifiConfigurationAp::wake_on_sleep_getter_ = nullptr;
std::function<void(int)> WifiConfigurationAp::audio_resample_setter_ = nullptr;
std::function<int()> WifiConfigurationAp::audio_resample_getter_ = nullptr;
std::function<void(int)> WifiConfigurationAp::heap_trace_setter_ = nullptr;
std::function<int()> WifiConfigurationAp::heap_trace_getter_ = nullptr;
std::function<size_t(char*, size_t)> WifiConfigurationAp::heap_trace_report_ = nullptr;
std::function<void(int)> WifiConfigurationAp::screen_off_min_setter_ = nullptr;
std::function<int()> WifiConfigurationAp::screen_off_min_getter_ = nullptr;
std::function<void(int)> WifiConfigurationAp::mode_setter_ = nullptr;
std::function<int()> WifiConfigurationAp::mode_getter_ = nullptr;
std::function<void(int)> WifiConfigurationAp::led_brightness_setter_ = nullptr;
std::function<int()> WifiConfigurationAp::led_brightness_getter_ = nullptr;
std::function<void(int)> WifiConfigurationAp::volume_setter_ = nullptr;
std::function<int()> WifiConfigurationAp::volume_getter_ = nullptr;
std::function<std::string()> WifiConfigurationAp::device_state_getter_ = nullptr;
std::atomic<bool> WifiConfigurationAp::persist_requested_{true};

// ==================== 网络流量统计（netif 层透明 hook） ====================
// lwIP 的 MIB2 接口字节计数在 IDF Kconfig 中未暴露且默认关闭（CONFIG_LWIP_STATS=n，
// LWIP_MIB2_STATISTICS 随 lwipopts 固定为 0），开启需重编全局配置，代价太大。
// 改为对 WiFi STA/AP 网络接口的 input（RX）/linkoutput（TX）各挂一层透明
// wrapper 累计字节，覆盖全部网络流量（电台流、配网页 HTTP、语音上行等）。
// 安全性：
// - RX wrapper 在 WiFi 任务上下文执行，TX wrapper 在 tcpip 线程执行，
//   计数用 std::atomic<uint64_t> fetch_add（RV32 由编译器保证原子）；
// - 指针替换为 32bit 对齐单字写，天然原子；
// - 不遍历 netif_list 全链表，只用 netif_find("st1"/"ap1") 定位，
//   避免 lwIP 未开 TCPIP_CORE_LOCKING 时的链表读写竞态
//   （netif_add/remove 仅在 tcpip 线程执行，指针级原子读足够安全）；
// - 幂等：每次 /status 检查 hook 是否在位；netif 被 esp_netif 重建或重置
//   指针时自动重新挂载并更新 orig。
namespace {
constexpr int kMaxNetifHooks = 2;   // STA + AP 两个接口
struct TrafficHook {
    struct netif* n = nullptr;
    netif_input_fn orig_input = nullptr;
    netif_linkoutput_fn orig_linkoutput = nullptr;
};
TrafficHook s_traffic_hooks[kMaxNetifHooks];
std::atomic<uint64_t> s_traffic_rx{0};  // 累计接收字节
std::atomic<uint64_t> s_traffic_tx{0};  // 累计发送字节

err_t TrafficHookedInput(struct pbuf* p, struct netif* n) {
    for (auto& h : s_traffic_hooks) {
        if (h.n == n && h.orig_input) {
            s_traffic_rx.fetch_add(p->tot_len, std::memory_order_relaxed);
            return h.orig_input(p, n);
        }
    }
    // 没有匹配记录（接口销毁竞态窗口）：丢弃，不递归调用自身
    pbuf_free(p);
    return ERR_IF;
}

err_t TrafficHookedLinkoutput(struct netif* n, struct pbuf* p) {
    for (auto& h : s_traffic_hooks) {
        if (h.n == n && h.orig_linkoutput) {
            s_traffic_tx.fetch_add(p->tot_len, std::memory_order_relaxed);
            return h.orig_linkoutput(n, p);
        }
    }
    return ERR_IF;
}

// 确保两个 WiFi 接口的 hook 在位（幂等，可随时安全调用）
void EnsureTrafficHooks() {
    static const char* const kNames[kMaxNetifHooks] = {"st1", "ap1"};
    for (int i = 0; i < kMaxNetifHooks; ++i) {
        struct netif* n = netif_find(kNames[i]);
        if (n == nullptr) {
            // 接口下线：清除记录（orig 指针随 netif 一并失效）
            s_traffic_hooks[i] = TrafficHook{};
            continue;
        }
        if (s_traffic_hooks[i].n == n &&
            n->input == TrafficHookedInput &&
            n->linkoutput == TrafficHookedLinkoutput) {
            continue;  // 已挂且未被动过
        }
        // 新接口 / 被重置的接口：挂载并记录当前原函数
        s_traffic_hooks[i].n = n;
        if (n->input != TrafficHookedInput) {
            s_traffic_hooks[i].orig_input = n->input;
            n->input = TrafficHookedInput;
        }
        if (n->linkoutput != TrafficHookedLinkoutput) {
            s_traffic_hooks[i].orig_linkoutput = n->linkoutput;
            n->linkoutput = TrafficHookedLinkoutput;
        }
        ESP_LOGI(TAG, "Traffic hook installed on netif %s", kNames[i]);
    }
}

// 计算实时速率（字节/秒）：两次调用之间累计量的差 ÷ 时间差。
// 首次调用只记基准，返回 0。
void GetTrafficSpeed(uint32_t* up_bps, uint32_t* down_bps) {
    static int64_t prev_us = 0;
    static uint64_t prev_tx = 0;
    static uint64_t prev_rx = 0;
    int64_t now_us = esp_timer_get_time();
    uint64_t tx = s_traffic_tx.load(std::memory_order_relaxed);
    uint64_t rx = s_traffic_rx.load(std::memory_order_relaxed);
    if (prev_us == 0 || now_us <= prev_us) {
        prev_us = now_us; prev_tx = tx; prev_rx = rx;
        *up_bps = 0; *down_bps = 0;
        return;
    }
    uint64_t dt_s = (uint64_t)(now_us - prev_us) / 1000000ULL;
    if (dt_s == 0) dt_s = 1;
    uint64_t dtx = tx - prev_tx;
    uint64_t drx = rx - prev_rx;
    prev_us = now_us; prev_tx = tx; prev_rx = rx;
    *up_bps = (uint32_t)(dtx / dt_s);
    *down_bps = (uint32_t)(drx / dt_s);
}

// CPU 实时占用率（%）：基于 FreeRTOS 运行时间统计，取相邻两次调用间 idle 增量。
// 首次调用只记基准返回 0。/status 与 LogDiagnostics 共用同一套静态基准。
int GetCpuUsedPercent() {
    uint32_t total_now = (uint32_t)portGET_RUN_TIME_COUNTER_VALUE();
    uint32_t idle_now = (uint32_t)ulTaskGetIdleRunTimeCounter();
    static portMUX_TYPE cpu_lock = portMUX_INITIALIZER_UNLOCKED;
    static uint32_t prev_total = 0;
    static uint32_t prev_idle = 0;
    static int last_used = 0;
    portENTER_CRITICAL(&cpu_lock);
    if (prev_total == 0) {
        prev_total = total_now;
        prev_idle = idle_now;
    } else {
        uint32_t dt = total_now - prev_total;
        uint32_t di = idle_now - prev_idle;
        if (dt > 0) {
            int used = 100 - (int)(((uint64_t)di * 100ULL) / dt);
            if (used < 0) used = 0;
            if (used > 100) used = 100;
            last_used = used;
        }
        prev_total = total_now;
        prev_idle = idle_now;
    }
    int used = last_used;
    portEXIT_CRITICAL(&cpu_lock);
    return used;
}

// CPU 内置温度传感器：allow_init=true 时懒初始化 install/enable，全程只做一次；
// 由 /status 与 LogDiagnostics 共用同一 handle（首次调用即装好，之后温度一直可读）。
// 它与 traffic hook、heap_trace 堆追踪钩子无关，仅占一个很小的传感器 handle。
// 不可用时 *has_temp=false。
float GetCpuTemperature(bool* has_temp, bool allow_init) {
#if CONFIG_SOC_TEMP_SENSOR_SUPPORTED
    static std::mutex temp_mutex;
    static temperature_sensor_handle_t temp_handle = nullptr;
    static bool temp_init_attempted = false;
    std::lock_guard<std::mutex> temp_lock(temp_mutex);
    if (allow_init && !temp_init_attempted) {
        temp_init_attempted = true;
        temperature_sensor_config_t temp_cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 50);
        if (temperature_sensor_install(&temp_cfg, &temp_handle) == ESP_OK &&
            temperature_sensor_enable(temp_handle) == ESP_OK) {
            ESP_LOGI(TAG, "CPU temperature sensor initialized");
        } else {
            ESP_LOGW(TAG, "CPU temperature sensor init failed");
            temp_handle = nullptr;
        }
    }
    float cpu_temp = 0.0f;
    *has_temp = (temp_handle != nullptr &&
                 temperature_sensor_get_celsius(temp_handle, &cpu_temp) == ESP_OK);
    return *has_temp ? cpu_temp : 0.0f;
#else
    // Classic ESP32 (WROOM-32U) has no on-chip temperature sensor:
    // CONFIG_SOC_TEMP_SENSOR_SUPPORTED is unset and TEMPERATURE_SENSOR_CLK_SRC_DEFAULT
    // / temperature_sensor_clk_src_t do not exist in esp32 SoC headers.
    // Report temp=n/a in the Web /status and diagnostics log.
    (void)allow_init;
    *has_temp = false;
    return 0.0f;
#endif
}
} // namespace

// 【xg41】诊断日志（由 application.cc 每 10s 随 SystemInfo::PrintHeapStats 调用）：
// 打印 CPU 占用、内部空闲堆与最大连续块，以及 CPU 温度（首次调用懒初始化一次内置
// 温度传感器，此后一直显示，无需先打开网页 /status）；传感器 handle 极小，与 heap_trace
// 堆追踪钩子无关。traffic hook 仍保持「首次访问 /status 才挂」的被动语义，故未打开
// 网页时 down/up=0；用户在 Web 打开过 /status 后本行自动带上实时网速。heap_trace 仍是
// 勾选才开，与此无关。
void WifiConfigurationAp::LogDiagnostics() {
    uint32_t up_bps = 0, down_bps = 0;
    GetTrafficSpeed(&up_bps, &down_bps);
    int cpu_used = GetCpuUsedPercent();
    bool has_temp = false;
    float cpu_temp = GetCpuTemperature(&has_temp, true);
    // heap 空闲与 /status 同口径（含 classic ESP32 的 IRAM 堆），largest 仍按 8BIT 算，
    // 表示普通 malloc 实际能拿到的最大连续字节块。
    size_t heap_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t heap_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    char temp_str[16];
    if (has_temp) {
        snprintf(temp_str, sizeof(temp_str), "%.1fC", (double)cpu_temp);
    } else {
        snprintf(temp_str, sizeof(temp_str), "n/a");
    }
    ESP_LOGI(TAG, "Diag: down=%lu up=%lu B/s cpu=%d%% temp=%s heap=%u largest=%u",
             (unsigned long)down_bps, (unsigned long)up_bps, cpu_used, temp_str,
             (unsigned)heap_free, (unsigned)heap_largest);
}

bool WifiConfigurationAp::PersistRequested()
{
    return persist_requested_;
}

void WifiConfigurationAp::SetScreenCaptureCallback(std::function<bool(std::string&)> callback)
{
    screen_capture_callback_ = std::move(callback);
}

void WifiConfigurationAp::SetRadioPlayCallback(std::function<void(const std::string&, const std::string&)> callback)
{
    radio_play_callback_ = std::move(callback);
}

void WifiConfigurationAp::SetRadioControlCallback(std::function<void(const std::string&)> callback)
{
    radio_control_callback_ = std::move(callback);
}

void WifiConfigurationAp::SetScreenBrightnessCallbacks(std::function<void(int)> setter,
                                                       std::function<int()> getter)
{
    screen_brightness_setter_ = std::move(setter);
    screen_brightness_getter_ = std::move(getter);
}

void WifiConfigurationAp::SetWakeOnSleepCallbacks(std::function<void(int)> setter,
                                               std::function<int()> getter) {
    wake_on_sleep_setter_ = std::move(setter);
    wake_on_sleep_getter_ = std::move(getter);
}

void WifiConfigurationAp::SetAudioResampleCallbacks(std::function<void(int)> setter,
                                              std::function<int()> getter) {
    audio_resample_setter_ = std::move(setter);
    audio_resample_getter_ = std::move(getter);
}

void WifiConfigurationAp::SetHeapTraceCallbacks(std::function<void(int)> setter,
                                                std::function<int()> getter,
                                                std::function<size_t(char*, size_t)> report) {
    heap_trace_setter_ = std::move(setter);
    heap_trace_getter_ = std::move(getter);
    heap_trace_report_ = std::move(report);
}

void WifiConfigurationAp::SetScreenOffMinutesCallbacks(std::function<void(int)> setter,
                                                       std::function<int()> getter)
{
    screen_off_min_setter_ = std::move(setter);
    screen_off_min_getter_ = std::move(getter);
}

void WifiConfigurationAp::SetModeCallbacks(std::function<void(int)> setter,
                                           std::function<int()> getter)
{
    mode_setter_ = std::move(setter);
    mode_getter_ = std::move(getter);
}

void WifiConfigurationAp::SetMicGainCallbacks(std::function<void(int)> setter,
                                              std::function<int()> getter)
{
    mic_gain_setter_ = std::move(setter);
    mic_gain_getter_ = std::move(getter);
}

void WifiConfigurationAp::SetScreenFlipCallbacks(std::function<void(int)> setter,
                                                 std::function<int()> getter)
{
    screen_flip_setter_ = std::move(setter);
    screen_flip_getter_ = std::move(getter);
}

void WifiConfigurationAp::SetLedBrightnessCallbacks(std::function<void(int)> setter,
                                                    std::function<int()> getter)
{
    led_brightness_setter_ = std::move(setter);
    led_brightness_getter_ = std::move(getter);
}

void WifiConfigurationAp::SetVolumeCallbacks(std::function<void(int)> setter,
                                             std::function<int()> getter)
{
    volume_setter_ = std::move(setter);
    volume_getter_ = std::move(getter);
}

void WifiConfigurationAp::SetDeviceStateGetter(std::function<std::string()> getter)
{
    device_state_getter_ = std::move(getter);
}

WifiConfigurationAp::WifiConfigurationAp()
{
    event_group_ = xEventGroupCreate();
    language_ = "zh-CN";
    instance_any_id_ = nullptr;
    instance_got_ip_ = nullptr;
}

std::vector<wifi_ap_record_t> WifiConfigurationAp::GetAccessPoints()
{
    std::lock_guard<std::mutex> lock(mutex_);
    return ap_records_;
}   

WifiConfigurationAp::~WifiConfigurationAp()
{
    Stop();
    if (instance_any_id_) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, instance_any_id_);
        instance_any_id_ = nullptr;
    }
    if (instance_got_ip_) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, instance_got_ip_);
        instance_got_ip_ = nullptr;
    }
    if (server_) {
        httpd_stop(server_);
        server_ = nullptr;
    }
    if (event_group_) {
        vEventGroupDelete(event_group_);
        event_group_ = nullptr;
    }
}

void WifiConfigurationAp::SetLanguage(const std::string &&language)
{
    language_ = language;
}

void WifiConfigurationAp::SetLanguage(const std::string &language)
{
    language_ = language;
}

void WifiConfigurationAp::SetSsidPrefix(const std::string &&ssid_prefix)
{
    ssid_prefix_ = ssid_prefix;
}

void WifiConfigurationAp::SetSsidPrefix(const std::string &ssid_prefix)
{
    ssid_prefix_ = ssid_prefix;
}

void WifiConfigurationAp::RegisterEventHandlers()
{
    if (!instance_any_id_) {
        ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                            ESP_EVENT_ANY_ID,
                                                            &WifiConfigurationAp::WifiEventHandler,
                                                            this,
                                                            &instance_any_id_));
    }
    if (!instance_got_ip_) {
        ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                            IP_EVENT_STA_GOT_IP,
                                                            &WifiConfigurationAp::IpEventHandler,
                                                            this,
                                                            &instance_got_ip_));
    }
}

// 不开热点，仅保证配网 Web 服务运行（STA 联网后用 IP 访问）
void WifiConfigurationAp::EnsurePortal()
{
    // 幂等：Web 服务已在运行（配网模式启动过、或本函数已拉起过）就直接返回
    if (server_ != nullptr) {
        return;
    }
    ESP_LOGI(TAG, "EnsurePortal: starting STA-mode web portal");
    RegisterEventHandlers();
    // 读取已保存的 Wi-Fi 高级项，供高级设置页显示真实值
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) == ESP_OK) {
        int8_t power;
        if (nvs_get_i8(nvs, "max_tx_power", &power) == ESP_OK) {
            max_tx_power_ = power;
        }
        uint8_t remember = 0;
        if (nvs_get_u8(nvs, "remember_bssid", &remember) == ESP_OK) {
            remember_bssid_ = remember != 0;
        }
        nvs_close(nvs);
    }
    BuildAdvancedGroups();
    // 【xg35】STA（联网后）门户退回 4 槽：xg34 提到 8 并非根因，反而每个 httpd
    // 会话槽（含 1KB recv_buf）多占约 4KB 堆；启用唤醒词+Opus 后 free sram 仅
    // 4~6KB（最低 2912B），正是首页 50KB 一次性发送撑爆 TCP 发送缓冲导致
    // httpd_sock_err: error in send : 11。配合本版首页改 1KB 分块发送
    // （SendBinaryChunked），单请求不再长时间占槽，4 槽 + LRU 足够浏览器
    // 8 路并发分批完成，同时把省下的堆留给httpd/lwIP 发送缓冲。
    StartWebServer(4);
}

// 【xg8】停止配网 Web 服务（事件处理器保持注册，析构才注销）。
// 监听套接字不能跨 WiFi 模式切换 / netif 销毁重建继续复用。
void WifiConfigurationAp::StopPortal()
{
    if (server_ != nullptr) {
        ESP_LOGI(TAG, "Stopping web server (portal)");
        httpd_stop(server_);
        server_ = nullptr;
    }
}

void WifiConfigurationAp::RestartPortal()
{
    StopPortal();
    EnsurePortal();
}

void WifiConfigurationAp::Start()
{
    // 【xg8】进入配网 AP 前先停掉旧 HTTP 服务（可能是 STA 模式遗留），
    // 等 StartAccessPoint() 建好 AP netif 后再重新 StartWebServer()。
    StopPortal();
    RegisterEventHandlers();

    StartAccessPoint();
    BuildAdvancedGroups();
    // 【xg11】配网 AP 模式：笔记本连上后会同时发 Windows NCSI 探测 + 浏览器 6 路并发请求，
    // 4 个会话槽不够 → 触发 LRU 强关在途连接/SYN 排队，表现为“连上后很久才打开页面”。
    // 提高到 8（httpd 另占 3 个内部 socket + DNS 1 个 = 12 <= LWIP_MAX_SOCKETS 14）。
    StartWebServer(8);

    // 不再在后台定时扫描（原实现每 10 秒一次 esp_wifi_scan_start）：
    // APSTA 模式下扫描会让 AP 短暂离开信道、beacon 中断，手机能扛住，
    // Windows 笔记本常在关联/拿 IP 阶段超时直接报“无法连接到此网络”。
    // 配网页打开或点“扫描”时由 /scan 按需做一次阻塞式扫描。
}

std::string WifiConfigurationAp::GetSsid()
{
    // Get MAC and use it to generate a unique SSID
    uint8_t mac[6];
#if CONFIG_IDF_TARGET_ESP32P4
    esp_wifi_get_mac(WIFI_IF_AP, mac);
#else
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP));
#endif
    char ssid[32];
    snprintf(ssid, sizeof(ssid), "%s-%02X%02X", ssid_prefix_.c_str(), mac[4], mac[5]);
    return std::string(ssid);
}

std::string WifiConfigurationAp::GetWebServerUrl()
{
    // http://192.168.4.1
    return "http://192.168.4.1";
}

void WifiConfigurationAp::StartAccessPoint()
{
    // Note: esp_netif_init() and esp_wifi_init() should be called once before calling this method
    // WiFi driver is initialized by WifiManager::Initialize() and kept alive
    
    // Create the default WiFi AP interface
    ap_netif_ = esp_netif_create_default_wifi_ap();

    // Get the SSID
    std::string ssid = GetSsid();

    // Set the WiFi configuration
    wifi_config_t wifi_config = {};
    strcpy((char *)wifi_config.ap.ssid, ssid.c_str());
    wifi_config.ap.ssid_len = ssid.length();
    wifi_config.ap.max_connection = 4;
    wifi_config.ap.authmode = WIFI_AUTH_OPEN;
    // 【12-27】热点兼容性加固（修电脑连配网热点反复 reason=2 认证超时）：
    // 固定信道 1：部分无线网卡对自动信道/边缘信道握手易失败
    // （PMF 用下方 esp_wifi_disable_pmf_config 关闭——IDF 6.1 的 wifi_config_t
    //   没有 pmf_cfg 成员，之前直接写 wifi_config.pmf_cfg 导致编译失败）
    wifi_config.ap.channel = 1;

    // Start the WiFi Access Point
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));
    // 【12-27】关 PMF（受保护管理帧）：部分 Intel/Windows 网卡对 PMF 兼容差，
    // 造成关联后 0.5 秒内被踢（AUTH_EXPIRE）。官方要求在 set_config 之后、
    // esp_wifi_start() 之前调用；OPEN 认证允许关闭。
    ESP_ERROR_CHECK(esp_wifi_disable_pmf_config(WIFI_IF_AP));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_start());

#ifdef CONFIG_SOC_WIFI_SUPPORT_5G
    ESP_ERROR_CHECK(esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO));
#else
    ESP_ERROR_CHECK(esp_wifi_set_band_mode(WIFI_BAND_MODE_2G_ONLY));
#endif

    // 【12-27 修复】IP/DHCP/DNS 设置移到 esp_wifi_start() 之后（对齐 IDF 官方示例顺序）。
    // 原来在 WiFi 启动前就 dhcps_stop→set_ip→dhcps_start，DHCP 服务器没有真正挂到
    // 已启用的 AP 接口上 → 手机关联成功却“无IP分配”。
    esp_netif_ip_info_t ip_info;
    IP4_ADDR(&ip_info.ip, 192, 168, 4, 1);
    IP4_ADDR(&ip_info.gw, 192, 168, 4, 1);
    IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);
    esp_netif_dhcps_stop(ap_netif_);
    esp_netif_set_ip_info(ap_netif_, &ip_info);
    ESP_ERROR_CHECK(esp_netif_dhcps_start(ap_netif_));
    ESP_LOGI(TAG, "AP DHCP server started (gateway 192.168.4.1)");

    // 【xg48】AP 配网不再启动 DNS 劫持服务器：
    // 旧实现把任意域名都解析到网关 192.168.4.1，手机/电脑连上配网 AP 后误以为
    // DNS 可用，随即发起 captive portal 探测；Apple(hotspot-detect.html 期望
    // 200+Success 正文)、Windows NCSI(期望 200+Microsoft Connect Test) 把 204
    // 空体判为“存在门户”，现代 iOS/Android 的 HTTPS(443) 探测因设备只开 80 端口
    // 而 TLS 失败也被判为门户 → 自动弹浏览器（xg45 只改 204 治不了根）。
    // 不劫持 DNS 后探测域名解析失败，系统判“无互联网”而不弹浏览器；手动打开
    // http://192.168.4.1 是 IP 直连，配网页照常可用。
    // 保留 dns_server_ 成员与 Stop() 逻辑以便需要时恢复，此处不再创建/启动。

    ESP_LOGI(TAG, "Access Point started with SSID %s", ssid.c_str());

    nvs_handle_t nvs;
    remember_bssid_ = false;
    esp_wifi_get_max_tx_power(&max_tx_power_);
    if (nvs_open("wifi", NVS_READONLY, &nvs) == ESP_OK) {
        int8_t power;
        if (nvs_get_i8(nvs, "max_tx_power", &power) == ESP_OK &&
            esp_wifi_set_max_tx_power(power) == ESP_OK) {
            max_tx_power_ = power;
        }
        uint8_t remember = 0;
        nvs_get_u8(nvs, "remember_bssid", &remember);
        remember_bssid_ = remember != 0;
        nvs_close(nvs);
    }
    // 排查“手机能连热点、电脑连不上”：若 NVS 里存过很小的最大发射功率，
    // 边界距离的笔记本会只搜得到却关联失败，这里把实际生效值打出来（单位 0.25dBm，80=20dBm）
    ESP_LOGI(TAG, "AP max_tx_power=%d (0.25dBm units, 80=20dBm)", max_tx_power_);
}

void WifiConfigurationAp::StartWebServer(uint8_t max_open_sockets)
{
    // The web server is intentionally kept alive across config-mode exit so
    // that after provisioning succeeds the board's STA IP serves the same
    // pages. Guard against restarting it on a subsequent config-mode entry.
    if (server_ != nullptr) {
        ESP_LOGI(TAG, "Web server already running");
        return;
    }
    // Start the web server
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    // 【xg11】路由数：46 固定 + captive 14（原 10 + Windows/现代探测 4）+ 1 兜底通配 = 61。
    // 之前 56 已用满（46+10），再加会返回 ESP_ERR_HTTPD_HANDLERS_FULL 被 ESP_ERROR_CHECK abort。
    // 新增蓝牙页 8 条 /bt/* 路由后为 69，原 68 上限刚好溢出（在 bt_disconnect 处 abort），上调到 96。
    config.max_uri_handlers = 96;
    config.uri_match_fn = httpd_uri_match_wildcard;
    // 并发连接限制：lwIP socket 总数有限（CONFIG_LWIP_MAX_SOCKETS=14），httpd 另占 3 个内部
    // socket（+ DNS 1 个），STA 模式用 4 防止 WebSocket/DNS/SNTP 打满（曾报 accept(23)）。
    // 配网 AP 模式由调用方传 8：Windows 连上后并发探测 + 浏览器 6 路请求，4 不够导致
    // LRU 强关在途请求/SYN 排队，页面打开很慢。满时仍按 LRU 回收最久未用连接。
    config.max_open_sockets = max_open_sockets;
    config.backlog_conn = (max_open_sockets > 4) ? 8 : 5;
    config.lru_purge_enable = true;
    // 【xg55】httpd 默认优先级 tskIDLE_PRIORITY+5，与 radio_play(5)/radio_aout(5) 同级、
    // 且高于 m3u8_prefetch(4)。C3 单核上刷新配网页时，httpd 发 51KB 首页 + 并发多路
    // 短连接会抢占单核、把电台拉流挤断（esp-tls select() timeout / open=28674 /
    // Segment stalled）。降到 +3，低于电台全部任务，让电台优先，Web 仍可正常响应。
    config.task_priority = tskIDLE_PRIORITY + 3;
    // 配网 AP 模式（max_open_sockets=8）保留 15s 兼容 5G 慢连接；STA 门户（4 槽）
    // 设备已联网，缩短到 5s 让刷新中断的半开连接尽快释放 httpd 槽与 lwIP socket，
    // 避免逼近 CONFIG_LWIP_MAX_SOCKETS=14 挤掉电台 esp_http_client 建连。
    config.recv_wait_timeout = (max_open_sockets > 4) ? 15 : 5;
    config.send_wait_timeout = (max_open_sockets > 4) ? 15 : 5;
    // 【xg80】低堆下 httpd_start 可能分配 4096B 任务栈/会话结构失败（小智待机唤醒词常驻、
    // 内部堆仅 ~7KB、largest ~1.3KB）。原 ESP_ERROR_CHECK 会直接 abort 整机重启，
    // 正是「浏览器 IP 打不开、重启一下 C3 才好」的元凶之一。改为软失败：不 abort，
    // 打印此刻堆状态后返回，server_ 保持 nullptr，由 WifiManager 的独立任务延迟重试
    // （等唤醒词/音频任务稳定、堆回落后即可成功），全程不需要重启 C3。
    esp_err_t start_ret = httpd_start(&server_, &config);
    if (start_ret != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s (free_heap=%u largest=%u), portal not started",
                 esp_err_to_name(start_ret),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        server_ = nullptr;
        return;
    }

    // Register the index.html file
    httpd_uri_t index_html = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = [](httpd_req_t *req) -> esp_err_t {
            // 禁止浏览器缓存旧页面：固件升级后必须立即加载新版配网页
            httpd_resp_set_type(req, "text/html; charset=utf-8");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
            httpd_resp_set_hdr(req, "Pragma", "no-cache");
            httpd_resp_set_hdr(req, "Expires", "0");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_set_hdr(req, "Vary", "Accept-Encoding");
            if (RequestAcceptsGzip(req)) {
                httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
                SendBinaryChunked(req, index_html_gz_start,
                                  static_cast<size_t>(index_html_gz_end - index_html_gz_start));
            } else {
                SendBinaryChunked(req, index_html_start, strlen(index_html_start));
            }
            return ESP_OK;
        },
        .user_ctx = NULL
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &index_html));

    // GET /logs -> 运行日志查看页（自包含 HTML，自动刷新 /logs/text）
    static const char kLogsHtml[] = R"LOGSHTML(<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>运行日志</title>
<style>
html,body{margin:0;background:#fff;color:#1a1a1a;font-family:ui-monospace,Menlo,Consolas,"Courier New",monospace;}
header{display:flex;align-items:center;gap:12px;padding:10px 14px;background:#f5f5f5;border-bottom:1px solid #ddd;position:sticky;top:0;z-index:2;}
header h1{font-size:15px;margin:0;font-weight:600;}
header a{color:#0066cc;text-decoration:none;font-size:13px;}
header button{margin-left:auto;background:#fff;color:#1a1a1a;border:1px solid #ccc;border-radius:6px;padding:6px 10px;font-size:13px;cursor:pointer;}
#log{white-space:pre-wrap;word-break:break-all;font-size:12px;line-height:1.6;padding:10px 14px 24px;margin:0;}
.lv-i{color:#2e7d32;} .lv-w{color:#e65100;} .lv-e{color:#c62828;}
</style>
</head>
<body>
<header><h1>运行日志</h1><a href="/#debug">← 返回调试</a><button id="toggle">暂停刷新</button></header>
<pre id="log">加载中…</pre>
<script>
const logEl = document.getElementById('log');
let paused = false, last = '';
function esc(s){return s.replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;');}
function render(text) {
  if (!text) { logEl.innerHTML = '(暂无日志)'; return; }
  const lines = text.split('\n');
  let html = '';
  for (let i = 0; i < lines.length; i++) {
    const line = lines[i];
    let cls = '';
    const m = line.match(/^\w+\s*\(\d+\)\s+([IWE])/);
    if (m) {
      if (m[1] === 'I') cls = 'lv-i';
      else if (m[1] === 'W') cls = 'lv-w';
      else if (m[1] === 'E') cls = 'lv-e';
    }
    html += '<span class="' + cls + '">' + esc(line) + '</span>\n';
  }
  logEl.innerHTML = html;
}
async function pull() {
if (paused) return;
try {
const r = await fetch('/logs/text', { cache: 'no-store' });
const t = await r.text();
if (t !== last) {
const atBottom = (window.innerHeight + window.scrollY) >= (document.body.scrollHeight - 80);
last = t;
render(t);
if (atBottom) window.scrollTo(0, document.body.scrollHeight);
}
} catch (e) {}
}
document.getElementById('toggle').onclick = function () {
paused = !paused;
this.textContent = paused ? '继续刷新' : '暂停刷新';
};
pull();
setInterval(pull, 1500);
</script>
</body>
</html>
)LOGSHTML";
    const httpd_uri_t logs_page = {
        .uri = "/logs", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            httpd_resp_set_type(req, "text/html; charset=utf-8");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
            httpd_resp_set_hdr(req, "Pragma", "no-cache");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_send(req, kLogsHtml, strlen(kLogsHtml));
            return ESP_OK;
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &logs_page));

    // GET /logs/text -> 最近运行日志（纯文本，分块直读环形缓冲，不用整块快照）
    const httpd_uri_t logs_text = {
        .uri = "/logs/text", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            httpd_resp_set_type(req, "text/plain; charset=utf-8");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            size_t start, n;
            LogRingPos(&start, &n);
            if (n == 0) {
                return httpd_resp_sendstr(req, "");
            }
            // 分块拷出→发送（httpd 无 Content-Length 自动 chunked）：1KB 栈缓冲，
            // 零额外堆/静态分配；跨块边界若并发写日志会有轻微错位，诊断用途可接受
            char piece[1024];
            size_t sent = 0;
            while (sent < n) {
                size_t want = std::min(sizeof(piece), n - sent);
                LogRingCopy(piece, start, sent, want);
                if (httpd_resp_send_chunk(req, piece, want) != ESP_OK) {
                    return ESP_FAIL;
                }
                sent += want;
            }
            return httpd_resp_send_chunk(req, nullptr, 0);  // 结束 chunked 响应
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &logs_text));

    // Register the /saved/list URI
    //   default           -> ["ssid", ...]            (used by the Wi-Fi tab)
    //   ?with_password=1  -> [{"ssid","password","channel"}, ...]  (config export)
    httpd_uri_t saved_list = {
        .uri = "/saved/list",
        .method = HTTP_GET,
        .handler = [](httpd_req_t *req) -> esp_err_t {
            auto ssid_list = SsidManager::GetInstance().GetSsidList();
            bool with_password = false;
            char query[64] = {};
            if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
                char value[8] = {};
                if (httpd_query_key_value(query, "with_password", value, sizeof(value)) == ESP_OK &&
                    strcmp(value, "1") == 0) {
                    with_password = true;
                }
            }
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            if (!with_password) {
                std::string json_str = "[";
                for (const auto& ssid : ssid_list) {
                    json_str += "\"" + ssid.ssid + "\",";
                }
                if (json_str.length() > 1) {
                    json_str.pop_back(); // Remove the last comma
                }
                json_str += "]";
                httpd_resp_send(req, json_str.c_str(), HTTPD_RESP_USE_STRLEN);
                return ESP_OK;
            }
            cJSON* arr = cJSON_CreateArray();
            for (const auto& ssid : ssid_list) {
                cJSON* item = cJSON_CreateObject();
                if (!item) continue;
                cJSON_AddStringToObject(item, "ssid", ssid.ssid.c_str());
                cJSON_AddStringToObject(item, "password", ssid.password.c_str());
                cJSON_AddNumberToObject(item, "channel", ssid.channel);
                cJSON_AddItemToArray(arr, item);
            }
            char* out = cJSON_PrintUnformatted(arr);
            cJSON_Delete(arr);
            if (!out) {
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot encode saved list");
                return ESP_FAIL;
            }
            httpd_resp_sendstr(req, out);
            cJSON_free(out);
            return ESP_OK;
        },
        .user_ctx = NULL
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &saved_list));

    // POST /saved/import -> replace the whole saved Wi-Fi list from a config file.
    // Body: {"networks":[{"ssid":"...","password":"..."}, ...]}
    const httpd_uri_t saved_import = {
        .uri = "/saved/import",
        .method = HTTP_POST,
        .handler = [](httpd_req_t *req) -> esp_err_t {
            constexpr size_t kMaxBody = 4096;
            if (req->content_len == 0 || req->content_len > kMaxBody) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
                return ESP_FAIL;
            }
            std::string body(req->content_len, '\0');
            size_t received = 0;
            while (received < body.size()) {
                int count = httpd_req_recv(req, body.data() + received, body.size() - received);
                if (count == HTTPD_SOCK_ERR_TIMEOUT) {
                    httpd_resp_send_408(req);
                    return ESP_FAIL;
                }
                if (count <= 0) {
                    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete request");
                    return ESP_FAIL;
                }
                received += count;
            }
            cJSON* json = cJSON_Parse(body.c_str());
            cJSON* networks = json ? cJSON_GetObjectItemCaseSensitive(json, "networks") : nullptr;
            if (!json || !cJSON_IsArray(networks)) {
                if (json) cJSON_Delete(json);
                httpd_resp_send(req, "{\"success\":false,\"error\":\"Invalid networks\"}",
                                HTTPD_RESP_USE_STRLEN);
                return ESP_OK;
            }
            std::vector<std::pair<std::string, std::string>> list;
            cJSON* item = nullptr;
            cJSON_ArrayForEach(item, networks) {
                cJSON* ssid_item = cJSON_GetObjectItemCaseSensitive(item, "ssid");
                cJSON* password_item = cJSON_GetObjectItemCaseSensitive(item, "password");
                if (!cJSON_IsString(ssid_item) || !ssid_item->valuestring) continue;
                std::string ssid_str = ssid_item->valuestring;
                if (ssid_str.empty() || ssid_str.size() > 32) continue;
                std::string password_str;
                if (cJSON_IsString(password_item) && password_item->valuestring) {
                    password_str = password_item->valuestring;
                    if (password_str.size() > 64) continue;
                }
                list.emplace_back(std::move(ssid_str), std::move(password_str));
                if (list.size() >= 10) break;
            }
            cJSON_Delete(json);
            auto& manager = SsidManager::GetInstance();
            manager.Clear();
            // AddSsid inserts at the front; iterate backwards to keep file order
            // (the first line stays the preferred/default network).
            for (auto it = list.rbegin(); it != list.rend(); ++it) {
                manager.AddSsid(it->first, it->second);
            }
            char buf[48];
            snprintf(buf, sizeof(buf), "{\"success\":true,\"count\":%u}",
                     static_cast<unsigned>(list.size()));
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_sendstr(req, buf);
            return ESP_OK;
        },
        .user_ctx = nullptr
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &saved_import));

    // Register the /saved/set_default URI
    httpd_uri_t saved_set_default = {
        .uri = "/saved/set_default",
        .method = HTTP_GET,
        .handler = [](httpd_req_t *req) -> esp_err_t {
            std::string uri = req->uri;
            auto pos = uri.find("?index=");
            if (pos != std::string::npos) {
                int index = -1;
                sscanf(&req->uri[pos+7], "%d", &index);
                ESP_LOGI(TAG, "Set default item %d", index);
                SsidManager::GetInstance().SetDefaultSsid(index);
            }
            // send {}
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_send(req, "{}", HTTPD_RESP_USE_STRLEN);
            return ESP_OK;
        },
        .user_ctx = NULL
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &saved_set_default));

    // Register the /saved/delete URI
    httpd_uri_t saved_delete = {
        .uri = "/saved/delete",
        .method = HTTP_GET,
        .handler = [](httpd_req_t *req) -> esp_err_t {
            std::string uri = req->uri;
            auto pos = uri.find("?index=");
            if (pos != std::string::npos) {
                int index = -1;
                sscanf(&req->uri[pos+7], "%d", &index);
                ESP_LOGI(TAG, "Delete saved list item %d", index);
                SsidManager::GetInstance().RemoveSsid(index);
            }
            // send {}
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_send(req, "{}", HTTPD_RESP_USE_STRLEN);
            return ESP_OK;
        },
        .user_ctx = NULL
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &saved_delete));

    // GET /saved/move?index=N&dir=up|down -> 与相邻已保存 WiFi 交换顺序（顺序即连接优先级，第一项优先）
    httpd_uri_t saved_move = {
        .uri = "/saved/move",
        .method = HTTP_GET,
        .handler = [](httpd_req_t *req) -> esp_err_t {
            std::string uri = req->uri;
            int index = -1;
            int delta = 0;
            auto pos = uri.find("?index=");
            if (pos != std::string::npos) {
                sscanf(&req->uri[pos + 7], "%d", &index);
            }
            if (uri.find("dir=up") != std::string::npos) {
                delta = -1;
            } else if (uri.find("dir=down") != std::string::npos) {
                delta = 1;
            }
            if (index >= 0 && (delta == -1 || delta == 1)) {
                ESP_LOGI(TAG, "Move saved item %d by %d", index, delta);
                SsidManager::GetInstance().MoveSsid(index, delta);
            }
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_send(req, "{}", HTTPD_RESP_USE_STRLEN);
            return ESP_OK;
        },
        .user_ctx = NULL
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &saved_move));

    // Register the /scan URI
    //   GET /scan           -> on-demand blocking scan (refresh list)
    //   GET /scan?hidden=1  -> on-demand blocking scan including hidden SSIDs
    httpd_uri_t scan = {
        .uri = "/scan",
        .method = HTTP_GET,
        .handler = [](httpd_req_t *req) -> esp_err_t {
            auto *this_ = static_cast<WifiConfigurationAp *>(req->user_ctx);

            // 按需扫描：配网页打开/点“扫描”时才调用本接口，不再后台定时扫描。
            bool hidden_scan = false;
            char query[32] = {};
            if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
                char val[8] = {};
                if (httpd_query_key_value(query, "hidden", val, sizeof(val)) == ESP_OK &&
                    strcmp(val, "1") == 0) {
                    hidden_scan = true;
                }
            }

            wifi_scan_config_t cfg = {};
            cfg.show_hidden = hidden_scan;           // 发现隐藏 SSID（?hidden=1 时）
            cfg.scan_type = WIFI_SCAN_TYPE_ACTIVE;   // 主动发 Probe Request
            // 【xg3】缩短每信道主动扫描等待：IDF 默认 active.max=120ms，
            // 13 信道最坏要扫 ~1.6s；扫描期间 AP 必须离开信道 1，笔记本会丢包/断链，
            // 配网页的 /scan 请求就卡死（表现为一直“扫描中…”）。
            // 改成 40ms（隐藏 80ms）全信道约 0.5s / 1s，AP 很快回到信道 1。
            cfg.scan_time.active.min = 0;
            cfg.scan_time.active.max = hidden_scan ? 80 : 40;
            cfg.scan_time.passive = 80;
            // 防止上次扫描卡死残留（导致本次 start 返回 ESP_ERR_WIFI_STATE）
            esp_wifi_scan_stop();
            ESP_LOGI(TAG, "On-demand scan starting%s (max %dms/ch)...",
                hidden_scan ? " (hidden)" : "", cfg.scan_time.active.max);
            int64_t scan_start_us = esp_timer_get_time();
            esp_err_t err = esp_wifi_scan_start(&cfg, true);  // 阻塞式
            if (err == ESP_ERR_WIFI_STATE) {
                // STA 仍在连接态/驱动忙：停一下再重试一次，避免直接回旧缓存
                esp_wifi_scan_stop();
                vTaskDelay(pdMS_TO_TICKS(50));
                err = esp_wifi_scan_start(&cfg, true);
            }
            if (err == ESP_OK) {
                std::lock_guard<std::mutex> lock(this_->mutex_);
                uint16_t ap_num = 0;
                esp_wifi_scan_get_ap_num(&ap_num);
                this_->ap_records_.resize(ap_num);
                esp_wifi_scan_get_ap_records(&ap_num, this_->ap_records_.data());
                this_->ap_records_.resize(ap_num);
                ESP_LOGI(TAG, "Scan done: %d APs found in %lld ms", ap_num,
                    (long long)((esp_timer_get_time() - scan_start_us) / 1000));
            } else {
                ESP_LOGW(TAG, "Scan failed: %s, serving cached list", esp_err_to_name(err));
            }

            std::lock_guard<std::mutex> lock(this_->mutex_);

            // Check if 5G is supported
            bool support_5g = false;
#ifdef CONFIG_SOC_WIFI_SUPPORT_5G
            support_5g = true;
#endif

            // Send the scan results as JSON
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_sendstr_chunk(req, "{\"support_5g\":");
            httpd_resp_sendstr_chunk(req, support_5g ? "true" : "false");
            httpd_resp_sendstr_chunk(req, ",\"aps\":[");
            for (int i = 0; i < (int)this_->ap_records_.size(); i++) {
                ESP_LOGI(TAG, "SSID: %s, RSSI: %d, Authmode: %d",
                    (char *)this_->ap_records_[i].ssid, this_->ap_records_[i].rssi, this_->ap_records_[i].authmode);
                // 【xg3】SSID 做 JSON 转义：附近若有 SSID 带 " 或 \ 或控制字符，
                // 原来的 %s 直插会产出非法 JSON → 前端 response.json() 抛异常 →
                // 页面永远停在“扫描中…”（点扫描一个劲地扫却出不来列表）。
                char esc[200];
                size_t e = 0;
                const unsigned char *ssid_raw =
                    (const unsigned char *)this_->ap_records_[i].ssid;
                for (int k = 0; k < 32 && ssid_raw[k] != 0 && e + 8 < sizeof(esc); ++k) {
                    unsigned char c = ssid_raw[k];
                    if (c == '"' || c == '\\') {
                        esc[e++] = '\\';
                        esc[e++] = (char)c;
                    } else if (c < 0x20) {
                        e += snprintf(esc + e, sizeof(esc) - e, "\\u%04x", c);
                    } else {
                        esc[e++] = (char)c;
                    }
                }
                esc[e] = '\0';
                char buf[256];
                snprintf(buf, sizeof(buf), "{\"ssid\":\"%s\",\"rssi\":%d,\"authmode\":%d}",
                    esc, this_->ap_records_[i].rssi, this_->ap_records_[i].authmode);
                httpd_resp_sendstr_chunk(req, buf);
                if (i < (int)this_->ap_records_.size() - 1) {
                    httpd_resp_sendstr_chunk(req, ",");
                }
            }
            httpd_resp_sendstr_chunk(req, "]}");
            httpd_resp_sendstr_chunk(req, NULL);
            return ESP_OK;
        },
        .user_ctx = this
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &scan));

    // Register the form submission
    httpd_uri_t form_submit = {
        .uri = "/submit",
        .method = HTTP_POST,
        .handler = [](httpd_req_t *req) -> esp_err_t {
            char *buf;
            size_t buf_len = req->content_len;
            if (buf_len > 1024) { // 限制最大请求体大小
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Payload too large");
                return ESP_FAIL;
            }

            buf = (char *)malloc(buf_len + 1);
            if (!buf) {
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to allocate memory");
                return ESP_FAIL;
            }

            int ret = httpd_req_recv(req, buf, buf_len);
            if (ret <= 0) {
                free(buf);
                if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
                    httpd_resp_send_408(req);
                } else {
                    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive request");
                }
                return ESP_FAIL;
            }
            buf[ret] = '\0';

            // 解析 JSON 数据
            cJSON *json = cJSON_Parse(buf);
            free(buf);
            if (!json) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
                return ESP_FAIL;
            }

            cJSON *ssid_item = cJSON_GetObjectItemCaseSensitive(json, "ssid");
            cJSON *password_item = cJSON_GetObjectItemCaseSensitive(json, "password");

            if (!cJSON_IsString(ssid_item) || (ssid_item->valuestring == NULL) || (strlen(ssid_item->valuestring) >= 33)) {
                cJSON_Delete(json);
                httpd_resp_send(req, "{\"success\":false,\"error\":\"Invalid SSID\"}", HTTPD_RESP_USE_STRLEN);
                return ESP_OK;
            }

            std::string ssid_str = ssid_item->valuestring;
            std::string password_str = "";
            if (cJSON_IsString(password_item) && (password_item->valuestring != NULL) && (strlen(password_item->valuestring) < 65)) {
                password_str = password_item->valuestring;
            }

            // 获取当前对象
            auto *this_ = static_cast<WifiConfigurationAp *>(req->user_ctx);
            if (!this_->ConnectToWifi(ssid_str, password_str)) {
                cJSON_Delete(json);
                httpd_resp_send(req, "{\"success\":false,\"error\":\"Failed to connect to the Access Point\"}", HTTPD_RESP_USE_STRLEN);
                return ESP_OK;
            }

            this_->Save(ssid_str, password_str);
            cJSON_Delete(json);
            // 设置成功响应
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);
            return ESP_OK;
        },
        .user_ctx = this
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &form_submit));

    // Register the done.html page
    httpd_uri_t done_html = {
        .uri = "/done.html",
        .method = HTTP_GET,
        .handler = [](httpd_req_t *req) -> esp_err_t {
            httpd_resp_set_type(req, "text/html; charset=utf-8");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_set_hdr(req, "Vary", "Accept-Encoding");
            if (RequestAcceptsGzip(req)) {
                httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
                httpd_resp_send(req, done_html_gz_start, done_html_gz_end - done_html_gz_start);
            } else {
                httpd_resp_send(req, done_html_start, strlen(done_html_start));
            }
            return ESP_OK;
        },
        .user_ctx = NULL
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &done_html));

    // Register the exit endpoint - exits config mode without rebooting
    httpd_uri_t exit_config = {
        .uri = "/exit",
        .method = HTTP_POST,
        .handler = [](httpd_req_t *req) -> esp_err_t {
            auto* this_ = static_cast<WifiConfigurationAp*>(req->user_ctx);
            
            // 设置响应头，防止浏览器缓存
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            // 发送响应
            httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);
            
            // 延迟调用回调，确保HTTP响应完全发送
            ESP_LOGI(TAG, "Exiting config mode...");
            xTaskCreate([](void *ctx) {
                // 等待200ms确保HTTP响应完全发送
                vTaskDelay(pdMS_TO_TICKS(200));
                
                auto* self = static_cast<WifiConfigurationAp*>(ctx);
                // 通知回调退出配网模式
                if (self->on_exit_requested_) {
                    self->on_exit_requested_();
                }
                vTaskDelete(NULL);
            }, "exit_config_task", 4096, this_, 5, NULL);
            
            return ESP_OK;
        },
        .user_ctx = this
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &exit_config));

    // 【xg45/xg48】屏蔽 AP 连接后自动弹浏览器：captive portal 探测端点与兜底 /* 一律回
    // 204 No Content（表示"网络正常、无需门户"），不再 302 到配网页。真正根子在 xg48：
    // AP 已不再启动 DNS 劫持，探测域名解析不出来，系统不会发起 captive 探测、也不弹窗；
    // 本 handler 作为第二道防线，兜住少数直连 192.168.4.1 的探测请求（回 204 不弹）。
    // 需要配网时仍可手动打开 http://192.168.4.1（首页 / 精确注册在前，不受影响）。
    auto captive_portal_handler = [](httpd_req_t *req) -> esp_err_t {
        httpd_resp_set_status(req, "204 No Content");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    };

    // Register all common captive portal detection endpoints
    const char* captive_portal_urls[] = {
        "/hotspot-detect.html",    // Apple
        "/generate_204*",           // Android
        "/mobile/status.php",      // Android
        "/check_network_status.txt", // Windows（旧 NCSI）
        "/ncsi.txt",              // Windows（更旧 NCSI）
        "/fwlink/",               // Microsoft
        "/connectivity-check.html", // Firefox
        "/success.txt",           // Various
        "/portal.html",           // Various
        "/library/test/success.html", // Apple
        // 【xg11】现代 Windows 10/11 NCSI：探测 /connecttest.txt，判定门户后自动弹
        // http://www.msftconnecttest.com/redirect；之前两者都 404 → Windows 一直判不出
        // 门户、自动登录页来得极慢。另补 Chrome/ChromiumOS 与 Firefox 新探测路径。
        "/connecttest.txt",       // Windows 10/11 NCSI
        "/redirect",              // Windows 10/11 门户跳转
        "/gen_204",               // Chrome / ChromiumOS
        "/canonical.html"         // Firefox 门户检测
    };

    for (const auto& url : captive_portal_urls) {
        httpd_uri_t redirect_uri = {
            .uri = url,
            .method = HTTP_GET,
            .handler = captive_portal_handler,
            .user_ctx = this
        };
        ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &redirect_uri));
    }

    const httpd_uri_t advanced_script = {
        .uri = "/advanced.js", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) {
            httpd_resp_set_type(req, "application/javascript; charset=utf-8");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
            httpd_resp_set_hdr(req, "Pragma", "no-cache");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_set_hdr(req, "Vary", "Accept-Encoding");
            if (RequestAcceptsGzip(req)) {
                httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
                return httpd_resp_send(req, advanced_js_gz_start, advanced_js_gz_end - advanced_js_gz_start);
            }
            return httpd_resp_sendstr(req, advanced_js_start);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &advanced_script));
    const httpd_uri_t advanced_config = {
        .uri = "/advanced/config", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) {
            return static_cast<WifiConfigurationAp*>(req->user_ctx)->GetAdvancedConfig(req);
        },
        .user_ctx = this,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &advanced_config));
    const httpd_uri_t advanced_submit = {
        .uri = "/advanced/submit", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) {
            return static_cast<WifiConfigurationAp*>(req->user_ctx)->SaveAdvancedConfig(req);
        },
        .user_ctx = this,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &advanced_submit));

    // GET /status -> device status for the Status tab (works in both config AP
    // mode and STA mode, so the board's LAN IP is visible when accessed by IP).
    const httpd_uri_t status = {
        .uri = "/status", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            // 网络流量统计：确保 hook 在位并计算实时速率
            EnsureTrafficHooks();
            uint32_t up_bps = 0, down_bps = 0;
            GetTrafficSpeed(&up_bps, &down_bps);
            char ip[16] = "192.168.4.1";
            bool sta_connected = false;
            esp_netif_t* sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
            esp_netif_ip_info_t ip_info = {};
            if (sta && esp_netif_get_ip_info(sta, &ip_info) == ESP_OK && ip_info.ip.addr != 0) {
                esp_ip4addr_ntoa(&ip_info.ip, ip, sizeof(ip));
                sta_connected = true;
            }
            uint8_t mac[6] = {0};
            esp_read_mac(mac, ESP_MAC_WIFI_STA);
            char mac_str[18];
            snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                     mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
            char ssid[33] = "";
            int rssi = 0;
            wifi_ap_record_t ap_info = {};
            if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
                strncpy(ssid, reinterpret_cast<const char*>(ap_info.ssid), sizeof(ssid) - 1);
                rssi = ap_info.rssi;
            }
            // CPU 实时占用 / 温度与 LogDiagnostics 共用同一套采样状态（见匿名 namespace）
            int cpu_used = GetCpuUsedPercent();
            int cpu_free = 100 - cpu_used;
            // CPU 频率是编译期确定的（sdkconfig: CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ，本板 classic ESP32 设 240），
            // 用编译期常量代替私有 API esp_clk_cpu_freq()（esp_private/esp_clk.h 无跨版本兼容承诺）
            int cpu_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
            // 【xg25】CPU 内置温度传感器：仅 /status 访问时允许懒初始化 install/enable
            float cpu_temp = 0.0f;
            bool has_cpu_temp = false;
            cpu_temp = GetCpuTemperature(&has_cpu_temp, true);
            // 内部堆（KiB）
            // 【xg14】空闲量必须只算内部 RAM：esp_get_free_heap_size() 走 MALLOC_CAP_DEFAULT，
            // 有 PSRAM 时把 1MB 多外部空闲一起算进来（593KB > 内部堆总量），导致
            // heap_total - heap_free 为负 → 页面显示“已用 0 KiB / 空闲 593 KiB”。
            // 【classic ESP32】不能加 MALLOC_CAP_8BIT：本芯片 IRAM 堆（本固件
            // 0x4008FAD0~0x400A0000 约 65 KiB，仅 MALLOC_CAP_32BIT|EXEC，无 8BIT）
            // 也属于内部 RAM 堆，加了 8BIT 会把它整个排除，total 只剩 DRAM/DIRAM 的
            // ~266 KiB（页面 已用174/空闲91 就是这样来的），和串口 free sram 不同口径。
            // 统一用 MALLOC_CAP_INTERNAL 后 total = ~331 KiB（266 DRAM + 65 IRAM），
            // 与 SystemInfo::PrintHeapStats 的 free sram 同口径。注意总 SRAM 520KB
            // 不等于堆：双核 I-cache 64KB、IRAM 代码 ~63KB、静态 data/bss ~58KB、
            // ROM 保留 ~4KB 都不在堆里（64+63+58+4+331 ≈ 520）。
            size_t heap_total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
            size_t heap_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
            uint32_t heap_used = (heap_total > heap_free) ? (uint32_t)((heap_total - heap_free) / 1024) : 0;
            // PSRAM 自动检测：只有真正存在外部堆（SPIRAM）时前端才显示这一行
            bool has_psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
            uint32_t psram_used = 0, psram_free = 0;
            if (has_psram) {
                size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
                size_t psram_free_bytes = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
                psram_free = (uint32_t)(psram_free_bytes / 1024);
                psram_used = (uint32_t)((psram_total > psram_free_bytes ? psram_total - psram_free_bytes : 0) / 1024);
            }
            // 固件版本 / 运行时间 / 当前时间 / 网络模式 / 设备状态（补齐状态页）
            const esp_app_desc_t* app_desc = esp_app_get_description();
            const char* version = (app_desc != nullptr && app_desc->version[0] != '\0')
                                      ? app_desc->version : "";
            uint32_t uptime = (uint32_t)(esp_timer_get_time() / 1000000LL);
            char time_str[24] = "";
            time_t now_epoch = time(nullptr);
            if (now_epoch > 1700000000) {  // 已通过 SNTP/OTA 校时
                struct tm tm_now = {};
                localtime_r(&now_epoch, &tm_now);
                strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", &tm_now);
            }
            const char* net_mode = sta_connected ? "STA" : "AP";
            char playing[24] = "unknown";
            if (device_state_getter_) {
                std::string state = device_state_getter_();
                snprintf(playing, sizeof(playing), "%s", state.empty() ? "unknown" : state.c_str());
            }
            // 本板没有电池检测电路，battery 固定为空，前端显示“不支持”
            const char* battery = "";
            int volume_now = volume_getter_ ? volume_getter_() : 70;
            if (volume_now < 0) volume_now = 0;
            if (volume_now > 100) volume_now = 100;
            // SSID 可能包含引号/反斜杠，做 JSON 转义避免破坏响应
            char ssid_esc[140] = "";
            {
                size_t j = 0;
                for (size_t i = 0; ssid[i] != '\0' && j + 7 < sizeof(ssid_esc); ++i) {
                    unsigned char c = (unsigned char)ssid[i];
                    if (c == '"' || c == '\\') {
                        ssid_esc[j++] = '\\';
                        ssid_esc[j++] = (char)c;
                    } else if (c < 0x20) {
                        j += (size_t)snprintf(ssid_esc + j, sizeof(ssid_esc) - j, "\\u%04x", c);
                    } else {
                        ssid_esc[j++] = (char)c;
                    }
                }
                ssid_esc[j] = '\0';
            }
            char buf[1024];
            snprintf(buf, sizeof(buf),
                "{\"ip\":\"%s\",\"mac\":\"%s\",\"mode\":\"%s\","
                "\"version\":\"%s\",\"time\":\"%s\",\"uptime\":%lu,"
                "\"playing\":\"%s\",\"battery\":\"%s\","
                "\"ssid\":\"%s\",\"rssi\":%d,"
                "\"heap_used\":%lu,\"heap_free\":%lu,"
                "\"has_psram\":%s,\"psram_used\":%lu,\"psram_free\":%lu,"
                "\"cpu_mhz\":%d,\"cpu_used\":%d,\"cpu_free\":%d,"
                "\"cpu_temp\":%.1f,\"has_cpu_temp\":%s,"
                "\"net_ssid\":\"%s\",\"net_rssi\":%d,\"net_ip\":\"%s\","
                "\"up_speed\":%lu,\"down_speed\":%lu,"
                "\"volume\":%d,\"radio\":%d}",
                ip, mac_str, net_mode,
                version, time_str, (unsigned long)uptime,
                playing, battery,
                ssid_esc, rssi,
                (unsigned long)heap_used, (unsigned long)(heap_free / 1024),
                has_psram ? "true" : "false",
                (unsigned long)psram_used, (unsigned long)psram_free,
                cpu_mhz, cpu_used, cpu_free,
                static_cast<double>(cpu_temp), has_cpu_temp ? "true" : "false",
                ssid_esc, rssi, ip,
                (unsigned long)up_bps, (unsigned long)down_bps,
                volume_now, mode_getter_ && mode_getter_() ? 1 : 0);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &status));

    // GET /restart -> reboot the board.
    // 【xg9】先回包，再在 httpd 任务里等 500ms 直接 esp_restart()。回包数据已交给
    // lwIP（tcpip 线程独立收发，不依赖 httpd 任务），浏览器仍能收到 "restarting"。
    // 原来用 xTaskCreate 起 deferred_restart 任务且不检查返回值：任务创建失败时
    // 只回了 "restarting" 却永远不会重启（网页端表现为“提示要重启，设备没重启”）。
    const httpd_uri_t restart = {
        .uri = "/restart", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            ESP_LOGI(TAG, "GET /restart -> rebooting in 500 ms");
            httpd_resp_set_type(req, "text/plain");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            esp_err_t err = httpd_resp_sendstr(req, "restarting");
            vTaskDelay(pdMS_TO_TICKS(500));
            esp_restart();
            return err;
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &restart));

    // GET /screenshot.jpg -> capture the active display as JPEG and force download.
    // LVGL snapshot + JPEG encoding run on a dedicated task; doing them on the
    // HTTP server's 4KB-stack task crashes/reboots the device.
    const httpd_uri_t screenshot = {
        .uri = "/screenshot.jpg", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            auto send_unavailable = [](httpd_req_t* r, const char* message) -> esp_err_t {
                httpd_resp_set_status(r, "503 Service Unavailable");
                httpd_resp_set_type(r, "text/plain; charset=utf-8");
                httpd_resp_set_hdr(r, "Cache-Control", "no-store");
                httpd_resp_set_hdr(r, "Connection", "close");
                return httpd_resp_sendstr(r, message);
            };

            if (!screen_capture_callback_) {
                return send_unavailable(req, "屏幕截图暂不可用（设备未就绪或显示驱动不支持）");
            }
            if (s_screenshot_busy.exchange(true)) {
                return send_unavailable(req, "屏幕截图正在生成，请稍后重试");
            }

            auto ctx = std::make_shared<ScreenshotTaskContext>();
            ctx->callback = screen_capture_callback_;
            ctx->event = xEventGroupCreate();
            if (!ctx->event) {
                s_screenshot_busy.store(false);
                return send_unavailable(req, "屏幕截图暂不可用（系统资源不足）");
            }

            auto* holder = new std::shared_ptr<ScreenshotTaskContext>(ctx);
            TaskHandle_t task = nullptr;
            BaseType_t created = xTaskCreate(ScreenshotTask, "screenshot", 12288, holder, 5, &task);
            if (created != pdPASS) {
                delete holder;
                vEventGroupDelete(ctx->event);
                ctx->event = nullptr;
                s_screenshot_busy.store(false);
                return send_unavailable(req, "屏幕截图暂不可用（无法启动截图任务）");
            }

            EventBits_t bits = xEventGroupWaitBits(ctx->event, SCREENSHOT_DONE_BIT, pdFALSE, pdTRUE,
                                                    pdMS_TO_TICKS(10000));
            if (!(bits & SCREENSHOT_DONE_BIT)) {
                ESP_LOGW(TAG, "Screenshot task timed out");
            }
            if (!(bits & SCREENSHOT_DONE_BIT) || !ctx->ok || ctx->jpeg.empty()) {
                return send_unavailable(req, "屏幕截图暂不可用（屏幕熄屏、编码失败或请求超时）");
            }

            httpd_resp_set_type(req, "image/jpeg");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"screenshot.jpg\"");
            httpd_resp_set_hdr(req, "Connection", "close");
            esp_err_t err = httpd_resp_send(req, ctx->jpeg.data(), ctx->jpeg.size());
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Failed to send screenshot: %d", (int)err);
            }
            return err;
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &screenshot));

    // GET /screen/brightness -> current display brightness (0..255).
    const httpd_uri_t screen_brightness_get = {
        .uri = "/screen/brightness", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            int value = screen_brightness_getter_ ? screen_brightness_getter_() : 150;
            char buf[64];
            snprintf(buf, sizeof(buf), "{\"value\":%d,\"min\":%d,\"max\":%d}",
                     value, 0, 255);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, buf);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &screen_brightness_get));

    // POST /screen/brightness  Body: {"value": 0..255} -> apply live + persist.
    const httpd_uri_t screen_brightness_set = {
        .uri = "/screen/brightness", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            if (req->content_len == 0 || req->content_len > 128) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
                return ESP_FAIL;
            }
            char buf[160] = {};
            int ret = httpd_req_recv(req, buf, req->content_len);
            if (ret <= 0) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive request");
                return ESP_FAIL;
            }
            buf[ret] = '\0';
            cJSON* json = cJSON_Parse(buf);
            cJSON* item = json ? cJSON_GetObjectItemCaseSensitive(json, "value") : nullptr;
            if (!json || !cJSON_IsNumber(item)) {
                if (json) cJSON_Delete(json);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid value");
                return ESP_FAIL;
            }
            int value = item->valueint;
            bool persist = true;
            cJSON* persist_item = cJSON_GetObjectItemCaseSensitive(json, "persist");
            if (cJSON_IsBool(persist_item)) {
                persist = cJSON_IsTrue(persist_item);
            } else if (cJSON_IsNumber(persist_item)) {
                persist = persist_item->valueint != 0;
            }
            cJSON_Delete(json);
            // 亮度限幅已按要求屏蔽（代码保留）：实时调节值直接下发
            // if (value < 0) value = 0;
            // if (value > 255) value = 255;
            if (screen_brightness_setter_) {
                persist_requested_ = persist;
                screen_brightness_setter_(value);
                persist_requested_ = true;
            }
            char out[64];
            snprintf(out, sizeof(out), "{\"success\":true,\"value\":%d}", value);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, out);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &screen_brightness_set));

    // GET /led/brightness -> onboard LED brightness (0..255, default 255)
    const httpd_uri_t led_brightness_get = {
        .uri = "/led/brightness", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            int value = led_brightness_getter_ ? led_brightness_getter_() : 255;
            char buf[64];
            snprintf(buf, sizeof(buf), "{\"value\":%d,\"min\":%d,\"max\":%d}",
                     value, 0, 255);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, buf);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &led_brightness_get));

    // POST /led/brightness  Body: {"value": 0..255} -> apply live + persist.
    const httpd_uri_t led_brightness_set = {
        .uri = "/led/brightness", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            if (req->content_len == 0 || req->content_len > 128) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
                return ESP_FAIL;
            }
            char buf[160] = {};
            int ret = httpd_req_recv(req, buf, req->content_len);
            if (ret <= 0) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive request");
                return ESP_FAIL;
            }
            buf[ret] = '\0';
            cJSON* json = cJSON_Parse(buf);
            cJSON* item = json ? cJSON_GetObjectItemCaseSensitive(json, "value") : nullptr;
            if (!json || !cJSON_IsNumber(item)) {
                if (json) cJSON_Delete(json);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid value");
                return ESP_FAIL;
            }
            int value = item->valueint;
            bool persist = true;
            cJSON* persist_item = cJSON_GetObjectItemCaseSensitive(json, "persist");
            if (cJSON_IsBool(persist_item)) {
                persist = cJSON_IsTrue(persist_item);
            } else if (cJSON_IsNumber(persist_item)) {
                persist = persist_item->valueint != 0;
            }
            cJSON_Delete(json);
            if (value < 0) value = 0;
            if (value > 255) value = 255;
            if (led_brightness_setter_) {
                persist_requested_ = persist;
                led_brightness_setter_(value);
                persist_requested_ = true;
            }
            char out[64];
            snprintf(out, sizeof(out), "{\"success\":true,\"value\":%d}", value);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, out);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &led_brightness_set));

    // GET /volume -> speaker volume 0..100 (dB-based linear scale)
    const httpd_uri_t volume_get = {
        .uri = "/volume", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            int value = volume_getter_ ? volume_getter_() : 70;
            if (value < 0) value = 0;
            if (value > 100) value = 100;
            char buf[64];
            snprintf(buf, sizeof(buf), "{\"value\":%d,\"min\":0,\"max\":100}", value);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, buf);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &volume_get));

    // POST /volume  Body: {"value": 0..100} -> apply to codec + persist
    const httpd_uri_t volume_set = {
        .uri = "/volume", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            if (req->content_len == 0 || req->content_len > 128) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
                return ESP_FAIL;
            }
            char buf[160] = {};
            int ret = httpd_req_recv(req, buf, req->content_len);
            if (ret <= 0) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive request");
                return ESP_FAIL;
            }
            buf[ret] = '\0';
            cJSON* json = cJSON_Parse(buf);
            cJSON* item = json ? cJSON_GetObjectItemCaseSensitive(json, "value") : nullptr;
            if (!json || !cJSON_IsNumber(item)) {
                if (json) cJSON_Delete(json);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid value");
                return ESP_FAIL;
            }
            int value = item->valueint;
            bool persist = true;
            cJSON* persist_item = cJSON_GetObjectItemCaseSensitive(json, "persist");
            if (cJSON_IsBool(persist_item)) {
                persist = cJSON_IsTrue(persist_item);
            } else if (cJSON_IsNumber(persist_item)) {
                persist = persist_item->valueint != 0;
            }
            cJSON_Delete(json);
            if (value < 0) value = 0;
            if (value > 100) value = 100;
            if (volume_setter_) {
                persist_requested_ = persist;
                volume_setter_(value);
                persist_requested_ = true;
            }
            char out[64];
            snprintf(out, sizeof(out), "{\"success\":true,\"value\":%d}", value);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, out);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &volume_set));

    // GET /mic/gain -> microphone input gain x10 (10..20 => 1.0x..2.0x, default 10)
    const httpd_uri_t mic_gain_get = {
        .uri = "/mic/gain", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            int value = mic_gain_getter_ ? mic_gain_getter_() : 20;
            char buf[64];
            snprintf(buf, sizeof(buf), "{\"value\":%d,\"min\":%d,\"max\":%d}", value, 10, 20);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, buf);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &mic_gain_get));

    // POST /mic/gain  Body: {"value": 10..20} (x10) -> apply live + persist.
    const httpd_uri_t mic_gain_set = {
        .uri = "/mic/gain", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            if (req->content_len == 0 || req->content_len > 128) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
                return ESP_FAIL;
            }
            char buf[160] = {};
            int ret = httpd_req_recv(req, buf, req->content_len);
            if (ret <= 0) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive request");
                return ESP_FAIL;
            }
            buf[ret] = '\0';
            cJSON* json = cJSON_Parse(buf);
            cJSON* item = json ? cJSON_GetObjectItemCaseSensitive(json, "value") : nullptr;
            if (!json || !cJSON_IsNumber(item)) {
                if (json) cJSON_Delete(json);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid value");
                return ESP_FAIL;
            }
            int value = item->valueint;
            bool persist = true;
            cJSON* persist_item = cJSON_GetObjectItemCaseSensitive(json, "persist");
            if (cJSON_IsBool(persist_item)) {
                persist = cJSON_IsTrue(persist_item);
            } else if (cJSON_IsNumber(persist_item)) {
                persist = persist_item->valueint != 0;
            }
            cJSON_Delete(json);
            if (value < 10) value = 10;
            if (value > 20) value = 20;
            if (mic_gain_setter_) {
                persist_requested_ = persist;
                mic_gain_setter_(value);
                persist_requested_ = true;
            }
            char out[64];
            snprintf(out, sizeof(out), "{\"success\":true,\"value\":%d}", value);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, out);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &mic_gain_set));

    // GET /screen/flip -> display 180-degree flip state (0/1)
    const httpd_uri_t screen_flip_get = {
        .uri = "/screen/flip", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            int value = screen_flip_getter_ ? (screen_flip_getter_() ? 1 : 0) : 0;
            char buf[64];
            snprintf(buf, sizeof(buf), "{\"value\":%d,\"min\":0,\"max\":1}", value);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, buf);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &screen_flip_get));

    // POST /screen/flip  Body: {"value": 0|1} (1 = 180-degree flip) -> apply live + persist.
    const httpd_uri_t screen_flip_set = {
        .uri = "/screen/flip", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            if (req->content_len == 0 || req->content_len > 128) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
                return ESP_FAIL;
            }
            char buf[160] = {};
            int ret = httpd_req_recv(req, buf, req->content_len);
            if (ret <= 0) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive request");
                return ESP_FAIL;
            }
            buf[ret] = '\0';
            cJSON* json = cJSON_Parse(buf);
            cJSON* item = json ? cJSON_GetObjectItemCaseSensitive(json, "value") : nullptr;
            if (!json || !cJSON_IsNumber(item)) {
                if (json) cJSON_Delete(json);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid value");
                return ESP_FAIL;
            }
            int value = item->valueint ? 1 : 0;
            cJSON_Delete(json);
            if (screen_flip_setter_) {
                screen_flip_setter_(value);
            }
            char out[64];
            snprintf(out, sizeof(out), "{\"success\":true,\"value\":%d}", value);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, out);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &screen_flip_set));

    // GET /screen/wake_on_sleep -> 0/1：熄屏/休眠后是否仍保持语音唤醒
    const httpd_uri_t wake_on_sleep_get = {
        .uri = "/screen/wake_on_sleep", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            int value = wake_on_sleep_getter_ ? (wake_on_sleep_getter_() ? 1 : 0) : 1;
            char buf[64];
            snprintf(buf, sizeof(buf), "{\"value\":%d,\"min\":0,\"max\":1}", value);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, buf);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &wake_on_sleep_get));

    // POST /screen/wake_on_sleep  Body: {"value": 0|1} -> apply live + persist.
    const httpd_uri_t wake_on_sleep_set = {
        .uri = "/screen/wake_on_sleep", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            if (req->content_len == 0 || req->content_len > 128) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
                return ESP_FAIL;
            }
            char buf[160] = {};
            int ret = httpd_req_recv(req, buf, req->content_len);
            if (ret <= 0) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive request");
                return ESP_FAIL;
            }
            buf[ret] = '\0';
            cJSON* json = cJSON_Parse(buf);
            cJSON* item = json ? cJSON_GetObjectItemCaseSensitive(json, "value") : nullptr;
            if (!json || !cJSON_IsNumber(item)) {
                if (json) cJSON_Delete(json);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid value");
                return ESP_FAIL;
            }
            int value = item->valueint ? 1 : 0;
            cJSON_Delete(json);
            if (wake_on_sleep_setter_) {
                wake_on_sleep_setter_(value);
            }
            char out[64];
            snprintf(out, sizeof(out), "{\"success\":true,\"value\":%d}", value);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, out);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &wake_on_sleep_set));

    // GET /audio/resample_hermite -> 0/1：三次插值重采样开关（默认关，重启生效）
    const httpd_uri_t resample_hermite_get = {
        .uri = "/audio/resample_hermite", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            int value = audio_resample_getter_ ? (audio_resample_getter_() ? 1 : 0) : 0;
            char buf[64];
            snprintf(buf, sizeof(buf), "{\"value\":%d,\"min\":0,\"max\":1}", value);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, buf);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &resample_hermite_get));

    // POST /audio/resample_hermite  Body: {"value": 0|1} -> persist（重启生效）
    const httpd_uri_t resample_hermite_set = {
        .uri = "/audio/resample_hermite", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            if (req->content_len == 0 || req->content_len > 128) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
                return ESP_FAIL;
            }
            char buf[160] = {};
            int ret = httpd_req_recv(req, buf, req->content_len);
            if (ret <= 0) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive request");
                return ESP_FAIL;
            }
            buf[ret] = '\0';
            cJSON* json = cJSON_Parse(buf);
            cJSON* item = json ? cJSON_GetObjectItemCaseSensitive(json, "value") : nullptr;
            if (!json || !cJSON_IsNumber(item)) {
                if (json) cJSON_Delete(json);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid value");
                return ESP_FAIL;
            }
            int value = item->valueint ? 1 : 0;
            cJSON_Delete(json);
            if (audio_resample_setter_) {
                audio_resample_setter_(value);
            }
            char out[64];
            snprintf(out, sizeof(out), "{\"success\":true,\"value\":%d,\"note\":\"reboot to apply\"}", value);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, out);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &resample_hermite_set));

    // GET /debug/heaptrace -> 0/1：堆统计调试钩子开关（RTC 临时区，不写 NVS/配置文件，重启生效）
    const httpd_uri_t heap_trace_get = {
        .uri = "/debug/heaptrace", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            int value = heap_trace_getter_ ? (heap_trace_getter_() ? 1 : 0) : 0;
            char buf[64];
            snprintf(buf, sizeof(buf), "{\"value\":%d,\"min\":0,\"max\":1}", value);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, buf);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &heap_trace_get));

    // POST /debug/heaptrace  Body: {"value": 0|1} -> 写 RTC（立即生效 + 重启后保持）
    const httpd_uri_t heap_trace_set = {
        .uri = "/debug/heaptrace", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            if (req->content_len == 0 || req->content_len > 128) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
                return ESP_FAIL;
            }
            char buf[160] = {};
            int ret = httpd_req_recv(req, buf, req->content_len);
            if (ret <= 0) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive request");
                return ESP_FAIL;
            }
            buf[ret] = '\0';
            cJSON* json = cJSON_Parse(buf);
            cJSON* item = json ? cJSON_GetObjectItemCaseSensitive(json, "value") : nullptr;
            if (!json || !cJSON_IsNumber(item)) {
                if (json) cJSON_Delete(json);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid value");
                return ESP_FAIL;
            }
            int value = item->valueint ? 1 : 0;
            cJSON_Delete(json);
            if (heap_trace_setter_) {
                heap_trace_setter_(value);
            }
            char out[96];
            snprintf(out, sizeof(out), "{\"success\":true,\"value\":%d,\"note\":\"session only, cleared on boot\"}", value);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, out);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &heap_trace_set));

    // GET /heap -> 堆占用逐模块统计报告（纯文本，调试用；未启用时给启用指引）
    // 不再在每次请求时动态申请 4KB：低堆时段这会直接把 httpd 压出 500 错误。
    // 用 BSS 静态缓冲 + 互斥锁串行化（单 httpd 任务，锁仅防未来并发），零堆分配。
    const httpd_uri_t heap_report = {
        .uri = "/heap", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            static char s_report[1024];  // 【xg81】3KB→1KB，待机释放 2KB 连续 DRAM
            static std::mutex s_report_mux;
            constexpr size_t kReportCap = sizeof(s_report);
            std::lock_guard<std::mutex> lock(s_report_mux);
            size_t len = heap_trace_report_ ? heap_trace_report_(s_report, kReportCap) : 0;
            if (len == 0) {
                snprintf(s_report, kReportCap, "堆统计调试钩子未注册。\n");
                len = strlen(s_report);
            }
            httpd_resp_set_type(req, "text/plain; charset=utf-8");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_send(req, s_report, len);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &heap_report));

    // GET /screen/off_minutes -> 息屏时间（分钟，1..30）
    const httpd_uri_t screen_off_min_get = {
        .uri = "/screen/off_minutes", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            int value = screen_off_min_getter_ ? screen_off_min_getter_() : 5;
            if (value < 1) value = 1;
            if (value > 30) value = 30;
            char buf[64];
            snprintf(buf, sizeof(buf), "{\"value\":%d,\"min\":1,\"max\":30}", value);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, buf);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &screen_off_min_get));

    // POST /screen/off_minutes  Body: {"value": 1..30, "persist": 0|1} -> 立即生效（默认持久化）
    const httpd_uri_t screen_off_min_set = {
        .uri = "/screen/off_minutes", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            if (req->content_len == 0 || req->content_len > 128) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
                return ESP_FAIL;
            }
            char buf[160] = {};
            int ret = httpd_req_recv(req, buf, req->content_len);
            if (ret <= 0) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive request");
                return ESP_FAIL;
            }
            buf[ret] = '\0';
            cJSON* json = cJSON_Parse(buf);
            cJSON* item = json ? cJSON_GetObjectItemCaseSensitive(json, "value") : nullptr;
            if (!json || !cJSON_IsNumber(item)) {
                if (json) cJSON_Delete(json);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid value");
                return ESP_FAIL;
            }
            int value = item->valueint;
            bool persist = true;
            cJSON* persist_item = cJSON_GetObjectItemCaseSensitive(json, "persist");
            if (cJSON_IsBool(persist_item)) {
                persist = cJSON_IsTrue(persist_item);
            } else if (cJSON_IsNumber(persist_item)) {
                persist = persist_item->valueint != 0;
            }
            cJSON_Delete(json);
            if (value < 1) value = 1;
            if (value > 30) value = 30;
            if (screen_off_min_setter_) {
                persist_requested_ = persist;
                screen_off_min_setter_(value);
                persist_requested_ = true;
            }
            char out[64];
            snprintf(out, sizeof(out), "{\"success\":true,\"value\":%d}", value);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, out);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &screen_off_min_set));

    // GET /mode -> 当前运行模式：0=小智（默认），1=网络播放
    const httpd_uri_t mode_get = {
        .uri = "/mode", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            int radio = mode_getter_ ? (mode_getter_() ? 1 : 0) : 0;
            char buf[64];
            snprintf(buf, sizeof(buf), "{\"radio\":%d}", radio);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, buf);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &mode_get));

    // POST /mode  Body: {"radio": 0|1} -> 运行时切换模式（不写 NVS，重启回小智）
    const httpd_uri_t mode_set = {
        .uri = "/mode", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            if (req->content_len == 0 || req->content_len > 128) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
                return ESP_FAIL;
            }
            char buf[160] = {};
            int ret = httpd_req_recv(req, buf, req->content_len);
            if (ret <= 0) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive request");
                return ESP_FAIL;
            }
            buf[ret] = '\0';
            cJSON* json = cJSON_Parse(buf);
            cJSON* item = json ? cJSON_GetObjectItemCaseSensitive(json, "radio") : nullptr;
            if (!json || !cJSON_IsNumber(item)) {
                if (json) cJSON_Delete(json);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid radio value");
                return ESP_FAIL;
            }
            int radio = item->valueint ? 1 : 0;
            cJSON_Delete(json);
            if (mode_setter_) {
                mode_setter_(radio);
            }
            char out[64];
            snprintf(out, sizeof(out), "{\"success\":true,\"radio\":%d}", radio);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, out);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &mode_set));

    // GET /config/secrets -> raw search API keys for the config-file export.
    const httpd_uri_t config_secrets = {
        .uri = "/config/secrets", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            cJSON* root = cJSON_CreateObject();
            nvs_handle_t nvs;
            if (nvs_open("wifi", NVS_READONLY, &nvs) == ESP_OK) {
                char key[256];
                size_t len = sizeof(key);
                if (nvs_get_str(nvs, "tavily_api_key", key, &len) == ESP_OK) {
                    cJSON_AddStringToObject(root, "tavily_api_key", key);
                }
                len = sizeof(key);
                if (nvs_get_str(nvs, "firecrawl_key", key, &len) == ESP_OK) {
                    cJSON_AddStringToObject(root, "firecrawl_key", key);
                }
                nvs_close(nvs);
            }
            char* out = cJSON_PrintUnformatted(root);
            cJSON_Delete(root);
            if (!out) {
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot encode secrets");
                return ESP_FAIL;
            }
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_sendstr(req, out);
            cJSON_free(out);
            return ESP_OK;
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &config_secrets));

    // ---------- 电台接口（/radio/*） ----------
    // GET /radio/list -> 电台列表 JSON（内置中国之声 + NVS 用户自定义）
    const httpd_uri_t radio_list = {
        .uri = "/radio/list", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            auto list = LoadRadioList();
            cJSON* arr = cJSON_CreateArray();
            for (const auto& s : list) {
                cJSON* item = cJSON_CreateObject();
                if (!item) continue;
                cJSON_AddStringToObject(item, "name", s.name.c_str());
                cJSON_AddStringToObject(item, "url", s.url.c_str());
                cJSON_AddItemToArray(arr, item);
            }
            char* out = cJSON_PrintUnformatted(arr);
            cJSON_Delete(arr);
            if (!out) {
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot encode list");
                return ESP_FAIL;
            }
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_sendstr(req, out);
            cJSON_free(out);
            return ESP_OK;
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &radio_list));

    // POST /radio/save -> 保存电台（编辑单个 {index,name,url} 或批量替换 {stations:[...]}）
    const httpd_uri_t radio_save = {
        .uri = "/radio/save", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            // 【xg22/xg23】电台列表改存 LittleFS 后无 NVS 单键 992B 上限；
            // 【C3 适配】C3 无 PSRAM、内部空闲堆仅 ~10-20KB，body 上限收紧到 16KB
            // 避免 std::string(req->content_len) 一次性分配 64KB 触发 OOM
            // （前端按 stations/podcasts/favs/podcast_favs 分 part 保存，单 part 足够）。
            constexpr size_t kMaxBody = 16384;
            if (req->content_len == 0 || req->content_len > kMaxBody) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
                return ESP_FAIL;
            }
            std::string body(req->content_len, '\0');
            size_t received = 0;
            while (received < body.size()) {
                int count = httpd_req_recv(req, body.data() + received, body.size() - received);
                if (count == HTTPD_SOCK_ERR_TIMEOUT) {
                    httpd_resp_send_408(req);
                    return ESP_FAIL;
                }
                if (count <= 0) {
                    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete request");
                    return ESP_FAIL;
                }
                received += count;
            }
            cJSON* json = cJSON_Parse(body.c_str());
            if (!json) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
                return ESP_FAIL;
            }
            auto list = LoadRadioList();
            cJSON* stations = cJSON_GetObjectItemCaseSensitive(json, "stations");
            if (stations && cJSON_IsArray(stations)) {
                list.clear();
                cJSON* item = nullptr;
                cJSON_ArrayForEach(item, stations) {
                    cJSON* name = cJSON_GetObjectItemCaseSensitive(item, "name");
                    cJSON* url  = cJSON_GetObjectItemCaseSensitive(item, "url");
                    if (name && url && cJSON_IsString(name) && cJSON_IsString(url)) {
                        list.push_back({name->valuestring, url->valuestring});
                    }
                }
            } else {
                cJSON* index = cJSON_GetObjectItemCaseSensitive(json, "index");
                cJSON* name  = cJSON_GetObjectItemCaseSensitive(json, "name");
                cJSON* url   = cJSON_GetObjectItemCaseSensitive(json, "url");
                if (index && cJSON_IsNumber(index) && name && url &&
                    cJSON_IsString(name) && cJSON_IsString(url)) {
                    int idx = index->valueint;
                    if (idx >= 0 && idx < (int)list.size()) {
                        list[idx] = {name->valuestring, url->valuestring};
                    }
                }
            }
            cJSON_Delete(json);
            SaveRadioList(list);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, "{\"success\":true}");
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &radio_save));

    // GET /library/get -> 返回电台/播客/电台收藏/播客收藏 4 类列表（xg23）
    const httpd_uri_t library_get = {
        .uri = "/library/get", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            auto lib = LoadLibrary();
            cJSON* root = cJSON_CreateObject();
            cJSON_AddItemToObject(root, "stations", BuildStationArray(lib.stations));
            cJSON_AddItemToObject(root, "podcasts", BuildStationArray(lib.podcasts));
            cJSON_AddItemToObject(root, "favs", BuildStationArray(lib.favs));
            cJSON_AddItemToObject(root, "podcast_favs", BuildStationArray(lib.podcast_favs));
            char* out = cJSON_PrintUnformatted(root);
            cJSON_Delete(root);
            if (!out) {
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot encode library");
                return ESP_FAIL;
            }
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, out);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &library_get));

    // POST /library/save -> 批量保存 4 类列表 {stations?,podcasts?,favs?,podcast_favs?}（xg23）
    // 导入配置一次性提交 4 类；日常增删改只提交其中一类，未出现的字段保持原值。
    // 【C3 适配】无 PSRAM，收紧到 16KB 防一次性大分配 OOM（与 /radio/save 一致）。
    const httpd_uri_t library_save = {
        .uri = "/library/save", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            constexpr size_t kMaxBody = 16384;
            if (req->content_len == 0 || req->content_len > kMaxBody) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
                return ESP_FAIL;
            }
            std::string body(req->content_len, '\0');
            size_t received = 0;
            while (received < body.size()) {
                int count = httpd_req_recv(req, body.data() + received, body.size() - received);
                if (count == HTTPD_SOCK_ERR_TIMEOUT) {
                    httpd_resp_send_408(req);
                    return ESP_FAIL;
                }
                if (count <= 0) {
                    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete request");
                    return ESP_FAIL;
                }
                received += count;
            }
            cJSON* json = cJSON_Parse(body.c_str());
            if (!json || !cJSON_IsObject(json)) {
                if (json) cJSON_Delete(json);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
                return ESP_FAIL;
            }
            RadioLibrary lib = LoadLibrary();
            auto apply = [&](const char* key, std::vector<RadioStation>& dst) {
                cJSON* arr = cJSON_GetObjectItemCaseSensitive(json, key);
                if (arr && cJSON_IsArray(arr)) {
                    dst.clear();
                    ParseStationArray(arr, dst);
                }
            };
            apply("stations", lib.stations);
            apply("podcasts", lib.podcasts);
            apply("favs", lib.favs);
            apply("podcast_favs", lib.podcast_favs);
            cJSON_Delete(json);
            SaveLibrary(lib);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, "{\"success\":true}");
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &library_save));

    // POST /radio/delete -> 删除电台 {index}
    const httpd_uri_t radio_delete = {
        .uri = "/radio/delete", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            if (req->content_len == 0 || req->content_len > 64) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
                return ESP_FAIL;
            }
            char buf[80] = {};
            int ret = httpd_req_recv(req, buf, req->content_len);
            if (ret <= 0) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive request");
                return ESP_FAIL;
            }
            buf[ret] = '\0';
            cJSON* json = cJSON_Parse(buf);
            cJSON* index = json ? cJSON_GetObjectItemCaseSensitive(json, "index") : nullptr;
            if (!json || !cJSON_IsNumber(index)) {
                if (json) cJSON_Delete(json);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid index");
                return ESP_FAIL;
            }
            int idx = index->valueint;
            cJSON_Delete(json);
            auto list = LoadRadioList();
            if (idx >= 0 && idx < (int)list.size()) {
                list.erase(list.begin() + idx);
                SaveRadioList(list);
            }
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, "{\"success\":true}");
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &radio_delete));

    // POST /radio/play -> 推送并播放 {name,url}
    const httpd_uri_t radio_play = {
        .uri = "/radio/play", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            constexpr size_t kMaxBody = 2048;
            if (req->content_len == 0 || req->content_len > kMaxBody) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
                return ESP_FAIL;
            }
            std::string body(req->content_len, '\0');
            size_t received = 0;
            while (received < body.size()) {
                int count = httpd_req_recv(req, body.data() + received, body.size() - received);
                if (count == HTTPD_SOCK_ERR_TIMEOUT) {
                    httpd_resp_send_408(req);
                    return ESP_FAIL;
                }
                if (count <= 0) {
                    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete request");
                    return ESP_FAIL;
                }
                received += count;
            }
            cJSON* json = cJSON_Parse(body.c_str());
            cJSON* name = json ? cJSON_GetObjectItemCaseSensitive(json, "name") : nullptr;
            cJSON* url  = json ? cJSON_GetObjectItemCaseSensitive(json, "url") : nullptr;
            if (!json || !name || !url || !cJSON_IsString(name) || !cJSON_IsString(url)) {
                if (json) cJSON_Delete(json);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid name or url");
                return ESP_FAIL;
            }
            if (!radio_play_callback_) {
                cJSON_Delete(json);
                httpd_resp_set_status(req, "503 Service Unavailable");
                httpd_resp_set_type(req, "text/plain; charset=utf-8");
                httpd_resp_sendstr(req, "Radio player unavailable");
                return ESP_FAIL;
            }
            std::string station_name = name->valuestring;
            std::string station_url = url->valuestring;
            radio_play_callback_(station_name, station_url);
            portENTER_CRITICAL(&s_radio_lock);
            s_radio_playing_name = station_name;
            s_radio_playing_url = station_url;
            s_radio_state = "playing";
            portEXIT_CRITICAL(&s_radio_lock);
            cJSON_Delete(json);
            ESP_LOGI(TAG, "Radio play: %s (%s)", station_name.c_str(), station_url.c_str());
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, "{\"success\":true}");
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &radio_play));

    // POST /radio/control -> play/pause/stop/next/prev {action}
    const httpd_uri_t radio_control = {
        .uri = "/radio/control", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            if (req->content_len == 0 || req->content_len > 64) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
                return ESP_FAIL;
            }
            char buf[80] = {};
            int ret = httpd_req_recv(req, buf, req->content_len);
            if (ret <= 0) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive request");
                return ESP_FAIL;
            }
            buf[ret] = '\0';
            cJSON* json = cJSON_Parse(buf);
            cJSON* action = json ? cJSON_GetObjectItemCaseSensitive(json, "action") : nullptr;
            if (!json || !action || !cJSON_IsString(action)) {
                if (json) cJSON_Delete(json);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid action");
                return ESP_FAIL;
            }
            const char* act = action->valuestring;
            if (radio_control_callback_) {
                radio_control_callback_(act);
            }
            portENTER_CRITICAL(&s_radio_lock);
            if (strcmp(act, "play") == 0) {
                s_radio_state = "playing";
            } else if (strcmp(act, "pause") == 0) {
                s_radio_state = "paused";
            } else if (strcmp(act, "stop") == 0) {
                s_radio_state = "stopped";
                s_radio_playing_name.clear();
                s_radio_playing_url.clear();
            } else if (strcmp(act, "next") == 0 || strcmp(act, "prev") == 0) {
                s_radio_state = "playing";
            }
            portEXIT_CRITICAL(&s_radio_lock);
            cJSON_Delete(json);
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            return httpd_resp_sendstr(req, "{\"success\":true}");
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &radio_control));

    // GET /radio/state -> 当前播放状态
    const httpd_uri_t radio_state = {
        .uri = "/radio/state", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            portENTER_CRITICAL(&s_radio_lock);
            std::string name = s_radio_playing_name;
            std::string url = s_radio_playing_url;
            std::string state = s_radio_state;
            portEXIT_CRITICAL(&s_radio_lock);
            cJSON* root = cJSON_CreateObject();
            if (!name.empty()) {
                cJSON_AddStringToObject(root, "playing_name", name.c_str());
            }
            if (!url.empty()) {
                cJSON_AddStringToObject(root, "url", url.c_str());
            }
            cJSON_AddStringToObject(root, "state", state.c_str());
            // 【xg70】只读补充码率/编码/信号，供 Web「正在播放」面板显示（不改动播放链路）
            if (state == "playing" || state == "paused") {
                uint32_t kbps = 0, sr = 0;
                int codec_kind = 0;
                RadioPlayer_GetStreamInfo(&kbps, &codec_kind, &sr);
                if (kbps > 0) {
                    cJSON_AddNumberToObject(root, "bitrate", kbps);
                }
                if (codec_kind == 1) {
                    cJSON_AddStringToObject(root, "codec", "MP3");
                } else if (codec_kind == 2) {
                    cJSON_AddStringToObject(root, "codec", "AAC");
                } else if (codec_kind == 3) {
                    cJSON_AddStringToObject(root, "codec", "FLAC");
                }
                wifi_ap_record_t ap_info = {};
                if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
                    cJSON_AddNumberToObject(root, "signal", ap_info.rssi);
                }
            }
            char* out = cJSON_PrintUnformatted(root);
            cJSON_Delete(root);
            if (!out) {
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot encode state");
                return ESP_FAIL;
            }
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_sendstr(req, out);
            cJSON_free(out);
            return ESP_OK;
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &radio_state));

    // ---------------- 经典蓝牙音频（配网页「蓝牙」页签） ----------------
    const httpd_uri_t bt_status = {
        .uri = "/bt/status", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            constexpr int kCap = 768;
            char* out = static_cast<char*>(malloc(kCap));
            if (!out) {
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
            }
            int n = -1;
            if (bt_audio_status_json) {
                n = bt_audio_status_json(out, kCap);
            }
            esp_err_t err = (n > 0) ? BtSendJson(req, out) : BtSendJson(req, "{\"available\":false}");
            free(out);
            return err;
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &bt_status));

    const httpd_uri_t bt_devices = {
        .uri = "/bt/devices", .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            constexpr int kCap = 4096;
            char* out = static_cast<char*>(malloc(kCap));
            if (!out) {
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
            }
            int n = -1;
            if (bt_audio_devices_json) {
                n = bt_audio_devices_json(out, kCap);
            }
            esp_err_t err = (n > 0) ? BtSendJson(req, out)
                                    : BtSendJson(req, "{\"scanning\":0,\"devices\":[],\"bonded\":[]}");
            free(out);
            return err;
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &bt_devices));

    // POST /bt/mode  Body: {"mode": 0|1|2}（0 关闭 / 1 蓝牙发射 A2DP Source / 2 蓝牙音箱 A2DP Sink）
    const httpd_uri_t bt_mode = {
        .uri = "/bt/mode", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            char buf[128] = {};
            if (!BtReadJsonBody(req, buf, sizeof(buf))) return ESP_FAIL;
            cJSON* json = cJSON_Parse(buf);
            if (!json) {
                return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
            }
            cJSON* item = cJSON_GetObjectItemCaseSensitive(json, "mode");
            if (!cJSON_IsNumber(item)) {
                item = cJSON_GetObjectItemCaseSensitive(json, "value");
            }
            int mode = cJSON_IsNumber(item) ? item->valueint : -1;
            cJSON_Delete(json);
            int rc = (bt_audio_set_mode && mode >= 0 && mode <= 2) ? bt_audio_set_mode(mode) : -1;
            if (rc == 0) {
                char out[64];
                snprintf(out, sizeof(out), "{\"success\":true,\"mode\":%d}", mode);
                return BtSendJson(req, out);
            }
            return BtSendJson(req, "{\"success\":false,\"error\":\"bt set mode failed\"}");
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &bt_mode));

    // POST /bt/scan -> 开始搜索附近蓝牙设备（仅 A2DP 发射模式有效）
    const httpd_uri_t bt_scan = {
        .uri = "/bt/scan", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            int rc = bt_audio_start_scan ? bt_audio_start_scan() : -1;
            return BtSendResult(req, rc);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &bt_scan));

    // POST /bt/scan_stop -> 停止搜索
    const httpd_uri_t bt_scan_stop = {
        .uri = "/bt/scan_stop", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            int rc = bt_audio_stop_scan ? bt_audio_stop_scan() : -1;
            return BtSendResult(req, rc);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &bt_scan_stop));

    // POST /bt/connect  Body: {"mac":"xx:xx:xx:xx:xx:xx"}
    const httpd_uri_t bt_connect = {
        .uri = "/bt/connect", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            char buf[128] = {};
            if (!BtReadJsonBody(req, buf, sizeof(buf))) return ESP_FAIL;
            cJSON* json = cJSON_Parse(buf);
            cJSON* item = json ? cJSON_GetObjectItemCaseSensitive(json, "mac") : nullptr;
            char mac[24] = {};
            bool ok = cJSON_IsString(item) && item->valuestring && strlen(item->valuestring) >= 11;
            if (ok) {
                strncpy(mac, item->valuestring, sizeof(mac) - 1);
            }
            if (json) cJSON_Delete(json);
            if (!ok) {
                return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid mac");
            }
            int rc = bt_audio_connect_mac ? bt_audio_connect_mac(mac) : -1;
            return BtSendResult(req, rc);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &bt_connect));

    // POST /bt/disconnect -> 断开当前蓝牙音频连接
    const httpd_uri_t bt_disconnect = {
        .uri = "/bt/disconnect", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            int rc = bt_audio_disconnect ? bt_audio_disconnect() : -1;
            return BtSendResult(req, rc);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &bt_disconnect));

    // POST /bt/remove  Body: {"mac":"xx:xx:xx:xx:xx:xx"} -> 取消配对
    const httpd_uri_t bt_remove = {
        .uri = "/bt/remove", .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            char buf[128] = {};
            if (!BtReadJsonBody(req, buf, sizeof(buf))) return ESP_FAIL;
            cJSON* json = cJSON_Parse(buf);
            cJSON* item = json ? cJSON_GetObjectItemCaseSensitive(json, "mac") : nullptr;
            char mac[24] = {};
            bool ok = cJSON_IsString(item) && item->valuestring && strlen(item->valuestring) >= 11;
            if (ok) {
                strncpy(mac, item->valuestring, sizeof(mac) - 1);
            }
            if (json) cJSON_Delete(json);
            if (!ok) {
                return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid mac");
            }
            int rc = bt_audio_remove_bond_mac ? bt_audio_remove_bond_mac(mac) : -1;
            return BtSendResult(req, rc);
        },
        .user_ctx = nullptr,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &bt_remove));

    // 兜底通配必须最后注册（IDF 按注册顺序匹配，先精确命中再落到这里）：
    // 【xg45】任意未匹配的 GET（各系统/浏览器五花八门的 captive portal 探测域名与路径）
    // 统一回 204 No Content（不弹浏览器），配置页仅手动访问 192.168.4.1 时由首页 / 提供。
    const httpd_uri_t captive_fallback = {
        .uri = "/*",
        .method = HTTP_GET,
        .handler = captive_portal_handler,
        .user_ctx = this,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &captive_fallback));

    ESP_LOGI(TAG, "Web server started (max_open_sockets=%u, backlog=%u)",
             (unsigned)config.max_open_sockets, (unsigned)config.backlog_conn);
}

bool WifiConfigurationAp::ConnectToWifi(const std::string &ssid, const std::string &password)
{
    if (ssid.empty()) {
        ESP_LOGE(TAG, "SSID cannot be empty");
        return false;
    }
    
    if (ssid.length() > 32) {  // WiFi SSID 最大长度
        ESP_LOGE(TAG, "SSID too long");
        return false;
    }

    if (password.length() > 64) {
        ESP_LOGE(TAG, "Password too long");
        return false;
    }
    
    is_connecting_ = true;
    last_connected_channel_ = 0;

    // Upper-level retry loop with delay between attempts.
    //
    // Background: in APSTA mode the captive-portal session is on the AP
    // beacon channel (typically 1), and the target home AP is on some
    // other channel (e.g. 10). When ConnectToWifi triggers, esp-wifi
    // performs a Channel Switch Announcement to move both AP and STA to
    // the home AP's channel, then immediately issues an association
    // request. The home AP frequently responds with "Association
    // Response status=30 (Refused Temporarily)" + a Comeback Time in
    // TUs (= ~1.1s for Buffalo routers, observed) because its own
    // state hasn't settled yet for the new station.
    //
    // The ESP-IDF wifi driver's failure_retry_cnt issues re-association
    // attempts back-to-back (within a few ms) and does not honor the
    // 802.11 Comeback Time, so every driver-internal retry is refused
    // the same way and the first ConnectToWifi() call returns failure.
    // By the time the user clicks "submit" a second time (~8s later)
    // the AP has fully settled and association succeeds on the first
    // try — which is why users observe "it always fails the first
    // time, then works".
    //
    // Fix: when an attempt fails, wait long enough for the comeback
    // timer + AP state settle (~3s is safe), then retry once. This
    // produces a single user-visible success path instead of forcing
    // the user to resubmit. The driver-internal retries (set below
    // via failure_retry_cnt) are kept as a secondary safety net.
    constexpr int kMaxAttempts = 2;
    constexpr int kRetryDelayMs = 3000;
    bool connected = false;

    for (int attempt = 1; attempt <= kMaxAttempts && !connected; ++attempt) {
        if (attempt > 1) {
            ESP_LOGI(TAG,
                "WiFi attempt %d/%d after %d ms delay "
                "(waiting for AP comeback timer + state settle)",
                attempt, kMaxAttempts, kRetryDelayMs);
            vTaskDelay(pdMS_TO_TICKS(kRetryDelayMs));
        }

        xEventGroupClearBits(event_group_, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
        esp_wifi_scan_stop();

        wifi_config_t wifi_config;
        bzero(&wifi_config, sizeof(wifi_config));
        size_t ssid_len = ssid.size();
        if (ssid_len > sizeof(wifi_config.sta.ssid)) {
            ssid_len = sizeof(wifi_config.sta.ssid);
        }
        memcpy(wifi_config.sta.ssid, ssid.data(), ssid_len);

        size_t password_len = password.size();
        if (password_len > sizeof(wifi_config.sta.password)) {
            password_len = sizeof(wifi_config.sta.password);
        }
        memcpy(wifi_config.sta.password, password.data(), password_len);
        wifi_config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        wifi_config.sta.failure_retry_cnt = 1;

        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
        auto ret = esp_wifi_connect();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG,
                "esp_wifi_connect failed: %d (attempt %d/%d)",
                ret, attempt, kMaxAttempts);
            continue;
        }
        ESP_LOGI(TAG, "Connecting to WiFi %s (attempt %d/%d)",
            ssid.c_str(), attempt, kMaxAttempts);

        // Wait for the connection to complete for 10 or 25 seconds.
        EventBits_t bits = xEventGroupWaitBits(
            event_group_,
            WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
            pdTRUE,
            pdFALSE,
#ifdef CONFIG_SOC_WIFI_SUPPORT_5G
            pdMS_TO_TICKS(25000)
#else
            pdMS_TO_TICKS(10000)
#endif
        );

        if (bits & WIFI_CONNECTED_BIT) {
            connected = true;
        } else {
            const bool timed_out = (bits == 0);
            if (timed_out) {
                // Timeout — neither WIFI_CONNECTED_BIT nor WIFI_FAIL_BIT
                // was set, so WIFI_EVENT_STA_DISCONNECTED has not fired
                // and the driver may still be in `connecting` state.
                // Cancel the in-flight attempt explicitly before the
                // retry delay; without this the next esp_wifi_connect()
                // can return ESP_ERR_WIFI_STATE on a connecting-state
                // driver (per esp_wifi.h attention 3), making the retry
                // a no-op on slow / event-dropping APs.
                esp_wifi_disconnect();
            }
            ESP_LOGW(TAG,
                "Attempt %d/%d %s%s",
                attempt, kMaxAttempts,
                timed_out ? "timed out (driver may still be connecting)" : "failed",
                attempt < kMaxAttempts ? " — will retry" : "");
        }
    }
    is_connecting_ = false;

    if (connected) {
        wifi_ap_record_t ap_info;
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            last_connected_channel_ = ap_info.primary;
        }
        ESP_LOGI(TAG, "Connected to WiFi %s, channel %u", ssid.c_str(), last_connected_channel_);
        // 注意：这里主动断开是【预期行为】，不是 bug。
        // 本函数只负责"验证 SSID/密码能连上"：配网 AP 模式下 STA 与 AP 并存，
        // 验证成功后先断开，由上层（WifiManager）发起正式重连流程
        // （Save → 触发 on_exit_requested_ → AP 停止 → STA 以存储凭据重连）。
        // 因此调用者不能把返回 true 理解为"设备当前已联网"。
        esp_wifi_disconnect();
        return true;
    } else {
        ESP_LOGE(TAG,
            "Failed to connect to WiFi %s after %d attempts",
            ssid.c_str(), kMaxAttempts);
        return false;
    }
}

void WifiConfigurationAp::Save(const std::string &ssid, const std::string &password)
{
    uint8_t channel = last_connected_channel_;
    if (channel == 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& rec : ap_records_) {
            if (ssid == reinterpret_cast<const char*>(rec.ssid)) {
                channel = rec.primary;
                break;
            }
        }
    }
    ESP_LOGI(TAG, "Save SSID %s channel %u", ssid.c_str(), channel);
    SsidManager::GetInstance().AddSsid(ssid, password, channel);
}

void WifiConfigurationAp::OnExitRequested(std::function<void()> callback)
{
    on_exit_requested_ = callback;
}

void WifiConfigurationAp::WifiEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
    WifiConfigurationAp* self = static_cast<WifiConfigurationAp*>(arg);
    if (event_id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t* event = (wifi_event_ap_staconnected_t*) event_data;
        ESP_LOGI(TAG, "Station " MACSTR " joined, AID=%d", MAC2STR(event->mac), event->aid);
    } else if (event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t* event = (wifi_event_ap_stadisconnected_t*) event_data;
        ESP_LOGI(TAG, "Station " MACSTR " left, AID=%d, reason=%u",
                 MAC2STR(event->mac), event->aid, event->reason);
    } else if (event_id == WIFI_EVENT_STA_CONNECTED) {
        xEventGroupSetBits(self->event_group_, WIFI_CONNECTED_BIT);
    } else if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupSetBits(self->event_group_, WIFI_FAIL_BIT);
    }
}

void WifiConfigurationAp::IpEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
    WifiConfigurationAp* self = static_cast<WifiConfigurationAp*>(arg);
    if (event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "Got IP:" IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(self->event_group_, WIFI_CONNECTED_BIT);
    }
}

#if !CONFIG_IDF_TARGET_ESP32P4
void WifiConfigurationAp::StartSmartConfig()
{
    // 注册SmartConfig事件处理器
    ESP_ERROR_CHECK(esp_event_handler_instance_register(SC_EVENT, ESP_EVENT_ANY_ID,
                                                        &WifiConfigurationAp::SmartConfigEventHandler, this, &sc_event_instance_));

    // 初始化SmartConfig配置
    smartconfig_start_config_t cfg = SMARTCONFIG_START_CONFIG_DEFAULT();
    // cfg.esp_touch_v2_enable_crypt = true;
    // cfg.esp_touch_v2_key = "1234567890123456"; // 设置16字节加密密钥

    // 启动SmartConfig服务
    ESP_ERROR_CHECK(esp_smartconfig_start(&cfg));
    ESP_LOGI(TAG, "SmartConfig started");
}

void WifiConfigurationAp::SmartConfigEventHandler(void *arg, esp_event_base_t event_base,
                                                  int32_t event_id, void *event_data)
{
    WifiConfigurationAp *self = static_cast<WifiConfigurationAp *>(arg);

    if (event_base == SC_EVENT){
        switch (event_id){
        case SC_EVENT_SCAN_DONE:
            ESP_LOGI(TAG, "SmartConfig scan done");
            break;
        case SC_EVENT_FOUND_CHANNEL:
            ESP_LOGI(TAG, "Found SmartConfig channel");
            break;
        case SC_EVENT_GOT_SSID_PSWD:{
            ESP_LOGI(TAG, "Got SmartConfig credentials");
            smartconfig_event_got_ssid_pswd_t *evt = (smartconfig_event_got_ssid_pswd_t *)event_data;

            char ssid[33] = {0};
            char password[65] = {0};
            memcpy(ssid, evt->ssid, sizeof(evt->ssid));
            memcpy(password, evt->password, sizeof(evt->password));
            ESP_LOGI(TAG, "SmartConfig SSID: %s, Password: %s", ssid, password);
            // 尝试连接WiFi会失败，故不连接
            self->Save(ssid, password);
            // 延迟退出配网模式
            xTaskCreate([](void *ctx){
                ESP_LOGI(TAG, "Exiting config mode in 1 second");
                vTaskDelay(pdMS_TO_TICKS(1000));
                auto* self = static_cast<WifiConfigurationAp*>(ctx);
                if (self->on_exit_requested_) {
                    self->on_exit_requested_();
                }
                vTaskDelete(NULL);
            }, "exit_config_task", 4096, self, 5, NULL);
            break;
        }
        case SC_EVENT_SEND_ACK_DONE:
            ESP_LOGI(TAG, "SmartConfig ACK sent");
            esp_smartconfig_stop();
            break;
        }
    }
}
#endif // !CONFIG_IDF_TARGET_ESP32P4

void WifiConfigurationAp::Stop() {
    // 【xg8】退出配网 AP 时先停 HTTP 服务（随旧 netif 一起销毁监听套接字）；
    // 随后 WifiManager::StartStation() 会在新建的 STA netif 上重新 EnsurePortal()。
    StopPortal();
#if !CONFIG_IDF_TARGET_ESP32P4
    // 停止SmartConfig服务
    if (sc_event_instance_) {
        esp_event_handler_instance_unregister(SC_EVENT, ESP_EVENT_ANY_ID, sc_event_instance_);
        sc_event_instance_ = nullptr;
    }
    esp_smartconfig_stop();
#endif

    // 不再维护后台周期扫描计时器

    // 【xg8】HTTP 服务已在上面 StopPortal() 停掉；STA 模式下由
    // WifiManager::StartStation() → EnsurePortal() 在新 STA netif 上重新创建。

    // 停止DNS服务器
    if (dns_server_) {
        dns_server_->Stop();
        dns_server_.reset();
    }

    // 事件处理器保持注册：Web 服务在 STA 模式下仍常驻，网页提交 Wi-Fi 需要
    // 通过事件位判断连接结果（析构时才注销）。

    // 停止WiFi（但不 deinit，WiFi 驱动由 WifiManager 管理）
    esp_wifi_stop();
    
    // 销毁网络接口
    if (ap_netif_) {
        esp_netif_destroy_default_wifi(ap_netif_);
        ap_netif_ = nullptr;
    }

    ESP_LOGI(TAG, "Wifi configuration AP stopped");
}
