#pragma once

#include <functional>

#include <esp_pm.h>
#include <esp_timer.h>

class PowerSaveTimer {
public:
    PowerSaveTimer(int cpu_max_freq, int seconds_to_sleep = 20, int seconds_to_shutdown = -1);
    ~PowerSaveTimer();

    // A disabled-to-enabled transition starts a fresh idle cycle. Re-enabling an
    // already enabled timer leaves the current countdown and request unchanged.
    void SetEnabled(bool enabled);
    void OnEnterSleepMode(std::function<void()> callback);
    void OnExitSleepMode(std::function<void()> callback);
    // Called at most once per idle cycle, on the esp_timer task. WakeUp(), a
    // disabled-to-enabled transition, or activity resetting the countdown before
    // sleep mode rearms the request. A callback that declines a request must own
    // any retry or explicitly start a new idle cycle; returning does not retry.
    void OnShutdownRequest(std::function<void()> callback);
    // Reset the idle countdown and shutdown request, and exit sleep mode if active.
    void WakeUp();

    // 运行时覆盖熄屏/休眠超时（秒）：Web 调试页“息屏时间”设置调用，
    // 覆盖 NVS wifi/sleep_dim_min 与构造默认值，并重置空闲计时。
    void SetSleepTimeoutSeconds(int seconds);

    // 睡眠时是否保持麦克风输入和唤醒词检测：
    //   true  = 熄屏后仍可语音唤醒（唤醒后自动亮屏），但待机耗电更高；
    //   false = 原省电行为：睡眠时关闭 WakeNet/麦克风并进入 light sleep，仅按键可唤醒。
    void SetKeepWakeWordInSleep(bool keep);

private:
    void PowerSaveCheck();
    void ApplySettings();
    void ExitSleepMode();

    esp_timer_handle_t power_save_timer_ = nullptr;
    bool enabled_ = false;
    bool in_sleep_mode_ = false;
    bool is_wake_word_running_ = false;
    bool keep_wake_word_in_sleep_ = false;
    bool audio_paused_ = false;
    bool shutdown_requested_ = false;
    int ticks_ = 0;
    int cpu_max_freq_;
    int default_seconds_to_sleep_;
    int default_seconds_to_shutdown_;
    int seconds_to_sleep_;
    int seconds_to_shutdown_;
    int sleep_override_seconds_ = -1;

    std::function<void()> on_enter_sleep_mode_;
    std::function<void()> on_exit_sleep_mode_;
    std::function<void()> on_shutdown_request_;
};
