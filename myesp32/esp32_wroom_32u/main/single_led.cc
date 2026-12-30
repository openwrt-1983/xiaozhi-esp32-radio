#include "single_led.h"
#include "application.h"
#include <esp_log.h>

#define TAG "SingleLed"

// 设备状态对应的逻辑亮度档位（沿用 8bit 数值，单色 LED 只取 max(R,G,B)）
#define DEFAULT_BRIGHTNESS 4
#define HIGH_BRIGHTNESS 16
#define LOW_BRIGHTNESS 2
#define PREVIEW_BRIGHTNESS 12

#define BLINK_INFINITE -1

// 单色 LED PWM 配置：
// - Aitver C3 板载 LED 为低电平点亮（阳极经电阻接 VCC，GPIO 拉低点亮），
//   output_invert=1 后 duty 越大越亮、0 熄灭。
// - ESP32-WROOM-32U 这块 DevKit 的 D2 LED（GPIO2）实测同样是低电平点亮
//   （阳极经电阻接 3V3、阴极接 GPIO2）：按高电平配置时灯会常亮不闪，改为 output_invert=1。
// - 逻辑档位数值很小（2~16），放大 16 倍后默认档 25%、高亮档 100% 占空比，亮度调节范围明显。
#define LEDC_OUTPUT_INVERT  1
#define LEDC_LS_MODE        LEDC_LOW_SPEED_MODE
#define LEDC_LS_TIMER       LEDC_TIMER_0
#define LEDC_LS_CHANNEL     LEDC_CHANNEL_0
#define LEDC_DUTY_MAX       ((1u << 13) - 1)   // LEDC_TIMER_13_BIT
#define LEVEL_GAIN          16

SingleLed::SingleLed(gpio_num_t gpio) {
    if (gpio == GPIO_NUM_NC) {
        ESP_LOGW(TAG, "SingleLed initialized with GPIO_NUM_NC, LED will not function");
        return;
    }

    ledc_timer_config_t timer = {};
    timer.speed_mode = LEDC_LS_MODE;
    timer.duty_resolution = LEDC_TIMER_13_BIT;
    timer.timer_num = LEDC_LS_TIMER;
    timer.freq_hz = 4000;
    timer.clk_cfg = LEDC_AUTO_CLK;
    ESP_ERROR_CHECK(ledc_timer_config(&timer));

    ledc_channel_config_t channel = {};
    channel.gpio_num = gpio;
    channel.speed_mode = LEDC_LS_MODE;
    channel.channel = LEDC_LS_CHANNEL;
    channel.timer_sel = LEDC_LS_TIMER;
    channel.duty = 0;
    channel.hpoint = 0;
    channel.sleep_mode = LEDC_SLEEP_MODE_NO_ALIVE_NO_PD;
    channel.flags.output_invert = LEDC_OUTPUT_INVERT;   // 本板 D2 LED 实测低电平点亮（GPIO2），invert=1
    ESP_ERROR_CHECK(ledc_channel_config(&channel));
    initialized_ = true;

    esp_timer_create_args_t blink_timer_args = {
        .callback = [](void *arg) {
            auto led = static_cast<SingleLed*>(arg);
            led->OnBlinkTimer();
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "blink_timer",
        .skip_unhandled_events = false,
    };
    ESP_ERROR_CHECK(esp_timer_create(&blink_timer_args, &blink_timer_));

    esp_timer_create_args_t preview_timer_args = {
        .callback = [](void *arg) {
            auto led = static_cast<SingleLed*>(arg);
            led->OnPreviewTimer();
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "led_preview",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&preview_timer_args, &preview_timer_));
}

SingleLed::~SingleLed() {
    if (blink_timer_ != nullptr) {
        esp_timer_stop(blink_timer_);
    }
    if (preview_timer_ != nullptr) {
        esp_timer_stop(preview_timer_);
        esp_timer_delete(preview_timer_);
    }
    if (initialized_) {
        ledc_stop(LEDC_LS_MODE, LEDC_LS_CHANNEL, LEDC_OUTPUT_INVERT);   // 停止 PWM，输出熄灭电平
    }
}

uint32_t SingleLed::DutyForLevelLocked(uint8_t level) const {
    if (level == 0 || brightness_ == 0) {
        return 0;
    }
    uint32_t boosted = static_cast<uint32_t>(level) * LEVEL_GAIN;
    if (boosted > 255) boosted = 255;
    // 有效档位 0..255 = 逻辑档位(放大后) × 全局亮度
    uint32_t eff = (boosted * brightness_ + 127) / 255;
    if (eff == 0) {
        return 0;
    }
    return eff * LEDC_DUTY_MAX / 255;
}

void SingleLed::WriteDutyLocked(uint32_t duty) {
    if (!initialized_) {
        return;
    }
    ledc_set_duty(LEDC_LS_MODE, LEDC_LS_CHANNEL, duty);
    ledc_update_duty(LEDC_LS_MODE, LEDC_LS_CHANNEL);
}

void SingleLed::RefreshPixelLocked() {
    if (!initialized_) {
        return;
    }
    uint8_t level = r_ > g_ ? r_ : g_;
    if (b_ > level) level = b_;
    if (level == 0 && preview_active_) {
        // 空闲状态颜色本来就是 0（LED 原本熄灭），亮度预览期间要用默认蓝色档位；
        // 否则拖动滑块时第二次刷新会把预览直接刷成 0（灯瞬间灭），看起来“调节没效果”。
        level = PREVIEW_BRIGHTNESS;
    }
    WriteDutyLocked(DutyForLevelLocked(level));
    is_lit_ = true;
}

void SingleLed::ClearPixelLocked() {
    if (!initialized_) {
        return;
    }
    WriteDutyLocked(0);
    is_lit_ = false;
}

void SingleLed::CancelPreviewLocked() {
    if (preview_timer_ != nullptr) {
        esp_timer_stop(preview_timer_);
    }
    preview_active_ = false;
}

void SingleLed::OnPreviewTimer() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!preview_active_) {
        return;
    }
    preview_active_ = false;
    // 预览期间设备状态未变化（状态变化会取消预览），熄灭恢复原状
    ClearPixelLocked();
}

void SingleLed::SetBrightness(int brightness, bool preview) {
    if (brightness < 0) brightness = 0;
    if (brightness > 255) brightness = 255;
    if (!initialized_) {
        brightness_ = brightness;
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    ESP_LOGI(TAG, "SetBrightness %d (preview=%d)", brightness, preview ? 1 : 0);
    brightness_ = brightness;

    if (is_lit_ || preview_active_) {
        // 正在点亮/闪烁/预览中：立即按新亮度重刷当前档位
        RefreshPixelLocked();
        return;
    }
    if (blink_timer_ != nullptr && esp_timer_is_active(blink_timer_)) {
        // 闪烁间隙（当前恰好熄灭）：立即显示一帧方便观察亮度变化，闪烁继续
        RefreshPixelLocked();
        return;
    }
    if (!preview) {
        return;
    }
    // 设备空闲时 LED 原本熄灭：拖动亮度时临时点亮 3 秒预览（亮度随滑块实时缩放），之后自动熄灭
    preview_active_ = true;
    RefreshPixelLocked();
    if (preview_timer_ != nullptr) {
        esp_timer_stop(preview_timer_);
        esp_timer_start_once(preview_timer_, 3000 * 1000);
    }
}


void SingleLed::SetColor(uint8_t r, uint8_t g, uint8_t b) {
    r_ = r;
    g_ = g;
    b_ = b;
}

void SingleLed::TurnOn() {
    if (!initialized_) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    esp_timer_stop(blink_timer_);
    CancelPreviewLocked();
    RefreshPixelLocked();
}

void SingleLed::TurnOff() {
    if (!initialized_) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    esp_timer_stop(blink_timer_);
    CancelPreviewLocked();
    ClearPixelLocked();
}

void SingleLed::BlinkOnce() {
    Blink(1, 100);
}

void SingleLed::Blink(int times, int interval_ms) {
    StartBlinkTask(times, interval_ms);
}

void SingleLed::StartContinuousBlink(int interval_ms) {
    StartBlinkTask(BLINK_INFINITE, interval_ms);
}

void SingleLed::StartBlinkTask(int times, int interval_ms) {
    if (!initialized_) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    // 已在持续闪烁且间隔相同：只更新颜色（SetColor 已更新 r/g/b），不重置相位。
    // 监听状态下 VAD 每次变化都会触发 OnStateChanged，重置相位会导致灯看起来卡住不闪。
    if (times == BLINK_INFINITE && blink_counter_ < 0 && blink_interval_ms_ == interval_ms &&
        esp_timer_is_active(blink_timer_)) {
        if (is_lit_) {
            RefreshPixelLocked();
        }
        return;
    }
    esp_timer_stop(blink_timer_);
    CancelPreviewLocked();

    blink_counter_ = times * 2;
    blink_interval_ms_ = interval_ms;
    esp_timer_start_periodic(blink_timer_, interval_ms * 1000);
}

void SingleLed::OnBlinkTimer() {
    std::lock_guard<std::mutex> lock(mutex_);
    blink_counter_--;
    if (blink_counter_ & 1) {
        RefreshPixelLocked();
    } else {
        ClearPixelLocked();

        if (blink_counter_ == 0) {
            esp_timer_stop(blink_timer_);
        }
    }
}


void SingleLed::OnStateChanged() {
    auto& app = Application::GetInstance();
    auto device_state = app.GetDeviceState();
    switch (device_state) {
        case kDeviceStateStarting:
            SetColor(0, 0, DEFAULT_BRIGHTNESS);
            StartContinuousBlink(100);
            break;
        case kDeviceStateWifiConfiguring:
            SetColor(0, 0, DEFAULT_BRIGHTNESS);
            StartContinuousBlink(500);
            break;
        case kDeviceStateIdle:
            // 空载/未唤醒：蓝色慢闪（亮 1 秒、灭 1 秒，约 2 秒闪一次），
            // 与对话时的快速闪烁明显区分
            SetColor(0, 0, LOW_BRIGHTNESS);
            StartContinuousBlink(1000);
            break;
        case kDeviceStateConnecting:
            // 唤醒后连接中：持续闪烁，直到进入下一状态
            SetColor(0, 0, DEFAULT_BRIGHTNESS);
            StartContinuousBlink(300);
            break;
        case kDeviceStateListening:
        case kDeviceStateAudioTesting:
            // 聆听（用户提问）中：持续闪烁；检测到人声时更亮，仍是闪烁不中断
            if (app.IsVoiceDetected()) {
                SetColor(HIGH_BRIGHTNESS, 0, 0);
            } else {
                SetColor(LOW_BRIGHTNESS, 0, 0);
            }
            StartContinuousBlink(300);
            break;
        case kDeviceStateSpeaking:
        case kDeviceStateNotifying:
            // 设备说话/播报中：快速闪烁（间隔 150ms），和空闲慢闪区分
            SetColor(0, DEFAULT_BRIGHTNESS, 0);
            StartContinuousBlink(150);
            break;
        case kDeviceStateUpgrading:
            SetColor(0, DEFAULT_BRIGHTNESS, 0);
            StartContinuousBlink(100);
            break;
        case kDeviceStateActivating:
            SetColor(0, DEFAULT_BRIGHTNESS, 0);
            StartContinuousBlink(500);
            break;
        default:
            ESP_LOGW(TAG, "Unknown led strip event: %d", device_state);
            return;
    }
}
