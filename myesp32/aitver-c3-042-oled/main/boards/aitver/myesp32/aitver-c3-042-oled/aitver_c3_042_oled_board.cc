#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/oled_display.h"
#include "application.h"
#include "button.h"
#include "led/single_led.h"
#include "config.h"
#include "power_save_timer.h"
#include "settings.h"
#include "wifi_configuration_ap.h"

#include <esp_log.h>
#include <esp_wifi.h>
#include <driver/i2c_master.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_timer.h>

#define TAG "AitverC3Board"

class AitverC3Board : public WifiBoard {
private:
    i2c_master_bus_handle_t display_i2c_bus_ = nullptr;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Display* display_ = nullptr;
    Button boot_button_;
    PowerSaveTimer* power_save_timer_ = nullptr;
    esp_timer_handle_t screen_off_timer_ = nullptr;
    bool screen_on_ = false;
    uint8_t screen_brightness_ = 150;   // SSD1306 contrast (0x81), 0..255
    static constexpr int kMinBrightness = 0;
    static constexpr int kMaxBrightness = 255;
    static constexpr int kDefaultBrightness = 220;   // gamma 映射后的默认值，约等于原来的 150
    bool screen_flip_180_ = false;   // 显示屏 180° 反转（SSD1306 0xA0/0xA1 + 0xC0/0xC8）
    // 熄屏/休眠后是否继续保持麦克风与唤醒词检测（true=熄屏后照样能语音唤醒，耗电多一些；默认开）
    bool wake_on_sleep_ = true;
    // 息屏时间（分钟，1..30，默认 5），Web 调试页可调；同时驱动屏幕熄屏定时与省电定时器的休眠超时
    int screen_off_minutes_ = 5;
    static constexpr int kMinScreenOffMinutes = 1;
    static constexpr int kMaxScreenOffMinutes = 30;
    static constexpr int kDefaultScreenOffMinutes = 5;

    int64_t ScreenOffTimeoutUs() const {
        return static_cast<int64_t>(screen_off_minutes_) * 60 * 1000000;
    }

    // 实时切换并持久化息屏时间（分钟）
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
    // 麦克风输入增益（x10，10..20 => 1.0x..2.0x），Web 调试页可调。
    // 采集端 >>12 本身已带 +24dB 抬升，实测本板 1.0x 峰值约 22k~27k（-2~-4dBFS），
    // 2.0x 即持续进入 24k 软膝（soft_clip 数千~两万/2s），5.0x 更是整段削顶。
    // 削顶后的类方波让 WakeNet 反复误触发「你好小智」→ MQTT/TLS 重连风暴 → OOM。
    // 故默认 1.0x，上限收紧到 2.0x（仅作轻微补偿用，再高必削顶）。
    int mic_gain_x10_ = 10;
    static constexpr int kMinMicGain = 10;
    static constexpr int kMaxMicGain = 20;
    static constexpr int kDefaultMicGain = 10;
    // 板载单色蓝光 LED（GPIO8，低电平点亮，LEDC PWM 调光）全局亮度（0..255，0 = 熄灭），Web 调试页可调
    int led_brightness_ = 255;
    static constexpr int kMinLedBrightness = 0;
    static constexpr int kMaxLedBrightness = 255;
    static constexpr int kDefaultLedBrightness = 255;

    // Apply SSD1306 contrast register (0x80/0x81). Works while the panel is on/off.
    // 0x81 对比度在这块 0.42" 小屏上的高段（约 150~255）肉眼差异很小，直接写入
    // 会让人觉得“调了没反应”。这里做 gamma 2.0 映射：中段明显变暗、调节幅度放大，
    // 255 仍是最大亮度、0 仍是黑屏。
    void ApplyBrightness(uint8_t level) {
        if (panel_io_) {
            // gamma 3.0：contrast = level³ / 255²。0x81 对比度在 0.42" 屏上的
            // 高段视觉差异很小，gamma 3 让中段明显变暗、全程拖动都能看出变化
            // （255 仍为最大亮度，0 仍为黑屏）。
            uint32_t v = static_cast<uint32_t>(level) * level * level / (255u * 255u);
            uint8_t contrast = static_cast<uint8_t>(v > 255u ? 255u : v);
            esp_lcd_panel_io_tx_param(panel_io_, 0x81, &contrast, 1);
        }
    }

    // 显示屏 180° 反转：SSD1306 段重映射(0xA0/0xA1) + COM 扫描方向(0xC0/0xC8)。
    // 本板正常方向 = DISPLAY_MIRROR_X/Y 都为 true（镜像 (true,true)），
    // 所以 180° 反转要把两个镜像位同时取反 -> (false,false)；
    // 不能在反转时直接传 (true,true)，那和正常方向一模一样，看起来“没有效果”。
    // 面板可见区列偏移 28 在 128 列中正好对称（128 - 28 - 72 = 28），翻转后无需改 gap。
    void ApplyFlip() {
        if (panel_) {
            esp_lcd_panel_mirror(panel_,
                                 DISPLAY_MIRROR_X != screen_flip_180_,
                                 DISPLAY_MIRROR_Y != screen_flip_180_);
        }
    }

    // 实时切换并持久化 180° 反转（Web 调试页调用）
    void SetScreenFlip(bool flip) {
        screen_flip_180_ = flip;
        ApplyFlip();
        Settings settings("display", true);
        settings.SetInt("flip180", screen_flip_180_ ? 1 : 0);
        ESP_LOGI(TAG, "Screen flip 180 = %d", screen_flip_180_ ? 1 : 0);
    }

    int GetScreenFlip() const { return screen_flip_180_ ? 1 : 0; }

    // 熄屏后语音唤醒开关（Web 调试页）：持久化并实时应用到省电定时器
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

    // Live-apply + persist display brightness (used by the Web debug slider).
    void SetScreenBrightness(int value) {
        // 亮度限幅已按要求屏蔽（代码保留）：直接用 Web 实时调节的值，不做上下限裁剪
        // if (value < kMinBrightness) value = kMinBrightness;
        // if (value > kMaxBrightness) value = kMaxBrightness;
        screen_brightness_ = static_cast<uint8_t>(value);
        if (panel_) {
            // Wake the panel so a change while dimmed/asleep is visible at once.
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
            power_save_timer_->WakeUp();   // 调亮度时顺带退出熄屏/省电状态
        }
    }

    int GetScreenBrightness() const { return screen_brightness_; }

    // Live-apply + persist microphone input gain (x10), used by Web debug slider.
    void SetMicGain(int gain_x10) {
        if (gain_x10 < kMinMicGain) gain_x10 = kMinMicGain;
        if (gain_x10 > kMaxMicGain) gain_x10 = kMaxMicGain;
        mic_gain_x10_ = gain_x10;
        if (auto* codec = GetAudioCodec()) {
            codec->SetInputGain(mic_gain_x10_ / 10.0f);
        }
        if (WifiConfigurationAp::PersistRequested()) {
            Settings settings("audio", true);
            settings.SetInt("input_gain_x10", mic_gain_x10_);
            ESP_LOGI(TAG, "Mic gain set to %.1fx", mic_gain_x10_ / 10.0f);
        }
    }

    int GetMicGain() const { return mic_gain_x10_; }

    // Live-apply + persist onboard LED brightness (0..255), used by Web debug slider.
    void SetLedBrightness(int value) {
        if (value < kMinLedBrightness) value = kMinLedBrightness;
        if (value > kMaxLedBrightness) value = kMaxLedBrightness;
        led_brightness_ = value;
        if (auto* led = static_cast<SingleLed*>(GetLed())) {
            led->SetBrightness(led_brightness_, true);   // 空闲时临时点亮预览
        }
        if (WifiConfigurationAp::PersistRequested()) {
            Settings settings("display", true);
            settings.SetInt("led_brightness", led_brightness_);
            ESP_LOGI(TAG, "LED brightness set to %d", led_brightness_);
        }
    }

    int GetLedBrightness() const { return led_brightness_; }

    void InitializeI2c() {
        // Onboard SSD1306 0.42" OLED is hard-wired to SDA=GPIO5, SCL=GPIO6
        // (confirmed against 01Space/Zephyr official docs and schematic).
        i2c_master_bus_config_t i2c_bus_cfg = {};
        i2c_bus_cfg.i2c_port = I2C_NUM_0;
        i2c_bus_cfg.sda_io_num = DISPLAY_I2C_SDA_PIN;
        i2c_bus_cfg.scl_io_num = DISPLAY_I2C_SCL_PIN;
        i2c_bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
        i2c_bus_cfg.glitch_ignore_cnt = 7;
        i2c_bus_cfg.intr_priority = 0;
        i2c_bus_cfg.trans_queue_depth = 0;
        i2c_bus_cfg.flags.enable_internal_pullup = 1;
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &display_i2c_bus_));
    }

    void InitializeSsd1306Display() {
        // SSD1306 config
        // IDF 5.5 and 6.0 declare these fields in a different order. Assign
        // them individually so C++ designated-initializer ordering is irrelevant.
        esp_lcd_panel_io_i2c_config_t io_config = {};
        io_config.dev_addr = 0x3C;
        io_config.scl_speed_hz = 400 * 1000;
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

        // Reset the display
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        if (esp_lcd_panel_init(panel_) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to initialize display");
            display_ = new NoDisplay();
            return;
        }

        // Adapt the generic IDF SSD1306 panel to this board's 72x40 panel.
        // The glass is columns 28..99 of a 128-column SSD1306 controller
        // (Zephyr esp32c3_042_oled.dts: segment-offset = <28>). IDF's panel
        // driver starts at column 0, so apply x_gap=28 to shift every draw
        // window into the visible area; x_end-x_start (and thus transfer length)
        // is unchanged. Also match the Zephyr init parameters the generic
        // driver omits or guesses differently:
        //   - 0xDA COM pins: 0x12 (alternate), IDF sends 0x02 for height != 64
        //   - 0xD9 pre-charge period: 0x22
        //   - 0xD5 clock divide / osc freq: 0x80
        //   - 0xDB VCOMH deselect level: 0x20
        ESP_ERROR_CHECK(esp_lcd_panel_set_gap(panel_, DISPLAY_COLUMN_OFFSET, 0));
        uint8_t com_pins = 0x12;
        uint8_t precharge = 0x22;
        uint8_t clock_div = 0x80;
        uint8_t vcomh = 0x20;
        ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(panel_io_, 0xDA, &com_pins, 1));
        ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(panel_io_, 0xD9, &precharge, 1));
        ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(panel_io_, 0xD5, &clock_div, 1));
        ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(panel_io_, 0xDB, &vcomh, 1));

        // Set the display to on
        ESP_LOGI(TAG, "Turning display on");
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));

        // Brightness = SSD1306 contrast (0x81). Default 150 (mid-low; 0.42"
        // panel is small, 150 is clearly readable indoors without stressing
        // the OLED). Saved value from the Web debug slider is restored here.
        {
            Settings settings("display", false);
            int saved = settings.GetInt("oled_contrast", kDefaultBrightness);
            if (saved < kMinBrightness || saved > kMaxBrightness) {
                saved = kDefaultBrightness;
            }
            screen_brightness_ = static_cast<uint8_t>(saved);
        }
        ApplyBrightness(screen_brightness_);

        // 恢复上次保存的 180° 反转状态（在面板 init 之后下发）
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

        // LVGL 添加显示时会把镜像重置为 DISPLAY_MIRROR_X/Y（正常方向），
        // 因此保存的 180° 反转必须在 OledDisplay 创建之后再套用一次，否则重启后丢失。
        ApplyFlip();

        // Anti-burn-in: force screen off after 5 minutes of static display.
        // Any activity (button/station change) wakes it back up.
        esp_timer_create_args_t screen_off_args = {};
        screen_off_args.callback = [](void* arg) {
            auto* self = static_cast<AitverC3Board*>(arg);
            auto& app = Application::GetInstance();
            // 对话/连接/说话过程中禁止熄屏。若定时器恰好到期，重新给一个完整
            // 空闲周期；等状态回到 idle 后才会真正熄屏。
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
            // 熄屏：仅在空闲（灯本来灭）时显示蓝灯最低亮度呼吸灯；
            // 正在连接/聆听/说话时有各自的状态闪烁，不能被熄屏逻辑覆盖
            if (auto* led = static_cast<SingleLed*>(Board::GetInstance().GetLed())) {
                led->SetColor(0, 0, 2);   // LOW_BRIGHTNESS 蓝
                led->StartContinuousBlink(1000);   // 慢闪：亮 1 秒灭 1 秒，约 2 秒闪一次
            }
        };
        screen_off_args.arg = this;
        screen_off_args.name = "screen_off";
        ESP_ERROR_CHECK(esp_timer_create(&screen_off_args, &screen_off_timer_));
        esp_timer_start_once(screen_off_timer_, ScreenOffTimeoutUs());
        screen_on_ = true;
    }

    // Wake the screen and restart the 5-minute countdown (call on any activity).
    // 指示灯不再在这里做一次性闪烁：唤醒/聆听/说话由 SingleLed::OnStateChanged 持续闪烁。
    void KeepScreenAlive() override {
        if (!panel_) return;
        // 语音唤醒/按键/调亮度都走这里：先退出省电（恢复 LVGL 刷新，即使熄屏是靠电源定时器进入的），
        // 再打开面板并重置 5 分钟熄屏计时，保证唤醒后一定亮屏。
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

    // 熄屏（空闲超时）后是否仍保持麦克风和唤醒词检测由调试页开关 wake_on_sleep_ 决定：
    //   true  = SetKeepWakeWordInSleep(true)：不关闭 WakeNet / I2S 输入 / 不进 light sleep，
    //           熄屏状态下喊“你好小智”仍能唤醒，唤醒后 KeepScreenAlive()/OnExitSleepMode 亮屏（耗电多一些）；
    //   false = 原省电行为：睡眠时关闭 WakeNet 与麦克风输入，仅 BOOT 键可唤醒。
    // 两种模式在睡眠时都会执行 OnEnterSleepMode 真正熄屏。
    void InitializePowerSaveTimer() {
        {
            Settings settings("display", false);
            wake_on_sleep_ = settings.GetInt("wake_on_sleep", 1) != 0;
        }
        power_save_timer_ = new PowerSaveTimer(160, screen_off_minutes_ * 60);
        power_save_timer_->SetSleepTimeoutSeconds(screen_off_minutes_ * 60);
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
        power_save_timer_->SetEnabled(true);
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
    }

public:
    AitverC3Board() : boot_button_(BOOT_BUTTON_GPIO) {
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
        // 调试页「三次插值重采样」开关（默认关，勾选重启/切台生效）
        WifiConfigurationAp::SetAudioResampleCallbacks(
            [](int value) {
                Settings settings("audio", true);
                settings.SetInt("resample_hermite", value);
                ESP_LOGI(TAG, "Resample Hermite cubic set to %d (applies on next play/reboot)", value);
            },
            []() -> int {
                Settings settings("audio", false);
                return settings.GetInt("resample_hermite", 0);
            });
        WifiConfigurationAp::SetScreenOffMinutesCallbacks(
            [this](int value) { SetScreenOffMinutes(value); },
            [this]() { return GetScreenOffMinutes(); });
        // 配网页“网络播放 / 小智”单选：运行时切换（不持久化，重启默认小智）
        WifiConfigurationAp::SetModeCallbacks(
            [](int radio) { Application::GetInstance().SetRadioMode(radio != 0); },
            []() -> int { return Application::GetInstance().IsRadioMode() ? 1 : 0; });
        {
            Settings settings("audio", false);
            const int raw_saved = settings.GetInt("input_gain_x10", kDefaultMicGain);
            int saved = raw_saved;
            if (saved < kMinMicGain || saved > kMaxMicGain) {
                // 旧版本滑块允许到 5.0x，NVS 里遗留的超界值（如 50）统一回默认并写回，
                // 避免每次启动都带着持续削顶的增益运行。
                saved = kDefaultMicGain;
                Settings fix("audio", true);
                fix.SetInt("input_gain_x10", saved);
                ESP_LOGW(TAG, "Mic gain out of range (%d), reset to %.1fx", raw_saved,
                         saved / 10.0f);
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
        // 音量（0..100，dB 线性档位；0 静音，100=0 dB 满幅）由网页滑块/配置导入直接下发到音频编解码器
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
        // 状态页“播放状态”：读取当前设备状态名（idle/listening/speaking...）
        WifiConfigurationAp::SetDeviceStateGetter([]() -> std::string {
            return std::string(DeviceStateMachine::GetStateName(
                Application::GetInstance().GetDeviceState()));
        });
        // 配网页“下载屏幕截图”/screenshot.jpg：用 LVGL 快照转 JPEG
        WifiConfigurationAp::SetScreenCaptureCallback(
            [](std::string& jpeg) -> bool {
                auto& board = static_cast<AitverC3Board&>(Board::GetInstance());
                board.KeepScreenAlive();   // 先亮屏再截图，避免熄屏时 snapshot 失败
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
            // 恢复上次保存的 LED 亮度（不触发预览点亮）
            led.SetBrightness(led_brightness_, false);
            brightness_applied = true;
        }
        return &led;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual AudioCodec* GetAudioCodec() override {
        // INMP441 mic + MAX98357A amp, no codec chip.
        // ESP32-C3 has only one I2S controller (port 0), so use full-duplex
        // sharing BCLK/WS between mic and amp instead of simplex (needs port 1).
        static NoAudioCodecDuplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK,
            AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_DIN);
        // INMP441 灵敏度 -26dBFS，采集端 >>12 已补 +24dB；线性输入增益可调
        // （1.0x=不变，2.0x=+6dB；默认 1.0x，Web 调试页可实时调整。
        //  实测 2.0x 已进入软削顶，再大只会失真并诱发误唤醒）
        static bool gain_initialized = false;
        if (!gain_initialized) {
            audio_codec.SetInputGain(mic_gain_x10_ / 10.0f);
            gain_initialized = true;
        }
        return &audio_codec;
    }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level != PowerSaveLevel::LOW_POWER) {
            if (power_save_timer_) {
                power_save_timer_->WakeUp();
            }
        }
        // 先走基类（维持省电定时器等逻辑），再强制覆盖：
        // 收音机常在线：网络流播放 + 手机网页随时控制 + 语音随时唤醒，
        // WiFi 射频一睡觉就断流/掉线（MIN_MODEM 也会在 beacon 间睡），
        // 故在基类设置之后强制关闭 WiFi 省电（不省电，换来永远在线）。
        WifiBoard::SetPowerSaveLevel(level);
        esp_wifi_set_ps(WIFI_PS_NONE);
    }
};

DECLARE_BOARD(AitverC3Board);
