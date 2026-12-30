#include "wifi_board.h"
#include "codecs/es8311_audio_codec.h"
#include "codecs/dummy_audio_codec.h"
#include "display/oled_display.h"
#include "application.h"
#include "button.h"
#include "radio_player.h"
#include "led/single_led.h"
#include "config.h"
#include "power_save_timer.h"
#include "settings.h"
#include "wifi_configuration_ap.h"

#include <esp_log.h>
#include <esp_wifi.h>
#include <driver/i2c_master.h>
#include <driver/gpio.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_timer.h>

#define TAG "S3SuperMiniBoard"

class S3SuperMiniBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t display_i2c_bus_ = nullptr;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Display* display_ = nullptr;
    Button boot_button_;
    Button key1_button_;  // GPIO4
    Button key2_button_;  // GPIO5
    Button key3_button_;  // GPIO6
    Button key4_button_;  // GPIO7
    PowerSaveTimer* power_save_timer_ = nullptr;
    esp_timer_handle_t screen_off_timer_ = nullptr;
    bool screen_on_ = false;
    uint8_t screen_brightness_ = 220;   // SSD1306 contrast (0x81), 0..255
    static constexpr int kMinBrightness = 0;
    static constexpr int kMaxBrightness = 255;
    static constexpr int kDefaultBrightness = 220;
    bool screen_flip_180_ = false;
    bool wake_on_sleep_ = true;
    int screen_off_minutes_ = 5;
    static constexpr int kMinScreenOffMinutes = 1;
    static constexpr int kMaxScreenOffMinutes = 30;
    static constexpr int kDefaultScreenOffMinutes = 5;

    int64_t ScreenOffTimeoutUs() const {
        return static_cast<int64_t>(screen_off_minutes_) * 60 * 1000000;
    }

    void SetScreenOffMinutes(int minutes) {
        if (minutes < kMinScreenOffMinutes) minutes = kMinScreenOffMinutes;
        if (minutes > kMaxScreenOffMinutes) minutes = kMaxScreenOffMinutes;
        screen_off_minutes_ = minutes;
        if (power_save_timer_) {
            power_save_timer_->SetSleepTimeoutSeconds(minutes * 60);
        }
        if (panel_ && screen_on_ && screen_off_timer_) {
            esp_timer_stop(screen_off_timer_);
            esp_timer_start_once(screen_off_timer_, ScreenOffTimeoutUs());
        }
        if (WifiConfigurationAp::PersistRequested()) {
            Settings settings("display", true);
            settings.SetInt("screen_off_min", screen_off_minutes_);
            ESP_LOGI(TAG, "Screen off time set to %d min", screen_off_minutes_);
        }
    }

    int GetScreenOffMinutes() const { return screen_off_minutes_; }
    int mic_gain_x10_ = 20;
    static constexpr int kMinMicGain = 10;
    static constexpr int kMaxMicGain = 50;
    static constexpr int kDefaultMicGain = 20;
    int led_brightness_ = 255;
    static constexpr int kMinLedBrightness = 0;
    static constexpr int kMaxLedBrightness = 255;
    static constexpr int kDefaultLedBrightness = 255;

    // SSD1306 contrast (0x80/0x81)。外接 1.3" 屏，对比度线性即可
    void ApplyBrightness(uint8_t level) {
        if (panel_io_) {
            esp_lcd_panel_io_tx_param(panel_io_, 0x81, &level, 1);
        }
    }

    void ApplyFlip() {
        if (panel_) {
            esp_lcd_panel_mirror(panel_,
                                 DISPLAY_MIRROR_X != screen_flip_180_,
                                 DISPLAY_MIRROR_Y != screen_flip_180_);
        }
    }

    void SetScreenFlip(bool flip) {
        screen_flip_180_ = flip;
        ApplyFlip();
        Settings settings("display", true);
        settings.SetInt("flip180", screen_flip_180_ ? 1 : 0);
        ESP_LOGI(TAG, "Screen flip 180 = %d", screen_flip_180_ ? 1 : 0);
    }

    int GetScreenFlip() const { return screen_flip_180_ ? 1 : 0; }

    void SetWakeOnSleep(bool on) {
        wake_on_sleep_ = on;
        if (power_save_timer_) {
            power_save_timer_->SetKeepWakeWordInSleep(wake_on_sleep_);
        }
        Settings settings("display", true);
        settings.SetInt("wake_on_sleep", wake_on_sleep_ ? 1 : 0);
        ESP_LOGI(TAG, "Wake on sleep = %d", wake_on_sleep_ ? 1 : 0);
    }

    int GetWakeOnSleep() const { return wake_on_sleep_ ? 1 : 0; }

    void SetScreenBrightness(int value) {
        if (value < kMinBrightness) value = kMinBrightness;
        if (value > kMaxBrightness) value = kMaxBrightness;
        screen_brightness_ = static_cast<uint8_t>(value);
        if (panel_) {
            esp_lcd_panel_disp_on_off(panel_, true);
            screen_on_ = true;
            if (screen_off_timer_) {
                esp_timer_stop(screen_off_timer_);
                esp_timer_start_once(screen_off_timer_, ScreenOffTimeoutUs());
            }
        }
        ApplyBrightness(screen_brightness_);
        if (WifiConfigurationAp::PersistRequested()) {
            Settings settings("display", true);
            settings.SetInt("oled_contrast", screen_brightness_);
            ESP_LOGI(TAG, "Screen brightness set to %u", screen_brightness_);
        }
        if (power_save_timer_) {
            power_save_timer_->WakeUp();
        }
    }

    int GetScreenBrightness() const { return screen_brightness_; }

    void SetMicGain(int gain_x10) {
        if (gain_x10 < kMinMicGain) gain_x10 = kMinMicGain;
        if (gain_x10 > kMaxMicGain) gain_x10 = kMaxMicGain;
        mic_gain_x10_ = gain_x10;
        if (auto* codec = GetAudioCodec()) {
            // ES8311 的 SetInputGain 单位是 dB（0/6/12/18/24/30/36/42 档），
            // 网页拉条 1.0x~5.0x 映射到 15~75dB，默认 2.0x = 30dB（esp_codec_dev 推荐值）
            codec->SetInputGain(mic_gain_x10_ * 1.5f);
        }
        if (WifiConfigurationAp::PersistRequested()) {
            Settings settings("audio", true);
            settings.SetInt("input_gain_x10", mic_gain_x10_);
            ESP_LOGI(TAG, "Mic gain set to %.1fx", mic_gain_x10_ / 10.0f);
        }
    }

    int GetMicGain() const { return mic_gain_x10_; }

    void SetLedBrightness(int value) {
        if (value < kMinLedBrightness) value = kMinLedBrightness;
        if (value > kMaxLedBrightness) value = kMaxLedBrightness;
        led_brightness_ = value;
        if (auto* led = static_cast<SingleLed*>(GetLed())) {
            led->SetBrightness(led_brightness_, true);
        }
        if (WifiConfigurationAp::PersistRequested()) {
            Settings settings("display", true);
            settings.SetInt("led_brightness", led_brightness_);
            ESP_LOGI(TAG, "LED brightness set to %d", led_brightness_);
        }
    }

    int GetLedBrightness() const { return led_brightness_; }

    void InitializeI2c() {
        // OLED I2C：丝印 1=SCL 2=SDA
        // 【12-27 修复】总线复位序列必须放在建总线之前：原来放在建总线之后，
        // gpio_config 会把 SCL/SDA 从 I2C 外设抢回普通 GPIO，此后所有真正的
        // I2C 传输都发不到总线上——屏幕永远不亮。拔掉功放板后外部上拉没了，
        // 先用内部上拉 + 9 个时钟脉冲释放总线，再交给 I2C 驱动接管。
        {
            gpio_config_t io_conf = {};
            io_conf.pin_bit_mask = (1ULL << DISPLAY_I2C_SCL_PIN) | (1ULL << DISPLAY_I2C_SDA_PIN);
            io_conf.mode = GPIO_MODE_INPUT_OUTPUT;
            io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
            io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
            io_conf.intr_type = GPIO_INTR_DISABLE;
            gpio_config(&io_conf);

            gpio_set_level(DISPLAY_I2C_SDA_PIN, 1);
            vTaskDelay(pdMS_TO_TICKS(1));

            for (int i = 0; i < 9; i++) {
                gpio_set_level(DISPLAY_I2C_SCL_PIN, 0);
                vTaskDelay(pdMS_TO_TICKS(1));
                gpio_set_level(DISPLAY_I2C_SCL_PIN, 1);
                vTaskDelay(pdMS_TO_TICKS(1));
            }

            gpio_set_level(DISPLAY_I2C_SCL_PIN, 1);
            vTaskDelay(pdMS_TO_TICKS(1));

            if (gpio_get_level(DISPLAY_I2C_SDA_PIN) == 1) {
                ESP_LOGI(TAG, "I2C bus released (SDA high)");
            } else {
                ESP_LOGW(TAG, "I2C bus still held low by a device");
            }
        }

        i2c_master_bus_config_t i2c_bus_cfg = {};
        i2c_bus_cfg.i2c_port = I2C_NUM_0;
        i2c_bus_cfg.sda_io_num = DISPLAY_I2C_SDA_PIN;
        i2c_bus_cfg.scl_io_num = DISPLAY_I2C_SCL_PIN;
        i2c_bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
        i2c_bus_cfg.glitch_ignore_cnt = 7;
        i2c_bus_cfg.intr_priority = 0;
        i2c_bus_cfg.trans_queue_depth = 0;
        i2c_bus_cfg.flags.enable_internal_pullup = 1;  // 功放板拿掉后无外部上拉，靠内部上拉
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &display_i2c_bus_));
    }

    void InitializeSsd1306Display() {
        esp_lcd_panel_io_i2c_config_t io_config = {};
        io_config.dev_addr = 0x3C;
        // 【12-27】功放板（ES8311 模块）板载外部上拉，拔掉后 I2C 只剩
        // 内部弱上拉（约 45kΩ），400kHz/100kHz 下总线上升沿跟不上、OLED 通信失败。
        // 降到 50kHz（无外部上拉时的最后一档），屏幕与功放板任一单独在位都能工作。
        // 加外部上拉（SDA/SCL 各接 4.7k~10kΩ 到 3.3V）后可改回 400kHz。
        io_config.scl_speed_hz = 50 * 1000;
        io_config.control_phase_bytes = 1;
        io_config.dc_bit_offset = 6;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        io_config.on_color_trans_done = nullptr;
        io_config.user_ctx = nullptr;
        io_config.flags.dc_low_on_data = 0;
        io_config.flags.disable_control_phase = 0;

        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(display_i2c_bus_, &io_config, &panel_io_));

        ESP_LOGI(TAG, "Install SSD1306 driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.bits_per_pixel = 1;

        esp_lcd_panel_ssd1306_config_t ssd1306_config = {
            .height = static_cast<uint8_t>(DISPLAY_HEIGHT),
        };
        panel_config.vendor_config = &ssd1306_config;

        ESP_ERROR_CHECK(esp_lcd_new_panel_ssd1306(panel_io_, &panel_config, &panel_));
        ESP_LOGI(TAG, "SSD1306 driver installed");

        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        bool display_ok = false;
        for (int retry = 0; retry < 3; retry++) {
            if (esp_lcd_panel_init(panel_) == ESP_OK) {
                display_ok = true;
                break;
            }
            ESP_LOGW(TAG, "Display init failed, retry %d/3", retry + 1);
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        if (!display_ok) {
            ESP_LOGE(TAG, "Failed to initialize display after 3 retries");
            display_ = new NoDisplay();
            return;
        }

        ESP_ERROR_CHECK(esp_lcd_panel_set_gap(panel_, DISPLAY_COLUMN_OFFSET, 0));

        ESP_LOGI(TAG, "Turning display on");
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));

        {
            Settings settings("display", false);
            int saved = settings.GetInt("oled_contrast", kDefaultBrightness);
            if (saved < kMinBrightness || saved > kMaxBrightness) {
                saved = kDefaultBrightness;
            }
            screen_brightness_ = static_cast<uint8_t>(saved);
        }
        ApplyBrightness(screen_brightness_);

        {
            Settings settings("display", false);
            screen_flip_180_ = settings.GetInt("flip180", 0) != 0;
            int saved_min = settings.GetInt("screen_off_min", kDefaultScreenOffMinutes);
            if (saved_min < kMinScreenOffMinutes || saved_min > kMaxScreenOffMinutes) {
                saved_min = kDefaultScreenOffMinutes;
            }
            screen_off_minutes_ = saved_min;
        }

        display_ = new OledDisplay(panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        ApplyFlip();

        esp_timer_create_args_t screen_off_args = {};
        screen_off_args.callback = [](void* arg) {
            auto* self = static_cast<S3SuperMiniBoard*>(arg);
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() != kDeviceStateIdle) {
                ESP_LOGI(TAG, "Screen off deferred while device state=%s",
                         DeviceStateMachine::GetStateName(app.GetDeviceState()));
                if (self->screen_off_timer_) {
                    esp_timer_start_once(self->screen_off_timer_, self->ScreenOffTimeoutUs());
                }
                return;
            }
            if (self->panel_) {
                esp_lcd_panel_disp_on_off(self->panel_, false);
                self->screen_on_ = false;
                ESP_LOGI(TAG, "Screen off (%d min anti-burn-in)", self->screen_off_minutes_);
            }
            if (auto* led = static_cast<SingleLed*>(Board::GetInstance().GetLed())) {
                led->SetColor(0, 0, 2);
                led->StartContinuousBlink(1000);
            }
        };
        screen_off_args.arg = this;
        screen_off_args.name = "screen_off";
        ESP_ERROR_CHECK(esp_timer_create(&screen_off_args, &screen_off_timer_));
        esp_timer_start_once(screen_off_timer_, ScreenOffTimeoutUs());
        screen_on_ = true;
    }

    void KeepScreenAlive() override {
        if (!panel_) return;
        if (power_save_timer_) {
            power_save_timer_->WakeUp();
        }
        if (display_) {
            display_->SetPowerSaveMode(false);
        }
        screen_on_ = true;
        esp_timer_stop(screen_off_timer_);
        esp_lcd_panel_disp_on_off(panel_, true);
        esp_timer_start_once(screen_off_timer_, ScreenOffTimeoutUs());
    }

    void InitializePowerSaveTimer() {
        {
            Settings settings("display", false);
            wake_on_sleep_ = settings.GetInt("wake_on_sleep", 1) != 0;
        }
        power_save_timer_ = new PowerSaveTimer(160, screen_off_minutes_ * 60);
        power_save_timer_->SetSleepTimeoutSeconds(-1);  // WiFi 不休眠：永不进入睡眠模式
        power_save_timer_->SetKeepWakeWordInSleep(wake_on_sleep_);
        power_save_timer_->OnEnterSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(true);
            if (panel_) {
                esp_lcd_panel_disp_on_off(panel_, false);
                screen_on_ = false;
            }
            if (screen_off_timer_) {
                esp_timer_stop(screen_off_timer_);
            }
        });
        power_save_timer_->OnExitSleepMode([this]() {
            if (panel_) {
                esp_lcd_panel_disp_on_off(panel_, true);
                screen_on_ = true;
            }
            GetDisplay()->SetPowerSaveMode(false);
            if (screen_off_timer_) {
                esp_timer_stop(screen_off_timer_);
                esp_timer_start_once(screen_off_timer_, ScreenOffTimeoutUs());
            }
        });
        power_save_timer_->SetEnabled(false);  // WiFi 不休眠：禁用省电定时器
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            KeepScreenAlive();
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
        boot_button_.OnPressDown([this]() {
            if (power_save_timer_) {
                power_save_timer_->WakeUp();
            }
        });

        // 外接 4 键（丝印 GPIO4/5/6/7，低电平有效），点击均先唤醒屏幕
        auto wake = [this]() { KeepScreenAlive(); };

        // K1(GPIO4)：电台播放/暂停（仅电台模式下生效）
        key1_button_.OnClick([this, wake]() {
            wake();
            auto& app = Application::GetInstance();
            if (!app.IsRadioMode()) return;
            auto& player = RadioPlayer::GetInstance();
            if (player.IsPaused()) player.Resume();
            else player.Pause();
        });

        // K2(GPIO5)：切换 小智 ↔ 网络电台
        key2_button_.OnClick([this, wake]() {
            wake();
            auto& app = Application::GetInstance();
            app.SetRadioMode(!app.IsRadioMode());
        });

        // K3(GPIO6)：停止电台播放（仅电台模式下生效）
        key3_button_.OnClick([this, wake]() {
            wake();
            if (Application::GetInstance().IsRadioMode()) {
                RadioPlayer::GetInstance().Stop();
            }
        });

        // K4(GPIO7)：小智语音对话（电台模式下先退回小智，避免协议未连接时触发）
        key4_button_.OnClick([this, wake]() {
            wake();
            auto& app = Application::GetInstance();
            if (app.IsRadioMode()) {
                app.SetRadioMode(false);
                return;
            }
            app.ToggleChatState();
        });
    }

public:
    S3SuperMiniBoard()
        : boot_button_(BOOT_BUTTON_GPIO),
          key1_button_(KEY1_GPIO),
          key2_button_(KEY2_GPIO),
          key3_button_(KEY3_GPIO),
          key4_button_(KEY4_GPIO) {
        InitializeI2c();
        InitializeSsd1306Display();
        InitializeButtons();
        InitializePowerSaveTimer();
        WifiConfigurationAp::SetScreenBrightnessCallbacks(
            [this](int value) { SetScreenBrightness(value); },
            [this]() { return GetScreenBrightness(); });
        WifiConfigurationAp::SetScreenFlipCallbacks(
            [this](int value) { SetScreenFlip(value != 0); },
            [this]() { return GetScreenFlip(); });
        WifiConfigurationAp::SetWakeOnSleepCallbacks(
            [this](int value) { SetWakeOnSleep(value != 0); },
            [this]() { return GetWakeOnSleep(); });
        WifiConfigurationAp::SetScreenOffMinutesCallbacks(
            [this](int value) { SetScreenOffMinutes(value); },
            [this]() { return GetScreenOffMinutes(); });
        WifiConfigurationAp::SetModeCallbacks(
            [](int radio) { Application::GetInstance().SetRadioMode(radio != 0); },
            []() -> int { return Application::GetInstance().IsRadioMode() ? 1 : 0; });
        {
            Settings settings("audio", false);
            int saved = settings.GetInt("input_gain_x10", kDefaultMicGain);
            if (saved < kMinMicGain || saved > kMaxMicGain) {
                saved = kDefaultMicGain;
            }
            mic_gain_x10_ = saved;
        }
        WifiConfigurationAp::SetMicGainCallbacks(
            [this](int value) { SetMicGain(value); },
            [this]() { return GetMicGain(); });
        {
            Settings settings("display", false);
            int saved = settings.GetInt("led_brightness", kDefaultLedBrightness);
            if (saved < kMinLedBrightness || saved > kMaxLedBrightness) {
                saved = kDefaultLedBrightness;
            }
            led_brightness_ = saved;
        }
        WifiConfigurationAp::SetLedBrightnessCallbacks(
            [this](int value) { SetLedBrightness(value); },
            [this]() { return GetLedBrightness(); });
        WifiConfigurationAp::SetVolumeCallbacks(
            [this](int value) {
                if (auto* codec = GetAudioCodec()) {
                    if (WifiConfigurationAp::PersistRequested()) {
                        codec->SetOutputVolume(value);
                    } else {
                        codec->SetOutputVolumeLive(value);
                    }
                }
            },
            [this]() -> int {
                auto* codec = GetAudioCodec();
                return codec ? codec->output_volume() : 70;
            });
        WifiConfigurationAp::SetDeviceStateGetter([]() -> std::string {
            return std::string(DeviceStateMachine::GetStateName(
                Application::GetInstance().GetDeviceState()));
        });
        WifiConfigurationAp::SetScreenCaptureCallback(
            [](std::string& jpeg) -> bool {
                auto& board = static_cast<S3SuperMiniBoard&>(Board::GetInstance());
                board.KeepScreenAlive();
                auto* display = board.GetDisplay();
                if (display == nullptr) {
                    return false;
                }
                return display->SnapshotToJpeg(jpeg, 80);
            });
    }

    virtual Led* GetLed() override {
        static SingleLed led(BUILTIN_LED_GPIO);
        static bool brightness_applied = false;
        if (!brightness_applied) {
            led.SetBrightness(led_brightness_, false);
            brightness_applied = true;
        }
        return &led;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual AudioCodec* GetAudioCodec() override {
        // ES8311 + NS4150B 音频模块：经 I2C(OLED 共用总线 GPIO1=SCL/GPIO2=SDA) 配置 ES8311，
        // 才能打开麦克风 ADC 与功放；纯 I2S 直通(NoAudioCodecDuplex)不会初始化 codec，麦克风无数据。
        // 丝印引脚：MCLK=8 SCLK=9 DOUT=10 LRCK=11 DIN=12
        // 【12-27 修复】拔掉功放板（ES8311 模块）时 I2C 上没有 0x18 器件：
        // Es8311AudioCodec 构造函数里的写寄存器走 ESP_ERROR_CHECK → abort → 反复重启，
        // 表现为插电/按重启后屏幕只“闪一下”就黑屏（独立显示不可用）。
        // 先 probe 再决定：有 ES8311 用真 codec；没有则退回 DummyAudioCodec（无声，
        // 但显示、按键、配网、UI 都能正常运行）。
        static Es8311AudioCodec* es8311_codec = nullptr;
        static DummyAudioCodec* dummy_codec = nullptr;
        if (es8311_codec == nullptr && dummy_codec == nullptr) {
            const uint8_t addr_7bit = static_cast<uint8_t>(AUDIO_CODEC_ES8311_ADDR >> 1);
            esp_err_t probe_ret = i2c_master_probe(display_i2c_bus_, addr_7bit, 100);
            if (probe_ret == ESP_OK) {
                ESP_LOGI(TAG, "ES8311 detected on I2C 0x%02x, audio enabled", addr_7bit);
                es8311_codec = new Es8311AudioCodec(display_i2c_bus_, I2C_NUM_0,
                    AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
                    AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK,
                    AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_DIN,
                    AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8311_ADDR, true);
                es8311_codec->SetInputGain(mic_gain_x10_ * 1.5f);  // 默认 2.0x → 30dB
            } else {
                ESP_LOGW(TAG, "ES8311 not found on I2C 0x%02x (%s) - audio module unplugged, "
                              "running in display-only mode (audio disabled)",
                         addr_7bit, esp_err_to_name(probe_ret));
                dummy_codec = new DummyAudioCodec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE);
            }
        }
        if (es8311_codec != nullptr) {
            return es8311_codec;
        }
        return dummy_codec;
    }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level != PowerSaveLevel::LOW_POWER) {
            if (power_save_timer_) {
                power_save_timer_->WakeUp();
            }
        }
        WifiBoard::SetPowerSaveLevel(level);
        esp_wifi_set_ps(WIFI_PS_NONE);
    }
};

DECLARE_BOARD(S3SuperMiniBoard);
