#include "wifi_board.h"
#include "display/lcd_display.h"
#include "lvgl_theme.h"
#include "esp_lcd_sh8601.h"

#include "codecs/box_audio_codec.h"
#include "application.h"
#include "button.h"
#include "mcp_server.h"
#include "config.h"
#include "axp2101.h"
#include "i2c_device.h"
#include "settings.h"
#include "watch_ota.h"
#include "watch_ui.h"
#include "wifi_manager.h"
#include "ssid_manager.h"

#include <esp_log.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <driver/spi_master.h>
#include <esp_ota_ops.h>
#include <esp_pm.h>
#include <esp_sleep.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sys/time.h>

#include <esp_lcd_touch_cst816s.h>
#include <esp_lcd_touch_ft5x06.h>
#include <esp_lvgl_port.h>
#include <lvgl.h>
#include <src/misc/cache/lv_cache.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <ctime>
#include <vector>

#define TAG "WaveshareEsp32s3TouchAMOLED2inch06"

// Depois de quanto tempo com a tela apagada o painel fica sem alimentação (ALDO2).
static constexpr int64_t kPanelPowerCutUs = 15LL * 1000 * 1000;
// Bloqueia o toque logo depois de acender, para o toque que acordou não virar clique.
static constexpr int64_t kTouchBlockUs = 400 * 1000;
// Clique no power durante uma conversa: tempo máximo esperando a Milla parar antes de apagar.
static constexpr int64_t kPowerOffWaitUs = 4LL * 1000 * 1000;
// Conectado mas ainda preso na configuração do Wi-Fi por este tempo: destrava (CheckStuckSetup).
static constexpr int64_t kSetupStuckUs = 3LL * 1000 * 1000;

// ---------------------------------------------------------------------------------------------
// AXP2101

class Pmic : public Axp2101 {
public:
    Pmic(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : Axp2101(i2c_bus, addr) {
        WriteReg(0x22, 0b110); // PWRON > OFFLEVEL as POWEROFF Source enable
        WriteReg(0x27, 0x10);  // hold 4s to power off

        // Disable All DCs but DC1
        WriteReg(0x80, 0x01);
        // Disable All LDOs
        WriteReg(0x90, 0x00);
        WriteReg(0x91, 0x00);

        // Set DC1 to 3.3V
        WriteReg(0x82, (3300 - 1500) / 100);

        // Set ALDO1 (mic) and ALDO2 (DSI_PWR_EN, alimentação do painel) to 3.3V
        WriteReg(0x92, (3300 - 500) / 100);
        WriteReg(0x93, (3300 - 500) / 100);

        // Enable ALDO1 + ALDO2
        WriteReg(0x90, 0x03);

        // A bateria real tem ~150-200 mAh (não 400 mAh):
        // https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-2.06/issues/6
        WriteReg(0x64, 0x03); // CV charger voltage 4.2V
        WriteReg(0x61, 0x02); // precharge current 50mA
        WriteReg(0x62, 0x06); // charge current 150mA (0x06=150, 0x08=200, 0x0A=400)
        WriteReg(0x63, 0x01); // termination current 25mA

        // IRQ do toque curto no botão de ligar (reg 0x41 bit3), para apagar/acender a tela.
        WriteReg(0x41, ReadReg(0x41) | 0x08);
        WriteReg(0x48, 0xFF);
        WriteReg(0x49, 0xFF);
        WriteReg(0x4A, 0xFF);
    }

    void SetPanelPower(bool on) {
        uint8_t v = ReadReg(0x90);
        WriteReg(0x90, on ? (v | 0x02) : (v & ~0x02));
    }

    // Toque curto no botão de ligar desde a última leitura.
    bool PowerKeyShortPressed() {
        uint8_t status = ReadReg(0x49);
        if (status != 0) {
            WriteReg(0x49, status);
        }
        return status & 0x08;
    }

    bool IsVbusPresent() { return ReadReg(0x00) & 0x20; }
};

// ---------------------------------------------------------------------------------------------
// RTC PCF85063 (guarda a hora local, como o xiaozhi grava no relógio do sistema)

class Pcf85063 : public I2cDevice {
public:
    Pcf85063(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : I2cDevice(i2c_bus, addr) {}

    bool Read(struct tm& t) {
        uint8_t b[7];
        ReadRegs(0x04, b, sizeof(b));
        if (b[0] & 0x80) {  // OS: o oscilador parou, a hora não vale
            return false;
        }
        t = {};
        t.tm_isdst = -1;
        t.tm_sec = Bcd(b[0] & 0x7F);
        t.tm_min = Bcd(b[1] & 0x7F);
        t.tm_hour = Bcd(b[2] & 0x3F);
        t.tm_mday = Bcd(b[3] & 0x3F);
        t.tm_wday = b[4] & 0x07;
        t.tm_mon = Bcd(b[5] & 0x1F) - 1;
        t.tm_year = Bcd(b[6]) + 100;
        return t.tm_year >= 124 && t.tm_mon >= 0 && t.tm_mon < 12 && t.tm_mday >= 1;
    }

    void Write(const struct tm& t) {
        uint8_t b[7] = {
            ToBcd(t.tm_sec), ToBcd(t.tm_min), ToBcd(t.tm_hour), ToBcd(t.tm_mday),
            (uint8_t)t.tm_wday, ToBcd(t.tm_mon + 1), ToBcd(t.tm_year - 100),
        };
        WriteRegs(0x04, b, sizeof(b));
    }

private:
    static int Bcd(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }
    static uint8_t ToBcd(int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }
};

// ---------------------------------------------------------------------------------------------
// Painel

#define LCD_OPCODE_WRITE_CMD (0x02ULL)
#define LCD_OPCODE_READ_CMD (0x03ULL)
#define LCD_OPCODE_WRITE_COLOR (0x32ULL)

// Brilho aplicado no fim da inicialização do painel: sempre 0. O brilho de verdade só volta depois
// que o LVGL desenhou a tela do relógio (senão aparece a RAM do painel ou a tela branca padrão do
// LVGL por um instante ao ligar).
static uint8_t g_init_brightness = 0;

static const sh8601_lcd_init_cmd_t vendor_specific_init[] = {
    // set display to qspi mode
    {0x11, (uint8_t []){0x00}, 0, 120},
    {0xC4, (uint8_t []){0x80}, 1, 0},
    {0x44, (uint8_t []){0x01, 0xD1}, 2, 0},
    {0x35, (uint8_t []){0x00}, 1, 0},
    {0x53, (uint8_t []){0x20}, 1, 10},
    {0x63, (uint8_t []){0xFF}, 1, 10},
    {0x51, (uint8_t []){0x00}, 1, 10},
    {0x2A, (uint8_t []){0x00,0x16,0x01,0xAF}, 4, 0},
    {0x2B, (uint8_t []){0x00,0x00,0x01,0xF5}, 4, 0},
    {0x29, (uint8_t []){0x00}, 0, 10},
    {0x51, &g_init_brightness, 1, 0},
};

// Relógio do LVGL lido direto do chip: o timer do lvgl_port pode rodar a cada 50 ms (menos
// despertares da CPU) sem deixar as animações travadas.
static uint32_t LvglTickMs() { return (uint32_t)(esp_timer_get_time() / 1000); }

// Inicialização do LVGL própria da placa (valores do firmware antigo, otimizado para fluidez):
// buffer duplo de 50 linhas em RAM interna com DMA e cor já no formato do painel (RGB565 com os
// bytes trocados), o que evita trocar os bytes de cada quadro na CPU.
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

    CustomLcdDisplay(esp_lcd_panel_io_handle_t io_handle, esp_lcd_panel_handle_t panel_handle,
                     int width, int height, int offset_x, int offset_y, bool mirror_x,
                     bool mirror_y, bool swap_xy, WatchHost* host)
        : LcdDisplay(io_handle, panel_handle, width, height), host_(host) {
        ESP_LOGI(TAG, "Initialize LVGL library");
        lv_init();

        // Mesmo pool extra em PSRAM e cache de imagens do xiaozhi (2,5 MB + 2 MB).
        const size_t extra_total = 2560 * 1024;
        const size_t chunk_size = LV_MEM_SIZE;
        size_t added = 0;
        while (added < extra_total) {
            size_t this_chunk = std::min(extra_total - added, chunk_size);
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
        lv_image_cache_resize(2 * 1024 * 1024, true);

        lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
        port_cfg.task_priority = 4;
        port_cfg.task_stack = 14 * 1024;
        port_cfg.task_affinity = 1;
        port_cfg.timer_period_ms = 50;
        lvgl_port_init(&port_cfg);
        if (lvgl_port_lock(0)) {
            lv_tick_set_cb(LvglTickMs);
            lvgl_port_unlock();
        }

        // 50 linhas em buffer duplo se a RAM interna com DMA tiver folga (deixa 32 KB livres),
        // senão 32 linhas.
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        size_t lines = (largest >= 32 * 1024 + (size_t)width * 50 * 2 * 2) ? 50 : 32;
        ESP_LOGI(TAG, "LVGL draw buffers: 2 x %u lines (internal DMA)", (unsigned)lines);

        lvgl_port_display_cfg_t display_cfg = {};
        display_cfg.io_handle = panel_io_;
        display_cfg.panel_handle = panel_;
        display_cfg.buffer_size = (uint32_t)(width * lines);
        display_cfg.double_buffer = true;
        display_cfg.hres = (uint32_t)width;
        display_cfg.vres = (uint32_t)height;
        display_cfg.rotation.swap_xy = swap_xy;
        display_cfg.rotation.mirror_x = mirror_x;
        display_cfg.rotation.mirror_y = mirror_y;
        display_cfg.color_format = LV_COLOR_FORMAT_RGB565_SWAPPED;
        display_cfg.flags.buff_dma = 1;
        display_cfg.flags.buff_spiram = 0;
        display_cfg.flags.swap_bytes = 0;
        display_ = lvgl_port_add_disp(&display_cfg);
        if (display_ == nullptr) {
            ESP_LOGE(TAG, "Failed to add display");
            return;
        }
        if (offset_x != 0 || offset_y != 0) {
            lv_display_set_offset(display_, offset_x, offset_y);
        }
        if (lvgl_port_lock(0)) {
            lv_obj_set_style_bg_color(lv_screen_active(), lv_color_black(), 0);
            lv_obj_set_style_bg_opa(lv_screen_active(), LV_OPA_COVER, 0);
            lvgl_port_unlock();
        }
    }

    virtual void SetupUI() override {
        LcdDisplay::SetupUI();

        DisplayLockGuard lock(this);
        lv_obj_set_style_pad_left(status_bar_, LV_HOR_RES * 0.1, 0);
        lv_obj_set_style_pad_right(status_bar_, LV_HOR_RES * 0.1, 0);
        lv_display_add_event_cb(display_, rounder_event_cb, LV_EVENT_INVALIDATE_AREA, NULL);
        xiaozhi_screen_ = lv_screen_active();
        watch_ui_ = new WatchUi(host_, width_, height_);
        // Desenha a tela do relógio antes de acender o painel.
        lv_refr_now(display_);
        host_->WatchUiShown();
    }

    // O LcdDisplay só reaplica a fonte do tema na tela ativa (a do relógio). A tela original do
    // xiaozhi continua existindo por trás e ficaria apontando para a fonte antiga, que é liberada
    // quando os assets trocam a fonte (SetTextFont) -> trava ao medir texto. Reaplica nela também.
    virtual void SetTheme(Theme* theme) override {
        LcdDisplay::SetTheme(theme);
        if (xiaozhi_screen_ == nullptr || theme == nullptr) {
            return;
        }
        DisplayLockGuard lock(this);
        auto lvgl_theme = static_cast<LvglTheme*>(theme);
        lv_obj_set_style_text_font(xiaozhi_screen_, lvgl_theme->text_font()->font(), 0);
        lv_obj_set_style_text_color(xiaozhi_screen_, lvgl_theme->text_color(), 0);
        lv_obj_t* active = lv_screen_active();
        if (active != xiaozhi_screen_) {
            lv_obj_set_style_text_color(active, lv_color_white(), 0);
        }
    }

    virtual void SetStatus(const char* status) override {
        LcdDisplay::SetStatus(status);
        if (watch_ui_) {
            DisplayLockGuard lock(this);
            watch_ui_->SetStatus(status);
        }
    }

    virtual bool SetEmotion(const char* emotion) override {
        bool ok = LcdDisplay::SetEmotion(emotion);
        if (watch_ui_) {
            DisplayLockGuard lock(this);
            watch_ui_->SetEmotion(emotion);
        }
        return ok;
    }

    virtual void SetChatMessage(const char* role, const char* content) override {
        LcdDisplay::SetChatMessage(role, content);
        if (watch_ui_) {
            DisplayLockGuard lock(this);
            watch_ui_->SetChatMessage(role, content);
        }
    }

    using LcdDisplay::ShowNotification;
    virtual void ShowNotification(const char* notification, int duration_ms = 3000) override {
        LcdDisplay::ShowNotification(notification, duration_ms);
        if (watch_ui_ && notification && notification[0]) {
            DisplayLockGuard lock(this);
            watch_ui_->ShowToast(notification, duration_ms);
        }
    }

    WatchUi* watch_ui() { return watch_ui_; }

private:
    WatchHost* host_;
    WatchUi* watch_ui_ = nullptr;
    lv_obj_t* xiaozhi_screen_ = nullptr;
};

class CustomBacklight : public Backlight {
public:
    CustomBacklight(esp_lcd_panel_io_handle_t panel_io) : Backlight(), panel_io_(panel_io) {}

    // Reaplica o brilho atual direto no painel (depois de reinicializar).
    void Apply() { SetBrightnessImpl(brightness_); }

    // Brilho na hora, sem a transição do xiaozhi (que roda na tarefa do esp_timer e disputa o
    // LVGL a cada 5 ms). Para o controle deslizante, que já roda dentro do LVGL.
    void SetNow(uint8_t brightness) {
        if (brightness > 100) {
            brightness = 100;
        }
        esp_timer_stop(transition_timer_);
        brightness_ = brightness;
        target_brightness_ = brightness;
        SetBrightnessImpl(brightness);
    }

protected:
    esp_lcd_panel_io_handle_t panel_io_;

    virtual void SetBrightnessImpl(uint8_t brightness) override {
        auto display = Board::GetInstance().GetDisplay();
        DisplayLockGuard lock(display);
        uint8_t data[1] = {((uint8_t)((255 * brightness) / 100))};
        int lcd_cmd = 0x51;
        lcd_cmd &= 0xff;
        lcd_cmd <<= 8;
        lcd_cmd |= LCD_OPCODE_WRITE_CMD << 24;
        esp_lcd_panel_io_tx_param(panel_io_, lcd_cmd, &data, sizeof(data));
    }
};

// ---------------------------------------------------------------------------------------------
// Placa

class WaveshareEsp32s3TouchAMOLED2inch06 : public WifiBoard, public WatchHost {
private:
    i2c_master_bus_handle_t i2c_bus_;
    Pmic* pmic_ = nullptr;
    Pcf85063* rtc_ = nullptr;
    Button boot_button_;
    CustomLcdDisplay* display_ = nullptr;
    CustomBacklight* backlight_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    lv_indev_t* touch_indev_ = nullptr;
    esp_lcd_touch_handle_t touch_ = nullptr;
    std::atomic<int64_t> last_touch_irq_us_{0};
    NetworkEventCallback app_network_cb_;
    // Configuração do Wi-Fi cancelada pelo rosto da Milla: fora do modo de configuração,
    // procurando as redes salvas (WatchCancelWifiConfig).
    std::atomic<bool> wifi_cfg_cancelled_{false};
    int64_t setup_stuck_since_ = 0;
    lv_point_t last_point_ = {0, 0};
    WatchOta* ota_ = nullptr;

    TaskHandle_t standby_task_ = nullptr;
    std::atomic<bool> screen_on_{true};
    std::atomic<bool> touch_flag_{false};
    std::atomic<bool> wake_request_{false};
    bool panel_cut_ = false;
    bool wifi_sleeping_ = false;
    int64_t touch_block_until_us_ = 0;
    int64_t next_rtc_save_us_ = 3LL * 60 * 1000 * 1000;
    esp_timer_handle_t confirm_timer_ = nullptr;
    std::vector<lv_timer_t*> paused_timers_;

    WatchUi* Ui() { return display_ ? display_->watch_ui() : nullptr; }

    void InitializeCodecI2c() {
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
        pmic_ = new Pmic(i2c_bus_, PMIC_I2C_ADDR);
    }

    void InitializeRtc() {
        if (i2c_master_probe(i2c_bus_, RTC_I2C_ADDR, 100) != ESP_OK) {
            ESP_LOGW(TAG, "RTC PCF85063 not found");
            return;
        }
        rtc_ = new Pcf85063(i2c_bus_, RTC_I2C_ADDR);
        struct tm t;
        if (rtc_->Read(t)) {
            struct timeval tv = {.tv_sec = mktime(&t), .tv_usec = 0};
            settimeofday(&tv, nullptr);
            ESP_LOGI(TAG, "Time restored from RTC");
        } else {
            ESP_LOGI(TAG, "RTC has no valid time yet (waiting for network time)");
        }
    }

    // Grava a hora no RTC 3 min depois de ligar (o xiaozhi já pegou a hora do servidor) e depois
    // a cada 6 h.
    void MaybeSaveRtc(int64_t now_us) {
        if (rtc_ == nullptr || now_us < next_rtc_save_us_) {
            return;
        }
        next_rtc_save_us_ = now_us + 6LL * 3600 * 1000 * 1000;
        time_t now = time(nullptr);
        struct tm t;
        localtime_r(&now, &t);
        if (t.tm_year >= 124) {
            rtc_->Write(t);
            ESP_LOGI(TAG, "Network time saved to RTC");
        }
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
            if (!screen_on_) {
                RequestWake();
                return;
            }
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            // No modo de configuração do Wi-Fi o xiaozhi transformaria o clique num teste de
            // gravação, que prende o relógio (ver CheckStuckSetup).
            if (app.GetDeviceState() == kDeviceStateWifiConfiguring) {
                return;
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

        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = EXAMPLE_PIN_NUM_LCD_CS;
        io_config.dc_gpio_num = GPIO_NUM_NC;
        io_config.spi_mode = 0;
        io_config.pclk_hz = 80 * 1000 * 1000;  // o painel aguenta 80 MHz (firmware antigo)
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 32;
        io_config.lcd_param_bits = 8;
        io_config.flags.quad_mode = true;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &panel_io));

        static const sh8601_vendor_config_t vendor_config = {
            .init_cmds = &vendor_specific_init[0],
            .init_cmds_size = sizeof(vendor_specific_init) / sizeof(sh8601_lcd_init_cmd_t),
            .flags = {
                .use_qspi_interface = 1,
            }};

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = EXAMPLE_PIN_NUM_LCD_RST;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        panel_config.vendor_config = (void*)&vendor_config;
        ESP_ERROR_CHECK(esp_lcd_new_panel_sh8601(panel_io, &panel_config, &panel_));
        esp_lcd_panel_set_gap(panel_, 0x16, 0);
        esp_lcd_panel_reset(panel_);
        esp_lcd_panel_init(panel_);
        esp_lcd_panel_invert_color(panel_, false);
        esp_lcd_panel_mirror(panel_, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        esp_lcd_panel_disp_on_off(panel_, true);
        display_ = new CustomLcdDisplay(panel_io, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                        DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X,
                                        DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY, this);
        backlight_ = new CustomBacklight(panel_io);
        // O brilho só é restaurado em WatchUiShown(), depois do primeiro quadro do relógio.
    }

    static void TouchIntIsr(void* arg) {
        auto self = static_cast<WaveshareEsp32s3TouchAMOLED2inch06*>(arg);
        self->touch_flag_ = true;
        self->last_touch_irq_us_ = esp_timer_get_time();
        if (!self->screen_on_) {
            // Em repouso a interrupção é por nível (para acordar do light sleep): desliga até
            // a tela acender, senão ela repete enquanto o dedo estiver encostado.
            gpio_intr_disable(TOUCH_INT_PIN);
        }
        BaseType_t woken = pdFALSE;
        if (self->standby_task_) {
            vTaskNotifyGiveFromISR(self->standby_task_, &woken);
        }
        portYIELD_FROM_ISR(woken);
    }

    static void TouchRead(lv_indev_t* indev, lv_indev_data_t* data) {
        auto self = static_cast<WaveshareEsp32s3TouchAMOLED2inch06*>(lv_indev_get_user_data(indev));
        data->point = self->last_point_;
        data->state = LV_INDEV_STATE_RELEASED;
        // O FT6146 manda pulsos no INT a cada ~10-20 ms enquanto há dedo encostado.
        if (esp_timer_get_time() - self->last_touch_irq_us_ > 80 * 1000) {
            return;
        }
        esp_lcd_touch_point_data_t pt[1] = {};
        uint8_t count = 0;
        if (esp_lcd_touch_read_data(self->touch_) == ESP_OK &&
            esp_lcd_touch_get_data(self->touch_, pt, &count, 1) == ESP_OK && count > 0) {
            self->last_point_.x = pt[0].x;
            self->last_point_.y = pt[0].y;
            data->point = self->last_point_;
            data->state = LV_INDEV_STATE_PRESSED;
        }
    }

    // Reset do toque e detecção do chip: FT6146/FT3168 (0x38) ou CST820B (0x15).
    void InitializeTouch() {
        gpio_config_t rst = {};
        rst.pin_bit_mask = 1ULL << TOUCH_RST_PIN;
        rst.mode = GPIO_MODE_OUTPUT;
        gpio_config(&rst);
        gpio_set_level(TOUCH_RST_PIN, 0);
        vTaskDelay(pdMS_TO_TICKS(10));
        gpio_set_level(TOUCH_RST_PIN, 1);
        vTaskDelay(pdMS_TO_TICKS(60));

        esp_lcd_touch_config_t tp_cfg = {};
        tp_cfg.x_max = DISPLAY_WIDTH - 1;
        tp_cfg.y_max = DISPLAY_HEIGHT - 1;
        tp_cfg.rst_gpio_num = GPIO_NUM_NC;  // já resetado acima
        tp_cfg.int_gpio_num = GPIO_NUM_NC;  // a interrupção é tratada pela placa (TouchIntIsr)
        tp_cfg.levels.reset = 0;
        tp_cfg.levels.interrupt = 0;

        esp_lcd_touch_handle_t tp = nullptr;
        esp_lcd_panel_io_handle_t tp_io = nullptr;
        if (i2c_master_probe(i2c_bus_, ESP_LCD_TOUCH_IO_I2C_FT5x06_ADDRESS, 100) == ESP_OK) {
            ESP_LOGI(TAG, "Detected %s at 0x%02x", "FT6146", ESP_LCD_TOUCH_IO_I2C_FT5x06_ADDRESS);
            esp_lcd_panel_io_i2c_config_t io = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
            io.scl_speed_hz = 400 * 1000;
            ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(i2c_bus_, &io, &tp_io));
            ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_ft5x06(tp_io, &tp_cfg, &tp));
        } else if (i2c_master_probe(i2c_bus_, ESP_LCD_TOUCH_IO_I2C_CST816S_ADDRESS, 100) ==
                   ESP_OK) {
            ESP_LOGI(TAG, "Detected %s at 0x%02x", "CST820B",
                     ESP_LCD_TOUCH_IO_I2C_CST816S_ADDRESS);
            // A macro ESP_LCD_TOUCH_IO_I2C_CST816S_CONFIG() não compila em C++ (ordem dos campos).
            esp_lcd_panel_io_i2c_config_t io = {};
            io.dev_addr = ESP_LCD_TOUCH_IO_I2C_CST816S_ADDRESS;
            io.control_phase_bytes = 1;
            io.dc_bit_offset = 0;
            io.lcd_cmd_bits = 8;
            io.lcd_param_bits = 0;
            io.flags.disable_control_phase = 1;
            io.scl_speed_hz = 400 * 1000;
            ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(i2c_bus_, &io, &tp_io));
            ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_cst816s(tp_io, &tp_cfg, &tp));
        } else {
            ESP_LOGW(TAG, "No FT6146 or CST820B touch controller found");
            return;
        }

        // Entrada de toque própria: o chip não responde no I2C quando ninguém está tocando, então
        // só lê depois de um pulso no pino INT (o lvgl_port leria sem parar e encheria o log de
        // erros, além de gastar bateria).
        touch_ = tp;
        if (lvgl_port_lock(0)) {
            touch_indev_ = lv_indev_create();
            lv_indev_set_type(touch_indev_, LV_INDEV_TYPE_POINTER);
            lv_indev_set_read_cb(touch_indev_, TouchRead);
            lv_indev_set_user_data(touch_indev_, this);
            lv_indev_set_display(touch_indev_, lv_display_get_default());
            lvgl_port_unlock();
        }

        gpio_config_t intr = {};
        intr.pin_bit_mask = 1ULL << TOUCH_INT_PIN;
        intr.mode = GPIO_MODE_INPUT;
        intr.pull_up_en = GPIO_PULLUP_ENABLE;
        intr.intr_type = GPIO_INTR_NEGEDGE;
        gpio_config(&intr);
        esp_err_t err = gpio_install_isr_service(0);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG, "gpio_install_isr_service failed: %s", esp_err_to_name(err));
        }
        gpio_isr_handler_add(TOUCH_INT_PIN, TouchIntIsr, this);
        ESP_LOGI(TAG, "Touch panel initialized successfully");
    }

    void InitializeTools() {
        auto& mcp_server = McpServer::GetInstance();
        mcp_server.AddTool("self.system.reconfigure_wifi",
            "End this conversation and enter WiFi configuration mode.\n"
            "**CAUTION** You must ask the user to confirm this action.",
            PropertyList(), [this](const PropertyList& properties) -> ReturnValue {
                EnterWifiConfigMode();
                return true;
            });

        mcp_server.AddTool("self.watch.timer.start",
            "Start the watch countdown timer (shown on the watch's Timer page; it rings and "
            "lights the screen when it ends). Use for requests like 'timer de 10 minutos'.",
            PropertyList({Property("seconds", kPropertyTypeInteger, 1, 99 * 60 + 59)}),
            [this](const PropertyList& properties) -> ReturnValue {
                auto ui = Ui();
                return ui != nullptr && ui->TimerStart(properties["seconds"].value<int>());
            });

        mcp_server.AddTool("self.watch.timer.cancel",
            "Cancel the watch countdown timer and stop its alarm if it is ringing.",
            PropertyList(), [this](const PropertyList& properties) -> ReturnValue {
                auto ui = Ui();
                if (ui) {
                    ui->TimerCancel();
                }
                return ui != nullptr;
            });

        mcp_server.AddTool("self.watch.stopwatch.control",
            "Control the watch stopwatch. action: 'start', 'pause' or 'reset'.",
            PropertyList({Property("action", kPropertyTypeString)}),
            [this](const PropertyList& properties) -> ToolResult {
                auto ui = Ui();
                if (ui == nullptr) {
                    return false;
                }
                if (!ui->StopwatchControl(properties["action"].value<std::string>())) {
                    return std::unexpected(std::string("action must be start, pause or reset"));
                }
                return true;
            });

        mcp_server.AddTool("self.watch.timer.get_status",
            "Get the remaining countdown seconds (-1 = no timer) and the stopwatch seconds.",
            PropertyList(), [this](const PropertyList& properties) -> ReturnValue {
                auto ui = Ui();
                int timer = ui ? ui->TimerRemainingSeconds() : -1;
                int sw = ui ? ui->StopwatchSeconds() : 0;
                return std::string("{\"timer_remaining_seconds\":") + std::to_string(timer) +
                       ",\"stopwatch_seconds\":" + std::to_string(sw) + "}";
            });

        mcp_server.AddTool("self.watch.weather.set_city",
            "Set the city and coordinates (decimal strings, e.g. '-22.9068', '-43.1729') for the "
            "watch's Clima (weather) app and refresh the forecast.",
            PropertyList({Property("city", kPropertyTypeString),
                          Property("latitude", kPropertyTypeString),
                          Property("longitude", kPropertyTypeString)}),
            [this](const PropertyList& properties) -> ToolResult {
                auto ui = Ui();
                if (ui == nullptr) {
                    return false;
                }
                std::string city = properties["city"].value<std::string>();
                std::string lat_s = properties["latitude"].value<std::string>();
                std::string lon_s = properties["longitude"].value<std::string>();
                char* end_lat = nullptr;
                char* end_lon = nullptr;
                double lat = std::strtod(lat_s.c_str(), &end_lat);
                double lon = std::strtod(lon_s.c_str(), &end_lon);
                if (city.empty() || end_lat == lat_s.c_str() || end_lon == lon_s.c_str() ||
                    lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) {
                    return std::unexpected(std::string("invalid city or coordinates"));
                }
                ui->SetWeatherLocation(city, lat, lon);
                return true;
            });
    }

    // -----------------------------------------------------------------------------------------
    // Energia: tela apagada + light sleep automático (Wi-Fi continua conectado)

    void ConfigureActivePm() {
        esp_pm_config_t pm_config = {};
        pm_config.max_freq_mhz = 240;
        pm_config.min_freq_mhz = 240;
        pm_config.light_sleep_enable = false;
        esp_err_t err = esp_pm_configure(&pm_config);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_pm_configure (active) failed: %s", esp_err_to_name(err));
        }
    }

    void ConfigureStandbyPm() {
        esp_pm_config_t pm_config = {};
        pm_config.max_freq_mhz = 240;
        pm_config.min_freq_mhz = 40;  // tela apagada: CPU desce até o cristal (40 MHz)
        pm_config.light_sleep_enable = true;
        esp_err_t err = esp_pm_configure(&pm_config);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_pm_configure (standby) failed: %s", esp_err_to_name(err));
        }
    }

    void RequestWake() {
        wake_request_ = true;
        if (standby_task_) {
            xTaskNotifyGive(standby_task_);
        }
    }

    // Configuração do Wi-Fi cancelada e o relógio só procurando as redes salvas: para a tela e o
    // botão de ligar, vale como repouso.
    bool SearchingWifi(DeviceState state) {
        return state == kDeviceStateWifiConfiguring && wifi_cfg_cancelled_ &&
               !WifiManager::GetInstance().IsConfigMode();
    }

    bool KeepAwake(DeviceState state) {
        if (state != kDeviceStateIdle && !SearchingWifi(state)) {
            return true;
        }
        auto ui = Ui();
        if (ui && (ui->IsOtaScreenOpen() || ui->IsAlarmRinging())) {
            return true;
        }
        if (ota_ && ota_->IsRunning()) {
            return true;
        }
        if (ui && ui->UsbAwake() && pmic_->IsVbusPresent()) {
            return true;
        }
        return false;
    }

    // Pausa cada timer do LVGL que estiver rodando (e lembra quais), para nada acordar a CPU
    // com a tela apagada.
    void PauseLvglTimers() {
        paused_timers_.clear();
        if (!lvgl_port_lock(1000)) {
            return;
        }
        for (lv_timer_t* t = lv_timer_get_next(nullptr); t != nullptr; t = lv_timer_get_next(t)) {
            if (!lv_timer_get_paused(t)) {
                lv_timer_pause(t);
                paused_timers_.push_back(t);
            }
        }
        lvgl_port_unlock();
    }

    // Chamar com o LVGL travado. Só retoma timers que ainda existem (algum pode ter sido apagado
    // enquanto a tela estava desligada).
    void ResumeLvglTimers() {
        for (lv_timer_t* t = lv_timer_get_next(nullptr); t != nullptr; t = lv_timer_get_next(t)) {
            if (std::find(paused_timers_.begin(), paused_timers_.end(), t) != paused_timers_.end()) {
                lv_timer_resume(t);
            }
        }
        paused_timers_.clear();
    }

    void ScreenOff(const char* reason) {
        ESP_LOGI(TAG, "Display OFF (%s)", reason);
        PauseLvglTimers();
        lvgl_port_stop();
        // Espera o último envio de imagem terminar antes de pôr o painel para dormir.
        if (lvgl_port_lock(1000)) {
            lvgl_port_unlock();
        }
        vTaskDelay(pdMS_TO_TICKS(30));
        esp_lcd_panel_disp_on_off(panel_, false);
        esp_lcd_panel_disp_sleep(panel_, true);
        screen_on_ = false;
        touch_flag_.store(false);  // descarta toque residual durante o apagamento

        gpio_wakeup_enable(TOUCH_INT_PIN, GPIO_INTR_LOW_LEVEL);
        esp_sleep_enable_gpio_wakeup();
        SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        ConfigureStandbyPm();
        ESP_LOGI(TAG, "Light Sleep standby active (audio/LVGL paused, Wi-Fi low power)");
    }

    void CutPanelPower() {
        pmic_->SetPanelPower(false);
        panel_cut_ = true;
        ESP_LOGI(TAG, "Panel supply OFF (ALDO2)");
    }

    void SleepWifi() {
        wifi_sleeping_ = true;
        esp_timer_stop(connect_timer_);
        WifiManager::GetInstance().StopStation();
        ESP_LOGI(TAG, "Wi-Fi OFF after standby (power save)");
    }

    void WakeWifi() {
        if (!wifi_sleeping_) {
            return;
        }
        wifi_sleeping_ = false;
        Application::GetInstance().Schedule([]() {
            auto& wifi = WifiManager::GetInstance();
            if (!wifi.IsConfigMode() && !SsidManager::GetInstance().GetSsidList().empty()) {
                wifi.StartStation();
            }
        });
        ESP_LOGI(TAG, "Wi-Fi ON (resuming station)");
    }

    void ScreenOn() {
        ConfigureActivePm();
        SetPowerSaveLevel(PowerSaveLevel::BALANCED);
        WakeWifi();
        gpio_wakeup_disable(TOUCH_INT_PIN);
        gpio_set_intr_type(TOUCH_INT_PIN, GPIO_INTR_NEGEDGE);
        gpio_intr_enable(TOUCH_INT_PIN);

        if (panel_cut_) {
            pmic_->SetPanelPower(true);
            vTaskDelay(pdMS_TO_TICKS(20));
            esp_lcd_panel_reset(panel_);
            esp_lcd_panel_init(panel_);
            esp_lcd_panel_invert_color(panel_, false);
            esp_lcd_panel_mirror(panel_, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
            panel_cut_ = false;
            ESP_LOGI(TAG, "Panel supply ON, panel re-initialized");
        } else {
            esp_lcd_panel_disp_sleep(panel_, false);
        }
        esp_lcd_panel_disp_on_off(panel_, true);

        if (touch_indev_ && lvgl_port_lock(1000)) {
            lv_indev_enable(touch_indev_, false);
            lvgl_port_unlock();
        }
        touch_block_until_us_ = esp_timer_get_time() + kTouchBlockUs;

        lvgl_port_resume();
        if (lvgl_port_lock(1000)) {
            ResumeLvglTimers();
            if (auto ui = Ui()) {
                ui->OnScreenOn();
            }
            lv_obj_invalidate(lv_screen_active());
            lv_refr_now(nullptr);
            lv_display_trigger_activity(nullptr);
            lvgl_port_unlock();
        }
        backlight_->Apply();
        screen_on_ = true;
        ESP_LOGI(TAG, "Display ON");
    }

    // Durante a configuração do Wi-Fi, o teste de áudio e as atualizações a tela fica acesa.
    bool PowerKeyBlocked(DeviceState state) {
        if (SearchingWifi(state)) {
            return false;
        }
        switch (state) {
            case kDeviceStateStarting:
            case kDeviceStateWifiConfiguring:
            case kDeviceStateAudioTesting:
            case kDeviceStateUpgrading:
                return true;
            default:
                break;
        }
        auto ui = Ui();
        return (ota_ && ota_->IsRunning()) || (ui && ui->IsOtaScreenOpen());
    }

    static bool InConversation(DeviceState state) {
        return state == kDeviceStateConnecting || state == kDeviceStateListening ||
               state == kDeviceStateSpeaking || state == kDeviceStateNotifying;
    }

    // Um passo para levar a Milla de volta ao repouso (chamado uma vez por estado).
    void EndConversationStep(DeviceState state) {
        auto& app = Application::GetInstance();
        switch (state) {
            case kDeviceStateSpeaking:
                app.AbortSpeaking(kAbortReasonNone);  // depois ela passa a ouvir
                break;
            case kDeviceStateListening:
                app.ToggleChatState();  // fecha o canal de áudio -> repouso
                break;
            case kDeviceStateNotifying:
                app.StopListening();  // para o aviso -> repouso
                break;
            default:  // conectando: espera virar "ouvindo"
                break;
        }
    }

    // Destrava a configuração do Wi-Fi. Se a pessoa toca na Milla durante a configuração, o
    // xiaozhi liga um teste de gravação; se o Wi-Fi conecta nesse meio-tempo, ele ignora a conexão
    // e fica preso para sempre em "configurando Wi-Fi" (Milla não responde, botão de ligar e tela
    // apagada bloqueados). Se o relógio está conectado e fora do modo de configuração há 3 s mas
    // continua nesses estados, encerra o teste (sem tocar a gravação) e repete o aviso de conexão.
    void CheckStuckSetup(DeviceState state, int64_t now) {
        if (state != kDeviceStateWifiConfiguring && state != kDeviceStateAudioTesting) {
            wifi_cfg_cancelled_ = false;  // conectou (ou saiu da configuração de outro jeito)
        }
        auto& wifi = WifiManager::GetInstance();
        bool stuck = (state == kDeviceStateWifiConfiguring || state == kDeviceStateAudioTesting) &&
                     app_network_cb_ && !wifi.IsConfigMode() && wifi.IsConnected();
        if (!stuck) {
            setup_stuck_since_ = 0;
            return;
        }
        if (setup_stuck_since_ == 0) {
            setup_stuck_since_ = now;
            return;
        }
        if (now - setup_stuck_since_ < kSetupStuckUs) {
            return;
        }
        setup_stuck_since_ = 0;  // se não resolver, tenta de novo daqui a 3 s
        ESP_LOGW(TAG, "Wi-Fi connected but still in setup state %d: resuming", (int)state);
        auto cb = app_network_cb_;
        Application::GetInstance().Schedule([cb]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateAudioTesting) {
                app.GetAudioService().EnableAudioTesting(false);
                app.GetAudioService().ResetDecoder();
                app.SetDeviceState(kDeviceStateWifiConfiguring);
            }
            if (app.GetDeviceState() == kDeviceStateWifiConfiguring) {
                cb(NetworkEvent::Connected, WifiManager::GetInstance().GetSsid());
            }
        });
    }

    static void StandbyTaskEntry(void* arg) {
        static_cast<WaveshareEsp32s3TouchAMOLED2inch06*>(arg)->StandbyLoop();
    }

    void StandbyLoop() {
        int64_t last_activity = esp_timer_get_time();
        int64_t off_since = 0;
        int64_t power_off_deadline = 0;  // != 0: o power pediu para apagar a tela
        DeviceState power_action_state = kDeviceStateUnknown;
        DeviceState last_state = kDeviceStateUnknown;
        auto& app = Application::GetInstance();

        while (true) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(screen_on_ ? 150 : 1000));
            bool touch = touch_flag_.exchange(false);
            bool wake = wake_request_.exchange(false);
            bool power_key = pmic_->PowerKeyShortPressed();
            int64_t now = esp_timer_get_time();
            DeviceState state = app.GetDeviceState();
            bool state_changed = state != last_state;
            last_state = state;
            MaybeSaveRtc(now);
            CheckStuckSetup(state, now);

            if (screen_on_) {
                if (touch_block_until_us_ != 0 && now > touch_block_until_us_) {
                    touch_block_until_us_ = 0;
                    if (touch_indev_ && lvgl_port_lock(100)) {
                        lv_indev_reset(touch_indev_, nullptr);
                        lv_indev_enable(touch_indev_, true);
                        lvgl_port_unlock();
                    }
                }
                if (power_key) {
                    ESP_LOGI(TAG, "Power button click (state %d)", (int)state);
                    if (PowerKeyBlocked(state)) {
                        ESP_LOGI(TAG, "Power button ignored (setup/update in progress)");
                    } else {
                        auto ui = Ui();
                        if (ui && ui->IsAlarmRinging()) {
                            ui->TimerCancel();
                        }
                        power_off_deadline = now + kPowerOffWaitUs;
                        power_action_state = kDeviceStateUnknown;
                    }
                }
                // Clique no power: apaga a tela. Se a Milla estiver numa conversa, encerra a
                // conversa primeiro (com o áudio rodando não dá para entrar em light sleep) e apaga
                // assim que ela voltar ao repouso, ou depois de kPowerOffWaitUs de qualquer jeito.
                if (power_off_deadline != 0) {
                    if (!InConversation(state) || now > power_off_deadline) {
                        power_off_deadline = 0;
                        ScreenOff("power button");
                        off_since = esp_timer_get_time();
                        continue;
                    }
                    if (state != power_action_state) {
                        power_action_state = state;
                        EndConversationStep(state);
                    }
                }
                if (touch || wake || power_key || state_changed || KeepAwake(state)) {
                    last_activity = now;
                }
                if (lvgl_port_lock(50)) {
                    int64_t inactive_us = (int64_t)lv_display_get_inactive_time(nullptr) * 1000;
                    lvgl_port_unlock();
                    if (now - inactive_us > last_activity) {
                        last_activity = now - inactive_us;
                    }
                }
                auto ui = Ui();
                int off_s = ui ? ui->ScreenOffSeconds() : 30;
                if (off_s > 0 && now - last_activity > (int64_t)off_s * 1000000) {
                    ScreenOff("inactivity");
                    off_since = esp_timer_get_time();
                }
            } else {
                power_off_deadline = 0;
                bool milla_woke = state_changed && state != kDeviceStateIdle;
                if (touch || wake || power_key || milla_woke) {
                    ScreenOn();
                    last_activity = esp_timer_get_time();
                    continue;
                }
                if (!panel_cut_ && kPanelPowerCutUs > 0 && now - off_since > kPanelPowerCutUs) {
                    CutPanelPower();
                }
                if (wifi_sleeping_) {
                    if (pmic_->IsVbusPresent()) {
                        WakeWifi();
                    }
                } else if (!pmic_->IsVbusPresent() && state == kDeviceStateIdle &&
                           !WifiManager::GetInstance().IsConfigMode()) {
                    auto ui = Ui();
                    int wifi_min = ui ? ui->WifiSleepMinutes() : 5;
                    if (wifi_min > 0 && now - off_since > (int64_t)wifi_min * 60LL * 1000000LL) {
                        SleepWifi();
                    }
                }
            }
        }
    }

    void StartStandbyTask() {
        ConfigureActivePm();
        xTaskCreate(StandbyTaskEntry, "watch_standby", 4096, this, 3, &standby_task_);

        // Imagem nova (OTA) só é confirmada depois de 1 minuto funcionando.
        esp_timer_create_args_t args = {};
        args.callback = [](void*) {
            const esp_partition_t* running = esp_ota_get_running_partition();
            esp_ota_img_states_t st;
            if (esp_ota_get_state_partition(running, &st) == ESP_OK &&
                st == ESP_OTA_IMG_PENDING_VERIFY) {
                esp_ota_mark_app_valid_cancel_rollback();
                ESP_LOGI(TAG, "New firmware confirmed after 1 minute of normal operation");
            }
        };
        args.name = "ota_confirm";
        if (esp_timer_create(&args, &confirm_timer_) == ESP_OK) {
            esp_timer_start_once(confirm_timer_, 60LL * 1000 * 1000);
        }
    }

public:
    WaveshareEsp32s3TouchAMOLED2inch06()
        : boot_button_(BOOT_BUTTON_GPIO, false, 0, 0, true) {
        InitializeCodecI2c();
        InitializeAxp2101();
        InitializeRtc();
        InitializeSpi();
        InitializeSH8601Display();
        InitializeTouch();
        InitializeButtons();
        InitializeTools();
        ota_ = new WatchOta(
            [this](int percent) {
                if (auto ui = Ui()) {
                    ui->OtaProgress(percent);
                }
            },
            [this](bool ok, const char* message) {
                if (auto ui = Ui()) {
                    ui->OtaFinished(ok, message);
                }
            });
        StartStandbyTask();
    }

    virtual AudioCodec* GetAudioCodec() override {
        static BoxAudioCodec audio_codec(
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

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual Backlight* GetBacklight() override {
        return backlight_;
    }

    virtual bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
        charging = pmic_->IsCharging();
        discharging = pmic_->IsDischarging();
        level = pmic_->GetBatteryLevel();
        return true;
    }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        WifiBoard::SetPowerSaveLevel(level);
    }

    // Guarda o aviso de rede do xiaozhi para poder repetir o "Wi-Fi conectado" (CheckStuckSetup).
    virtual void SetNetworkEventCallback(NetworkEventCallback callback) override {
        app_network_cb_ = callback;
        WifiBoard::SetNetworkEventCallback(std::move(callback));
    }

    // ---- WatchHost ----
    void WatchUiShown() override { backlight_->RestoreBrightness(); }
    void WatchWakeScreen() override { RequestWake(); }
    void WatchSettingsChanged() override { RequestWake(); }
    void WatchPowerOff() override { pmic_->PowerOff(); }
    void WatchEnterWifiConfig() override {
        wifi_sleeping_ = false;
        Application::GetInstance().Schedule([this]() {
            // Configuração cancelada antes (ainda procurando redes): o xiaozhi não reabre o modo a
            // partir desse estado, então reabre direto.
            if (Application::GetInstance().GetDeviceState() == kDeviceStateWifiConfiguring &&
                !WifiManager::GetInstance().IsConfigMode()) {
                wifi_cfg_cancelled_ = false;
                esp_timer_stop(connect_timer_);
                WifiManager::GetInstance().StopStation();
                StartWifiConfigMode();
                return;
            }
            EnterWifiConfigMode();
        });
    }
    void WatchCancelWifiConfig() override {
        wifi_cfg_cancelled_ = true;  // já, para a interface mostrar "procurando"
        Application::GetInstance().Schedule([this]() {
            auto& wifi = WifiManager::GetInstance();
            if (Application::GetInstance().GetDeviceState() != kDeviceStateWifiConfiguring ||
                !wifi.IsConfigMode() || SsidManager::GetInstance().GetSsidList().empty()) {
                wifi_cfg_cancelled_ = false;
                return;
            }
            ESP_LOGI(TAG, "Wi-Fi setup cancelled: searching saved networks");
            // Fechar o ponto de acesso faz o WifiBoard tentar as redes salvas (TryWifiConnect), que
            // liga um timer de 60 s para voltar ao modo de configuração. Sem esse timer a busca
            // continua sozinha (com intervalos crescentes) até achar uma rede.
            wifi.StopConfigAp();
            esp_timer_stop(connect_timer_);
            RequestWake();
        });
    }
    bool WatchWifiConfigCancelled() override { return wifi_cfg_cancelled_; }
    bool WatchBattery(int& level, bool& charging) override {
        level = pmic_->GetBatteryLevel();
        charging = pmic_->IsCharging();
        return true;
    }
    int WatchGetBrightness() override { return backlight_->brightness(); }
    void WatchSetBrightness(int percent, bool save) override {
        backlight_->SetNow((uint8_t)percent);
        if (save) {
            Settings settings("display", true);
            settings.SetInt("brightness", percent);
        }
    }
    int WatchGetVolume() override { return GetAudioCodec()->output_volume(); }
    void WatchSetVolume(int percent) override { GetAudioCodec()->SetOutputVolume(percent); }
    bool WatchStartOta(std::string& ip, int& code) override { return ota_->Start(ip, code); }
    bool WatchStopOta() override { return ota_->Stop(); }
};

DECLARE_BOARD(WaveshareEsp32s3TouchAMOLED2inch06);
