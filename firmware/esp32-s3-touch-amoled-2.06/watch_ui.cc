#include "watch_ui.h"

#include "application.h"
#include "assets/lang_config.h"
#include "board.h"
#include "settings.h"
#include "ssid_manager.h"

#include <cJSON.h>
#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_lvgl_port.h>
#include <esp_system.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <freertos/idf_additions.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>

#define TAG "WatchUi"

LV_FONT_DECLARE(font_noto_sans_basic_30_4);
LV_FONT_DECLARE(font_noto_sans_basic_20_4);

#define FONT_TEXT (&font_noto_sans_basic_30_4)
#define FONT_SMALL (&font_noto_sans_basic_20_4)
// Algarismos grandes gerados no tamanho final (lv_font_conv, Montserrat Medium). Ampliar a fonte
// de 48 px com transform_scale obrigava o LVGL a desenhar numa camada e reescalar a cada quadro.
LV_FONT_DECLARE(font_watch_digits_96);
LV_FONT_DECLARE(font_watch_digits_84);
#define FONT_CLOCK (&font_watch_digits_96)
#define FONT_DIGITS (&font_watch_digits_84)

namespace {

constexpr uint32_t kColorBg = 0x000000;
constexpr uint32_t kColorCard = 0x1A1A1A;
constexpr uint32_t kColorMuted = 0x8A8A8A;
constexpr uint32_t kColorTrack = 0x262626;
constexpr uint32_t kColorListen = 0x4ADE80;
constexpr uint32_t kColorBusy = 0x60A5FA;
constexpr uint32_t kColorDanger = 0xF87171;

struct SolarOption {
    const char* name;
    uint32_t color;
};
constexpr SolarOption kSolarOptions[] = {
    {"Azul", 0x38BDF8},
    {"Ice", 0x60A5FA},
    {"Cobalt", 0x3B82F6},
    {"Verde", 0x4ADE80},
    {"Âmbar", 0xFBBF24},
    {"Coral", 0xFB7185},
    {"Branco", 0xF5F5F5},
};
constexpr int kSolarCount = sizeof(kSolarOptions) / sizeof(kSolarOptions[0]);

void TapMilla(lv_event_t* e) { static_cast<WatchUi*>(lv_event_get_user_data(e))->OnMillaTap(); }

constexpr int kScreenOffOptions[] = {15, 30, 60, 120, 0};
constexpr int kScreenOffCount = sizeof(kScreenOffOptions) / sizeof(kScreenOffOptions[0]);

constexpr int kWifiSleepOptions[] = {5, 15, 30, 0};
constexpr int kWifiSleepCount = sizeof(kWifiSleepOptions) / sizeof(kWifiSleepOptions[0]);

constexpr int64_t kWeatherCacheUs = 15LL * 60 * 1000 * 1000;
constexpr size_t kWeatherMaxBody = 4096;

const char* WeatherCodeDesc(int code) {
    if (code == 0) return "Céu limpo";
    if (code == 1) return "Predom. limpo";
    if (code == 2) return "Parc. nublado";
    if (code == 3) return "Nublado";
    if (code == 45 || code == 48) return "Neblina";
    if (code >= 51 && code <= 57) return "Garoa";
    if (code == 61 || code == 80) return "Chuva fraca";
    if (code == 63 || code == 81) return "Chuva";
    if (code == 65 || code == 82) return "Chuva forte";
    if (code >= 71 && code <= 77) return "Neve";
    if (code >= 95) return "Tempestade";
    return "Tempo variável";
}

constexpr const char* kWeekdays[] = {"Dom", "Seg", "Ter", "Qua", "Qui", "Sex", "Sáb"};

constexpr int kTimerMaxS = 99 * 60 + 59;
constexpr int kRingSeconds = 30;
constexpr int64_t kConfirmUs = 3 * 1000 * 1000;

// Trava do LVGL para chamadas de fora da task do LVGL (o mutex é recursivo).
class UiLock {
public:
    UiLock() : locked_(lvgl_port_lock(0)) {}
    ~UiLock() {
        if (locked_) {
            lvgl_port_unlock();
        }
    }

private:
    bool locked_;
};

lv_obj_t* MakeLabel(lv_obj_t* parent, const lv_font_t* font, uint32_t color, const char* text) {
    lv_obj_t* label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_label_set_text(label, text);
    return label;
}

lv_obj_t* MakeButton(lv_obj_t* parent, const char* text, int w, int h, lv_obj_t** label_out,
                     uint32_t bg = kColorCard) {
    lv_obj_t* btn = lv_button_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, h / 2, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x333333), LV_STATE_PRESSED);
    lv_obj_t* label = MakeLabel(btn, FONT_SMALL, 0xFFFFFF, text);
    lv_obj_center(label);
    if (label_out) {
        *label_out = label;
    }
    return btn;
}

// Só mexe no texto se mudou (evita redesenhar a tela à toa).
void SetText(lv_obj_t* label, const char* text) {
    const char* old = lv_label_get_text(label);
    if (old == nullptr || strcmp(old, text) != 0) {
        lv_label_set_text(label, text);
    }
}

void SetTextFmt(lv_obj_t* label, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void SetTextFmt(lv_obj_t* label, const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    SetText(label, buf);
}

void PrepareTile(lv_obj_t* tile) {
    lv_obj_set_style_bg_opa(tile, LV_OPA_TRANSP, 0);
    lv_obj_set_scrollbar_mode(tile, LV_SCROLLBAR_MODE_OFF);
}

// Objeto decorativo: não recebe toque e passa o clique para o pai.
void Passive(lv_obj_t* obj) {
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(obj, LV_OBJ_FLAG_EVENT_BUBBLE);
}

bool TimeValid(struct tm& out) {
    time_t now = time(nullptr);
    localtime_r(&now, &out);
    return out.tm_year >= 2024 - 1900;
}

void FormatMmSs(char* buf, size_t len, int seconds) {
    if (seconds < 0) {
        seconds = 0;
    }
    if (seconds >= 3600) {
        snprintf(buf, len, "%d:%02d:%02d", seconds / 3600, (seconds / 60) % 60, seconds % 60);
    } else {
        snprintf(buf, len, "%02d:%02d", seconds / 60, seconds % 60);
    }
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Construção

WatchUi::WatchUi(WatchHost* host, int width, int height)
    : host_(host), width_(width), height_(height) {
    LoadSettings();

    screen_ = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(screen_, lv_color_hex(kColorBg), 0);
    lv_obj_set_style_bg_opa(screen_, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(screen_, FONT_TEXT, 0);
    lv_obj_set_style_text_color(screen_, lv_color_white(), 0);
    lv_obj_set_scrollbar_mode(screen_, LV_SCROLLBAR_MODE_OFF);

    tileview_ = lv_tileview_create(screen_);
    lv_obj_set_size(tileview_, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(tileview_, LV_OPA_TRANSP, 0);
    lv_obj_set_scrollbar_mode(tileview_, LV_SCROLLBAR_MODE_OFF);

    tile_apps_ = lv_tileview_add_tile(tileview_, 0, 0, LV_DIR_RIGHT);
    tile_clock_ = lv_tileview_add_tile(tileview_, 1, 0, LV_DIR_HOR);
    tile_milla_ = lv_tileview_add_tile(tileview_, 2, 0, LV_DIR_LEFT);
    for (lv_obj_t* t : {tile_apps_, tile_clock_, tile_milla_}) {
        PrepareTile(t);
    }

    // Apps em tela cheia (por cima das páginas, escondidos até abrir pela grade).
    app_timer_ = CreateAppScreen(&tile_timer_);
    app_stopwatch_ = CreateAppScreen(&tile_stopwatch_);
    app_weather_ = CreateAppScreen(&tile_weather_);
    app_system_ = CreateAppScreen(&tile_system_);
    app_settings_ = CreateAppScreen(&tile_settings_);
    lv_obj_add_event_cb(
        tileview_,
        [](lv_event_t* e) {
            auto self = static_cast<WatchUi*>(lv_event_get_user_data(e));
            self->UpdateDots();
            self->sys_ticks_ = 0;
            self->battery_ticks_ = 0;
        },
        LV_EVENT_VALUE_CHANGED, this);

    RegisterApps();
    BuildApps();
    BuildClock();
    BuildMilla();
    BuildTimer();
    BuildStopwatch();
    BuildWeather();
    BuildSystem();
    BuildSettings();
    BuildDots();
    BuildBatteryBar();

    // Começa sempre na tela principal (relógio).
    lv_tileview_set_tile(tileview_, tile_clock_, LV_ANIM_OFF);
    lv_screen_load(screen_);

    esp_timer_create_args_t args = {};
    args.callback = [](void* arg) { static_cast<WatchUi*>(arg)->OnCountdownTick(); };
    args.arg = this;
    args.dispatch_method = ESP_TIMER_TASK;
    args.name = "watch_countdown";
    args.skip_unhandled_events = true;
    ESP_ERROR_CHECK(esp_timer_create(&args, &countdown_timer_));

    // Task leve em PSRAM para buscar clima (Open-Meteo) sem travar o LVGL.
    xTaskCreatePinnedToCoreWithCaps(
        [](void* arg) {
            auto* self = static_cast<WatchUi*>(arg);
            while (true) {
                ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
                self->FetchWeather();
                self->weather_fetching_.store(false);
            }
        },
        "watch_weather", 8192, this, 2, &weather_task_, 0, MALLOC_CAP_SPIRAM);

    ui_timer_ = lv_timer_create(
        [](lv_timer_t* t) { static_cast<WatchUi*>(lv_timer_get_user_data(t))->Tick(); }, 250,
        this);

    UpdateBattery(true);
    UpdateClock(true);
    UpdatePulseWave(true);
    UpdateFace();
    UpdateTimerPage();
    UpdateStopwatchPage();
    UpdateDots();

    ESP_LOGI(TAG, "Watch UI created (Pulse Line + Milla Full Face, screen_off=%lus, wifi_sleep=%dm)",
             (unsigned long)screen_off_s_, wifi_sleep_min_);
}

WatchUi::~WatchUi() {
    if (countdown_timer_) {
        esp_timer_stop(countdown_timer_);
        esp_timer_delete(countdown_timer_);
    }
    if (ui_timer_) {
        lv_timer_delete(ui_timer_);
    }
    if (weather_task_) {
        vTaskDelete(weather_task_);
        weather_task_ = nullptr;
    }
    if (battery_pill_) {
        lv_obj_delete(battery_pill_);
    }
}

void WatchUi::LoadSettings() {
    Settings settings("watch");
    screen_off_s_ = settings.GetInt("screen_off_s", 30);
    usb_awake_ = settings.GetBool("usb_awake", true);
    solar_mode_ = settings.GetInt("theme_color", 0);
    wifi_sleep_min_ = settings.GetInt("wifi_sleep_min", 5);
    weather_city_ = settings.GetString("weather_city", "");
    weather_lat_ = settings.GetString("weather_lat", "");
    weather_lon_ = settings.GetString("weather_lon", "");
    if (solar_mode_ < 0 || solar_mode_ >= kSolarCount) {
        solar_mode_ = 0;
    }
    if (screen_off_s_ < 0) {
        screen_off_s_ = 30;
    }
    if (wifi_sleep_min_ < 0) {
        wifi_sleep_min_ = 5;
    }
}

void WatchUi::SaveSettings() {
    Settings settings("watch", true);
    settings.SetInt("screen_off_s", screen_off_s_);
    settings.SetBool("usb_awake", usb_awake_);
    settings.SetInt("theme_color", solar_mode_);
    settings.SetInt("wifi_sleep_min", wifi_sleep_min_);
}

lv_color_t WatchUi::SolarColor() const {
    return lv_color_hex(kSolarOptions[solar_mode_].color);
}

// Ícones da grade de apps. Apps novos entram aqui e abrem em tela cheia (OpenApp).
void WatchUi::RegisterApps() {
    apps_ = {
        {"Timer", nullptr, AppIcon::kTimer, [this]() { OpenApp(app_timer_); }},
        {"Cronômetro", LV_SYMBOL_PLAY, AppIcon::kSymbol, [this]() { OpenApp(app_stopwatch_); }},
        {"Clima", nullptr, AppIcon::kWeather, [this]() { OpenApp(app_weather_); }},
        {"Sistema", LV_SYMBOL_BARS, AppIcon::kSymbol, [this]() { OpenApp(app_system_); }},
        {"Configurações", LV_SYMBOL_SETTINGS, AppIcon::kSymbol, [this]() { OpenApp(app_settings_); }},
        {"Atualizar", LV_SYMBOL_DOWNLOAD, AppIcon::kSymbol, [this]() { OpenOta(); }},
    };
}

void WatchUi::BuildApps() {
    app_theme_labels_.clear();
    app_theme_bgs_.clear();
    app_theme_arcs_.clear();
    app_theme_borders_.clear();

    lv_obj_t* title = MakeLabel(tile_apps_, FONT_TEXT, 0xF8FAFC, "Apps");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 46);

    lv_obj_t* accent_line = lv_obj_create(tile_apps_);
    lv_obj_remove_style_all(accent_line);
    lv_obj_set_size(accent_line, 34, 3);
    lv_obj_set_style_radius(accent_line, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(accent_line, SolarColor(), 0);
    lv_obj_set_style_bg_opa(accent_line, LV_OPA_COVER, 0);
    lv_obj_align(accent_line, LV_ALIGN_TOP_MID, 0, 82);
    Passive(accent_line);
    app_theme_bgs_.push_back(accent_line);

    // Grade de 2 colunas em cards escuros com borda hairline; rola na vertical com mais apps.
    apps_grid_ = lv_obj_create(tile_apps_);
    lv_obj_remove_style_all(apps_grid_);
    lv_obj_set_size(apps_grid_, width_ - 32, height_ - 130);
    lv_obj_align(apps_grid_, LV_ALIGN_TOP_MID, 0, 96);
    lv_obj_set_flex_flow(apps_grid_, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(apps_grid_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_column(apps_grid_, 12, 0);
    lv_obj_set_style_pad_row(apps_grid_, 12, 0);
    lv_obj_set_style_pad_bottom(apps_grid_, 20, 0);
    lv_obj_set_scroll_dir(apps_grid_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(apps_grid_, LV_SCROLLBAR_MODE_OFF);

    const int cell_w = (width_ - 32 - 12) / 2;
    for (size_t i = 0; i < apps_.size(); i++) {
        const AppEntry& app = apps_[i];
        lv_obj_t* cell = lv_obj_create(apps_grid_);
        lv_obj_remove_style_all(cell);
        lv_obj_set_size(cell, cell_w, 104);
        lv_obj_set_style_radius(cell, 24, 0);
        lv_obj_set_style_bg_color(cell, lv_color_hex(0x070C14), 0);
        lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(cell, 1, 0);
        lv_obj_set_style_border_color(cell, lv_color_hex(0x1E293B), 0);
        lv_obj_set_style_border_opa(cell, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(cell, lv_color_hex(0x0F1C2E), LV_STATE_PRESSED);
        lv_obj_set_style_border_color(cell, SolarColor(), LV_STATE_PRESSED);
        lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(cell, LV_OBJ_FLAG_SCROLL_CHAIN_VER);
        app_theme_borders_.push_back(cell);

        // Emblema compacto do ícone (46x46).
        lv_obj_t* icon = lv_obj_create(cell);
        lv_obj_remove_style_all(icon);
        lv_obj_set_size(icon, 46, 46);
        lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 14);
        lv_obj_set_style_radius(icon, 15, 0);
        lv_obj_set_style_bg_color(icon, lv_color_hex(0x0C1626), 0);
        lv_obj_set_style_bg_opa(icon, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(icon, 1, 0);
        lv_obj_set_style_border_color(icon, lv_color_hex(0x1E293B), 0);
        lv_obj_set_style_border_opa(icon, LV_OPA_COVER, 0);
        Passive(icon);

        if (app.icon == AppIcon::kTimer) {
            // Ícone customizado de Timer: botão superior + mostrador de contagem regressiva.
            lv_obj_t* crown = lv_obj_create(icon);
            lv_obj_remove_style_all(crown);
            lv_obj_set_size(crown, 10, 2);
            lv_obj_set_style_radius(crown, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(crown, SolarColor(), 0);
            lv_obj_set_style_bg_opa(crown, LV_OPA_COVER, 0);
            lv_obj_align(crown, LV_ALIGN_TOP_MID, 0, 6);
            Passive(crown);
            app_theme_bgs_.push_back(crown);

            lv_obj_t* dial = lv_arc_create(icon);
            lv_obj_set_size(dial, 26, 26);
            lv_obj_align(dial, LV_ALIGN_CENTER, 0, 3);
            lv_arc_set_bg_angles(dial, 0, 360);
            lv_arc_set_rotation(dial, 270);
            lv_arc_set_range(dial, 0, 100);
            lv_arc_set_value(dial, 72);
            lv_obj_remove_style(dial, nullptr, LV_PART_KNOB);
            lv_obj_set_style_arc_width(dial, 3, LV_PART_MAIN);
            lv_obj_set_style_arc_color(dial, lv_color_hex(0x1E293B), LV_PART_MAIN);
            lv_obj_set_style_arc_width(dial, 3, LV_PART_INDICATOR);
            lv_obj_set_style_arc_color(dial, SolarColor(), LV_PART_INDICATOR);
            lv_obj_set_style_arc_rounded(dial, true, LV_PART_INDICATOR);
            Passive(dial);
            app_theme_arcs_.push_back(dial);

            lv_obj_t* hand = lv_obj_create(icon);
            lv_obj_remove_style_all(hand);
            lv_obj_set_size(hand, 2, 7);
            lv_obj_set_style_radius(hand, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(hand, lv_color_hex(0xF8FAFC), 0);
            lv_obj_set_style_bg_opa(hand, LV_OPA_COVER, 0);
            lv_obj_align(hand, LV_ALIGN_CENTER, 0, 0);
            Passive(hand);

            lv_obj_t* pivot = lv_obj_create(icon);
            lv_obj_remove_style_all(pivot);
            lv_obj_set_size(pivot, 4, 4);
            lv_obj_set_style_radius(pivot, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(pivot, SolarColor(), 0);
            lv_obj_set_style_bg_opa(pivot, LV_OPA_COVER, 0);
            lv_obj_align(pivot, LV_ALIGN_CENTER, 0, 3);
            Passive(pivot);
            app_theme_bgs_.push_back(pivot);
        } else if (app.icon == AppIcon::kWeather) {
            // Ícone customizado de Clima: sol na cor do tema + nuvem minimalista.
            lv_obj_t* sun = lv_obj_create(icon);
            lv_obj_remove_style_all(sun);
            lv_obj_set_size(sun, 14, 14);
            lv_obj_set_style_radius(sun, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(sun, SolarColor(), 0);
            lv_obj_set_style_bg_opa(sun, LV_OPA_COVER, 0);
            lv_obj_align(sun, LV_ALIGN_CENTER, 7, -6);
            Passive(sun);
            app_theme_bgs_.push_back(sun);

            lv_obj_t* puff = lv_obj_create(icon);
            lv_obj_remove_style_all(puff);
            lv_obj_set_size(puff, 13, 13);
            lv_obj_set_style_radius(puff, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(puff, lv_color_hex(0xF8FAFC), 0);
            lv_obj_set_style_bg_opa(puff, LV_OPA_COVER, 0);
            lv_obj_align(puff, LV_ALIGN_CENTER, -3, -1);
            Passive(puff);

            lv_obj_t* cloud = lv_obj_create(icon);
            lv_obj_remove_style_all(cloud);
            lv_obj_set_size(cloud, 26, 11);
            lv_obj_set_style_radius(cloud, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(cloud, lv_color_hex(0xF8FAFC), 0);
            lv_obj_set_style_bg_opa(cloud, LV_OPA_COVER, 0);
            lv_obj_align(cloud, LV_ALIGN_CENTER, -2, 5);
            Passive(cloud);
        } else {
            lv_obj_t* sym = MakeLabel(icon, &lv_font_montserrat_28,
                                      kSolarOptions[solar_mode_].color, app.symbol);
            lv_obj_center(sym);
            Passive(sym);
            app_theme_labels_.push_back(sym);
        }

        // Nome sempre numa linha só: se não couber na célula (ex.: "Configurações"), aperta um
        // pouco o espaço entre as letras; se ainda assim não couber, corta com "...".
        lv_obj_t* name = MakeLabel(cell, FONT_SMALL, 0xE2E8F0, app.name);
        lv_point_t text_size;
        lv_text_get_size(&text_size, app.name, FONT_SMALL, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (text_size.x > cell_w - 16) {
            lv_obj_set_style_text_letter_space(name, -1, 0);
        }
        lv_obj_set_size(name, cell_w - 16, lv_font_get_line_height(FONT_SMALL));
        lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_align(name, LV_ALIGN_BOTTOM_MID, 0, -11);
        Passive(name);

        lv_obj_add_event_cb(
            cell,
            [](lv_event_t* e) {
                auto self = static_cast<WatchUi*>(lv_event_get_user_data(e));
                lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
                size_t index = (size_t)(uintptr_t)lv_obj_get_user_data(target);
                if (index < self->apps_.size() && self->apps_[index].open) {
                    self->apps_[index].open();
                }
            },
            LV_EVENT_CLICKED, this);
        lv_obj_set_user_data(cell, (void*)(uintptr_t)i);
    }
}

void WatchUi::BuildClock() {
    date_label_ = MakeLabel(tile_clock_, FONT_TEXT, kSolarOptions[solar_mode_].color, "");
    lv_obj_align(date_label_, LV_ALIGN_CENTER, 0, -118);

    clock_label_ = MakeLabel(tile_clock_, FONT_CLOCK, 0xFFFFFF, "--:--");
    lv_obj_align(clock_label_, LV_ALIGN_CENTER, 0, -32);

    clock_timer_label_ = MakeLabel(tile_clock_, FONT_SMALL, kColorMuted, "");
    lv_obj_align(clock_timer_label_, LV_ALIGN_CENTER, 0, 44);

    // Onda sonora Pulse Line: tocar nela acorda a Milla (e abre a página do rostinho).
    pulse_box_ = lv_obj_create(tile_clock_);
    lv_obj_remove_style_all(pulse_box_);
    lv_obj_set_size(pulse_box_, 280, 108);
    lv_obj_align(pulse_box_, LV_ALIGN_BOTTOM_MID, 0, -36);
    lv_obj_add_flag(pulse_box_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(pulse_box_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(pulse_box_, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_add_event_cb(
        pulse_box_,
        TapMilla,
        LV_EVENT_CLICKED, this);

    for (int i = 0; i < kPulseBarCount; i++) {
        lv_obj_t* bar = lv_obj_create(pulse_box_);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, 8, 8);
        lv_obj_set_style_radius(bar, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(bar, SolarColor(), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_align(bar, LV_ALIGN_LEFT_MID, 16 + i * 24, -14);
        Passive(bar);
        pulse_bars_[i] = bar;
    }

    pulse_hint_label_ = MakeLabel(pulse_box_, FONT_SMALL, 0x64748B, "Milla · toque para falar");
    lv_obj_align(pulse_hint_label_, LV_ALIGN_BOTTOM_MID, 0, -2);
    Passive(pulse_hint_label_);
}

void WatchUi::BuildMilla() {
    face_ = lv_obj_create(tile_milla_);
    lv_obj_remove_style_all(face_);
    lv_obj_set_size(face_, 340, 300);
    lv_obj_align(face_, LV_ALIGN_CENTER, 0, -50);
    lv_obj_add_flag(face_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(
        face_,
        TapMilla,
        LV_EVENT_CLICKED, this);

    auto make_eye = [this](int x) {
        lv_obj_t* eye = lv_obj_create(face_);
        lv_obj_remove_style_all(eye);
        lv_obj_set_style_bg_opa(eye, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(eye, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_size(eye, 70, 110);
        lv_obj_align(eye, LV_ALIGN_CENTER, x, -40);
        Passive(eye);
        return eye;
    };
    eye_l_ = make_eye(-80);
    eye_r_ = make_eye(80);

    mouth_arc_ = lv_arc_create(face_);
    lv_obj_set_size(mouth_arc_, 130, 130);
    lv_obj_align(mouth_arc_, LV_ALIGN_CENTER, 0, 30);
    lv_obj_remove_style(mouth_arc_, nullptr, LV_PART_KNOB);
    lv_obj_set_style_arc_opa(mouth_arc_, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_width(mouth_arc_, 12, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(mouth_arc_, true, LV_PART_INDICATOR);
    lv_arc_set_bg_angles(mouth_arc_, 0, 360);
    lv_arc_set_mode(mouth_arc_, LV_ARC_MODE_NORMAL);
    Passive(mouth_arc_);

    mouth_flat_ = lv_obj_create(face_);
    lv_obj_remove_style_all(mouth_flat_);
    lv_obj_set_style_bg_opa(mouth_flat_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(mouth_flat_, 6, 0);
    lv_obj_set_size(mouth_flat_, 90, 12);
    lv_obj_align(mouth_flat_, LV_ALIGN_CENTER, 0, 80);
    Passive(mouth_flat_);

    mouth_o_ = lv_obj_create(face_);
    lv_obj_remove_style_all(mouth_o_);
    lv_obj_set_style_border_width(mouth_o_, 10, 0);
    lv_obj_set_style_border_opa(mouth_o_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(mouth_o_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_size(mouth_o_, 54, 64);
    lv_obj_align(mouth_o_, LV_ALIGN_CENTER, 0, 82);
    Passive(mouth_o_);

    milla_status_ = MakeLabel(tile_milla_, FONT_TEXT, 0xFFFFFF, "Milla");
    lv_obj_align(milla_status_, LV_ALIGN_CENTER, 0, 118);

    milla_hint_ = MakeLabel(tile_milla_, FONT_SMALL, kColorMuted, "");
    lv_obj_align(milla_hint_, LV_ALIGN_CENTER, 0, 156);

    milla_text_ = MakeLabel(tile_milla_, FONT_SMALL, 0xD4D4D4, "");
    lv_obj_set_width(milla_text_, width_ - 60);
    lv_obj_set_style_text_align(milla_text_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(milla_text_, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_height(milla_text_, 84);
    lv_obj_align(milla_text_, LV_ALIGN_BOTTOM_MID, 0, -36);
}

void WatchUi::BuildTimer() {
    lv_obj_t* title = MakeLabel(tile_timer_, FONT_SMALL, kColorMuted, "Timer");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 48);

    timer_label_ = MakeLabel(tile_timer_, FONT_DIGITS, 0xFFFFFF, "05:00");
    lv_obj_align(timer_label_, LV_ALIGN_TOP_MID, 0, 100);

    timer_info_ = MakeLabel(tile_timer_, FONT_SMALL, kColorMuted, "");
    lv_obj_align(timer_info_, LV_ALIGN_TOP_MID, 0, 190);

    timer_adjust_row_ = lv_obj_create(tile_timer_);
    lv_obj_remove_style_all(timer_adjust_row_);
    lv_obj_set_size(timer_adjust_row_, width_ - 30, 70);
    lv_obj_align(timer_adjust_row_, LV_ALIGN_TOP_MID, 0, 240);
    lv_obj_set_flex_flow(timer_adjust_row_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(timer_adjust_row_, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    struct Adj {
        const char* text;
        int delta;
    };
    static const Adj kAdj[] = {{"-1 min", -60}, {"+1 min", 60}, {"+5 min", 300}};
    for (const auto& a : kAdj) {
        lv_obj_t* b = MakeButton(timer_adjust_row_, a.text, 112, 62, nullptr);
        lv_obj_set_user_data(b, (void*)(intptr_t)a.delta);
        lv_obj_add_event_cb(
            b,
            [](lv_event_t* e) {
                auto self = static_cast<WatchUi*>(lv_event_get_user_data(e));
                auto btn = static_cast<lv_obj_t*>(lv_event_get_target(e));
                self->TimerAdjust((int)(intptr_t)lv_obj_get_user_data(btn));
            },
            LV_EVENT_CLICKED, this);
    }

    lv_obj_t* main_btn = MakeButton(tile_timer_, "Iniciar", 200, 72, &timer_main_btn_label_,
                                    0x14532D);
    lv_obj_align(main_btn, LV_ALIGN_TOP_MID, 0, 330);
    lv_obj_add_event_cb(
        main_btn,
        [](lv_event_t* e) { static_cast<WatchUi*>(lv_event_get_user_data(e))->TimerMainButton(); },
        LV_EVENT_CLICKED, this);

    timer_stop_btn_ = MakeButton(tile_timer_, "Parar", 200, 62, nullptr, 0x7F1D1D);
    lv_obj_align(timer_stop_btn_, LV_ALIGN_TOP_MID, 0, 414);
    lv_obj_add_event_cb(
        timer_stop_btn_,
        [](lv_event_t* e) {
            auto self = static_cast<WatchUi*>(lv_event_get_user_data(e));
            self->TimerCancel();
        },
        LV_EVENT_CLICKED, this);
}

void WatchUi::BuildStopwatch() {
    lv_obj_t* title = MakeLabel(tile_stopwatch_, FONT_SMALL, kColorMuted, "Cronômetro");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 48);

    sw_label_ = MakeLabel(tile_stopwatch_, FONT_DIGITS, 0xFFFFFF, "00:00");
    lv_obj_align(sw_label_, LV_ALIGN_CENTER, 0, -70);

    sw_tenths_ = MakeLabel(tile_stopwatch_, FONT_TEXT, kColorMuted, ",0");
    lv_obj_align(sw_tenths_, LV_ALIGN_CENTER, 0, 0);

    lv_obj_t* main_btn = MakeButton(tile_stopwatch_, "Iniciar", 200, 72, &sw_main_btn_label_,
                                    0x14532D);
    lv_obj_align(main_btn, LV_ALIGN_CENTER, 0, 90);
    lv_obj_add_event_cb(
        main_btn,
        [](lv_event_t* e) {
            static_cast<WatchUi*>(lv_event_get_user_data(e))->StopwatchMainButton();
        },
        LV_EVENT_CLICKED, this);

    lv_obj_t* reset_btn = MakeButton(tile_stopwatch_, "Zerar", 200, 62, nullptr);
    lv_obj_align(reset_btn, LV_ALIGN_CENTER, 0, 176);
    lv_obj_add_event_cb(
        reset_btn,
        [](lv_event_t* e) { static_cast<WatchUi*>(lv_event_get_user_data(e))->StopwatchReset(); },
        LV_EVENT_CLICKED, this);
}

void WatchUi::BuildWeather() {
    lv_obj_t* title = MakeLabel(tile_weather_, FONT_SMALL, kColorMuted, "Clima");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 48);

    weather_city_label_ = MakeLabel(tile_weather_, FONT_SMALL, kSolarOptions[solar_mode_].color,
                                    weather_city_.empty() ? "Localizando..." : weather_city_.c_str());
    lv_obj_set_width(weather_city_label_, width_ - 48);
    lv_obj_set_style_text_align(weather_city_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(weather_city_label_, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(weather_city_label_, LV_ALIGN_TOP_MID, 0, 74);
    app_theme_labels_.push_back(weather_city_label_);

    // Card principal de temperatura e condição.
    lv_obj_t* hero = lv_obj_create(tile_weather_);
    lv_obj_remove_style_all(hero);
    lv_obj_set_size(hero, width_ - 44, 152);
    lv_obj_align(hero, LV_ALIGN_TOP_MID, 0, 108);
    lv_obj_set_style_radius(hero, 26, 0);
    lv_obj_set_style_bg_color(hero, lv_color_hex(0x070C14), 0);
    lv_obj_set_style_bg_opa(hero, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(hero, 1, 0);
    lv_obj_set_style_border_color(hero, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_opa(hero, LV_OPA_COVER, 0);
    lv_obj_remove_flag(hero, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* temp_row = lv_obj_create(hero);
    lv_obj_remove_style_all(temp_row);
    lv_obj_set_size(temp_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_align(temp_row, LV_ALIGN_TOP_MID, 0, 10);
    lv_obj_set_flex_flow(temp_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(temp_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(temp_row, 4, 0);

    weather_temp_label_ = MakeLabel(temp_row, FONT_DIGITS, 0xFFFFFF, "--");
    weather_unit_label_ = MakeLabel(temp_row, FONT_TEXT, kSolarOptions[solar_mode_].color, "°C");
    lv_obj_set_style_pad_top(weather_unit_label_, 8, 0);
    app_theme_labels_.push_back(weather_unit_label_);

    weather_cond_label_ = MakeLabel(hero, FONT_SMALL, 0xE2E8F0, "Toque em Atualizar");
    lv_obj_align(weather_cond_label_, LV_ALIGN_BOTTOM_MID, 0, -34);

    weather_range_label_ = MakeLabel(hero, FONT_SMALL, 0x64748B, "");
    lv_obj_align(weather_range_label_, LV_ALIGN_BOTTOM_MID, 0, -10);

    // Linha de 3 mini-cards: Sensação, Chuva e Umidade.
    lv_obj_t* metrics = lv_obj_create(tile_weather_);
    lv_obj_remove_style_all(metrics);
    lv_obj_set_size(metrics, width_ - 44, 88);
    lv_obj_align(metrics, LV_ALIGN_TOP_MID, 0, 272);
    lv_obj_set_flex_flow(metrics, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(metrics, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    auto make_card = [&](const char* caption, lv_obj_t** val_out) {
        lv_obj_t* c = lv_obj_create(metrics);
        lv_obj_remove_style_all(c);
        lv_obj_set_size(c, 114, 86);
        lv_obj_set_style_radius(c, 22, 0);
        lv_obj_set_style_bg_color(c, lv_color_hex(0x070C14), 0);
        lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(c, 1, 0);
        lv_obj_set_style_border_color(c, lv_color_hex(0x1E293B), 0);
        lv_obj_set_style_border_opa(c, LV_OPA_COVER, 0);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* cap = MakeLabel(c, FONT_SMALL, 0x64748B, caption);
        lv_obj_align(cap, LV_ALIGN_TOP_MID, 0, 12);
        lv_obj_t* val = MakeLabel(c, FONT_TEXT, 0xF8FAFC, "--");
        lv_obj_align(val, LV_ALIGN_BOTTOM_MID, 0, -12);
        *val_out = val;
    };
    make_card("Sensação", &weather_feels_label_);
    make_card("Chuva", &weather_rain_label_);
    make_card("Umidade", &weather_hum_label_);

    weather_meta_label_ = MakeLabel(tile_weather_, FONT_SMALL, 0x64748B, "");
    lv_obj_set_width(weather_meta_label_, width_ - 48);
    lv_obj_set_style_text_align(weather_meta_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(weather_meta_label_, LV_ALIGN_TOP_MID, 0, 370);

    lv_obj_t* btn = MakeButton(tile_weather_, "Atualizar", 190, 54, &weather_btn_label_, 0x0C1626);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_opa(btn, LV_OPA_COVER, 0);
    lv_obj_align(btn, LV_ALIGN_TOP_MID, 0, 404);
    lv_obj_add_event_cb(
        btn,
        [](lv_event_t* e) {
            static_cast<WatchUi*>(lv_event_get_user_data(e))->RequestWeather(true);
        },
        LV_EVENT_CLICKED, this);
}

void WatchUi::BuildSystem() {
    lv_obj_t* title = MakeLabel(tile_system_, FONT_SMALL, kColorMuted, "Sistema");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 48);

    sys_label_ = MakeLabel(tile_system_, FONT_SMALL, 0xE5E5E5, "");
    lv_obj_set_width(sys_label_, width_ - 60);
    lv_obj_set_style_text_line_space(sys_label_, 10, 0);
    lv_obj_align(sys_label_, LV_ALIGN_TOP_LEFT, 30, 92);
}

void WatchUi::BuildSettings() {
    lv_obj_set_flex_flow(tile_settings_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(tile_settings_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(tile_settings_, 48, 0);
    lv_obj_set_style_pad_bottom(tile_settings_, 90, 0);
    lv_obj_set_style_pad_row(tile_settings_, 14, 0);
    lv_obj_add_flag(tile_settings_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(tile_settings_, LV_DIR_VER);

    MakeLabel(tile_settings_, FONT_TEXT, 0xFFFFFF, "Configurações");

    auto row = [this](const char* name) {
        lv_obj_t* r = lv_obj_create(tile_settings_);
        lv_obj_remove_style_all(r);
        lv_obj_set_size(r, width_ - 40, 76);
        lv_obj_set_style_bg_color(r, lv_color_hex(kColorCard), 0);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(r, 22, 0);
        lv_obj_set_style_pad_hor(r, 20, 0);
        lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t* l = MakeLabel(r, FONT_SMALL, 0xFFFFFF, name);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
        return r;
    };
    auto slider = [](lv_obj_t* parent, int min, int max, int value) {
        lv_obj_t* s = lv_slider_create(parent);
        lv_obj_set_size(s, 170, 14);
        lv_slider_set_range(s, min, max);
        lv_slider_set_value(s, value, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(s, lv_color_hex(kColorTrack), LV_PART_MAIN);
        lv_obj_set_style_bg_color(s, lv_color_hex(0xFFFFFF), LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(s, lv_color_hex(0xFFFFFF), LV_PART_KNOB);
        lv_obj_set_style_pad_all(s, 6, LV_PART_KNOB);
        lv_obj_set_ext_click_area(s, 20);
        lv_obj_align(s, LV_ALIGN_RIGHT_MID, -8, 0);
        return s;
    };

    // ---- Tela ----
    SettingsSection("Tela");
    lv_obj_t* r = row("Brilho");
    lv_obj_t* s = slider(r, 5, 100, host_->WatchGetBrightness());
    brightness_slider_ = s;
    // Arrastando: só muda o painel. Ao soltar: grava (uma escrita na flash por ajuste, não uma a
    // cada passo do arrasto).
    lv_event_cb_t brightness_cb = [](lv_event_t* e) {
        auto self = static_cast<WatchUi*>(lv_event_get_user_data(e));
        auto sl = static_cast<lv_obj_t*>(lv_event_get_target(e));
        bool released = lv_event_get_code(e) == LV_EVENT_RELEASED;
        self->host_->WatchSetBrightness(lv_slider_get_value(sl), released);
    };
    lv_obj_add_event_cb(s, brightness_cb, LV_EVENT_VALUE_CHANGED, this);
    lv_obj_add_event_cb(s, brightness_cb, LV_EVENT_RELEASED, this);

    r = row("Apagar tela");
    lv_obj_t* b = MakeButton(r, "", 150, 54, &screen_off_btn_label_, 0x2A2A2A);
    lv_obj_align(b, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(
        b,
        [](lv_event_t* e) {
            auto self = static_cast<WatchUi*>(lv_event_get_user_data(e));
            int idx = 0;
            for (int i = 0; i < kScreenOffCount; i++) {
                if (kScreenOffOptions[i] == self->screen_off_s_) {
                    idx = i;
                }
            }
            self->screen_off_s_ = kScreenOffOptions[(idx + 1) % kScreenOffCount];
            self->SaveSettings();
            self->UpdateSettingsLabels();
            self->host_->WatchSettingsChanged();
        },
        LV_EVENT_CLICKED, this);

    auto make_switch = [](lv_obj_t* parent, bool on) {
        lv_obj_t* sw = lv_switch_create(parent);
        lv_obj_set_size(sw, 80, 42);
        lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_bg_color(sw, lv_color_hex(kColorListen),
                                  (lv_style_selector_t)LV_PART_INDICATOR | (lv_style_selector_t)LV_STATE_CHECKED);
        if (on) {
            lv_obj_add_state(sw, LV_STATE_CHECKED);
        }
        return sw;
    };

    r = row("Acesa no USB");
    lv_obj_t* sw = make_switch(r, usb_awake_);
    lv_obj_add_event_cb(
        sw,
        [](lv_event_t* e) {
            auto self = static_cast<WatchUi*>(lv_event_get_user_data(e));
            auto obj = static_cast<lv_obj_t*>(lv_event_get_target(e));
            self->usb_awake_ = lv_obj_has_state(obj, LV_STATE_CHECKED);
            self->SaveSettings();
            self->host_->WatchSettingsChanged();
        },
        LV_EVENT_VALUE_CHANGED, this);

    r = row("Cor do tema");
    b = MakeButton(r, "", 150, 54, &solar_btn_label_, 0x2A2A2A);
    lv_obj_align(b, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(
        b,
        [](lv_event_t* e) {
            auto self = static_cast<WatchUi*>(lv_event_get_user_data(e));
            self->solar_mode_ = (self->solar_mode_ + 1) % kSolarCount;
            self->SaveSettings();
            self->ApplyThemeColor();
        },
        LV_EVENT_CLICKED, this);

    // ---- Som ----
    SettingsSection("Som");
    r = row("Volume");
    s = slider(r, 0, 100, host_->WatchGetVolume());
    volume_slider_ = s;
    lv_obj_add_event_cb(
        s,
        [](lv_event_t* e) {
            auto self = static_cast<WatchUi*>(lv_event_get_user_data(e));
            auto sl = static_cast<lv_obj_t*>(lv_event_get_target(e));
            // O volume do xiaozhi grava na flash e fala com o codec a cada mudança: aplica só ao
            // soltar o dedo.
            self->host_->WatchSetVolume(lv_slider_get_value(sl));
        },
        LV_EVENT_RELEASED, this);

#if CONFIG_USE_DEVICE_AEC
    r = row("Eco (AEC)");
    sw = make_switch(r, Application::GetInstance().GetAecMode() != kAecOff);
    aec_switch_ = sw;
    lv_obj_add_event_cb(
        sw,
        [](lv_event_t* e) {
            auto obj = static_cast<lv_obj_t*>(lv_event_get_target(e));
            bool on = lv_obj_has_state(obj, LV_STATE_CHECKED);
            auto& app = Application::GetInstance();
            app.Schedule([on]() {
                Application::GetInstance().SetAecMode(on ? kAecOnDeviceSide : kAecOff);
            });
        },
        LV_EVENT_VALUE_CHANGED, this);
#endif

    // ---- Wi-Fi ----
    SettingsSection("Wi-Fi  (a 1ª rede é tentada primeiro)");
    r = row("Desligar Wi-Fi");
    b = MakeButton(r, "", 150, 54, &wifi_sleep_btn_label_, 0x2A2A2A);
    lv_obj_align(b, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(
        b,
        [](lv_event_t* e) {
            auto self = static_cast<WatchUi*>(lv_event_get_user_data(e));
            int idx = 0;
            for (int i = 0; i < kWifiSleepCount; i++) {
                if (kWifiSleepOptions[i] == self->wifi_sleep_min_) {
                    idx = i;
                }
            }
            self->wifi_sleep_min_ = kWifiSleepOptions[(idx + 1) % kWifiSleepCount];
            self->SaveSettings();
            self->UpdateSettingsLabels();
            self->host_->WatchSettingsChanged();
        },
        LV_EVENT_CLICKED, this);

    wifi_list_ = lv_obj_create(tile_settings_);
    lv_obj_remove_style_all(wifi_list_);
    lv_obj_set_size(wifi_list_, width_ - 40, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(wifi_list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(wifi_list_, 10, 0);
    lv_obj_remove_flag(wifi_list_, LV_OBJ_FLAG_SCROLLABLE);
    RebuildWifiList();

    AddConfirmButton(tile_settings_, "Adicionar rede Wi-Fi", "Toque de novo p/ confirmar",
                     "Abrindo Wi-Fi...", kColorCard,
                     [this]() { host_->WatchEnterWifiConfig(); });

    // ---- Sistema ----
    SettingsSection("Sistema");
    b = MakeButton(tile_settings_, "Atualizar pelo Wi-Fi", width_ - 40, 72, nullptr);
    lv_obj_add_event_cb(
        b, [](lv_event_t* e) { static_cast<WatchUi*>(lv_event_get_user_data(e))->OpenOta(); },
        LV_EVENT_CLICKED, this);

    b = MakeButton(tile_settings_, "Sobre o relógio", width_ - 40, 72, nullptr);
    lv_obj_add_event_cb(
        b,
        [](lv_event_t* e) {
            auto self = static_cast<WatchUi*>(lv_event_get_user_data(e));
            self->OpenApp(self->app_system_);
        },
        LV_EVENT_CLICKED, this);

    AddConfirmButton(tile_settings_, "Reiniciar", "Toque de novo p/ reiniciar", "Reiniciando...",
                     kColorCard, []() { esp_restart(); });

    AddConfirmButton(tile_settings_, "Desligar relógio", "Toque de novo p/ desligar",
                     "Desligando...", 0x3B0D0D, [this]() { host_->WatchPowerOff(); });

    UpdateSettingsLabels();
}

lv_obj_t* WatchUi::SettingsSection(const char* title) {
    lv_obj_t* l = MakeLabel(tile_settings_, FONT_SMALL, kColorMuted, title);
    lv_obj_set_width(l, width_ - 60);
    lv_obj_set_style_pad_top(l, 10, 0);
    return l;
}

lv_obj_t* WatchUi::AddConfirmButton(lv_obj_t* parent, const char* text, const char* confirm_text,
                                    const char* busy_text, uint32_t bg,
                                    std::function<void()> action) {
    auto cb = std::make_unique<ConfirmButton>();
    cb->label = nullptr;
    cb->text = text;
    cb->confirm_text = confirm_text;
    cb->busy_text = busy_text;
    cb->action = std::move(action);
    ConfirmButton* raw = cb.get();
    lv_obj_t* btn = MakeButton(parent, text, width_ - 40, 72, &raw->label, bg);
    confirm_buttons_.push_back(std::move(cb));
    lv_obj_add_event_cb(
        btn,
        [](lv_event_t* e) {
            auto cb = static_cast<ConfirmButton*>(lv_event_get_user_data(e));
            int64_t now = esp_timer_get_time();
            if (now < cb->until_us) {
                cb->until_us = 0;
                SetText(cb->label, cb->busy_text);
                lv_refr_now(nullptr);
                cb->action();
            } else {
                cb->until_us = now + kConfirmUs;
                SetText(cb->label, cb->confirm_text);
            }
        },
        LV_EVENT_CLICKED, raw);
    return btn;
}

// Redes salvas: tocar numa rede a coloca em 1º lugar; "Esquecer" (com confirmação) apaga.
void WatchUi::RebuildWifiList() {
    wifi_forget_label_ = nullptr;
    wifi_forget_until_us_ = 0;
    lv_obj_clean(wifi_list_);
    auto& ssids = SsidManager::GetInstance();
    const auto& list = ssids.GetSsidList();
    if (list.empty()) {
        MakeLabel(wifi_list_, FONT_SMALL, kColorMuted, "Nenhuma rede salva");
        return;
    }
    for (size_t i = 0; i < list.size(); i++) {
        lv_obj_t* r = lv_obj_create(wifi_list_);
        lv_obj_remove_style_all(r);
        lv_obj_set_size(r, width_ - 40, 72);
        lv_obj_set_style_bg_color(r, lv_color_hex(kColorCard), 0);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(r, 22, 0);
        lv_obj_set_style_pad_hor(r, 20, 0);
        lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(r, (void*)(uintptr_t)i);

        lv_obj_t* name = MakeLabel(r, FONT_SMALL, i == 0 ? kColorListen : 0xFFFFFF,
                                   list[i].ssid.c_str());
        lv_obj_set_width(name, width_ - 40 - 40 - 130);
        lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 0, 0);
        Passive(name);

        if (i > 0) {
            lv_obj_add_event_cb(
                r,
                [](lv_event_t* e) {
                    auto self = static_cast<WatchUi*>(lv_event_get_user_data(e));
                    auto obj = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
                    int index = (int)(uintptr_t)lv_obj_get_user_data(obj);
                    SsidManager::GetInstance().SetDefaultSsid(index);
                    self->ShowToast("Rede movida para o 1º lugar", 2000);
                    // Recria a lista depois deste evento (não apagar o objeto dentro do clique).
                    lv_async_call([](void* p) { static_cast<WatchUi*>(p)->RebuildWifiList(); },
                                  self);
                },
                LV_EVENT_CLICKED, this);
        }

        lv_obj_t* forget_label = nullptr;
        lv_obj_t* forget = MakeButton(r, "Esquecer", 120, 52, &forget_label, 0x3B0D0D);
        lv_obj_align(forget, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_user_data(forget, (void*)(uintptr_t)i);
        lv_obj_add_event_cb(
            forget,
            [](lv_event_t* e) {
                auto self = static_cast<WatchUi*>(lv_event_get_user_data(e));
                auto btn = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
                lv_obj_t* label = lv_obj_get_child(btn, 0);
                int64_t now = esp_timer_get_time();
                if (self->wifi_forget_label_ != label || now >= self->wifi_forget_until_us_) {
                    if (self->wifi_forget_label_ != nullptr && self->wifi_forget_label_ != label) {
                        SetText(self->wifi_forget_label_, "Esquecer");
                    }
                    self->wifi_forget_label_ = label;
                    self->wifi_forget_until_us_ = now + kConfirmUs;
                    SetText(label, "Certeza?");
                    return;
                }
                self->wifi_forget_label_ = nullptr;
                self->wifi_forget_until_us_ = 0;
                int index = (int)(uintptr_t)lv_obj_get_user_data(btn);
                SsidManager::GetInstance().RemoveSsid(index);
                self->ShowToast("Rede esquecida", 2000);
                lv_async_call([](void* p) { static_cast<WatchUi*>(p)->RebuildWifiList(); }, self);
            },
            LV_EVENT_CLICKED, this);
    }
}

void WatchUi::BuildDots() {
    dots_ = lv_obj_create(screen_);
    lv_obj_remove_style_all(dots_);
    lv_obj_set_size(dots_, kPageCount * 20, 12);
    lv_obj_align(dots_, LV_ALIGN_BOTTOM_MID, 0, -12);
    lv_obj_set_flex_flow(dots_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(dots_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(dots_, 10, 0);
    Passive(dots_);
    for (int i = 0; i < kPageCount; i++) {
        dot_[i] = lv_obj_create(dots_);
        lv_obj_remove_style_all(dot_[i]);
        lv_obj_set_size(dot_[i], 8, 8);
        lv_obj_set_style_radius(dot_[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(dot_[i], LV_OPA_COVER, 0);
        Passive(dot_[i]);
    }
}

void WatchUi::BuildBatteryBar() {
    // Pílula fixa no topo (lv_layer_top): visível no relógio, grade, Milla, apps e OTA.
    battery_pill_ = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(battery_pill_);
    lv_obj_set_size(battery_pill_, LV_SIZE_CONTENT, 28);
    lv_obj_align(battery_pill_, LV_ALIGN_TOP_MID, 0, 10);
    lv_obj_set_style_bg_color(battery_pill_, lv_color_hex(0x070C14), 0);
    lv_obj_set_style_bg_opa(battery_pill_, 220, 0);
    lv_obj_set_style_radius(battery_pill_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(battery_pill_, 1, 0);
    lv_obj_set_style_border_color(battery_pill_, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_opa(battery_pill_, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(battery_pill_, 12, 0);
    lv_obj_set_style_pad_ver(battery_pill_, 3, 0);
    lv_obj_set_flex_flow(battery_pill_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(battery_pill_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(battery_pill_, 8, 0);
    Passive(battery_pill_);

    // Mini ícone de bateria (corpo 22x14 + preenchimento + polo positivo).
    lv_obj_t* icon = lv_obj_create(battery_pill_);
    lv_obj_remove_style_all(icon);
    lv_obj_set_size(icon, 26, 14);
    Passive(icon);

    lv_obj_t* body = lv_obj_create(icon);
    lv_obj_remove_style_all(body);
    lv_obj_set_size(body, 22, 14);
    lv_obj_align(body, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_radius(body, 3, 0);
    lv_obj_set_style_border_width(body, 2, 0);
    lv_obj_set_style_border_color(body, lv_color_hex(0x64748B), 0);
    lv_obj_set_style_border_opa(body, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(body, 2, 0);
    Passive(body);

    battery_fill_ = lv_obj_create(body);
    lv_obj_remove_style_all(battery_fill_);
    lv_obj_set_size(battery_fill_, 14, 6);
    lv_obj_align(battery_fill_, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_radius(battery_fill_, 1, 0);
    lv_obj_set_style_bg_color(battery_fill_, SolarColor(), 0);
    lv_obj_set_style_bg_opa(battery_fill_, LV_OPA_COVER, 0);
    Passive(battery_fill_);

    lv_obj_t* nub = lv_obj_create(icon);
    lv_obj_remove_style_all(nub);
    lv_obj_set_size(nub, 3, 6);
    lv_obj_align(nub, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_radius(nub, 1, 0);
    lv_obj_set_style_bg_color(nub, lv_color_hex(0x64748B), 0);
    lv_obj_set_style_bg_opa(nub, LV_OPA_COVER, 0);
    Passive(nub);

    clock_battery_label_ = MakeLabel(battery_pill_, FONT_SMALL, 0xCBD5E1, "--%");
    Passive(clock_battery_label_);
}

void WatchUi::ApplyThemeColor() {
    lv_color_t c = SolarColor();
    lv_obj_set_style_text_color(date_label_, c, 0);
    for (lv_obj_t* obj : app_theme_labels_) {
        lv_obj_set_style_text_color(obj, c, 0);
    }
    for (lv_obj_t* obj : app_theme_bgs_) {
        lv_obj_set_style_bg_color(obj, c, 0);
    }
    for (lv_obj_t* obj : app_theme_arcs_) {
        lv_obj_set_style_arc_color(obj, c, LV_PART_INDICATOR);
    }
    for (lv_obj_t* obj : app_theme_borders_) {
        lv_obj_set_style_border_color(obj, c, LV_STATE_PRESSED);
    }
    UpdateBattery(true);
    UpdatePulseWave(true);
    UpdateSettingsLabels();
    UpdateFace();
}

// ---------------------------------------------------------------------------------------------
// Atualização periódica (task do LVGL, trava já pega)

void WatchUi::Tick() {
    if (battery_ticks_-- <= 0) {
        battery_ticks_ = 20;  // 5 s
        UpdateBattery(false);
    }
    UpdateClock(false);
    UpdatePulseWave(false);
    UpdateMilla();

    if (open_app_ == app_timer_ || timer_state_ != TimerState::kIdle) {
        UpdateTimerPage();
    }
    if (open_app_ == app_stopwatch_) {
        UpdateStopwatchPage();
    }
    if (open_app_ == app_system_) {
        if (sys_ticks_-- <= 0) {
            sys_ticks_ = 8;  // 2 s
            UpdateSystemPage();
        }
    }
    ApplyWeather();
    if (jump_to_timer_.exchange(false) && !ota_open_) {
        OpenApp(app_timer_);
    }

    int64_t now = esp_timer_get_time();
    for (const auto& cb : confirm_buttons_) {
        if (cb->until_us != 0 && now > cb->until_us) {
            cb->until_us = 0;
            SetText(cb->label, cb->text);
        }
    }
    if (wifi_forget_label_ != nullptr && now > wifi_forget_until_us_) {
        SetText(wifi_forget_label_, "Esquecer");
        wifi_forget_label_ = nullptr;
        wifi_forget_until_us_ = 0;
    }

    if (ota_open_ && ota_label_) {
        int p = ota_percent_.exchange(-1);
        if (p >= 0) {
            SetTextFmt(ota_label_, "%s\n\nRecebendo... %d%%", ota_header_.c_str(), p);
            lv_bar_set_value(ota_progress_, p, LV_ANIM_OFF);
        }
    }
}

void WatchUi::UpdateBattery(bool force) {
    int level = 0;
    bool charging = false;
    if (!host_->WatchBattery(level, charging)) {
        return;
    }
    if (level < 0) {
        level = 0;
    } else if (level > 100) {
        level = 100;
    }
    if (!force && level == last_bat_level_ && charging == last_bat_charging_) {
        return;
    }
    last_bat_level_ = level;
    last_bat_charging_ = charging;

    SetTextFmt(clock_battery_label_, "%d%%%s", level, charging ? "+" : "");
    lv_color_t text_c = lv_color_hex(charging      ? kColorListen
                                     : level <= 15 ? kColorDanger
                                                   : 0xCBD5E1);
    lv_color_t fill_c = charging      ? lv_color_hex(kColorListen)
                        : level <= 15 ? lv_color_hex(kColorDanger)
                                      : SolarColor();
    lv_obj_set_style_text_color(clock_battery_label_, text_c, 0);
    if (battery_fill_) {
        int fill_w = (level == 0) ? 0 : (level * 14 + 50) / 100;
        if (level > 0 && fill_w < 2) {
            fill_w = 2;
        }
        lv_obj_set_width(battery_fill_, fill_w);
        lv_obj_set_style_bg_color(battery_fill_, fill_c, 0);
    }
    if (!charging && level <= 10 && !low_battery_warned_) {
        low_battery_warned_ = true;
        ShowToast("Bateria fraca, coloque para carregar", 6000);
    } else if (charging || level > 15) {
        low_battery_warned_ = false;
    }
}

void WatchUi::UpdateClock(bool force) {
    struct tm now;
    bool valid = TimeValid(now);
    int minute_key = valid ? now.tm_yday * 1440 + now.tm_hour * 60 + now.tm_min : -1;

    // Timer em andamento aparece abaixo da hora; quando ocioso, mostra a saudação.
    TimerState ts = timer_state_;
    if (ts == TimerState::kRunning || ts == TimerState::kPaused) {
        char buf[16];
        FormatMmSs(buf, sizeof(buf), TimerLeftLocked());
        lv_obj_set_style_text_color(clock_timer_label_, SolarColor(), 0);
        SetTextFmt(clock_timer_label_, "Timer  %s%s", buf,
                   ts == TimerState::kPaused ? " (pausado)" : "");
    } else if (ts == TimerState::kRinging) {
        lv_obj_set_style_text_color(clock_timer_label_, lv_color_hex(kColorDanger), 0);
        SetText(clock_timer_label_, "Tempo esgotado!");
    } else if (!valid) {
        lv_obj_set_style_text_color(clock_timer_label_, lv_color_hex(0x64748B), 0);
        SetText(clock_timer_label_, "sincronizando...");
    } else {
        const char* greeting = now.tm_hour >= 5 && now.tm_hour < 12    ? "Bom dia"
                               : now.tm_hour >= 12 && now.tm_hour < 18 ? "Boa tarde"
                                                                       : "Boa noite";
        lv_obj_set_style_text_color(clock_timer_label_, lv_color_hex(0x64748B), 0);
        SetText(clock_timer_label_, greeting);
    }

    if (!force && minute_key == last_clock_min_) {
        return;
    }
    last_clock_min_ = minute_key;

    if (!valid) {
        SetText(clock_label_, "--:--");
        SetText(date_label_, "");
        return;
    }
    SetTextFmt(clock_label_, "%02d:%02d", now.tm_hour, now.tm_min);
    SetTextFmt(date_label_, "%s · %02d/%02d", kWeekdays[now.tm_wday], now.tm_mday,
               now.tm_mon + 1);
}

void WatchUi::UpdatePulseWave(bool force) {
    DeviceState state = Application::GetInstance().GetDeviceState();
    bool active = state == kDeviceStateListening || state == kDeviceStateSpeaking ||
                  state == kDeviceStateConnecting;
    if (!force && (int)state == last_pulse_state_ && !active) {
        return;
    }
    if (!force && active &&
        (open_app_ != nullptr || lv_tileview_get_tile_active(tileview_) != tile_clock_)) {
        return;
    }
    last_pulse_state_ = (int)state;

    static constexpr int kIdleHeights[kPulseBarCount] = {6, 10, 14, 20, 26, 32, 26, 20, 14, 10, 6};
    static constexpr int kActiveHeights[4][kPulseBarCount] = {
        {14, 26, 44, 30, 56, 66, 48, 32, 46, 24, 14},
        {20, 38, 28, 52, 40, 58, 62, 44, 28, 36, 18},
        {12, 22, 48, 36, 64, 46, 54, 38, 50, 22, 12},
        {18, 34, 34, 48, 44, 68, 42, 50, 32, 30, 16},
    };
    static constexpr lv_opa_t kBarOpa[kPulseBarCount] = {
        110, 135, 165, 195, 225, 255, 225, 195, 165, 135, 110,
    };

    lv_color_t c = state == kDeviceStateListening   ? lv_color_hex(kColorListen)
                   : state == kDeviceStateConnecting ? lv_color_hex(kColorBusy)
                                                     : SolarColor();
    const int* heights = active ? kActiveHeights[pulse_phase_++ & 3] : kIdleHeights;
    for (int i = 0; i < kPulseBarCount; i++) {
        lv_obj_set_height(pulse_bars_[i], heights[i]);
        lv_obj_set_style_bg_color(pulse_bars_[i], c, 0);
        lv_obj_set_style_bg_opa(pulse_bars_[i], kBarOpa[i], 0);
    }

    if (state == kDeviceStateListening) {
        lv_obj_set_style_text_color(pulse_hint_label_, lv_color_hex(kColorListen), 0);
        SetText(pulse_hint_label_, "Milla · ouvindo...");
    } else if (state == kDeviceStateSpeaking) {
        lv_obj_set_style_text_color(pulse_hint_label_, SolarColor(), 0);
        SetText(pulse_hint_label_, "Milla · falando");
    } else if (state == kDeviceStateConnecting) {
        lv_obj_set_style_text_color(pulse_hint_label_, lv_color_hex(kColorBusy), 0);
        SetText(pulse_hint_label_, "Milla · conectando...");
    } else {
        lv_obj_set_style_text_color(pulse_hint_label_, lv_color_hex(0x64748B), 0);
        SetText(pulse_hint_label_, "Milla · toque para falar");
    }
}

void WatchUi::UpdateMilla() {
    auto& app = Application::GetInstance();
    DeviceState state = app.GetDeviceState();
    if ((int)state == last_state_) {
        if (++blink_ticks_ >= 20) {  // pisca a cada 5 s
            blink_ticks_ = 0;
            blinking_ = true;
            UpdateFace();
        } else if (blinking_) {
            blinking_ = false;
            UpdateFace();
        }
        return;
    }
    DeviceState old = (DeviceState)last_state_;
    last_state_ = (int)state;

    const char* status = "";
    const char* hint = "";
    switch (state) {
        case kDeviceStateStarting:
            status = "Iniciando...";
            break;
        case kDeviceStateIdle:
            status = "Pronta";
            hint = "Toque no rosto para falar";
            break;
        case kDeviceStateWifiConfiguring:
            if (host_->WatchWifiConfigCancelled()) {
                status = "Sem Wi-Fi";
                hint = "Procurando as redes salvas";
            } else {
                status = "Configurar Wi-Fi";
                hint = SsidManager::GetInstance().GetSsidList().empty()
                           ? ""
                           : "Toque 2x no rosto para cancelar";
            }
            break;
        case kDeviceStateConnecting:
            status = "Conectando...";
            break;
        case kDeviceStateListening:
            status = "Ouvindo...";
            break;
        case kDeviceStateSpeaking:
            status = "Milla";
            break;
        case kDeviceStateActivating:
            status = "Ativando...";
            break;
        case kDeviceStateUpgrading:
            status = "Atualizando...";
            break;
        default:
            status = external_status_.empty() ? "Aviso" : external_status_.c_str();
            break;
    }
    SetText(milla_status_, status);
    SetText(milla_hint_, hint);
    if (state == kDeviceStateIdle && old != kDeviceStateUnknown) {
        emotion_ = "neutral";
    }
    UpdateFace();

    // Só vai para a página da Milla quando ela é chamada para conversar (ou falta configurar o
    // Wi-Fi). Ativação e verificação de versão ao ligar não tiram da tela principal.
    bool talking = state == kDeviceStateConnecting || state == kDeviceStateListening ||
                   state == kDeviceStateSpeaking || state == kDeviceStateWifiConfiguring;
    if (talking && !ota_open_ && timer_state_ != TimerState::kRinging &&
        (open_app_ != nullptr || lv_tileview_get_tile_active(tileview_) != tile_milla_)) {
        CloseApp(false);
        GoToTile(tile_milla_);
    }
}

void WatchUi::UpdateFace() {
    DeviceState state = Application::GetInstance().GetDeviceState();
    uint32_t color = 0xF5F5F5;
    if (state == kDeviceStateListening) {
        color = kColorListen;
    } else if (state == kDeviceStateSpeaking) {
        color = kSolarOptions[solar_mode_].color;
    } else if (state == kDeviceStateConnecting || state == kDeviceStateStarting ||
               state == kDeviceStateActivating) {
        color = kColorBusy;
    }

    enum Mouth { kFlat, kSmile, kBigSmile, kSad, kO };
    int eye_lw = 70, eye_lh = 110, eye_rw = 70, eye_rh = 110;
    Mouth mouth = kSmile;
    const std::string& e = emotion_;
    if (e == "happy" || e == "funny" || e == "delicious" || e == "kissy" || e == "silly") {
        eye_lh = eye_rh = 80;
        mouth = kBigSmile;
    } else if (e == "laughing") {
        eye_lh = eye_rh = 26;
        mouth = kBigSmile;
    } else if (e == "loving") {
        eye_lw = eye_rw = 84;
        eye_lh = eye_rh = 84;
        mouth = kBigSmile;
        color = 0xF472B6;
    } else if (e == "winking") {
        eye_rh = 18;
        mouth = kBigSmile;
    } else if (e == "sad" || e == "crying" || e == "embarrassed") {
        eye_lh = eye_rh = 80;
        mouth = kSad;
        if (e == "crying") {
            color = 0x93C5FD;
        }
    } else if (e == "angry") {
        eye_lw = eye_rw = 84;
        eye_lh = eye_rh = 50;
        mouth = kFlat;
        color = kColorDanger;
    } else if (e == "surprised" || e == "shocked") {
        eye_lw = eye_rw = 84;
        eye_lh = eye_rh = 124;
        mouth = kO;
    } else if (e == "thinking" || e == "confused") {
        eye_lh = 96;
        eye_rh = 60;
        mouth = kFlat;
    } else if (e == "sleepy") {
        eye_lh = eye_rh = 14;
        mouth = kFlat;
    }
    if (blinking_ && eye_lh > 30) {
        eye_lh = eye_rh = 12;
    }

    lv_color_t c = lv_color_hex(color);
    lv_obj_set_size(eye_l_, eye_lw, eye_lh);
    lv_obj_set_size(eye_r_, eye_rw, eye_rh);
    lv_obj_set_style_bg_color(eye_l_, c, 0);
    lv_obj_set_style_bg_color(eye_r_, c, 0);
    lv_obj_set_style_arc_color(mouth_arc_, c, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(mouth_flat_, c, 0);
    lv_obj_set_style_border_color(mouth_o_, c, 0);

    lv_obj_add_flag(mouth_arc_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(mouth_flat_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(mouth_o_, LV_OBJ_FLAG_HIDDEN);
    switch (mouth) {
        case kFlat:
            lv_obj_remove_flag(mouth_flat_, LV_OBJ_FLAG_HIDDEN);
            break;
        case kO:
            lv_obj_remove_flag(mouth_o_, LV_OBJ_FLAG_HIDDEN);
            break;
        case kSmile:
            lv_obj_align(mouth_arc_, LV_ALIGN_CENTER, 0, 20);
            lv_arc_set_angles(mouth_arc_, 40, 140);
            lv_obj_remove_flag(mouth_arc_, LV_OBJ_FLAG_HIDDEN);
            break;
        case kBigSmile:
            lv_obj_align(mouth_arc_, LV_ALIGN_CENTER, 0, 20);
            lv_arc_set_angles(mouth_arc_, 15, 165);
            lv_obj_remove_flag(mouth_arc_, LV_OBJ_FLAG_HIDDEN);
            break;
        case kSad:
            lv_obj_align(mouth_arc_, LV_ALIGN_CENTER, 0, 130);
            lv_arc_set_angles(mouth_arc_, 220, 320);
            lv_obj_remove_flag(mouth_arc_, LV_OBJ_FLAG_HIDDEN);
            break;
    }
}

void WatchUi::UpdateTimerPage() {
    TimerState ts = timer_state_;
    char buf[16];
    FormatMmSs(buf, sizeof(buf), TimerLeftLocked());
    SetText(timer_label_, buf);

    if ((int)ts == shown_timer_state_ && ts != TimerState::kRunning) {
        return;
    }
    bool state_changed = (int)ts != shown_timer_state_;
    shown_timer_state_ = (int)ts;
    if (!state_changed) {
        return;  // rodando: o "Termina às" não muda
    }

    switch (ts) {
        case TimerState::kIdle:
            SetText(timer_info_, "Ajuste e toque em Iniciar");
            SetText(timer_main_btn_label_, "Iniciar");
            lv_obj_remove_flag(timer_adjust_row_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(timer_stop_btn_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_text_color(timer_label_, lv_color_white(), 0);
            break;
        case TimerState::kRunning: {
            struct tm end;
            localtime_r(&timer_end_wall_, &end);
            if (end.tm_year >= 2024 - 1900) {
                SetTextFmt(timer_info_, "Termina às %02d:%02d", end.tm_hour,
                                      end.tm_min);
            } else {
                SetText(timer_info_, "");
            }
            SetText(timer_main_btn_label_, "Pausar");
            lv_obj_add_flag(timer_adjust_row_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(timer_stop_btn_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_text_color(timer_label_, lv_color_white(), 0);
            break;
        }
        case TimerState::kPaused:
            SetText(timer_info_, "Pausado");
            SetText(timer_main_btn_label_, "Continuar");
            lv_obj_add_flag(timer_adjust_row_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(timer_stop_btn_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_text_color(timer_label_, lv_color_hex(kColorMuted), 0);
            break;
        case TimerState::kRinging:
            SetText(timer_info_, "Tempo esgotado!");
            SetText(timer_main_btn_label_, "Parar");
            lv_obj_add_flag(timer_adjust_row_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(timer_stop_btn_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_text_color(timer_label_, lv_color_hex(kColorDanger), 0);
            break;
    }
}

void WatchUi::UpdateStopwatchPage() {
    int64_t us = StopwatchUsLocked();
    char buf[16];
    FormatMmSs(buf, sizeof(buf), (int)(us / 1000000));
    SetText(sw_label_, buf);
    SetTextFmt(sw_tenths_, ",%d", (int)((us / 100000) % 10));
    SetText(sw_main_btn_label_, sw_running_ ? "Pausar"
                                          : us > 0    ? "Continuar"
                                                      : "Iniciar");
}

void WatchUi::UpdateSystemPage() {
    std::string text;
    char line[96];

    int level = 0;
    bool charging = false;
    if (host_->WatchBattery(level, charging)) {
        snprintf(line, sizeof(line), "Bateria: %d%%%s\n", level, charging ? " (carregando)" : "");
        text += line;
    }

    wifi_ap_record_t ap = {};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        snprintf(line, sizeof(line), "Wi-Fi: %s\nSinal: %d dBm\n", (const char*)ap.ssid, ap.rssi);
        text += line;
        esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        esp_netif_ip_info_t ip = {};
        if (netif && esp_netif_get_ip_info(netif, &ip) == ESP_OK) {
            snprintf(line, sizeof(line), "IP: " IPSTR "\n", IP2STR(&ip.ip));
            text += line;
        }
    } else {
        text += "Wi-Fi: desconectado\n";
    }

    uint32_t up_min = (uint32_t)(esp_timer_get_time() / 60000000LL);
    snprintf(line, sizeof(line), "Ligado há: %luh %02lum\n", (unsigned long)(up_min / 60),
             (unsigned long)(up_min % 60));
    text += line;
    snprintf(line, sizeof(line), "RAM livre: %u KB\n",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    text += line;
    snprintf(line, sizeof(line), "PSRAM livre: %u KB\n",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    text += line;
    const esp_app_desc_t* desc = esp_app_get_description();
    snprintf(line, sizeof(line), "Firmware: %s\nBuild: %s %.5s", desc->version, desc->date,
             desc->time);
    text += line;

    SetText(sys_label_, text.c_str());
}

void WatchUi::UpdateDots() {
    lv_obj_t* active = lv_tileview_get_tile_active(tileview_);
    lv_obj_t* order[kPageCount] = {tile_apps_, tile_clock_, tile_milla_};
    for (int i = 0; i < kPageCount; i++) {
        bool on = order[i] == active;
        lv_obj_set_style_bg_color(dot_[i], lv_color_hex(on ? 0xFFFFFF : 0x444444), 0);
    }
    if (open_app_ == nullptr) {
        lv_obj_remove_flag(dots_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(dots_, LV_OBJ_FLAG_HIDDEN);
    }
}

void WatchUi::UpdateSettingsLabels() {
    SetText(solar_btn_label_, kSolarOptions[solar_mode_].name);
    lv_obj_set_style_text_color(solar_btn_label_, SolarColor(), 0);
    if (screen_off_s_ == 0) {
        SetText(screen_off_btn_label_, "Nunca");
    } else if (screen_off_s_ % 60 == 0) {
        SetTextFmt(screen_off_btn_label_, "%d min", screen_off_s_ / 60);
    } else {
        SetTextFmt(screen_off_btn_label_, "%d s", screen_off_s_);
    }
    if (wifi_sleep_btn_label_) {
        if (wifi_sleep_min_ == 0) {
            SetText(wifi_sleep_btn_label_, "Nunca");
        } else {
            SetTextFmt(wifi_sleep_btn_label_, "%d min", wifi_sleep_min_);
        }
    }
}

void WatchUi::SyncSettingsControls() {
    if (brightness_slider_) {
        lv_slider_set_value(brightness_slider_, host_->WatchGetBrightness(), LV_ANIM_OFF);
    }
    if (volume_slider_) {
        lv_slider_set_value(volume_slider_, host_->WatchGetVolume(), LV_ANIM_OFF);
    }
#if CONFIG_USE_DEVICE_AEC
    if (aec_switch_) {
        if (Application::GetInstance().GetAecMode() != kAecOff) {
            lv_obj_add_state(aec_switch_, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(aec_switch_, LV_STATE_CHECKED);
        }
    }
#endif
    UpdateSettingsLabels();
    RebuildWifiList();
}

// Tela cheia de um app: fundo preto, área de conteúdo e a barrinha de baixo. Arrastar o dedo para
// cima (em qualquer ponto, ou pela barrinha quando o conteúdo rola) fecha e volta para a grade.
lv_obj_t* WatchUi::CreateAppScreen(lv_obj_t** content_out) {
    lv_obj_t* app = lv_obj_create(screen_);
    lv_obj_remove_style_all(app);
    lv_obj_set_size(app, width_, height_);
    lv_obj_set_style_bg_color(app, lv_color_hex(kColorBg), 0);
    lv_obj_set_style_bg_opa(app, LV_OPA_COVER, 0);
    lv_obj_add_flag(app, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(app, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(app, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(
        app,
        [](lv_event_t* e) {
            auto self = static_cast<WatchUi*>(lv_event_get_user_data(e));
            lv_indev_t* indev = lv_indev_active();
            if (indev != nullptr && lv_indev_get_gesture_dir(indev) == LV_DIR_TOP) {
                lv_indev_wait_release(indev);
                self->CloseApp(true);
            }
        },
        LV_EVENT_GESTURE, this);

    lv_obj_t* content = lv_obj_create(app);
    lv_obj_remove_style_all(content);
    lv_obj_set_size(content, width_, height_);
    lv_obj_remove_flag(content, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(content, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t* bar = lv_obj_create(app);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, width_, 64);
    lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    // A barra não passa o arrasto para quem rola (senão o conteúdo rola e ela perde o toque).
    lv_obj_remove_flag(bar, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_CHAIN_HOR |
                                            LV_OBJ_FLAG_SCROLL_CHAIN_VER | LV_OBJ_FLAG_GESTURE_BUBBLE));
    lv_obj_t* pill = lv_obj_create(bar);
    lv_obj_remove_style_all(pill);
    lv_obj_set_size(pill, 140, 8);
    lv_obj_align(pill, LV_ALIGN_BOTTOM_MID, 0, -16);
    lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(pill, lv_color_hex(0x9A9A9A), 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
    Passive(pill);
    lv_obj_add_event_cb(
        bar,
        [](lv_event_t* e) {
            auto self = static_cast<WatchUi*>(lv_event_get_user_data(e));
            lv_event_code_t code = lv_event_get_code(e);
            if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
                self->home_press_y_ = -1;
                return;
            }
            lv_indev_t* indev = lv_indev_active();
            if (indev == nullptr) {
                return;
            }
            lv_point_t p;
            lv_indev_get_point(indev, &p);
            if (code == LV_EVENT_PRESSED) {
                self->home_press_y_ = p.y;
            } else if (code == LV_EVENT_PRESSING && self->home_press_y_ >= 0 &&
                       self->home_press_y_ - p.y > 40) {
                self->home_press_y_ = -1;
                lv_indev_wait_release(indev);
                self->CloseApp(true);
            }
        },
        LV_EVENT_ALL, this);

    *content_out = content;
    return app;
}

void WatchUi::OpenApp(lv_obj_t* app) {
    if (app == nullptr || open_app_ == app) {
        return;
    }
    if (open_app_ != nullptr) {
        lv_anim_delete(open_app_, nullptr);
        lv_obj_add_flag(open_app_, LV_OBJ_FLAG_HIDDEN);
    }
    open_app_ = app;
    lv_anim_delete(app, nullptr);
    lv_obj_remove_flag(app, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(app);
    sys_ticks_ = 0;
    if (app == app_timer_) {
        UpdateTimerPage();
    } else if (app == app_stopwatch_) {
        UpdateStopwatchPage();
    } else if (app == app_weather_) {
        RequestWeather(false);
    } else if (app == app_settings_) {
        SyncSettingsControls();
    }
    UpdateDots();

    // Entra subindo um pouco, como num celular.
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, app);
    lv_anim_set_values(&a, height_ / 5, 0);
    lv_anim_set_duration(&a, 180);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, [](void* obj, int32_t v) { lv_obj_set_y((lv_obj_t*)obj, v); });
    lv_anim_start(&a);
}

void WatchUi::CloseApp(bool animate) {
    lv_obj_t* app = open_app_;
    if (app == nullptr) {
        return;
    }
    open_app_ = nullptr;
    lv_tileview_set_tile(tileview_, tile_apps_, LV_ANIM_OFF);
    UpdateDots();
    lv_anim_delete(app, nullptr);
    if (!animate) {
        lv_obj_add_flag(app, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_y(app, 0);
        return;
    }
    // Sai subindo, revelando a grade.
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, app);
    lv_anim_set_values(&a, lv_obj_get_y(app), -height_);
    lv_anim_set_duration(&a, 200);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in);
    lv_anim_set_exec_cb(&a, [](void* obj, int32_t v) { lv_obj_set_y((lv_obj_t*)obj, v); });
    lv_anim_set_completed_cb(&a, [](lv_anim_t* anim) {
        lv_obj_t* obj = (lv_obj_t*)anim->var;
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_y(obj, 0);
    });
    lv_anim_start(&a);
}

void WatchUi::GoToTile(lv_obj_t* tile) {
    lv_tileview_set_tile(tileview_, tile, LV_ANIM_ON);
    UpdateDots();
}

void WatchUi::OnScreenOn() {
    last_clock_min_ = -2;
    UpdateBattery(true);
    UpdateClock(true);
    UpdatePulseWave(true);
    UpdateTimerPage();
    UpdateStopwatchPage();
    sys_ticks_ = 0;
}

// ---------------------------------------------------------------------------------------------
// Repasse da tela padrão

// Tocar na Milla. No modo de configuração do Wi-Fi o xiaozhi transformaria o toque num teste de
// gravação que prende o relógio; nesse modo, dois toques cancelam a configuração (o relógio sai
// do modo e fica procurando as redes salvas, com a tela podendo apagar).
void WatchUi::OnMillaTap() {
    auto& app = Application::GetInstance();
    if (app.GetDeviceState() != kDeviceStateWifiConfiguring) {
        app.ToggleChatState();
        return;
    }
    if (host_->WatchWifiConfigCancelled()) {
        ShowToast("Procurando as redes salvas", 2000);
        return;
    }
    if (SsidManager::GetInstance().GetSsidList().empty()) {
        ShowToast("Nenhuma rede salva ainda", 2000);
        return;
    }
    int64_t now = esp_timer_get_time();
    if (now >= cancel_wifi_until_us_) {
        cancel_wifi_until_us_ = now + kConfirmUs;
        ShowToast("Toque de novo para cancelar", 2000);
        return;
    }
    cancel_wifi_until_us_ = 0;
    host_->WatchCancelWifiConfig();
    SetText(milla_text_, "");  // tira as instruções do ponto de acesso
    last_state_ = -1;          // reescreve status e dica na próxima volta
    ShowToast("Configuração do Wi-Fi cancelada", 2000);
}

void WatchUi::SetStatus(const char* status) {
    external_status_ = status ? status : "";
    last_state_ = -1;  // reescreve o status na próxima volta
}

void WatchUi::SetEmotion(const char* emotion) {
    emotion_ = emotion ? emotion : "neutral";
    UpdateFace();
}

void WatchUi::SetChatMessage(const char* role, const char* content) {
    if (content == nullptr || content[0] == '\0') {
        if (role && strcmp(role, "system") == 0) {
            SetText(milla_text_, "");
        }
        return;
    }
    if (role && strcmp(role, "user") == 0) {
        lv_obj_set_style_text_color(milla_text_, lv_color_hex(kColorMuted), 0);
        SetTextFmt(milla_text_, "Você: %s", content);
    } else {
        lv_obj_set_style_text_color(milla_text_, lv_color_hex(0xE5E5E5), 0);
        SetText(milla_text_, content);
    }
}

void WatchUi::ShowToast(const char* text, int duration_ms) {
    if (toast_ == nullptr) {
        toast_ = MakeLabel(lv_layer_top(), FONT_SMALL, 0xFFFFFF, "");
        lv_obj_set_style_bg_color(toast_, lv_color_hex(0x262626), 0);
        lv_obj_set_style_bg_opa(toast_, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(toast_, 20, 0);
        lv_obj_set_style_pad_hor(toast_, 18, 0);
        lv_obj_set_style_pad_ver(toast_, 10, 0);
        lv_obj_set_style_text_align(toast_, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(toast_, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_width(toast_, width_ - 60);
        lv_obj_align(toast_, LV_ALIGN_TOP_MID, 0, 50);
    }
    SetText(toast_, text);
    lv_obj_remove_flag(toast_, LV_OBJ_FLAG_HIDDEN);
    if (toast_timer_ == nullptr) {
        toast_timer_ = lv_timer_create(
            [](lv_timer_t* t) {
                auto self = static_cast<WatchUi*>(lv_timer_get_user_data(t));
                lv_obj_add_flag(self->toast_, LV_OBJ_FLAG_HIDDEN);
                lv_timer_pause(t);
            },
            duration_ms, this);
    } else {
        lv_timer_set_period(toast_timer_, duration_ms);
        lv_timer_reset(toast_timer_);
        lv_timer_resume(toast_timer_);
    }
}

// ---------------------------------------------------------------------------------------------
// Timer e cronômetro

int WatchUi::TimerLeftLocked() const {
    switch (timer_state_.load()) {
        case TimerState::kRunning: {
            int64_t left = timer_end_us_.load() - esp_timer_get_time();
            return left <= 0 ? 0 : (int)((left + 999999) / 1000000);
        }
        case TimerState::kPaused:
            return timer_paused_left_s_;
        case TimerState::kRinging:
            return 0;
        default:
            return timer_set_s_;
    }
}

int64_t WatchUi::StopwatchUsLocked() const {
    return sw_accum_us_ + (sw_running_ ? esp_timer_get_time() - sw_start_us_ : 0);
}

bool WatchUi::TimerStart(int seconds) {
    if (seconds <= 0 || seconds > kTimerMaxS) {
        return false;
    }
    UiLock lock;
    esp_timer_stop(countdown_timer_);
    timer_set_s_ = seconds;
    timer_end_us_.store(esp_timer_get_time() + (int64_t)seconds * 1000000);
    timer_end_wall_ = time(nullptr) + seconds;
    ring_count_.store(0);
    shown_timer_state_ = -1;  // reescreve o "Termina às"
    timer_state_.store(TimerState::kRunning);
    esp_timer_start_periodic(countdown_timer_, 1000000);
    UpdateTimerPage();
    return true;
}

void WatchUi::TimerCancel() {
    UiLock lock;
    esp_timer_stop(countdown_timer_);
    timer_state_.store(TimerState::kIdle);
    ring_count_.store(0);
    UpdateTimerPage();
}

int WatchUi::TimerRemainingSeconds() {
    UiLock lock;
    TimerState ts = timer_state_;
    if (ts == TimerState::kIdle) {
        return -1;
    }
    return TimerLeftLocked();
}

void WatchUi::TimerMainButton() {
    switch (timer_state_.load()) {
        case TimerState::kIdle:
            TimerStart(timer_set_s_);
            break;
        case TimerState::kRunning: {
            esp_timer_stop(countdown_timer_);
            TimerState expected = TimerState::kRunning;
            int left = TimerLeftLocked();
            if (timer_state_.compare_exchange_strong(expected, TimerState::kPaused)) {
                timer_paused_left_s_ = left > 0 ? left : 1;
            }
            break;
        }
        case TimerState::kPaused:
            TimerStart(timer_paused_left_s_);
            break;
        case TimerState::kRinging:
            TimerCancel();
            break;
    }
    UpdateTimerPage();
}

void WatchUi::TimerAdjust(int delta_s) {
    if (timer_state_ != TimerState::kIdle) {
        return;
    }
    timer_set_s_ += delta_s;
    if (timer_set_s_ < 60) {
        timer_set_s_ = 60;
    }
    if (timer_set_s_ > kTimerMaxS) {
        timer_set_s_ = kTimerMaxS;
    }
    UpdateTimerPage();
}

void WatchUi::OnCountdownTick() {
    TimerState ts = timer_state_.load();
    if (ts == TimerState::kRunning && esp_timer_get_time() >= timer_end_us_.load()) {
        if (timer_state_.compare_exchange_strong(ts, TimerState::kRinging)) {
            ring_count_.store(0);
            ESP_LOGI(TAG, "Timer finished");
            jump_to_timer_.store(true);
            host_->WatchWakeScreen();
            ts = TimerState::kRinging;
        }
    }
    if (ts == TimerState::kRinging) {
        int count = ring_count_.fetch_add(1);
        if (count % 2 == 0) {
            Application::GetInstance().Schedule([this]() {
                if (timer_state_.load() == TimerState::kRinging) {
                    Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
                }
            });
        }
        if (count + 1 >= kRingSeconds) {
            // Para de tocar, mas a tela continua mostrando "Tempo esgotado!" até tocar em Parar.
            esp_timer_stop(countdown_timer_);
        }
    }
}

bool WatchUi::StopwatchControl(const std::string& action) {
    UiLock lock;
    int64_t now = esp_timer_get_time();
    if (action == "start") {
        if (!sw_running_) {
            sw_start_us_ = now;
            sw_running_ = true;
        }
    } else if (action == "pause") {
        if (sw_running_) {
            sw_accum_us_ += now - sw_start_us_;
            sw_running_ = false;
        }
    } else if (action == "reset") {
        sw_running_ = false;
        sw_accum_us_ = 0;
    } else {
        return false;
    }
    UpdateStopwatchPage();
    return true;
}

int WatchUi::StopwatchSeconds() {
    UiLock lock;
    return (int)(StopwatchUsLocked() / 1000000);
}

void WatchUi::StopwatchMainButton() {
    StopwatchControl(sw_running_ ? "pause" : "start");
}

void WatchUi::StopwatchReset() {
    StopwatchControl("reset");
}

// ---------------------------------------------------------------------------------------------
// Atualização pelo Wi-Fi

void WatchUi::OpenOta() {
    if (ota_panel_) {
        return;
    }
    ota_panel_ = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(ota_panel_);
    lv_obj_set_size(ota_panel_, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(ota_panel_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(ota_panel_, LV_OPA_COVER, 0);
    lv_obj_add_flag(ota_panel_, LV_OBJ_FLAG_CLICKABLE);  // não deixa o toque passar

    lv_obj_t* title = MakeLabel(ota_panel_, FONT_SMALL, kColorMuted, "Atualizar pelo Wi-Fi");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 48);

    ota_label_ = MakeLabel(ota_panel_, FONT_SMALL, 0xFFFFFF, "");
    lv_obj_set_width(ota_label_, width_ - 50);
    lv_obj_set_style_text_align(ota_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(ota_label_, LV_ALIGN_TOP_MID, 0, 92);

    if (battery_pill_) {
        lv_obj_move_foreground(battery_pill_);
    }

    ota_progress_ = lv_bar_create(ota_panel_);
    lv_obj_set_size(ota_progress_, width_ - 100, 12);
    lv_bar_set_range(ota_progress_, 0, 100);
    lv_obj_set_style_bg_color(ota_progress_, lv_color_hex(kColorTrack), LV_PART_MAIN);
    lv_obj_set_style_bg_color(ota_progress_, lv_color_hex(kColorListen), LV_PART_INDICATOR);
    lv_obj_align(ota_progress_, LV_ALIGN_BOTTOM_MID, 0, -130);
    lv_obj_add_flag(ota_progress_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* close = MakeButton(ota_panel_, "Fechar", 200, 66, nullptr);
    lv_obj_align(close, LV_ALIGN_BOTTOM_MID, 0, -40);
    lv_obj_add_event_cb(
        close, [](lv_event_t* e) { static_cast<WatchUi*>(lv_event_get_user_data(e))->CloseOta(); },
        LV_EVENT_CLICKED, this);

    ota_open_ = true;
    ota_percent_ = -1;

    std::string ip;
    int code = 0;
    if (!host_->WatchStartOta(ip, code)) {
        wifi_ap_record_t ap = {};
        if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
            SetText(ota_label_, "Sem Wi-Fi.\n\nConecte o relógio à rede para atualizar.");
        } else {
            SetText(ota_label_, "Não foi possível iniciar o servidor de atualização.");
        }
        return;
    }
    char buf[160];
    snprintf(buf, sizeof(buf), "No PC, na pasta relogio:\natualizar_wifi.ps1\n\nIP  %s\nCódigo  %04d",
             ip.c_str(), code);
    ota_header_ = buf;
    SetTextFmt(ota_label_, "%s\n\nAguardando o PC...", ota_header_.c_str());
}

void WatchUi::CloseOta() {
    if (!host_->WatchStopOta()) {
        ShowToast("Atualização em andamento", 2000);
        return;
    }
    if (ota_panel_) {
        lv_obj_delete(ota_panel_);
    }
    ota_panel_ = nullptr;
    ota_label_ = nullptr;
    ota_progress_ = nullptr;
    ota_open_ = false;
}

void WatchUi::OtaProgress(int percent) {
    ota_percent_ = percent;
    if (percent == 0) {
        UiLock lock;
        if (ota_progress_) {
            lv_obj_remove_flag(ota_progress_, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void WatchUi::OtaFinished(bool ok, const char* message) {
    UiLock lock;
    if (!ota_label_) {
        return;
    }
    ota_percent_ = -1;
    if (ok) {
        SetText(ota_label_, "Concluído! Reiniciando...");
        lv_bar_set_value(ota_progress_, 100, LV_ANIM_OFF);
    } else {
        SetTextFmt(ota_label_, "%s\n\n%s. Tente de novo.", ota_header_.c_str(), message);
    }
}

// ---------------------------------------------------------------------------------------------
// Clima (geolocalização automática por IP + Open-Meteo, sem chave de API)

void WatchUi::SetWeatherLocation(const std::string& city, double lat, double lon) {
    char lat_buf[24];
    char lon_buf[24];
    snprintf(lat_buf, sizeof(lat_buf), "%.4f", lat);
    snprintf(lon_buf, sizeof(lon_buf), "%.4f", lon);
    {
        std::lock_guard<std::mutex> lock(weather_mutex_);
        weather_city_ = city;
        weather_lat_ = lat_buf;
        weather_lon_ = lon_buf;
    }
    Settings settings("watch", true);
    settings.SetString("weather_city", city);
    settings.SetString("weather_lat", lat_buf);
    settings.SetString("weather_lon", lon_buf);

    UiLock lock;
    weather_last_ok_us_ = 0;
    if (weather_city_label_) {
        SetText(weather_city_label_, city.c_str());
    }
    RequestWeather(true);
}

void WatchUi::RequestWeather(bool force) {
    if (weather_task_ == nullptr || weather_fetching_.load()) {
        return;
    }
    int64_t now = esp_timer_get_time();
    if (!force && weather_last_ok_us_ != 0 && now - weather_last_ok_us_ < kWeatherCacheUs) {
        return;
    }
    weather_fetching_.store(true);
    if (weather_btn_label_) {
        SetText(weather_btn_label_, "Atualizando...");
    }
    if (weather_meta_label_ && weather_last_ok_us_ == 0) {
        SetText(weather_meta_label_, "Buscando previsão...");
    }
    xTaskNotifyGive(weather_task_);
}

// Roda na task watch_weather (PSRAM): apenas rede + JSON, nunca toca no LVGL.
void WatchUi::FetchWeather() {
    std::string city;
    std::string lat;
    std::string lon;
    {
        std::lock_guard<std::mutex> lock(weather_mutex_);
        city = weather_city_;
        lat = weather_lat_;
        lon = weather_lon_;
    }

    auto http_get = [](const std::string& url, std::string& body, std::string& err) -> bool {
        auto* network = Board::GetInstance().GetNetwork();
        auto http = network != nullptr ? network->CreateHttp(3) : nullptr;
        if (!http) {
            err = "Sem rede Wi-Fi";
            return false;
        }
        http->SetTimeout(8000);
        body.clear();
        if (auto opened = http->Open("GET", url); !opened) {
            err = "Sem conexão com a internet";
            http->Close();
            return false;
        }
        if (auto status = http->GetStatusCode(); !status || *status != 200) {
            err = "Serviço indisponível";
            http->Close();
            return false;
        }
        char buf[512];
        while (body.size() <= kWeatherMaxBody) {
            auto n = http->Read(buf, sizeof(buf));
            if (!n || *n <= 0) {
                break;
            }
            body.append(buf, *n);
        }
        http->Close();
        if (body.empty() || body.size() > kWeatherMaxBody) {
            err = "Resposta inválida";
            return false;
        }
        return true;
    };

    WeatherData data;
    std::string error;
    std::string body;

    // 1. Se ainda não há cidade/coordenadas salvas, descobre automaticamente pelo IP.
    if (lat.empty() || lon.empty()) {
        if (!http_get("http://ip-api.com/json/?fields=status,city,lat,lon", body, error)) {
            std::lock_guard<std::mutex> lock(weather_mutex_);
            weather_error_ = error;
            weather_ready_ = true;
            return;
        }
        cJSON* root = cJSON_Parse(body.c_str());
        cJSON* st = root ? cJSON_GetObjectItem(root, "status") : nullptr;
        cJSON* jlat = root ? cJSON_GetObjectItem(root, "lat") : nullptr;
        cJSON* jlon = root ? cJSON_GetObjectItem(root, "lon") : nullptr;
        cJSON* jcity = root ? cJSON_GetObjectItem(root, "city") : nullptr;
        if (cJSON_IsString(st) && strcmp(st->valuestring, "success") == 0 &&
            cJSON_IsNumber(jlat) && cJSON_IsNumber(jlon)) {
            char lat_buf[24];
            char lon_buf[24];
            snprintf(lat_buf, sizeof(lat_buf), "%.4f", jlat->valuedouble);
            snprintf(lon_buf, sizeof(lon_buf), "%.4f", jlon->valuedouble);
            lat = lat_buf;
            lon = lon_buf;
            city = (cJSON_IsString(jcity) && jcity->valuestring) ? jcity->valuestring : "Local";
            {
                std::lock_guard<std::mutex> lock(weather_mutex_);
                weather_city_ = city;
                weather_lat_ = lat;
                weather_lon_ = lon;
            }
            Settings settings("watch", true);
            settings.SetString("weather_city", city);
            settings.SetString("weather_lat", lat);
            settings.SetString("weather_lon", lon);
        } else {
            error = "Não achei sua localização";
        }
        cJSON_Delete(root);
        if (!error.empty()) {
            std::lock_guard<std::mutex> lock(weather_mutex_);
            weather_error_ = error;
            weather_ready_ = true;
            return;
        }
    }

    // 2. Consulta previsão atual + máxima/mínima/chuva no Open-Meteo.
    std::string url = "https://api.open-meteo.com/v1/forecast?latitude=" + lat +
                      "&longitude=" + lon +
                      "&current=temperature_2m,relative_humidity_2m,apparent_temperature,"
                      "weather_code,wind_speed_10m"
                      "&daily=temperature_2m_max,temperature_2m_min,"
                      "precipitation_probability_max&timezone=auto&forecast_days=1";
    if (http_get(url, body, error)) {
        cJSON* root = cJSON_Parse(body.c_str());
        cJSON* cur = root ? cJSON_GetObjectItem(root, "current") : nullptr;
        cJSON* daily = root ? cJSON_GetObjectItem(root, "daily") : nullptr;
        auto num = [](cJSON* obj, const char* key, double def) -> double {
            cJSON* v = obj ? cJSON_GetObjectItem(obj, key) : nullptr;
            return cJSON_IsNumber(v) ? v->valuedouble : def;
        };
        auto first_num = [](cJSON* obj, const char* key, double def) -> double {
            cJSON* arr = obj ? cJSON_GetObjectItem(obj, key) : nullptr;
            cJSON* v = (cJSON_IsArray(arr) && cJSON_GetArraySize(arr) > 0)
                           ? cJSON_GetArrayItem(arr, 0)
                           : nullptr;
            return cJSON_IsNumber(v) ? v->valuedouble : def;
        };
        if (cur != nullptr && cJSON_IsNumber(cJSON_GetObjectItem(cur, "temperature_2m"))) {
            data.city = city.empty() ? "Clima local" : city;
            data.temp = (int)std::lround(num(cur, "temperature_2m", 0));
            data.feels = (int)std::lround(num(cur, "apparent_temperature", data.temp));
            data.humidity = (int)std::lround(num(cur, "relative_humidity_2m", 0));
            data.wind_kmh = (int)std::lround(num(cur, "wind_speed_10m", 0));
            data.code = (int)std::lround(num(cur, "weather_code", 0));
            data.temp_max = (int)std::lround(first_num(daily, "temperature_2m_max", data.temp));
            data.temp_min = (int)std::lround(first_num(daily, "temperature_2m_min", data.temp));
            data.rain_prob = (int)std::lround(first_num(daily, "precipitation_probability_max", 0));
            struct tm now;
            if (TimeValid(now)) {
                char tbuf[16];
                snprintf(tbuf, sizeof(tbuf), "%02d:%02d", now.tm_hour, now.tm_min);
                data.updated_at = tbuf;
            }
            data.valid = true;
        } else {
            error = "Dados de clima inválidos";
        }
        cJSON_Delete(root);
    }

    std::lock_guard<std::mutex> lock(weather_mutex_);
    if (data.valid) {
        weather_data_ = std::move(data);
        weather_error_.clear();
    } else {
        weather_error_ = error.empty() ? "Falha ao atualizar" : error;
    }
    weather_ready_ = true;
}

void WatchUi::ApplyWeather() {
    WeatherData data;
    std::string error;
    {
        std::lock_guard<std::mutex> lock(weather_mutex_);
        if (!weather_ready_) {
            return;
        }
        weather_ready_ = false;
        data = weather_data_;
        error = weather_error_;
    }

    if (weather_btn_label_) {
        SetText(weather_btn_label_, "Atualizar");
    }
    if (!error.empty()) {
        if (weather_meta_label_) {
            SetText(weather_meta_label_, error.c_str());
        }
        return;
    }
    if (!data.valid) {
        return;
    }
    weather_last_ok_us_ = esp_timer_get_time();

    SetText(weather_city_label_, data.city.c_str());
    SetTextFmt(weather_temp_label_, "%d", data.temp);
    SetText(weather_cond_label_, WeatherCodeDesc(data.code));
    SetTextFmt(weather_range_label_, "Máx %d° · Mín %d°", data.temp_max, data.temp_min);
    SetTextFmt(weather_feels_label_, "%d°", data.feels);
    SetTextFmt(weather_rain_label_, "%d%%", data.rain_prob);
    SetTextFmt(weather_hum_label_, "%d%%", data.humidity);
    if (!data.updated_at.empty()) {
        SetTextFmt(weather_meta_label_, "Vento %d km/h · %s", data.wind_kmh,
                   data.updated_at.c_str());
    } else {
        SetTextFmt(weather_meta_label_, "Vento %d km/h", data.wind_kmh);
    }
}

