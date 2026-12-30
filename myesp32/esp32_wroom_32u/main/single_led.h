#ifndef _SINGLE_LED_H_
#define _SINGLE_LED_H_

#include "led/led.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <driver/gpio.h>
#include <driver/ledc.h>
#include <esp_timer.h>
#include <atomic>
#include <mutex>

// 板载单色 LED 驱动（LEDC PWM 调光，支持亮度缩放与闪烁）：
// Aitver C3 为 GPIO8 低电平点亮；ESP32-WROOM-32U DevKit 为 GPIO2 高电平点亮。
class SingleLed : public Led {
public:
    SingleLed(gpio_num_t gpio);
    virtual ~SingleLed();

    void OnStateChanged() override;

    // 板子直接驱动（熄屏呼吸 / 唤醒闪烁）
    void SetColor(uint8_t r, uint8_t g, uint8_t b);
    void Blink(int times, int interval_ms);
    void StartContinuousBlink(int interval_ms);

    // 全局亮度（0..255；255 = 原亮度，0 = 完全熄灭）
    // preview=true 时若 LED 当前处于熄灭状态，会临时点亮 1.5 秒用于观看调节效果
    void SetBrightness(int brightness, bool preview = false);
    int GetBrightness() const { return brightness_; }

private:
    std::mutex mutex_;
    bool initialized_ = false;
    uint8_t r_ = 0, g_ = 0, b_ = 0;
    int blink_counter_ = 0;
    int blink_interval_ms_ = 0;
    esp_timer_handle_t blink_timer_ = nullptr;
    uint8_t brightness_ = 255;
    bool is_lit_ = false;
    bool preview_active_ = false;
    esp_timer_handle_t preview_timer_ = nullptr;

    uint32_t DutyForLevelLocked(uint8_t level) const;
    void WriteDutyLocked(uint32_t duty);
    void RefreshPixelLocked();
    void ClearPixelLocked();
    void CancelPreviewLocked();
    void OnPreviewTimer();

    void StartBlinkTask(int times, int interval_ms);
    void OnBlinkTimer();

    void BlinkOnce();
    void TurnOn();
    void TurnOff();
};

#endif // _SINGLE_LED_H_
