#ifndef XIAOFEI_WIFI_SETUP_UI_H
#define XIAOFEI_WIFI_SETUP_UI_H

#include <lvgl.h>

#include <atomic>
#include <string>
#include <vector>

class Display;

// Touch samples are produced by the board's I2C touch task. WifiSetupUI only
// consumes them while its page is visible; the normal gesture layer keeps
// handling everything else.
struct WifiTouchState {
    std::atomic<bool> down{false};
    std::atomic<int> x{0};
    std::atomic<int> y{0};
};

// On-board Wi-Fi provisioning page. Lets the user pick a nearby Wi-Fi network,
// type the password on an on-screen keyboard and keep several saved networks
// in NVS. Saved networks are picked up by WifiStation's normal scan loop, so
// the device reconnects automatically at home, school or a phone hotspot.
class WifiSetupUI {
public:
    WifiSetupUI(Display* display, WifiTouchState* touch);
    ~WifiSetupUI();

    void Show();
    void Hide();
    bool IsActive() const { return active_.load(); }

    // Temporary hooks used by the local workbench page while bringing the UI
    // up on hardware: synthesize a tap, inspect state, grab a JPEG snapshot.
    void DebugTap(int x, int y);
    void DebugSetPassword(const std::string& value);
    std::string DebugState() const;
    bool DebugSnapshot(std::string& jpeg, int quality, lv_obj_t* target_override = nullptr);

private:
    enum class Page {
        kScan,
        kPassword,
        kConnecting,
        kResult,
        kSaved,
    };

    struct Network {
        std::string ssid;
        int rssi = 0;
        int channel = 0;
        bool encrypted = false;
        bool saved = false;
    };

    struct SavedNetwork {
        std::string ssid;
        std::string password;
    };

    // Printable keys use kKeyChar and KeyDef::ch. The special actions are
    // encoded as negative values in the button user data.
    enum class KeyAction {
        kChar,
        kShift,
        kBackspace,
        kSpace,
        kSymbols,
        kLetters,
    };

    struct KeyDef {
        const char* label;
        int width;
        KeyAction action;
        char ch;
    };

    static void TouchRead(lv_indev_t* indev, lv_indev_data_t* data);
    static void OnBack(lv_event_t* event);
    static void OnRight(lv_event_t* event);
    static void OnRow(lv_event_t* event);
    static void OnDelete(lv_event_t* event);
    static void OnKey(lv_event_t* event);
    static void OnAction(lv_event_t* event);
    static void OnTick(lv_timer_t* timer);

    static WifiSetupUI* FromEvent(lv_event_t* event) {
        return static_cast<WifiSetupUI*>(lv_event_get_user_data(event));
    }

    // The display lock must be held by the caller (it is recursive, so nested
    // guards are safe as well).
    void Rebuild();
    void BuildScanPage();
    void BuildPasswordPage();
    void BuildConnectingPage();
    void BuildResultPage();
    void BuildSavedPage();
    void BuildHeader(bool show_back, const char* title, const char* right_label,
                     uint32_t right_color);
    void BuildKeyboard(int top);
    void BuildKeyboardRows();
    void RebuildKeyboard();

    void StartScan();
    void ScanWorker();
    void SuspendStationForScan();
    void ResumeStation();
    void OnScanDone(std::vector<Network> networks, bool ok);
    void SelectNetwork(int index);
    void SubmitPassword();
    void ConnectTo(const std::string& ssid, const std::string& password, int channel);
    void ConnectWorker();
    void RollbackFailedCredentials();
    void ConnectSaved(int index);
    void DeleteSaved(int index);
    void RefreshSaved();
    void HandleKey(int code);
    void ToggleShift();
    void SetKeyboardPage(bool symbols);
    void AppendChar(char c);
    void Backspace();
    void UpdatePasswordLabel();
    void UpdateScanStatus();
    void HandleAction(int code);

    void ReadTouch(lv_indev_data_t* data);
    void Tick();

    lv_obj_t* MakeLabel(lv_obj_t* parent, const char* text, uint32_t color);
    lv_obj_t* MakeIcon(lv_obj_t* parent, const char* symbol, uint32_t color);
    lv_obj_t* MakeTextButton(lv_obj_t* parent, const char* text, int x, int y, int w, int h,
                             uint32_t bg);
    lv_obj_t* MakeIconButton(lv_obj_t* parent, const char* symbol, int x, int y, int w, int h,
                             uint32_t bg);

    Display* display_;
    WifiTouchState* touch_;
    lv_indev_t* indev_ = nullptr;
    lv_timer_t* tick_timer_ = nullptr;
    lv_obj_t* overlay_ = nullptr;

    std::atomic<bool> active_{false};
    Page page_ = Page::kScan;

    std::vector<Network> networks_;
    std::vector<SavedNetwork> saved_;
    bool scanning_ = false;
    bool scan_ok_ = true;
    bool station_suspended_ = false;
    int auto_scan_retries_ = 0;
    int64_t rescan_at_us_ = 0;

    std::string pending_ssid_;
    std::string pending_password_;
    std::string pending_previous_password_;
    bool pending_had_saved_ = false;
    bool pending_station_restarted_ = false;
    int pending_channel_ = 0;

    std::string password_;
    std::string password_ssid_;
    std::string password_hint_;
    std::string password_error_;
    int password_channel_ = 0;
    bool show_password_ = false;
    bool shift_ = false;
    bool symbols_page_ = false;

    int64_t connect_start_us_ = 0;
    bool result_ok_ = false;
    std::string result_ssid_;
    std::string result_detail_;
    int64_t result_shown_us_ = 0;

    lv_obj_t* subtitle_label_ = nullptr;
    lv_obj_t* pwd_label_ = nullptr;
    lv_obj_t* dots_label_ = nullptr;
    lv_obj_t* kb_container_ = nullptr;
    int kb_top_ = 0;

    const lv_font_t* text_font_ = nullptr;
    const lv_font_t* icon_font_ = nullptr;

    int64_t last_status_us_ = 0;

    std::atomic<bool> debug_tap_pending_{false};
    std::atomic<bool> debug_down_{false};
    std::atomic<int> debug_tap_x_{0};
    std::atomic<int> debug_tap_y_{0};
    int last_x_ = 0;
    int last_y_ = 0;
    int touch_start_x_ = 0;
    int touch_start_y_ = 0;
    bool touch_latch_ = false;
};

#endif  // XIAOFEI_WIFI_SETUP_UI_H
