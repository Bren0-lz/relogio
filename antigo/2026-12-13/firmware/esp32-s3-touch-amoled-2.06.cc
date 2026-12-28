#include "boards/waveshare/amoled_2_06_touch.h"

#include "wifi_board.h"
#include "display/lcd_display.h"
#include "lvgl_theme.h"
#include "esp_lcd_sh8601.h"
#include "watch_ui.h"

#include "codecs/box_audio_codec.h"
#include "application.h"
#include "button.h"
#include "led/single_led.h"
#include "mcp_server.h"
#include "config.h"
#include "axp2101.h"
#include "i2c_device.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <vector>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_pm.h>
#include <esp_psram.h>
#include <esp_sleep.h>
#include <esp_timer.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_ota_ops.h>
#include <sys/time.h>
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <driver/spi_master.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "settings.h"
#include "assets/lang_config.h"

#include <esp_lvgl_port.h>
#include <lvgl.h>
#include <src/misc/cache/lv_cache.h>

#define TAG "WaveshareEsp32s3TouchAMOLED2inch06"

namespace {
constexpr gpio_num_t kTouchResetPin = GPIO_NUM_9;
constexpr gpio_num_t kTouchIntPin = GPIO_NUM_38;

constexpr uint32_t kEvtEnterStandby = (1U << 0);
constexpr uint32_t kEvtEnterStandbyManual = (1U << 1);
constexpr uint32_t kEvtTouchWake = (1U << 2);
constexpr uint32_t kEvtExternalWake = (1U << 3);
constexpr uint32_t kEvtTimerAlarm = (1U << 4);

constexpr int64_t kRtcCheckUs = 60LL * 1000 * 1000;   // RTC sync check period
constexpr int64_t kMarkValidUs = 60LL * 1000 * 1000;  // OTA image confirmed after 1 min up
// After this long in standby the AMOLED supply (ALDO2) is cut. Quick re-glances
// before that keep the faster SLPOUT wake.
constexpr int64_t kPanelPowerCutUs = 15LL * 1000 * 1000;
}  // namespace

class Pmic : public Axp2101 {
public:
    Pmic(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : Axp2101(i2c_bus, addr) {
        WriteReg(0x22, 0b110); // PWRON > OFFLEVEL as POWEROFF Source enable
        WriteReg(0x27, 0x10);  // hold 4s to power off, IRQLEVEL 1.5s

        // Disable All DCs but DC1
        WriteReg(0x80, 0x01);
        // Disable All LDOs
        WriteReg(0x90, 0x00);
        WriteReg(0x91, 0x00);

        // Set DC1 to 3.3V
        WriteReg(0x82, (3300 - 1500) / 100);

        // Set ALDO1/ALDO2 to 3.3V
        WriteReg(0x92, (3300 - 500) / 100);
        WriteReg(0x93, (3300 - 500) / 100);

        // Enable ALDO1(MIC) & ALDO2
        WriteReg(0x90, 0x03);

        // CV charger voltage 4.2V (0x03), the factory value. 0x02 (4.1V) left ~10%
        // of the cell unused. Encoding: 1=4.0V 2=4.1V 3=4.2V 4=4.35V 5=4.4V.
        WriteReg(0x64, 0x03);

        WriteReg(0x61, 0x02); // set Main battery precharge current to 50mA
        // Charge current 150mA (0x06). The real cell measures ~150-200 mAh (not the
        // advertised 400 mAh, see waveshareteam/ESP32-S3-Touch-AMOLED-2.06#6), so the
        // old 400mA was >2C. Encoding: 4=100 5=125 6=150 7=175 8=200 9=300 10=400 mA.
        WriteReg(0x62, 0x06);
        WriteReg(0x63, 0x01); // set Main battery term charge current to 25mA

        // Enable Power Key short-press IRQ latch (reg 0x41 bit 3) and clear stale status.
        // Note: AXP_IRQ shares GPIO35 with Octal PSRAM DQS on this board, so we never
        // touch GPIO35 and instead read the latched flag in reg 0x49 over I2C.
        WriteReg(0x41, ReadReg(0x41) | 0x08);
        WriteReg(0x49, 0xFF);
    }

    // ALDO2 (reg 0x90 bit1) is the pull-up of the panel's DSI_PWR_EN, i.e. the
    // AMOLED supply switch. Touch (FT3168) and panel logic stay on VCC3V3 (DCDC1),
    // so touch keeps waking the watch while ALDO2 is off.
    void SetPanelPower(bool on) {
        uint8_t reg = ReadReg(0x90);
        uint8_t want = on ? (reg | 0x02) : (reg & ~0x02);
        if (want != reg) {
            WriteReg(0x90, want);
        }
    }

    bool ConsumePowerKeyShortPress() {
        uint8_t status = ReadReg(0x49);
        if (status & 0x08) {
            WriteReg(0x49, 0x08);  // write 1 to clear PKEY_SHORT_IRQ
            return true;
        }
        return false;
    }
};

// PCF85063 real-time clock (I2C 0x51, crystal-based). Keeps the time across
// reboots and without Wi-Fi. It stores the same "local epoch" the firmware uses
// (the server time already includes the timezone offset; TZ is not set).
// Every access returns an error instead of aborting, so a missing chip is harmless.
class Pcf85063 {
public:
    static constexpr uint8_t kAddress = 0x51;

    static Pcf85063* Probe(i2c_master_bus_handle_t bus) {
        if (i2c_master_probe(bus, kAddress, 100) != ESP_OK) {
            return nullptr;
        }
        i2c_device_config_t cfg = {};
        cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        cfg.device_address = kAddress;
        cfg.scl_speed_hz = 400000;
        i2c_master_dev_handle_t dev = nullptr;
        if (i2c_master_bus_add_device(bus, &cfg, &dev) != ESP_OK) {
            return nullptr;
        }
        return new Pcf85063(dev);
    }

    // Returns false if the oscillator stopped (time lost) or the value is invalid.
    bool Read(time_t& out) {
        uint8_t reg = 0x04;
        uint8_t r[7] = {};
        if (i2c_master_transmit_receive(dev_, &reg, 1, r, sizeof(r), 100) != ESP_OK) {
            return false;
        }
        if (r[0] & 0x80) {  // OS flag: clock integrity not guaranteed
            return false;
        }
        struct tm t = {};
        t.tm_sec = FromBcd(r[0] & 0x7F);
        t.tm_min = FromBcd(r[1] & 0x7F);
        t.tm_hour = FromBcd(r[2] & 0x3F);
        t.tm_mday = FromBcd(r[3] & 0x3F);
        t.tm_mon = FromBcd(r[5] & 0x1F) - 1;
        t.tm_year = FromBcd(r[6]) + 100;
        if (t.tm_sec > 59 || t.tm_min > 59 || t.tm_hour > 23 || t.tm_mday < 1 ||
            t.tm_mday > 31 || t.tm_mon < 0 || t.tm_mon > 11 || t.tm_year < 124) {
            return false;
        }
        out = mktime(&t);  // TZ unset: interpreted as UTC, matching how it was written
        return out > 0;
    }

    bool Write(time_t value) {
        struct tm t;
        gmtime_r(&value, &t);
        if (t.tm_year < 124 || t.tm_year > 199) {
            return false;
        }
        uint8_t buf[8] = {
            0x04,
            ToBcd(t.tm_sec),  // writing seconds also clears the OS flag
            ToBcd(t.tm_min),
            ToBcd(t.tm_hour),
            ToBcd(t.tm_mday),
            static_cast<uint8_t>(t.tm_wday),
            ToBcd(t.tm_mon + 1),
            ToBcd(t.tm_year - 100),
        };
        return i2c_master_transmit(dev_, buf, sizeof(buf), 100) == ESP_OK;
    }

private:
    explicit Pcf85063(i2c_master_dev_handle_t dev) : dev_(dev) {}
    static int FromBcd(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }
    static uint8_t ToBcd(int v) { return static_cast<uint8_t>(((v / 10) << 4) | (v % 10)); }

    i2c_master_dev_handle_t dev_;
};

// BoxAudioCodec keeps I2S TX/RX channels enabled forever, which holds ESP-IDF
// power-management locks (ESP_PM_NO_LIGHT_SLEEP / APB_FREQ_MAX). Disabling the
// I2S channels during screen-off standby lets the ESP32-S3 enter real Light Sleep.
class WatchAudioCodec : public BoxAudioCodec {
public:
    using BoxAudioCodec::BoxAudioCodec;

    void SuspendForSleep() {
        EnableInput(false);
        EnableOutput(false);
        std::lock_guard<std::mutex> lock(i2s_mutex_);
        if (i2s_enabled_) {
            if (rx_handle_ != nullptr) {
                i2s_channel_disable(rx_handle_);
            }
            if (tx_handle_ != nullptr) {
                i2s_channel_disable(tx_handle_);
            }
            i2s_enabled_ = false;
        }
    }

    void ResumeFromSleep() {
        std::lock_guard<std::mutex> lock(i2s_mutex_);
        if (!i2s_enabled_) {
            if (tx_handle_ != nullptr) {
                i2s_channel_enable(tx_handle_);
            }
            if (rx_handle_ != nullptr) {
                i2s_channel_enable(rx_handle_);
            }
            i2s_enabled_ = true;
        }
    }

    virtual void EnableInput(bool enable) override {
        if (enable) {
            ResumeFromSleep();
        }
        BoxAudioCodec::EnableInput(enable);
    }

    virtual void EnableOutput(bool enable) override {
        if (enable) {
            ResumeFromSleep();
        }
        BoxAudioCodec::EnableOutput(enable);
    }

private:
    std::mutex i2s_mutex_;
    bool i2s_enabled_ = true;
};

#define LCD_OPCODE_WRITE_CMD (0x02ULL)
#define LCD_OPCODE_READ_CMD (0x03ULL)
#define LCD_OPCODE_WRITE_COLOR (0x32ULL)

static const sh8601_lcd_init_cmd_t vendor_specific_init[] = {
    // set display to qspi mode (keep DISPON off and brightness at 0 until
    // GRAM is cleared to black and the first dark frame is flushed in SetupUI)
    {0x11, (uint8_t []){0x00}, 0, 120},
    {0xC4, (uint8_t []){0x80}, 1, 0},
    {0x44, (uint8_t []){0x01, 0xD1}, 2, 0},
    {0x35, (uint8_t []){0x00}, 1, 0},
    {0x53, (uint8_t []){0x20}, 1, 10},
    {0x63, (uint8_t []){0xFF}, 1, 10},
    {0x51, (uint8_t []){0x00}, 1, 10},
    {0x2A, (uint8_t []){0x00,0x16,0x01,0xAF}, 4, 0},
    {0x2B, (uint8_t []){0x00,0x00,0x01,0xF5}, 4, 0},
};

// High-FPS double-buffered AMOLED display subclass with default dark theme and
// instant-wake SH8601 sleep/wake support.
class CustomLcdDisplay : public LcdDisplay {
public:
    static void rounder_event_cb(lv_event_t* e) {
        lv_area_t* area = (lv_area_t* )lv_event_get_param(e);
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

    CustomLcdDisplay(esp_lcd_panel_io_handle_t io_handle,
                     esp_lcd_panel_handle_t panel_handle,
                     int width,
                     int height,
                     int offset_x,
                     int offset_y,
                     bool mirror_x,
                     bool mirror_y,
                     bool swap_xy)
        : LcdDisplay(io_handle, panel_handle, width, height),
          mirror_x_(mirror_x),
          mirror_y_(mirror_y) {
        // Default to dark theme on AMOLED (black pixels draw zero power) unless
        // the user explicitly saved another theme in NVS.
        Settings display_settings("display", false);
        if (display_settings.GetString("theme").empty()) {
            current_theme_ = LvglThemeManager::GetInstance().GetTheme("dark");
        }

        // Clear GRAM to pure black while panel is still OFF and brightness is 0
        // (avoids any white flash on AMOLED boot).
        constexpr int kClearStrip = 40;
        std::vector<uint16_t> black_strip(width_ * kClearStrip, 0x0000);
        for (int y = 0; y < height_; y += kClearStrip) {
            int y_end = (y + kClearStrip < height_) ? (y + kClearStrip) : height_;
            esp_lcd_panel_draw_bitmap(panel_, 0, y, width_, y_end, black_strip.data());
        }

        ESP_LOGI(TAG, "Initialize LVGL library");
        lv_init();

#if CONFIG_SPIRAM
        size_t psram_size_mb = esp_psram_get_size() / 1024 / 1024;
        if (psram_size_mb >= 8) {
#if CONFIG_LV_USE_BUILTIN_MALLOC
            const size_t extra_total = 2560 * 1024;
            const size_t chunk_size = LV_MEM_SIZE;
            size_t added = 0;
            while (added < extra_total) {
                size_t this_chunk = extra_total - added;
                if (this_chunk > chunk_size) {
                    this_chunk = chunk_size;
                }
                void* pool = heap_caps_malloc(this_chunk, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (pool == nullptr || lv_mem_add_pool(pool, this_chunk) == nullptr) {
                    if (pool != nullptr) {
                        heap_caps_free(pool);
                    }
                    ESP_LOGE(TAG, "Failed to add %uKB LVGL PSRAM pool (added %uKB)",
                             (unsigned)(this_chunk / 1024), (unsigned)(added / 1024));
                    break;
                }
                added += this_chunk;
            }
#endif
            lv_image_cache_resize(2 * 1024 * 1024, true);
        } else if (psram_size_mb >= 2) {
            lv_image_cache_resize(512 * 1024, true);
        }
#endif

        // High-priority LVGL task on Core 1 (audio_input runs on Core 0) for smooth 60 FPS UI.
        // We supply a 1 ms hardware tick callback below, so the unused internal tick timer
        // can run lazily at 50 ms while awake.
        lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
        port_cfg.task_priority = 4;
        port_cfg.task_stack = 14336;
#if CONFIG_SOC_CPU_CORES_NUM > 1
        port_cfg.task_affinity = 1;
#endif
        port_cfg.timer_period_ms = 50;
        lvgl_port_init(&port_cfg);

        // Exact 1 ms hardware tick eliminates 5 ms frame-pacing jitter at 60 FPS.
        lv_tick_set_cb([]() -> uint32_t {
            return static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
        });

        // Double-buffered internal DMA strips (2 x 50 lines = ~82 KB, fallback 32 lines)
        // in native RGB565_SWAPPED format: eliminates the CPU byte-swap pass over 411 KB/frame
        // and reduces QSPI DMA transactions from 16 to 10 per full frame.
        const uint32_t strip_lines =
            (heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) >=
             static_cast<size_t>(width_ * 50 * 2 * 2 + 32768))
                ? 50
                : 32;
        const lvgl_port_display_cfg_t display_cfg = {
            .io_handle = panel_io_,
            .panel_handle = panel_,
            .control_handle = nullptr,
            .buffer_size = static_cast<uint32_t>(width_ * strip_lines),
            .double_buffer = true,
            .trans_size = 0,
            .hres = static_cast<uint32_t>(width_),
            .vres = static_cast<uint32_t>(height_),
            .monochrome = false,
            .rotation = {
                .swap_xy = swap_xy,
                .mirror_x = mirror_x,
                .mirror_y = mirror_y,
            },
            .color_format = LV_COLOR_FORMAT_RGB565_SWAPPED,
            .flags = {
                .buff_dma = 1,
                .buff_spiram = 0,
                .sw_rotate = 0,
                .swap_bytes = 0,
                .full_refresh = 0,
                .direct_mode = 0,
            },
        };

        display_ = lvgl_port_add_disp(&display_cfg);
        if (display_ == nullptr) {
            ESP_LOGE(TAG, "Failed to add display");
            return;
        }
        if (offset_x != 0 || offset_y != 0) {
            lv_display_set_offset(display_, offset_x, offset_y);
        }

        // Paint LVGL's initial screen pure black immediately so LVGL can never
        // render its default white background before SetupUI() runs.
        {
            DisplayLockGuard lock(this);
            lv_obj_t* scr = lv_screen_active();
            if (scr != nullptr) {
                lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
                lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
            }
        }
    }

    virtual void SetupUI() override {
        LcdDisplay::SetupUI();

        DisplayLockGuard lock(this);
        lv_obj_set_style_pad_left(status_bar_, LV_HOR_RES * 0.1, 0);
        lv_obj_set_style_pad_right(status_bar_, LV_HOR_RES * 0.1, 0);
        lv_display_add_event_cb(display_, rounder_event_cb, LV_EVENT_INVALIDATE_AREA, NULL);

        // Watch face (clock / assistant / settings / system pages) on top of the assistant UI
        auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
        watch_ui_.Create(
            lvgl_theme->text_font()->font(),
            [this](bool manual) { PanelSleep(manual); },
            [this](std::function<void()> before_disp_on) {
                PanelWake(std::move(before_disp_on));
            },
            on_wifi_config_, on_power_off_);

        // Flush the first black Solar Minimal frame into GRAM while DISPON is
        // still off and brightness is 0, then turn the panel on cleanly with zero white flash.
        if (boot_blackout_.load()) {
            SendPanelCmdData(0x51, 0x00);
            lv_obj_invalidate(lv_screen_active());
            lv_obj_invalidate(lv_layer_top());
            lv_refr_now(display_);
            vTaskDelay(pdMS_TO_TICKS(5));
            esp_lcd_panel_disp_on_off(panel_, true);
            vTaskDelay(pdMS_TO_TICKS(20));
            boot_blackout_.store(false);
            if (on_panel_wake_) {
                on_panel_wake_();
            }
        }
    }

    // The text font is replaced (and the old one freed) when assets finish
    // loading; SetTextFont() rebinds styles through SetTheme(), so follow it here.
    virtual void SetTheme(Theme* theme) override {
        LcdDisplay::SetTheme(theme);
        auto lvgl_theme = static_cast<LvglTheme*>(theme);
        if (lvgl_theme != nullptr && lvgl_theme->text_font() != nullptr) {
            DisplayLockGuard lock(this);
            watch_ui_.SetTextFont(lvgl_theme->text_font()->font());
        }
    }

    virtual void SetChatMessage(const char* role, const char* content) override {
        LcdDisplay::SetChatMessage(role, content);
        DisplayLockGuard lock(this);
        watch_ui_.SetChatMessage(role, content);
    }

    virtual void ClearChatMessages() override {
        LcdDisplay::ClearChatMessages();
        DisplayLockGuard lock(this);
        watch_ui_.ClearChatMessages();
    }

    virtual bool SetEmotion(const char* emotion) override {
        bool ok = LcdDisplay::SetEmotion(emotion);
        DisplayLockGuard lock(this);
        watch_ui_.SetEmotion(emotion);
        return ok;
    }

    virtual void ShowNotification(const char* notification, int duration_ms = 3000) override {
        LcdDisplay::ShowNotification(notification, duration_ms);
        DisplayLockGuard lock(this);
        if (notification != nullptr && notification[0] != '\0') {
            watch_ui_.SetChatMessage("system", notification);
        }
    }

    void SetWakeBrightnessCallback(std::function<void()> cb) {
        on_panel_wake_ = std::move(cb);
    }

    void SetStandbySleepCallback(std::function<void(bool manual)> cb) {
        on_panel_sleep_ = std::move(cb);
    }

    // Switches the AMOLED supply (AXP2101 ALDO2). Called with the display lock held.
    void SetPanelPowerCallback(std::function<void(bool on)> cb) {
        panel_power_ = std::move(cb);
    }

    // Long standby: cut the panel supply entirely (SLPIN alone still leaves the
    // panel powered). The next PanelWake() restores it and re-initializes the
    // panel, which costs ~300 ms instead of ~120 ms.
    void CutPanelPower() {
        DisplayLockGuard lock(this);
        if (!screen_off_.load() || panel_power_cut_ || !panel_power_) {
            return;
        }
        SendPanelCmdData(0x51, 0x00);
        panel_power_(false);
        panel_power_cut_ = true;
        ESP_LOGI(TAG, "Panel supply OFF (ALDO2)");
    }

    void SetSystemActionCallbacks(std::function<void()> on_wifi_config,
                                  std::function<void()> on_power_off) {
        on_wifi_config_ = std::move(on_wifi_config);
        on_power_off_ = std::move(on_power_off);
    }

    bool IsScreenOff() const {
        return screen_off_.load();
    }

    bool IsPanelVisible() const {
        return !screen_off_.load() && !boot_blackout_.load();
    }

    bool KeepAwakeOnUsb() const {
        return watch_ui_.KeepAwakeOnUsb();
    }

    void SleepNow(bool manual) {
        if (screen_off_.load()) {
            return;
        }
        DisplayLockGuard lock(this);
        watch_ui_.SleepNow(manual);
    }

    void WakeUp(bool for_assistant, bool from_touch = false) {
        if (!screen_off_.load()) {
            return;
        }
        DisplayLockGuard lock(this);
        watch_ui_.Wake(for_assistant, from_touch);
    }

    // ---- Stopwatch / countdown (voice tools and alarm) ----
    void SetTimerAlarmCallback(std::function<void()> cb) {
        watch_ui_.SetTimerAlarmCallback(std::move(cb));
    }
    bool IsTimerRinging() const { return watch_ui_.IsTimerRinging(); }
    void ShowTimerAlarm() {
        DisplayLockGuard lock(this);
        watch_ui_.ShowTimerAlarm();
    }
    void StopTimerAlarm() {
        DisplayLockGuard lock(this);
        watch_ui_.StopTimerAlarm();
    }
    void StartTimer(int seconds) {
        DisplayLockGuard lock(this);
        watch_ui_.StartTimer(seconds);
    }
    void CancelTimer() {
        DisplayLockGuard lock(this);
        watch_ui_.CancelTimer();
    }
    void StopwatchAction(const std::string& action) {
        DisplayLockGuard lock(this);
        if (action == "start") {
            watch_ui_.StopwatchStart();
        } else if (action == "pause") {
            watch_ui_.StopwatchPause();
        } else {
            watch_ui_.StopwatchReset();
        }
    }
    void GetTimerStatus(int& timer_remaining_s, int& stopwatch_s) {
        DisplayLockGuard lock(this);
        timer_remaining_s = watch_ui_.TimerRemainingSeconds();
        stopwatch_s = watch_ui_.StopwatchSeconds();
    }

    void ShowAssistantPage() {
        DisplayLockGuard lock(this);
        watch_ui_.ShowAssistantPage();
    }

private:
    void SendPanelCmd(uint8_t cmd) {
        int lcd_cmd = (LCD_OPCODE_WRITE_CMD << 24) | ((cmd & 0xFF) << 8);
        esp_lcd_panel_io_tx_param(panel_io_, lcd_cmd, nullptr, 0);
    }

    void SendPanelCmdData(uint8_t cmd, uint8_t data) {
        int lcd_cmd = (LCD_OPCODE_WRITE_CMD << 24) | ((cmd & 0xFF) << 8);
        esp_lcd_panel_io_tx_param(panel_io_, lcd_cmd, &data, 1);
    }

    // Caller must hold the LVGL/display lock.
    void PanelSleep(bool manual) {
        if (screen_off_.load()) {
            return;
        }
        lv_display_enable_invalidation(display_, false);
        if (lv_timer_t* refr = lv_display_get_refr_timer(display_)) {
            lv_timer_pause(refr);
        }
        screen_off_.store(true);
        // Zero brightness before DISPOFF/SLPIN so SH8601 never flashes on next wake.
        SendPanelCmdData(0x51, 0x00);
        esp_lcd_panel_disp_on_off(panel_, false);
        vTaskDelay(pdMS_TO_TICKS(20));
        SendPanelCmd(0x10);  // SH8601 SLPIN (powers down AMOLED booster)
        sleep_enter_us_ = esp_timer_get_time();
        ESP_LOGI(TAG, "Display OFF (%s)", manual ? "power button" : "inactivity");
        if (on_panel_sleep_) {
            on_panel_sleep_(manual);
        }
    }

    // Caller must hold the LVGL/display lock.
    void PanelWake(std::function<void()> before_disp_on) {
        if (!screen_off_.load()) {
            return;
        }
        if (panel_power_cut_) {
            // Supply was cut: power up, hardware reset and run the full init again
            // (init includes SLPOUT + 120 ms and leaves DISPOFF with brightness 0).
            panel_power_(true);
            vTaskDelay(pdMS_TO_TICKS(20));
            esp_lcd_panel_reset(panel_);
            esp_lcd_panel_init(panel_);
            esp_lcd_panel_invert_color(panel_, false);
            esp_lcd_panel_mirror(panel_, mirror_x_, mirror_y_);
            panel_power_cut_ = false;
            ESP_LOGI(TAG, "Panel supply ON, panel re-initialized");
        } else {
            // MIPI DCS requires >=120 ms between SLPIN and SLPOUT.
            int64_t since_sleep_ms = (esp_timer_get_time() - sleep_enter_us_) / 1000;
            if (since_sleep_ms < 120) {
                vTaskDelay(pdMS_TO_TICKS(120 - since_sleep_ms));
            }

            SendPanelCmd(0x11);  // SH8601 SLPOUT
            // Wait the full 120 ms SH8601 stabilization before writing GRAM, keeping
            // brightness at 0 so the panel cannot emit a white flash.
            vTaskDelay(pdMS_TO_TICKS(120));
        }
        SendPanelCmdData(0x51, 0x00);

        lv_display_enable_invalidation(display_, true);
        if (lv_timer_t* refr = lv_display_get_refr_timer(display_)) {
            lv_timer_resume(refr);
        }
        if (before_disp_on) {
            before_disp_on();
        }
        // Flush the fresh UI frame to GRAM while DISPON is still off and brightness is 0.
        lv_obj_invalidate(lv_screen_active());
        lv_obj_invalidate(lv_layer_top());
        lv_refr_now(display_);
        vTaskDelay(pdMS_TO_TICKS(5));  // Let final QSPI DMA strip finish

        esp_lcd_panel_disp_on_off(panel_, true);  // DISPON at brightness 0
        vTaskDelay(pdMS_TO_TICKS(20));            // Scan 1 clean frame before lighting pixels
        screen_off_.store(false);
        if (on_panel_wake_) {
            on_panel_wake_();
        }
        lv_display_trigger_activity(display_);
        ESP_LOGI(TAG, "Display ON");
    }

    WatchUi watch_ui_;
    std::atomic<bool> screen_off_{false};
    std::atomic<bool> boot_blackout_{true};
    bool mirror_x_;
    bool mirror_y_;
    bool panel_power_cut_ = false;  // guarded by the display lock
    std::function<void(bool on)> panel_power_;
    int64_t sleep_enter_us_ = 0;
    std::function<void()> on_panel_wake_;
    std::function<void(bool manual)> on_panel_sleep_;
    std::function<void()> on_wifi_config_;
    std::function<void()> on_power_off_;
};

class CustomBacklight : public Backlight {
public:
    CustomBacklight(esp_lcd_panel_io_handle_t panel_io, CustomLcdDisplay* display)
        : Backlight(), panel_io_(panel_io), display_(display) {}

    // Load saved brightness from NVS without lighting the panel yet (boot blackout).
    void LoadSavedBrightness() {
        Settings settings("display");
        int saved = settings.GetInt("brightness", 75);
        if (saved <= 0 || saved > 100) {
            saved = 75;
        }
        brightness_ = static_cast<uint8_t>(saved);
        target_brightness_ = brightness_;
    }

    // Caller must already hold the display lock (invoked right after DISPON).
    void ApplyBrightnessNow() {
        if (transition_timer_ != nullptr) {
            esp_timer_stop(transition_timer_);
        }
        uint8_t b = target_brightness_ > 0 ? target_brightness_ : brightness_;
        if (b == 0) {
            Settings settings("display");
            int saved = settings.GetInt("brightness", 75);
            b = (saved > 0 && saved <= 100) ? static_cast<uint8_t>(saved) : 75;
        }
        brightness_ = b;
        target_brightness_ = b;
        WriteBrightnessReg(b);
    }

protected:
    esp_lcd_panel_io_handle_t panel_io_;
    CustomLcdDisplay* display_;

    void WriteBrightnessReg(uint8_t brightness) {
        uint8_t data[1] = {static_cast<uint8_t>((255 * brightness) / 100)};
        int lcd_cmd = 0x51;
        lcd_cmd &= 0xff;
        lcd_cmd <<= 8;
        lcd_cmd |= LCD_OPCODE_WRITE_CMD << 24;
        esp_lcd_panel_io_tx_param(panel_io_, lcd_cmd, &data, sizeof(data));
    }

    virtual void SetBrightnessImpl(uint8_t brightness) override {
        if (display_ != nullptr && !display_->IsPanelVisible()) {
            return;
        }
        auto display = Board::GetInstance().GetDisplay();
        DisplayLockGuard lock(display);
        if (display_ != nullptr && !display_->IsPanelVisible()) {
            return;
        }
        WriteBrightnessReg(brightness);
    }
};

class WaveshareEsp32s3TouchAMOLED2inch06 : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_;
    Pmic* pmic_ = nullptr;
    PowerSaveButton boot_button_;
    CustomLcdDisplay* display_ = nullptr;
    CustomBacklight* backlight_ = nullptr;
    lv_indev_t* touch_indev_ = nullptr;
    TaskHandle_t standby_task_ = nullptr;
    std::mutex standby_mutex_;
    std::atomic<bool> in_light_sleep_{false};
    bool standby_active_ = false;
    int64_t standby_since_us_ = 0;
    bool manual_standby_ = false;
    bool was_discharging_on_sleep_ = false;
    bool wake_word_was_running_ = false;
    Pcf85063* rtc_ = nullptr;
    int64_t time_offset_us_ = 0;   // system time minus esp_timer, see RtcHousekeeping()
    bool firmware_checked_ = false;
    std::vector<lv_timer_t*> standby_paused_timers_;

    static void TouchIntIsr(void* arg) {
        auto* self = static_cast<WaveshareEsp32s3TouchAMOLED2inch06*>(arg);
        if (self->in_light_sleep_.load(std::memory_order_relaxed)) {
            // One-shot during LOW_LEVEL Light Sleep wakeup: immediately disable
            // the level interrupt to prevent an ISR storm until restored.
            gpio_intr_disable(kTouchIntPin);
            BaseType_t woken = pdFALSE;
            if (self->standby_task_ != nullptr) {
                xTaskNotifyFromISR(self->standby_task_, kEvtTouchWake, eSetBits, &woken);
            }
            if (woken) {
                portYIELD_FROM_ISR();
            }
            return;
        }
        if (self->touch_indev_ != nullptr) {
            lvgl_port_task_wake(LVGL_PORT_EVENT_TOUCH, self->touch_indev_);
        }
    }

    void ConfigureActivePm() {
#if CONFIG_PM_ENABLE
        esp_pm_config_t pm_config = {
            .max_freq_mhz = 240,
            .min_freq_mhz = 240,
            .light_sleep_enable = false,
        };
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_pm_configure(&pm_config));
#endif
    }

    // Caller holds standby_mutex_. Timers already paused (e.g. the display refresh
    // timer paused by PanelSleep) are left alone and resumed by their owner.
    void PauseLvglTimers() {
        DisplayLockGuard lock(display_);
        standby_paused_timers_.clear();
        for (lv_timer_t* t = lv_timer_get_next(nullptr); t != nullptr; t = lv_timer_get_next(t)) {
            if (!lv_timer_get_paused(t)) {
                lv_timer_pause(t);
                standby_paused_timers_.push_back(t);
            }
        }
    }

    // Caller holds standby_mutex_. Only resumes timers that still exist.
    void ResumeLvglTimers() {
        DisplayLockGuard lock(display_);
        for (lv_timer_t* t = lv_timer_get_next(nullptr); t != nullptr; t = lv_timer_get_next(t)) {
            for (lv_timer_t* paused : standby_paused_timers_) {
                if (paused == t) {
                    lv_timer_resume(t);
                    break;
                }
            }
        }
        standby_paused_timers_.clear();
    }

    void EnterStandby(bool manual) {
        auto& app = Application::GetInstance();
        // Pause wake word detection before acquiring standby_mutex_ (allows AudioInputTask
        // to finish its current read cleanly without blocking wake requests).
        auto& audio_service = app.GetAudioService();
        bool was_ww = audio_service.IsWakeWordRunning();
        if (was_ww) {
            audio_service.EnableWakeWordDetection(false);
            vTaskDelay(pdMS_TO_TICKS(100));
        }

        std::lock_guard<std::mutex> lock(standby_mutex_);
        if (standby_active_) {
            return;
        }
        bool discharging = pmic_->IsDischarging();
        bool blocked_by_usb = !manual && (display_ != nullptr && display_->KeepAwakeOnUsb()) && !discharging;
        // Abort standby if woken up, plugged into USB (for auto-sleep), or assistant became busy.
        if (display_ == nullptr || !display_->IsScreenOff() || blocked_by_usb ||
            !app.CanEnterSleepMode()) {
            if (was_ww) {
                audio_service.EnableWakeWordDetection(true);
            }
            if (!manual && display_ != nullptr && display_->IsScreenOff()) {
                display_->WakeUp(false, false);
            }
            return;
        }

        wake_word_was_running_ = was_ww;
        manual_standby_ = manual;
        was_discharging_on_sleep_ = discharging;

        // Close ES7210/ES8311/PA and disable I2S channels so I2S releases its PM locks.
        GetWatchAudioCodec()->SuspendForSleep();

        // Pause every running LVGL timer, then stop the port's tick esp_timer.
        // lvgl_port_stop() alone only disables the timer core, which makes
        // lv_timer_handler() return 1 ms and busy-loops the LVGL task (the CPU then
        // never stays idle long enough for Light Sleep). With all timers paused
        // the handler reports LV_NO_TIMER_READY and the task sleeps until touch.
        PauseLvglTimers();
        lvgl_port_stop();
        lv_timer_enable(true);

        // Arm level-triggered GPIO wakeup on the touch interrupt pin for Light Sleep.
        in_light_sleep_.store(true);
        if (touch_indev_ != nullptr) {
            gpio_wakeup_enable(kTouchIntPin, GPIO_INTR_LOW_LEVEL);
            esp_sleep_enable_gpio_wakeup();
            if (gpio_get_level(kTouchIntPin) == 0 && standby_task_ != nullptr) {
                // Finger is already touching right now — wake immediately.
                gpio_intr_disable(kTouchIntPin);
                xTaskNotify(standby_task_, kEvtTouchWake, eSetBits);
            }
        }

#if CONFIG_PM_ENABLE
        esp_pm_config_t pm_config = {
            .max_freq_mhz = 240,
            .min_freq_mhz = 40,
            .light_sleep_enable = true,
        };
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_pm_configure(&pm_config));
#endif
        standby_active_ = true;
        standby_since_us_ = esp_timer_get_time();
        ESP_LOGI(TAG, "Light Sleep standby active (audio/LVGL paused, Wi-Fi connected)");
    }

    void ExitStandby(bool for_assistant, bool from_touch) {
        std::lock_guard<std::mutex> lock(standby_mutex_);
        if (standby_active_) {
            // Immediately return to full 240 MHz before waking display for fastest response.
            ConfigureActivePm();

            if (touch_indev_ != nullptr) {
                gpio_wakeup_disable(kTouchIntPin);
                gpio_set_intr_type(kTouchIntPin, GPIO_INTR_NEGEDGE);
                in_light_sleep_.store(false);
                gpio_intr_enable(kTouchIntPin);
            } else {
                in_light_sleep_.store(false);
            }

            lvgl_port_resume();
            ResumeLvglTimers();
            standby_active_ = false;
            manual_standby_ = false;
        }

        // Wake the AMOLED panel FIRST so the user sees the clock immediately (~120 ms).
        if (display_ != nullptr && display_->IsScreenOff()) {
            display_->WakeUp(for_assistant, from_touch);
        }

        // Resume I2S & wake word right after the screen is visible.
        GetWatchAudioCodec()->ResumeFromSleep();
        if (wake_word_was_running_) {
            wake_word_was_running_ = false;
            Application::GetInstance().GetAudioService().EnableWakeWordDetection(true);
        }
    }

    // ---- RTC: restore time at boot, follow network time, correct sleep drift ----
    // System time and esp_timer share the same counter, so (system - esp_timer)
    // only changes when someone calls settimeofday(): that is how a network time
    // update is told apart from the slow drift of the internal RC clock.
    static int64_t SystemMinusTimerUs() {
        struct timeval tv;
        gettimeofday(&tv, nullptr);
        return static_cast<int64_t>(tv.tv_sec) * 1000000 + tv.tv_usec - esp_timer_get_time();
    }

    static bool TimeLooksValid(time_t t) {
        struct tm tm_v;
        gmtime_r(&t, &tm_v);
        return tm_v.tm_year + 1900 >= 2024;
    }

    void SetSystemTime(time_t t) {
        struct timeval tv = {.tv_sec = t, .tv_usec = 0};
        settimeofday(&tv, nullptr);
        time_offset_us_ = SystemMinusTimerUs();
    }

    void InitializeRtc() {
        rtc_ = Pcf85063::Probe(i2c_bus_);
        if (rtc_ == nullptr) {
            ESP_LOGW(TAG, "RTC PCF85063 not found");
            return;
        }
        time_t t = 0;
        if (rtc_->Read(t)) {
            SetSystemTime(t);
            ESP_LOGI(TAG, "Time restored from RTC");
        } else {
            time_offset_us_ = SystemMinusTimerUs();
            ESP_LOGI(TAG, "RTC has no valid time yet (waiting for network time)");
        }
    }

    void RtcHousekeeping() {
        if (rtc_ == nullptr) {
            return;
        }
        int64_t offset = SystemMinusTimerUs();
        time_t now = time(nullptr);
        int64_t jump = offset - time_offset_us_;
        if (jump > 1500000 || jump < -1500000) {
            // Someone (the network time from the server) set the clock: save it.
            time_offset_us_ = offset;
            if (TimeLooksValid(now) && rtc_->Write(now)) {
                ESP_LOGI(TAG, "Network time saved to RTC");
            }
            return;
        }
        // Otherwise the crystal RTC is the better clock: pull drift back to it.
        time_t rtc_time = 0;
        if (rtc_->Read(rtc_time)) {
            int64_t diff = static_cast<int64_t>(now) - static_cast<int64_t>(rtc_time);
            if (diff >= 2 || diff <= -2) {
                SetSystemTime(rtc_time);
            }
        } else if (TimeLooksValid(now)) {
            rtc_->Write(now);  // RTC lost power: refill it from the system clock
        }
    }

    void MarkFirmwareValidIfPending() {
        if (firmware_checked_ || esp_timer_get_time() < kMarkValidUs) {
            return;
        }
        firmware_checked_ = true;
        const esp_partition_t* running = esp_ota_get_running_partition();
        esp_ota_img_states_t state;
        if (running != nullptr && esp_ota_get_state_partition(running, &state) == ESP_OK &&
            state == ESP_OTA_IMG_PENDING_VERIFY) {
            esp_ota_mark_app_valid_cancel_rollback();
            ESP_LOGI(TAG, "New firmware confirmed after 1 minute of normal operation");
        }
    }

    // Plays the alarm until the user stops it (tap "Parar", power key) or ~15 s pass.
    void RingTimerAlarm() {
        if (display_ == nullptr) {
            return;
        }
        auto& app = Application::GetInstance();
        for (int ring = 0; ring < 12 && display_->IsTimerRinging(); ring++) {
            app.Schedule([&app]() { app.PlaySound(Lang::Sounds::OGG_EXCLAMATION); });
            for (int i = 0; i < 12 && display_->IsTimerRinging(); i++) {
                vTaskDelay(pdMS_TO_TICKS(100));
                if (pmic_ != nullptr && pmic_->ConsumePowerKeyShortPress()) {
                    display_->StopTimerAlarm();
                }
            }
        }
        if (display_->IsTimerRinging()) {
            display_->StopTimerAlarm();
        }
    }

    void StandbyTaskLoop() {
        int64_t last_rtc_check_us = esp_timer_get_time();
        while (true) {
            uint32_t events = 0;
            // While awake: poll AXP2101 Power Key short-press every 150 ms on Core 0.
            // While in Light Sleep standby: wake once per second to check Power Key / USB edge
            // (touch still wakes instantaneously in <2 ms via GPIO38 hardware wakeup).
            TickType_t wait_ticks =
                standby_active_ ? pdMS_TO_TICKS(1000) : pdMS_TO_TICKS(150);
            xTaskNotifyWait(0, 0xFFFFFFFF, &events, wait_ticks);

            int64_t now_us = esp_timer_get_time();
            if (now_us - last_rtc_check_us >= kRtcCheckUs) {
                last_rtc_check_us = now_us;
                RtcHousekeeping();
                MarkFirmwareValidIfPending();
            }

            if (events & kEvtTimerAlarm) {
                // Countdown finished: light the screen on the Timer page and ring.
                ExitStandby(false, false);
                if (display_ != nullptr) {
                    display_->ShowTimerAlarm();
                }
                RingTimerAlarm();
                continue;
            }

            if (events & (kEvtTouchWake | kEvtExternalWake)) {
                bool from_touch = (events & kEvtTouchWake) != 0;
                // Ignore background external wakes if the user manually turned the screen off.
                if (from_touch || !manual_standby_) {
                    ExitStandby(false, from_touch);
                }
                continue;
            }

            bool pwr_clicked = (pmic_ != nullptr) && pmic_->ConsumePowerKeyShortPress();

            if (standby_active_) {
                if (pwr_clicked) {
                    ExitStandby(false, false);
                    continue;
                }
                auto& app = Application::GetInstance();
                bool discharging = pmic_->IsDischarging();
                bool usb_just_plugged = was_discharging_on_sleep_ && !discharging;
                bool keep_awake_usb = (display_ != nullptr && display_->KeepAwakeOnUsb());
                if ((usb_just_plugged && keep_awake_usb) ||
                    (!manual_standby_ && !discharging && keep_awake_usb) ||
                    (!manual_standby_ && !app.CanEnterSleepMode())) {
                    ExitStandby(false, false);
                } else if (display_ != nullptr &&
                           now_us - standby_since_us_ >= kPanelPowerCutUs) {
                    display_->CutPanelPower();  // no-op once already cut
                }
                was_discharging_on_sleep_ = discharging;
                continue;
            }

            if (pwr_clicked && display_ != nullptr) {
                if (display_->IsScreenOff()) {
                    ExitStandby(false, false);
                } else {
                    display_->SleepNow(true);
                }
                continue;
            }

            if (events & (kEvtEnterStandby | kEvtEnterStandbyManual)) {
                EnterStandby((events & kEvtEnterStandbyManual) != 0);
            }
        }
    }

    void InitializeStandbyTask() {
        xTaskCreatePinnedToCore(
            [](void* arg) {
                static_cast<WaveshareEsp32s3TouchAMOLED2inch06*>(arg)->StandbyTaskLoop();
            },
            "watch_standby", 4096, this, 3, &standby_task_, 0);
    }

    void InitializeCodecI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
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
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                ExitStandby(false, false);
                EnterWifiConfigMode();
                return;
            }
            ExitStandby(true, false);
            if (display_ != nullptr) {
                display_->ShowAssistantPage();
            }
            app.ToggleChatState();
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

    void InitializeSH8601Display() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = EXAMPLE_PIN_NUM_LCD_CS;
        io_config.dc_gpio_num = GPIO_NUM_NC;
        io_config.spi_mode = 0;
        io_config.pclk_hz = 80 * 1000 * 1000;  // 80 MHz QSPI for higher frame rate
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 32;
        io_config.lcd_param_bits = 8;
        io_config.flags.quad_mode = true;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &panel_io));

        ESP_LOGD(TAG, "Install LCD driver");
        const sh8601_vendor_config_t vendor_config = {
            .init_cmds = &vendor_specific_init[0],
            .init_cmds_size = sizeof(vendor_specific_init) / sizeof(sh8601_lcd_init_cmd_t),
            .flags = {
                .use_qspi_interface = 1,
            }};

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = EXAMPLE_PIN_NUM_LCD_RST;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        panel_config.vendor_config = (void* )&vendor_config;
        ESP_ERROR_CHECK(esp_lcd_new_panel_sh8601(panel_io, &panel_config, &panel));
        esp_lcd_panel_set_gap(panel, 0x16, 0);
        esp_lcd_panel_reset(panel);
        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, false);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        display_ = new CustomLcdDisplay(panel_io, panel,
                                        DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y,
                                        DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
        backlight_ = new CustomBacklight(panel_io, display_);
        backlight_->LoadSavedBrightness();
        display_->SetWakeBrightnessCallback([this]() { backlight_->ApplyBrightnessNow(); });
        display_->SetPanelPowerCallback([this](bool on) {
            if (pmic_ != nullptr) {
                pmic_->SetPanelPower(on);
            }
        });
        display_->SetTimerAlarmCallback([this]() {
            if (standby_task_ != nullptr) {
                xTaskNotify(standby_task_, kEvtTimerAlarm, eSetBits);
            }
        });
        display_->SetStandbySleepCallback([this](bool manual) {
            if (standby_task_ != nullptr) {
                xTaskNotify(standby_task_,
                            manual ? kEvtEnterStandbyManual : kEvtEnterStandby, eSetBits);
            }
        });
        display_->SetSystemActionCallbacks(
            [this]() { EnterWifiConfigMode(); },
            [this]() {
                if (pmic_ != nullptr) {
                    pmic_->PowerOff();
                }
            });
    }

    void InitializeTouch() {
        if (ESP_ERROR_CHECK_WITHOUT_ABORT(
                AddAmoled206Touch(i2c_bus_, kTouchResetPin, kTouchIntPin)) == ESP_OK) {
            DisplayLockGuard lock(display_);
            touch_indev_ = lv_indev_get_next(nullptr);
            if (touch_indev_ != nullptr) {
                // Snappier smartwatch swipe physics: lower dead-zone + brisk throw momentum.
                lv_indev_set_scroll_limit(touch_indev_, 5);
                lv_indev_set_scroll_throw(touch_indev_, 16);
            }
            // Replace the touch GPIO ISR with our Light Sleep-aware one-shot wrapper.
            ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_isr_handler_add(kTouchIntPin, TouchIntIsr, this));
        }
    }

    void InitializeTools() {
        auto &mcp_server = McpServer::GetInstance();
        mcp_server.AddTool("self.system.reconfigure_wifi",
            "End this conversation and enter WiFi configuration mode.\n"
            "**CAUTION** You must ask the user to confirm this action.",
            PropertyList(), [this](const PropertyList& properties) {
                EnterWifiConfigMode();
                return true;
            });
        mcp_server.AddTool("self.watch.timer.start",
            "Start the watch countdown timer (shown on the watch's Timer page; it rings and "
            "lights the screen when it ends). Use for requests like 'timer de 10 minutos'.",
            PropertyList({Property("seconds", kPropertyTypeInteger, 1, 86400)}),
            [this](const PropertyList& properties) -> ToolResult {
                display_->StartTimer(properties["seconds"].value<int>());
                return true;
            });
        mcp_server.AddTool("self.watch.timer.cancel",
            "Cancel the watch countdown timer and stop its alarm if it is ringing.",
            PropertyList(), [this](const PropertyList& properties) -> ToolResult {
                display_->CancelTimer();
                return true;
            });
        mcp_server.AddTool("self.watch.stopwatch.control",
            "Control the watch stopwatch. action: 'start', 'pause' or 'reset'.",
            PropertyList({Property("action", kPropertyTypeString)}),
            [this](const PropertyList& properties) -> ToolResult {
                std::string action = properties["action"].value<std::string>();
                if (action != "start" && action != "pause" && action != "reset") {
                    return std::unexpected(std::string("action must be start, pause or reset"));
                }
                display_->StopwatchAction(action);
                return true;
            });
        mcp_server.AddTool("self.watch.timer.get_status",
            "Get the remaining countdown seconds (-1 = no timer) and the stopwatch seconds.",
            PropertyList(), [this](const PropertyList& properties) -> ToolResult {
                int remaining = -1, stopwatch = 0;
                display_->GetTimerStatus(remaining, stopwatch);
                return std::string("{\"timer_remaining_seconds\":") + std::to_string(remaining) +
                       ",\"stopwatch_seconds\":" + std::to_string(stopwatch) + "}";
            });
#if WATCH_ENABLE_LIMITS_PAGE
        mcp_server.AddTool("self.watch.set_limits_server",
            "Set the PC address the watch's 'Limites' page reads AI usage limits from.\n"
            "Use when the user says the limits server/PC IP changed. `address` is an IPv4 "
            "address, optionally with :port (default port 8765), e.g. 192.168.1.20.",
            PropertyList({Property("address", kPropertyTypeString)}),
            [](const PropertyList& properties) -> ToolResult {
                std::string address = properties["address"].value<std::string>();
                if (address.empty() || address.size() > 32 ||
                    address.find_first_not_of("0123456789.:") != std::string::npos) {
                    return std::unexpected(std::string("Invalid address"));
                }
                if (address.find(':') == std::string::npos) {
                    address += ":8765";
                }
                WatchUi::SetLimitsUrl("http://" + address + "/limites.json");
                return true;
            });
#endif
    }

    WatchAudioCodec* GetWatchAudioCodec() {
        static WatchAudioCodec audio_codec(
            i2c_bus_,
            AUDIO_INPUT_SAMPLE_RATE,
            AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK,
            AUDIO_I2S_GPIO_BCLK,
            AUDIO_I2S_GPIO_WS,
            AUDIO_I2S_GPIO_DOUT,
            AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_PA_PIN,
            AUDIO_CODEC_ES8311_ADDR,
            AUDIO_CODEC_ES7210_ADDR,
            AUDIO_INPUT_REFERENCE);
        return &audio_codec;
    }

public:
    WaveshareEsp32s3TouchAMOLED2inch06() : boot_button_(BOOT_BUTTON_GPIO) {
        ConfigureActivePm();
        InitializeCodecI2c();
        InitializeAxp2101();
        InitializeRtc();
        InitializeSpi();
        InitializeSH8601Display();
        InitializeTouch();
        InitializeStandbyTask();
        InitializeButtons();
        InitializeTools();
    }

    virtual AudioCodec* GetAudioCodec() override {
        return GetWatchAudioCodec();
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual Backlight* GetBacklight() override {
        return backlight_;
    }

    virtual bool GetBatteryLevel(int &level, bool &charging, bool &discharging) override {
        charging = pmic_->IsCharging();
        discharging = pmic_->IsDischarging();
        level = pmic_->GetBatteryLevel();
        return true;
    }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level != PowerSaveLevel::LOW_POWER) {
            if (in_light_sleep_.load() || (display_ != nullptr && display_->IsScreenOff())) {
                if (standby_task_ != nullptr) {
                    xTaskNotify(standby_task_, kEvtExternalWake, eSetBits);
                }
            }
        }
        WifiBoard::SetPowerSaveLevel(level);
    }
};

DECLARE_BOARD(WaveshareEsp32s3TouchAMOLED2inch06);
