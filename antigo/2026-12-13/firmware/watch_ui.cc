#include "watch_ui.h"

#include "application.h"
#include "audio_codec.h"
#include "backlight.h"
#include "board.h"
#include "settings.h"

#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/idf_additions.h>

#include "watch_ota.h"

#include <cJSON.h>

#include <cstdio>
#include <cstring>
#include <ctime>

#define TAG "WatchUi"

LV_FONT_DECLARE(watch_clock_font_118);

namespace {

// How long (ms) without touch and without an active conversation before the
// watch goes back to the clock page.
constexpr uint32_t kReturnHomeMs = 20000;
constexpr uint32_t kTimerPeriodMs = 500;
constexpr uint32_t kConfirmWindowMs = 4000;

// Limits page: PC helper address (limites/servidor_limites.py) and refresh pacing.
// Requests only happen while the page is visible and the screen is on.
constexpr const char* kDefaultLimitsUrl = "http://192.168.1.17:8765/limites.json";
constexpr uint32_t kLimitsRefreshMs = 60000;   // while the page stays open
constexpr uint32_t kLimitsMinGapMs = 15000;    // when re-entering the page
constexpr size_t kLimitsMaxBody = 8192;

// Allowed screen-off timeout options (seconds; 0 = never auto-sleep).
constexpr int kTimeoutOptionsSec[] = {15, 30, 60, 120, 0};

// Colors (AMOLED: pure black keeps pixels off and maximizes battery life)
const lv_color_t kBg = lv_color_hex(0x000000);
const lv_color_t kCard = lv_color_hex(0x12151A);
const lv_color_t kCardBorder = lv_color_hex(0x262B36);
const lv_color_t kBtnBg = lv_color_hex(0x1E2430);
const lv_color_t kBtnPressed = lv_color_hex(0x2D3748);
const lv_color_t kText = lv_color_hex(0xFFFFFF);
const lv_color_t kSoft = lv_color_hex(0xD5DBE5);
const lv_color_t kMuted = lv_color_hex(0x7D8594);
const lv_color_t kDim = lv_color_hex(0x525A68);
const lv_color_t kTrack = lv_color_hex(0x1C1F24);

// Solar & state accents
const lv_color_t kBlue = lv_color_hex(0x6EA8FF);
const lv_color_t kBlueBg = lv_color_hex(0x152236);
const lv_color_t kBlueHalo = lv_color_hex(0x0F2D57);

const lv_color_t kMint = lv_color_hex(0x3DDC97);
const lv_color_t kMintHalo = lv_color_hex(0x0B3829);

const lv_color_t kAmber = lv_color_hex(0xF6AD55);
const lv_color_t kAmberHalo = lv_color_hex(0x472909);

const lv_color_t kIndigo = lv_color_hex(0x8B9BFF);
const lv_color_t kIndigoHalo = lv_color_hex(0x1E194D);

const lv_color_t kCoral = lv_color_hex(0xFF6B6B);
const lv_color_t kCoralHalo = lv_color_hex(0x4A161A);

const lv_color_t kWhiteAccent = lv_color_hex(0xE8ECF2);
const lv_color_t kWhiteHalo = lv_color_hex(0x262B34);

const lv_color_t kRed = lv_color_hex(0xFF5A5A);
const lv_color_t kRedBg = lv_color_hex(0x2B1519);

// Milla Full Face eye geometry
constexpr int kFullEyeW = 50;
constexpr int kFullEyeH = 92;
constexpr int kFullEyeBlinkH = 10;

const char* const kWeekdays[] = {"Dom", "Seg", "Ter", "Qua", "Qui", "Sex", "Sáb"};

bool IsBusyState(DeviceState state) {
    switch (state) {
        case kDeviceStateWifiConfiguring:
        case kDeviceStateConnecting:
        case kDeviceStateListening:
        case kDeviceStateSpeaking:
        case kDeviceStateNotifying:
        case kDeviceStateUpgrading:
        case kDeviceStateActivating:
        case kDeviceStateAudioTesting:
        case kDeviceStateFatalError:
            return true;
        default:
            return false;
    }
}

const char* StatusText(DeviceState state) {
    switch (state) {
        case kDeviceStateStarting:
            return "Iniciando...";
        case kDeviceStateWifiConfiguring:
            return "Configurar Wi-Fi";
        case kDeviceStateIdle:
            return "Pronta";
        case kDeviceStateConnecting:
            return "Conectando...";
        case kDeviceStateListening:
            return "Ouvindo...";
        case kDeviceStateSpeaking:
            return "Falando...";
        case kDeviceStateNotifying:
            return "Aviso";
        case kDeviceStateUpgrading:
            return "Atualizando...";
        case kDeviceStateActivating:
            return "Ativando...";
        case kDeviceStateFatalError:
            return "Erro";
        default:
            return "";
    }
}

const char* BatterySymbol(int level, bool charging) {
    if (charging) return LV_SYMBOL_CHARGE;
    if (level >= 90) return LV_SYMBOL_BATTERY_FULL;
    if (level >= 65) return LV_SYMBOL_BATTERY_3;
    if (level >= 40) return LV_SYMBOL_BATTERY_2;
    if (level >= 15) return LV_SYMBOL_BATTERY_1;
    return LV_SYMBOL_BATTERY_EMPTY;
}

const char* TimeoutText(uint32_t ms) {
    if (ms == 0) return "Nunca";
    if (ms <= 15000) return "15s";
    if (ms <= 30000) return "30s";
    if (ms <= 60000) return "60s";
    return "2 min";
}

const char* SolarModeText(int mode) {
    switch (mode) {
        case 1: return "Azul";
        case 2: return "Verde";
        case 3: return "Âmbar";
        case 4: return "Coral";
        case 5: return "Branco";
        default: return "Auto";
    }
}

int PeriodFromHour(int hour) {
    if (hour >= 5 && hour < 12) return 0;   // Manhã
    if (hour >= 12 && hour < 18) return 1;  // Tarde
    return 2;                               // Noite
}

const char* GreetingForPeriod(int period) {
    switch (period) {
        case 0: return "Bom dia";
        case 1: return "Boa tarde";
        default: return "Boa noite";
    }
}

// font == nullptr: inherit the theme text font from the tileview (it can be
// replaced at runtime when assets load, so we must not keep its raw pointer).
lv_obj_t* MakeLabel(lv_obj_t* parent, const lv_font_t* font, lv_color_t color) {
    lv_obj_t* label = lv_label_create(parent);
    if (font != nullptr) {
        lv_obj_set_style_text_font(label, font, 0);
    }
    lv_obj_set_style_text_color(label, color, 0);
    return label;
}

void StyleOpaqueTile(lv_obj_t* tile) {
    lv_obj_set_style_bg_color(tile, kBg, 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(tile, 0, 0);
    lv_obj_set_style_pad_all(tile, 0, 0);
    lv_obj_set_scrollbar_mode(tile, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
}

// Subtle vertical top solar halo fading cleanly into pure #000000 AMOLED black.
lv_obj_t* MakeSolarHalo(lv_obj_t* parent, int height, lv_color_t top_color) {
    lv_obj_t* halo = lv_obj_create(parent);
    lv_obj_set_pos(halo, 0, 0);
    lv_obj_set_size(halo, LV_PCT(100), height);
    lv_obj_set_style_radius(halo, 0, 0);
    lv_obj_set_style_border_width(halo, 0, 0);
    lv_obj_set_style_pad_all(halo, 0, 0);
    lv_obj_set_style_bg_opa(halo, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(halo, top_color, 0);
    lv_obj_set_style_bg_grad_color(halo, kBg, 0);
    lv_obj_set_style_bg_grad_dir(halo, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_main_stop(halo, 0, 0);
    lv_obj_set_style_bg_grad_stop(halo, 255, 0);
    lv_obj_remove_flag(halo, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(halo, LV_OBJ_FLAG_SCROLLABLE);
    return halo;
}

lv_obj_t* MakeSettingsRow(lv_obj_t* parent, const char* title) {
    lv_obj_t* row = lv_obj_create(parent);
    lv_obj_set_size(row, 366, 64);
    lv_obj_set_style_radius(row, 18, 0);
    lv_obj_set_style_bg_color(row, kCard, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, kCardBorder, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_pad_left(row, 16, 0);
    lv_obj_set_style_pad_right(row, 12, 0);
    lv_obj_set_style_pad_top(row, 0, 0);
    lv_obj_set_style_pad_bottom(row, 0, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_SCROLL_CHAIN);

    lv_obj_t* lbl = MakeLabel(row, nullptr, kText);
    lv_label_set_text(lbl, title);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);
    return row;
}

lv_obj_t* MakeSmallBtn(lv_obj_t* parent, const char* text, int w, int h, lv_color_t bg,
                       lv_color_t border, lv_color_t fg) {
    lv_obj_t* btn = lv_button_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_bg_color(btn, bg, 0);
    lv_obj_set_style_bg_color(btn, kBtnPressed, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, border, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_outline_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_SCROLL_CHAIN);

    lv_obj_t* lbl = MakeLabel(btn, nullptr, fg);
    lv_label_set_text(lbl, text);
    lv_obj_center(lbl);
    return btn;
}

lv_obj_t* MakeSwitch(lv_obj_t* parent) {
    lv_obj_t* sw = lv_switch_create(parent);
    lv_obj_set_size(sw, 62, 34);
    lv_obj_set_style_bg_color(sw, kTrack, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sw, kMint,
                              static_cast<lv_style_selector_t>(LV_PART_INDICATOR) | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(sw, kText, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(sw, 0, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(sw, 0, LV_PART_INDICATOR);
    lv_obj_set_style_shadow_width(sw, 0, LV_PART_KNOB);
    lv_obj_set_style_outline_width(sw, 0, LV_PART_MAIN);
    lv_obj_set_style_anim_duration(sw, 0, LV_PART_MAIN);
    lv_obj_add_flag(sw, LV_OBJ_FLAG_SCROLL_CHAIN);
    return sw;
}

}  // namespace

void WatchUi::LoadWatchSettings() {
    {
        Settings settings("watch", false);
        int timeout_s = settings.GetInt("screen_off_s", 30);
        if (timeout_s < 0 || timeout_s > 600) {
            timeout_s = 30;
        }
        screen_off_ms_ = static_cast<uint32_t>(timeout_s) * 1000U;
        keep_awake_usb_ = settings.GetBool("usb_awake", true);
        int sm = settings.GetInt("solar_mode", kSolarAuto);
        solar_mode_ = (sm >= 0 && sm < kSolarModeCount) ? sm : kSolarAuto;
    }
    {
        Settings display_settings("display", false);
        int b = display_settings.GetInt("brightness", 75);
        target_brightness_ = (b > 0 && b <= 100) ? b : 75;
    }
}

void WatchUi::SaveWatchSettings() {
    Settings settings("watch", true);
    settings.SetInt("screen_off_s", static_cast<int>(screen_off_ms_ / 1000U));
    settings.SetBool("usb_awake", keep_awake_usb_);
    settings.SetInt("solar_mode", solar_mode_);
}

void WatchUi::ResolveSolarPalette(int period, lv_color_t& accent, lv_color_t& halo_top) const {
    switch (solar_mode_) {
        case kSolarBlue:
            accent = kBlue;
            halo_top = kBlueHalo;
            return;
        case kSolarMint:
            accent = kMint;
            halo_top = kMintHalo;
            return;
        case kSolarAmber:
            accent = kAmber;
            halo_top = kAmberHalo;
            return;
        case kSolarCoral:
            accent = kCoral;
            halo_top = kCoralHalo;
            return;
        case kSolarWhite:
            accent = kWhiteAccent;
            halo_top = kWhiteHalo;
            return;
        case kSolarAuto:
        default:
            if (period == 0) {
                accent = kAmber;
                halo_top = kAmberHalo;
            } else if (period == 1) {
                accent = kBlue;
                halo_top = kBlueHalo;
            } else {
                accent = kIndigo;
                halo_top = kIndigoHalo;
            }
            return;
    }
}

void WatchUi::ApplySolarTheme(int period, bool force) {
    if (!force && period == last_period_) {
        return;
    }
    last_period_ = period;

    lv_color_t accent, halo_top;
    ResolveSolarPalette(period, accent, halo_top);

    if (clock_halo_ != nullptr) {
        lv_obj_set_style_bg_color(clock_halo_, halo_top, 0);
    }
    if (clock_arc_ != nullptr) {
        lv_obj_set_style_bg_color(clock_arc_, accent, 0);
    }
    if (greeting_label_ != nullptr) {
        lv_obj_set_style_text_color(greeting_label_, accent, 0);
    }

    // Also refresh assistant page colors so idle state stays synced with Solar theme.
    UpdateAssistant(Application::GetInstance().GetDeviceState(), true);
}

void WatchUi::Create(const lv_font_t* text_font, SleepCallback on_sleep, WakeCallback on_wake,
                     ActionCallback on_wifi_config, ActionCallback on_power_off) {
    on_sleep_ = std::move(on_sleep);
    on_wake_ = std::move(on_wake);
    on_wifi_config_ = std::move(on_wifi_config);
    on_power_off_ = std::move(on_power_off);

    LoadWatchSettings();

    lv_obj_t* layer = lv_layer_top();

    // All pages are opaque pure-black AMOLED tiles.
    tileview_ = lv_tileview_create(layer);
    lv_obj_set_size(tileview_, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(tileview_, kBg, 0);
    lv_obj_set_style_bg_opa(tileview_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(tileview_, 0, 0);
    lv_obj_set_scrollbar_mode(tileview_, LV_SCROLLBAR_MODE_OFF);
    SetTextFont(text_font);

    for (int i = 0; i < kPageCount; i++) {
        lv_dir_t dir = LV_DIR_HOR;
        if (i == 0) dir = LV_DIR_RIGHT;
        if (i == kPageCount - 1) dir = LV_DIR_LEFT;
        tiles_[i] = lv_tileview_add_tile(tileview_, i, 0, dir);
        StyleOpaqueTile(tiles_[i]);
    }

    CreateClockPage(tiles_[kPageClock]);
    CreateAssistantPage(tiles_[kPageAssistant]);
#if WATCH_ENABLE_LIMITS_PAGE
    CreateLimitsPage(tiles_[kPageLimits]);
#endif
    CreateTimerPage(tiles_[kPageTimer]);
    CreateSettingsPage(tiles_[kPageSettings]);
    CreateSystemPage(tiles_[kPageSystem]);
    CreatePageDots();
    CreateOtaPanel();
    CreateWakeShield();

    // Countdown expiry runs on esp_timer so it also fires (and wakes the chip)
    // during Light Sleep, when LVGL timers are paused.
    esp_timer_create_args_t targs = {};
    targs.callback = TimerExpiredCb;
    targs.arg = this;
    targs.name = "watch_countdown";
    esp_timer_create(&targs, &tm_esp_timer_);
    sw_refresh_timer_ = lv_timer_create(
        [](lv_timer_t* t) {
            static_cast<WatchUi*>(lv_timer_get_user_data(t))->UpdateTimerPage();
        },
        100, this);
    lv_timer_pause(sw_refresh_timer_);

    lv_obj_add_event_cb(tileview_, TileChangedCb, LV_EVENT_VALUE_CHANGED, this);
    lv_tileview_set_tile(tileview_, tiles_[kPageClock], LV_ANIM_OFF);

    uint32_t now_ms = lv_tick_get();
    last_active_ms_ = now_ms;
    last_keep_awake_ms_ = now_ms;

    ApplySolarTheme(1, true);
    UpdateClock(true);
    UpdateBattery();
    UpdateAssistant(Application::GetInstance().GetDeviceState(), true);
    UpdateDots();

#if WATCH_ENABLE_LIMITS_PAGE
    // Limits fetch worker: sleeps on a task notification (no CPU wakeups while idle).
    xTaskCreatePinnedToCoreWithCaps(
        [](void* arg) {
            auto* self = static_cast<WatchUi*>(arg);
            while (true) {
                ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
                self->FetchLimits();
                self->limits_fetching_.store(false);
            }
        },
        "watch_limits", 6144, this, 2, &limits_task_, 0, MALLOC_CAP_SPIRAM);
#endif

    lv_timer_create(TimerCb, kTimerPeriodMs, this);
    ESP_LOGI(TAG, "Watch UI created (Solar Minimal + Milla Full Face, screen_off=%lus)",
             static_cast<unsigned long>(screen_off_ms_ / 1000U));
}

void WatchUi::CreateClockPage(lv_obj_t* tile) {
    // 1. Subtle top solar halo fading into pure AMOLED black
    clock_halo_ = MakeSolarHalo(tile, 224, kBlueHalo);

    // Minimal luminous horizon accent bar near the top curve
    clock_arc_ = lv_obj_create(tile);
    lv_obj_set_size(clock_arc_, 84, 4);
    lv_obj_set_style_radius(clock_arc_, 2, 0);
    lv_obj_set_style_bg_color(clock_arc_, kBlue, 0);
    lv_obj_set_style_bg_opa(clock_arc_, LV_OPA_70, 0);
    lv_obj_set_style_border_width(clock_arc_, 0, 0);
    lv_obj_remove_flag(clock_arc_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(clock_arc_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(clock_arc_, LV_ALIGN_TOP_MID, 0, 34);

    // 2. Date centered near top
    date_label_ = MakeLabel(tile, nullptr, kSoft);
    lv_label_set_text(date_label_, "");
    lv_obj_align(date_label_, LV_ALIGN_TOP_MID, 0, 62);

    // 3. Big crisp native 4-bpp clock (zero software scaling)
    time_label_ = MakeLabel(tile, &watch_clock_font_118, kText);
    lv_label_set_text(time_label_, "--:--");
    lv_obj_align(time_label_, LV_ALIGN_TOP_MID, 0, 174);

    // 4. Time-of-day solar greeting + subtle seconds below
    greeting_label_ = MakeLabel(tile, nullptr, kBlue);
    lv_label_set_text(greeting_label_, "");
    lv_obj_align(greeting_label_, LV_ALIGN_TOP_MID, 0, 286);

    seconds_label_ = MakeLabel(tile, &lv_font_montserrat_24, kDim);
    lv_label_set_text(seconds_label_, "");
    lv_obj_align(seconds_label_, LV_ALIGN_TOP_MID, 0, 326);

    // 5. Minimal footer: Milla indicator on left, battery on right
    clock_milla_dot_ = lv_obj_create(tile);
    lv_obj_set_size(clock_milla_dot_, 10, 10);
    lv_obj_set_style_radius(clock_milla_dot_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(clock_milla_dot_, kBlue, 0);
    lv_obj_set_style_bg_opa(clock_milla_dot_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(clock_milla_dot_, 0, 0);
    lv_obj_remove_flag(clock_milla_dot_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(clock_milla_dot_, LV_ALIGN_BOTTOM_LEFT, 42, -52);

    clock_milla_label_ = MakeLabel(tile, nullptr, kMuted);
    lv_label_set_text(clock_milla_label_, "Milla");
    lv_obj_align(clock_milla_label_, LV_ALIGN_BOTTOM_LEFT, 60, -44);

    battery_label_ = MakeLabel(tile, &lv_font_montserrat_24, kMuted);
    lv_label_set_text(battery_label_, "");
    lv_obj_align(battery_label_, LV_ALIGN_BOTTOM_RIGHT, -42, -45);
}

void WatchUi::CreateAssistantPage(lv_obj_t* tile) {
    // 1. Matching top solar halo (shifts dynamically when listening / speaking)
    ai_halo_ = MakeSolarHalo(tile, 186, kBlueHalo);

    // 2. Minimal header: small clock on left, live state pill on right
    ai_time_label_ = MakeLabel(tile, &lv_font_montserrat_24, kSoft);
    lv_label_set_text(ai_time_label_, "--:--");
    lv_obj_align(ai_time_label_, LV_ALIGN_TOP_LEFT, 36, 30);

    ai_state_dot_ = lv_obj_create(tile);
    lv_obj_set_size(ai_state_dot_, 10, 10);
    lv_obj_set_style_radius(ai_state_dot_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ai_state_dot_, kBlue, 0);
    lv_obj_set_style_bg_opa(ai_state_dot_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ai_state_dot_, 0, 0);
    lv_obj_remove_flag(ai_state_dot_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(ai_state_dot_, LV_ALIGN_TOP_RIGHT, -36, 38);

    ai_state_label_ = MakeLabel(tile, nullptr, kSoft);
    lv_label_set_text(ai_state_label_, "Pronta");
    lv_obj_align(ai_state_label_, LV_ALIGN_TOP_RIGHT, -56, 28);

    // 3. Centerpiece: Milla Full Face robot (tap face to start/stop talking!)
    ai_face_btn_ = lv_obj_create(tile);
    lv_obj_set_pos(ai_face_btn_, 55, 96);
    lv_obj_set_size(ai_face_btn_, 300, 212);
    lv_obj_set_style_bg_opa(ai_face_btn_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ai_face_btn_, 0, 0);
    lv_obj_set_style_pad_all(ai_face_btn_, 0, 0);
    lv_obj_remove_flag(ai_face_btn_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(ai_face_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(ai_face_btn_, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_event_cb(
        ai_face_btn_,
        [](lv_event_t* e) {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() != kDeviceStateStarting) {
                app.ToggleChatState();
            }
        },
        LV_EVENT_CLICKED, nullptr);

    ai_eye_left_ = lv_obj_create(ai_face_btn_);
    ai_eye_right_ = lv_obj_create(ai_face_btn_);
    for (lv_obj_t* eye : {ai_eye_left_, ai_eye_right_}) {
        lv_obj_set_size(eye, kFullEyeW, kFullEyeH);
        lv_obj_set_style_radius(eye, kFullEyeW / 2, 0);
        lv_obj_set_style_bg_color(eye, kBlue, 0);
        lv_obj_set_style_bg_opa(eye, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(eye, 0, 0);
        lv_obj_set_style_shadow_width(eye, 0, 0);
        lv_obj_remove_flag(eye, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(eye, LV_OBJ_FLAG_SCROLLABLE);
    }
    lv_obj_align(ai_eye_left_, LV_ALIGN_CENTER, -58, -14);
    lv_obj_align(ai_eye_right_, LV_ALIGN_CENTER, 58, -14);

    // Expressive minimal mouth pill below the eyes
    ai_mouth_ = lv_obj_create(ai_face_btn_);
    lv_obj_set_size(ai_mouth_, 44, 6);
    lv_obj_set_style_radius(ai_mouth_, 3, 0);
    lv_obj_set_style_bg_color(ai_mouth_, kDim, 0);
    lv_obj_set_style_bg_opa(ai_mouth_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ai_mouth_, 0, 0);
    lv_obj_set_style_shadow_width(ai_mouth_, 0, 0);
    lv_obj_remove_flag(ai_mouth_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(ai_mouth_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(ai_mouth_, LV_ALIGN_CENTER, 0, 62);

    // 4. Clean bottom subtitle area (user speech / Milla response / system alerts)
    ai_role_label_ = MakeLabel(tile, nullptr, kMuted);
    lv_obj_set_width(ai_role_label_, 346);
    lv_obj_set_style_text_align(ai_role_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(ai_role_label_, "");
    lv_obj_align(ai_role_label_, LV_ALIGN_TOP_MID, 0, 316);

    ai_msg_label_ = MakeLabel(tile, nullptr, kMuted);
    lv_obj_set_size(ai_msg_label_, 346, 114);
    lv_label_set_long_mode(ai_msg_label_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(ai_msg_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(ai_msg_label_, 4, 0);
    lv_label_set_text(ai_msg_label_, "Toque no rosto para falar");
    lv_obj_align(ai_msg_label_, LV_ALIGN_TOP_MID, 0, 346);
}

void WatchUi::CreateSettingsPage(lv_obj_t* tile) {
    lv_obj_t* title = MakeLabel(tile, nullptr, kMint);
    lv_label_set_text(title, "Configurações");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 26);

    // Vertically scrollable container; horizontal drags chain cleanly to tileview_.
    lv_obj_t* list = lv_obj_create(tile);
    lv_obj_set_pos(list, 22, 68);
    lv_obj_set_size(list, 366, 402);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_left(list, 0, 0);
    lv_obj_set_style_pad_right(list, 0, 0);
    lv_obj_set_style_pad_top(list, 4, 0);
    lv_obj_set_style_pad_bottom(list, 20, 0);
    lv_obj_set_style_pad_row(list, 10, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);

    // Helper to place a flat "-  value  +" stepper on the right side of a row (no nested flex).
    auto add_stepper = [](lv_obj_t* row, lv_obj_t** out_val_label, lv_event_cb_t minus_cb,
                          lv_event_cb_t plus_cb, void* user_data) {
        lv_obj_t* plus_btn = MakeSmallBtn(row, "+", 46, 42, kBtnBg, kCardBorder, kText);
        lv_obj_align(plus_btn, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_add_event_cb(plus_btn, plus_cb, LV_EVENT_CLICKED, user_data);

        lv_obj_t* val = MakeLabel(row, nullptr, kSoft);
        lv_obj_set_width(val, 62);
        lv_obj_set_style_text_align(val, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(val, "--");
        lv_obj_align(val, LV_ALIGN_RIGHT_MID, -52, 0);
        *out_val_label = val;

        lv_obj_t* minus_btn = MakeSmallBtn(row, "-", 46, 42, kBtnBg, kCardBorder, kText);
        lv_obj_align(minus_btn, LV_ALIGN_RIGHT_MID, -120, 0);
        lv_obj_add_event_cb(minus_btn, minus_cb, LV_EVENT_CLICKED, user_data);
    };

    // 1. Brilho (10% - 100%)
    {
        lv_obj_t* row = MakeSettingsRow(list, "Brilho");
        add_stepper(
            row, &brightness_val_label_,
            [](lv_event_t* e) {
                auto* self = static_cast<WatchUi*>(lv_event_get_user_data(e));
                if (auto* bl = Board::GetInstance().GetBacklight()) {
                    int cur = self->target_brightness_ >= 0 ? self->target_brightness_
                                                            : static_cast<int>(bl->brightness());
                    int b = ((cur - 1) / 10) * 10;
                    if (b < 10) b = 10;
                    self->target_brightness_ = b;
                    bl->SetBrightness(static_cast<uint8_t>(b), true);
                    lv_label_set_text_fmt(self->brightness_val_label_, "%d%%", b);
                }
            },
            [](lv_event_t* e) {
                auto* self = static_cast<WatchUi*>(lv_event_get_user_data(e));
                if (auto* bl = Board::GetInstance().GetBacklight()) {
                    int cur = self->target_brightness_ >= 0 ? self->target_brightness_
                                                            : static_cast<int>(bl->brightness());
                    int b = ((cur / 10) + 1) * 10;
                    if (b > 100) b = 100;
                    self->target_brightness_ = b;
                    bl->SetBrightness(static_cast<uint8_t>(b), true);
                    lv_label_set_text_fmt(self->brightness_val_label_, "%d%%", b);
                }
            },
            this);
    }

    // 2. Volume (0% - 100%)
    {
        lv_obj_t* row = MakeSettingsRow(list, "Volume");
        add_stepper(
            row, &volume_val_label_,
            [](lv_event_t* e) {
                auto* self = static_cast<WatchUi*>(lv_event_get_user_data(e));
                if (auto* codec = Board::GetInstance().GetAudioCodec()) {
                    int v = codec->output_volume() - 10;
                    if (v < 0) v = 0;
                    codec->SetOutputVolume(v);
                    self->SyncSettingsUi();
                }
            },
            [](lv_event_t* e) {
                auto* self = static_cast<WatchUi*>(lv_event_get_user_data(e));
                if (auto* codec = Board::GetInstance().GetAudioCodec()) {
                    int v = codec->output_volume() + 10;
                    if (v > 100) v = 100;
                    codec->SetOutputVolume(v);
                    self->SyncSettingsUi();
                }
            },
            this);
    }

    // 3. Cor Solar (Auto / Azul / Verde / Âmbar / Coral / Branco)
    {
        lv_obj_t* row = MakeSettingsRow(list, "Cor Solar");
        lv_obj_t* btn = MakeSmallBtn(row, "Auto", 112, 42, kBtnBg, kMint, kMint);
        lv_obj_align(btn, LV_ALIGN_RIGHT_MID, 0, 0);
        solar_val_label_ = lv_obj_get_child(btn, 0);
        lv_obj_add_event_cb(
            btn,
            [](lv_event_t* e) {
                auto* self = static_cast<WatchUi*>(lv_event_get_user_data(e));
                self->solar_mode_ = (self->solar_mode_ + 1) % kSolarModeCount;
                self->SaveWatchSettings();
                int period = self->last_period_ >= 0 ? self->last_period_ : 1;
                self->ApplySolarTheme(period, true);
                self->SyncSettingsUi();
            },
            LV_EVENT_CLICKED, this);
    }

    // 4. Tempo para apagar tela (15s / 30s / 60s / 2 min / Nunca)
    {
        lv_obj_t* row = MakeSettingsRow(list, "Apagar tela");
        lv_obj_t* btn = MakeSmallBtn(row, "30s", 112, 42, kBtnBg, kBlue, kBlue);
        lv_obj_align(btn, LV_ALIGN_RIGHT_MID, 0, 0);
        timeout_val_label_ = lv_obj_get_child(btn, 0);
        lv_obj_add_event_cb(
            btn,
            [](lv_event_t* e) {
                auto* self = static_cast<WatchUi*>(lv_event_get_user_data(e));
                int cur_s = static_cast<int>(self->screen_off_ms_ / 1000U);
                constexpr int kCount = sizeof(kTimeoutOptionsSec) / sizeof(kTimeoutOptionsSec[0]);
                int next_idx = 0;
                for (int i = 0; i < kCount; i++) {
                    if (kTimeoutOptionsSec[i] == cur_s) {
                        next_idx = (i + 1) % kCount;
                        break;
                    }
                }
                self->screen_off_ms_ = static_cast<uint32_t>(kTimeoutOptionsSec[next_idx]) * 1000U;
                self->last_keep_awake_ms_ = lv_tick_get();
                self->SaveWatchSettings();
                self->SyncSettingsUi();
            },
            LV_EVENT_CLICKED, this);
    }

    // 5. Manter acesa no USB
    {
        lv_obj_t* row = MakeSettingsRow(list, "Acesa no USB");
        usb_awake_switch_ = MakeSwitch(row);
        lv_obj_align(usb_awake_switch_, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_add_event_cb(
            usb_awake_switch_,
            [](lv_event_t* e) {
                auto* self = static_cast<WatchUi*>(lv_event_get_user_data(e));
                self->keep_awake_usb_ = lv_obj_has_state(self->usb_awake_switch_, LV_STATE_CHECKED);
                self->last_keep_awake_ms_ = lv_tick_get();
                self->SaveWatchSettings();
            },
            LV_EVENT_VALUE_CHANGED, this);
    }

    // 6. Cancelamento de eco (AEC)
#if CONFIG_USE_DEVICE_AEC
    {
        lv_obj_t* row = MakeSettingsRow(list, "Eco (AEC)");
        aec_switch_ = MakeSwitch(row);
        lv_obj_align(aec_switch_, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_add_event_cb(
            aec_switch_,
            [](lv_event_t* e) {
                auto* self = static_cast<WatchUi*>(lv_event_get_user_data(e));
                bool enabled = lv_obj_has_state(self->aec_switch_, LV_STATE_CHECKED);
                Application::GetInstance().SetAecMode(enabled ? kAecOnDeviceSide : kAecOff);
            },
            LV_EVENT_VALUE_CHANGED, this);
    }
#endif

    // 7. Atualizar firmware pelo Wi-Fi (opens the update panel)
    {
        lv_obj_t* btn = MakeSmallBtn(list, "Atualizar pelo Wi-Fi", 366, 54, kBtnBg, kMint, kMint);
        lv_obj_set_style_radius(btn, 18, 0);
        lv_obj_add_event_cb(
            btn,
            [](lv_event_t* e) {
                static_cast<WatchUi*>(lv_event_get_user_data(e))->ShowOtaPanel();
            },
            LV_EVENT_CLICKED, this);
    }

    // 8. Configurar Wi-Fi (2-tap confirmation)
    {
        lv_obj_t* btn = MakeSmallBtn(list, "Configurar Wi-Fi", 366, 54, kBlueBg, kBlue, kBlue);
        lv_obj_set_style_radius(btn, 18, 0);
        wifi_btn_label_ = lv_obj_get_child(btn, 0);
        lv_obj_add_event_cb(
            btn,
            [](lv_event_t* e) {
                auto* self = static_cast<WatchUi*>(lv_event_get_user_data(e));
                uint32_t now = lv_tick_get();
                if (self->wifi_confirm_ms_ != 0 &&
                    lv_tick_elaps(self->wifi_confirm_ms_) < kConfirmWindowMs) {
                    self->wifi_confirm_ms_ = 0;
                    lv_label_set_text(self->wifi_btn_label_, "Abrindo Wi-Fi...");
                    if (self->on_wifi_config_) {
                        self->on_wifi_config_();
                    }
                } else {
                    self->wifi_confirm_ms_ = now;
                    lv_label_set_text(self->wifi_btn_label_, "Toque de novo p/ confirmar");
                }
            },
            LV_EVENT_CLICKED, this);
    }

    // 9. Desligar relógio (2-tap confirmation)
    {
        lv_obj_t* btn = MakeSmallBtn(list, "Desligar relógio", 366, 54, kRedBg, kRed, kRed);
        lv_obj_set_style_radius(btn, 18, 0);
        poweroff_btn_label_ = lv_obj_get_child(btn, 0);
        lv_obj_add_event_cb(
            btn,
            [](lv_event_t* e) {
                auto* self = static_cast<WatchUi*>(lv_event_get_user_data(e));
                uint32_t now = lv_tick_get();
                if (self->poweroff_confirm_ms_ != 0 &&
                    lv_tick_elaps(self->poweroff_confirm_ms_) < kConfirmWindowMs) {
                    self->poweroff_confirm_ms_ = 0;
                    lv_label_set_text(self->poweroff_btn_label_, "Desligando...");
                    if (self->on_power_off_) {
                        self->on_power_off_();
                    }
                } else {
                    self->poweroff_confirm_ms_ = now;
                    lv_label_set_text(self->poweroff_btn_label_, "Toque de novo p/ desligar");
                }
            },
            LV_EVENT_CLICKED, this);
    }
}

// ------------------------------------------------------------------ Timer page

namespace {
// Avoid needless redraws: only touch a label when its text really changes.
void SetLabel(lv_obj_t* label, const char* text) {
    const char* cur = lv_label_get_text(label);
    if (cur == nullptr || strcmp(cur, text) != 0) {
        lv_label_set_text(label, text);
    }
}

void SetTextColor(lv_obj_t* obj, lv_color_t color) {
    if (!lv_color_eq(lv_obj_get_style_text_color(obj, LV_PART_MAIN), color)) {
        lv_obj_set_style_text_color(obj, color, 0);
    }
}

void FormatDuration(int64_t total_s, char* big, size_t big_len, char* small, size_t small_len) {
    if (total_s < 0) total_s = 0;
    if (total_s >= 3600) {
        snprintf(big, big_len, "%d:%02d", static_cast<int>(total_s / 3600),
                 static_cast<int>((total_s / 60) % 60));
        snprintf(small, small_len, ":%02d", static_cast<int>(total_s % 60));
    } else {
        snprintf(big, big_len, "%02d:%02d", static_cast<int>(total_s / 60),
                 static_cast<int>(total_s % 60));
        small[0] = '\0';
    }
}
}  // namespace

WatchUi::~WatchUi() {
    if (tm_esp_timer_ != nullptr) {
        esp_timer_stop(tm_esp_timer_);
        esp_timer_delete(tm_esp_timer_);
    }
}

void WatchUi::CreateTimerPage(lv_obj_t* tile) {
    // Tabs: Cronômetro | Timer
    auto make_tab = [this, tile](const char* text, int x, int mode) {
        lv_obj_t* tab = MakeSmallBtn(tile, text, 170, 48, kBtnBg, kCardBorder, kMuted);
        lv_obj_set_style_radius(tab, 24, 0);
        lv_obj_set_pos(tab, x, 24);
        lv_obj_add_event_cb(
            tab,
            [](lv_event_t* e) {
                auto* self = static_cast<WatchUi*>(lv_event_get_user_data(e));
                int m = (lv_event_get_target_obj(e) == self->tmr_tab_tm_) ? 1 : 0;
                self->SetTimerMode(m);
            },
            LV_EVENT_CLICKED, this);
        (void)mode;
        return tab;
    };
    tmr_tab_sw_ = make_tab("Cronômetro", 30, 0);
    tmr_tab_tm_ = make_tab("Timer", 210, 1);

    // Big digits in the same native clock font as the watch face
    tmr_big_label_ = MakeLabel(tile, &watch_clock_font_118, kText);
    lv_label_set_text(tmr_big_label_, "00:00");
    lv_obj_align(tmr_big_label_, LV_ALIGN_TOP_MID, 0, 104);

    tmr_tenths_label_ = MakeLabel(tile, &lv_font_montserrat_24, kMuted);
    lv_label_set_text(tmr_tenths_label_, "");

    tmr_status_label_ = MakeLabel(tile, nullptr, kMuted);
    lv_obj_set_width(tmr_status_label_, 360);
    lv_obj_set_style_text_align(tmr_status_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(tmr_status_label_, "");
    lv_obj_align(tmr_status_label_, LV_ALIGN_TOP_MID, 0, 238);

    // Countdown adjust row: -1 min | +1 min | +5 min
    tmr_adjust_row_ = lv_obj_create(tile);
    lv_obj_set_size(tmr_adjust_row_, 366, 54);
    lv_obj_set_pos(tmr_adjust_row_, 22, 288);
    lv_obj_set_style_bg_opa(tmr_adjust_row_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(tmr_adjust_row_, 0, 0);
    lv_obj_set_style_pad_all(tmr_adjust_row_, 0, 0);
    lv_obj_remove_flag(tmr_adjust_row_, LV_OBJ_FLAG_SCROLLABLE);
    const struct {
        const char* text;
        int delta;
        int x;
    } adjust[] = {{"-1 min", -60, 0}, {"+1 min", 60, 125}, {"+5 min", 300, 250}};
    for (const auto& a : adjust) {
        lv_obj_t* btn = MakeSmallBtn(tmr_adjust_row_, a.text, 116, 50, kBtnBg, kCardBorder, kText);
        lv_obj_set_pos(btn, a.x, 2);
        lv_obj_set_user_data(btn, reinterpret_cast<void*>(static_cast<intptr_t>(a.delta)));
        lv_obj_add_event_cb(
            btn,
            [](lv_event_t* e) {
                auto* self = static_cast<WatchUi*>(lv_event_get_user_data(e));
                auto delta = static_cast<int>(
                    reinterpret_cast<intptr_t>(lv_obj_get_user_data(lv_event_get_target_obj(e))));
                self->AdjustTimer(delta);
            },
            LV_EVENT_CLICKED, this);
    }

    // Start/Pause + Reset
    tmr_start_btn_ = MakeSmallBtn(tile, "Iniciar", 176, 60, kBlueBg, kMint, kMint);
    lv_obj_set_style_radius(tmr_start_btn_, 30, 0);
    lv_obj_set_pos(tmr_start_btn_, 22, 362);
    tmr_start_label_ = lv_obj_get_child(tmr_start_btn_, 0);
    lv_obj_add_event_cb(
        tmr_start_btn_,
        [](lv_event_t* e) { static_cast<WatchUi*>(lv_event_get_user_data(e))->ToggleStartPause(); },
        LV_EVENT_CLICKED, this);

    lv_obj_t* reset_btn = MakeSmallBtn(tile, "Zerar", 176, 60, kBtnBg, kCardBorder, kSoft);
    lv_obj_set_style_radius(reset_btn, 30, 0);
    lv_obj_set_pos(reset_btn, 212, 362);
    lv_obj_add_event_cb(
        reset_btn,
        [](lv_event_t* e) { static_cast<WatchUi*>(lv_event_get_user_data(e))->ResetCurrent(); },
        LV_EVENT_CLICKED, this);

    SetTimerMode(0);
}

void WatchUi::SetTimerMode(int mode) {
    tmr_mode_ = mode;
    for (int i = 0; i < 2; i++) {
        lv_obj_t* tab = i == 0 ? tmr_tab_sw_ : tmr_tab_tm_;
        bool active = (i == mode);
        lv_obj_set_style_bg_color(tab, active ? kBlueBg : kBtnBg, 0);
        lv_obj_set_style_border_color(tab, active ? kBlue : kCardBorder, 0);
        SetTextColor(lv_obj_get_child(tab, 0), active ? kBlue : kMuted);
    }
    UpdateTimerPage();
    SyncStopwatchRefresh();
}

int WatchUi::StopwatchSeconds() const {
    int64_t us = sw_accum_us_ + (sw_running_ ? esp_timer_get_time() - sw_start_us_ : 0);
    return static_cast<int>(us / 1000000);
}

int WatchUi::TimerRemainingSeconds() const {
    if (tm_state_ == kTimerRunning) {
        int64_t left = tm_end_us_ - esp_timer_get_time();
        return left > 0 ? static_cast<int>((left + 999999) / 1000000) : 0;
    }
    if (tm_state_ == kTimerPaused) {
        return static_cast<int>((tm_remaining_us_ + 999999) / 1000000);
    }
    return -1;
}

void WatchUi::StartTimer(int seconds) {
    if (seconds < 1) seconds = 1;
    if (seconds > 24 * 3600) seconds = 24 * 3600;
    timer_ringing_ = false;
    tm_expired_ = false;
    tm_set_s_ = seconds;
    esp_timer_stop(tm_esp_timer_);
    tm_end_us_ = esp_timer_get_time() + static_cast<int64_t>(seconds) * 1000000;
    esp_timer_start_once(tm_esp_timer_, static_cast<uint64_t>(seconds) * 1000000ULL);
    tm_state_ = kTimerRunning;
    SetTimerMode(1);
}

void WatchUi::CancelTimer() {
    esp_timer_stop(tm_esp_timer_);
    tm_state_ = kTimerIdle;
    tm_remaining_us_ = 0;
    timer_ringing_ = false;
    tm_expired_ = false;
    UpdateTimerPage();
    SyncStopwatchRefresh();
}

void WatchUi::StopwatchStart() {
    if (!sw_running_) {
        sw_start_us_ = esp_timer_get_time();
        sw_running_ = true;
    }
    UpdateTimerPage();
    SyncStopwatchRefresh();
}

void WatchUi::StopwatchPause() {
    if (sw_running_) {
        sw_accum_us_ += esp_timer_get_time() - sw_start_us_;
        sw_running_ = false;
    }
    UpdateTimerPage();
    SyncStopwatchRefresh();
}

void WatchUi::StopwatchReset() {
    sw_running_ = false;
    sw_accum_us_ = 0;
    UpdateTimerPage();
    SyncStopwatchRefresh();
}

// esp_timer task: no LVGL here.
void WatchUi::TimerExpiredCb(void* arg) {
    auto* self = static_cast<WatchUi*>(arg);
    self->timer_ringing_ = true;
    if (self->on_timer_alarm_) {
        self->on_timer_alarm_();
    }
}

void WatchUi::ShowTimerAlarm() {
    tm_state_ = kTimerIdle;
    tm_remaining_us_ = 0;
    tm_expired_ = true;
    last_keep_awake_ms_ = lv_tick_get();
    lv_display_trigger_activity(nullptr);
    tmr_mode_ = 1;
    SetTimerMode(1);
    GoToPage(kPageTimer, false);
}

void WatchUi::StopTimerAlarm() {
    timer_ringing_ = false;
    UpdateTimerPage();
}

void WatchUi::AdjustTimer(int delta_s) {
    if (tm_state_ != kTimerIdle) {
        return;
    }
    tm_expired_ = false;
    timer_ringing_ = false;
    int s = tm_set_s_ + delta_s;
    if (s < 60) s = (delta_s < 0) ? 30 : 60;
    if (s > 24 * 3600) s = 24 * 3600;
    tm_set_s_ = s;
    UpdateTimerPage();
}

void WatchUi::ToggleStartPause() {
    if (tmr_mode_ == 0) {
        if (sw_running_) {
            StopwatchPause();
        } else {
            StopwatchStart();
        }
        return;
    }
    if (timer_ringing_.load()) {
        StopTimerAlarm();
        return;
    }
    int64_t now = esp_timer_get_time();
    switch (tm_state_) {
        case kTimerIdle:
            StartTimer(tm_set_s_);
            return;
        case kTimerRunning:
            tm_remaining_us_ = tm_end_us_ - now;
            if (tm_remaining_us_ < 0) tm_remaining_us_ = 0;
            esp_timer_stop(tm_esp_timer_);
            tm_state_ = kTimerPaused;
            break;
        case kTimerPaused:
            tm_end_us_ = now + tm_remaining_us_;
            esp_timer_start_once(tm_esp_timer_, static_cast<uint64_t>(tm_remaining_us_ > 0 ? tm_remaining_us_ : 1));
            tm_state_ = kTimerRunning;
            break;
    }
    UpdateTimerPage();
    SyncStopwatchRefresh();
}

void WatchUi::ResetCurrent() {
    if (tmr_mode_ == 0) {
        StopwatchReset();
    } else {
        CancelTimer();
    }
}

void WatchUi::SyncStopwatchRefresh() {
    if (sw_refresh_timer_ == nullptr) {
        return;
    }
    bool want = !screen_off_ && ActivePage() == kPageTimer &&
                ((tmr_mode_ == 0 && sw_running_) || (tmr_mode_ == 1 && tm_state_ == kTimerRunning));
    if (want) {
        lv_timer_resume(sw_refresh_timer_);
    } else {
        lv_timer_pause(sw_refresh_timer_);
    }
}

void WatchUi::UpdateTimerPage() {
    if (tmr_big_label_ == nullptr) {
        return;
    }
    // The countdown may have expired while the page was not refreshing.
    if (timer_ringing_.load() && tm_state_ == kTimerRunning) {
        tm_state_ = kTimerIdle;
        tm_remaining_us_ = 0;
        tm_expired_ = true;
    }

    char big[12];
    char small[8];
    lv_color_t big_color = kText;
    char status[48] = "";
    lv_color_t status_color = kMuted;
    const char* start_text = "Iniciar";

    if (tmr_mode_ == 0) {
        int64_t us = sw_accum_us_ + (sw_running_ ? esp_timer_get_time() - sw_start_us_ : 0);
        int64_t secs = us / 1000000;
        FormatDuration(secs, big, sizeof(big), small, sizeof(small));
        if (secs < 3600) {
            snprintf(small, sizeof(small), ".%d", static_cast<int>((us / 100000) % 10));
        }
        big_color = sw_running_ ? kText : (us > 0 ? kSoft : kText);
        if (tm_state_ != kTimerIdle) {
            char tb[12], ts[8];
            FormatDuration(TimerRemainingSeconds(), tb, sizeof(tb), ts, sizeof(ts));
            snprintf(status, sizeof(status), "Timer  %s%s", tb, ts);
            status_color = kBlue;
        } else if (!sw_running_ && us > 0) {
            snprintf(status, sizeof(status), "Pausado");
        }
        start_text = sw_running_ ? "Pausar" : (us > 0 ? "Continuar" : "Iniciar");
        lv_obj_add_flag(tmr_adjust_row_, LV_OBJ_FLAG_HIDDEN);
    } else {
        int secs = tm_state_ == kTimerIdle ? (tm_expired_ ? 0 : tm_set_s_) : TimerRemainingSeconds();
        FormatDuration(secs, big, sizeof(big), small, sizeof(small));
        if (tm_expired_) {
            big_color = kRed;
            snprintf(status, sizeof(status), "Tempo esgotado!");
            status_color = kRed;
            start_text = timer_ringing_.load() ? "Parar" : "Iniciar";
        } else if (tm_state_ == kTimerRunning) {
            time_t end = time(nullptr) + TimerRemainingSeconds();
            struct tm tm_end;
            localtime_r(&end, &tm_end);
            if (tm_end.tm_year + 1900 >= 2024) {
                snprintf(status, sizeof(status), "Termina às %02d:%02d", tm_end.tm_hour, tm_end.tm_min);
            }
            start_text = "Pausar";
        } else if (tm_state_ == kTimerPaused) {
            big_color = kSoft;
            snprintf(status, sizeof(status), "Pausado");
            start_text = "Continuar";
        } else {
            snprintf(status, sizeof(status), "Ajuste e toque em Iniciar");
        }
        bool show_adjust = (tm_state_ == kTimerIdle) && !timer_ringing_.load();
        if (show_adjust) {
            lv_obj_remove_flag(tmr_adjust_row_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(tmr_adjust_row_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    SetLabel(tmr_big_label_, big);
    SetTextColor(tmr_big_label_, big_color);
    SetLabel(tmr_tenths_label_, small);
    if (small[0] != '\0') {
        lv_obj_update_layout(tmr_big_label_);
        lv_obj_align_to(tmr_tenths_label_, tmr_big_label_, LV_ALIGN_OUT_RIGHT_BOTTOM, 2, -16);
    }
    SetLabel(tmr_status_label_, status);
    SetTextColor(tmr_status_label_, status_color);
    SetLabel(tmr_start_label_, start_text);
}

// ------------------------------------------------------- Wi-Fi update panel

void WatchUi::CreateOtaPanel() {
    ota_panel_ = lv_obj_create(lv_layer_top());
    lv_obj_set_size(ota_panel_, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(ota_panel_, kBg, 0);
    lv_obj_set_style_bg_opa(ota_panel_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ota_panel_, 0, 0);
    lv_obj_set_style_radius(ota_panel_, 0, 0);
    lv_obj_set_style_pad_all(ota_panel_, 0, 0);
    lv_obj_remove_flag(ota_panel_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(ota_panel_, LV_OBJ_FLAG_CLICKABLE);  // swallow taps meant for pages below
    lv_obj_add_flag(ota_panel_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* title = MakeLabel(ota_panel_, nullptr, kMint);
    lv_label_set_text(title, "Atualizar pelo Wi-Fi");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 40);

    ota_info_label_ = MakeLabel(ota_panel_, nullptr, kText);
    lv_obj_set_width(ota_info_label_, 360);
    lv_label_set_long_mode(ota_info_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(ota_info_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(ota_info_label_, 8, 0);
    lv_label_set_text(ota_info_label_, "");
    lv_obj_align(ota_info_label_, LV_ALIGN_TOP_MID, 0, 100);

    ota_bar_ = lv_bar_create(ota_panel_);
    lv_obj_set_size(ota_bar_, 320, 10);
    lv_obj_align(ota_bar_, LV_ALIGN_TOP_MID, 0, 318);
    lv_bar_set_range(ota_bar_, 0, 100);
    lv_obj_set_style_radius(ota_bar_, 5, LV_PART_MAIN);
    lv_obj_set_style_radius(ota_bar_, 5, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(ota_bar_, kTrack, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(ota_bar_, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(ota_bar_, kMint, LV_PART_INDICATOR);
    lv_obj_set_style_anim_duration(ota_bar_, 0, LV_PART_MAIN);
    lv_obj_add_flag(ota_bar_, LV_OBJ_FLAG_HIDDEN);

    ota_status_label_ = MakeLabel(ota_panel_, nullptr, kMuted);
    lv_obj_set_width(ota_status_label_, 360);
    lv_obj_set_style_text_align(ota_status_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(ota_status_label_, "");
    lv_obj_align(ota_status_label_, LV_ALIGN_TOP_MID, 0, 340);

    lv_obj_t* cancel = MakeSmallBtn(ota_panel_, "Fechar", 200, 56, kRedBg, kRed, kRed);
    lv_obj_set_style_radius(cancel, 28, 0);
    lv_obj_align(cancel, LV_ALIGN_TOP_MID, 0, 396);
    lv_obj_add_event_cb(
        cancel, [](lv_event_t* e) { static_cast<WatchUi*>(lv_event_get_user_data(e))->HideOtaPanel(); },
        LV_EVENT_CLICKED, this);
}

void WatchUi::ShowOtaPanel() {
    auto& ota = WatchOta::GetInstance();
    bool ok = ota.Start();
    ota_opened_ms_ = lv_tick_get();
    lv_obj_remove_flag(ota_panel_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(ota_panel_);
    if (!ok) {
        lv_label_set_text(ota_info_label_, "Não foi possível iniciar o servidor de atualização.");
    }
    UpdateOtaPanel();
}

void WatchUi::HideOtaPanel() {
    auto& ota = WatchOta::GetInstance();
    ota.Stop();
    if (!ota.IsActive()) {
        lv_obj_add_flag(ota_panel_, LV_OBJ_FLAG_HIDDEN);
    }
}

void WatchUi::UpdateOtaPanel() {
    if (ota_panel_ == nullptr || lv_obj_has_flag(ota_panel_, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    auto& ota = WatchOta::GetInstance();
    auto state = ota.state();
    if (state == WatchOta::kOff) {
        return;
    }
    std::string ip = ota.ip();
    char info[200];
    if (ip.empty()) {
        snprintf(info, sizeof(info), "Sem Wi-Fi.\nConecte o relógio à rede para atualizar.");
    } else {
        snprintf(info, sizeof(info), "No PC, na pasta relogio:\natualizar_wifi.ps1\n\nIP  %s\nCódigo  %04d",
                 ip.c_str(), ota.code());
    }
    SetLabel(ota_info_label_, info);

    char status[64] = "";
    lv_color_t color = kMuted;
    switch (state) {
        case WatchOta::kWaiting:
            snprintf(status, sizeof(status), "Aguardando o PC...");
            lv_obj_add_flag(ota_bar_, LV_OBJ_FLAG_HIDDEN);
            break;
        case WatchOta::kReceiving:
            snprintf(status, sizeof(status), "Recebendo... %d%%", ota.progress());
            color = kMint;
            lv_obj_remove_flag(ota_bar_, LV_OBJ_FLAG_HIDDEN);
            lv_bar_set_value(ota_bar_, ota.progress(), LV_ANIM_OFF);
            break;
        case WatchOta::kDone:
            snprintf(status, sizeof(status), "Concluído! Reiniciando...");
            color = kMint;
            lv_bar_set_value(ota_bar_, 100, LV_ANIM_OFF);
            break;
        case WatchOta::kError:
            snprintf(status, sizeof(status), "%s. Tente de novo.", ota.error().c_str());
            color = kRed;
            lv_obj_add_flag(ota_bar_, LV_OBJ_FLAG_HIDDEN);
            break;
        default:
            break;
    }
    SetLabel(ota_status_label_, status);
    SetTextColor(ota_status_label_, color);

    // Close by itself after 5 minutes without an update starting.
    if ((state == WatchOta::kWaiting || state == WatchOta::kError) &&
        lv_tick_elaps(ota_opened_ms_) > 5 * 60 * 1000) {
        HideOtaPanel();
    }
}

void WatchUi::CreateLimitsPage(lv_obj_t* tile) {
    lv_obj_t* title = MakeLabel(tile, nullptr, kMint);
    lv_label_set_text(title, "Limites das IAs");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 26);

    auto make_bar = [](lv_obj_t* parent, int y) {
        lv_obj_t* bar = lv_bar_create(parent);
        lv_obj_set_size(bar, 334, 8);
        lv_obj_set_pos(bar, 0, y);
        lv_bar_set_range(bar, 0, 100);
        lv_bar_set_value(bar, 0, LV_ANIM_OFF);
        lv_obj_set_style_radius(bar, 4, LV_PART_MAIN);
        lv_obj_set_style_radius(bar, 4, LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(bar, kTrack, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_bg_color(bar, kMint, LV_PART_INDICATOR);
        lv_obj_set_style_anim_duration(bar, 0, LV_PART_MAIN);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
        return bar;
    };

    for (int i = 0; i < kLimitItems; i++) {
        lv_obj_t* card = lv_obj_create(tile);
        lv_obj_set_size(card, 366, 158);
        lv_obj_set_pos(card, 22, 70 + i * 170);
        lv_obj_set_style_radius(card, 18, 0);
        lv_obj_set_style_bg_color(card, kCard, 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(card, 1, 0);
        lv_obj_set_style_border_color(card, kCardBorder, 0);
        lv_obj_set_style_shadow_width(card, 0, 0);
        lv_obj_set_style_pad_all(card, 0, 0);
        lv_obj_set_style_pad_left(card, 16, 0);
        lv_obj_set_style_pad_right(card, 16, 0);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);

        LimitRow& row = limit_rows_[i];
        row.name = MakeLabel(card, nullptr, kText);
        lv_label_set_text(row.name, i == 0 ? "Claude" : "Codex");
        lv_obj_set_pos(row.name, 0, 8);

        row.info = MakeLabel(card, nullptr, kDim);
        lv_obj_set_width(row.info, 200);
        lv_label_set_long_mode(row.info, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(row.info, LV_TEXT_ALIGN_RIGHT, 0);
        lv_label_set_text(row.info, "");
        lv_obj_align(row.info, LV_ALIGN_TOP_RIGHT, 0, 8);

        row.label5 = MakeLabel(card, nullptr, kMuted);
        lv_label_set_text(row.label5, "5 h");
        lv_obj_set_pos(row.label5, 0, 44);
        row.pct5 = MakeLabel(card, nullptr, kSoft);
        lv_label_set_text(row.pct5, "--");
        lv_obj_align(row.pct5, LV_ALIGN_TOP_RIGHT, 0, 44);
        row.bar5 = make_bar(card, 80);

        row.label7 = MakeLabel(card, nullptr, kMuted);
        lv_label_set_text(row.label7, "Semana");
        lv_obj_set_pos(row.label7, 0, 94);
        row.pct7 = MakeLabel(card, nullptr, kSoft);
        lv_label_set_text(row.pct7, "--");
        lv_obj_align(row.pct7, LV_ALIGN_TOP_RIGHT, 0, 94);
        row.bar7 = make_bar(card, 130);
    }

    limits_status_label_ = MakeLabel(tile, nullptr, kDim);
    lv_obj_set_width(limits_status_label_, 346);
    lv_label_set_long_mode(limits_status_label_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(limits_status_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(limits_status_label_, "");
    lv_obj_align(limits_status_label_, LV_ALIGN_TOP_MID, 0, 414);
}

std::string WatchUi::LimitsUrl() {
    Settings settings("watch", false);
    std::string url = settings.GetString("limits_url");
    return url.empty() ? std::string(kDefaultLimitsUrl) : url;
}

void WatchUi::SetLimitsUrl(const std::string& url) {
    Settings settings("watch", true);
    settings.SetString("limits_url", url);
}

// Called from the LVGL task.
void WatchUi::RequestLimits(bool force) {
    if (limits_task_ == nullptr || screen_off_ || limits_fetching_.load()) {
        return;
    }
    uint32_t gap = force ? kLimitsMinGapMs : kLimitsRefreshMs;
    if (limits_requested_once_ && lv_tick_elaps(limits_last_req_ms_) < gap) {
        return;
    }
    limits_requested_once_ = true;
    limits_last_req_ms_ = lv_tick_get();
    limits_fetching_.store(true);
    if (limits_status_label_ != nullptr) {
        lv_label_set_text(limits_status_label_, "Atualizando...");
    }
    xTaskNotifyGive(limits_task_);
}

// Runs in limits_task_: network + JSON only, never touches LVGL.
void WatchUi::FetchLimits() {
    std::vector<LimitData> items;
    std::string error;

    auto* network = Board::GetInstance().GetNetwork();
    auto http = network != nullptr ? network->CreateHttp(3) : nullptr;
    if (!http) {
        error = "Sem rede";
    } else {
        http->SetTimeout(5000);
        std::string body;
        if (auto opened = http->Open("GET", LimitsUrl()); !opened) {
            error = "PC não respondeu";
        } else if (auto status = http->GetStatusCode(); !status || *status != 200) {
            error = "Erro no servidor do PC";
        } else {
            char buf[512];
            while (body.size() <= kLimitsMaxBody) {
                auto n = http->Read(buf, sizeof(buf));
                if (!n || *n <= 0) {
                    break;
                }
                body.append(buf, *n);
            }
            if (body.size() > kLimitsMaxBody) {
                error = "Resposta grande demais";
                body.clear();
            }
        }
        http->Close();

        if (error.empty()) {
            cJSON* root = cJSON_Parse(body.c_str());
            cJSON* arr = root != nullptr ? cJSON_GetObjectItem(root, "items") : nullptr;
            if (!cJSON_IsArray(arr)) {
                error = "Resposta inválida";
            } else {
                auto get_int = [](cJSON* obj, const char* key, int64_t def) -> int64_t {
                    cJSON* v = cJSON_GetObjectItem(obj, key);
                    return cJSON_IsNumber(v) ? static_cast<int64_t>(v->valuedouble) : def;
                };
                auto get_str = [](cJSON* obj, const char* key) -> std::string {
                    cJSON* v = cJSON_GetObjectItem(obj, key);
                    return cJSON_IsString(v) && v->valuestring != nullptr ? v->valuestring : "";
                };
                cJSON* it = nullptr;
                cJSON_ArrayForEach(it, arr) {
                    if (static_cast<int>(items.size()) >= kLimitItems) {
                        break;
                    }
                    LimitData d;
                    d.name = get_str(it, "name").substr(0, 16);
                    d.note = get_str(it, "note").substr(0, 64);
                    d.h5 = static_cast<int>(get_int(it, "h5", -1));
                    d.d7 = static_cast<int>(get_int(it, "d7", -1));
                    d.h5_reset = get_int(it, "h5_reset", 0);
                    d.d7_reset = get_int(it, "d7_reset", 0);
                    d.updated = get_int(it, "updated", 0);
                    items.push_back(std::move(d));
                }
            }
            cJSON_Delete(root);
        }
    }

    std::lock_guard<std::mutex> lock(limits_mutex_);
    limits_result_ = std::move(items);
    limits_error_ = std::move(error);
    limits_ready_ = true;
}

// Called from the LVGL task.
void WatchUi::ApplyLimits() {
    std::vector<LimitData> items;
    std::string error;
    {
        std::lock_guard<std::mutex> lock(limits_mutex_);
        if (!limits_ready_) {
            return;
        }
        limits_ready_ = false;
        items = limits_result_;
        error = limits_error_;
    }

    time_t now = time(nullptr);
    bool time_valid = now > 1704067200;  // 2024-01-01

    auto pct_color = [](int p) {
        if (p >= 85) return kRed;
        if (p >= 60) return kAmber;
        return kMint;
    };
    auto reset_text = [](int64_t reset, bool weekly, char* out, size_t len) {
        if (reset <= 0) {
            snprintf(out, len, "%s", weekly ? "Semana" : "5 h");
            return;
        }
        time_t t = static_cast<time_t>(reset);
        struct tm tm_r;
        localtime_r(&t, &tm_r);
        if (weekly) {
            snprintf(out, len, "Semana · %s %02d:%02d", kWeekdays[tm_r.tm_wday], tm_r.tm_hour,
                     tm_r.tm_min);
        } else {
            snprintf(out, len, "5 h · até %02d:%02d", tm_r.tm_hour, tm_r.tm_min);
        }
    };
    auto set_window = [&](lv_obj_t* label, lv_obj_t* pct, lv_obj_t* bar, int p, int64_t reset,
                          bool weekly) {
        char text[48];
        reset_text(reset, weekly, text, sizeof(text));
        lv_label_set_text(label, text);
        if (p < 0) {
            lv_label_set_text(pct, "--");
            lv_obj_set_style_text_color(pct, kDim, 0);
            lv_bar_set_value(bar, 0, LV_ANIM_OFF);
            return;
        }
        lv_color_t c = pct_color(p);
        lv_label_set_text_fmt(pct, "%d%%", p);
        lv_obj_set_style_text_color(pct, c, 0);
        lv_obj_set_style_bg_color(bar, c, LV_PART_INDICATOR);
        lv_bar_set_value(bar, p, LV_ANIM_OFF);
    };

    for (int i = 0; i < kLimitItems && i < static_cast<int>(items.size()); i++) {
        const LimitData& d = items[i];
        LimitRow& row = limit_rows_[i];
        if (!d.name.empty()) {
            lv_label_set_text(row.name, d.name.c_str());
        }
        if (!d.note.empty()) {
            lv_label_set_text(row.info, d.note.c_str());
            lv_obj_set_style_text_color(row.info, kAmber, 0);
        } else if (d.updated > 0 && time_valid) {
            int64_t age_min = (static_cast<int64_t>(now) - d.updated) / 60;
            if (age_min < 1) {
                lv_label_set_text(row.info, "agora");
            } else if (age_min < 60) {
                lv_label_set_text_fmt(row.info, "há %d min", static_cast<int>(age_min));
            } else if (age_min < 48 * 60) {
                lv_label_set_text_fmt(row.info, "há %d h", static_cast<int>(age_min / 60));
            } else {
                lv_label_set_text_fmt(row.info, "há %d dias", static_cast<int>(age_min / 1440));
            }
            lv_obj_set_style_text_color(row.info, kDim, 0);
        } else {
            lv_label_set_text(row.info, "");
        }
        set_window(row.label5, row.pct5, row.bar5, d.h5, d.h5_reset, false);
        set_window(row.label7, row.pct7, row.bar7, d.d7, d.d7_reset, true);
    }

    if (!error.empty()) {
        lv_label_set_text(limits_status_label_, error.c_str());
        lv_obj_set_style_text_color(limits_status_label_, kAmber, 0);
    } else if (time_valid) {
        struct tm tm_now;
        localtime_r(&now, &tm_now);
        lv_label_set_text_fmt(limits_status_label_, "Atualizado %02d:%02d", tm_now.tm_hour,
                              tm_now.tm_min);
        lv_obj_set_style_text_color(limits_status_label_, kDim, 0);
    } else {
        lv_label_set_text(limits_status_label_, "");
    }
}

void WatchUi::CreateSystemPage(lv_obj_t* tile) {
    lv_obj_t* title = MakeLabel(tile, nullptr, kMint);
    lv_label_set_text(title, "Sistema");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 36);

    info_label_ = MakeLabel(tile, nullptr, kText);
    lv_obj_set_width(info_label_, 340);
    lv_label_set_long_mode(info_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_line_space(info_label_, 10, 0);
    lv_label_set_text(info_label_, "");
    lv_obj_align(info_label_, LV_ALIGN_TOP_MID, 0, 100);
}

void WatchUi::CreatePageDots() {
    lv_obj_t* row = lv_obj_create(lv_layer_top());
    lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 10, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(row, LV_ALIGN_BOTTOM_MID, 0, -12);

    for (int i = 0; i < kPageCount; i++) {
        dots_[i] = lv_obj_create(row);
        lv_obj_set_size(dots_[i], 8, 8);
        lv_obj_set_style_radius(dots_[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(dots_[i], 0, 0);
        lv_obj_set_style_pad_all(dots_[i], 0, 0);
        lv_obj_remove_flag(dots_[i], LV_OBJ_FLAG_CLICKABLE);
    }
}

void WatchUi::CreateWakeShield() {
    wake_shield_ = lv_obj_create(lv_layer_sys());
    lv_obj_set_size(wake_shield_, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(wake_shield_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(wake_shield_, 0, 0);
    lv_obj_set_style_pad_all(wake_shield_, 0, 0);
    lv_obj_add_flag(wake_shield_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(wake_shield_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(wake_shield_, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_flag(wake_shield_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(wake_shield_, WakeShieldCb, LV_EVENT_PRESSED, this);
    lv_obj_add_event_cb(wake_shield_, WakeShieldCb, LV_EVENT_RELEASED, this);
    lv_obj_add_event_cb(wake_shield_, WakeShieldCb, LV_EVENT_PRESS_LOST, this);
}

void WatchUi::SetChatMessage(const char* role, const char* content) {
    if (ai_msg_label_ == nullptr || ai_role_label_ == nullptr) {
        return;
    }
    if (content == nullptr || content[0] == '\0') {
        ClearChatMessages();
        return;
    }
    has_chat_msg_ = true;
    if (role != nullptr && strcmp(role, "user") == 0) {
        lv_label_set_text(ai_role_label_, "Você");
        lv_obj_set_style_text_color(ai_role_label_, kBlue, 0);
        lv_obj_set_style_text_color(ai_msg_label_, kSoft, 0);
    } else if (role != nullptr && strcmp(role, "assistant") == 0) {
        lv_label_set_text(ai_role_label_, "Milla");
        lv_obj_set_style_text_color(ai_role_label_, kMint, 0);
        lv_obj_set_style_text_color(ai_msg_label_, kText, 0);
    } else {
        lv_label_set_text(ai_role_label_, "Sistema");
        lv_obj_set_style_text_color(ai_role_label_, kAmber, 0);
        lv_obj_set_style_text_color(ai_msg_label_, kSoft, 0);
    }
    lv_label_set_text(ai_msg_label_, content);
}

void WatchUi::ClearChatMessages() {
    has_chat_msg_ = false;
    if (ai_role_label_ != nullptr) {
        lv_label_set_text(ai_role_label_, "");
    }
    if (ai_msg_label_ != nullptr) {
        lv_obj_set_style_text_color(ai_msg_label_, kMuted, 0);
        lv_label_set_text(ai_msg_label_, "Toque no rosto para falar");
    }
}

void WatchUi::SetEmotion(const char* emotion) {
    if (emotion == nullptr || emotion[0] == '\0') {
        current_emotion_ = "neutral";
    } else {
        current_emotion_ = emotion;
    }
    UpdateMillaFace(Application::GetInstance().GetDeviceState());
}

void WatchUi::SyncSettingsUi() {
    if (brightness_val_label_ != nullptr) {
        if (auto* bl = Board::GetInstance().GetBacklight()) {
            int b = static_cast<int>(bl->brightness());
            if (b > 0) {
                target_brightness_ = b;
            }
            int show_b = target_brightness_ > 0 ? target_brightness_ : 75;
            lv_label_set_text_fmt(brightness_val_label_, "%d%%", show_b);
        }
    }
    if (volume_val_label_ != nullptr) {
        if (auto* codec = Board::GetInstance().GetAudioCodec()) {
            lv_label_set_text_fmt(volume_val_label_, "%d%%", codec->output_volume());
        }
    }
    if (solar_val_label_ != nullptr) {
        lv_label_set_text(solar_val_label_, SolarModeText(solar_mode_));
    }
    if (timeout_val_label_ != nullptr) {
        lv_label_set_text(timeout_val_label_, TimeoutText(screen_off_ms_));
    }
    if (usb_awake_switch_ != nullptr) {
        if (keep_awake_usb_) {
            lv_obj_add_state(usb_awake_switch_, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(usb_awake_switch_, LV_STATE_CHECKED);
        }
    }
#if CONFIG_USE_DEVICE_AEC
    if (aec_switch_ != nullptr) {
        bool aec_on = (Application::GetInstance().GetAecMode() == kAecOnDeviceSide);
        if (aec_on) {
            lv_obj_add_state(aec_switch_, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(aec_switch_, LV_STATE_CHECKED);
        }
    }
#endif
}

void WatchUi::ResetConfirmButtons() {
    if (wifi_confirm_ms_ != 0 && lv_tick_elaps(wifi_confirm_ms_) >= kConfirmWindowMs) {
        wifi_confirm_ms_ = 0;
        if (wifi_btn_label_ != nullptr) {
            lv_label_set_text(wifi_btn_label_, "Configurar Wi-Fi");
        }
    }
    if (poweroff_confirm_ms_ != 0 && lv_tick_elaps(poweroff_confirm_ms_) >= kConfirmWindowMs) {
        poweroff_confirm_ms_ = 0;
        if (poweroff_btn_label_ != nullptr) {
            lv_label_set_text(poweroff_btn_label_, "Desligar relógio");
        }
    }
}

void WatchUi::SleepNow(bool manual) {
    EnterScreenSleep(manual);
}

void WatchUi::EnterScreenSleep(bool manual) {
    if (screen_off_ || !on_sleep_) {
        return;
    }
    screen_off_ = true;
    manual_sleep_ = manual;
    waiting_release_ = false;
    wifi_confirm_ms_ = 0;
    poweroff_confirm_ms_ = 0;
    if (wake_shield_ != nullptr) {
        lv_obj_remove_flag(wake_shield_, LV_OBJ_FLAG_HIDDEN);
    }
    HideOtaPanel();           // power button: stop the update server (unless writing)
    SyncStopwatchRefresh();   // no 100 ms redraws while dark
    on_sleep_(manual);
}

void WatchUi::ReleaseWakeShield() {
    waiting_release_ = false;
    if (wake_shield_ != nullptr) {
        lv_obj_add_flag(wake_shield_, LV_OBJ_FLAG_HIDDEN);
    }
}

void WatchUi::Wake(bool for_assistant, bool from_touch) {
    uint32_t now_ms = lv_tick_get();
    last_keep_awake_ms_ = now_ms;
    manual_sleep_ = false;
    if (!screen_off_) {
        lv_display_trigger_activity(nullptr);
        return;
    }

    screen_off_ = false;
    if (from_touch) {
        waiting_release_ = true;
    } else {
        ReleaseWakeShield();
    }

    auto state = Application::GetInstance().GetDeviceState();
    auto prepare_ui = [this, for_assistant, state, now_ms]() {
        UpdateClock(true);
        if (for_assistant) {
            last_active_ms_ = now_ms;
            was_busy_ = true;
            GoToPage(kPageAssistant, false);
        } else {
            GoToPage(kPageClock, false);
            UpdateBattery();
        }
        UpdateAssistant(state, true);
        UpdateDots();
    };

    if (on_wake_) {
        on_wake_(prepare_ui);
    } else {
        prepare_ui();
        lv_display_trigger_activity(nullptr);
    }

    // If the waking tap already ended while the panel was waking (~120 ms),
    // release the shield immediately so the next gesture works with zero delay.
    if (from_touch && waiting_release_) {
        bool any_pressed = false;
        for (lv_indev_t* indev = lv_indev_get_next(nullptr); indev != nullptr;
             indev = lv_indev_get_next(indev)) {
            lv_indev_read(indev);
            if (lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) {
                any_pressed = true;
                break;
            }
        }
        if (!any_pressed) {
            ReleaseWakeShield();
        }
    }
}

void WatchUi::ShowAssistantPage() {
    uint32_t now_ms = lv_tick_get();
    last_active_ms_ = now_ms;
    last_keep_awake_ms_ = now_ms;
    lv_display_trigger_activity(nullptr);
    GoToPage(kPageAssistant, true);
}

void WatchUi::SetTextFont(const lv_font_t* text_font) {
    if (tileview_ != nullptr && text_font != nullptr) {
        lv_obj_set_style_text_font(tileview_, text_font, 0);
    }
}

int WatchUi::ActivePage() const {
    lv_obj_t* active = lv_tileview_get_tile_active(tileview_);
    for (int i = 0; i < kPageCount; i++) {
        if (tiles_[i] == active) return i;
    }
    return kPageClock;
}

void WatchUi::GoToPage(int page, bool animate) {
    if (ActivePage() == page) {
        return;
    }
    lv_tileview_set_tile(tileview_, tiles_[page], animate ? LV_ANIM_ON : LV_ANIM_OFF);
    UpdateDots();
}

void WatchUi::UpdateDots() {
    int active = ActivePage();
    for (int i = 0; i < kPageCount; i++) {
        lv_obj_set_style_bg_color(dots_[i], i == active ? kText : kTrack, 0);
        lv_obj_set_style_bg_opa(dots_[i], LV_OPA_COVER, 0);
    }
    if (active == kPageSettings) {
        SyncSettingsUi();
    } else if (active == kPageSystem) {
        UpdateSystemPage();
    } else if (active == kPageAssistant) {
        UpdateClock(true);
        UpdateAssistant(Application::GetInstance().GetDeviceState(), true);
    } else if (active == kPageTimer) {
        UpdateTimerPage();
#if WATCH_ENABLE_LIMITS_PAGE
    } else if (active == kPageLimits) {
        RequestLimits(true);
#endif
    }
    SyncStopwatchRefresh();
}

void WatchUi::UpdateClock(bool force) {
    time_t now = time(nullptr);
    struct tm tm_now;
    localtime_r(&now, &tm_now);

    bool valid = (tm_now.tm_year + 1900) >= 2024;
    if (!valid) {
        if (force || last_minute_ != -1) {
            lv_label_set_text(time_label_, "--:--");
            lv_label_set_text(seconds_label_, "");
            lv_label_set_text(date_label_, "sincronizando...");
            lv_label_set_text(greeting_label_, "Solar Minimal");
            if (ai_time_label_ != nullptr) {
                lv_label_set_text(ai_time_label_, "--:--");
            }
            last_minute_ = -1;
        }
        return;
    }

    if (force || tm_now.tm_sec != last_second_) {
        last_second_ = tm_now.tm_sec;
        lv_label_set_text_fmt(seconds_label_, ":%02d", tm_now.tm_sec);
    }

    if (!force && tm_now.tm_min == last_minute_) return;
    last_minute_ = tm_now.tm_min;

    char hhmm[8];
    snprintf(hhmm, sizeof(hhmm), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
    lv_label_set_text(time_label_, hhmm);
    if (ai_time_label_ != nullptr) {
        lv_label_set_text(ai_time_label_, hhmm);
    }
    lv_label_set_text_fmt(date_label_, "%s · %02d/%02d", kWeekdays[tm_now.tm_wday], tm_now.tm_mday,
                          tm_now.tm_mon + 1);

    int period = PeriodFromHour(tm_now.tm_hour);
    lv_label_set_text(greeting_label_, GreetingForPeriod(period));
    ApplySolarTheme(period, false);
}

void WatchUi::UpdateBattery() {
    int level = 0;
    bool charging = false, discharging = false;
    if (Board::GetInstance().GetBatteryLevel(level, charging, discharging)) {
        cached_discharging_ = discharging;
        lv_label_set_text_fmt(battery_label_, "%s %d", BatterySymbol(level, charging), level);
        lv_obj_set_style_text_color(battery_label_, level <= 15 && !charging ? kRed : kMuted, 0);
    } else {
        lv_label_set_text(battery_label_, "");
    }
}

void WatchUi::UpdateAssistant(int state, bool force) {
    if (!force && state == last_status_) return;
    last_status_ = state;

    int period = last_period_ >= 0 ? last_period_ : 1;
    lv_color_t solar_accent, solar_halo;
    ResolveSolarPalette(period, solar_accent, solar_halo);

    lv_color_t accent = solar_accent;
    lv_color_t halo = solar_halo;
    const char* status_txt = StatusText(static_cast<DeviceState>(state));

    switch (static_cast<DeviceState>(state)) {
        case kDeviceStateListening:
            accent = kBlue;
            halo = kBlueHalo;
            break;
        case kDeviceStateSpeaking:
            accent = kMint;
            halo = kMintHalo;
            break;
        case kDeviceStateConnecting:
        case kDeviceStateActivating:
        case kDeviceStateWifiConfiguring:
            accent = kAmber;
            halo = kAmberHalo;
            break;
        case kDeviceStateFatalError:
            accent = kRed;
            halo = kCoralHalo;
            break;
        case kDeviceStateIdle:
        default:
            accent = solar_accent;
            halo = solar_halo;
            break;
    }

    // Sync Clock footer Milla indicator
    if (clock_milla_dot_ != nullptr) {
        lv_obj_set_style_bg_color(clock_milla_dot_, accent, 0);
    }
    if (clock_milla_label_ != nullptr) {
        lv_label_set_text(clock_milla_label_,
                          state == kDeviceStateIdle ? "Milla" : status_txt);
        lv_obj_set_style_text_color(clock_milla_label_,
                                    state == kDeviceStateIdle ? kMuted : accent, 0);
    }

    // Sync Assistant page Solar halo & status header
    if (ai_halo_ != nullptr) {
        lv_obj_set_style_bg_color(ai_halo_, halo, 0);
    }
    if (ai_state_dot_ != nullptr) {
        lv_obj_set_style_bg_color(ai_state_dot_, accent, 0);
    }
    if (ai_state_label_ != nullptr) {
        lv_label_set_text(ai_state_label_, status_txt);
        lv_obj_set_style_text_color(ai_state_label_,
                                    state == kDeviceStateIdle ? kSoft : accent, 0);
    }

    // Reset back to calm hint when returning to Idle without active system alert
    if (state == kDeviceStateIdle && !has_chat_msg_) {
        ClearChatMessages();
    }

    UpdateMillaFace(state);
}

void WatchUi::UpdateMillaFace(int state) {
    if (ai_eye_left_ == nullptr || ai_eye_right_ == nullptr || ai_mouth_ == nullptr) {
        return;
    }

    int period = last_period_ >= 0 ? last_period_ : 1;
    lv_color_t solar_accent, solar_halo;
    ResolveSolarPalette(period, solar_accent, solar_halo);

    lv_color_t eye_color = solar_accent;
    int left_h = kFullEyeH;
    int right_h = kFullEyeH;
    int mouth_w = 42;
    int mouth_h = 6;
    lv_color_t mouth_color = kDim;

    auto dev_state = static_cast<DeviceState>(state);
    if (dev_state == kDeviceStateListening) {
        eye_color = kBlue;
        left_h = kFullEyeH + 8;
        right_h = kFullEyeH + 8;
        mouth_w = (tick_count_ % 2 == 0) ? 20 : 30;
        mouth_h = 8;
        mouth_color = kBlue;
    } else if (dev_state == kDeviceStateSpeaking) {
        eye_color = kMint;
        // Modulate mouth smoothly while Milla speaks
        mouth_w = (tick_count_ % 2 == 0) ? 62 : 34;
        mouth_h = (tick_count_ % 2 == 0) ? 18 : 8;
        mouth_color = kMint;
    } else if (dev_state == kDeviceStateFatalError) {
        eye_color = kRed;
        left_h = 46;
        right_h = 46;
        mouth_w = 50;
        mouth_h = 6;
        mouth_color = kRed;
    }

    // React to server emotions on Milla's Full Face!
    const std::string& emo = current_emotion_;
    if (emo == "happy" || emo == "laughing" || emo == "funny" || emo == "loving") {
        left_h = 56;
        right_h = 56;
        mouth_w = (dev_state == kDeviceStateSpeaking && tick_count_ % 2 == 0) ? 72 : 58;
        mouth_h = (dev_state == kDeviceStateSpeaking && tick_count_ % 2 == 0) ? 20 : 12;
        mouth_color = eye_color;
    } else if (emo == "winking") {
        right_h = kFullEyeBlinkH;
        mouth_w = 48;
        mouth_h = 10;
        mouth_color = eye_color;
    } else if (emo == "surprised" || emo == "shocked") {
        left_h = kFullEyeH + 12;
        right_h = kFullEyeH + 12;
        mouth_w = 22;
        mouth_h = 22;
        mouth_color = eye_color;
    } else if (emo == "thinking" || emo == "confused") {
        left_h = 70;
        right_h = 96;
        mouth_w = 26;
        mouth_h = 6;
    } else if (emo == "sad" || emo == "crying" || emo == "sleepy") {
        left_h = 42;
        right_h = 42;
        mouth_w = 24;
        mouth_h = 5;
    } else if (emo == "angry") {
        eye_color = kCoral;
        left_h = 48;
        right_h = 48;
        mouth_w = 46;
        mouth_h = 8;
        mouth_color = kCoral;
    }

    // Periodic natural blink (~0.5 s every 4 s)
    bool blink = (dev_state != kDeviceStateListening) && ((tick_count_ % 8) == 0);
    if (blink) {
        left_h = kFullEyeBlinkH;
        right_h = kFullEyeBlinkH;
    }

    lv_obj_set_height(ai_eye_left_, left_h);
    lv_obj_set_height(ai_eye_right_, right_h);
    lv_obj_set_style_radius(ai_eye_left_, left_h < kFullEyeW ? left_h / 2 : kFullEyeW / 2, 0);
    lv_obj_set_style_radius(ai_eye_right_, right_h < kFullEyeW ? right_h / 2 : kFullEyeW / 2, 0);
    lv_obj_set_style_bg_color(ai_eye_left_, eye_color, 0);
    lv_obj_set_style_bg_color(ai_eye_right_, eye_color, 0);

    lv_obj_set_size(ai_mouth_, mouth_w, mouth_h);
    lv_obj_set_style_radius(ai_mouth_, mouth_h / 2, 0);
    lv_obj_set_style_bg_color(ai_mouth_, mouth_color, 0);
}

void WatchUi::UpdateSystemPage() {
    char text[512];
    int n = 0;

    int level = 0;
    bool charging = false, discharging = false;
    if (Board::GetInstance().GetBatteryLevel(level, charging, discharging)) {
        n += snprintf(text + n, sizeof(text) - n, "Bateria: %d%%%s\n", level,
                      charging ? " (carregando)" : "");
    }

    wifi_ap_record_t ap = {};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        n += snprintf(text + n, sizeof(text) - n, "Wi-Fi: %s\nSinal: %d dBm\n",
                      reinterpret_cast<const char*>(ap.ssid), ap.rssi);
        esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        esp_netif_ip_info_t ip = {};
        if (netif != nullptr && esp_netif_get_ip_info(netif, &ip) == ESP_OK) {
            n += snprintf(text + n, sizeof(text) - n, "IP: " IPSTR "\n", IP2STR(&ip.ip));
        }
    } else {
        n += snprintf(text + n, sizeof(text) - n, "Wi-Fi: desconectado\n");
    }

    uint32_t up = static_cast<uint32_t>(esp_timer_get_time() / 1000000);
    n += snprintf(text + n, sizeof(text) - n, "Ligado há: %luh %02lum\n",
                  static_cast<unsigned long>(up / 3600),
                  static_cast<unsigned long>((up / 60) % 60));

    n += snprintf(text + n, sizeof(text) - n, "RAM livre: %u KB\nPSRAM livre: %u KB\n",
                  static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                  static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    snprintf(text + n, sizeof(text) - n, "Firmware: %s", esp_app_get_description()->version);

    lv_label_set_text(info_label_, text);
}

void WatchUi::Tick() {
    tick_count_++;
    uint32_t now_ms = lv_tick_get();

    bool any_pressed = false;
    for (lv_indev_t* indev = lv_indev_get_next(nullptr); indev != nullptr;
         indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) {
            any_pressed = true;
            break;
        }
    }

    if (!screen_off_ && waiting_release_ && !any_pressed) {
        ReleaseWakeShield();
    }

    // Never run blocking I2C reads or label redraws while touching or swiping.
    if (!screen_off_ && (any_pressed || lv_obj_is_scrolling(tileview_))) {
        return;
    }

    ResetConfirmButtons();

    auto& app = Application::GetInstance();
    auto state = app.GetDeviceState();
    bool busy = IsBusyState(state);

    // Poll PMIC discharging status every 2 s instead of every 500 ms.
    if (tick_count_ % 4 == 0) {
        int level = 0;
        bool charging = false;
        bool discharging = false;
        if (Board::GetInstance().GetBatteryLevel(level, charging, discharging)) {
            cached_discharging_ = discharging;
        }
    }

    // Auto-sleep respects the user's timeout and "Acesa no USB" settings.
    // Never auto-switch to Milla when waking or connecting in the background.
    bool blocked_by_usb = keep_awake_usb_ && !cached_discharging_;
    bool ota_open = ota_panel_ != nullptr && !lv_obj_has_flag(ota_panel_, LV_OBJ_FLAG_HIDDEN);
    if (ota_open || timer_ringing_.load()) {
        last_keep_awake_ms_ = now_ms;  // update panel / ringing alarm keeps the screen on
    }
    bool can_auto_sleep = (screen_off_ms_ > 0) && !blocked_by_usb && app.CanEnterSleepMode();
    if (!app.CanEnterSleepMode()) {
        last_keep_awake_ms_ = now_ms;
        if (screen_off_ && !manual_sleep_) {
            Wake(false, false);
        }
    } else if (blocked_by_usb) {
        last_keep_awake_ms_ = now_ms;
        if (screen_off_ && !manual_sleep_) {
            Wake(false, false);
        }
    } else if (!screen_off_ && can_auto_sleep) {
        if (lv_tick_elaps(last_keep_awake_ms_) >= screen_off_ms_ &&
            lv_display_get_inactive_time(nullptr) >= screen_off_ms_) {
            EnterScreenSleep(false);
            return;
        }
    }

    if (screen_off_) {
        return;
    }

    if (ota_open) {
        UpdateOtaPanel();
    }

    // Milla runs silently in the background; only enter the Assistant page when the
    // user swipes there manually or presses the BOOT button.
    int page = ActivePage();
    bool timer_active = sw_running_ || tm_state_ != kTimerIdle || tm_expired_;
    if (busy || ota_open || (page == kPageTimer && timer_active)) {
        last_active_ms_ = now_ms;
    } else if (page != kPageClock && lv_tick_elaps(last_active_ms_) > kReturnHomeMs &&
               lv_display_get_inactive_time(nullptr) > kReturnHomeMs) {
        GoToPage(kPageClock, true);
    }
    was_busy_ = busy;

    // Only redraw what is visible
    page = ActivePage();
    if (page == kPageClock) {
        UpdateClock(false);
        UpdateAssistant(state);
        if (tick_count_ % 20 == 0) {  // every 10 s
            UpdateBattery();
        }
    } else if (page == kPageAssistant) {
        UpdateClock(false);
        UpdateAssistant(state);
        UpdateMillaFace(state);
    } else if (page == kPageTimer) {
        UpdateTimerPage();
#if WATCH_ENABLE_LIMITS_PAGE
    } else if (page == kPageLimits) {
        ApplyLimits();
        RequestLimits(false);  // every 60 s while the page stays open
#endif
    } else if (page == kPageSystem && tick_count_ % 4 == 0) {  // every 2 s
        UpdateSystemPage();
    }
}

void WatchUi::TimerCb(lv_timer_t* timer) {
    auto* self = static_cast<WatchUi*>(lv_timer_get_user_data(timer));
    self->Tick();
}

void WatchUi::TileChangedCb(lv_event_t* e) {
    auto* self = static_cast<WatchUi*>(lv_event_get_user_data(e));
    self->UpdateDots();
    if (self->ActivePage() == kPageClock) {
        self->UpdateClock(true);
        self->UpdateBattery();
    }
}

void WatchUi::WakeShieldCb(lv_event_t* e) {
    auto* self = static_cast<WatchUi*>(lv_event_get_user_data(e));
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        if (self->screen_off_) {
            self->Wake(false, true);
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (!self->screen_off_) {
            self->ReleaseWakeShield();
        }
    }
}
