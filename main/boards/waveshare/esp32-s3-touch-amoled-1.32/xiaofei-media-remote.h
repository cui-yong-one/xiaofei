#pragma once

#include <atomic>
#include <mutex>

// BLE HID consumer keys. The phone plays the audio; Xiaofei sends controls.
class XiaofeiMediaRemote {
public:
    enum class Key : int { PlayPause = 1, Next, Previous, VolumeUp, VolumeDown };

    static XiaofeiMediaRemote& GetInstance();
    void Init();
    void RequestStart();
    void PauseForVoice();
    void Send(Key key);
    bool IsReady() const { return ready_.load(); }
    bool IsConnected() const { return connected_.load(); }
    void SetConnected(bool value);

private:
    XiaofeiMediaRemote() = default;
    static void Worker(void* arg);
    bool Start();
    void Stop();
    void SendNow(Key key);

    std::atomic<bool> wanted_{false};
    std::atomic<bool> ready_{false};
    std::atomic<bool> connected_{false};
    std::atomic<int> pending_{0};
    bool worker_started_ = false;
    std::mutex mutex_;
    void* hid_device_ = nullptr;
};
