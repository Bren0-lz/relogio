// Atualização do firmware pela rede local, sem cabo.
//
// No relógio: Configurações -> "Atualizar pelo Wi-Fi" liga um servidor HTTP e mostra IP e código.
// No PC: atualizar_wifi.ps1 manda build\xiaozhi.bin com POST /update e o cabeçalho X-Codigo.
// A imagem vai para a outra partição OTA; o bootloader volta para a anterior se a nova não for
// confirmada (o board confirma depois de 1 minuto funcionando).
#pragma once

#include <esp_http_server.h>

#include <atomic>
#include <functional>
#include <string>

class WatchOta {
public:
    using ProgressCallback = std::function<void(int percent)>;
    using FinishedCallback = std::function<void(bool ok, const char* message)>;

    static constexpr int kPort = 8080;

    WatchOta(ProgressCallback on_progress, FinishedCallback on_finished);
    ~WatchOta();

    // Liga o servidor e sorteia um código novo. false se não há IP.
    bool Start(std::string& ip, int& code);
    // Para o servidor. Retorna false se houver uma atualização em andamento.
    bool Stop();
    bool IsRunning() const { return server_ != nullptr; }
    bool IsBusy() const { return busy_.load(); }

private:
    httpd_handle_t server_ = nullptr;
    std::atomic<int> code_{0};
    std::atomic<bool> busy_{false};
    ProgressCallback on_progress_;
    FinishedCallback on_finished_;

    static esp_err_t HandleUpdate(httpd_req_t* req);
    static esp_err_t HandleInfo(httpd_req_t* req);
    esp_err_t Receive(httpd_req_t* req);
};
