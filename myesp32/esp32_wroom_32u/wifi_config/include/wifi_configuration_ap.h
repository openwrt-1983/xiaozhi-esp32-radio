#ifndef _WIFI_CONFIGURATION_AP_H_
#define _WIFI_CONFIGURATION_AP_H_

#include <cstddef>
#include <string>
#include <vector>
#include <mutex>
#include <memory>
#include <functional>
#include <atomic>

#include <esp_http_server.h>
#include <esp_event.h>
#include <esp_timer.h>
#include <esp_netif.h>
#include <esp_wifi_types_generic.h>

#include "dns_server.h"
#include "wifi_config_group.h"
#include "sdkconfig.h"

/**
 * WifiConfigurationAp - WiFi configuration access point
 * 
 * Creates a WiFi hotspot with a captive portal for configuring WiFi credentials.
 * Note: WiFi driver must be initialized before using this class.
 */
class WifiConfigurationAp {
public:
    WifiConfigurationAp();
    ~WifiConfigurationAp();

    // Delete copy constructor and assignment operator
    WifiConfigurationAp(const WifiConfigurationAp&) = delete;
    WifiConfigurationAp& operator=(const WifiConfigurationAp&) = delete;

    void SetSsidPrefix(const std::string &&ssid_prefix);
    void SetSsidPrefix(const std::string &ssid_prefix);
    void SetLanguage(const std::string &&language);
    void SetLanguage(const std::string &language);
    void SetAdvancedGroups(const std::vector<wifi_config::Group>& groups);
    void Start();
    void Stop();
    // 仅启动配网 Web 服务（不开热点），用于 STA 联网后通过局域网 IP 访问
    void EnsurePortal();
    bool IsPortalRunning() const { return server_ != nullptr; }
    // 停止/重启配网 Web 服务：WiFi 模式切换或 netif 重建前后必须重建监听套接字，
    // 否则旧的监听套接字留在已销毁的 AP netif 上，STA 拿 IP 后配网页打不开。
    void StopPortal();
    void RestartPortal();
#if !CONFIG_IDF_TARGET_ESP32P4
    void StartSmartConfig();
#endif
    bool ConnectToWifi(const std::string &ssid, const std::string &password);
    void Save(const std::string &ssid, const std::string &password);
    std::vector<wifi_ap_record_t> GetAccessPoints();
    std::string GetSsid();
    std::string GetWebServerUrl();

    /**
     * Set callback for when exit is requested from config mode
     * This is called when user requests to exit config mode (e.g., via /exit endpoint)
     */
    void OnExitRequested(std::function<void()> callback);

    /**
     * Register a callback that fills `jpeg` with a JPEG screenshot of the
     * active display and returns true on success. Registered by the board so
     * this component stays independent of main/ and LVGL.
     */
    static void SetScreenCaptureCallback(std::function<bool(std::string&)> callback);

    // 网络电台播放回调，由 Application 注册；网页接口只负责转发。
    static void SetRadioPlayCallback(std::function<void(const std::string&, const std::string&)> callback);
    static void SetRadioControlCallback(std::function<void(const std::string&)> callback);

    /**
     * Register callbacks to read/apply the display brightness (0..255) for the
     * Web debug tab. Registered by the board.
     */
    static void SetScreenBrightnessCallbacks(std::function<void(int)> setter,
                                             std::function<int()> getter);

    /**
     * Register callbacks to read/apply the microphone input gain (x10, e.g.
     * 20 = 2.0x) for the Web debug tab. Registered by the board.
     */
    static void SetMicGainCallbacks(std::function<void(int)> setter,
                                    std::function<int()> getter);

    /**
     * Register callbacks to read/apply the 180-degree display flip (0/1) for
     * the Web debug tab. Registered by the board.
     */
    static void SetScreenFlipCallbacks(std::function<void(int)> setter,
                                       std::function<int()> getter);

    /**
     * Register callbacks to read/apply "keep wake word after screen off"
     * (0/1) for the Web debug tab. Registered by the board.
     */
    static void SetWakeOnSleepCallbacks(std::function<void(int)> setter,
                                         std::function<int()> getter);

    /**
     * Register callbacks to read/apply the Hermite cubic resampler switch
     * (0/1, default off) for the Web debug tab. Enables cubic interpolation
     * for 44.1k->16k resampling (fixes the "trembling" linear-interp sound).
     * Persisted; takes effect after reboot. Registered by the board.
     */
    static void SetAudioResampleCallbacks(std::function<void(int)> setter,
                                         std::function<int()> getter);

    /**
     * Register callbacks for the heap-trace debug hook (RTC toggle, not persisted
     * to NVS / config files) and the /heap report:
     *   setter(int 0|1) -> htRtcSet + htSetEnabled
     *   getter()        -> htRtcOn() ? 1 : 0
     *   report(buf,cap) -> htReport() bytes written
     * Registered by main.cc early in app_main().
     */
    static void SetHeapTraceCallbacks(std::function<void(int)> setter,
                                      std::function<int()> getter,
                                      std::function<size_t(char*, size_t)> report);

    /**
     * Register callbacks to read/apply the screen-off timeout in minutes
     * (1..30, default 5) for the Web debug tab. Registered by the board.
     */
    static void SetScreenOffMinutesCallbacks(std::function<void(int)> setter,
                                             std::function<int()> getter);

    /**
     * Register callbacks to switch runtime mode for the Web "网络播放 / 小智"
     * radio buttons: 0 = 小智（默认，每次开机都是它）, 1 = 网络播放（停小智后台）.
     * Not persisted to NVS and not part of the exported config file.
     */
    static void SetModeCallbacks(std::function<void(int)> setter,
                                 std::function<int()> getter);

    /**
     * Register callbacks to read/apply the onboard LED brightness (0..255)
     * for the Web debug tab. Registered by the board.
     */
    static void SetLedBrightnessCallbacks(std::function<void(int)> setter,
                                          std::function<int()> getter);

    /**
     * Register callbacks to read/apply the speaker output volume (0..100,
     * dB-based linear scale: 0 mute, 100 = 0 dB full scale) for the Web UI.
     */
    static void SetVolumeCallbacks(std::function<void(int)> setter,
                                   std::function<int()> getter);

    /**
     * Register a callback returning the current device state name (e.g.
     * "idle", "listening", "speaking") for the Web status page. Registered
     * by the board.
     */
    static void SetDeviceStateGetter(std::function<std::string()> getter);

    /**
     * True while a Web slider request should persist to NVS. Drag events send
     * {"persist":0} so live updates skip the slow flash write; the final
     * release sends {"persist":1}. Defaults to true (backward compatible).
     */
    static bool PersistRequested();

    /**
     * Start capturing ESP_LOG output into a small RAM ring buffer, served as
     * the Web debug "runtime logs" page (/logs and /logs/text). Idempotent.
     */
    static void InitLogCapture();

    /**
     * 【xg41】Periodically log diagnostics to the serial log (called every 10s
     * by application.cc): CPU usage, internal free/largest heap, and CPU
     * temperature (built-in sensor lazily installed once on first call, so
     * temperature is always shown without visiting /status). Traffic speed is
     * reported only after /status has armed the netif hooks. Unrelated to the
     * opt-in heap_trace hook.
     */
    static void LogDiagnostics();

private:
    static std::function<void(const std::string&, const std::string&)> radio_play_callback_;
    static std::function<void(const std::string&)> radio_control_callback_;

    std::mutex mutex_;
    std::unique_ptr<DnsServer> dns_server_;
    httpd_handle_t server_ = NULL;
    EventGroupHandle_t event_group_;
    std::string ssid_prefix_;
    std::string language_;
    esp_event_handler_instance_t instance_any_id_;
    esp_event_handler_instance_t instance_got_ip_;
    bool is_connecting_ = false;
    esp_netif_t* ap_netif_ = nullptr;
    std::vector<wifi_ap_record_t> ap_records_;
    uint8_t last_connected_channel_ = 0;

    int8_t max_tx_power_ = 0;
    bool remember_bssid_ = false;
    std::vector<wifi_config::Group> advanced_groups_;

    void BuildAdvancedGroups();
    esp_err_t GetAdvancedConfig(httpd_req_t* req);
    esp_err_t SaveAdvancedConfig(httpd_req_t* req);

    // Callbacks
    std::function<void()> on_exit_requested_;
    static std::function<bool(std::string&)> screen_capture_callback_;
    static std::function<void(int)> screen_brightness_setter_;
    static std::function<int()> screen_brightness_getter_;
    static std::function<void(int)> mic_gain_setter_;
    static std::function<int()> mic_gain_getter_;
    static std::function<void(int)> screen_flip_setter_;
    static std::function<int()> screen_flip_getter_;
    static std::function<void(int)> wake_on_sleep_setter_;
    static std::function<int()> wake_on_sleep_getter_;
    static std::function<void(int)> audio_resample_setter_;
    static std::function<int()> audio_resample_getter_;
    static std::function<void(int)> heap_trace_setter_;
    static std::function<int()> heap_trace_getter_;
    static std::function<size_t(char*, size_t)> heap_trace_report_;
    static std::function<void(int)> screen_off_min_setter_;
    static std::function<int()> screen_off_min_getter_;
    static std::function<void(int)> mode_setter_;
    static std::function<int()> mode_getter_;
    static std::function<void(int)> led_brightness_setter_;
    static std::function<int()> led_brightness_getter_;
    static std::function<void(int)> volume_setter_;
    static std::function<int()> volume_getter_;
    static std::function<std::string()> device_state_getter_;
    // 多个 httpd socket 并发写（拖动中松手可能同时到达），用 atomic 避免竞态覆盖
    static std::atomic<bool> persist_requested_;

    void StartAccessPoint();
    // 【xg11】max_open_sockets：AP 配网模式 8（抗笔记本/NCSI 并发连接），STA 模式 4（省 socket）
    void StartWebServer(uint8_t max_open_sockets = 4);
    void RegisterEventHandlers();

    // Event handlers
    static void WifiEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data);
    static void IpEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data);
#if !CONFIG_IDF_TARGET_ESP32P4
    static void SmartConfigEventHandler(void* arg, esp_event_base_t event_base, 
                                      int32_t event_id, void* event_data);
    esp_event_handler_instance_t sc_event_instance_ = nullptr;
#endif
};

#endif // _WIFI_CONFIGURATION_AP_H_
