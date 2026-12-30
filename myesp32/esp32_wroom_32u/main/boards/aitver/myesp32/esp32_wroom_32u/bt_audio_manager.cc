// 经典蓝牙（BR/EDR）A2DP 音频管理（ESP32-WROOM-32U）
//
// 角色（配网页“蓝牙”页可切换，保存到 NVS namespace "bt" key "mode"）：
//   0 关闭
//   1 蓝牙发射（A2DP Source）：板子扫描并连接蓝牙耳机/音箱，把 AudioCodec 输出 PCM
//     （16 kHz 单声道）重采样成 44.1 kHz 立体声喂给 A2DP 内部 SBC 编码器发出去。
//   2 蓝牙音箱（A2DP Sink）：手机/电脑连板子，A2DP 解码出的 PCM（44.1/48/32/16 kHz）
//     重采样成 16 kHz 单声道，经 AudioCodec::OutputData 写到板载 MAX98357A。
//
// 说明：
// - IDF 6.1 Bluedroid 的 A2DP Source / Sink 共用 g_a2dp_on_init，不能同时初始化，
//   所以切换角色 = 断开 -> deinit 旧角色 -> init 新角色（事件驱动，异步完成）。
// - Bluedroid 协议栈本身只在第一次选非 0 模式时初始化，之后常驻；模式 0 只卸载 A2DP。
// - 对配网组件（managed_components/78__esp-wifi-connect）通过文件末尾的 C 接口通信，
//   对方用 weak 声明调用，未定义（其它板型）时自动降级。

#include "bt_audio_manager.h"

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h"
#include "esp_a2dp_api.h"

#include "audio_codec.h"
#include "board.h"
#include "config.h"
#include "display.h"
#include "settings.h"

#include <string>

#define TAG "BtAudio"

namespace {

// ---------------------------------------------------------------- 常量
constexpr int kSinkRingSize = 2048;    // 4 KB，16 kHz 单声道约 128 ms
constexpr int kSrcRingSize = 2048;     // 4 KB，16 kHz 单声道约 128 ms
constexpr int kSinkChunk = 240;        // 每次写 I2S 的样本数（15 ms）
constexpr int kMaxDevices = 24;
constexpr int kMaxNameLen = 48;

enum Role : int { ROLE_OFF = 0, ROLE_SOURCE = 1, ROLE_SINK = 2 };
enum RoleState : int {
    RS_NONE = 0,
    RS_INITING,
    RS_READY,
    RS_DEINITING,
};

// 事件类型
enum EvtType : uint8_t {
    EV_SET_MODE = 1,
    EV_SCAN_START,
    EV_SCAN_STOP,
    EV_CONNECT,
    EV_DISCONNECT,
    EV_REMOVE_BOND,
    EV_PROF_STATE,     // arg: 1=INIT 成功, 2=DEINIT 成功
    EV_CONN_STATE,     // arg: esp_a2d_connection_state_t
    EV_AUDIO_STATE,    // arg: esp_a2d_audio_state_t
    EV_MEDIA_ACK,      // arg: cmd, arg2: status
    EV_HEARTBEAT,
};

struct BtEvent {
    uint8_t type;
    uint8_t arg;
    uint8_t arg2;
    uint8_t bda[6];
};

struct SharedInfo {
    int mode = 0;
    bool stack_ok = false;
    bool profile_ready = false;
    bool connected = false;
    bool audio_started = false;
    bool scanning = false;
    char peer_mac[18] = {};
    char peer_name[kMaxNameLen] = {};
    char local_name[32] = {};
    char last_error[48] = {};
};

struct DeviceEntry {
    uint8_t bda[6];
    char name[kMaxNameLen];
    int8_t rssi;
    bool audio;
};

// ---------------------------------------------------------------- 全局状态
QueueHandle_t s_queue = nullptr;
TaskHandle_t s_bt_task = nullptr;
TaskHandle_t s_sink_task = nullptr;
esp_timer_handle_t s_hb_timer = nullptr;
std::atomic<bool> s_started{false};
std::atomic<bool> s_restart_scheduled{false};
std::atomic<int> s_want_mode{0};
std::atomic<int> s_hook_mode{0};   // 0=直通, 1=蓝牙发射旁路取流, 2=蓝牙音箱播放中屏蔽本地输出
thread_local bool t_sink_write = false;

std::mutex s_info_mutex;
SharedInfo s_info;

std::mutex s_dev_mutex;
DeviceEntry s_devices[kMaxDevices];
int s_device_count = 0;

// 仅在 BT worker 任务里访问
bool s_stack_inited = false;
int s_cur_role = ROLE_OFF;
int s_role_state = RS_NONE;
int s_media_state = 0;   // 0 idle, 1 checking src ready, 2 starting, 3 started
bool s_connected = false;
bool s_audio_started = false;
uint8_t s_peer_bda[6] = {};

// ---------------------------------------------------------------- 音频缓冲
int16_t* s_sink_ring = nullptr;
int s_sink_head = 0, s_sink_tail = 0, s_sink_count = 0;
std::mutex s_sink_mutex;

int16_t* s_src_ring = nullptr;
int s_src_head = 0, s_src_tail = 0, s_src_count = 0;
std::mutex s_src_mutex;

std::atomic<int> s_sink_rate{44100};
std::atomic<int> s_sink_ch{2};

// ---------------------------------------------------------------- 前向声明
void GapCallback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t* param);
void A2dCallback(esp_a2d_cb_event_t event, esp_a2d_cb_param_t* param);
bool InitBtStack();
void WorkerApplyMode();
void StartProfile(int role);
void StopProfile();
void HandleProfState(uint8_t arg);
void HandleConnState(uint8_t state, const uint8_t* bda);
void HandleAudioState(uint8_t state);
void HandleMediaAck(uint8_t cmd, uint8_t status);
void HandleHeartbeat();

// ---------------------------------------------------------------- 小工具
inline int16_t Clamp16(float v) {
    if (v >= 32767.0f) return 32767;
    if (v <= -32768.0f) return -32768;
    return static_cast<int16_t>(v >= 0.0f ? v + 0.5f : v - 0.5f);
}

void BdaToStr(const uint8_t* bda, char out[18]) {
    snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
             bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
}

bool StrToBda(const char* s, uint8_t out[6]) {
    if (!s) return false;
    int nib_count = 0;
    uint8_t cur = 0;
    for (const char* p = s; *p && nib_count < 12; ++p) {
        int v = -1;
        if (*p >= '0' && *p <= '9') v = *p - '0';
        else if (*p >= 'a' && *p <= 'f') v = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'F') v = *p - 'A' + 10;
        else continue;
        if ((nib_count & 1) == 0) {
            cur = static_cast<uint8_t>(v << 4);
        } else {
            out[nib_count >> 1] = static_cast<uint8_t>(cur | v);
        }
        ++nib_count;
    }
    return nib_count == 12;
}

bool PostEvent(uint8_t type, uint8_t arg = 0, uint8_t arg2 = 0, const uint8_t* bda = nullptr) {
    if (!s_queue) return false;
    BtEvent ev = {};
    ev.type = type;
    ev.arg = arg;
    ev.arg2 = arg2;
    if (bda) memcpy(ev.bda, bda, 6);
    return xQueueSend(s_queue, &ev, 0) == pdTRUE;
}

void SetError(const char* msg) {
    {
        std::lock_guard<std::mutex> lock(s_info_mutex);
        snprintf(s_info.last_error, sizeof(s_info.last_error), "%s", msg ? msg : "");
    }
    ESP_LOGE(TAG, "%s", msg ? msg : "");
}

// ---------------------------------------------------------------- JSON 构造
struct JBuf {
    char* p;
    int cap;
    int n;

    void add(const char* s) {
        if (!p || cap <= 1) return;
        while (*s && n < cap - 1) p[n++] = *s++;
        p[n] = '\0';
    }

    void addf(const char* fmt, ...) {
        if (!p || cap <= 1 || n >= cap - 1) return;
        va_list ap;
        va_start(ap, fmt);
        int w = vsnprintf(p + n, static_cast<size_t>(cap - n), fmt, ap);
        va_end(ap);
        if (w > 0) {
            n += w;
            if (n > cap - 1) n = cap - 1;
        }
    }

    void addStr(const char* s) {
        add("\"");
        if (s) {
            for (const unsigned char* c = reinterpret_cast<const unsigned char*>(s); *c; ++c) {
                if (*c == '"' || *c == '\\') {
                    char t[3] = {'\\', static_cast<char>(*c), 0};
                    add(t);
                } else if (*c == '\n') {
                    add("\\n");
                } else if (*c == '\r') {
                    add("\\r");
                } else if (*c == '\t') {
                    add("\\t");
                } else if (*c < 0x20) {
                    char t[8];
                    snprintf(t, sizeof(t), "\\u%04x", *c);
                    add(t);
                } else {
                    char t[2] = {static_cast<char>(*c), 0};
                    add(t);
                }
            }
        }
        add("\"");
    }
};

// ---------------------------------------------------------------- 设备列表
void RecordDevice(const uint8_t* bda, const char* name, int rssi, uint32_t cod) {
    if (!bda) return;
    bool audio = false;
    if (cod != 0) {
        uint32_t srvc = esp_bt_gap_get_cod_srvc(cod);
        uint32_t major = esp_bt_gap_get_cod_major_dev(cod);
        audio = (srvc & (ESP_BT_COD_SRVC_RENDERING | ESP_BT_COD_SRVC_AUDIO)) != 0 ||
                major == ESP_BT_COD_MAJOR_DEV_AV;
    }
    const bool has_name = (name && name[0]);
    if (!has_name && !audio) return;   // 没名字也不是音频类设备，不占列表
    std::lock_guard<std::mutex> lock(s_dev_mutex);
    for (int i = 0; i < s_device_count; ++i) {
        if (memcmp(s_devices[i].bda, bda, 6) == 0) {
            if (has_name) {
                snprintf(s_devices[i].name, sizeof(s_devices[i].name), "%s", name);
            }
            s_devices[i].rssi = static_cast<int8_t>(rssi);
            if (cod != 0) s_devices[i].audio = audio;
            return;
        }
    }
    if (s_device_count >= kMaxDevices) return;
    DeviceEntry& e = s_devices[s_device_count++];
    memcpy(e.bda, bda, 6);
    snprintf(e.name, sizeof(e.name), "%s", has_name ? name : "");
    e.rssi = static_cast<int8_t>(rssi);
    e.audio = audio;
}

bool LookupDeviceName(const uint8_t* bda, char* out, int out_cap) {
    std::lock_guard<std::mutex> lock(s_dev_mutex);
    for (int i = 0; i < s_device_count; ++i) {
        if (memcmp(s_devices[i].bda, bda, 6) == 0) {
            snprintf(out, static_cast<size_t>(out_cap), "%s", s_devices[i].name);
            return true;
        }
    }
    return false;
}

void ClearDevices() {
    std::lock_guard<std::mutex> lock(s_dev_mutex);
    s_device_count = 0;
}

// ---------------------------------------------------------------- 环形缓冲
void SinkRingPush(const int16_t* d, int n) {
    if (!s_sink_ring || n <= 0) return;
    std::lock_guard<std::mutex> lock(s_sink_mutex);
    for (int i = 0; i < n; ++i) {
        if (s_sink_count >= kSinkRingSize) {
            s_sink_tail = (s_sink_tail + 1) % kSinkRingSize;
            --s_sink_count;
        }
        s_sink_ring[s_sink_head] = d[i];
        s_sink_head = (s_sink_head + 1) % kSinkRingSize;
        ++s_sink_count;
    }
}

int SinkRingPop(int16_t* out, int max_n) {
    if (!s_sink_ring || max_n <= 0) return 0;
    std::lock_guard<std::mutex> lock(s_sink_mutex);
    int n = 0;
    while (n < max_n && s_sink_count > 0) {
        out[n++] = s_sink_ring[s_sink_tail];
        s_sink_tail = (s_sink_tail + 1) % kSinkRingSize;
        --s_sink_count;
    }
    return n;
}

void SinkRingClear() {
    std::lock_guard<std::mutex> lock(s_sink_mutex);
    s_sink_head = s_sink_tail = s_sink_count = 0;
}

void SrcRingPush(const int16_t* d, int n) {
    if (!s_src_ring || n <= 0) return;
    if (!s_src_mutex.try_lock()) return;   // 音频线程不阻塞，抢不到锁就丢这一帧
    for (int i = 0; i < n; ++i) {
        if (s_src_count >= kSrcRingSize) {
            s_src_tail = (s_src_tail + 1) % kSrcRingSize;
            --s_src_count;
        }
        s_src_ring[s_src_head] = d[i];
        s_src_head = (s_src_head + 1) % kSrcRingSize;
        ++s_src_count;
    }
    s_src_mutex.unlock();
}

void SrcRingClear() {
    std::lock_guard<std::mutex> lock(s_src_mutex);
    s_src_head = s_src_tail = s_src_count = 0;
}

// ---------------------------------------------------------------- 输出钩子
bool AudioOutputHook(const int16_t* data, int samples) {
    int mode = s_hook_mode.load(std::memory_order_relaxed);
    if (mode == 0) return true;
    if (mode == 2) {
        // 蓝牙音箱播放中：只放行 BT 音箱任务自己的写入，屏蔽 App 本地输出
        return t_sink_write;
    }
    // mode == 1：蓝牙发射，旁路拷一份 16 kHz 单声道 PCM
    if (data && samples > 0) SrcRingPush(data, samples);
    return true;
}

// ---------------------------------------------------------------- 蓝牙音箱（Sink）解码回调
struct SinkResampler {
    float step = 44100.0f / 16000.0f;
    float t = 0.0f;
    float prev = 0.0f;
    bool has_prev = false;
    int channels = 2;

    void Reset(int rate, int ch) {
        step = static_cast<float>(rate) / 16000.0f;
        if (step < 1.0f) step = 1.0f;
        t = 0.0f;
        prev = 0.0f;
        has_prev = false;
        channels = (ch == 1) ? 1 : 2;
    }
};

SinkResampler s_sink_rs;
int s_sink_rs_rate = -1;
int s_sink_rs_ch = -1;

void SinkDataCallback(const uint8_t* buf, uint32_t len) {
    if (!buf || len < 4) return;
    if (s_hook_mode.load(std::memory_order_relaxed) != 2) return;

    int rate = s_sink_rate.load(std::memory_order_relaxed);
    int ch = s_sink_ch.load(std::memory_order_relaxed);
    if (rate != s_sink_rs_rate || ch != s_sink_rs_ch) {
        s_sink_rs.Reset(rate, ch);
        s_sink_rs_rate = rate;
        s_sink_rs_ch = ch;
        ESP_LOGI(TAG, "Sink resampler reset: %d Hz %d ch", rate, ch);
    }

    const int16_t* pcm = reinterpret_cast<const int16_t*>(buf);
    const int c = s_sink_rs.channels;
    const int frames = static_cast<int>(len / (2 * c));
    int16_t tmp[128];
    int n = 0;

    for (int i = 0; i < frames; ++i) {
        float cur;
        if (c == 2) {
            cur = (static_cast<int32_t>(pcm[2 * i]) + static_cast<int32_t>(pcm[2 * i + 1])) * 0.5f;
        } else {
            cur = static_cast<float>(pcm[i]);
        }
        if (!s_sink_rs.has_prev) {
            s_sink_rs.prev = cur;
            s_sink_rs.has_prev = true;
            continue;
        }
        while (s_sink_rs.t < 1.0f) {
            float out = s_sink_rs.prev + (cur - s_sink_rs.prev) * s_sink_rs.t;
            tmp[n++] = Clamp16(out);
            if (n >= static_cast<int>(sizeof(tmp) / sizeof(tmp[0]))) {
                SinkRingPush(tmp, n);
                n = 0;
            }
            s_sink_rs.t += s_sink_rs.step;
        }
        s_sink_rs.t -= 1.0f;
        s_sink_rs.prev = cur;
    }
    if (n > 0) SinkRingPush(tmp, n);
}

// ---------------------------------------------------------------- 蓝牙发射（Source）取流
int16_t s_src_chunk[64];
int s_src_chunk_len = 0;
int s_src_chunk_pos = 0;
float s_src_t = 0.0f;
float s_src_prev = 0.0f;
float s_src_cur = 0.0f;
bool s_src_init = false;
int s_src_gain_vol = -1;
float s_src_gain = 1.0f;

void SrcResetStream() {
    s_src_chunk_len = 0;
    s_src_chunk_pos = 0;
    s_src_t = 0.0f;
    s_src_prev = 0.0f;
    s_src_cur = 0.0f;
    s_src_init = false;
    SrcRingClear();
}

void SrcRefillChunk() {
    int vol = 100;
    if (auto* codec = Board::GetInstance().GetAudioCodec()) {
        vol = codec->output_volume();
    }
    if (vol != s_src_gain_vol) {
        s_src_gain_vol = vol;
        int v = vol < 0 ? 0 : (vol > 100 ? 100 : vol);
        s_src_gain = (v == 0) ? 0.0f :
            powf(10.0f, (static_cast<float>(v) - 100.0f) * 0.25f / 20.0f);
    }
    int n = 0;
    if (s_src_ring) {
        std::lock_guard<std::mutex> lock(s_src_mutex);
        while (n < static_cast<int>(sizeof(s_src_chunk) / sizeof(s_src_chunk[0])) && s_src_count > 0) {
            int16_t v = s_src_ring[s_src_tail];
            s_src_tail = (s_src_tail + 1) % kSrcRingSize;
            --s_src_count;
            s_src_chunk[n++] = Clamp16(static_cast<float>(v) * s_src_gain);
        }
    }
    s_src_chunk_len = n;
    s_src_chunk_pos = 0;
}

float SrcNextSample() {
    if (s_src_chunk_pos >= s_src_chunk_len) {
        SrcRefillChunk();
        if (s_src_chunk_len == 0) return 0.0f;   // 欠载补静音，不推进重采样位置
    }
    return static_cast<float>(s_src_chunk[s_src_chunk_pos++]);
}

int32_t SourceDataCallback(uint8_t* buf, int32_t len) {
    if (!buf || len <= 0) return 0;
    const int frames = static_cast<int>(len / 4);   // 44.1 kHz 立体声 16-bit
    int16_t* out = reinterpret_cast<int16_t*>(buf);
    if (!s_src_init) {
        s_src_prev = SrcNextSample();
        s_src_cur = SrcNextSample();
        s_src_t = 0.0f;
        s_src_init = true;
    }
    const float step = 16000.0f / 44100.0f;
    for (int i = 0; i < frames; ++i) {
        while (s_src_t >= 1.0f) {
            s_src_t -= 1.0f;
            s_src_prev = s_src_cur;
            s_src_cur = SrcNextSample();
        }
        float v = s_src_prev + (s_src_cur - s_src_prev) * s_src_t;
        int16_t s = Clamp16(v);
        out[2 * i] = s;
        out[2 * i + 1] = s;
        s_src_t += step;
    }
    return frames * 4;
}

// ---------------------------------------------------------------- 音箱输出任务
void SinkOutputTask(void*) {
    std::vector<int16_t> chunk(kSinkChunk);
    while (true) {
        if (s_hook_mode.load(std::memory_order_relaxed) != 2) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        int got = SinkRingPop(chunk.data(), kSinkChunk);
        if (got == 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
            got = SinkRingPop(chunk.data(), kSinkChunk);
            if (got == 0) continue;
        }
        for (int i = got; i < kSinkChunk; ++i) chunk[i] = 0;
        auto* codec = Board::GetInstance().GetAudioCodec();
        if (codec) {
            if (!codec->output_enabled()) {
                codec->EnableOutput(true);
            }
            t_sink_write = true;
            codec->OutputData(chunk);
            t_sink_write = false;
        }
    }
}

// ---------------------------------------------------------------- 状态与角色切换
void UpdateHookMode() {
    int mode = 0;
    if (s_role_state == RS_READY) {
        if (s_cur_role == ROLE_SOURCE) {
            mode = 1;
        } else if (s_cur_role == ROLE_SINK && s_audio_started) {
            mode = 2;
        }
    }
    int old = s_hook_mode.exchange(mode);
    if (old != mode) {
        ESP_LOGI(TAG, "Audio route -> %d (0 off, 1 source tap, 2 sink play)", mode);
    }
}

void SyncInfo() {
    std::lock_guard<std::mutex> lock(s_info_mutex);
    s_info.mode = s_want_mode.load();
    s_info.stack_ok = s_stack_inited;
    s_info.profile_ready = (s_role_state == RS_READY);
    s_info.connected = s_connected;
    s_info.audio_started = s_audio_started;
}

void SetPeerInfo(bool connected, const uint8_t* bda) {
    std::lock_guard<std::mutex> lock(s_info_mutex);
    s_info.connected = connected;
    s_info.audio_started = s_audio_started;
    if (connected && bda) {
        BdaToStr(bda, s_info.peer_mac);
        char name[kMaxNameLen] = {};
        if (!LookupDeviceName(bda, name, sizeof(name))) {
            name[0] = '\0';
        }
        snprintf(s_info.peer_name, sizeof(s_info.peer_name), "%s", name);
    } else {
        s_info.peer_mac[0] = '\0';
        s_info.peer_name[0] = '\0';
    }
}

bool InitBtStack() {
    if (s_stack_inited) return true;
    (void)esp_bt_controller_mem_release(ESP_BT_MODE_BLE);   // 只用经典蓝牙，释放 BLE 内存

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_bt_controller_init(&bt_cfg);
    if (err != ESP_OK) {
        SetError("bt controller init failed");
        return false;
    }
    err = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "controller enable failed: %s", esp_err_to_name(err));
        SetError("bt controller enable failed");
        return false;
    }
    esp_bluedroid_config_t bcfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    bcfg.ssp_en = true;
    err = esp_bluedroid_init_with_cfg(&bcfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bluedroid init failed: %s", esp_err_to_name(err));
        SetError("bluedroid init failed");
        return false;
    }
    err = esp_bluedroid_enable();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bluedroid enable failed: %s", esp_err_to_name(err));
        SetError("bluedroid enable failed");
        return false;
    }

    esp_bt_gap_register_callback(GapCallback);
    esp_a2d_register_callback(A2dCallback);

    esp_bt_sp_param_t sp = ESP_BT_SP_IOCAP_MODE;
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;   // Just Works，自动配对
    esp_bt_gap_set_security_param(sp, &iocap, sizeof(uint8_t));
    esp_bt_pin_type_t pin_type = ESP_BT_PIN_TYPE_VARIABLE;
    esp_bt_pin_code_t pin_code = {0};
    esp_bt_gap_set_pin(pin_type, 0, pin_code);

    char name[32];
    const uint8_t* bda = esp_bt_dev_get_address();
    if (bda) {
        snprintf(name, sizeof(name), "Xiaozhi-BT-%02X%02X", bda[4], bda[5]);
    } else {
        snprintf(name, sizeof(name), "Xiaozhi-BT");
    }
    esp_bt_gap_set_device_name(name);

    {
        std::lock_guard<std::mutex> lock(s_info_mutex);
        snprintf(s_info.local_name, sizeof(s_info.local_name), "%s", name);
        s_info.stack_ok = true;
        s_info.last_error[0] = '\0';
    }
    s_stack_inited = true;

    if (!s_hb_timer) {
        esp_timer_create_args_t args = {};
        args.callback = [](void*) { PostEvent(EV_HEARTBEAT); };
        args.arg = nullptr;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "bt_hb";
        if (esp_timer_create(&args, &s_hb_timer) == ESP_OK) {
            esp_timer_start_periodic(s_hb_timer, 3000 * 1000);
        }
    }
    ESP_LOGI(TAG, "BT stack up, name=%s, free_heap=%u", name, (unsigned)esp_get_free_heap_size());
    return true;
}

void StopProfile() {
    if (s_role_state == RS_READY) {
        if (s_cur_role == ROLE_SOURCE) {
            esp_a2d_source_deinit();
        } else if (s_cur_role == ROLE_SINK) {
            esp_a2d_sink_deinit();
        }
        s_role_state = RS_DEINITING;
    }
}

void StartProfile(int role) {
    s_role_state = RS_INITING;
    esp_err_t err = ESP_OK;
    if (role == ROLE_SOURCE) {
        err = esp_a2d_source_init();
        if (err == ESP_OK) {
            err = esp_a2d_source_register_data_callback(SourceDataCallback);
        }
    } else if (role == ROLE_SINK) {
        err = esp_a2d_sink_init();
        if (err == ESP_OK) {
            err = esp_a2d_sink_register_data_callback(SinkDataCallback);
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "a2dp profile init failed: %s", esp_err_to_name(err));
        s_role_state = RS_NONE;
        s_cur_role = ROLE_OFF;
        SetError("a2dp init failed");
    }
}

void DisconnectPeer() {
    if (!s_connected) return;
    if (s_cur_role == ROLE_SOURCE) {
        esp_a2d_source_disconnect(s_peer_bda);
    } else if (s_cur_role == ROLE_SINK) {
        esp_a2d_sink_disconnect(s_peer_bda);
    }
}

void WorkerApplyMode() {
    const int want = s_want_mode.load();

    if (want != ROLE_OFF && !s_stack_inited) {
        if (!InitBtStack()) {
            SyncInfo();
            return;
        }
    }

    if (want == ROLE_OFF) {
        if (s_role_state == RS_READY) {
            DisconnectPeer();
            StopProfile();
        }
        UpdateHookMode();
        SyncInfo();
        return;
    }

    if (s_role_state == RS_READY) {
        if (s_cur_role != want) {
            DisconnectPeer();
            StopProfile();
        } else {
            if (s_cur_role == ROLE_SINK) {
                esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
            } else {
                esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
            }
        }
    } else if (s_role_state == RS_NONE) {
        s_cur_role = want;
        StartProfile(want);
    }
    UpdateHookMode();
    SyncInfo();
}

void HandleProfState(uint8_t arg) {
    if (arg == 1) {
        s_role_state = RS_READY;
        if (s_cur_role == ROLE_SINK) {
            esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
        } else if (s_cur_role == ROLE_SOURCE) {
            esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
        }
        ESP_LOGI(TAG, "A2DP profile ready (role=%d)", s_cur_role);
    } else {
        s_role_state = RS_NONE;
        s_cur_role = ROLE_OFF;
        s_connected = false;
        s_audio_started = false;
        s_media_state = 0;
        ESP_LOGI(TAG, "A2DP profile deinitialized");
    }
    UpdateHookMode();
    SyncInfo();
    WorkerApplyMode();
}

void HandleConnState(uint8_t state, const uint8_t* bda) {
    if (state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
        s_connected = true;
        memcpy(s_peer_bda, bda, 6);
        s_media_state = 0;
        s_audio_started = false;
        SetPeerInfo(true, bda);
        char name[kMaxNameLen] = {};
        if (!LookupDeviceName(bda, name, sizeof(name))) {
            if (s_stack_inited) esp_bt_gap_read_remote_name(s_peer_bda);
        }
        if (s_cur_role == ROLE_SOURCE) {
            s_media_state = 1;
            esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
        }
        ESP_LOGI(TAG, "A2DP connected");
    } else if (state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
        s_connected = false;
        s_audio_started = false;
        s_media_state = 0;
        if (s_cur_role == ROLE_SINK) SinkRingClear();
        SetPeerInfo(false, nullptr);
        if (s_role_state == RS_READY && s_cur_role == ROLE_SINK) {
            esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
        }
        ESP_LOGI(TAG, "A2DP disconnected");
    }
    UpdateHookMode();
    SyncInfo();
}

void HandleAudioState(uint8_t state) {
    const bool started = (state == ESP_A2D_AUDIO_STATE_STARTED);
    s_audio_started = started;
    if (started) {
        if (s_cur_role == ROLE_SINK) {
            SinkRingClear();
        } else if (s_cur_role == ROLE_SOURCE) {
            SrcResetStream();
        }
    } else if (s_cur_role == ROLE_SOURCE) {
        s_media_state = 0;
    }
    {
        std::lock_guard<std::mutex> lock(s_info_mutex);
        s_info.audio_started = started;
    }
    ESP_LOGI(TAG, "A2DP audio %s", started ? "started" : "suspended");
    UpdateHookMode();
}

void HandleMediaAck(uint8_t cmd, uint8_t status) {
    if (s_cur_role != ROLE_SOURCE) return;
    const bool ok = (status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS);
    if (cmd == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY) {
        if (ok) {
            s_media_state = 2;
            esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
        } else {
            s_media_state = 0;
        }
    } else if (cmd == ESP_A2D_MEDIA_CTRL_START) {
        if (ok) {
            s_media_state = 3;
        } else {
            s_media_state = 0;
        }
        ESP_LOGI(TAG, "Media START ack: %s", ok ? "success" : "fail");
    }
}

void HandleHeartbeat() {
    if (s_role_state == RS_READY && s_cur_role == ROLE_SOURCE && s_connected &&
        s_media_state == 0) {
        s_media_state = 1;
        esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
    }
}

// ---------------------------------------------------------------- GAP / A2DP 回调
void GapCallback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t* param) {
    switch (event) {
        case ESP_BT_GAP_DISC_RES_EVT: {
            const uint8_t* bda = param->disc_res.bda;
            char name[kMaxNameLen] = {};
            int rssi = -127;
            uint32_t cod = 0;
            uint8_t* eir = nullptr;
            for (int i = 0; i < param->disc_res.num_prop; ++i) {
                const esp_bt_gap_dev_prop_t* p = &param->disc_res.prop[i];
                switch (p->type) {
                    case ESP_BT_GAP_DEV_PROP_EIR:
                        eir = reinterpret_cast<uint8_t*>(p->val);
                        break;
                    case ESP_BT_GAP_DEV_PROP_COD:
                        if (p->len >= 4 && p->val) {
                            memcpy(&cod, p->val, 4);
                        }
                        break;
                    case ESP_BT_GAP_DEV_PROP_RSSI:
                        if (p->len >= 1 && p->val) {
                            rssi = *reinterpret_cast<const int8_t*>(p->val);
                        }
                        break;
                    case ESP_BT_GAP_DEV_PROP_BDNAME:
                        if (p->len > 0 && p->val) {
                            int n = p->len;
                            if (n > kMaxNameLen - 1) n = kMaxNameLen - 1;
                            memcpy(name, p->val, static_cast<size_t>(n));
                            name[n] = '\0';
                        }
                        break;
                    default:
                        break;
                }
            }
            if (eir) {
                uint8_t len = 0;
                uint8_t* p = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &len);
                if (!p) {
                    p = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &len);
                }
                if (p && len > 0) {
                    int n = len > kMaxNameLen - 1 ? kMaxNameLen - 1 : len;
                    memcpy(name, p, static_cast<size_t>(n));
                    name[n] = '\0';
                }
            }
            RecordDevice(bda, name, rssi, cod);
            break;
        }
        case ESP_BT_GAP_DISC_STATE_CHANGED_EVT: {
            const bool scanning = (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STARTED);
            {
                std::lock_guard<std::mutex> lock(s_info_mutex);
                s_info.scanning = scanning;
            }
            ESP_LOGI(TAG, "Discovery %s", scanning ? "started" : "stopped");
            break;
        }
        case ESP_BT_GAP_AUTH_CMPL_EVT:
            ESP_LOGI(TAG, "Auth cmpl: stat=%d name=%s", param->auth_cmpl.stat,
                     reinterpret_cast<const char*>(param->auth_cmpl.device_name));
            break;
        case ESP_BT_GAP_PIN_REQ_EVT: {
            esp_bt_pin_code_t pin = {0};
            if (param->pin_req.min_16_digit) {
                esp_bt_gap_pin_reply(param->pin_req.bda, true, 16, pin);
            } else {
                pin[0] = '0'; pin[1] = '0'; pin[2] = '0'; pin[3] = '0';
                esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin);
            }
            ESP_LOGI(TAG, "Legacy PIN reply sent");
            break;
        }
        case ESP_BT_GAP_CFM_REQ_EVT:
            esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
            ESP_LOGI(TAG, "SSP confirm accepted (%06lu)",
                     (unsigned long)param->cfm_req.num_val);
            break;
        case ESP_BT_GAP_KEY_NOTIF_EVT:
            ESP_LOGI(TAG, "SSP passkey: %06lu", (unsigned long)param->key_notif.passkey);
            break;
        case ESP_BT_GAP_KEY_REQ_EVT:
            ESP_LOGW(TAG, "SSP passkey requested but not supported");
            break;
        case ESP_BT_GAP_READ_REMOTE_NAME_EVT: {
            if (param->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS) {
                char mac[18];
                BdaToStr(param->read_rmt_name.bda, mac);
                std::lock_guard<std::mutex> lock(s_info_mutex);
                if (strcmp(mac, s_info.peer_mac) == 0) {
                    const char* rname =
                        reinterpret_cast<const char*>(param->read_rmt_name.rmt_name);
                    size_t n = strnlen(rname, sizeof(s_info.peer_name) - 1);
                    memcpy(s_info.peer_name, rname, n);
                    s_info.peer_name[n] = '\0';
                }
            }
            break;
        }
        case ESP_BT_GAP_REMOVE_BOND_DEV_COMPLETE_EVT:
            ESP_LOGI(TAG, "Remove bond: stat=%d", param->remove_bond_dev_cmpl.status);
            break;
        default:
            break;
    }
}

void A2dCallback(esp_a2d_cb_event_t event, esp_a2d_cb_param_t* param) {
    switch (event) {
        case ESP_A2D_PROF_STATE_EVT: {
            uint8_t arg = (param->a2d_prof_stat.init_state == ESP_A2D_INIT_SUCCESS) ? 1 : 2;
            PostEvent(EV_PROF_STATE, arg);
            break;
        }
        case ESP_A2D_CONNECTION_STATE_EVT:
            PostEvent(EV_CONN_STATE, static_cast<uint8_t>(param->conn_stat.state), 0,
                      param->conn_stat.remote_bda);
            break;
        case ESP_A2D_AUDIO_STATE_EVT:
            PostEvent(EV_AUDIO_STATE, static_cast<uint8_t>(param->audio_stat.state));
            break;
        case ESP_A2D_MEDIA_CTRL_ACK_EVT:
            PostEvent(EV_MEDIA_ACK, static_cast<uint8_t>(param->media_ctrl_stat.cmd),
                      static_cast<uint8_t>(param->media_ctrl_stat.status));
            break;
        case ESP_A2D_AUDIO_CFG_EVT: {
            const esp_a2d_mcc_t mcc = param->audio_cfg.mcc;
            if (mcc.type == ESP_A2D_MCT_SBC) {
                esp_a2d_cie_sbc_t sbc = mcc.cie.sbc_info;
                int rate = 44100;
                if (sbc.samp_freq & ESP_A2D_SBC_CIE_SF_48K) rate = 48000;
                else if (sbc.samp_freq & ESP_A2D_SBC_CIE_SF_44K) rate = 44100;
                else if (sbc.samp_freq & ESP_A2D_SBC_CIE_SF_32K) rate = 32000;
                else if (sbc.samp_freq & ESP_A2D_SBC_CIE_SF_16K) rate = 16000;
                int ch = (sbc.ch_mode & ESP_A2D_SBC_CIE_CH_MODE_MONO) ? 1 : 2;
                s_sink_rate.store(rate);
                s_sink_ch.store(ch);
                ESP_LOGI(TAG, "A2DP audio cfg: SBC %d Hz %d ch", rate, ch);
            }
            break;
        }
        default:
            break;
    }
}

// ---------------------------------------------------------------- 各命令处理（worker 上下文）
void HandleScanStart() {
    if (!s_stack_inited || s_role_state != RS_READY || s_cur_role != ROLE_SOURCE) return;
    {
        std::lock_guard<std::mutex> lock(s_info_mutex);
        if (s_info.scanning) return;
    }
    ClearDevices();
    esp_err_t err = esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 12, 0);
    ESP_LOGI(TAG, "Start discovery: %s", esp_err_to_name(err));
}

void HandleConnect(const uint8_t* bda) {
    if (s_role_state != RS_READY || s_cur_role != ROLE_SOURCE) return;
    if (s_connected) return;
    esp_bt_gap_cancel_discovery();
    memcpy(s_peer_bda, bda, 6);
    esp_err_t err = esp_a2d_source_connect(s_peer_bda);
    ESP_LOGI(TAG, "A2DP source connect: %s", esp_err_to_name(err));
}

void HandleDisconnect() {
    if (!s_connected) return;
    DisconnectPeer();
}

void BtWorkerTask(void*) {
    BtEvent ev;
    while (true) {
        if (xQueueReceive(s_queue, &ev, portMAX_DELAY) != pdTRUE) continue;
        switch (ev.type) {
            case EV_SET_MODE:
                WorkerApplyMode();
                break;
            case EV_SCAN_START:
                HandleScanStart();
                break;
            case EV_SCAN_STOP:
                if (s_stack_inited) esp_bt_gap_cancel_discovery();
                break;
            case EV_CONNECT:
                HandleConnect(ev.bda);
                break;
            case EV_DISCONNECT:
                HandleDisconnect();
                break;
            case EV_REMOVE_BOND:
                if (s_stack_inited) esp_bt_gap_remove_bond_device(ev.bda);
                break;
            case EV_PROF_STATE:
                HandleProfState(ev.arg);
                break;
            case EV_CONN_STATE:
                HandleConnState(ev.arg, ev.bda);
                break;
            case EV_AUDIO_STATE:
                HandleAudioState(ev.arg);
                break;
            case EV_MEDIA_ACK:
                HandleMediaAck(ev.arg, ev.arg2);
                break;
            case EV_HEARTBEAT:
                HandleHeartbeat();
                break;
            default:
                break;
        }
    }
}

// ---------------------------------------------------------------- JSON 输出
int BuildStatusJson(char* buf, int cap) {
    if (!buf || cap <= 0) return -1;
    SharedInfo snap;
    {
        std::lock_guard<std::mutex> lock(s_info_mutex);
        snap = s_info;
    }
    JBuf j{buf, cap, 0};
    j.add("{\"mode\":");
    j.addf("%d", snap.mode);
    j.addf(",\"stack\":%d,\"ready\":%d,\"connected\":%d,\"audio\":%d,\"scanning\":%d",
           snap.stack_ok ? 1 : 0, snap.profile_ready ? 1 : 0, snap.connected ? 1 : 0,
           snap.audio_started ? 1 : 0, snap.scanning ? 1 : 0);
    j.add(",\"peer_mac\":");
    j.addStr(snap.peer_mac);
    j.add(",\"peer_name\":");
    j.addStr(snap.peer_name);
    j.add(",\"local_name\":");
    j.addStr(snap.local_name);
    j.add(",\"error\":");
    j.addStr(snap.last_error);
    j.add("}");
    return j.n;
}

int BuildDevicesJson(char* buf, int cap) {
    if (!buf || cap <= 0) return -1;
    bool stack_ok = false;
    bool scanning = false;
    {
        std::lock_guard<std::mutex> lock(s_info_mutex);
        stack_ok = s_info.stack_ok;
        scanning = s_info.scanning;
    }
    JBuf j{buf, cap, 0};
    j.add("{\"scanning\":");
    j.addf("%d", scanning ? 1 : 0);
    j.add(",\"devices\":[");
    {
        std::lock_guard<std::mutex> lock(s_dev_mutex);
        for (int i = 0; i < s_device_count; ++i) {
            if (i) j.add(",");
            char mac[18];
            BdaToStr(s_devices[i].bda, mac);
            j.add("{\"mac\":");
            j.addStr(mac);
            j.add(",\"name\":");
            j.addStr(s_devices[i].name);
            j.addf(",\"rssi\":%d,\"audio\":%d}", static_cast<int>(s_devices[i].rssi),
                   s_devices[i].audio ? 1 : 0);
        }
    }
    j.add("],\"bonded\":[");
    if (stack_ok) {
        esp_bd_addr_t bonds[8];
        int nb = esp_bt_gap_get_bond_device_num();
        if (nb > 8) nb = 8;
        if (nb > 0 && esp_bt_gap_get_bond_device_list(&nb, bonds) == ESP_OK) {
            for (int i = 0; i < nb; ++i) {
                if (i) j.add(",");
                char mac[18];
                BdaToStr(bonds[i], mac);
                char name[kMaxNameLen] = {};
                LookupDeviceName(bonds[i], name, sizeof(name));
                j.add("{\"mac\":");
                j.addStr(mac);
                j.add(",\"name\":");
                j.addStr(name);
                j.add("}");
            }
        }
    }
    j.add("]}");
    return j.n;
}

}  // namespace

// ---------------------------------------------------------------- 对外 C 接口（配网组件 weak 调用）
static void ScheduleRestart();

extern "C" int bt_audio_status_json(char* buf, int cap) {
    return BuildStatusJson(buf, cap);
}

extern "C" int bt_audio_devices_json(char* buf, int cap) {
    return BuildDevicesJson(buf, cap);
}

extern "C" int bt_audio_set_mode(int mode) {
    if (mode < 0 || mode > 2) return -1;
    if (!s_started.load()) return -1;
    int cur = 0;
    {
        std::lock_guard<std::mutex> lock(s_info_mutex);
        cur = s_info.mode;
        if (cur == mode) return 0;
        s_info.mode = mode;
    }
    {
        Settings st("bt", true);
        st.SetInt("mode", mode);
    }
    // 模式 0 已把蓝牙预留内存归还堆，无法在运行期重新初始化，统一保存后重启生效。
    ESP_LOGW(TAG, "Mode %d -> %d saved, rebooting to apply", cur, mode);
    ScheduleRestart();
    return 0;
}

extern "C" int bt_audio_start_scan(void) {
    if (!s_started.load()) return -1;
    PostEvent(EV_SCAN_START);
    return 0;
}

extern "C" int bt_audio_stop_scan(void) {
    if (!s_started.load()) return -1;
    PostEvent(EV_SCAN_STOP);
    return 0;
}

extern "C" int bt_audio_connect_mac(const char* mac) {
    if (!s_started.load() || !mac) return -1;
    uint8_t bda[6];
    if (!StrToBda(mac, bda)) return -1;
    PostEvent(EV_CONNECT, 0, 0, bda);
    return 0;
}

extern "C" int bt_audio_disconnect(void) {
    if (!s_started.load()) return -1;
    PostEvent(EV_DISCONNECT);
    return 0;
}

extern "C" int bt_audio_remove_bond_mac(const char* mac) {
    if (!s_started.load() || !mac) return -1;
    uint8_t bda[6];
    if (!StrToBda(mac, bda)) return -1;
    PostEvent(EV_REMOVE_BOND, 0, 0, bda);
    return 0;
}

// ---------------------------------------------------------------- 启动入口
static void ScheduleRestart() {
    if (s_restart_scheduled.exchange(true)) return;
    esp_timer_handle_t timer = nullptr;
    esp_timer_create_args_t args = {};
    args.callback = [](void*) { esp_restart(); };
    args.arg = nullptr;
    args.dispatch_method = ESP_TIMER_TASK;
    args.name = "bt_restart";
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_once(timer, 1200 * 1000);
    } else {
        s_restart_scheduled.store(false);
        ESP_LOGE(TAG, "Restart timer create failed");
    }
}

void BtAudioStart() {
    bool expected = false;
    if (!s_started.compare_exchange_strong(expected, true)) return;

    int saved = 0;
    {
        Settings st("bt", false);
        saved = st.GetInt("mode", 0);
    }
    if (saved < 0 || saved > 2) saved = 0;
    {
        std::lock_guard<std::mutex> lock(s_info_mutex);
        s_info.mode = saved;
    }

    if (saved == 0) {
        // 默认关闭蓝牙：不初始化协议栈、不建任务，并把蓝牙控制器/协议栈的静态预留内存
        // （CONFIG_BTDM_RESERVE_DRAM 约 56KB + host BSS）归还给堆。
        // 不释放的话 Wi-Fi 初始化会因内部 DRAM 不足（ESP_ERR_NO_MEM）直接失败。
        // 释放不可逆：之后在配网页开启蓝牙会保存模式并重启，重启后按非 0 模式初始化。
        esp_err_t rel = esp_bt_mem_release(ESP_BT_MODE_BTDM);
        ESP_LOGI(TAG, "BtAudio idle (mode=0), BT mem release: %s, free_heap=%u",
                 esp_err_to_name(rel), (unsigned)esp_get_free_heap_size());
        return;
    }

    s_sink_ring = static_cast<int16_t*>(malloc(kSinkRingSize * sizeof(int16_t)));
    s_src_ring = static_cast<int16_t*>(malloc(kSrcRingSize * sizeof(int16_t)));
    if (!s_sink_ring || !s_src_ring) {
        ESP_LOGE(TAG, "Audio ring alloc failed");
        if (s_sink_ring) { free(s_sink_ring); s_sink_ring = nullptr; }
        if (s_src_ring) { free(s_src_ring); s_src_ring = nullptr; }
        s_started.store(false);
        return;
    }

    AudioCodec::SetOutputHook(AudioOutputHook);

    s_queue = xQueueCreate(16, sizeof(BtEvent));
    if (!s_queue) {
        ESP_LOGE(TAG, "Event queue create failed");
        return;
    }
    xTaskCreate(BtWorkerTask, "bt_mgr", 4096, nullptr, 4, &s_bt_task);
    xTaskCreate(SinkOutputTask, "bt_sink", 4096, nullptr, 5, &s_sink_task);

    s_want_mode.store(saved);
    PostEvent(EV_SET_MODE, static_cast<uint8_t>(saved));
    ESP_LOGI(TAG, "BtAudio started (saved mode=%d, free_heap=%u)", saved,
             (unsigned)esp_get_free_heap_size());
}

// ---------------------------------------------------------------- 纯蓝牙模式
int BtAudioSavedMode() {
    int saved = 0;
    {
        Settings st("bt", false);
        saved = st.GetInt("mode", 0);
    }
    if (saved < 0 || saved > 2) saved = 0;
    return saved;
}

static bool BtNameIsPrintableAscii(const char* s) {
    if (!s || !s[0]) return false;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) {
        if (*p < 0x20 || *p >= 0x7f) return false;
    }
    return true;
}

void BtAudioRunStandalone() {
    const int role = BtAudioSavedMode();
    ESP_LOGW(TAG,
             "Standalone BT mode %d: WiFi/xiaozhi cloud disabled (classic BT ~90KB cannot coexist "
             "with WiFi+cloud+LVGL on 4MB no-PSRAM ESP32). Hold BOOT 3s to return to WiFi mode.",
             role);

    auto& board = Board::GetInstance();   // 构造板级：显示、音频 codec、BtAudioStart()
    if (auto* codec = board.GetAudioCodec()) {
        codec->Start();
        codec->EnableOutput(true);
    }
    (void)board.GetLed();   // 按保存的 LED 亮度点亮指示灯

    // BOOT 键（GPIO0）：长按 3 秒写回 mode 0 并重启，回到小智 WiFi 模式
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << BOOT_BUTTON_GPIO;
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&io);

    Display* display = board.GetDisplay();
    if (display) {
        display->SetupUI();
    }

    const char* role_name = (role == ROLE_SINK) ? "BT Sink" : "BT Src";
    std::string last_status;
    std::string last_msg;
    int64_t press_us = 0;
    int tick = 0;
    while (true) {
        if (gpio_get_level(BOOT_BUTTON_GPIO) == 0) {
            if (press_us == 0) {
                press_us = esp_timer_get_time();
            } else if (esp_timer_get_time() - press_us >= 3000000) {
                ESP_LOGW(TAG, "BOOT held 3s: bt mode -> 0, reboot to WiFi xiaozhi mode");
                {
                    Settings st("bt", true);
                    st.SetInt("mode", 0);
                }
                vTaskDelay(pdMS_TO_TICKS(50));
                esp_restart();
            }
        } else {
            press_us = 0;
        }

        SharedInfo snap;
        {
            std::lock_guard<std::mutex> lock(s_info_mutex);
            snap = s_info;
        }

        std::string status;
        if (!snap.stack_ok || !snap.profile_ready) {
            status = "BT init...";
        } else if (snap.connected) {
            status = snap.audio_started ? std::string(role_name) + " >" : std::string(role_name);
        } else {
            status = role_name;
        }

        std::string msg;
        if (!snap.stack_ok || !snap.profile_ready) {
            msg = "starting...";
        } else if (snap.connected) {
            if (BtNameIsPrintableAscii(snap.peer_name)) {
                msg = snap.peer_name;
            } else if (snap.peer_mac[0]) {
                msg = snap.peer_mac;
            } else {
                msg = "Connected";
            }
        } else {
            switch ((tick / 3) % 3) {
                case 0:
                    msg = BtNameIsPrintableAscii(snap.local_name) ? snap.local_name : "Xiaozhi-BT";
                    break;
                case 1:
                    msg = "Pair & connect";
                    break;
                default:
                    msg = "Hold BOOT 3s";
                    break;
            }
        }

        if (display) {
            if (status != last_status) {
                display->SetStatus(status.c_str());
                last_status = status;
            }
            if (msg != last_msg) {
                display->SetChatMessage("system", msg.c_str());
                last_msg = msg;
            }
        }

        ++tick;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
