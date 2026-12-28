#include "watch_ota.h"

#include "board.h"

#include <esp_app_desc.h>
#include <esp_image_format.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_ota_ops.h>
#include <esp_random.h>
#include <esp_system.h>
#include <esp_timer.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#define TAG "WatchOta"

namespace {
constexpr size_t kChunk = 4096;
// The app description sits right after the image header and first segment header.
constexpr size_t kAppDescOffset = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
}  // namespace

bool WatchOta::Start() {
    if (server_ != nullptr) {
        return true;
    }
    code_ = 1000 + static_cast<int>(esp_random() % 9000);
    progress_ = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        error_.clear();
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = kPort;
    config.ctrl_port = 32790;
    config.stack_size = 8192;
    config.recv_wait_timeout = 15;
    config.send_wait_timeout = 15;
    config.max_uri_handlers = 4;
    config.lru_purge_enable = true;
    if (httpd_start(&server_, &config) != ESP_OK) {
        server_ = nullptr;
        ESP_LOGE(TAG, "Failed to start update server");
        return false;
    }

    httpd_uri_t root = {};
    root.uri = "/";
    root.method = HTTP_GET;
    root.handler = RootHandler;
    root.user_ctx = this;
    httpd_register_uri_handler(server_, &root);

    httpd_uri_t update = {};
    update.uri = "/update";
    update.method = HTTP_POST;
    update.handler = UploadHandler;
    update.user_ctx = this;
    httpd_register_uri_handler(server_, &update);

    // Faster transfer: keep the radio out of modem sleep while the server is up.
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    state_ = kWaiting;
    ESP_LOGI(TAG, "Update server on %s:%d", ip().c_str(), kPort);
    return true;
}

void WatchOta::Stop() {
    if (state() == kReceiving || state() == kDone) {
        return;  // never interrupt a write in progress or the final reboot
    }
    if (server_ == nullptr && state() == kOff) {
        return;
    }
    if (server_ != nullptr) {
        httpd_stop(server_);
        server_ = nullptr;
    }
    state_ = kOff;
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    ESP_LOGI(TAG, "Update server stopped");
}

std::string WatchOta::ip() const {
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info = {};
    if (netif == nullptr || esp_netif_get_ip_info(netif, &info) != ESP_OK || info.ip.addr == 0) {
        return "";
    }
    char buf[16];
    snprintf(buf, sizeof(buf), IPSTR, IP2STR(&info.ip));
    return buf;
}

std::string WatchOta::error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return error_;
}

void WatchOta::Fail(const char* message) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        error_ = message;
    }
    state_ = kError;
    ESP_LOGW(TAG, "Update failed: %s", message);
}

esp_err_t WatchOta::RootHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, "Relogio pronto para atualizar: POST /update\n");
}

esp_err_t WatchOta::UploadHandler(httpd_req_t* req) {
    return static_cast<WatchOta*>(req->user_ctx)->HandleUpload(req);
}

esp_err_t WatchOta::HandleUpload(httpd_req_t* req) {
    char code_hdr[8] = {};
    if (httpd_req_get_hdr_value_str(req, "X-Codigo", code_hdr, sizeof(code_hdr)) != ESP_OK ||
        atoi(code_hdr) != code_) {
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_sendstr(req, "Codigo errado: use o codigo mostrado no relogio\n");
    }
    if (state() == kReceiving || state() == kDone) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "Atualizacao ja em andamento\n");
    }

    const esp_partition_t* part = esp_ota_get_next_update_partition(nullptr);
    size_t total = req->content_len;
    if (part == nullptr || total < kAppDescOffset + sizeof(esp_app_desc_t) || total > part->size) {
        Fail("Arquivo de tamanho inválido");
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "Tamanho invalido (use build/xiaozhi.bin)\n");
    }

    char* buf = static_cast<char*>(malloc(kChunk));
    if (buf == nullptr) {
        Fail("Sem memória");
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    state_ = kReceiving;
    progress_ = 0;
    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    const char* failure = (err == ESP_OK) ? nullptr : "Falha ao preparar a flash";

    size_t received = 0;
    bool checked = false;
    while (failure == nullptr && received < total) {
        // Fill a whole chunk (the first one must hold the app description).
        size_t want = total - received < kChunk ? total - received : kChunk;
        size_t filled = 0;
        while (filled < want) {
            int n = httpd_req_recv(req, buf + filled, want - filled);
            if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            if (n <= 0) {
                failure = "Conexão interrompida";
                break;
            }
            filled += n;
        }
        if (failure != nullptr) {
            break;
        }

        if (!checked) {
            const auto* header = reinterpret_cast<const esp_image_header_t*>(buf);
            const auto* desc = reinterpret_cast<const esp_app_desc_t*>(buf + kAppDescOffset);
            const esp_app_desc_t* running = esp_app_get_description();
            if (header->magic != ESP_IMAGE_HEADER_MAGIC || desc->magic_word != ESP_APP_DESC_MAGIC_WORD) {
                failure = "Não é um firmware ESP32";
                break;
            }
            if (strncmp(desc->project_name, running->project_name, sizeof(desc->project_name)) != 0) {
                failure = "Firmware de outro projeto";
                break;
            }
            ESP_LOGI(TAG, "Receiving %s %s (%u bytes)", desc->project_name, desc->version,
                     static_cast<unsigned>(total));
            checked = true;
        }

        if (esp_ota_write(handle, buf, filled) != ESP_OK) {
            failure = "Erro ao gravar a flash";
            break;
        }
        received += filled;
        progress_ = static_cast<int>(received * 100 / total);
    }
    free(buf);

    if (failure == nullptr) {
        err = esp_ota_end(handle);
        handle = 0;
        if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
            failure = "Firmware corrompido";
        } else if (err != ESP_OK) {
            failure = "Falha ao finalizar";
        } else if (esp_ota_set_boot_partition(part) != ESP_OK) {
            failure = "Falha ao ativar o firmware";
        }
    }
    if (handle != 0) {
        esp_ota_abort(handle);
    }

    if (failure != nullptr) {
        Fail(failure);
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, failure);
        return ESP_OK;
    }

    progress_ = 100;
    state_ = kDone;
    httpd_resp_sendstr(req, "OK: firmware gravado, o relogio vai reiniciar\n");
    ESP_LOGI(TAG, "Update written to %s, rebooting", part->label);

    // Reboot shortly after the response is sent.
    static esp_timer_handle_t reboot_timer = nullptr;
    if (reboot_timer == nullptr) {
        esp_timer_create_args_t args = {};
        args.callback = [](void*) { esp_restart(); };
        args.name = "ota_reboot";
        esp_timer_create(&args, &reboot_timer);
    }
    esp_timer_start_once(reboot_timer, 1500 * 1000);
    return ESP_OK;
}
