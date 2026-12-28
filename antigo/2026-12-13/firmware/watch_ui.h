#pragma once

#include <lvgl.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <esp_timer.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

// The "Limites" page (AI usage limits) is paused: see PLANOS.md. Set to 1 to show it.
#ifndef WATCH_ENABLE_LIMITS_PAGE
#define WATCH_ENABLE_LIMITS_PAGE 0
#endif

// Watch-style UI layered on top of the XiaoZhi assistant screen.
//
// Pages (swipe left/right):
//   Clock      - "Solar Minimal" face: subtle time-of-day solar halo at top,
//                crisp native clock font, greeting, minimal Milla/battery footer
//   Assistant  - bespoke "Milla Full Face" Solar AI page: matching solar halo,
//                large expressive blinking/emotion-reactive robot eyes, tap-to-talk,
//                and clean live subtitles for user / Milla / system messages
//   Limits     - (hidden, WATCH_ENABLE_LIMITS_PAGE) AI usage limits from a PC helper
//   Timer      - stopwatch and countdown timer (also controllable by voice)
//   Settings   - native watch settings (brightness, volume, timeout, USB
//                keep-awake, solar color, AEC, Wi-Fi update, Wi-Fi config, power off)
//   System     - battery, Wi-Fi, memory, uptime, firmware
class WatchUi {
public:
    using SleepCallback = std::function<void(bool manual)>;
    // Invokes the supplied prepare callback after panel SLPOUT and before
    // DISPON, so the fresh frame is already in GRAM when the pixels light up.
    using WakeCallback = std::function<void(std::function<void()> before_disp_on)>;
    using ActionCallback = std::function<void()>;

    ~WatchUi();

    // ---- Stopwatch / countdown timer (all require the display lock) ----
    // Called from the esp_timer task when the countdown reaches zero; must not
    // touch LVGL (the board wakes the screen and then calls ShowTimerAlarm()).
    void SetTimerAlarmCallback(ActionCallback cb) { on_timer_alarm_ = std::move(cb); }
    void StartTimer(int seconds);
    void CancelTimer();
    void StopwatchStart();
    void StopwatchPause();
    void StopwatchReset();
    // Switches to the Timer page in "ringing" state (lock held).
    void ShowTimerAlarm();
    // True while the alarm should keep ringing (thread-safe).
    bool IsTimerRinging() const { return timer_ringing_.load(); }
    void StopTimerAlarm();
    // Remaining countdown seconds (-1 when no timer) and stopwatch seconds.
    int TimerRemainingSeconds() const;
    int StopwatchSeconds() const;

    // Must be called with the LVGL/display lock held, after the base UI exists.
    void Create(const lv_font_t* text_font, SleepCallback on_sleep = nullptr,
                WakeCallback on_wake = nullptr, ActionCallback on_wifi_config = nullptr,
                ActionCallback on_power_off = nullptr);
    // Call whenever the theme text font changes (lock held).
    void SetTextFont(const lv_font_t* text_font);
    // Forward live assistant messages & emotions into the custom Milla page (lock held).
    void SetChatMessage(const char* role, const char* content);
    void ClearChatMessages();
    void SetEmotion(const char* emotion);
    // Put the screen to sleep immediately (lock held). manual=true keeps the
    // screen off even while plugged into USB until user wakes it.
    void SleepNow(bool manual = true);
    // Wake the screen if currently sleeping (lock held).
    void Wake(bool for_assistant, bool from_touch = false);
    // Explicitly navigate to the Milla assistant page (e.g. BOOT button press, lock held).
    void ShowAssistantPage();

    // Address of the PC limits server (NVS "watch"/"limits_url", with a default).
    static std::string LimitsUrl();
    static void SetLimitsUrl(const std::string& url);

    bool IsScreenOff() const { return screen_off_; }
    bool IsManualSleep() const { return manual_sleep_; }
    bool KeepAwakeOnUsb() const { return keep_awake_usb_; }

private:
    enum Page {
        kPageClock = 0,
        kPageAssistant,
#if WATCH_ENABLE_LIMITS_PAGE
        kPageLimits,
#endif
        kPageTimer,
        kPageSettings,
        kPageSystem,
        kPageCount,
    };

    enum TimerState {
        kTimerIdle = 0,
        kTimerRunning,
        kTimerPaused,
    };

    static constexpr int kLimitItems = 2;  // Claude, Codex

    struct LimitRow {
        lv_obj_t* name = nullptr;
        lv_obj_t* info = nullptr;
        lv_obj_t* label5 = nullptr;
        lv_obj_t* pct5 = nullptr;
        lv_obj_t* bar5 = nullptr;
        lv_obj_t* label7 = nullptr;
        lv_obj_t* pct7 = nullptr;
        lv_obj_t* bar7 = nullptr;
    };

    struct LimitData {
        std::string name;
        std::string note;
        int h5 = -1;
        int d7 = -1;
        int64_t h5_reset = 0;
        int64_t d7_reset = 0;
        int64_t updated = 0;
    };

    // Solar palette mode (persisted in NVS "watch"/"solar_mode")
    enum SolarMode {
        kSolarAuto = 0,  // Morning amber, Afternoon blue, Night indigo
        kSolarBlue = 1,
        kSolarMint = 2,
        kSolarAmber = 3,
        kSolarCoral = 4,
        kSolarWhite = 5,
        kSolarModeCount = 6,
    };

    lv_obj_t* tileview_ = nullptr;
    lv_obj_t* tiles_[kPageCount] = {};
    lv_obj_t* dots_[kPageCount] = {};
    lv_obj_t* wake_shield_ = nullptr;

    // Clock page (Solar Minimal)
    lv_obj_t* clock_halo_ = nullptr;
    lv_obj_t* clock_arc_ = nullptr;
    lv_obj_t* date_label_ = nullptr;
    lv_obj_t* time_label_ = nullptr;
    lv_obj_t* seconds_label_ = nullptr;
    lv_obj_t* greeting_label_ = nullptr;
    lv_obj_t* clock_milla_dot_ = nullptr;
    lv_obj_t* clock_milla_label_ = nullptr;
    lv_obj_t* battery_label_ = nullptr;

    // Assistant page (Milla Full Face Solar)
    lv_obj_t* ai_halo_ = nullptr;
    lv_obj_t* ai_time_label_ = nullptr;
    lv_obj_t* ai_state_dot_ = nullptr;
    lv_obj_t* ai_state_label_ = nullptr;
    lv_obj_t* ai_face_btn_ = nullptr;
    lv_obj_t* ai_eye_left_ = nullptr;
    lv_obj_t* ai_eye_right_ = nullptr;
    lv_obj_t* ai_mouth_ = nullptr;
    lv_obj_t* ai_role_label_ = nullptr;
    lv_obj_t* ai_msg_label_ = nullptr;

    // Settings page controls
    lv_obj_t* brightness_val_label_ = nullptr;
    lv_obj_t* volume_val_label_ = nullptr;
    lv_obj_t* timeout_val_label_ = nullptr;
    lv_obj_t* usb_awake_switch_ = nullptr;
    lv_obj_t* solar_val_label_ = nullptr;
    lv_obj_t* aec_switch_ = nullptr;
    lv_obj_t* wifi_btn_label_ = nullptr;
    lv_obj_t* poweroff_btn_label_ = nullptr;

    // System page
    lv_obj_t* info_label_ = nullptr;

    // Timer page: "Cronômetro | Timer" tabs, big digits (clock font), controls
    lv_obj_t* tmr_tab_sw_ = nullptr;
    lv_obj_t* tmr_tab_tm_ = nullptr;
    lv_obj_t* tmr_big_label_ = nullptr;
    lv_obj_t* tmr_tenths_label_ = nullptr;
    lv_obj_t* tmr_status_label_ = nullptr;
    lv_obj_t* tmr_adjust_row_ = nullptr;
    lv_obj_t* tmr_start_btn_ = nullptr;
    lv_obj_t* tmr_start_label_ = nullptr;
    int tmr_mode_ = 0;                        // 0 = stopwatch, 1 = countdown
    lv_timer_t* sw_refresh_timer_ = nullptr;  // 100 ms, runs only while visible + running
    bool sw_running_ = false;
    int64_t sw_start_us_ = 0;
    int64_t sw_accum_us_ = 0;
    TimerState tm_state_ = kTimerIdle;
    int tm_set_s_ = 300;                 // chosen duration
    int64_t tm_end_us_ = 0;              // esp_timer time when running
    int64_t tm_remaining_us_ = 0;        // when paused
    esp_timer_handle_t tm_esp_timer_ = nullptr;  // wakes the chip at zero, even in Light Sleep
    std::atomic<bool> timer_ringing_{false};
    bool tm_expired_ = false;            // shows "Tempo esgotado" until reset/start
    ActionCallback on_timer_alarm_;
    uint32_t ota_opened_ms_ = 0;

    // Wi-Fi firmware update overlay (Settings > "Atualizar pelo Wi-Fi")
    lv_obj_t* ota_panel_ = nullptr;
    lv_obj_t* ota_info_label_ = nullptr;
    lv_obj_t* ota_bar_ = nullptr;
    lv_obj_t* ota_status_label_ = nullptr;

    // Limits page. The HTTP request runs in limits_task_ (blocked while idle);
    // results are handed over under limits_mutex_ and applied in Tick().
    LimitRow limit_rows_[kLimitItems] = {};
    lv_obj_t* limits_status_label_ = nullptr;
    TaskHandle_t limits_task_ = nullptr;
    std::mutex limits_mutex_;
    std::vector<LimitData> limits_result_;
    std::string limits_error_;
    bool limits_ready_ = false;
    std::atomic<bool> limits_fetching_{false};
    uint32_t limits_last_req_ms_ = 0;
    bool limits_requested_once_ = false;

    SleepCallback on_sleep_;
    WakeCallback on_wake_;
    ActionCallback on_wifi_config_;
    ActionCallback on_power_off_;

    // Persisted watch settings (NVS namespace "watch")
    uint32_t screen_off_ms_ = 30000;  // 0 = never auto-sleep
    bool keep_awake_usb_ = true;
    int solar_mode_ = kSolarAuto;
    int target_brightness_ = 75;      // tracks desired brightness across rapid +/- taps

    int last_minute_ = -1;
    int last_second_ = -1;
    int last_period_ = -1;            // 0=morning, 1=afternoon, 2=night
    int last_status_ = -1;
    uint32_t tick_count_ = 0;
    uint32_t last_active_ms_ = 0;      // last time the assistant was busy
    uint32_t last_keep_awake_ms_ = 0;  // last time USB/assistant/wake kept screen awake
    uint32_t wifi_confirm_ms_ = 0;     // 2-tap confirmation window for Wi-Fi config
    uint32_t poweroff_confirm_ms_ = 0; // 2-tap confirmation window for Power Off
    bool was_busy_ = false;            // assistant state on the previous tick
    bool blinking_ = false;
    bool screen_off_ = false;
    bool manual_sleep_ = false;
    bool waiting_release_ = false;     // keep wake_shield_ active until wake tap ends
    bool cached_discharging_ = false;
    std::string current_emotion_ = "neutral";
    bool has_chat_msg_ = false;

    void LoadWatchSettings();
    void SaveWatchSettings();
    void ResolveSolarPalette(int period, lv_color_t& accent, lv_color_t& halo_top) const;
    void ApplySolarTheme(int period, bool force);

    void CreateClockPage(lv_obj_t* tile);
    void CreateAssistantPage(lv_obj_t* tile);
    void CreateSettingsPage(lv_obj_t* tile);
    void CreateLimitsPage(lv_obj_t* tile);
    void CreateSystemPage(lv_obj_t* tile);
    void CreateTimerPage(lv_obj_t* tile);
    void UpdateTimerPage();
    void SetTimerMode(int mode);
    void SyncStopwatchRefresh();
    void AdjustTimer(int delta_s);
    void ToggleStartPause();
    void ResetCurrent();
    void CreateOtaPanel();
    void ShowOtaPanel();
    void HideOtaPanel();
    void UpdateOtaPanel();
    static void TimerExpiredCb(void* arg);
    void RequestLimits(bool force);
    void FetchLimits();
    void ApplyLimits();
    void CreatePageDots();
    void CreateWakeShield();

    void EnterScreenSleep(bool manual);
    void ReleaseWakeShield();
    void SyncSettingsUi();
    void ResetConfirmButtons();

    void Tick();
    void UpdateClock(bool force);
    void UpdateBattery();
    void UpdateAssistant(int state, bool force = false);
    void UpdateMillaFace(int state);
    void UpdateSystemPage();
    void UpdateDots();
    int ActivePage() const;
    void GoToPage(int page, bool animate);

    static void TimerCb(lv_timer_t* timer);
    static void TileChangedCb(lv_event_t* e);
    static void WakeShieldCb(lv_event_t* e);
};
