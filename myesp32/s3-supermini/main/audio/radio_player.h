#ifndef RADIO_PLAYER_H
#define RADIO_PLAYER_H

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

// 网络电台调度器：格式检测 + 任务管理 + 共享输出（音量/下混/重采样/I2S）。
// 解码逻辑在各格式模块（m3u8_player / mp3_player / m4a_player），互不干扰。
class RadioPlayer {
public:
    static RadioPlayer& GetInstance();

    void Play(const std::string& name, const std::string& url);
    void Pause();
    void Resume();
    void Stop();
    bool IsPaused() const { return paused_.load(); }
    bool IsStopped(unsigned generation) const;

    // 供各格式模块调用的停止检查
    bool CheckStopped(unsigned generation) const;

private:
    RadioPlayer();
    void Run(unsigned generation, const std::string& name, std::string url);

    std::mutex mutex_;
    std::condition_variable cv_;
    std::atomic<bool> paused_{false};
    std::atomic<unsigned> generation_{0};
    TaskHandle_t active_task_ = nullptr;          // 当前 radio_play 任务句柄
    SemaphoreHandle_t task_exited_sem_ = nullptr; // 旧任务释放完资源后置位，供切流等待
};

// 全局停止检查函数（供模块调用）
bool RadioPlayer_IsStopped(unsigned generation);

#endif
