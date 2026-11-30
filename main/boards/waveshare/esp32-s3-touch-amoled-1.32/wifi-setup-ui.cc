#include "wifi-setup-ui.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <esp_err.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"
#include "display/lcd_display.h"
#include "jpg/image_to_jpeg.h"
#include "material_symbols.h"
#include "ssid_manager.h"
#include "wifi_board.h"
#include "wifi_manager.h"
#include "wifi_station.h"

// Use the firmware's built-in fonts instead of the runtime theme font: the
// theme font object is replaced when new assets are applied, which would leave
// labels created on this page pointing at a freed font.
LV_FONT_DECLARE(BUILTIN_TEXT_FONT);
LV_FONT_DECLARE(BUILTIN_ICON_FONT);
LV_FONT_DECLARE(font_material_symbols_30_4);

#ifdef CONFIG_USE_ESP_BLUFI_WIFI_PROVISIONING
#include "blufi.h"
#endif

#define TAG "WifiSetupUI"

namespace {

constexpr int kScreenW = 466;
constexpr int kScreenH = 466;
constexpr int kPadX = 20;
constexpr int kContentW = kScreenW - 2 * kPadX;

constexpr uint32_t kColorBg = 0x000000;
constexpr uint32_t kColorPanel = 0x151a24;
constexpr uint32_t kColorPanelPressed = 0x2a3142;
constexpr uint32_t kColorText = 0xffffff;
constexpr uint32_t kColorMuted = 0x9aa3b5;
constexpr uint32_t kColorDim = 0x6b7280;
constexpr uint32_t kColorAccent = 0xb2c2ff;
constexpr uint32_t kColorAccentBg = 0x2f6df6;
constexpr uint32_t kColorDanger = 0xff7b7b;
constexpr uint32_t kColorSuccess = 0x7ee787;

constexpr int kRowH = 62;
constexpr int kRowGap = 6;
constexpr int kMaxNetworks = 18;
constexpr int64_t kConnectTimeoutUs = 30LL * 1000 * 1000;
constexpr int64_t kSuccessHoldUs = 2600LL * 1000;

constexpr int kKeyShift = -1;
constexpr int kKeyBackspace = -2;
constexpr int kKeySpace = -3;
constexpr int kKeySymbols = -4;
constexpr int kKeyLetters = -5;

struct LetterRow {
    const char* chars;
    int count;
    int width;
};

constexpr LetterRow kLetterRows[] = {
    {"1234567890", 10, 39},
    {"qwertyuiop", 10, 39},
    {"asdfghjkl", 9, 43},
    {"zxcvbnm", 7, 40},
};

constexpr LetterRow kSymbolRows[] = {
    {"1234567890", 10, 39},
    {"!@#$%^&*()", 10, 39},
    {"-_=+[]{};:", 10, 39},
    {",.<>/?\\|~'", 10, 39},
};

bool IsAscii(const char* text) {
    if (text == nullptr) return true;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p; ++p) {
        if (*p >= 0x80) return false;
    }
    return true;
}

}  // namespace

WifiSetupUI::WifiSetupUI(Display* display, WifiTouchState* touch)
    : display_(display), touch_(touch) {
    indev_ = lv_indev_create();
    if (indev_ != nullptr) {
        lv_indev_set_type(indev_, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev_, &WifiSetupUI::TouchRead);
        lv_indev_set_user_data(indev_, this);
    }
    tick_timer_ = lv_timer_create(&WifiSetupUI::OnTick, 200, this);
}

WifiSetupUI::~WifiSetupUI() {
    if (tick_timer_ != nullptr) {
        lv_timer_delete(tick_timer_);
        tick_timer_ = nullptr;
    }
    if (indev_ != nullptr) {
        lv_indev_delete(indev_);
        indev_ = nullptr;
    }
}

void WifiSetupUI::Show() {
    DisplayLockGuard lock(display_);
    if (!lock) return;

    if (overlay_ == nullptr) {
        overlay_ = lv_obj_create(lv_layer_top());
        lv_obj_remove_flag(overlay_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(overlay_, kScreenW, kScreenH);
        lv_obj_center(overlay_);
        lv_obj_set_style_bg_color(overlay_, lv_color_hex(kColorBg), 0);
        lv_obj_set_style_bg_opa(overlay_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(overlay_, 0, 0);
        lv_obj_set_style_radius(overlay_, 0, 0);
        lv_obj_set_style_pad_all(overlay_, 0, 0);
        lv_obj_set_style_text_color(overlay_, lv_color_hex(kColorText), 0);
    }

    const bool was_active = active_.exchange(true);
    lv_obj_remove_flag(overlay_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(overlay_);

    if (!was_active) {
        page_ = Page::kScan;
        networks_.clear();
        scanning_ = false;
        scan_ok_ = true;
        station_suspended_ = false;
        auto_scan_retries_ = 0;
        rescan_at_us_ = 0;
        password_.clear();
        password_error_.clear();
        RefreshSaved();
        Rebuild();
        ESP_LOGI(TAG, "Wi-Fi setup opened");
        StartScan();
    } else {
        Rebuild();
    }
}

void WifiSetupUI::Hide() {
    DisplayLockGuard lock(display_);
    if (!active_.exchange(false)) return;
    if (overlay_ != nullptr) {
        lv_obj_add_flag(overlay_, LV_OBJ_FLAG_HIDDEN);
    }
    scanning_ = false;
    ESP_LOGI(TAG, "Wi-Fi setup closed");
    ResumeStation();
}

// ---------------------------------------------------------------------------
// Widget helpers
// ---------------------------------------------------------------------------

lv_obj_t* WifiSetupUI::MakeLabel(lv_obj_t* parent, const char* text, uint32_t color) {
    lv_obj_t* label = lv_label_create(parent);
    lv_label_set_text(label, text != nullptr ? text : "");
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_obj_set_style_text_font(label, text_font_, 0);
    return label;
}

lv_obj_t* WifiSetupUI::MakeIcon(lv_obj_t* parent, const char* symbol, uint32_t color) {
    lv_obj_t* label = lv_label_create(parent);
    lv_label_set_text(label, symbol);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_obj_set_style_text_font(label, icon_font_, 0);
    return label;
}

lv_obj_t* WifiSetupUI::MakeTextButton(lv_obj_t* parent, const char* text, int x, int y, int w,
                                      int h, uint32_t bg) {
    lv_obj_t* button = lv_button_create(parent);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_size(button, w, h);
    lv_obj_set_style_bg_color(button, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(kColorPanelPressed), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(button, 14, 0);
    lv_obj_set_style_border_width(button, 0, 0);
    lv_obj_set_style_shadow_width(button, 0, 0);
    lv_obj_set_style_pad_all(button, 0, 0);
    lv_obj_t* label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label, lv_color_hex(kColorText), 0);
    lv_obj_set_style_text_font(label, IsAscii(text) ? &lv_font_montserrat_14 : text_font_, 0);
    lv_obj_center(label);
    return button;
}

lv_obj_t* WifiSetupUI::MakeIconButton(lv_obj_t* parent, const char* symbol, int x, int y, int w,
                                      int h, uint32_t bg) {
    lv_obj_t* button = lv_button_create(parent);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_size(button, w, h);
    lv_obj_set_style_bg_color(button, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(kColorPanelPressed), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(button, 14, 0);
    lv_obj_set_style_border_width(button, 0, 0);
    lv_obj_set_style_shadow_width(button, 0, 0);
    lv_obj_set_style_pad_all(button, 0, 0);
    lv_obj_t* label = MakeIcon(button, symbol, kColorText);
    lv_obj_center(label);
    return button;
}

// ---------------------------------------------------------------------------
// Page building
// ---------------------------------------------------------------------------

void WifiSetupUI::Rebuild() {
    if (overlay_ == nullptr) return;
    text_font_ = &BUILTIN_TEXT_FONT;
    icon_font_ = &BUILTIN_ICON_FONT;
    lv_obj_set_style_text_font(overlay_, text_font_, 0);
    lv_obj_set_style_text_color(overlay_, lv_color_hex(kColorText), 0);
    lv_obj_clean(overlay_);

    subtitle_label_ = nullptr;
    pwd_label_ = nullptr;
    dots_label_ = nullptr;
    kb_container_ = nullptr;

    switch (page_) {
        case Page::kScan:
            BuildScanPage();
            break;
        case Page::kPassword:
            BuildPasswordPage();
            break;
        case Page::kConnecting:
            BuildConnectingPage();
            break;
        case Page::kResult:
            BuildResultPage();
            break;
        case Page::kSaved:
            BuildSavedPage();
            break;
    }
}

void WifiSetupUI::BuildHeader(bool show_back, const char* title, const char* right_label,
                              uint32_t right_color) {
    if (show_back) {
        lv_obj_t* back =
            MakeIconButton(overlay_, MATERIAL_SYMBOLS_ARROW_BACK, 18, 16, 52, 52, kColorPanel);
        lv_obj_add_event_cb(back, &WifiSetupUI::OnBack, LV_EVENT_CLICKED, this);
    }
    lv_obj_t* title_label = MakeLabel(overlay_, title, kColorText);
    lv_obj_align(title_label, LV_ALIGN_TOP_MID, 0, 28);
    if (right_label != nullptr && right_label[0] != '\0') {
        lv_obj_t* right =
            MakeTextButton(overlay_, right_label, kScreenW - 18 - 88, 16, 88, 52, right_color);
        lv_obj_add_event_cb(right, &WifiSetupUI::OnRight, LV_EVENT_CLICKED, this);
    }
}

void WifiSetupUI::BuildScanPage() {
    page_ = Page::kScan;
    BuildHeader(true, "Wi-Fi", nullptr, 0);

    subtitle_label_ = MakeLabel(overlay_, "", kColorMuted);
    lv_obj_set_width(subtitle_label_, kContentW);
    lv_obj_set_style_text_align(subtitle_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(subtitle_label_, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(subtitle_label_, LV_ALIGN_TOP_MID, 0, 76);
    UpdateScanStatus();

    RefreshSaved();
    for (auto& network : networks_) {
        network.saved = false;
        for (const auto& saved : saved_) {
            if (saved.ssid == network.ssid) {
                network.saved = true;
                break;
            }
        }
    }

    lv_obj_t* list = lv_obj_create(overlay_);
    lv_obj_remove_style_all(list);
    lv_obj_set_pos(list, kPadX, 108);
    lv_obj_set_size(list, kContentW, 274);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);

    if (scanning_) {
        lv_obj_t* label = MakeLabel(list, "Scanning for Wi-Fi...", kColorDim);
        lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);
    } else if (!scan_ok_) {
        lv_obj_t* label = MakeLabel(list, "Scan failed\nTap Rescan below", kColorMuted);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);
    } else if (networks_.empty()) {
        lv_obj_t* label = MakeLabel(list, "No networks found\nMove closer and rescan", kColorMuted);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);
    } else {
        const std::string connected = WifiManager::GetInstance().GetSsid();
        for (int i = 0; i < static_cast<int>(networks_.size()); ++i) {
            const Network& network = networks_[i];
            lv_obj_t* row = lv_button_create(list);
            lv_obj_set_pos(row, 0, i * (kRowH + kRowGap));
            lv_obj_set_size(row, kContentW, kRowH);
            lv_obj_set_style_bg_color(row, lv_color_hex(kColorPanel), 0);
            lv_obj_set_style_bg_color(row, lv_color_hex(kColorPanelPressed), LV_STATE_PRESSED);
            lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(row, 15, 0);
            lv_obj_set_style_border_width(row, 0, 0);
            lv_obj_set_style_shadow_width(row, 0, 0);
            lv_obj_set_style_pad_all(row, 0, 0);
            lv_obj_set_user_data(row, reinterpret_cast<void*>(static_cast<intptr_t>(i + 1)));
            lv_obj_add_event_cb(row, &WifiSetupUI::OnRow, LV_EVENT_CLICKED, this);

            const bool is_current = !connected.empty() && connected == network.ssid;
            lv_obj_t* name = MakeLabel(row, network.ssid.c_str(),
                                       is_current ? kColorAccent : kColorText);
            lv_obj_set_width(name, 280);
            lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
            lv_obj_align(name, LV_ALIGN_LEFT_MID, 16, 0);

            const uint32_t icon_color = is_current ? kColorAccent : kColorMuted;
            const char* signal = network.rssi >= -60 ? MATERIAL_SYMBOLS_WIFI
                                : network.rssi >= -72 ? MATERIAL_SYMBOLS_WIFI_2_BAR
                                                      : MATERIAL_SYMBOLS_WIFI_1_BAR;
            lv_obj_t* signal_icon = MakeIcon(row, signal, icon_color);
            lv_obj_align(signal_icon, LV_ALIGN_RIGHT_MID, -18, 0);
            if (network.encrypted) {
                lv_obj_t* lock = MakeIcon(row, MATERIAL_SYMBOLS_LOCK, kColorDim);
                lv_obj_align(lock, LV_ALIGN_RIGHT_MID, -60, 0);
            }
            if (network.saved) {
                lv_obj_t* saved = MakeIcon(row, MATERIAL_SYMBOLS_CHECK, kColorAccent);
                lv_obj_align(saved, LV_ALIGN_RIGHT_MID, -96, 0);
            }
        }
    }

    char saved_text[48];
    snprintf(saved_text, sizeof(saved_text), "Saved (%d)", static_cast<int>(saved_.size()));
    lv_obj_t* saved_btn = MakeTextButton(overlay_, saved_text, 89, 388, 138, 44, kColorPanel);
    lv_obj_set_user_data(saved_btn, reinterpret_cast<void*>(static_cast<intptr_t>(2)));
    lv_obj_add_event_cb(saved_btn, &WifiSetupUI::OnAction, LV_EVENT_CLICKED, this);

    lv_obj_t* rescan_btn = MakeTextButton(overlay_, "Rescan", 239, 388, 138, 44, kColorPanel);
    lv_obj_set_user_data(rescan_btn, reinterpret_cast<void*>(static_cast<intptr_t>(3)));
    lv_obj_add_event_cb(rescan_btn, &WifiSetupUI::OnAction, LV_EVENT_CLICKED, this);
}

void WifiSetupUI::BuildPasswordPage() {
    page_ = Page::kPassword;
    BuildHeader(true, "Password", "Connect", kColorAccentBg);

    std::string title = "Connect: " + password_ssid_;
    subtitle_label_ = MakeLabel(overlay_, title.c_str(), kColorMuted);
    lv_obj_set_width(subtitle_label_, kContentW);
    lv_label_set_long_mode(subtitle_label_, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(subtitle_label_, LV_ALIGN_TOP_MID, 0, 78);

    lv_obj_t* box = lv_obj_create(overlay_);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(box, kPadX, 108);
    lv_obj_set_size(box, kContentW, 58);
    lv_obj_set_style_bg_color(box, lv_color_hex(kColorPanel), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 14, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);

    pwd_label_ = MakeLabel(box, "", kColorDim);
    lv_obj_set_width(pwd_label_, 300);
    lv_label_set_long_mode(pwd_label_, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(pwd_label_, LV_ALIGN_LEFT_MID, 16, 0);
    UpdatePasswordLabel();

    lv_obj_t* toggle = MakeTextButton(box, show_password_ ? "Hide" : "Show", kContentW - 84 - 8, 8,
                                      84, 42, kColorPanelPressed);
    lv_obj_set_user_data(toggle, reinterpret_cast<void*>(static_cast<intptr_t>(1)));
    lv_obj_add_event_cb(toggle, &WifiSetupUI::OnAction, LV_EVENT_CLICKED, this);

    const char* hint = password_error_.empty() ? password_hint_.c_str() : password_error_.c_str();
    if (hint[0] != '\0') {
        lv_obj_t* hint_label = MakeLabel(overlay_, hint,
                                         password_error_.empty() ? kColorDim : kColorDanger);
        lv_obj_set_width(hint_label, kContentW);
        lv_obj_set_style_text_align(hint_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(hint_label, LV_ALIGN_TOP_MID, 0, 172);
    }

    BuildKeyboard(200);
}

void WifiSetupUI::BuildKeyboard(int top) {
    kb_top_ = top;
    kb_container_ = lv_obj_create(overlay_);
    lv_obj_remove_style_all(kb_container_);
    lv_obj_set_pos(kb_container_, 0, top);
    lv_obj_set_size(kb_container_, kScreenW, kScreenH - top);
    BuildKeyboardRows();
}

void WifiSetupUI::BuildKeyboardRows() {
    if (kb_container_ == nullptr) return;

    const LetterRow* rows = symbols_page_ ? kSymbolRows : kLetterRows;
    for (int r = 0; r < 4; ++r) {
        const LetterRow& row = rows[r];
        const int y = r * 44;
        int total = 0;
        for (int i = 0; i < row.count; ++i) {
            total += row.width;
        }
        total += (row.count - 1) * 4;
        int x = (kScreenW - total) / 2;
        for (int i = 0; i < row.count; ++i) {
            lv_obj_t* button = lv_button_create(kb_container_);
            lv_obj_set_pos(button, x, y);
            lv_obj_set_size(button, row.width, 40);
            lv_obj_set_style_bg_color(button, lv_color_hex(kColorPanel), 0);
            lv_obj_set_style_bg_color(button, lv_color_hex(kColorPanelPressed), LV_STATE_PRESSED);
            lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(button, 10, 0);
            lv_obj_set_style_border_width(button, 0, 0);
            lv_obj_set_style_shadow_width(button, 0, 0);
            lv_obj_set_style_pad_all(button, 0, 0);

            char base = row.chars[i];
            char shown = base;
            if (!symbols_page_ && std::isalpha(static_cast<unsigned char>(base))) {
                shown = shift_ ? static_cast<char>(std::toupper(static_cast<unsigned char>(base)))
                               : base;
            }
            char text[2] = {shown, '\0'};
            lv_obj_t* label = MakeLabel(button, text, kColorText);
            lv_obj_set_style_text_font(label, &lv_font_montserrat_14, 0);
            lv_obj_center(label);
            lv_obj_set_user_data(button, reinterpret_cast<void*>(static_cast<intptr_t>(base)));
            lv_obj_add_event_cb(button, &WifiSetupUI::OnKey, LV_EVENT_CLICKED, this);
            x += row.width + 4;
        }
    }

    const int bottom_y = 4 * 44;
    const KeyDef shift_key_lower = {"ABC", 56, KeyAction::kShift, 0};
    const KeyDef shift_key_upper = {"abc", 56, KeyAction::kShift, 0};
    const KeyDef backspace_key = {"Del", 62, KeyAction::kBackspace, 0};
    const KeyDef space_key = {"Space", 116, KeyAction::kSpace, 0};
    const KeyDef symbols_key = {"Sym", 62, KeyAction::kSymbols, 0};
    const KeyDef letters_key = {"ABC", 62, KeyAction::kLetters, 0};
    std::vector<KeyDef> bottom;
    if (!symbols_page_) {
        bottom.push_back(shift_ ? shift_key_upper : shift_key_lower);
        bottom.push_back(space_key);
        bottom.push_back(symbols_key);
        bottom.push_back(backspace_key);
    } else {
        bottom.push_back(letters_key);
        bottom.push_back(space_key);
        bottom.push_back(backspace_key);
    }

    int total = 0;
    for (const auto& key : bottom) total += key.width;
    total += (static_cast<int>(bottom.size()) - 1) * 4;
    int x = (kScreenW - total) / 2;
    for (const auto& key : bottom) {
        lv_obj_t* button = lv_button_create(kb_container_);
        lv_obj_set_pos(button, x, bottom_y);
        lv_obj_set_size(button, key.width, 40);
        lv_obj_set_style_bg_color(button, lv_color_hex(kColorPanel), 0);
        lv_obj_set_style_bg_color(button, lv_color_hex(kColorPanelPressed), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(button, 10, 0);
        lv_obj_set_style_border_width(button, 0, 0);
        lv_obj_set_style_shadow_width(button, 0, 0);
        lv_obj_set_style_pad_all(button, 0, 0);
        lv_obj_t* label = MakeLabel(button, key.label, kColorText);
        lv_obj_set_style_text_font(label,
                                   IsAscii(key.label) ? &lv_font_montserrat_14 : text_font_, 0);
        lv_obj_center(label);
        int code = 0;
        switch (key.action) {
            case KeyAction::kShift:
                code = kKeyShift;
                break;
            case KeyAction::kBackspace:
                code = kKeyBackspace;
                break;
            case KeyAction::kSpace:
                code = kKeySpace;
                break;
            case KeyAction::kSymbols:
                code = kKeySymbols;
                break;
            case KeyAction::kLetters:
                code = kKeyLetters;
                break;
            default:
                break;
        }
        lv_obj_set_user_data(button, reinterpret_cast<void*>(static_cast<intptr_t>(code)));
        lv_obj_add_event_cb(button, &WifiSetupUI::OnKey, LV_EVENT_CLICKED, this);
        x += key.width + 4;
    }
}

void WifiSetupUI::RebuildKeyboard() {
    if (kb_container_ == nullptr) return;
    lv_obj_clean(kb_container_);
    BuildKeyboardRows();
}

void WifiSetupUI::BuildConnectingPage() {
    page_ = Page::kConnecting;
    BuildHeader(true, "Connecting", nullptr, 0);

    lv_obj_t* ssid = MakeLabel(overlay_, pending_ssid_.c_str(), kColorText);
    lv_obj_set_width(ssid, kContentW);
    lv_obj_set_style_text_align(ssid, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(ssid, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(ssid, LV_ALIGN_TOP_MID, 0, 150);

    dots_label_ = MakeLabel(overlay_, "Connecting...", kColorAccent);
    lv_obj_align(dots_label_, LV_ALIGN_TOP_MID, 0, 210);

    lv_obj_t* hint =
        MakeLabel(overlay_, "This can take a few seconds\nSaved networks are tried automatically", kColorDim);
    lv_obj_set_width(hint, 400);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 270);

    lv_obj_t* close = MakeTextButton(overlay_, "Close", kScreenW / 2 - 90, 360, 180, 50, kColorPanel);
    lv_obj_set_user_data(close, reinterpret_cast<void*>(static_cast<intptr_t>(4)));
    lv_obj_add_event_cb(close, &WifiSetupUI::OnAction, LV_EVENT_CLICKED, this);
}

void WifiSetupUI::BuildResultPage() {
    page_ = Page::kResult;
    BuildHeader(true, result_ok_ ? "Connected" : "Failed", nullptr, 0);

    const lv_font_t* large_icon = &font_material_symbols_30_4;
    lv_obj_t* icon = lv_label_create(overlay_);
    lv_label_set_text(icon,
                      result_ok_ ? MATERIAL_SYMBOLS_CHECK_CIRCLE : MATERIAL_SYMBOLS_WARNING);
    lv_obj_set_style_text_color(icon, lv_color_hex(result_ok_ ? kColorSuccess : kColorDanger), 0);
    lv_obj_set_style_text_font(icon, large_icon, 0);
    lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 120);

    lv_obj_t* ssid = MakeLabel(overlay_, result_ssid_.c_str(), kColorText);
    lv_obj_set_width(ssid, kContentW);
    lv_obj_set_style_text_align(ssid, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(ssid, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(ssid, LV_ALIGN_TOP_MID, 0, 200);

    const char* detail =
        result_detail_.empty()
            ? (result_ok_ ? "Saved for next boot" : "Check password or signal and retry")
            : result_detail_.c_str();
    lv_obj_t* detail_label = MakeLabel(overlay_, detail, kColorMuted);
    lv_obj_set_width(detail_label, 400);
    lv_obj_set_style_text_align(detail_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(detail_label, LV_ALIGN_TOP_MID, 0, 260);

    if (result_ok_) {
        lv_obj_t* done =
            MakeTextButton(overlay_, "Done", kScreenW / 2 - 90, 340, 180, 50, kColorAccentBg);
        lv_obj_set_user_data(done, reinterpret_cast<void*>(static_cast<intptr_t>(4)));
        lv_obj_add_event_cb(done, &WifiSetupUI::OnAction, LV_EVENT_CLICKED, this);
    } else {
        lv_obj_t* retry =
            MakeTextButton(overlay_, "Retry", kScreenW / 2 - 170, 340, 150, 50, kColorPanel);
        lv_obj_set_user_data(retry, reinterpret_cast<void*>(static_cast<intptr_t>(5)));
        lv_obj_add_event_cb(retry, &WifiSetupUI::OnAction, LV_EVENT_CLICKED, this);
        lv_obj_t* back =
            MakeTextButton(overlay_, "Back", kScreenW / 2 + 20, 340, 150, 50, kColorPanel);
        lv_obj_set_user_data(back, reinterpret_cast<void*>(static_cast<intptr_t>(6)));
        lv_obj_add_event_cb(back, &WifiSetupUI::OnAction, LV_EVENT_CLICKED, this);
    }
}

void WifiSetupUI::BuildSavedPage() {
    page_ = Page::kSaved;
    RefreshSaved();
    BuildHeader(true, "Saved networks", nullptr, 0);

    lv_obj_t* hint = MakeLabel(overlay_, "Tap a network to connect, tap the icon to delete", kColorMuted);
    lv_obj_set_width(hint, kContentW);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 78);

    lv_obj_t* list = lv_obj_create(overlay_);
    lv_obj_remove_style_all(list);
    lv_obj_set_pos(list, kPadX, 108);
    lv_obj_set_size(list, kContentW, 300);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);

    if (saved_.empty()) {
        lv_obj_t* label = MakeLabel(list, "No saved networks yet", kColorDim);
        lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);
        return;
    }

    const std::string connected = WifiManager::GetInstance().GetSsid();
    for (int i = 0; i < static_cast<int>(saved_.size()); ++i) {
        lv_obj_t* row = lv_button_create(list);
        lv_obj_set_pos(row, 0, i * (kRowH + kRowGap));
        lv_obj_set_size(row, kContentW, kRowH);
        lv_obj_set_style_bg_color(row, lv_color_hex(kColorPanel), 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(kColorPanelPressed), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(row, 15, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_user_data(row, reinterpret_cast<void*>(static_cast<intptr_t>(i + 1)));
        lv_obj_add_event_cb(row, &WifiSetupUI::OnRow, LV_EVENT_CLICKED, this);

        const bool is_current = !connected.empty() && connected == saved_[i].ssid;
        lv_obj_t* name =
            MakeLabel(row, saved_[i].ssid.c_str(), is_current ? kColorAccent : kColorText);
        lv_obj_set_width(name, 300);
        lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 16, 0);
        if (is_current) {
            lv_obj_t* check = MakeIcon(row, MATERIAL_SYMBOLS_CHECK_CIRCLE, kColorAccent);
            lv_obj_align(check, LV_ALIGN_RIGHT_MID, -78, 0);
        }
        lv_obj_t* remove =
            MakeIconButton(row, MATERIAL_SYMBOLS_DELETE, kContentW - 56, 5, 52, 52, kColorPanelPressed);
        lv_obj_set_user_data(remove, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        lv_obj_add_event_cb(remove, &WifiSetupUI::OnDelete, LV_EVENT_CLICKED, this);
    }
}

// ---------------------------------------------------------------------------
// Wi-Fi actions
// ---------------------------------------------------------------------------

void WifiSetupUI::StartScan() {
    if (scanning_) return;
    scanning_ = true;
    scan_ok_ = true;
    rescan_at_us_ = 0;
    networks_.clear();
    SuspendStationForScan();
    if (page_ != Page::kScan) {
        page_ = Page::kScan;
    }
    Rebuild();
    ESP_LOGI(TAG, "Wi-Fi scan requested");
    xTaskCreate(
        [](void* arg) {
            static_cast<WifiSetupUI*>(arg)->ScanWorker();
            vTaskDelete(nullptr);
        },
        "xiaofei_wifiscan", 4096, this, 2, nullptr);
}

void WifiSetupUI::SuspendStationForScan() {
    if (station_suspended_) return;
    auto& wifi = WifiManager::GetInstance();
    if (!wifi.IsInitialized() || !wifi.IsConnected()) return;
    auto& wifi_board = static_cast<WifiBoard&>(Board::GetInstance());
    if (wifi_board.IsInWifiConfigMode()) return;
    // The shared WiFiStation handler consumes scan results and reconnects when it
    // sees a scan-done event, so pause the station while the UI scans.
    wifi.StopStation();
    station_suspended_ = true;
    ESP_LOGI(TAG, "Wi-Fi station paused for scan");
}

void WifiSetupUI::ResumeStation() {
    if (!station_suspended_) return;
    station_suspended_ = false;
    auto& wifi = WifiManager::GetInstance();
    if (wifi.IsInitialized()) {
        wifi.StartStation();
        ESP_LOGI(TAG, "Wi-Fi station resumed");
    }
}

void WifiSetupUI::ScanWorker() {
    vTaskDelay(pdMS_TO_TICKS(600));

    wifi_mode_t mode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&mode);
    if (mode == WIFI_MODE_NULL) {
        esp_wifi_set_mode(WIFI_MODE_STA);
    }
    bool started_by_us = false;
    esp_err_t err = esp_wifi_start();
    if (err == ESP_OK) {
        started_by_us = true;
    } else if (err != ESP_ERR_WIFI_STATE) {
        ESP_LOGW(TAG, "esp_wifi_start failed: %s", esp_err_to_name(err));
    }

    std::vector<Network> networks;
    bool ok = false;
    uint16_t ap_count = 0;
    err = ESP_FAIL;
    for (int round = 0; round < 3 && active_.load(); ++round) {
        wifi_scan_config_t scan_config = {};
        err = esp_wifi_scan_start(&scan_config, true);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "scan round %d failed: %s", round, esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(400));
            continue;
        }
        ok = true;
        ap_count = 0;
        esp_wifi_scan_get_ap_num(&ap_count);
        if (ap_count > 0) break;
        if (WifiManager::GetInstance().IsConnected()) break;
        vTaskDelay(pdMS_TO_TICKS(800));
    }
    if (ok && ap_count > 0) {
        wifi_ap_record_t* records =
            static_cast<wifi_ap_record_t*>(std::malloc(sizeof(wifi_ap_record_t) * ap_count));
        if (records != nullptr) {
            esp_wifi_scan_get_ap_records(&ap_count, records);
            std::vector<Network> raw;
            raw.reserve(ap_count);
            for (int i = 0; i < ap_count; ++i) {
                const char* ssid = reinterpret_cast<const char*>(records[i].ssid);
                if (ssid[0] == '\0') continue;
                Network network;
                network.ssid = std::string(ssid, strnlen(ssid, sizeof(records[i].ssid)));
                network.rssi = records[i].rssi;
                network.channel = records[i].primary;
                network.encrypted = records[i].authmode != WIFI_AUTH_OPEN;
                raw.push_back(std::move(network));
            }
            std::free(records);
            std::sort(raw.begin(), raw.end(),
                      [](const Network& a, const Network& b) { return a.rssi > b.rssi; });
            auto& ssid_manager = SsidManager::GetInstance();
            for (auto& network : raw) {
                bool duplicate = false;
                for (const auto& kept : networks) {
                    if (kept.ssid == network.ssid) {
                        duplicate = true;
                        break;
                    }
                }
                if (duplicate) continue;
                for (const auto& item : ssid_manager.GetSsidList()) {
                    if (item.ssid == network.ssid) {
                        network.saved = true;
                        break;
                    }
                }
                networks.push_back(std::move(network));
                if (static_cast<int>(networks.size()) >= kMaxNetworks) break;
            }
        }
    }

    if (started_by_us) {
        esp_wifi_stop();
    }

    DisplayLockGuard lock(display_);
    OnScanDone(std::move(networks), ok);
}

void WifiSetupUI::OnScanDone(std::vector<Network> networks, bool ok) {
    if (!active_.load()) return;
    scanning_ = false;
    scan_ok_ = ok;
    networks_ = std::move(networks);
    if (ok && networks_.empty() && !WifiManager::GetInstance().IsConnected() &&
        auto_scan_retries_ < 2) {
        // The first scan can run while Bluetooth is still coming up; retry once
        // or twice shortly afterwards instead of showing an empty list.
        ++auto_scan_retries_;
        rescan_at_us_ = esp_timer_get_time() + 4000000;
        ESP_LOGI(TAG, "empty scan, auto rescan %d", auto_scan_retries_);
    }
    ESP_LOGI(TAG, "scan done ok=%d count=%d", ok ? 1 : 0, static_cast<int>(networks_.size()));
    if (page_ == Page::kScan) {
        Rebuild();
    }
}

void WifiSetupUI::UpdateScanStatus() {
    if (subtitle_label_ == nullptr) return;
    auto& wifi = WifiManager::GetInstance();
    std::string text;
    if (scanning_) {
        text = "Scanning for nearby networks...";
    } else if (wifi.IsConnected()) {
        text = "Connected: " + wifi.GetSsid();
    } else {
        text = "Not connected - tap a network";
    }
    lv_label_set_text(subtitle_label_, text.c_str());
    lv_obj_set_style_text_color(subtitle_label_, lv_color_hex(kColorMuted), 0);
}

void WifiSetupUI::SelectNetwork(int index) {
    if (index < 0 || index >= static_cast<int>(networks_.size())) return;
    const Network network = networks_[index];
    if (!network.encrypted) {
        password_ssid_ = network.ssid;
        password_channel_ = network.channel;
        ConnectTo(network.ssid, "", network.channel);
        return;
    }

    password_.clear();
    password_ssid_ = network.ssid;
    password_channel_ = network.channel;
    password_error_.clear();
    password_hint_ = "Enter the Wi-Fi password (8+ characters)";
    for (const auto& saved : saved_) {
        if (saved.ssid == network.ssid) {
            password_ = saved.password;
            password_hint_ = "Saved password - tap Connect or re-enter";
            break;
        }
    }
    show_password_ = false;
    shift_ = false;
    symbols_page_ = false;
    page_ = Page::kPassword;
    Rebuild();
}

void WifiSetupUI::SubmitPassword() {
    const bool hex_psk =
        password_.size() == 64 && std::all_of(password_.begin(), password_.end(), [](char c) {
            return std::isxdigit(static_cast<unsigned char>(c)) != 0;
        });
    if (password_.size() < 8 || (password_.size() > 63 && !hex_psk)) {
        password_error_ = "Password must be 8-63 characters (or 64 hex digits)";
        Rebuild();
        return;
    }
    password_error_.clear();
    ConnectTo(password_ssid_, password_, password_channel_);
}

void WifiSetupUI::ConnectTo(const std::string& ssid, const std::string& password, int channel) {
    station_suspended_ = false;
    pending_ssid_ = ssid;
    pending_password_ = password;
    pending_channel_ = channel;
    pending_station_restarted_ = false;
    connect_start_us_ = esp_timer_get_time();
    result_ok_ = false;
    result_detail_.clear();
    result_ssid_ = ssid;
    page_ = Page::kConnecting;
    Rebuild();
    ESP_LOGI(TAG, "Wi-Fi connect requested: %s", ssid.c_str());
    if (xTaskCreate(
        [](void* arg) {
            static_cast<WifiSetupUI*>(arg)->ConnectWorker();
            vTaskDelete(nullptr);
        },
        "xiaofei_wificonn", 4096, this, 2, nullptr) != pdPASS) {
        result_detail_ = "Busy. Please try again.";
        result_shown_us_ = esp_timer_get_time();
        page_ = Page::kResult;
        Rebuild();
    }
}

void WifiSetupUI::ConnectWorker() {
    std::string ssid;
    std::string password;
    int channel = 0;
    {
        DisplayLockGuard lock(display_);
        ssid = pending_ssid_;
        password = pending_password_;
        channel = pending_channel_;
    }
    auto& ssid_manager = SsidManager::GetInstance();
    bool had_saved = false;
    std::string previous_password;
    for (const auto& item : ssid_manager.GetSsidList()) {
        if (item.ssid == ssid) {
            had_saved = true;
            previous_password = item.password;
            break;
        }
    }
    {
        DisplayLockGuard lock(display_);
        pending_had_saved_ = had_saved;
        pending_previous_password_ = previous_password;
        station_suspended_ = false;
    }
    ssid_manager.AddSsid(ssid, password, static_cast<uint8_t>(channel > 0 ? channel : 0));

    auto& wifi = WifiManager::GetInstance();
    if (wifi.IsConfigMode()) {
        // The config AP portal owns this transition: stopping it makes WifiBoard
        // call TryWifiConnect(), which starts the station with the new credentials.
        wifi.StopConfigAp();
        {
            DisplayLockGuard lock(display_);
            pending_station_restarted_ = true;
        }
        ESP_LOGI(TAG, "Config AP stopped, WifiBoard is starting the station");
        return;
    }

    wifi.StopStation();
    esp_wifi_stop();
#ifdef CONFIG_USE_ESP_BLUFI_WIFI_PROVISIONING
    Blufi::GetInstance().deinit();
#endif
    vTaskDelay(pdMS_TO_TICKS(350));
    wifi.StartStation();
    {
        DisplayLockGuard lock(display_);
        pending_station_restarted_ = true;
    }
    ESP_LOGI(TAG, "Wi-Fi station restarted for %s", ssid.c_str());
}

void WifiSetupUI::RollbackFailedCredentials() {
    auto& ssid_manager = SsidManager::GetInstance();
    if (pending_had_saved_) {
        if (pending_previous_password_ != pending_password_) {
            ssid_manager.AddSsid(pending_ssid_, pending_previous_password_);
            ESP_LOGI(TAG, "Restored previous password for %s", pending_ssid_.c_str());
        }
    } else {
        const auto list = ssid_manager.GetSsidList();
        for (int i = 0; i < static_cast<int>(list.size()); ++i) {
            if (list[i].ssid == pending_ssid_) {
                ssid_manager.RemoveSsid(i);
                ESP_LOGI(TAG, "Removed failed new network %s", pending_ssid_.c_str());
                break;
            }
        }
    }
    RefreshSaved();
}

void WifiSetupUI::ConnectSaved(int index) {    if (index < 0 || index >= static_cast<int>(saved_.size())) return;
    const SavedNetwork saved = saved_[index];
    password_ssid_ = saved.ssid;
    password_ = saved.password;
    password_channel_ = 0;
    ConnectTo(saved.ssid, saved.password, 0);
}

void WifiSetupUI::DeleteSaved(int index) {
    if (index < 0 || index >= static_cast<int>(saved_.size())) return;
    SsidManager::GetInstance().RemoveSsid(index);
    RefreshSaved();
    if (page_ == Page::kSaved) {
        Rebuild();
    }
    ESP_LOGI(TAG, "Removed saved network %d, %d remain", index,
             static_cast<int>(saved_.size()));
}

void WifiSetupUI::RefreshSaved() {
    saved_.clear();
    for (const auto& item : SsidManager::GetInstance().GetSsidList()) {
        saved_.push_back({item.ssid, item.password});
    }
}

// ---------------------------------------------------------------------------
// Input handling
// ---------------------------------------------------------------------------

void WifiSetupUI::HandleKey(int code) {
    if (code > 0) {
        AppendChar(static_cast<char>(code));
        return;
    }
    switch (code) {
        case kKeyShift:
            ToggleShift();
            break;
        case kKeyBackspace:
            Backspace();
            break;
        case kKeySpace:
            AppendChar(' ');
            break;
        case kKeySymbols:
            SetKeyboardPage(true);
            break;
        case kKeyLetters:
            SetKeyboardPage(false);
            break;
        default:
            break;
    }
}

void WifiSetupUI::ToggleShift() {
    shift_ = !shift_;
    RebuildKeyboard();
}

void WifiSetupUI::SetKeyboardPage(bool symbols) {
    if (symbols_page_ == symbols) return;
    symbols_page_ = symbols;
    RebuildKeyboard();
}

void WifiSetupUI::AppendChar(char c) {
    if (password_.size() >= 63) return;
    password_.push_back(c);
    UpdatePasswordLabel();
}

void WifiSetupUI::Backspace() {
    if (password_.empty()) return;
    password_.pop_back();
    UpdatePasswordLabel();
}

void WifiSetupUI::UpdatePasswordLabel() {
    if (pwd_label_ == nullptr) return;
    if (password_.empty()) {
        lv_label_set_text(pwd_label_, "password");
        lv_obj_set_style_text_color(pwd_label_, lv_color_hex(kColorDim), 0);
        return;
    }
    std::string shown;
    if (password_.size() <= 28) {
        shown = password_;
    } else {
        shown = password_.substr(password_.size() - 28);
    }
    if (!show_password_) {
        shown.assign(shown.size(), '*');
    }
    lv_label_set_text(pwd_label_, shown.c_str());
    lv_obj_set_style_text_color(pwd_label_, lv_color_hex(kColorText), 0);
}

void WifiSetupUI::HandleAction(int code) {
    switch (code) {
        case 1:
            show_password_ = !show_password_;
            Rebuild();
            break;
        case 2:
            page_ = Page::kSaved;
            Rebuild();
            break;
        case 3:
            auto_scan_retries_ = 0;
            StartScan();
            break;
        case 4:
            Hide();
            break;
        case 5:
            if (!password_ssid_.empty()) {
                page_ = Page::kPassword;
                Rebuild();
            } else {
                page_ = Page::kScan;
                Rebuild();
            }
            break;
        case 6:
            page_ = Page::kScan;
            Rebuild();
            break;
        default:
            break;
    }
}

void WifiSetupUI::Tick() {
    if (!active_.load()) return;
    const int64_t now = esp_timer_get_time();
    if (page_ == Page::kScan) {
        if (rescan_at_us_ != 0 && now >= rescan_at_us_) {
            StartScan();
            return;
        }
        if (now - last_status_us_ > 1000000) {
            last_status_us_ = now;
            UpdateScanStatus();
        }
        return;
    }
    if (page_ == Page::kConnecting) {
        auto& wifi = WifiManager::GetInstance();
        // A previous network may still report connected briefly while the
        // station is restarting. Only accept the network the user selected.
        if (pending_station_restarted_ && wifi.IsConnected() &&
            wifi.GetSsid() == pending_ssid_ && !wifi.GetIpAddress().empty() &&
            wifi.GetIpAddress() != "0.0.0.0") {
            result_ok_ = true;
            result_ssid_ = wifi.GetSsid();
            if (result_ssid_.empty()) result_ssid_ = pending_ssid_;
            result_detail_ = "Saved for next boot";
            result_shown_us_ = now;
            page_ = Page::kResult;
            Rebuild();
            ESP_LOGI(TAG, "Wi-Fi connected: %s", result_ssid_.c_str());
        } else if (now - connect_start_us_ > kConnectTimeoutUs) {
            result_ok_ = false;
            result_ssid_ = pending_ssid_;
            result_detail_ = "Check password or signal and retry";
            result_shown_us_ = now;
            page_ = Page::kResult;
            Rebuild();
            ESP_LOGW(TAG, "Wi-Fi connect timeout: %s", pending_ssid_.c_str());
            if (pending_station_restarted_) RollbackFailedCredentials();
        } else if (now - last_status_us_ > 400000) {
            last_status_us_ = now;
            if (dots_label_ != nullptr) {
                const int dots = static_cast<int>((now / 400000) % 4);
                std::string text = "Connecting";
                text.append(dots, '.');
                lv_label_set_text(dots_label_, text.c_str());
            }
        }
        return;
    }
    if (page_ == Page::kResult && result_ok_ && now - result_shown_us_ > kSuccessHoldUs) {
        Hide();
    }
}

// ---------------------------------------------------------------------------
// LVGL callbacks
// ---------------------------------------------------------------------------

void WifiSetupUI::OnBack(lv_event_t* event) {
    WifiSetupUI* self = FromEvent(event);
    if (self == nullptr) return;
    switch (self->page_) {
        case Page::kPassword:
        case Page::kSaved:
        case Page::kResult:
            self->page_ = Page::kScan;
            self->Rebuild();
            break;
        default:
            self->Hide();
            break;
    }
}

void WifiSetupUI::OnRight(lv_event_t* event) {
    WifiSetupUI* self = FromEvent(event);
    if (self == nullptr) return;
    if (self->page_ == Page::kPassword) {
        self->SubmitPassword();
    }
}

void WifiSetupUI::OnRow(lv_event_t* event) {
    WifiSetupUI* self = FromEvent(event);
    if (self == nullptr) return;
    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_target(event));
    const int encoded = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(target)));
    if (self->page_ == Page::kSaved) {
        self->ConnectSaved(encoded - 1);
    } else {
        self->SelectNetwork(encoded - 1);
    }
}

void WifiSetupUI::OnDelete(lv_event_t* event) {
    WifiSetupUI* self = FromEvent(event);
    if (self == nullptr) return;
    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_target(event));
    const int encoded = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(target)));
    self->DeleteSaved(encoded);
}

void WifiSetupUI::OnKey(lv_event_t* event) {
    WifiSetupUI* self = FromEvent(event);
    if (self == nullptr) return;
    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_target(event));
    const int code = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(target)));
    self->HandleKey(code);
}

void WifiSetupUI::OnAction(lv_event_t* event) {
    WifiSetupUI* self = FromEvent(event);
    if (self == nullptr) return;
    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_target(event));
    const int code = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(target)));
    self->HandleAction(code);
}

void WifiSetupUI::OnTick(lv_timer_t* timer) {
    auto* self = static_cast<WifiSetupUI*>(lv_timer_get_user_data(timer));
    if (self != nullptr) self->Tick();
}

// ---------------------------------------------------------------------------
// Touch input
// ---------------------------------------------------------------------------

void WifiSetupUI::ReadTouch(lv_indev_data_t* data) {
    data->point.x = last_x_;
    data->point.y = last_y_;
    data->state = LV_INDEV_STATE_RELEASED;
    if (!active_.load()) {
        touch_latch_ = false;
        return;
    }
    if (debug_tap_pending_.load()) {
        if (!debug_down_.load()) {
            debug_down_.store(true);
            last_x_ = debug_tap_x_.load();
            last_y_ = debug_tap_y_.load();
            data->point.x = last_x_;
            data->point.y = last_y_;
            data->state = LV_INDEV_STATE_PRESSED;
            return;
        }
        debug_down_.store(false);
        debug_tap_pending_.store(false);
        return;
    }
    const bool down = touch_ != nullptr && touch_->down.load();
    const int x = touch_ != nullptr ? touch_->x.load() : 0;
    const int y = touch_ != nullptr ? touch_->y.load() : 0;
    if (down) {
        if (!touch_latch_) {
            touch_start_x_ = x;
            touch_start_y_ = y;
        }
        touch_latch_ = true;
        last_x_ = x;
        last_y_ = y;
        data->point.x = x;
        data->point.y = y;
        data->state = LV_INDEV_STATE_PRESSED;
    } else if (touch_latch_) {
        touch_latch_ = false;
        const int dx = last_x_ - touch_start_x_;
        const int dy = last_y_ - touch_start_y_;
        if (dx < -70 && 4 * std::abs(dx) > 5 * std::abs(dy)) {
            Hide();
        }
    }
}

void WifiSetupUI::TouchRead(lv_indev_t* indev, lv_indev_data_t* data) {
    auto* self = static_cast<WifiSetupUI*>(lv_indev_get_user_data(indev));
    if (self == nullptr) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    self->ReadTouch(data);
}

// ---------------------------------------------------------------------------
// Debug helpers (temporary, used by the local workbench bridge)
// ---------------------------------------------------------------------------

void WifiSetupUI::DebugTap(int x, int y) {
    debug_tap_x_.store(x);
    debug_tap_y_.store(y);
    debug_tap_pending_.store(true);
}

void WifiSetupUI::DebugSetPassword(const std::string& value) {
    DisplayLockGuard lock(display_);
    if (page_ != Page::kPassword) return;
    password_ = value.substr(0, 63);
    password_error_.clear();
    UpdatePasswordLabel();
}

std::string WifiSetupUI::DebugState() const {
    DisplayLockGuard lock(display_);
    const char* page = "scan";
    switch (page_) {
        case Page::kScan:
            page = "scan";
            break;
        case Page::kPassword:
            page = "password";
            break;
        case Page::kConnecting:
            page = "connecting";
            break;
        case Page::kResult:
            page = "result";
            break;
        case Page::kSaved:
            page = "saved";
            break;
    }
    char buffer[384];
    snprintf(buffer, sizeof(buffer),
             "{\"active\":%s,\"page\":\"%s\",\"scanning\":%s,\"networks\":%d,\"saved\":%d,"
             "\"connected\":\"%s\",\"target\":\"%s\",\"result_ok\":%s}",
             active_.load() ? "true" : "false", page, scanning_ ? "true" : "false",
             static_cast<int>(networks_.size()), static_cast<int>(saved_.size()),
             WifiManager::GetInstance().GetSsid().c_str(), pending_ssid_.c_str(),
             result_ok_ ? "true" : "false");
    return std::string(buffer);
}

bool WifiSetupUI::DebugSnapshot(std::string& jpeg, int quality, lv_obj_t* target_override) {
    DisplayLockGuard lock(display_);
    lv_obj_t* target = target_override != nullptr ? target_override :
        (active_.load() && overlay_ != nullptr) ? overlay_ : lv_screen_active();
    lv_draw_buf_t* draw_buffer = lv_snapshot_take(target, LV_COLOR_FORMAT_RGB565);
    if (draw_buffer == nullptr) return false;
    jpeg.clear();
    const bool ok = image_to_jpeg_cb(
        static_cast<uint8_t*>(draw_buffer->data), draw_buffer->data_size, draw_buffer->header.w,
        draw_buffer->header.h, V4L2_PIX_FMT_RGB565, quality,
        [](void* arg, size_t index, const void* data, size_t len) -> size_t {
            std::string* output = static_cast<std::string*>(arg);
            if (data != nullptr && len > 0) {
                output->append(static_cast<const char*>(data), len);
            }
            return len;
        },
        &jpeg);
    lv_draw_buf_destroy(draw_buffer);
    return ok;
}
