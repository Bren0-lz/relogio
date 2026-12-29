// Interface do relógio (Waveshare ESP32-S3-Touch-AMOLED-2.06).
//
// Páginas (arrastar para os lados): Apps <- Relógio "Solar Minimal" (inicial) -> Milla.
//
// Apps: grade estilo celular à esquerda do relógio. Cada app abre em tela cheia por cima de tudo e
// fecha arrastando o dedo para cima (em qualquer ponto ou pela barrinha de baixo), voltando para a
// grade. Todo app novo entra na grade (RegisterApps) a não ser que o Breno peça outro lugar.
//
// Todas as funções públicas podem ser chamadas de qualquer task: elas pegam a trava do LVGL
// sozinhas, a não ser as marcadas "com a trava já pega".
#pragma once

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// O que a interface pede à placa.
class WatchHost {
public:
    virtual ~WatchHost() = default;
    virtual void WatchUiShown() = 0;                  // 1º quadro desenhado: pode acender o painel
    virtual void WatchWakeScreen() = 0;               // acender a tela (alarme do timer)
    virtual void WatchSettingsChanged() = 0;          // tempo de apagar / acesa no USB mudou
    virtual void WatchPowerOff() = 0;                 // desligar pelo AXP2101
    virtual void WatchEnterWifiConfig() = 0;          // modo de configuração de Wi-Fi
    // Sai do modo de configuração do Wi-Fi e fica procurando as redes salvas (sem voltar sozinho
    // para a configuração).
    virtual void WatchCancelWifiConfig() = 0;
    virtual bool WatchWifiConfigCancelled() = 0;      // configuração cancelada, procurando redes
    virtual bool WatchBattery(int& level, bool& charging) = 0;
    virtual int WatchGetBrightness() = 0;
    // save = false enquanto o dedo arrasta (só muda o painel); true ao soltar (grava na flash).
    virtual void WatchSetBrightness(int percent, bool save) = 0;
    virtual int WatchGetVolume() = 0;
    virtual void WatchSetVolume(int percent) = 0;
    virtual bool WatchStartOta(std::string& ip, int& code) = 0;  // false = sem Wi-Fi/erro
    virtual bool WatchStopOta() = 0;  // false = atualização em andamento
};

class WatchUi {
public:
    // Chamar com a trava do LVGL já pega (de dentro de SetupUI).
    WatchUi(WatchHost* host, int width, int height);
    ~WatchUi();

    // Repasse da tela padrão do xiaozhi (com a trava já pega).
    void SetStatus(const char* status);
    void SetEmotion(const char* emotion);
    void SetChatMessage(const char* role, const char* content);
    void ShowToast(const char* text, int duration_ms = 3000);
    void OnMillaTap();  // toque no rosto da Milla ou na onda do relógio

    // Timer e cronômetro (ferramentas MCP e botões). Qualquer task.
    bool TimerStart(int seconds);
    void TimerCancel();
    int TimerRemainingSeconds();  // -1 = sem timer
    bool StopwatchControl(const std::string& action);
    int StopwatchSeconds();
    bool IsAlarmRinging() const { return timer_state_ == TimerState::kRinging; }

    // Clima (ferramenta MCP). Qualquer task.
    void SetWeatherLocation(const std::string& city, double lat, double lon);

    // Atualização pelo Wi-Fi: chamadas pelo servidor (outra task).
    void OtaProgress(int percent);
    void OtaFinished(bool ok, const char* message);
    bool IsOtaScreenOpen() const { return ota_open_; }

    // Configurações guardadas (namespace "watch").
    int ScreenOffSeconds() const { return screen_off_s_; }
    bool UsbAwake() const { return usb_awake_; }
    int WifiSleepMinutes() const { return wifi_sleep_min_; }

    // Depois que a tela acende de novo (com a trava já pega).
    void OnScreenOn();

private:
    enum class TimerState { kIdle, kRunning, kPaused, kRinging };
    enum class AppIcon { kSymbol, kTimer, kWeather };

    // Um ícone da grade de apps.
    struct AppEntry {
        const char* name;
        const char* symbol;   // LV_SYMBOL_* (quando icon == kSymbol)
        AppIcon icon;
        std::function<void()> open;
    };
    static constexpr int kPageCount = 3;  // Apps, Relógio, Milla

    WatchHost* host_;
    int width_;
    int height_;

    // Configurações
    int screen_off_s_ = 30;
    bool usb_awake_ = true;
    int solar_mode_ = 0;
    int wifi_sleep_min_ = 5;

    // Objetos
    lv_obj_t* screen_ = nullptr;
    lv_obj_t* tileview_ = nullptr;
    lv_obj_t* tile_apps_ = nullptr;
    lv_obj_t* tile_clock_ = nullptr;
    lv_obj_t* tile_milla_ = nullptr;
    // Apps em tela cheia: app_* é a tela (fica escondida), tile_* é a área de conteúdo dela.
    lv_obj_t* app_timer_ = nullptr;
    lv_obj_t* app_stopwatch_ = nullptr;
    lv_obj_t* app_weather_ = nullptr;
    lv_obj_t* app_system_ = nullptr;
    lv_obj_t* app_settings_ = nullptr;
    lv_obj_t* tile_timer_ = nullptr;
    lv_obj_t* tile_stopwatch_ = nullptr;
    lv_obj_t* tile_weather_ = nullptr;
    lv_obj_t* tile_system_ = nullptr;
    lv_obj_t* tile_settings_ = nullptr;
    lv_obj_t* open_app_ = nullptr;
    int32_t home_press_y_ = -1;  // y onde o dedo tocou a barrinha (-1 = não tocando)
    lv_obj_t* dots_ = nullptr;
    lv_obj_t* dot_[kPageCount] = {};

    // Barra de bateria persistente (visível em todas as telas em lv_layer_top)
    lv_obj_t* battery_pill_ = nullptr;
    lv_obj_t* battery_fill_ = nullptr;
    lv_obj_t* clock_battery_label_ = nullptr;
    int battery_ticks_ = 0;
    int last_bat_level_ = -1;
    bool last_bat_charging_ = false;

    // Apps
    std::vector<AppEntry> apps_;
    lv_obj_t* apps_grid_ = nullptr;
    std::vector<lv_obj_t*> app_theme_labels_;
    std::vector<lv_obj_t*> app_theme_bgs_;
    std::vector<lv_obj_t*> app_theme_arcs_;
    std::vector<lv_obj_t*> app_theme_borders_;

    // Relógio (Pulse Line)
    static constexpr int kPulseBarCount = 11;
    lv_obj_t* clock_label_ = nullptr;
    lv_obj_t* date_label_ = nullptr;
    lv_obj_t* clock_timer_label_ = nullptr;
    lv_obj_t* pulse_box_ = nullptr;
    lv_obj_t* pulse_bars_[kPulseBarCount] = {};
    lv_obj_t* pulse_hint_label_ = nullptr;
    int pulse_phase_ = 0;
    int last_pulse_state_ = -1;
    int last_clock_min_ = -2;

    // Milla
    lv_obj_t* face_ = nullptr;
    lv_obj_t* eye_l_ = nullptr;
    lv_obj_t* eye_r_ = nullptr;
    lv_obj_t* mouth_arc_ = nullptr;
    lv_obj_t* mouth_flat_ = nullptr;
    lv_obj_t* mouth_o_ = nullptr;
    lv_obj_t* milla_status_ = nullptr;
    lv_obj_t* milla_hint_ = nullptr;
    lv_obj_t* milla_text_ = nullptr;
    std::string emotion_ = "neutral";
    std::string external_status_;
    int last_state_ = -1;
    int64_t cancel_wifi_until_us_ = 0;  // 1º toque no rosto pediu para cancelar o Wi-Fi
    int blink_ticks_ = 0;
    bool blinking_ = false;

    // Timer
    lv_obj_t* timer_label_ = nullptr;
    lv_obj_t* timer_info_ = nullptr;
    lv_obj_t* timer_main_btn_label_ = nullptr;
    lv_obj_t* timer_stop_btn_ = nullptr;
    lv_obj_t* timer_adjust_row_ = nullptr;
    std::atomic<TimerState> timer_state_{TimerState::kIdle};
    int timer_set_s_ = 5 * 60;
    std::atomic<int64_t> timer_end_us_{0};
    int timer_paused_left_s_ = 0;
    time_t timer_end_wall_ = 0;
    std::atomic<int> ring_count_{0};
    int shown_timer_state_ = -1;
    std::atomic<bool> jump_to_timer_{false};
    esp_timer_handle_t countdown_timer_ = nullptr;

    // Cronômetro
    lv_obj_t* sw_label_ = nullptr;
    lv_obj_t* sw_tenths_ = nullptr;
    lv_obj_t* sw_main_btn_label_ = nullptr;
    bool sw_running_ = false;
    int64_t sw_start_us_ = 0;
    int64_t sw_accum_us_ = 0;

    // Clima
    struct WeatherData {
        std::string city;
        int temp = 0;
        int feels = 0;
        int temp_max = 0;
        int temp_min = 0;
        int humidity = 0;
        int rain_prob = 0;
        int wind_kmh = 0;
        int code = 0;
        std::string updated_at;
        bool valid = false;
    };
    lv_obj_t* weather_city_label_ = nullptr;
    lv_obj_t* weather_temp_label_ = nullptr;
    lv_obj_t* weather_unit_label_ = nullptr;
    lv_obj_t* weather_cond_label_ = nullptr;
    lv_obj_t* weather_range_label_ = nullptr;
    lv_obj_t* weather_feels_label_ = nullptr;
    lv_obj_t* weather_rain_label_ = nullptr;
    lv_obj_t* weather_hum_label_ = nullptr;
    lv_obj_t* weather_meta_label_ = nullptr;
    lv_obj_t* weather_btn_label_ = nullptr;
    TaskHandle_t weather_task_ = nullptr;
    std::mutex weather_mutex_;
    std::atomic<bool> weather_fetching_{false};
    bool weather_ready_ = false;
    WeatherData weather_data_;
    std::string weather_error_;
    int64_t weather_last_ok_us_ = 0;
    std::string weather_city_;
    std::string weather_lat_;
    std::string weather_lon_;

    // Sistema
    lv_obj_t* sys_label_ = nullptr;
    int sys_ticks_ = 0;

    // Configurações
    lv_obj_t* brightness_slider_ = nullptr;
    lv_obj_t* volume_slider_ = nullptr;
    lv_obj_t* aec_switch_ = nullptr;
    lv_obj_t* solar_btn_label_ = nullptr;
    lv_obj_t* screen_off_btn_label_ = nullptr;
    lv_obj_t* wifi_sleep_btn_label_ = nullptr;
    lv_obj_t* wifi_list_ = nullptr;
    lv_obj_t* wifi_forget_label_ = nullptr;
    int64_t wifi_forget_until_us_ = 0;

    // Botão que pede um segundo toque para confirmar (o texto volta sozinho depois de 3 s).
    struct ConfirmButton {
        lv_obj_t* label;
        const char* text;
        const char* confirm_text;
        const char* busy_text;
        std::function<void()> action;
        int64_t until_us = 0;
    };
    std::vector<std::unique_ptr<ConfirmButton>> confirm_buttons_;

    // Atualização pelo Wi-Fi
    lv_obj_t* ota_panel_ = nullptr;
    lv_obj_t* ota_label_ = nullptr;
    lv_obj_t* ota_progress_ = nullptr;
    std::atomic<bool> ota_open_{false};
    std::atomic<int> ota_percent_{-1};
    std::string ota_header_;

    // Aviso flutuante
    lv_obj_t* toast_ = nullptr;
    lv_timer_t* toast_timer_ = nullptr;
    bool low_battery_warned_ = false;

    lv_timer_t* ui_timer_ = nullptr;

    void LoadSettings();
    void SaveSettings();
    lv_color_t SolarColor() const;

    void RegisterApps();
    void BuildApps();
    void BuildClock();
    void BuildMilla();
    void BuildTimer();
    void BuildStopwatch();
    void BuildWeather();
    void BuildSystem();
    void BuildSettings();
    void BuildDots();
    void BuildBatteryBar();

    void Tick();  // lv_timer, 250 ms
    void UpdateBattery(bool force);
    void UpdateClock(bool force);
    void UpdatePulseWave(bool force);
    void ApplyThemeColor();
    void UpdateMilla();
    void UpdateFace();
    void UpdateTimerPage();
    void UpdateStopwatchPage();
    void RequestWeather(bool force);
    void FetchWeather();
    void ApplyWeather();
    void UpdateSystemPage();
    void UpdateDots();
    void UpdateSettingsLabels();
    void SyncSettingsControls();
    void RebuildWifiList();
    lv_obj_t* SettingsSection(const char* title);
    lv_obj_t* AddConfirmButton(lv_obj_t* parent, const char* text, const char* confirm_text,
                               const char* busy_text, uint32_t bg, std::function<void()> action);

    void OnCountdownTick();  // esp_timer, 1 s
    void TimerMainButton();
    void TimerAdjust(int delta_s);
    void StopwatchMainButton();
    void StopwatchReset();
    void OpenOta();
    void CloseOta();
    void GoToTile(lv_obj_t* tile);
    lv_obj_t* CreateAppScreen(lv_obj_t** content_out);
    void OpenApp(lv_obj_t* app);
    void CloseApp(bool animate);

    int TimerLeftLocked() const;
    int64_t StopwatchUsLocked() const;
};
