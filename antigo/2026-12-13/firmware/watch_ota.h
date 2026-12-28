#pragma once

#include <esp_http_server.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

// Firmware update over the local Wi-Fi, started from the watch's Settings page.
//
// While active, the watch listens on http://<watch IP>:8080/update and accepts a
// POST of build/xiaozhi.bin carrying the 4-digit code shown on screen in the
// "X-Codigo" header (see atualizar_wifi.ps1). The image is checked (ESP image
// magic, same project name, size, checksum) before it is marked bootable; the
// watch then reboots into it. Only the app is updated; assets still need USB.
class WatchOta {
public:
    enum State {
        kOff = 0,
        kWaiting,    // server up, waiting for the PC
        kReceiving,  // writing the new image
        kDone,       // image accepted, rebooting
        kError,      // last attempt failed (server still up, can retry)
    };

    static constexpr int kPort = 8080;

    static WatchOta& GetInstance() {
        static WatchOta instance;
        return instance;
    }

    bool Start();
    void Stop();

    State state() const { return static_cast<State>(state_.load()); }
    bool IsActive() const { return state() != kOff; }
    int progress() const { return progress_.load(); }
    int code() const { return code_; }
    std::string ip() const;
    std::string error() const;

private:
    WatchOta() = default;

    static esp_err_t RootHandler(httpd_req_t* req);
    static esp_err_t UploadHandler(httpd_req_t* req);
    esp_err_t HandleUpload(httpd_req_t* req);
    void Fail(const char* message);

    httpd_handle_t server_ = nullptr;
    std::atomic<int> state_{kOff};
    std::atomic<int> progress_{0};
    int code_ = 0;
    mutable std::mutex mutex_;
    std::string error_;
};
