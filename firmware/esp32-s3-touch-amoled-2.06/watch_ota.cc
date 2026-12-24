#include "watch_ota.h"

#include <esp_app_desc.h>
#include <esp_app_format.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_ota_ops.h>
#include <esp_random.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#define TAG "WatchOta"

namespace {

constexpr size_t kChunk = 4096;
constexpr size_t kMinImage = 64 * 1024;
constexpr size_t kDescOffset = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);

esp_err_t Reply(httpd_req_t* req, const char* status, const char* text) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, text);
}

void RebootSoon() {
    static esp_timer_handle_t timer = nullptr;
    if (timer == nullptr) {
        esp_timer_create_args_t args = {};
        args.callback = [](void*) { esp_restart(); };
        args.name = "ota_reboot";
        esp_timer_create(&args, &timer);
    }
    esp_timer_start_once(timer, 1500 * 1000);
}

}  // namespace

WatchOta::WatchOta(ProgressCallback on_progress, FinishedCallback on_finished)
    : on_progress_(std::move(on_progress)), on_finished_(std::move(on_finished)) {}

WatchOta::~WatchOta() {
    Stop();
}

bool WatchOta::Start(std::string& ip, int& code) {
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info = {};
    if (netif == nullptr || esp_netif_get_ip_info(netif, &info) != ESP_OK || info.ip.addr == 0) {
        return false;
    }
    char ip_str[16];
    snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&info.ip));
    ip = ip_str;

    if (server_ == nullptr) {
        httpd_config_t config = HTTPD_DEFAULT_CONFIG();
        config.server_port = kPort;
        config.ctrl_port = 32790;
        config.stack_size = 6144;
        config.recv_wait_timeout = 20;
        config.send_wait_timeout = 20;
        config.max_open_sockets = 2;
        config.lru_purge_enable = true;
        if (httpd_start(&server_, &config) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to start update server");
            server_ = nullptr;
            return false;
        }
        httpd_uri_t update = {};
        update.uri = "/update";
        update.method = HTTP_POST;
        update.handler = HandleUpdate;
        update.user_ctx = this;
        httpd_register_uri_handler(server_, &update);

        httpd_uri_t info_uri = {};
        info_uri.uri = "/";
        info_uri.method = HTTP_GET;
        info_uri.handler = HandleInfo;
        info_uri.user_ctx = this;
        httpd_register_uri_handler(server_, &info_uri);
    }

    int next_code = 1000 + (int)(esp_random() % 9000);
    code_.store(next_code);
    code = next_code;
    ESP_LOGI(TAG, "Update server on %s:%d", ip_str, kPort);
    return true;
}

bool WatchOta::Stop() {
    if (busy_.load()) {
        return false;
    }
    if (server_ != nullptr) {
        httpd_stop(server_);
        server_ = nullptr;
        ESP_LOGI(TAG, "Update server stopped");
    }
    return true;
}

esp_err_t WatchOta::HandleInfo(httpd_req_t* req) {
    return Reply(req, "200 OK", "Relogio pronto para atualizar: POST /update");
}

esp_err_t WatchOta::HandleUpdate(httpd_req_t* req) {
    auto self = static_cast<WatchOta*>(req->user_ctx);
    if (self->busy_.exchange(true)) {
        return Reply(req, "409 Conflict", "Atualizacao ja em andamento");
    }
    esp_err_t ret = self->Receive(req);
    self->busy_ = false;
    return ret;
}

esp_err_t WatchOta::Receive(httpd_req_t* req) {
    char header[12] = {};
    char expected[8] = {};
    snprintf(expected, sizeof(expected), "%04d", code_.load());
    if (httpd_req_get_hdr_value_str(req, "X-Codigo", header, sizeof(header)) != ESP_OK ||
        strcmp(header, expected) != 0) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        return Reply(req, "403 Forbidden", "Codigo errado: use o codigo mostrado no relogio");
    }

    const esp_partition_t* part = esp_ota_get_next_update_partition(nullptr);
    size_t total = req->content_len;
    if (part == nullptr || total < kMinImage || total > part->size) {
        return Reply(req, "400 Bad Request", "Tamanho invalido (use build/xiaozhi.bin)");
    }

    std::unique_ptr<uint8_t, decltype(&std::free)> buf(
        static_cast<uint8_t*>(std::malloc(kChunk)), &std::free);
    if (!buf) {
        return Reply(req, "500 Internal Server Error", "Sem memória");
    }

    ESP_LOGI(TAG, "Receiving %s %s (%u bytes)", "firmware", part->label, (unsigned)total);
    if (on_progress_) {
        on_progress_(0);
    }

    auto fail = [&](const char* msg, esp_ota_handle_t* handle) {
        ESP_LOGW(TAG, "Update failed: %s", msg);
        if (handle) {
            esp_ota_abort(*handle);
        }
        if (on_finished_) {
            on_finished_(false, msg);
        }
        return Reply(req, "400 Bad Request", msg);
    };

    // Lê o primeiro bloco inteiro para conferir se é um firmware deste projeto.
    size_t received = 0;
    size_t first = total < kChunk ? total : kChunk;
    int timeouts = 0;
    while (received < first) {
        int n = httpd_req_recv(req, (char*)buf.get() + received, first - received);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) {
            continue;
        }
        if (n <= 0) {
            return fail("Conexão interrompida", nullptr);
        }
        received += n;
    }
    if (buf.get()[0] != ESP_IMAGE_HEADER_MAGIC) {
        return fail("Não é um firmware ESP32", nullptr);
    }
    esp_app_desc_t desc;
    memcpy(&desc, buf.get() + kDescOffset, sizeof(desc));
    if (desc.magic_word != ESP_APP_DESC_MAGIC_WORD ||
        strncmp(desc.project_name, esp_app_get_description()->project_name,
                sizeof(desc.project_name)) != 0) {
        return fail("Firmware de outro projeto", nullptr);
    }

    esp_ota_handle_t handle = 0;
    if (esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &handle) != ESP_OK) {
        return fail("Falha ao preparar a flash", nullptr);
    }
    if (esp_ota_write(handle, buf.get(), received) != ESP_OK) {
        return fail("Erro ao gravar a flash", &handle);
    }

    int last_percent = -1;
    timeouts = 0;
    while (received < total) {
        size_t want = total - received < kChunk ? total - received : kChunk;
        int n = httpd_req_recv(req, (char*)buf.get(), want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) {
            continue;
        }
        if (n <= 0) {
            return fail("Conexão interrompida", &handle);
        }
        timeouts = 0;
        if (esp_ota_write(handle, buf.get(), n) != ESP_OK) {
            return fail("Erro ao gravar a flash", &handle);
        }
        received += n;
        int percent = (int)(received * 100 / total);
        if (percent != last_percent) {
            last_percent = percent;
            if (on_progress_) {
                on_progress_(percent);
            }
        }
    }

    esp_err_t err = esp_ota_end(handle);
    if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
        return fail("Firmware corrompido", nullptr);
    } else if (err != ESP_OK) {
        return fail("Falha ao finalizar", nullptr);
    }
    if (esp_ota_set_boot_partition(part) != ESP_OK) {
        return fail("Falha ao ativar o firmware", nullptr);
    }

    ESP_LOGI(TAG, "Update written to %s, rebooting", part->label);
    if (on_finished_) {
        on_finished_(true, "");
    }
    Reply(req, "200 OK", "OK: firmware gravado, o relogio vai reiniciar");
    RebootSoon();
    return ESP_OK;
}
