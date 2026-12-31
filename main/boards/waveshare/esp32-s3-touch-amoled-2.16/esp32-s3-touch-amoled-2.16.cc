#include "display/lcd_display.h"
#include "esp_lcd_co5300.h"
#include "wifi_board.h"

#include "alarm_app.h"
#include "app_ui.h"
#include "application.h"
#include "axp2101.h"
#include "button.h"
#include "codecs/box_audio_codec.h"
#include "config.h"
#include "i2c_device.h"
#include "led/single_led.h"
#include "mcp_server.h"
#include "mcp_server_adapter.h"
#include "music_app.h"
#include "power_save_timer.h"
#include "qmi8658_gravity.h"
#include "routine_app.h"
#include "timer_app.h"
#include "ui_manager.h"

#include <driver/i2c_master.h>
#include <driver/spi_master.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <wifi_manager.h>
#include "esp_io_expander_tca9554.h"
#include "settings.h"

#include <esp_lcd_touch_cst9217.h>
#include <esp_lvgl_port.h>
#include <lvgl.h>
#include <atomic>

#define TAG "WaveshareEsp32s3TouchAMOLED2inch16"

class Pmic : public Axp2101 {
public:
    Pmic(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : Axp2101(i2c_bus, addr) {
        WriteReg(0x22, 0b110);  // PWRON > OFFLEVEL as POWEROFF Source enable
        WriteReg(0x27, 0x10);   // hold 4s to power off

        // Disable All DCs but DC1
        WriteReg(0x80, 0x01);
        // Disable All LDOs
        WriteReg(0x90, 0x00);
        WriteReg(0x91, 0x00);

        // Set DC1 to 3.3V
        WriteReg(0x82, (3300 - 1500) / 100);

        // Set ALDO1 to 3.3V
        WriteReg(0x92, (3300 - 500) / 100);

        // Enable ALDO1(MIC)
        WriteReg(0x90, 0x01);

        WriteReg(0x64, 0x02);  // CV charger voltage setting to 4.1V

        WriteReg(0x61, 0x02);  // set Main battery precharge current to 50mA
        WriteReg(0x62, 0x08);  // set Main battery charger current to 400mA ( 0x08-200mA,
                               // 0x09-300mA, 0x0A-400mA )
        WriteReg(0x63, 0x01);  // set Main battery term charge current to 25mA
    }
};

#define LCD_OPCODE_WRITE_CMD (0x02ULL)
#define LCD_OPCODE_READ_CMD (0x03ULL)
#define LCD_OPCODE_WRITE_COLOR (0x32ULL)

static const co5300_lcd_init_cmd_t vendor_specific_init[] = {
    {0x11, (uint8_t[]){0x00}, 0, 600},  // Sleep out

    {0xFE, (uint8_t[]){0x20}, 1, 0},
    {0x19, (uint8_t[]){0x10}, 1, 0},
    {0x1C, (uint8_t[]){0xA0}, 1, 0},

    {0xFE, (uint8_t[]){0x00}, 1, 0},
    {0xC4, (uint8_t[]){0x80}, 1, 0},
    {0x3A, (uint8_t[]){0x55}, 1, 0},
    {0x35, (uint8_t[]){0x00}, 1, 0},
    {0x53, (uint8_t[]){0x20}, 1, 0},
    {0x51, (uint8_t[]){0xFF}, 1, 0},
    {0x63, (uint8_t[]){0xFF}, 1, 0},
    {0x2A, (uint8_t[]){0x00, 0x00, 0x01, 0xDF}, 4, 0},
    {0x2B, (uint8_t[]){0x00, 0x00, 0x01, 0xDF}, 4, 0},
    {0x36, (uint8_t[]){0xA0}, 1, 0},
    {0x29, (uint8_t[]){0x00}, 0, 600},
};

// 在waveshare_amoled_1_75类之前添加新的显示类
class CustomLcdDisplay : public SpiLcdDisplay {
public:
    static void rounder_event_cb(lv_event_t* e) {
        lv_area_t* area = (lv_area_t*)lv_event_get_param(e);
        uint16_t x1 = area->x1;
        uint16_t x2 = area->x2;

        uint16_t y1 = area->y1;
        uint16_t y2 = area->y2;

        // round the start of coordinate down to the nearest 2M number
        area->x1 = (x1 >> 1) << 1;
        area->y1 = (y1 >> 1) << 1;
        // round the end of coordinate up to the nearest 2N+1 number
        area->x2 = ((x2 >> 1) << 1) + 1;
        area->y2 = ((y2 >> 1) << 1) + 1;
    }

    CustomLcdDisplay(esp_lcd_panel_io_handle_t io_handle, esp_lcd_panel_handle_t panel_handle,
                     int width, int height, int offset_x, int offset_y, bool mirror_x,
                     bool mirror_y, bool swap_xy)
        : SpiLcdDisplay(io_handle, panel_handle, width, height, offset_x, offset_y, mirror_x,
                        mirror_y, swap_xy) {
        // Note: UI customization should be done in SetupUI(), not in constructor
        // to ensure lvgl objects are created before accessing them
    }

    virtual void SetupUI() override {
        // Call parent SetupUI() first to create all lvgl objects
        SpiLcdDisplay::SetupUI();

        DisplayLockGuard lock(this);
        if (top_bar_ != nullptr) {
            lv_obj_set_style_pad_left(top_bar_, DISPLAY_CORNER_INSET, 0);
            lv_obj_set_style_pad_right(top_bar_, DISPLAY_CORNER_INSET, 0);
        }
        lv_obj_set_style_pad_left(status_bar_, DISPLAY_CORNER_INSET, 0);
        lv_obj_set_style_pad_right(status_bar_, DISPLAY_CORNER_INSET, 0);

        // Keep the centered labels clear of the side icons inside the inset:
        // the left slot fits the network icon (30 px + gap), the right slot
        // also fits the mute icon next to the battery icon.
        constexpr int kIconSlot = DISPLAY_CORNER_INSET + 38;
        constexpr int kRightSlot = DISPLAY_CORNER_INSET + 72;
        constexpr int kLabelWidth = DISPLAY_WIDTH - kIconSlot - kRightSlot;
        constexpr int kLabelOffset = (kIconSlot - kRightSlot) / 2;
        lv_obj_set_width(status_label_, kLabelWidth);
        lv_obj_set_width(notification_label_, kLabelWidth);
        lv_obj_align(status_label_, LV_ALIGN_CENTER, kLabelOffset, 0);
        lv_obj_align(notification_label_, LV_ALIGN_CENTER, kLabelOffset, 0);
        lv_display_add_event_cb(display_, rounder_event_cb, LV_EVENT_INVALIDATE_AREA, NULL);

        // 阶段 0：初始化功能页面框架与主页入口按钮（多页面 + 触摸）。
        // 页面框架在独立覆盖层上工作，不修改上面的原有 UI 元素。
        const lv_font_t* page_font = status_label_ != nullptr
                                         ? lv_obj_get_style_text_font(status_label_, LV_PART_MAIN)
                                         : nullptr;
        AppUi::Initialize(lv_screen_active(), page_font);
    }

    /* 按重力象限切换显示方向：由 CO5300 MADCTL 硬件旋转整屏（480×480 方形不改变分辨率），
     * LVGL 会按显示旋转自动换算触摸坐标，无需重排页面控件。 */
    void SetUIRotationQuadrant(int quadrant) {
        if (display_ == nullptr) {
            return;
        }
        static const lv_display_rotation_t kRotationMap[4] = {
            LV_DISPLAY_ROTATION_0, LV_DISPLAY_ROTATION_90, LV_DISPLAY_ROTATION_180,
            LV_DISPLAY_ROTATION_270};
        DisplayLockGuard lock(this);
        const lv_display_rotation_t rotation = kRotationMap[quadrant & 3];
        if (lv_display_get_rotation(display_) == rotation) {
            return;
        }
        lv_display_set_rotation(display_, rotation);
        /* 硬件旋转后整屏按新方向重绘一次。 */
        lv_obj_invalidate(lv_screen_active());
    }
};

class CustomBacklight : public Backlight {
public:
    CustomBacklight(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel)
        : Backlight(), panel_io_(panel_io), panel_(panel) {}

protected:
    esp_lcd_panel_io_handle_t panel_io_;
    esp_lcd_panel_handle_t panel_;
    bool panel_on_ = true;

    virtual void SetBrightnessImpl(uint8_t brightness) override {
        auto display = Board::GetInstance().GetDisplay();
        DisplayLockGuard lock(display);
        int lcd_cmd = 0x51;
        lcd_cmd &= 0xff;
        lcd_cmd <<= 8;
        lcd_cmd |= LCD_OPCODE_WRITE_CMD << 24;

        if (brightness == 0) {
            uint8_t data[1] = {0};
            esp_lcd_panel_io_tx_param(panel_io_, lcd_cmd, &data, sizeof(data));
            if (panel_on_ && panel_ != nullptr) {
                esp_lcd_panel_disp_on_off(panel_, false);
                panel_on_ = false;
            }
            return;
        }

        if (!panel_on_ && panel_ != nullptr) {
            esp_lcd_panel_disp_on_off(panel_, true);
            panel_on_ = true;
        }
        uint8_t data[1] = {static_cast<uint8_t>((255 * brightness) / 100)};
        esp_lcd_panel_io_tx_param(panel_io_, lcd_cmd, &data, sizeof(data));
    }
};

class WaveshareEsp32s3TouchAMOLED2inch16 : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_;
    Pmic* pmic_ = nullptr;
    Button boot_button_;
    Button key3_button_;
    CustomLcdDisplay* display_;
    CustomBacklight* backlight_;
    esp_io_expander_handle_t io_expander = NULL;
    PowerSaveTimer* power_save_timer_;
    esp_timer_handle_t dim_timer_ = nullptr;
    bool screen_dimmed_ = false;
    bool display_invalidation_paused_ = false;
    std::atomic<bool> screen_sleeping_{false};
    /* 记录本次息屏是否由空闲定时器触发：定时器退出休眠时只恢复自己触发的息屏，
     * 不影响物理 KEY 手动息屏（需由按键/触摸/语音交互恢复）。 */
    std::atomic<bool> sleep_from_power_save_{false};
    Qmi8658GravitySensor gravity_sensor_;
    std::atomic<bool> touch_pressed_{false};

    bool IsDesktopActive() const {
        const auto timer = TimerApp::GetInstance().Get();
        if (timer.running || timer.reminding) {
            return true;
        }
        if (AlarmApp::GetInstance().IsRinging()) {
            return true;
        }
        if (routine::RoutineApp::GetInstance().HasActivePrompt()) {
            return true;
        }
        const auto music_status = music::MusicApp::Get().status();
        if (music_status == music::Status::kPlaying || music_status == music::Status::kBuffering ||
            music_status == music::Status::kSearching) {
            return true;
        }
        return false;
    }

    /* 空闲调暗/熄屏：调暗时长由设置页 ui/dim_sec 配置（默认 30 秒，0=关闭），
     * 熄屏时长由 ui/off_sec 配置（默认 60 秒，经 PowerSaveTimer 生效）。 */
    static constexpr int kDefaultDimSec = 30;
    static constexpr uint8_t kDimBrightness = 35;

    int LoadDimSeconds() {
        Settings settings("ui", false);
        const int dim_sec = settings.GetInt("dim_sec", kDefaultDimSec);
        return dim_sec < 0 ? 0 : dim_sec;
    }

    void RestartDimTimer() {
        if (dim_timer_ == nullptr) {
            return;
        }
        esp_timer_stop(dim_timer_);
        const int dim_sec = LoadDimSeconds();
        if (dim_sec > 0) {
            esp_timer_start_once(dim_timer_,
                                 static_cast<uint64_t>(dim_sec) * 1000ULL * 1000ULL);
        }
    }

    /* 任意用户/语音活动：复位自动熄屏倒计时与自动调暗定时器，并恢复被调暗的亮度。 */
    void NoteActivity() {
        if (power_save_timer_ != nullptr) {
            power_save_timer_->WakeUp();
        }
        RestartDimTimer();
        if (screen_dimmed_) {
            screen_dimmed_ = false;
            if (Backlight* backlight = GetBacklight()) {
                backlight->RestoreBrightness();
            }
        }
    }

    void OnDimTimeout() {
        /* 定时器回调在 esp_timer 任务，投递到主任务安全操作显示与设置。 */
        Application::GetInstance().Schedule([this]() {
            if (screen_sleeping_.load(std::memory_order_acquire) || screen_dimmed_) {
                return;
            }
            Settings wifi_settings("wifi", false);
            if (!wifi_settings.GetBool("sleep_mode", true)) {
                return; /* 用户在配网页关闭了自动休眠 */
            }
            if (LoadDimSeconds() <= 0) {
                return; /* 设置页已关闭自动调暗 */
            }
            /* 与 PowerSaveTimer 一致：仅在系统空闲待机时调暗，对话/播报/音乐/提醒期间保持亮度。 */
            if (!Application::GetInstance().CanEnterSleepMode()) {
                return;
            }
            screen_dimmed_ = true;
            ESP_LOGI(TAG, "Screen dim to %u%% (idle %ds)", static_cast<unsigned>(kDimBrightness),
                     LoadDimSeconds());
            if (Backlight* backlight = GetBacklight()) {
                backlight->SetBrightness(kDimBrightness);
            }
        });
    }

    /* 息屏期间暂停 LVGL 无效化/渲染（触摸中断仍可唤醒），避免面板关闭后仍产生 SPI 重绘。
     * lv_display_enable_invalidation 是计数接口，用 display_invalidation_paused_ 保证配对。 */
    void SetDisplayInvalidationPaused(bool paused) {
        if (display_invalidation_paused_ == paused) {
            return;
        }
        display_invalidation_paused_ = paused;
        if (Display* display = GetDisplay()) {
            DisplayLockGuard lock(display);
            if (lv_display_t* disp = lv_display_get_default()) {
                lv_display_enable_invalidation(disp, !paused);
                if (!paused) {
                    lv_obj_invalidate(lv_screen_active());
                }
            }
        }
    }

    /* 息屏/亮屏统一入口：只关显示面板与背光，CPU、语音唤醒与桌面功能继续运行。 */
    void SleepScreen(const char* reason, bool from_idle_timeout) {
        sleep_from_power_save_.store(from_idle_timeout, std::memory_order_release);
        if (screen_sleeping_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        if (dim_timer_ != nullptr) {
            esp_timer_stop(dim_timer_);
        }
        screen_dimmed_ = false;
        AppUi::SetScreenSleeping(true);
        SetDisplayInvalidationPaused(true);
        ESP_LOGI(TAG, "Screen off (%s; wake word remains active)", reason);
        if (Backlight* backlight = GetBacklight()) {
            backlight->SetBrightness(0);
        }
    }

    void WakeScreen(const char* reason) {
        sleep_from_power_save_.store(false, std::memory_order_release);
        if (!screen_sleeping_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        screen_dimmed_ = false;
        AppUi::SetScreenSleeping(false);
        SetDisplayInvalidationPaused(false);
        ESP_LOGI(TAG, "Screen on (%s)", reason);
        if (Backlight* backlight = GetBacklight()) {
            backlight->RestoreBrightness();
        }
        RestartDimTimer();
    }

    void InitializePowerSaveTimer() {
        esp_timer_create_args_t dim_timer_args = {
            .callback =
                [](void* arg) {
                    static_cast<WaveshareEsp32s3TouchAMOLED2inch16*>(arg)->OnDimTimeout();
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "idle_dim_timer",
            .skip_unhandled_events = true,
        };
        ESP_ERROR_CHECK(esp_timer_create(&dim_timer_args, &dim_timer_));

        // 空闲进入息屏时启用 DFS（40-240MHz）与自动轻睡眠；此路径会暂停唤醒词与麦克风，
        // 息屏期间仅触摸/按键可唤醒，亮屏后自动恢复语音唤醒（CONFIG_PM_ENABLE 已开启）。
        power_save_timer_ = new PowerSaveTimer(240, 60, -1);
        power_save_timer_->OnEnterSleepMode([this]() {
            if (IsDesktopActive()) {
                /* 本回调运行在 esp_timer 任务，恢复背光/显示需投递到主任务。 */
                Application::GetInstance().Schedule([this]() { NoteActivity(); });
                return;
            }
            if (screen_sleeping_.load(std::memory_order_acquire)) {
                return; /* 已被物理 KEY 手动息屏，保持息屏 */
            }
            SleepScreen("idle timeout", true);
        });
        power_save_timer_->OnExitSleepMode([this]() {
            if (sleep_from_power_save_.load(std::memory_order_acquire)) {
                WakeScreen("idle timeout end");
            }
        });
        power_save_timer_->OnShutdownRequest([this]() {
            // 桌面助手不允许空闲自动断电，避免黑屏后无法语音唤醒；如需彻底关机可长按机身电源键 4
            // 秒。
            ESP_LOGI(TAG, "Idle auto-shutdown ignored to keep voice wake-up available");
        });
        power_save_timer_->SetEnabled(true);
        NoteActivity();
        Settings ui_idle("ui", false);
        ESP_LOGI(TAG, "Idle timeout config: dim=%ds, off=%ds", LoadDimSeconds(),
                 ui_idle.GetInt("off_sec", 60));
    }

    void InitializeCodecI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .flags =
                {
                    .enable_internal_pullup = 1,
                },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
    }

    void InitializeTca9554(void) {
        esp_err_t ret = esp_io_expander_new_i2c_tca9554(i2c_bus_, I2C_ADDRESS, &io_expander);
        if (ret != ESP_OK)
            ESP_LOGE(TAG, "TCA9554 create returned error");
        ret = esp_io_expander_set_dir(io_expander, IO_EXPANDER_PIN_NUM_4, IO_EXPANDER_INPUT);
        ESP_ERROR_CHECK(ret);
    }

    void InitializeAxp2101() {
        ESP_LOGI(TAG, "Init AXP2101");
        pmic_ = new Pmic(i2c_bus_, 0x34);
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.sclk_io_num = EXAMPLE_PIN_NUM_LCD_PCLK;
        buscfg.data0_io_num = EXAMPLE_PIN_NUM_LCD_DATA0;
        buscfg.data1_io_num = EXAMPLE_PIN_NUM_LCD_DATA1;
        buscfg.data2_io_num = EXAMPLE_PIN_NUM_LCD_DATA2;
        buscfg.data3_io_num = EXAMPLE_PIN_NUM_LCD_DATA3;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        buscfg.flags = SPICOMMON_BUSFLAG_QUAD;
        ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeButtons() {
        /* BOOT 键（K1 / GPIO0）：保留给 AI 对话——单击开始/结束对话，启动阶段进入配网。 */
        boot_button_.OnClick([this]() {
            NoteActivity();
            if (screen_sleeping_.load(std::memory_order_acquire)) {
                WakeScreen("BOOT button");
            }
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });

        /* 独立的用户按键 Key3（GPIO18）：亮屏时单击息屏，息屏时单击亮屏。 */
        key3_button_.OnClick([this]() {
            if (screen_sleeping_.load(std::memory_order_acquire)) {
                NoteActivity();
                WakeScreen("Key3 button");
            } else {
                SleepScreen("Key3 button", false);
            }
        });

#if CONFIG_USE_DEVICE_AEC
        boot_button_.OnDoubleClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateIdle) {
                app.SetAecMode(app.GetAecMode() == kAecOff ? kAecOnDeviceSide : kAecOff);
            }
        });
#endif
    }

    void InitializeDisplay() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        // 液晶屏控制IO初始化
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = EXAMPLE_PIN_NUM_LCD_CS;
        io_config.dc_gpio_num = GPIO_NUM_NC;
        io_config.spi_mode = 0;
        io_config.pclk_hz = 40 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 32;
        io_config.lcd_param_bits = 8;
        io_config.flags.quad_mode = true;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &panel_io));

        // 初始化液晶屏驱动芯片
        ESP_LOGD(TAG, "Install LCD driver");
        const co5300_vendor_config_t vendor_config = {
            .init_cmds = &vendor_specific_init[0],
            .init_cmds_size = sizeof(vendor_specific_init) / sizeof(co5300_lcd_init_cmd_t),
            .flags = {
                .use_qspi_interface = 1,
            }};

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = EXAMPLE_PIN_NUM_LCD_RST;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        panel_config.vendor_config = (void*)&vendor_config;
        ESP_ERROR_CHECK(esp_lcd_new_panel_co5300(panel_io, &panel_config, &panel));
        esp_lcd_panel_reset(panel);
        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, false);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        esp_lcd_panel_disp_on_off(panel, true);
        display_ = new CustomLcdDisplay(panel_io, panel, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                        DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X,
                                        DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
        backlight_ = new CustomBacklight(panel_io, panel);
        backlight_->RestoreBrightness();
    }

    void InitializeTouch() {
        esp_lcd_touch_handle_t tp;
        esp_lcd_touch_config_t tp_cfg = {
            .x_max = DISPLAY_WIDTH - 1,
            .y_max = DISPLAY_HEIGHT - 1,
            .rst_gpio_num = PIN_NUM_TOUCH_RST,
            .int_gpio_num = PIN_NUM_TOUCH_INT,
            .levels =
                {
                    .reset = 0,
                    .interrupt = 0,
                },
            .flags =
                {
                    .swap_xy = 0,
                    .mirror_x = 0,
                    .mirror_y = 0,
                },
        };
        esp_lcd_panel_io_handle_t tp_io_handle = NULL;
        esp_lcd_panel_io_i2c_config_t tp_io_config = ESP_LCD_TOUCH_IO_I2C_CST9217_CONFIG();
        tp_io_config.scl_speed_hz = 400 * 1000;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(i2c_bus_, &tp_io_config, &tp_io_handle));
        ESP_LOGI(TAG, "Initialize touch controller");
        ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_cst9217(tp_io_handle, &tp_cfg, &tp));
        const lvgl_port_touch_cfg_t touch_cfg = {
            .disp = lv_display_get_default(),
            .handle = tp,
        };
        lv_indev_t* touch_indev = lvgl_port_add_touch(&touch_cfg);
        if (touch_indev != nullptr) {
            DisplayLockGuard lock(display_);
            lv_indev_add_event_cb(
                touch_indev,
                [](lv_event_t* e) {
                    auto* self =
                        static_cast<WaveshareEsp32s3TouchAMOLED2inch16*>(lv_event_get_user_data(e));
                    if (self == nullptr) {
                        return;
                    }
                    self->touch_pressed_.store(true);
                    const bool sleeping =
                        self->screen_sleeping_.load(std::memory_order_acquire);
                    const bool manual_sleep =
                        sleeping && !self->sleep_from_power_save_.load(std::memory_order_acquire);
                    if (manual_sleep) {
                        /* 物理按键手动息屏：触摸不能亮屏，吞掉本次触摸，避免误触隐藏界面。 */
                        lv_indev_t* indev = static_cast<lv_indev_t*>(lv_event_get_target(e));
                        if (indev != nullptr) {
                            lv_indev_wait_release(indev);
                            lv_indev_reset(indev, nullptr);
                        }
                        return;
                    }
                    Application::GetInstance().Schedule([self, sleeping]() {
                        self->NoteActivity();
                        if (sleeping) {
                            self->WakeScreen("touch");
                        }
                    });
                    if (sleeping) {
                        // 自动息屏后首次触摸仅用于亮屏，吞掉本次点击防止误触隐藏控件。
                        lv_indev_t* indev = static_cast<lv_indev_t*>(lv_event_get_target(e));
                        if (indev != nullptr) {
                            lv_indev_wait_release(indev);
                            lv_indev_reset(indev, nullptr);
                        }
                    }
                },
                LV_EVENT_PRESSED, this);
            /* 触摸操作期间不切换屏幕方向，避免点击/滑动过程中界面转动造成误触。 */
            auto clear_touch_pressed = [](lv_event_t* e) {
                auto* self =
                    static_cast<WaveshareEsp32s3TouchAMOLED2inch16*>(lv_event_get_user_data(e));
                if (self != nullptr) {
                    self->touch_pressed_.store(false);
                }
            };
            lv_indev_add_event_cb(touch_indev, clear_touch_pressed, LV_EVENT_RELEASED, this);
            lv_indev_add_event_cb(touch_indev, clear_touch_pressed, LV_EVENT_PRESS_LOST, this);
        }
        ESP_LOGI(TAG, "Touch panel initialized successfully");
    }

    void InitializeGravityOrientation() {
        if (!gravity_sensor_.Initialize(i2c_bus_)) {
            ESP_LOGW(TAG, "QMI8658 not found; gravity auto-rotation disabled");
            return;
        }
        ESP_LOGI(TAG, "QMI8658 ready at 0x%02x; gravity auto-rotation enabled",
                 gravity_sensor_.address());
        if (xTaskCreate(
                [](void* arg) {
                    static_cast<WaveshareEsp32s3TouchAMOLED2inch16*>(arg)->GravityOrientationTask();
                    vTaskDelete(nullptr);
                },
                "imu_orient", 3072, this, 2, nullptr) != pdPASS) {
            ESP_LOGW(TAG, "Failed to create gravity orientation task");
        }
    }

    void GravityOrientationTask() {
        GravityOrientationTracker tracker;
        GravityFlatTracker flat_tracker;
        bool awaiting_upright_after_flat = false;
        bool sample_logged = false;
        while (true) {
            const bool sleeping = screen_sleeping_.load(std::memory_order_acquire);
            /* 息屏时把 IMU 轮询从 10Hz 降到 1Hz，且只维护方向/平放状态，
             * 不触发屏幕旋转和 AppUi 重绘，避免 SPI 全屏刷新耗电。 */
            vTaskDelay(pdMS_TO_TICKS(sleeping ? 1000 : 100));
            const int64_t now_ms = esp_timer_get_time() / 1000;
            float ax = 0.0f, ay = 0.0f, az = 0.0f;
            if (!gravity_sensor_.ReadAccel(ax, ay, az)) {
                /* 读取失败按无效方向处理，只清掉待切换候选，保持当前屏幕方向。 */
                tracker.Update(0.0f, 0.0f, 0.0f, now_ms, true);
                continue;
            }
            if (!sample_logged) {
                sample_logged = true;
                ESP_LOGI(TAG, "IMU accel sample: ax=%.2f ay=%.2f az=%.2f g", ax, ay, az);
            }
            if (sleeping) {
                tracker.Update(ax, ay, az, now_ms, true);
                flat_tracker.Update(ax, ay, az, now_ms);
                continue;
            }
            if (tracker.Update(ax, ay, az, now_ms, touch_pressed_.load())) {
                ESP_LOGI(TAG, "Gravity orientation -> %d deg", tracker.quadrant() * 90);
                if (display_ != nullptr) {
                    display_->SetUIRotationQuadrant(tracker.quadrant());
                }
                /* 通知应用层：计时器页可见时按方向自动设置并开始预设时长的倒计时
                 * （时长在设置页配置，默认 5/10/20/40 分钟） */
                AppUi::OnGravityOrientationChanged(tracker.quadrant());
            }
            /* 平放手势：正面朝上暂停倒计时，正面朝下取消倒计时。 */
            const int flat = flat_tracker.Update(ax, ay, az, now_ms);
            if (flat != GravityFlatTracker::kNone) {
                awaiting_upright_after_flat = true;
                ESP_LOGI(TAG, "Gravity flat -> %s", flat == GravityFlatTracker::kFaceUp ? "face-up"
                                                                                        : "face-down");
                AppUi::OnGravityFlatGesture(flat == GravityFlatTracker::kFaceUp);
            }
            /* 平放后重新直立：上报当前直立方向，供应用层继续已暂停的倒计时
             * 或按该方向重新设置并开始倒计时；正面朝下取消后的抑制由应用层处理。 */
            if (awaiting_upright_after_flat && !flat_tracker.flat() && tracker.upright()) {
                awaiting_upright_after_flat = false;
                ESP_LOGI(TAG, "Gravity upright after flat -> %d deg", tracker.quadrant() * 90);
                AppUi::OnGravityUpright(tracker.quadrant());
            }
        }
    }

    // 初始化工具
    void InitializeTools() {
        auto& mcp_server = McpServer::GetInstance();
        mcp_server.AddTool("self.system.reconfigure_wifi",
                           "End this conversation and enter WiFi configuration mode.\n"
                           "**CAUTION** You must ask the user to confirm this action.",
                           PropertyList(), [this](const PropertyList& properties) {
                               EnterWifiConfigMode();
                               return true;
                           });

        // 应用工具统一注册（计时器 / 闹钟 / 天气 / 汉字 / 音乐）。
        // 工具定义在 main/apps/**/**_mcp.cc，与 PC 模拟器共用同一份。
        RegisterAppMcpTools(mcp_server);
    }

public:
    WaveshareEsp32s3TouchAMOLED2inch16()
        : boot_button_(BOOT_BUTTON_GPIO), key3_button_(KEY3_BUTTON_GPIO) {
        InitializeCodecI2c();
#if CONFIG_BOARD_TYPE_WAVESHARE_ESP32_S3_TOUCH_AMOLED_1_75
        InitializeTca9554();
#endif
        InitializeAxp2101();
        InitializePowerSaveTimer();
        InitializeSpi();
        InitializeDisplay();
        InitializeTouch();
        InitializeGravityOrientation();
        UiManager::GetInstance().SetActivityCallback([this]() {
            Application::GetInstance().Schedule([this]() { NoteActivity(); });
        });
        Application::GetInstance().RegisterStateChangeCallback(
            [this](DeviceState /*old_state*/, DeviceState new_state) {
                if (new_state != kDeviceStateIdle) {
                    Application::GetInstance().Schedule([this]() {
                        NoteActivity();
                        /* 仅自动息屏允许被语音交互亮屏；物理按键手动息屏需再按物理按键开启。 */
                        if (screen_sleeping_.load(std::memory_order_acquire) &&
                            sleep_from_power_save_.load(std::memory_order_acquire)) {
                            WakeScreen("voice activity");
                        }
                    });
                }
            });
        AppUi::SetReconfigureWifiCallback([this]() { EnterWifiConfigMode(); });
        InitializeButtons();
        InitializeTools();
    }

    virtual AudioCodec* GetAudioCodec() override {
        static BoxAudioCodec audio_codec(
            i2c_bus_, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE, AUDIO_I2S_GPIO_MCLK,
            AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8311_ADDR, AUDIO_CODEC_ES7210_ADDR,
            AUDIO_INPUT_REFERENCE, 30.0f, -1, 0.0f, AUDIO_CODEC_PA_VOLTAGE);
        /* 轻睡眠默认禁用 GPIO 输出（ESP_SLEEP_GPIO_RESET_WORKAROUND 强制），
         * PA 脚保持正常配置避免悬空爆音。 */
        gpio_sleep_sel_dis(AUDIO_CODEC_PA_PIN);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override { return display_; }

    virtual Backlight* GetBacklight() override { return backlight_; }

    virtual bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
        if (pmic_ == nullptr) {
            return false;
        }
        charging = pmic_->IsCharging();
        discharging = pmic_->IsDischarging();
        level = pmic_->GetBatteryLevel();
        return true;
    }

    virtual void StartNetwork() override {
        WifiBoard::StartNetwork();
        Settings ui_settings("ui", false);
        if (!ui_settings.GetBool("wifi_enabled", true) && !IsInWifiConfigMode()) {
            if (connect_timer_ != nullptr) {
                esp_timer_stop(connect_timer_);
            }
            WifiManager::GetInstance().StopStation();
            ESP_LOGI(TAG, "Wi-Fi station kept disabled per saved user setting");
        }
    }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level != PowerSaveLevel::LOW_POWER) {
            power_save_timer_->WakeUp();
            Application::GetInstance().Schedule([this]() {
                /* 主动播报/语音对话需要性能档时同步点亮屏幕并恢复语音唤醒，
                 * 否则息屏期间到点提醒只有声音、唤醒词仍关闭，无法语音操作。 */
                WakeScreen("activity");
                NoteActivity();
            });
        }
        WifiBoard::SetPowerSaveLevel(level);
    }
};

DECLARE_BOARD(WaveshareEsp32s3TouchAMOLED2inch16);
