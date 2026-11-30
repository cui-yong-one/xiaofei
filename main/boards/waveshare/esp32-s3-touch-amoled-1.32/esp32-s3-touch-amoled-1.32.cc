#include "application.h"
#include "button.h"
#include "codecs/es8311_audio_codec.h"
#include "config.h"
#include "wifi_board.h"
#include "settings.h"

#include "display/lcd_display.h"
#include "esp_lcd_sh8601.h"
#include "lvgl.h"
#include "mcp_server.h"
#include <driver/i2c_master.h>
#include <driver/gpio.h>
#include <driver/spi_common.h>
#include <driver/usb_serial_jtag.h>
#include <mbedtls/base64.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <freertos/idf_additions.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <esp_system.h>
#include <esp_http_server.h>
#include "xiaofei-workbench-page.h"
#include "xiaofei-voice-timer.h"
#include "xiaofei-heart-image.h"
#include "xiaofei-workbench-key.h"
#include "xiaofei-media-remote.h"
#include "xiaofei-vl53l0x.h"
#include "xiaofei-perception.h"
#include "xiaofei-behavior.h"
#include "xiaofei-greetings.h"
#include "xiaofei-observation.h"
#include <esp_random.h>
#include <vector>

#include <cJSON.h>
#include <material_symbols.h>
#include "wifi-setup-ui.h"
#include <esp_adc/adc_oneshot.h>
#include <esp_adc/adc_cali_scheme.h>
#include <ssid_manager.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <string_view>
#include "display/lvgl_display/lvgl_theme.h"

#define TAG "waveshare_s3_amoled_1_32"
LV_FONT_DECLARE(BUILTIN_TEXT_FONT);
LV_FONT_DECLARE(font_material_symbols_30_4);

#ifdef XIAOFEI_HAS_REVIEWED_GREETINGS
#define XIAOFEI_DECLARE_GREETING(n)                                      \
    extern const char greeting_##n##_start[] asm("_binary_xiaofei_greeting_" #n "_ogg_start"); \
    extern const char greeting_##n##_end[] asm("_binary_xiaofei_greeting_" #n "_ogg_end")
XIAOFEI_DECLARE_GREETING(1);
XIAOFEI_DECLARE_GREETING(2);
XIAOFEI_DECLARE_GREETING(3);
XIAOFEI_DECLARE_GREETING(4);
XIAOFEI_DECLARE_GREETING(5);
#undef XIAOFEI_DECLARE_GREETING

static const xiaofei::LocalGreetings kLocalGreetings{{
    {"01", {greeting_1_start, static_cast<size_t>(greeting_1_end - greeting_1_start)}},
    {"02", {greeting_2_start, static_cast<size_t>(greeting_2_end - greeting_2_start)}},
    {"03", {greeting_3_start, static_cast<size_t>(greeting_3_end - greeting_3_start)}},
    {"04", {greeting_4_start, static_cast<size_t>(greeting_4_end - greeting_4_start)}},
    {"05", {greeting_5_start, static_cast<size_t>(greeting_5_end - greeting_5_start)}},
}};
#else
static constexpr xiaofei::LocalGreetings kLocalGreetings{};
#endif

static const sh8601_lcd_init_cmd_t lcd_init_cmds[] = {
    {0xFE, (uint8_t[]) {0x00}, 1, 0},
    {0xC4, (uint8_t[]) {0x80}, 1, 0},
    {0x3A, (uint8_t[]) {0x55}, 1, 0}, // 0x55 for RGB565, 0x77 for RGB888
    {0x35, (uint8_t[]) {0x00}, 1, 0},
    {0x53, (uint8_t[]) {0x20}, 1, 0},
    {0x51, (uint8_t[]) {0xFF}, 1, 0}, // Brightness
    {0x63, (uint8_t[]) {0xFF}, 1, 0},
    {0x2A, (uint8_t[]) {0x00, 0x06, 0x01, 0xD7}, 4, 0},
    {0x2B, (uint8_t[]) {0x00, 0x00, 0x01, 0xD1}, 4, 0},
    {0x11, (uint8_t[]) {0x00}, 0, 100},
    {0x29, (uint8_t[]) {0x00}, 0, 0},
};

class CustomLcdDisplay : public SpiLcdDisplay {
  private:
    esp_lcd_panel_io_handle_t io_handle_;

  public:
    // Keep the stock LVGL screen underneath this optional tools overlay.
    lv_obj_t* tools_page_ = nullptr;
    lv_obj_t* tools_value_ = nullptr;
    lv_timer_t* tools_timer_ = nullptr;
    int tool_mode_ = 0;
    bool counter_from_stopwatch_ = false;
    lv_obj_t* tools_title_ = nullptr;
    lv_obj_t* tools_hint_ = nullptr;
    lv_obj_t* focus_ring_ = nullptr;
    lv_obj_t* focus_face_ = nullptr;
    lv_obj_t* eye_left_ = nullptr;
    lv_obj_t* eye_right_ = nullptr;
    lv_obj_t* focus_mouth_ = nullptr;
    int64_t status_refresh_us_ = 0;
    lv_obj_t* startup_panel_ = nullptr;
    lv_obj_t* startup_hint_ = nullptr;
    lv_obj_t* workbench_qr_ = nullptr;
    char workbench_url_[64] = {};

    WifiTouchState wifi_touch_;
    WifiSetupUI* wifi_ui_ = nullptr;
    lv_obj_t* music_page_ = nullptr;
    lv_obj_t* music_status_ = nullptr;
    lv_obj_t* music_play_icon_ = nullptr;
    lv_obj_t* music_pause_icon_ = nullptr;
    bool music_showing_pause_ = false;
    lv_obj_t* music_bars_[5] = {};
    bool music_playing_ = false;
    int64_t music_synced_at_us_ = 0;
    int music_connection_state_ = -1;

    void SetMusicPlaybackState(bool playing) {
        DisplayLockGuard lock(this);
        if (!lock) return;
        music_playing_ = playing;
        music_synced_at_us_ = esp_timer_get_time();
        RefreshMusic();
    }

    void RefreshMusic() {
        // The LVGL timer and both callers already hold the display lock.
        if (!music_page_ || lv_obj_has_flag(music_page_, LV_OBJ_FLAG_HIDDEN)) return;
        auto& remote = XiaofeiMediaRemote::GetInstance();
        const bool synced = music_synced_at_us_ > 0 &&
            esp_timer_get_time() - music_synced_at_us_ < 10000000;
        const int state = remote.IsConnected() ? 2 : remote.IsReady() ? 1 : 0;
        const bool has_playback_state = music_synced_at_us_ > 0;
        const int display_state = synced ? 3 : has_playback_state ? 4 : state;
        if (display_state != music_connection_state_) {
            music_connection_state_ = display_state;
            lv_label_set_text(music_status_, synced ? "SYNCED" : has_playback_state ? "SYNC DELAYED" :
                state == 2 ? "蓝牙已连接 · 等待同步" :
                state == 1 ? "手机蓝牙连接 小菲遥控" : "蓝牙启动中...");
        }
        const bool playing = has_playback_state && music_playing_;
        if (playing != music_showing_pause_) {
            music_showing_pause_ = playing;
            if (playing) {
                lv_obj_add_flag(music_play_icon_, LV_OBJ_FLAG_HIDDEN);
                lv_obj_remove_flag(music_pause_icon_, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(music_pause_icon_, LV_OBJ_FLAG_HIDDEN);
                lv_obj_remove_flag(music_play_icon_, LV_OBJ_FLAG_HIDDEN);
            }
        }
        const int phase = static_cast<int>((esp_timer_get_time() / 80000) % 12);
        constexpr int heights[] = {14, 20, 32, 50, 68, 76, 68, 50, 32, 20, 14, 12};
        for (int i = 0; i < 5; ++i) {
            if (!music_bars_[i]) continue;
            const int height = playing ?
                heights[(phase + i * 2) % 12] : 16;
            lv_obj_set_size(music_bars_[i], 10, height);
            lv_obj_set_pos(music_bars_[i], 188 + i * 20, 203 - height / 2);
        }
    }

    void OpenMusic() {
        DisplayLockGuard lock(this);
        if (!lock) return;
        if (!music_page_) {
            music_page_ = lv_obj_create(lv_layer_top());
            lv_obj_set_size(music_page_, 466, 466);
            lv_obj_center(music_page_);
            lv_obj_set_style_bg_color(music_page_, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(music_page_, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(music_page_, 0, 0);
            lv_obj_set_style_pad_all(music_page_, 0, 0);
            lv_obj_remove_flag(music_page_, LV_OBJ_FLAG_SCROLLABLE);
            auto label = [this](lv_obj_t* parent, const char* text, int x, int y, int w,
                                const lv_font_t* font, uint32_t color) {
                auto* obj = lv_label_create(parent);
                lv_label_set_text(obj, text);
                lv_obj_set_pos(obj, x, y);
                lv_obj_set_width(obj, w);
                lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_CENTER, 0);
                lv_obj_set_style_text_font(obj, font, 0);
                lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
                return obj;
            };
            const lv_font_t* text_font = &BUILTIN_TEXT_FONT;
            label(music_page_, "MUSIC", 35, 52, 396, text_font, 0xf6f7fb);
            music_status_ = label(music_page_, "蓝牙启动中...", 35, 91, 396, text_font, 0x94a2bd);

            for (int i = 0; i < 5; ++i) {
                music_bars_[i] = lv_obj_create(music_page_);
                lv_obj_remove_style_all(music_bars_[i]);
                lv_obj_set_size(music_bars_[i], 10, 16);
                lv_obj_set_pos(music_bars_[i], 188 + i * 20, 195);
                lv_obj_set_style_radius(music_bars_[i], LV_RADIUS_CIRCLE, 0);
                lv_obj_set_style_bg_color(music_bars_[i], lv_color_hex(0x9cafed), 0);
                lv_obj_set_style_bg_opa(music_bars_[i], LV_OPA_COVER, 0);
            }

            auto control = [&](int x, int y, int size, const char* icon, bool primary) {
                auto* button = lv_obj_create(music_page_);
                lv_obj_set_pos(button, x, y);
                lv_obj_set_size(button, size, size);
                lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, 0);
                lv_obj_set_style_bg_color(button,
                    lv_color_hex(primary ? 0xb9c9ff : 0x1b2231), 0);
                lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
                lv_obj_set_style_border_width(button, 0, 0);
                lv_obj_set_style_pad_all(button, 0, 0);
                lv_obj_remove_flag(button, LV_OBJ_FLAG_SCROLLABLE);
                return label(button, icon, 0, (size - 30) / 2, size,
                             &font_material_symbols_30_4, primary ? 0x101521 : 0xe5ebf8);
            };
            control(91, 294, 68, MATERIAL_SYMBOLS_SKIP_PREVIOUS, false);
            music_play_icon_ = control(186, 280, 94, MATERIAL_SYMBOLS_PLAY_ARROW, true);
            music_pause_icon_ = lv_obj_create(lv_obj_get_parent(music_play_icon_));
            lv_obj_remove_style_all(music_pause_icon_);
            lv_obj_remove_flag(music_pause_icon_, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_size(music_pause_icon_, 24, 28);
            lv_obj_center(music_pause_icon_);
            for (int x : {0, 15}) {
                auto* bar = lv_obj_create(music_pause_icon_);
                lv_obj_remove_style_all(bar);
                lv_obj_set_size(bar, 9, 28);
                lv_obj_set_pos(bar, x, 0);
                lv_obj_set_style_radius(bar, 2, 0);
                lv_obj_set_style_bg_color(bar, lv_color_hex(0x101521), 0);
                lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
            }
            lv_obj_add_flag(music_pause_icon_, LV_OBJ_FLAG_HIDDEN);
            control(307, 294, 68, MATERIAL_SYMBOLS_SKIP_NEXT, false);
            control(151, 385, 56, MATERIAL_SYMBOLS_VOLUME_DOWN, false);
            control(259, 385, 56, MATERIAL_SYMBOLS_VOLUME_UP, false);
            lv_timer_create([](lv_timer_t* timer) {
                static_cast<CustomLcdDisplay*>(lv_timer_get_user_data(timer))->RefreshMusic();
            }, 60, this);
        }
        CloseTools();
        XiaofeiMediaRemote::GetInstance().RequestStart();
        lv_obj_remove_flag(music_page_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(music_page_);
        RefreshMusic();
    }

    void CloseMusic() {
        DisplayLockGuard lock(this);
        if (!lock) return;
        if (music_page_) lv_obj_add_flag(music_page_, LV_OBJ_FLAG_HIDDEN);
        XiaofeiMediaRemote::GetInstance().PauseForVoice();
    }

    void SetTouchState(bool down, int x, int y) {
        wifi_touch_.x.store(x);
        wifi_touch_.y.store(y);
        wifi_touch_.down.store(down);
    }
    bool WifiUiActive() const { return wifi_ui_ != nullptr && wifi_ui_->IsActive(); }
    void OpenWifiSetup() {
        if (wifi_ui_ != nullptr) wifi_ui_->Show();
    }
    void CloseWifiSetup() {
        if (wifi_ui_ != nullptr) wifi_ui_->Hide();
    }
    std::string WifiDebugState() const { return wifi_ui_ != nullptr ? wifi_ui_->DebugState() : "{}"; }
    void WifiDebugTap(int x, int y) {
        if (wifi_ui_ != nullptr) wifi_ui_->DebugTap(x, y);
    }
    void WifiDebugSetPassword(const std::string& value) {
        if (wifi_ui_ != nullptr) wifi_ui_->DebugSetPassword(value);
    }
    bool WifiDebugSnapshot(std::string& jpeg) {
        lv_obj_t* target = music_page_ && !lv_obj_has_flag(music_page_, LV_OBJ_FLAG_HIDDEN)
            ? music_page_ : tools_page_ && !lv_obj_has_flag(tools_page_, LV_OBJ_FLAG_HIDDEN)
            ? tools_page_ : nullptr;
        return wifi_ui_ != nullptr && wifi_ui_->DebugSnapshot(jpeg, 80, target);
    }

    void UpdateStartupPanel(DeviceState state) {
        if (!startup_panel_) return;
        const char* message = nullptr;
        if (state == kDeviceStateStarting) message = "Turn on your hotspot\nConnecting...";
        if (state == kDeviceStateWifiConfiguring)
            message = "Wi-Fi 配网\n点屏幕选择网络\n手机可连 EspBlufi: Xiaozhi-Blufi";
        if (!message) {
            lv_obj_add_flag(startup_panel_, LV_OBJ_FLAG_HIDDEN);
            return;
        }
        lv_label_set_text(startup_hint_, message);
        lv_obj_remove_flag(startup_panel_, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_t* volume_slider_ = nullptr;
    lv_obj_t* volume_label_ = nullptr;
    adc_oneshot_unit_handle_t battery_adc_ = nullptr;
    adc_cali_handle_t battery_cal_ = nullptr;

    int BatteryPercent() {
        if (!battery_adc_) {
            adc_oneshot_unit_init_cfg_t unit = {};
            unit.unit_id = ADC_UNIT_1;
            if (adc_oneshot_new_unit(&unit, &battery_adc_) != ESP_OK) return -1;
            adc_oneshot_chan_cfg_t channel = {ADC_ATTEN_DB_12, ADC_BITWIDTH_12};
            adc_cali_curve_fitting_config_t calibration = {};
            calibration.unit_id = ADC_UNIT_1;
            calibration.chan = ADC_CHANNEL_3;
            calibration.atten = ADC_ATTEN_DB_12;
            calibration.bitwidth = ADC_BITWIDTH_12;
            if (adc_oneshot_config_channel(battery_adc_, ADC_CHANNEL_3, &channel) != ESP_OK ||
                adc_cali_create_scheme_curve_fitting(&calibration, &battery_cal_) != ESP_OK) return -1;
        }
        if (!battery_cal_) return -1;
        int raw = 0, mv = 0;
        if (adc_oneshot_read(battery_adc_, ADC_CHANNEL_3, &raw) != ESP_OK ||
            adc_cali_raw_to_voltage(battery_cal_, raw, &mv) != ESP_OK) return -1;
        mv *= 2;  // Waveshare battery voltage divider
        if (mv < 2900 || mv > 4350) return -1;
        return std::clamp((mv - 3300) * 100 / 900, 0, 100);
    }

    static void ScaleLabel(lv_obj_t* label, int scale) {
        lv_obj_set_style_transform_scale_x(label, scale, 0);
        lv_obj_set_style_transform_scale_y(label, scale, 0);
    }

    void BuildFocusDial() {
        focus_ring_ = lv_arc_create(tools_page_);
        lv_obj_set_size(focus_ring_, 370, 370);
        lv_obj_center(focus_ring_);
        lv_arc_set_rotation(focus_ring_, 270);
        lv_arc_set_bg_angles(focus_ring_, 0, 360);
        lv_arc_set_range(focus_ring_, 0, 1000);
        lv_obj_remove_style(focus_ring_, nullptr, LV_PART_KNOB);
        lv_obj_set_style_arc_width(focus_ring_, 7, LV_PART_MAIN);
        lv_obj_set_style_arc_width(focus_ring_, 9, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(focus_ring_, lv_color_hex(0x222632), LV_PART_MAIN);
        lv_obj_set_style_arc_color(focus_ring_, lv_color_hex(0xb2c2ff), LV_PART_INDICATOR);
        focus_face_ = lv_obj_create(tools_page_);
        lv_obj_remove_style_all(focus_face_);
        lv_obj_remove_flag(focus_face_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(focus_face_, 170, 90);
        lv_obj_center(focus_face_);
        auto mark = [this](int x, int y, int w, int h) {
            auto* object = lv_obj_create(focus_face_);
            lv_obj_remove_style_all(object);
            lv_obj_set_size(object, w, h);
            lv_obj_set_pos(object, x, y);
            lv_obj_set_style_radius(object, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(object, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(object, LV_OPA_COVER, 0);
            return object;
        };
        eye_left_ = mark(37, 6, 15, 42);
        eye_right_ = mark(118, 6, 15, 42);
        focus_mouth_ = mark(69, 64, 32, 7);
    }
    int count_ = 0;
    static constexpr int64_t kMinuteUs = 60LL * 1000000;
    int focus_minutes_ = 25;
    int draft_minutes_ = 25;
    bool editing_focus_ = false;
    bool voice_focus_open_ = false;
    int64_t focus_elapsed_us_ = 0;
    int64_t focus_started_us_ = -1;
    int64_t stopwatch_elapsed_us_ = 0;
    int64_t stopwatch_started_us_ = -1;
    int64_t last_tap_us_ = -1000000;
    lv_obj_t* tap_feedback_ = nullptr;
    lv_obj_t* tap_face_ = nullptr;

    bool heart_tap_ = false;
    bool wink_tap_ = false;
    lv_obj_t* soft_face_ = nullptr;
    lv_obj_t* soft_eyes_[2] = {};
    lv_obj_t* soft_mouth_ = nullptr;
    lv_point_precise_t smile_points_[9] = {};

    void DrawSoftFace(int64_t age) {
        const auto smooth = [](float x) {
            x = std::clamp(x, 0.0f, 1.0f);
            return x * x * (3.0f - 2.0f * x);
        };
        const float ms = age / 1000.0f;
        const float close = smooth(ms / 130) * (1 - smooth((ms - 170) / 220));
        const float smile = smooth(ms / 185) * (1 - smooth((ms - 420) / 275));
        for (int i = 0; i < 2; ++i) {
            const float amount = wink_tap_ ? (i == 0 ? 1.0f : 0.08f) : 0.76f;
            const int h = 36 - static_cast<int>(28 * close * amount);
            const int w = 14 + static_cast<int>(7 * close * amount);
            lv_obj_set_size(soft_eyes_[i], w, h);
            lv_obj_set_pos(soft_eyes_[i], (i == 0 ? 125 : 225) - w / 2, 100 - h / 2);
        }
        for (int i = 0; i < 9; ++i) {
            const float x = (i - 4) / 4.0f;
            smile_points_[i] = {175 + (i - 4) * 6,
                145 + static_cast<int>((3 + 10 * smile) * (1 - x * x))};
        }
        lv_line_set_points(soft_mouth_, smile_points_, 9);
    }

    void ShowHomeTap(int x, int y) {
        lv_area_t face = {143, 163, 322, 302};
        if (emoji_image_ && !lv_obj_has_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_get_coords(emoji_image_, &face);
        }
        const int cx = (face.x1 + face.x2) / 2;
        const int cy = (face.y1 + face.y2) / 2;
        const int horizontal = std::abs(x - cx);
        heart_tap_ = horizontal >= 22 && horizontal <= 82 && std::abs(y - (cy - 22)) <= 31;
        wink_tap_ = !heart_tap_ && horizontal <= 35 && std::abs(y - (cy + 29)) <= 21;
        static const LvglRawImage heart(kXiaofeiHeartPng, sizeof(kXiaofeiHeartPng));
        if (!tap_feedback_) {
            tap_feedback_ = lv_obj_create(lv_layer_top());
            lv_obj_remove_style_all(tap_feedback_);
            lv_obj_remove_flag(tap_feedback_, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(tap_feedback_, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_size(tap_feedback_, 350, 245);
            lv_obj_center(tap_feedback_);
            lv_obj_set_style_bg_color(tap_feedback_, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(tap_feedback_, LV_OPA_COVER, 0);
            tap_face_ = lv_image_create(tap_feedback_);
            lv_obj_center(tap_face_);
            soft_face_ = lv_obj_create(tap_feedback_);
            lv_obj_remove_style_all(soft_face_);
            lv_obj_remove_flag(soft_face_, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_size(soft_face_, 350, 245);
            lv_obj_center(soft_face_);
            for (auto& eye : soft_eyes_) {
                eye = lv_obj_create(soft_face_);
                lv_obj_remove_style_all(eye);
                lv_obj_set_style_radius(eye, LV_RADIUS_CIRCLE, 0);
                lv_obj_set_style_bg_color(eye, lv_color_hex(0xf8f8fa), 0);
                lv_obj_set_style_bg_opa(eye, LV_OPA_COVER, 0);
            }
            soft_mouth_ = lv_line_create(soft_face_);
            lv_obj_set_style_line_color(soft_mouth_, lv_color_hex(0xf8f8fa), 0);
            lv_obj_set_style_line_width(soft_mouth_, 7, 0);
            lv_obj_set_style_line_rounded(soft_mouth_, true, 0);
        }
        if (heart_tap_) {
            lv_obj_add_flag(soft_face_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(tap_face_, LV_OBJ_FLAG_HIDDEN);
            lv_image_set_src(tap_face_, heart.image_dsc());
        } else {
            lv_obj_add_flag(tap_face_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(soft_face_, LV_OBJ_FLAG_HIDDEN);
            DrawSoftFace(0);
        }
        lv_image_set_scale(tap_face_, 355);
        lv_obj_move_foreground(tap_feedback_);
        lv_obj_remove_flag(tap_feedback_, LV_OBJ_FLAG_HIDDEN);
        last_tap_us_ = esp_timer_get_time();
        ESP_LOGI(TAG, "Home tap: %s", heart_tap_ ? "heart eyes" : wink_tap_ ? "wink" : "smile");
    }
    DeviceState shown_state_ = kDeviceStateUnknown;
    std::atomic<xiaofei::Presence> presence_{xiaofei::Presence::Idle};
    std::atomic<int64_t> empty_since_us_{-1};
    bool presence_rendered_ = false;

    void SetPresence(xiaofei::Presence state) { presence_.store(state); }

    void SetEmptyField(bool confirmed_empty, int64_t now = 0) {
        if (!confirmed_empty) {
            empty_since_us_.store(-1);
        } else {
            int64_t unset = -1;
            empty_since_us_.compare_exchange_strong(unset, now);
        }
    }

    struct FacePose {
        int height;
        int width;
        int lift;
        int smile;
        bool operator==(const FacePose&) const = default;
    };

    lv_obj_t* companion_face_ = nullptr;
    lv_obj_t* companion_eyes_[2]{};
    lv_obj_t* companion_mouth_ = nullptr;
    lv_point_precise_t companion_points_[9]{};
    FacePose pose_{52, 25, 0, 4};
    FacePose from_pose_ = pose_;
    FacePose target_pose_ = pose_;
    FacePose drawn_pose_{};
    int drawn_gaze_ = 0;
    int64_t pose_started_ = 0;
    int64_t pose_duration_ = 1;
    int64_t next_blink_ = 0;
    int64_t next_glance_ = 0;
    int glance_direction_ = 1;

    void InitCompanionFace() {
        companion_face_ = lv_obj_create(lv_screen_active());
        lv_obj_remove_style_all(companion_face_);
        lv_obj_remove_flag(companion_face_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(companion_face_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(companion_face_, 256, 180);
        lv_obj_center(companion_face_);
        for (auto& eye : companion_eyes_) {
            eye = lv_obj_create(companion_face_);
            lv_obj_remove_style_all(eye);
            lv_obj_remove_flag(eye, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(eye, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_style_radius(eye, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(eye, lv_color_hex(0xf8f8fa), 0);
            lv_obj_set_style_bg_opa(eye, LV_OPA_COVER, 0);
        }
        companion_mouth_ = lv_line_create(companion_face_);
        lv_obj_remove_flag(companion_mouth_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_line_width(companion_mouth_, 7, 0);
        lv_obj_set_style_line_color(companion_mouth_, lv_color_hex(0xf8f8fa), 0);
        lv_obj_set_style_line_rounded(companion_mouth_, true, 0);
        lv_obj_add_flag(companion_face_, LV_OBJ_FLAG_HIDDEN);
    }

    void AnimateCompanionFace(bool visible, int64_t now) {
        if (!visible) {
            if (!presence_rendered_) return;
            presence_rendered_ = false;
            lv_obj_add_flag(companion_face_, LV_OBJ_FLAG_HIDDEN);
            if (emoji_box_) lv_obj_remove_local_style_prop(emoji_box_, LV_STYLE_OPA, 0);
            return;
        }
        if (!companion_face_) InitCompanionFace();
        const auto presence = presence_.load();
        using P = xiaofei::Presence;
        const auto empty_since = empty_since_us_.load();
        const bool sleepy = presence == P::Idle && empty_since >= 0 &&
                            now - std::max(empty_since, last_tap_us_) >= 90'000'000;
        FacePose target = sleepy ? FacePose{23, 31, -4, 1} : FacePose{52, 25, 0, 4};
        if (presence == P::Curious) target = {57, 27, 5, 5};
        if (presence == P::Happy) target = {43, 33, 2, 15};
        if (presence == P::Surprised) target = {63, 28, 6, -3};
        if (!presence_rendered_) {
            presence_rendered_ = true;
            drawn_pose_ = {};
            next_blink_ = now + 3'000'000 + esp_random() % 4'000'000;
            next_glance_ = now + 4'000'000 + esp_random() % 4'000'000;
            lv_obj_remove_flag(companion_face_, LV_OBJ_FLAG_HIDDEN);
            if (emoji_box_) lv_obj_set_style_opa(emoji_box_, LV_OPA_TRANSP, 0);
        }
        if (!(target == target_pose_)) {
            from_pose_ = pose_;
            target_pose_ = target;
            pose_started_ = now;
            pose_duration_ = sleepy ? 620'000 : presence == P::Idle ? 290'000 : 200'000;
        }
        const auto ease = [](float t) {
            t = std::clamp(t, 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        };
        const float progress = ease(static_cast<float>(now - pose_started_) / pose_duration_);
        const auto mix = [progress](int from, int to) {
            return from + static_cast<int>(std::round(progress * (to - from)));
        };
        pose_ = {mix(from_pose_.height, target.height), mix(from_pose_.width, target.width),
                 mix(from_pose_.lift, target.lift), mix(from_pose_.smile, target.smile)};
        const auto blink_age = now - next_blink_;
        if (blink_age >= 250'000) next_blink_ = now + 3'000'000 + esp_random() % 4'000'000;
        const float blink = ease(blink_age / 75'000.0f) *
                            (1.0f - ease((blink_age - 108'000) / 135'000.0f));
        const auto glance_age = now - next_glance_;
        if (glance_age >= 930'000) {
            next_glance_ = now + 4'000'000 + esp_random() % 5'000'000;
            glance_direction_ = (esp_random() & 1) ? 1 : -1;
        }
        const float glance = ease(glance_age / 250'000.0f) *
                             (1.0f - ease((glance_age - 520'000) / 400'000.0f));
        const int gaze = presence == P::Idle && !sleepy
            ? static_cast<int>(std::round(glance_direction_ * 7 * glance)) : 0;
        FacePose drawn = pose_;
        drawn.height -= static_cast<int>(std::round((pose_.height - 5) * blink));
        if (drawn == drawn_pose_ && gaze == drawn_gaze_) return;
        if (drawn.height != drawn_pose_.height || drawn.width != drawn_pose_.width ||
            drawn.lift != drawn_pose_.lift || gaze != drawn_gaze_) {
            for (int i = 0; i < 2; ++i) {
                lv_obj_set_size(companion_eyes_[i], drawn.width, drawn.height);
                lv_obj_set_pos(companion_eyes_[i], (i == 0 ? 77 : 179) + gaze - drawn.width / 2,
                               75 - drawn.lift - drawn.height / 2);
            }
        }
        if (drawn.smile != drawn_pose_.smile || drawn_pose_.height == 0) {
            for (int i = 0; i < 9; ++i) {
                const int x = i - 4;
                companion_points_[i] = {128 + x * 6, 126 + drawn.smile * (16 - x * x) / 16};
            }
            lv_line_set_points(companion_mouth_, companion_points_, 9);
            lv_obj_invalidate(companion_mouth_);
        }
        drawn_pose_ = drawn;
        drawn_gaze_ = gaze;
    }

    bool IsPerceptionHomeVisible() {
        DisplayLockGuard lock(this);
        return lock &&
            !(tools_page_ && !lv_obj_has_flag(tools_page_, LV_OBJ_FLAG_HIDDEN)) &&
            !(music_page_ && !lv_obj_has_flag(music_page_, LV_OBJ_FLAG_HIDDEN)) &&
            !(wifi_ui_ && wifi_ui_->IsActive());
    }
    struct Todo {
        std::string text;
        bool done;
    };
    std::vector<Todo> todos_;
    size_t todo_index_ = 0;

    void SaveTodos() {
        std::string data;
        for (const auto& item : todos_) {
            data += item.done ? '1' : '0';
            data += item.text;
            data += '\n';
        }
        Settings("xiaofei_notes", true).SetString("todos", data);
    }
    int64_t& Elapsed() { return tool_mode_ == 0 ? focus_elapsed_us_ : stopwatch_elapsed_us_; }
    int64_t& Started() { return tool_mode_ == 0 ? focus_started_us_ : stopwatch_started_us_; }

    void RefreshTools() {
        if (!tools_page_ || lv_obj_has_flag(tools_page_, LV_OBJ_FLAG_HIDDEN)) return;
        if (tool_mode_ == 4) {
            const int64_t now = esp_timer_get_time();
            if (now < status_refresh_us_) return;
            status_refresh_us_ = now + 1000000;
            wifi_ap_record_t ap = {};
            const bool connected = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
            const int level = BatteryPercent();
            auto* station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
            esp_netif_ip_info_t ip = {};
            if (connected && station && esp_netif_get_ip_info(station, &ip) == ESP_OK && ip.ip.addr) {
                snprintf(workbench_url_, sizeof(workbench_url_), "http://" IPSTR ":8080", IP2STR(&ip.ip));
                lv_label_set_text(tools_hint_, workbench_url_);
            } else {
                workbench_url_[0] = '\0';
                lv_label_set_text(tools_hint_, "Hold for Wi-Fi settings");
                if (workbench_qr_) lv_obj_add_flag(workbench_qr_, LV_OBJ_FLAG_HIDDEN);
            }
            char wifi[48];
            if (connected) {
                const char* strength = ap.rssi >= -60 ? "Strong" : ap.rssi >= -72 ? "Fair" : "Weak";
                snprintf(wifi, sizeof(wifi), "Wi-Fi %s  %d dBm", strength, ap.rssi);
            } else {
                snprintf(wifi, sizeof(wifi), "Wi-Fi offline");
            }
            if (level >= 0) lv_label_set_text_fmt(tools_value_, "%s\nBattery ~%d%%", wifi, level);
            else lv_label_set_text_fmt(tools_value_, "%s\nBattery --", wifi);
            const int volume = Board::GetInstance().GetAudioCodec()->output_volume();
            lv_slider_set_value(volume_slider_, volume, LV_ANIM_OFF);
            lv_label_set_text_fmt(volume_label_, "Volume  %d%%", volume);
            return;
        }
        if (tool_mode_ == 3) {
            if (todos_.empty()) {
                lv_label_set_text(tools_value_, "No tasks");
                lv_label_set_text(tools_hint_, "Say: ji yi xia + task");
            } else {
                const auto& item = todos_[todo_index_];
                lv_label_set_text_fmt(tools_value_, "%s\n%s", item.done ? "[Done]" : "[Open]", item.text.c_str());
                lv_label_set_text_fmt(tools_hint_, "%u/%u  |  Tap to check",
                    static_cast<unsigned>(todo_index_ + 1), static_cast<unsigned>(todos_.size()));
            }
            return;
        }
        int64_t elapsed = Elapsed();
        if (Started() >= 0) elapsed += esp_timer_get_time() - Started();
        if (tool_mode_ == 2) {
            lv_label_set_text_fmt(tools_value_, "%d", count_);
            return;
        }
        const int64_t focus_us = focus_minutes_ * kMinuteUs;
        if (tool_mode_ == 0 && elapsed >= focus_us) {
            Elapsed() = focus_us;
            Started() = -1;
        }
        const int seconds = tool_mode_ == 0 && editing_focus_ ? draft_minutes_ * 60 : tool_mode_ == 0
            ? static_cast<int>(std::max<int64_t>(0, focus_us - elapsed + 999999) / 1000000)
            : static_cast<int>(elapsed / 1000000);
        lv_label_set_text_fmt(tools_value_, "%02d:%02d", seconds / 60, seconds % 60);
        if (tool_mode_ == 0) {
            const auto remaining = std::clamp<int64_t>(focus_us - elapsed, 0, focus_us);
            const int progress = editing_focus_ ? 1000 : remaining == 0 ? 0 : std::max(3, static_cast<int>((remaining * 1000 + focus_us - 1) / focus_us));
            lv_arc_set_value(focus_ring_, progress);
            lv_obj_set_style_arc_opa(focus_ring_, progress > 0 ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_INDICATOR);
            lv_obj_set_style_arc_opa(focus_ring_, progress > 0 ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_MAIN);
            lv_label_set_text(tools_hint_, editing_focus_ ? "-          Save          +" : remaining == 0 ? "Time is up" :
                Started() >= 0 ? "Tap to pause" : "Tap to start / Hold to edit");
            const auto phase = (esp_timer_get_time() / 1000) % 4200;
            const bool blink = phase > 3970 && phase < 4110;
            lv_obj_set_height(eye_left_, blink ? 7 : 42);
            lv_obj_set_height(eye_right_, blink ? 7 : 42);
            lv_obj_set_y(eye_left_, blink ? 23 : 6);
            lv_obj_set_y(eye_right_, blink ? 23 : 6);
            lv_obj_set_y(focus_mouth_, 64 + (Started() >= 0 ? phase / 700 : 0));
        }
    }

    void CloseTools() {
        DisplayLockGuard lock(this);
        if (!lock) return;
        if (workbench_qr_) lv_obj_add_flag(workbench_qr_, LV_OBJ_FLAG_HIDDEN);
        voice_focus_open_ = false;
        editing_focus_ = false;
        if (tools_page_) lv_obj_add_flag(tools_page_, LV_OBJ_FLAG_HIDDEN);
    }

    void OpenTools(int mode) {
        DisplayLockGuard lock(this);
        if (!lock) return;
        if (!tools_page_) {
            tools_page_ = lv_obj_create(lv_layer_top());
            lv_obj_set_size(tools_page_, 466, 466);
            lv_obj_center(tools_page_);
            lv_obj_set_style_bg_color(tools_page_, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(tools_page_, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(tools_page_, 0, 0);
            lv_obj_remove_flag(tools_page_, LV_OBJ_FLAG_SCROLLABLE);
            BuildFocusDial();
            tools_title_ = lv_label_create(tools_page_);
            lv_obj_set_style_text_color(tools_title_, lv_color_hex(0xaaaaaa), 0);
            lv_obj_align(tools_title_, LV_ALIGN_CENTER, 0, -100);
            tools_value_ = lv_label_create(tools_page_);
            lv_obj_set_width(tools_value_, 270);
            lv_label_set_long_mode(tools_value_, LV_LABEL_LONG_WRAP);
            lv_obj_set_style_text_align(tools_value_, LV_TEXT_ALIGN_CENTER, 0);
            volume_label_ = lv_label_create(tools_page_);
            lv_obj_set_style_text_color(volume_label_, lv_color_white(), 0);
            lv_obj_align(volume_label_, LV_ALIGN_CENTER, 0, 42);
            ScaleLabel(volume_label_, 390);
            volume_slider_ = lv_slider_create(tools_page_);
            lv_obj_set_size(volume_slider_, 228, 12);
            lv_obj_align(volume_slider_, LV_ALIGN_CENTER, 0, 78);
            lv_obj_set_style_bg_color(volume_slider_, lv_color_hex(0x303542), LV_PART_MAIN);
            lv_obj_set_style_bg_color(volume_slider_, lv_color_hex(0xb2c2ff), LV_PART_INDICATOR);
            tools_hint_ = lv_label_create(tools_page_);
            
            lv_obj_set_style_text_color(tools_hint_, lv_color_hex(0xaaaaaa), 0);
            lv_obj_align(tools_hint_, LV_ALIGN_CENTER, 0, 75);
            lv_obj_set_style_text_color(tools_value_, lv_color_white(), 0);
            lv_obj_align(tools_value_, LV_ALIGN_CENTER, 0, -50);
            tools_timer_ = lv_timer_create([](lv_timer_t* timer) {
                static_cast<CustomLcdDisplay*>(lv_timer_get_user_data(timer))->RefreshTools();
            }, 85, this);
        }
        tool_mode_ = mode;
        const bool focus = mode == 0;
        if (mode == 4) {
            lv_obj_remove_flag(volume_slider_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(volume_label_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(volume_slider_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(volume_label_, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_remove_flag(focus_ring_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_arc_opa(focus_ring_, focus ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(focus_ring_, focus ? lv_color_hex(0x222632) : lv_color_hex(0x171b25), LV_PART_MAIN);
        lv_obj_set_style_arc_width(focus_ring_, focus ? 7 : 3, LV_PART_MAIN);
        if (focus) {
            lv_obj_remove_flag(focus_face_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(focus_face_, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_align(tools_title_, LV_ALIGN_CENTER, 0, focus ? -123 : -125);
        lv_obj_align(tools_value_, LV_ALIGN_CENTER, 0, focus ? 70 : mode == 4 ? -50 : -5);
        lv_obj_align(tools_hint_, LV_ALIGN_CENTER, 0, focus ? 129 : mode == 4 ? 130 : 125);
        lv_obj_update_layout(tools_page_);
        lv_obj_set_style_transform_pivot_x(tools_value_, lv_pct(50), 0);
        lv_obj_set_style_transform_pivot_y(tools_value_, lv_pct(50), 0);
        lv_obj_set_style_transform_pivot_x(tools_title_, lv_pct(50), 0);
        lv_obj_set_style_transform_pivot_y(tools_title_, lv_pct(50), 0);
        ScaleLabel(tools_title_, 500);
        ScaleLabel(tools_value_, focus ? 730 : mode == 4 ? 450 : mode == 3 ? 340 : 800);
        status_refresh_us_ = 0;
        const char* titles[] = {"Focus", "Stopwatch", "Counter", "To-do", "Status"};
        lv_label_set_text(tools_title_, titles[mode]);
        const char* hints[] = {"Tap: start/pause | Hold: reset",
            "Tap: start/pause | Swipe up: counter",
            "Tap: count | Hold: reset",
            "Say: ji yi xia, then your note", "Swipe: tools and notes"};
        lv_label_set_text(tools_hint_, hints[mode]);
        if (mode == 3 && GetTheme()) {
            auto* theme = static_cast<LvglTheme*>(GetTheme());
            lv_obj_set_style_text_font(tools_value_, theme->text_font()->font(), 0);
        } else {
            lv_obj_remove_local_style_prop(tools_value_, LV_STYLE_TEXT_FONT, 0);
        }
        lv_obj_remove_flag(tools_page_, LV_OBJ_FLAG_HIDDEN);
        RefreshTools();
    }

    int ReadWorkbenchBattery() { DisplayLockGuard lock(this); return BatteryPercent(); }
    void ResetFocusTimer() {
        focus_started_us_ = -1;
        focus_elapsed_us_ = 0;
        editing_focus_ = false;
    }

    void CancelFocusFromWorkbench() {
        DisplayLockGuard lock(this);
        ResetFocusTimer();
        RefreshTools();
    }

    void ApplyFocusCommand(bool start) {
        DisplayLockGuard lock(this);
        const auto now = esp_timer_get_time();
        const int64_t total = focus_minutes_ * kMinuteUs;
        if (start && focus_started_us_ < 0) {
            if (focus_elapsed_us_ >= total) focus_elapsed_us_ = 0;
            focus_started_us_ = now;
        } else if (!start && focus_started_us_ >= 0) {
            focus_elapsed_us_ = std::min(total, focus_elapsed_us_ + now - focus_started_us_);
            focus_started_us_ = -1;
        }
        RefreshTools();
    }

    void HandleTouch(int dx, int dy, int64_t held_us, int x0, int y0) {
        DisplayLockGuard lock(this);
        auto& app = Application::GetInstance();
        const auto state = app.GetDeviceState();
        const bool swiped = std::max(std::abs(dx), std::abs(dy)) >= 54;
        const bool horizontal = std::abs(dx) > std::abs(dy);
        if (wifi_ui_ != nullptr && wifi_ui_->IsActive()) return;
        if (music_page_ && !lv_obj_has_flag(music_page_, LV_OBJ_FLAG_HIDDEN)) {
            if (swiped && horizontal && dx < 0) {
                CloseMusic();
            } else if (!swiped) {
                auto& remote = XiaofeiMediaRemote::GetInstance();
                if (y0 >= 280 && y0 <= 375) {
                    if (x0 >= 85 && x0 < 170) remote.Send(XiaofeiMediaRemote::Key::Previous);
                    else if (x0 >= 180 && x0 <= 285) {
                        remote.Send(XiaofeiMediaRemote::Key::PlayPause);
                    }
                    else if (x0 > 300 && x0 <= 385) remote.Send(XiaofeiMediaRemote::Key::Next);
                } else if (y0 >= 380 && y0 <= 445) {
                    if (x0 >= 145 && x0 <= 215) remote.Send(XiaofeiMediaRemote::Key::VolumeDown);
                    else if (x0 >= 250 && x0 <= 320) remote.Send(XiaofeiMediaRemote::Key::VolumeUp);
                }
            }
            return;
        }
        if (state == kDeviceStateWifiConfiguring) {
            if (!swiped) OpenWifiSetup();
            return;
        }
        if (state == kDeviceStateNotifying && !swiped && held_us > 700000) {
            app.ToggleChatState();
            return;
        }
        const bool voice_dialog = state == kDeviceStateConnecting ||
            state == kDeviceStateSpeaking || state == kDeviceStateListening;
        if (voice_dialog && (!voice_focus_open_ || (swiped && horizontal && dx < 0))) {
            CloseTools();
            if (swiped && horizontal && dx < 0) app.CancelConversation();
            return;
        }
        if (app.GetDeviceState() != kDeviceStateIdle &&
            app.GetDeviceState() != kDeviceStateSpeaking &&
            app.GetDeviceState() != kDeviceStateListening) {
            CloseTools();
            return;
        }

        if (tools_page_ && !lv_obj_has_flag(tools_page_, LV_OBJ_FLAG_HIDDEN)) {
            if (tool_mode_ == 4 && !swiped && held_us > 700000 && y0 < 240) {
                CloseTools();
                OpenWifiSetup();
                return;
            }
            if (workbench_qr_ && !lv_obj_has_flag(workbench_qr_, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_add_flag(workbench_qr_, LV_OBJ_FLAG_HIDDEN);
                return;
            }
            if (tool_mode_ == 4 && !swiped && y0 > 344 && workbench_url_[0]) {
                if (!workbench_qr_) {
                    workbench_qr_ = lv_qrcode_create(tools_page_);
                    lv_qrcode_set_size(workbench_qr_, 222);
                    lv_obj_set_style_border_color(workbench_qr_, lv_color_white(), 0);
                    lv_obj_set_style_border_width(workbench_qr_, 10, 0);
                    lv_obj_center(workbench_qr_);
                }
                const std::string pairing_url = std::string(workbench_url_) + "#xiaofei=" + XIAOFEI_WORKBENCH_KEY;
                if (lv_qrcode_update(workbench_qr_, pairing_url.data(), pairing_url.size()) == LV_RESULT_OK) {
                    lv_obj_remove_flag(workbench_qr_, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_move_foreground(workbench_qr_);
                }
                return;
            }
            if (tool_mode_ == 4 && y0 >= 286 && y0 <= 337 && x0 >= 95 && x0 <= 371 &&
                std::abs(dy) < 55) {
                const int volume = std::clamp((x0 + dx - 119) * 100 / 228, 0, 100);
                lv_slider_set_value(volume_slider_, volume, LV_ANIM_OFF);
                lv_label_set_text_fmt(volume_label_, "Volume  %d%%", volume);
                app.Schedule([volume] { Board::GetInstance().GetAudioCodec()->SetOutputVolume(volume); });
                return;
            } else if (swiped) {
                switch (tool_mode_) {
                    case 0:
                        if (horizontal && dx > 0) CloseTools();
                        break;
                    case 4:
                        if (!horizontal && dy < 0) CloseTools();
                        else if (!horizontal) {
                            CloseTools();
                            OpenWifiSetup();
                        }
                        else {
                            counter_from_stopwatch_ = false;
                            OpenTools(dx < 0 ? 1 : 2);
                        }
                        break;
                    case 1:
                        if (horizontal && dx > 0) OpenTools(4);
                        else if (!horizontal && dy < 0) {
                            counter_from_stopwatch_ = true;
                            OpenTools(2);
                        }
                        break;
                    case 2:
                        if (counter_from_stopwatch_ && !horizontal && dy > 0) OpenTools(1);
                        else if (!counter_from_stopwatch_ && horizontal && dx < 0) OpenTools(4);
                        break;
                    case 3:
                        if (!horizontal && dy > 0) CloseTools();
                        else if (horizontal && !todos_.empty()) {
                            const size_t step = dx < 0 ? 1 : todos_.size() - 1;
                            todo_index_ = (todo_index_ + step) % todos_.size();
                        }
                        break;
                }
            } else if (tool_mode_ == 0 && editing_focus_) {
                if (y0 < 317 || y0 > 402) return;
                if (x0 < 204) {
                    draft_minutes_ = std::max(1, draft_minutes_ - 1);
                } else if (x0 > 262) {
                    draft_minutes_ = std::min(120, draft_minutes_ + 1);
                } else {
                    focus_minutes_ = draft_minutes_;
                    focus_elapsed_us_ = 0;
                    focus_started_us_ = -1;
                    editing_focus_ = false;
                    const int minutes = focus_minutes_;
                    app.Schedule([minutes] { Settings("xiaofei_focus", true).SetInt("minutes", minutes); });
                }
            } else if (tool_mode_ == 0 && held_us > 700000) {
                ResetFocusTimer();
                draft_minutes_ = focus_minutes_;
                editing_focus_ = true;
            } else if (tool_mode_ == 3 && !todos_.empty()) {
                if (held_us > 700000) {
                    if (!todos_[todo_index_].done) return;
                    todos_.erase(todos_.begin() + todo_index_);
                    if (todo_index_ >= todos_.size()) todo_index_ = 0;
                } else {
                    todos_[todo_index_].done = !todos_[todo_index_].done;
                }
                SaveTodos();
            } else if (tool_mode_ >= 3) {
                return;
            } else if (held_us > 700000) {
                if (tool_mode_ == 2) count_ = 0;
                else { Elapsed() = 0; Started() = -1; }
            } else if (tool_mode_ == 2) {
                ++count_;
            } else if (Started() >= 0) {
                Elapsed() += esp_timer_get_time() - Started();
                Started() = -1;
            } else {
                if (tool_mode_ == 0 && Elapsed() >= focus_minutes_ * kMinuteUs) Elapsed() = 0;
                Started() = esp_timer_get_time();
            }
            RefreshTools();
        } else if (swiped && app.GetDeviceState() == kDeviceStateIdle) {
            if (horizontal && dx > 0) OpenMusic();
            else if (horizontal) OpenTools(0);
            else if (dy > 0) OpenTools(4);
            else OpenTools(3);
        } else if (!swiped && held_us > 700000 && state == kDeviceStateIdle) {
            app.ToggleChatState();
        } else if (!swiped) {
            ShowHomeTap(x0, y0);
        }
    }

    void SetChatMessage(const char* role, const char* content) override {
        SpiLcdDisplay::SetChatMessage(role, content);
        if (!role || !content || std::string_view(role) != "user") return;
        std::string_view text(content);
        const int minutes = XiaofeiVoiceTimerMinutes(text);
        if (minutes > 0) {
            DisplayLockGuard lock(this);
            focus_minutes_ = minutes;
            focus_elapsed_us_ = 0;
            focus_started_us_ = esp_timer_get_time();
            editing_focus_ = false;
            voice_focus_open_ = true;
            OpenTools(0);
            ESP_LOGI(TAG, "Voice countdown started: %d minutes", minutes);
            return;
        }
        const std::string_view prefix = text.starts_with("添加待办") ? "添加待办" : "记一下";
        if (!text.starts_with(prefix)) return;
        text.remove_prefix(prefix.size());
        if (text.starts_with("，")) text.remove_prefix(std::string_view("，").size());
        AddTodo(text);
    }

    std::string AddTodo(std::string_view text) {
        const auto first = text.find_first_not_of(" \t\r\n");
        if (first == std::string_view::npos) return "请提供待办内容。";
        text = text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
        if (text.size() > 200) return "待办内容太长，请缩短后重试。";
        DisplayLockGuard lock(this);
        if (!lock) return "设备正忙，请稍后再试。";
        std::string task(text);
        std::replace(task.begin(), task.end(), '\n', ' ');
        const auto existing = std::find_if(todos_.begin(), todos_.end(), [&task](const Todo& item) {
            return !item.done && item.text == task;
        });
        if (existing != todos_.end()) return "这条待办已经在列表中。";
        if (todos_.size() >= 16) {
            auto done = std::find_if(todos_.begin(), todos_.end(), [](const Todo& item) { return item.done; });
            if (done == todos_.end()) return "待办列表已满，请先完成或清理一条。";
            todos_.erase(done);
        }
        todos_.push_back({std::move(task), false});
        todo_index_ = todos_.size() - 1;
        SaveTodos();
        RefreshTools();
        return "已添加到小菲的待办列表。";
    }

    void AnimateFace() {
        const auto state = Application::GetInstance().GetDeviceState();
        const bool state_changed = (state != shown_state_);
        if (state_changed && state != kDeviceStateIdle &&
            (!voice_focus_open_ || state == kDeviceStateConnecting))
            CloseTools();
        if (state_changed) {
            UpdateStartupPanel(state);
            if (state == kDeviceStateWifiConfiguring) OpenWifiSetup();
        }
        shown_state_ = state;
        const bool home_visible = state == kDeviceStateIdle &&
            !(tools_page_ && !lv_obj_has_flag(tools_page_, LV_OBJ_FLAG_HIDDEN)) &&
            !(music_page_ && !lv_obj_has_flag(music_page_, LV_OBJ_FLAG_HIDDEN)) &&
            !(wifi_ui_ && wifi_ui_->IsActive());
        const int64_t now = esp_timer_get_time();
        AnimateCompanionFace(home_visible, now);
        if (tap_feedback_ && !lv_obj_has_flag(tap_feedback_, LV_OBJ_FLAG_HIDDEN)) {
            const int64_t age = esp_timer_get_time() - last_tap_us_;
            const bool tools_open = tools_page_ && !lv_obj_has_flag(tools_page_, LV_OBJ_FLAG_HIDDEN);
            if (age >= (heart_tap_ ? 1250000 : 800000) || state != kDeviceStateIdle || tools_open) {
                lv_obj_add_flag(tap_feedback_, LV_OBJ_FLAG_HIDDEN);
            } else if (!heart_tap_) {
                DrawSoftFace(age);
            } else {
                const int bounce = age < 175000 ? static_cast<int>(age / 3000) :
                    static_cast<int>(std::max<int64_t>(0, 430000 - age) / 4500);
                lv_image_set_scale(tap_face_, 355 + bounce);
                lv_obj_set_style_translate_y(tap_face_, -bounce / 3, 0);
            }
        }
        if (home_visible || !emoji_image_ || lv_obj_has_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN)) return;
        const int phase = static_cast<int>((now / 1000) % 3200);
        const int breath = phase < 1600 ? phase / 190 : (3200 - phase) / 190;
        const int64_t since_tap = now - last_tap_us_;
        const int lift = since_tap < 360000 ? static_cast<int>((360000 - since_tap) / 30000) : 0;
        lv_image_set_scale(emoji_image_, 355 + 3 * lift);
        lv_obj_set_style_translate_y(emoji_image_, -breath - lift, 0);
        lv_obj_set_style_translate_x(emoji_image_, state == kDeviceStateListening ? 4 : 0, 0);
    }

    static void my_draw_event_cb(lv_event_t *e) {
        lv_area_t *area = (lv_area_t *) lv_event_get_param(e);

        uint16_t x1 = area->x1;
        uint16_t x2 = area->x2;
        uint16_t y1 = area->y1;
        uint16_t y2 = area->y2;

        // Round area for better performance
        area->x1 = (x1 >> 1) << 1;
        area->y1 = (y1 >> 1) << 1;
        area->x2 = ((x2 >> 1) << 1) + 1;
        area->y2 = ((y2 >> 1) << 1) + 1;
    }

    void SetMIRROR_XY(uint8_t mirror) {
        uint32_t lcd_cmd = 0x36;
        lcd_cmd &= 0xff;
        lcd_cmd <<= 8;
        lcd_cmd |= 0x02 << 24;
        uint8_t param = mirror;
        esp_lcd_panel_io_tx_param(io_handle_, lcd_cmd, &param, 1);
    }

    CustomLcdDisplay(esp_lcd_panel_io_handle_t io_handle, esp_lcd_panel_handle_t panel_handle, int width, int height, int offset_x, int offset_y, bool mirror_x, bool mirror_y, bool swap_xy) : 
    SpiLcdDisplay(io_handle, panel_handle, width, height, offset_x, offset_y, mirror_x, mirror_y, swap_xy), 
    io_handle_(io_handle) {
        // Note: UI customization should be done in SetupUI(), not in constructor
        // to ensure lvgl objects are created before accessing them
        SetMIRROR_XY(0xC0); // Rotate 180 degrees - this is safe as it only operates on hardware
    }

    virtual void SetupUI() override {
        // Call parent SetupUI() first to create all lvgl objects
        SpiLcdDisplay::SetupUI();

        DisplayLockGuard lock(this);
        if (emoji_box_) lv_obj_set_scrollbar_mode(emoji_box_, LV_SCROLLBAR_MODE_OFF);
        lv_display_add_event_cb(display_, my_draw_event_cb, LV_EVENT_INVALIDATE_AREA, NULL);
        lv_obj_invalidate(lv_screen_active());
        Settings notes("xiaofei_notes");
        const auto saved_todos = notes.GetString("todos", "missing");
        if (saved_todos == "missing") {
            auto latest = notes.GetString("latest");
            if (!latest.empty()) todos_.push_back({std::move(latest), false});
        } else {
            size_t start = 0;
            while (start < saved_todos.size() && todos_.size() < 16) {
                const auto end = saved_todos.find('\n', start);
                if (end == std::string::npos) break;
                if (end > start + 1) todos_.push_back({saved_todos.substr(start + 1, end - start - 1), saved_todos[start] == '1'});
                start = end + 1;
            }
        }
        focus_minutes_ = std::clamp<int>(Settings("xiaofei_focus").GetInt("minutes", 25), 1, 120);
        startup_panel_ = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(startup_panel_);
        lv_obj_remove_flag(startup_panel_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(startup_panel_, 466, 466);
        lv_obj_center(startup_panel_);
        lv_obj_set_style_bg_color(startup_panel_, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(startup_panel_, LV_OPA_COVER, 0);
        auto* face = lv_label_create(startup_panel_);
        lv_label_set_text(face, "|      |");
        lv_obj_set_style_text_color(face, lv_color_white(), 0);
        lv_obj_align(face, LV_ALIGN_CENTER, 0, -28);
        ScaleLabel(face, 900);
        startup_hint_ = lv_label_create(startup_panel_);
        lv_obj_set_style_text_color(startup_hint_, lv_color_white(), 0);
        lv_obj_set_style_text_align(startup_hint_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(startup_hint_, LV_ALIGN_CENTER, 0, 65);
        UpdateStartupPanel(Application::GetInstance().GetDeviceState());
        wifi_ui_ = new WifiSetupUI(this, &wifi_touch_);
        lv_timer_create([](lv_timer_t* timer) {
            static_cast<CustomLcdDisplay*>(lv_timer_get_user_data(timer))->AnimateFace();
        }, 33, this);
    }
};

class CustomBoard : public WifiBoard {
  private:
    i2c_master_bus_handle_t   i2c_bus_;
    Button                    boot_button_;
    Button                    pwr_button_;
    esp_lcd_panel_handle_t    panel_handle = NULL;
    esp_lcd_panel_io_handle_t io_handle    = NULL;
    CustomLcdDisplay         *display_;
    lv_indev_t               *touch_indev           = NULL;
    i2c_master_dev_handle_t   disp_touch_dev_handle = NULL;
    std::atomic<bool> tof_task_active_{false};
    std::atomic<bool> tof_stop_requested_{false};
    bool tof_trace_requested_ = false;
    std::atomic<bool> perception_paused_{false};
    std::atomic<bool> perception_diagnostics_{false};
    std::atomic<bool> greeting_eligible_{false};
    std::atomic<bool> greeting_started_{false};
    xiaofei::Behavior behavior_;
    xiaofei::GreetingRotation<5> greeting_rotation_;

    xiaofei::Observation ObserveDistance(const xiaofei::Perception& perception, uint16_t raw_mm, bool valid) {
        using C = xiaofei::PerceptionConfig;
        using B = xiaofei::BehaviorConfig;
        using E = xiaofei::TargetEvidence;
        const auto filtered = perception.distance_mm();
        const int presence_limit = C::kAwayMm +
            (behavior_.target_present() ? C::kHysteresisMm : -C::kHysteresisMm);
        const bool present = valid && filtered != 0 && filtered <= presence_limit;
        const bool near = present && filtered <= B::kGreetingNearMm && raw_mm <= B::kGreetingNearMm;
        const auto target = present ? E::Present :
            filtered == 0 && !perception.confirmed_no_target() ? E::Unknown : E::Absent;
        return {xiaofei::SensorSource::TimeOfFlight, xiaofei::SensorHealth::Available,
                target, near, filtered, esp_timer_get_time()};
    }

    void UpdateBehavior(const xiaofei::Observation& observation) {
        using E = xiaofei::TargetEvidence;
        if (observation.health == xiaofei::SensorHealth::Unavailable) {
            greeting_eligible_.store(false);
            behavior_.SensorUnavailable();
            return;
        }
        if (observation.target == E::Unknown) {
            greeting_eligible_.store(false);
            behavior_.Suspend();
            return;
        }
        const bool present = observation.target == E::Present;
        const bool near = present && observation.near;
        greeting_eligible_.store(near);
        const auto update = behavior_.Observe(present, near, observation.at_us);
        if (update.event != xiaofei::TargetEvent::None) {
            ESP_LOGI(TAG, "Behavior event=%s filtered_mm=%u", xiaofei::TargetEventName(update.event),
                     static_cast<unsigned>(observation.distance_mm));
        }
        if (!update.greet) return;
        Application::GetInstance().Schedule([this] {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() != kDeviceStateIdle || !greeting_eligible_.load() ||
                perception_paused_.load() || !display_->IsPerceptionHomeVisible()) {
                ESP_LOGI(TAG, "Behavior greeting skipped: device busy or target unavailable");
                return;
            }
            const auto* greeting = greeting_rotation_.Next(kLocalGreetings, esp_random);
            if (!greeting) {
                ESP_LOGI(TAG, "Behavior greeting skipped: voice clips pending review");
                return;
            }
            if (!app.TryPlayLocalNotification(greeting->audio)) {
                ESP_LOGI(TAG, "Behavior greeting skipped: audio busy");
                return;
            }
            greeting_rotation_.Commit();
            greeting_started_.store(true);
            ESP_LOGI(TAG, "Behavior greeting started clip=%s", greeting->id);
        });
    }

    bool InitializeTofSensor(VL53L0X& sensor) {
        using Config = xiaofei::PerceptionConfig;
        sensor.setTimeout(150);
        if (!sensor.init() || sensor.last_status != ESP_OK) return false;
        if (!sensor.setMeasurementTimingBudget(Config::kTimingBudgetUs)) return false;
        const auto budget = sensor.getMeasurementTimingBudget();
        const auto signal = sensor.getSignalRateLimit();
        const auto pre = sensor.getVcselPulsePeriod(VL53L0X::VcselPeriodPreRange);
        const auto final = sensor.getVcselPulsePeriod(VL53L0X::VcselPeriodFinalRange);
        if (sensor.last_status != ESP_OK) return false;
        printf("TOF PROFILE requested_us=%d readback_us=%lu signal_limit_mcps=%.3f vcsel_pre=%u vcsel_final=%u\n",
               Config::kTimingBudgetUs, static_cast<unsigned long>(budget),
               static_cast<double>(signal), static_cast<unsigned>(pre), static_cast<unsigned>(final));
        return true;
    }

    void RunPerception() {
        using Config = xiaofei::PerceptionConfig;
        for (;;) {
            if (perception_paused_.load() ||
                Application::GetInstance().GetDeviceState() != kDeviceStateIdle ||
                tof_task_active_.exchange(true)) {
                vTaskDelay(pdMS_TO_TICKS(Config::kSamplePeriodMs));
                continue;
            }
            const bool fault = PerceptionSession();
            tof_task_active_.store(false);
            vTaskDelay(pdMS_TO_TICKS(fault ? Config::kRetryMs : Config::kSamplePeriodMs));
        }
    }

    bool PerceptionSession() {
        using Config = xiaofei::PerceptionConfig;
        i2c_device_config_t config = {};
        config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        config.device_address = 0x29;
        config.scl_speed_hz = 100000;
        i2c_master_dev_handle_t device = nullptr;
        const auto added = i2c_master_bus_add_device(i2c_bus_, &config, &device);
        if (added != ESP_OK) {
            ESP_LOGW(TAG, "Perception attach failed: %s", esp_err_to_name(added));
            return true;
        }
        VL53L0X sensor(device);
        sensor.verify_freshness = true;
        xiaofei::Perception perception;
        bool fault = !InitializeTofSensor(sensor);
        if (fault) {
            ESP_LOGW(TAG, "Perception init failed: %s", esp_err_to_name(sensor.last_status));
        } else {
            ESP_LOGI(TAG, "Perception sensor ready");
        }
        int timeouts = 0;
        bool suspended = false;
        while (!fault && !perception_paused_.load()) {
            if (greeting_started_.exchange(false)) behavior_.StartCooldown(esp_timer_get_time());
            if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
                perception = {};
                display_->SetPresence(perception.state());
                display_->SetEmptyField(false);
                behavior_.Suspend();
                greeting_eligible_.store(false);
                suspended = true;
                vTaskDelay(pdMS_TO_TICKS(Config::kSamplePeriodMs));
                continue;
            }
            const auto previous = perception.state();
            const int64_t started = esp_timer_get_time();
            const uint16_t distance = sensor.readRangeSingleMillimeters();
            const bool timed_out = sensor.timeoutOccurred();
            if (sensor.last_status != ESP_OK) {
                ESP_LOGW(TAG, "Perception I2C fault: %s", esp_err_to_name(sensor.last_status));
                fault = true;
            } else if (timed_out) {
                perception.ResetWindow();
                display_->SetEmptyField(false);
                behavior_.Suspend();
                greeting_eligible_.store(false);
                fault = ++timeouts >= Config::kTimeoutLimit;
                if (fault) ESP_LOGW(TAG, "Perception measurement timeout limit");
            } else if (!sensor.fresh_result) {
                ESP_LOGW(TAG, "Perception interrupt freshness check failed");
                fault = true;
            } else {
                timeouts = 0;
                if (suspended) {
                    ESP_LOGI(TAG, "Behavior sensing resumed");
                    suspended = false;
                }
                if (sensor.hardware_range_status == 11) perception.OnDistance(distance);
                else perception.OnNoTarget();
                if (previous != perception.state()) {
                    ESP_LOGI(TAG, "Perception state %s -> %s, filtered_mm=%u", xiaofei::Emotion(previous),
                             xiaofei::Emotion(perception.state()), static_cast<unsigned>(perception.distance_mm()));
                    display_->SetPresence(perception.state());
                }
                const bool valid = sensor.hardware_range_status == 11 &&
                    distance >= Config::kMinValidMm && distance <= Config::kMaxValidMm;
                const bool clear = perception.confirmed_no_target() ||
                    (valid && distance > Config::kAwayMm + Config::kHysteresisMm &&
                     perception.distance_mm() > Config::kAwayMm + Config::kHysteresisMm);
                display_->SetEmptyField(clear, esp_timer_get_time());
                UpdateBehavior(ObserveDistance(perception, distance, valid));
            }
            if (perception_diagnostics_.load()) {
                const auto elapsed = static_cast<long long>((esp_timer_get_time() - started) / 1000);
                if (sensor.last_status != ESP_OK || timed_out || !sensor.fresh_result) {
                    printf("TOF SAMPLE t_us=%lld status=%s elapsed_ms=%lld bus=%s\n",
                           static_cast<long long>(started), timed_out ? "timeout" : "fault", elapsed,
                           esp_err_to_name(sensor.last_status));
                } else {
                    const bool valid = sensor.hardware_range_status == 11 &&
                        distance >= Config::kMinValidMm && distance <= Config::kMaxValidMm;
                    printf("TOF SAMPLE t_us=%lld raw_mm=%u filtered_mm=%u filter_valid=%d status=%s raw_status=%u signal_q9_7=%u ambient_q9_7=%u spad_q8_8=%u elapsed_ms=%lld\n",
                           static_cast<long long>(started), static_cast<unsigned>(distance),
                           static_cast<unsigned>(perception.distance_mm()), perception.distance_mm() != 0,
                           valid ? "valid" : "invalid", static_cast<unsigned>(sensor.hardware_range_status),
                           static_cast<unsigned>(sensor.signal_q9_7), static_cast<unsigned>(sensor.ambient_q9_7),
                           static_cast<unsigned>(sensor.effective_spad_q8_8), elapsed);
                }
            }
            if (!fault) vTaskDelay(pdMS_TO_TICKS(Config::kSamplePeriodMs));
        }
        display_->SetPresence(xiaofei::Presence::Idle);
        display_->SetEmptyField(false);
        greeting_eligible_.store(false);
        UpdateBehavior({xiaofei::SensorSource::TimeOfFlight, xiaofei::SensorHealth::Unavailable,
                        xiaofei::TargetEvidence::Unknown, false, 0, esp_timer_get_time()});
        if (fault) ESP_LOGW(TAG, "Behavior sensing unavailable; assistant remains active");
        const auto removed = i2c_master_bus_rm_device(device);
        if (removed != ESP_OK) ESP_LOGE(TAG, "Perception cleanup failed: %s", esp_err_to_name(removed));
        return fault || removed != ESP_OK;
    }

    void InitializeI2c() {
        i2c_master_bus_config_t i2c_bus_cfg      = {};
        i2c_bus_cfg.i2c_port                     = I2C_NUM_0;
        i2c_bus_cfg.sda_io_num                   = AUDIO_CODEC_I2C_SDA_PIN;
        i2c_bus_cfg.scl_io_num                   = AUDIO_CODEC_I2C_SCL_PIN;
        i2c_bus_cfg.clk_source                   = I2C_CLK_SRC_DEFAULT;
        i2c_bus_cfg.glitch_ignore_cnt            = 7;
        i2c_bus_cfg.intr_priority                = 0;
        i2c_bus_cfg.trans_queue_depth            = 0;
        i2c_bus_cfg.flags.enable_internal_pullup = 1;
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
    }

    void SetDispbacklight(uint8_t backlight) {
        uint32_t lcd_cmd = 0x51;
        lcd_cmd &= 0xff;
        lcd_cmd <<= 8;
        lcd_cmd |= 0x02 << 24;
        uint8_t param = backlight;
        esp_lcd_panel_io_tx_param(io_handle, lcd_cmd, &param, 1);
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto &app = Application::GetInstance();
            // During startup (before connected), pressing BOOT button enters Wi-Fi config mode without reboot
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });

        pwr_button_.OnLongPress([this]() {
            GetDisplay()->SetChatMessage("system", "OFF");
            vTaskDelay(pdMS_TO_TICKS(1000));
            gpio_set_level(PWR_EN_GPIO, 0);
        });
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.data0_io_num     = LCD_D0;
        buscfg.data1_io_num     = LCD_D1;
        buscfg.sclk_io_num      = LCD_PCLK;
        buscfg.data2_io_num     = LCD_D2;
        buscfg.data3_io_num     = LCD_D3;
        buscfg.max_transfer_sz  = EXAMPLE_LCD_H_RES * EXAMPLE_LCD_V_RES * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeLcdDisplay() {
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num                   = LCD_CS;
        io_config.dc_gpio_num                   = GPIO_NUM_NC;
        io_config.spi_mode                      = 0;
        io_config.pclk_hz                       = 40 * 1000 * 1000;
        io_config.trans_queue_depth             = 8;
        io_config.on_color_trans_done           = NULL;
        io_config.user_ctx                      = NULL;
        io_config.lcd_cmd_bits                  = 32;
        io_config.lcd_param_bits                = 8;
        io_config.flags.quad_mode               = true;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &io_handle));

        sh8601_vendor_config_t vendor_config    = {};
        vendor_config.init_cmds                 = lcd_init_cmds;
        vendor_config.init_cmds_size            = sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]);
        vendor_config.flags.use_qspi_interface = 1;

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num             = LCD_RST;
        panel_config.rgb_ele_order              = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel             = 16;
        panel_config.vendor_config              = &vendor_config;

        ESP_ERROR_CHECK(esp_lcd_new_panel_sh8601(io_handle, &panel_config, &panel_handle));
        esp_lcd_panel_set_gap(panel_handle, 0x06, 0x00);
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_handle));
        ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));

        display_ = new CustomLcdDisplay(io_handle, panel_handle, EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    static esp_err_t WorkbenchPage(httpd_req_t* req) {
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        return httpd_resp_send(req, kWorkbenchPage, HTTPD_RESP_USE_STRLEN);
    }

    static esp_err_t WorkbenchSnapshot(httpd_req_t* req) {
        auto* board = static_cast<CustomBoard*>(req->user_ctx);
        std::string jpeg;
        ESP_LOGI(TAG, "Snapshot requested");
        if (!board->display_->WifiDebugSnapshot(jpeg)) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Snapshot failed");
        }
        ESP_LOGI(TAG, "Snapshot ready: %u bytes", static_cast<unsigned>(jpeg.size()));
        httpd_resp_set_type(req, "image/jpeg");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return httpd_resp_send(req, jpeg.data(), jpeg.size());
    }

    static esp_err_t WorkbenchApi(httpd_req_t* req) {
        auto* board = static_cast<CustomBoard*>(req->user_ctx);
        char key[48] = {};
        if (httpd_req_get_hdr_value_str(req, "X-Xiaofei-Key", key, sizeof(key)) != ESP_OK ||
            std::string_view(key) != XIAOFEI_WORKBENCH_KEY) {
            return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Forbidden");
        }
        char body[224] = {};
        if (req->content_len == 0 || req->content_len >= sizeof(body)) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad command");
        }
        size_t offset = 0;
        while (offset < req->content_len) {
            const int n = httpd_req_recv(req, body + offset, req->content_len - offset);
            if (n <= 0) return ESP_FAIL;
            offset += n;
        }
        const std::string_view command(body, offset);
        auto& app = Application::GetInstance();
        if (command == "wifi-state") {
            const std::string state = board->display_->WifiDebugState();
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            return httpd_resp_send(req, state.c_str(), state.size());
        } else if (command == "wifi-open") {
            app.Schedule([board] { board->display_->OpenWifiSetup(); });
        } else if (command.starts_with("wifi-tap:")) {
            int x = 0;
            int y = 0;
            if (sscanf(command.data() + 9, "%d,%d", &x, &y) == 2) {
                app.Schedule([board, x, y] { board->display_->WifiDebugTap(x, y); });
            }
        } else if (command.starts_with("wifi-pass:")) {
            const std::string value(command.substr(10));
            app.Schedule([board, value] { board->display_->WifiDebugSetPassword(value); });
        } else if (command.starts_with("wifi-saved-add:")) {
            const std::string value(command.substr(15));
            const auto pos = value.find('|');
            if (pos != std::string::npos) {
                SsidManager::GetInstance().AddSsid(value.substr(0, pos), value.substr(pos + 1));
            }
        } else if (command == "wifi-saved-clear") {
            SsidManager::GetInstance().Clear();
        } else if (command == "focus-start" || command == "focus-pause") {
            const bool start = command == "focus-start";
            app.Schedule([board, start] { board->display_->ApplyFocusCommand(start); });
        } else if (command == "focus-cancel") {
            app.Schedule([board] { board->display_->CancelFocusFromWorkbench(); });
        } else if (command == "todo-list") {
            DisplayLockGuard lock(board->display_);
            if (!lock) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Display busy");
            auto* list = cJSON_CreateArray();
            if (!list) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
            for (const auto& todo : board->display_->todos_) {
                auto* item = cJSON_CreateObject();
                if (!item) break;
                cJSON_AddStringToObject(item, "text", todo.text.c_str());
                cJSON_AddBoolToObject(item, "done", todo.done);
                cJSON_AddItemToArray(list, item);
            }
            char* json = cJSON_PrintUnformatted(list);
            cJSON_Delete(list);
            if (!json) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
            httpd_resp_set_type(req, "application/json");
            const auto result = httpd_resp_sendstr(req, json);
            cJSON_free(json);
            return result;
        } else if (command.starts_with("todo-add:")) {
            const auto result = board->display_->AddTodo(command.substr(9));
            httpd_resp_set_type(req, "text/plain; charset=utf-8");
            return httpd_resp_sendstr(req, result.c_str());
        } else if (command == "media-playing" || command == "media-paused") {
            const bool playing = command == "media-playing";
            app.Schedule([board, playing] { board->display_->SetMusicPlaybackState(playing); });
            return httpd_resp_sendstr(req, "OK");
        } else if (command == "talk") {
            if (app.GetDeviceState() == kDeviceStateIdle) app.ToggleChatState();
        } else if (command == "end") {
            app.CancelConversation();
        } else if (command.starts_with("volume=")) {
            int volume = 0;
            const auto value = command.substr(7);
            if (value.empty() || value.size() > 3) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad volume");
            for (char c : value) {
                if (c < '0' || c > '9') return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad volume");
                volume = volume * 10 + c - '0';
            }
            if (volume > 100) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad volume");
            app.Schedule([board, volume] { board->GetAudioCodec()->SetOutputVolume(volume); });
        } else if (command != "status") {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad command");
        }
        wifi_ap_record_t ap = {};
        esp_wifi_sta_get_ap_info(&ap);
        char json[96];
        snprintf(json, sizeof(json), "{\"volume\":%d,\"rssi\":%d,\"battery\":%d}",
            board->GetAudioCodec()->output_volume(), ap.rssi, board->display_->ReadWorkbenchBattery());
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    }

    static void PrintSerialSnapshot(CustomBoard* board) {
        std::string jpeg;
        if (!board->display_->WifiDebugSnapshot(jpeg)) {
            printf("SHOTFAIL\n");
            return;
        }
        const size_t capacity = 4 * ((jpeg.size() + 2) / 3) + 4;
        unsigned char* encoded = static_cast<unsigned char*>(malloc(capacity));
        if (encoded == nullptr) {
            printf("SHOTFAIL\n");
            return;
        }
        size_t encoded_len = 0;
        const int rc = mbedtls_base64_encode(
            encoded, capacity, &encoded_len,
            reinterpret_cast<const unsigned char*>(jpeg.data()), jpeg.size());
        if (rc != 0) {
            free(encoded);
            printf("SHOTFAIL\n");
            return;
        }
        printf("SHOTBEGIN %u\n", static_cast<unsigned>(encoded_len));
        for (size_t offset = 0; offset < encoded_len; offset += 120) {
            const size_t chunk = std::min<size_t>(120, encoded_len - offset);
            printf("B64 %.*s\n", static_cast<int>(chunk),
                   reinterpret_cast<const char*>(encoded + offset));
            vTaskDelay(pdMS_TO_TICKS(4));
        }
        printf("SHOTEND\n");
        free(encoded);
    }

    void RunI2cDiagnostic(bool tof_only) {
        if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
            printf("I2C SKIP device must be idle\n");
            return;
        }
        constexpr uint8_t addresses[] = {0x15, 0x18, 0x29};
        constexpr uint32_t speeds[] = {100000, 50000};
        printf("I2C BEGIN mode=%s SDA=%d SCL=%d\n", tof_only ? "tof" : "baseline",
               gpio_get_level(AUDIO_CODEC_I2C_SDA_PIN), gpio_get_level(AUDIO_CODEC_I2C_SCL_PIN));
        unsigned acknowledgements = 0;
        unsigned nacks = 0;
        unsigned faults = 0;
        for (const uint32_t speed : speeds) {
            if (!tof_only && speed != 100000) break;
            i2c_device_config_t config = {};
            config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
            config.device_address = I2C_DEVICE_ADDRESS_NOT_USED;
            config.scl_speed_hz = speed;
            i2c_master_dev_handle_t device = nullptr;
            const auto added = i2c_master_bus_add_device(i2c_bus_, &config, &device);
            if (added != ESP_OK) {
                ++faults;
                printf("I2C ERROR add=%s\n", esp_err_to_name(added));
                break;
            }
            for (const uint8_t address : addresses) {
                if (tof_only && address != 0x29) continue;
                uint8_t address_byte = address << 1;
                i2c_operation_job_t jobs[3] = {};
                jobs[0].command = I2C_MASTER_CMD_START;
                jobs[1].command = I2C_MASTER_CMD_WRITE;
                jobs[1].write.ack_check = true;
                jobs[1].write.data = &address_byte;
                jobs[1].write.total_bytes = 1;
                jobs[2].command = I2C_MASTER_CMD_STOP;
                const auto result = i2c_master_execute_defined_operations(device, jobs, 3, 100);
                if (result == ESP_OK) ++acknowledgements;
                else if (result == ESP_ERR_INVALID_RESPONSE) ++nacks;
                else ++faults;
                printf("I2C address=0x%02X speed=%lu result=%s\n", address,
                       static_cast<unsigned long>(speed), esp_err_to_name(result));
                if (faults) break;
                vTaskDelay(1);
            }
            const auto removed = i2c_master_bus_rm_device(device);
            if (removed != ESP_OK) {
                ++faults;
                printf("I2C ERROR cleanup=%s\n", esp_err_to_name(removed));
            }
            if (faults) break;
        }
        printf("I2C END ack=%u nack=%u faults=%u SDA=%d SCL=%d\n",
               acknowledgements, nacks, faults,
               gpio_get_level(AUDIO_CODEC_I2C_SDA_PIN), gpio_get_level(AUDIO_CODEC_I2C_SCL_PIN));
    }

    void ReadTofIdentity() {
        if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
            printf("TOF ID SKIP device must be idle\n");
            return;
        }
        i2c_device_config_t config = {};
        config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        config.device_address = 0x29;
        config.scl_speed_hz = 100000;
        i2c_master_dev_handle_t device = nullptr;
        auto result = i2c_master_bus_add_device(i2c_bus_, &config, &device);
        if (result != ESP_OK) {
            printf("TOF ID ERROR add=%s\n", esp_err_to_name(result));
            return;
        }
        constexpr uint8_t model_register = 0xc0;
        constexpr uint8_t revision_register = 0xc2;
        uint8_t model = 0;
        uint8_t revision = 0;
        result = i2c_master_transmit_receive(device, &model_register, 1, &model, 1, 100);
        const auto revision_result = result == ESP_OK
            ? i2c_master_transmit_receive(device, &revision_register, 1, &revision, 1, 100) : result;
        const auto removed = i2c_master_bus_rm_device(device);
        printf("TOF ID model=0x%02X model_result=%s revision=0x%02X revision_result=%s cleanup=%s\n",
               model, esp_err_to_name(result), revision, esp_err_to_name(revision_result), esp_err_to_name(removed));
        if (result == ESP_OK && model == 0xee) printf("TOF ID matches VL53L0X\n");
    }

    void RunTofMeasurements(bool trace) {
        i2c_device_config_t config = {};
        config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        config.device_address = 0x29;
        config.scl_speed_hz = 100000;
        i2c_master_dev_handle_t device = nullptr;
        const auto added = i2c_master_bus_add_device(i2c_bus_, &config, &device);
        if (added != ESP_OK) {
            printf("TOF ERROR stage=attach result=%s\n", esp_err_to_name(added));
            return;
        }
        VL53L0X sensor(device);
        sensor.trace_registers = trace;
        if (!InitializeTofSensor(sensor)) {
            printf("TOF ERROR stage=init bus=%s\n", esp_err_to_name(sensor.last_status));
        } else {
            printf("TOF RANGE BEGIN address=0x29 period_ms=250\n");
            unsigned timeouts = 0;
            unsigned sample = 0;
            while (!tof_stop_requested_.load() &&
                   Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
                const uint16_t distance = sensor.readRangeSingleMillimeters();
                ++sample;
                if (sensor.last_status != ESP_OK) {
                    printf("TOF ERROR sample=%u bus=%s\n", sample, esp_err_to_name(sensor.last_status));
                    break;
                }
                if (sensor.timeoutOccurred()) {
                    printf("TOF RANGE sample=%u status=timeout\n", sample);
                    if (++timeouts >= 3) break;
                } else if (trace && !sensor.fresh_result) {
                    printf("TOF RANGE sample=%u status=unverified_freshness\n", sample);
                    break;
                } else {
                    timeouts = 0;
                    if (sensor.hardware_range_status == 11) {
                        printf("TOF RANGE sample=%u distance_mm=%u status=valid raw_status=%u\n",
                               sample, static_cast<unsigned>(distance), static_cast<unsigned>(sensor.hardware_range_status));
                    } else {
                        printf("TOF RANGE sample=%u status=invalid raw_status=%u raw_distance_mm=%u\n",
                               sample, static_cast<unsigned>(sensor.hardware_range_status), static_cast<unsigned>(distance));
                    }
                }
                vTaskDelay(pdMS_TO_TICKS(250));
            }
        }
        printf("TOF RANGE END cleanup=%s\n", esp_err_to_name(i2c_master_bus_rm_device(device)));
    }

    void StartTofMeasurements(bool trace) {
        if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle || tof_task_active_.exchange(true)) {
            printf("TOF BUSY\n");
            return;
        }
        tof_stop_requested_.store(false);
        tof_trace_requested_ = trace;
        if (xTaskCreate([](void* arg) {
                auto* board = static_cast<CustomBoard*>(arg);
                board->RunTofMeasurements(board->tof_trace_requested_);
                board->tof_task_active_.store(false);
                vTaskDelete(nullptr);
            }, "xiaofei_tof", 4096, this, 2, nullptr) != pdPASS) {
            tof_task_active_.store(false);
            printf("TOF ERROR stage=task result=ESP_ERR_NO_MEM\n");
        }
    }

    static void HandleSerialCommand(CustomBoard* board, const std::string& command) {
        if (command == "tof-diag on" || command == "tof-diag off") {
            board->perception_diagnostics_.store(command == "tof-diag on");
            printf("TOF DIAG %s\n", command == "tof-diag on" ? "on" : "off");
            return;
        }
        if (command == "tof-pause" || command == "tof-resume") {
            board->perception_paused_.store(command == "tof-pause");
            printf("TOF background %s\n", command == "tof-pause" ? "pause requested" : "resume requested");
            return;
        }
        if (command == "tof-range" || command == "tof-trace") {
            board->StartTofMeasurements(command == "tof-trace");
            return;
        }
        if (command == "tof-stop") {
            board->tof_stop_requested_.store(true);
            return;
        }
        if (command == "tof-id" || command == "i2c-scan" || command == "i2c-tof") {
            if (board->tof_task_active_.exchange(true)) {
                printf("TOF BUSY pause background or stop measurement first\n");
                return;
            }
            if (command == "tof-id") board->ReadTofIdentity();
            else board->RunI2cDiagnostic(command == "i2c-tof");
            board->tof_task_active_.store(false);
            return;
        }
        auto& app = Application::GetInstance();
        if (command == "open") {
            app.Schedule([board] { board->display_->OpenWifiSetup(); });
        } else if (command == "music") {
            app.Schedule([board] { board->display_->OpenMusic(); });
        } else if (command == "voice") {
            app.ToggleChatState();
        } else if (command == "media-state") {
            auto& remote = XiaofeiMediaRemote::GetInstance();
            printf("MEDIA ready=%d connected=%d\n", remote.IsReady(), remote.IsConnected());
        } else if (command == "media-test") {
            XiaofeiMediaRemote::GetInstance().Send(XiaofeiMediaRemote::Key::PlayPause);
        } else if (command == "music-tap") {
            app.Schedule([board] { board->display_->HandleTouch(0, 0, 100000, 233, 325); });
        } else if (command == "media-playing" || command == "media-paused") {
            const bool playing = command == "media-playing";
            app.Schedule([board, playing] { board->display_->SetMusicPlaybackState(playing); });
        } else if (command.starts_with("ui ")) {
            const std::string mode = command.substr(3);
            app.Schedule([board, mode] {
                if (mode == "home") board->display_->CloseTools();
                else if (mode == "focus") board->display_->OpenTools(0);
                else if (mode == "stopwatch") board->display_->OpenTools(1);
                else if (mode == "counter") board->display_->OpenTools(2);
                else if (mode == "note") board->display_->OpenTools(3);
                else if (mode == "status") board->display_->OpenTools(4);
            });
        } else if (command.starts_with("ui-swipe ")) {
            int dx = 0, dy = 0;
            if (sscanf(command.c_str() + 9, "%d,%d", &dx, &dy) == 2) {
                app.Schedule([board, dx, dy] {
                    board->display_->HandleTouch(dx, dy, 150000, 233, 200);
                });
            }
        } else if (command == "hide") {
            app.Schedule([board] { board->display_->CloseWifiSetup(); });
        } else if (command == "state") {
            printf("DBG %s\n", board->display_->WifiDebugState().c_str());
        } else if (command.starts_with("tap ")) {
            int x = 0;
            int y = 0;
            if (sscanf(command.c_str() + 4, "%d,%d", &x, &y) == 2) {
                board->display_->WifiDebugTap(x, y);
                printf("DBG tap %d %d\n", x, y);
            }
        } else if (command.starts_with("pass ")) {
            board->display_->WifiDebugSetPassword(command.substr(5));
            printf("DBG pass set\n");
        } else if (command == "shot") {
            PrintSerialSnapshot(board);
        } else if (command.starts_with("saved-add ")) {
            const std::string value = command.substr(10);
            const auto pos = value.find('|');
            if (pos != std::string::npos) {
                SsidManager::GetInstance().AddSsid(value.substr(0, pos), value.substr(pos + 1));
                printf("DBG saved add ok\n");
            }
        } else if (command == "saved-clear") {
            SsidManager::GetInstance().Clear();
            printf("DBG saved cleared\n");
        } else if (command == "reboot") {
            esp_restart();
        } else {
            printf("ERR unknown command\n");
        }
    }

    void InitializeSerialDebug() {
        xTaskCreate([](void* context) {
            auto* board = static_cast<CustomBoard*>(context);
            usb_serial_jtag_driver_config_t config = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
            if (usb_serial_jtag_driver_install(&config) != ESP_OK) {
                ESP_LOGE(TAG, "USB serial debug driver install failed");
                vTaskDelete(nullptr);
            }
            char buffer[64];
            std::string line;
            for (;;) {
                const int count =
                    usb_serial_jtag_read_bytes(buffer, sizeof(buffer), pdMS_TO_TICKS(50));
                for (int i = 0; i < count; ++i) {
                    const char c = buffer[i];
                    if (c == '\r') continue;
                    if (c == '\n') {
                        HandleSerialCommand(board, line);
                        line.clear();
                    } else if (line.size() < 160) {
                        line.push_back(c);
                    }
                }
            }
        }, "xiaofei_dbg", 8192, this, 2, nullptr);
    }

    void InitializeWorkbench() {        xTaskCreate([](void* context) {
            httpd_handle_t server = nullptr;
            for (;;) {
                const bool netif_ready =
                    esp_netif_get_handle_from_ifkey("WIFI_STA_DEF") != nullptr ||
                    esp_netif_get_handle_from_ifkey("WIFI_AP_DEF") != nullptr;
                if (!server && netif_ready) {
                    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
                    config.server_port = 8080;
                    config.ctrl_port = 32771;
                    config.stack_size = 10240;
                    if (httpd_start(&server, &config) == ESP_OK) {
                        httpd_uri_t page = {};
                        page.uri = "/";
                        page.method = HTTP_GET;
                        page.handler = WorkbenchPage;
                        httpd_uri_t api = {};
                        api.uri = "/api/control";
                        api.method = HTTP_POST;
                        api.handler = WorkbenchApi;
                        api.user_ctx = context;
                        httpd_uri_t snapshot = {};
                        snapshot.uri = "/api/snapshot";
                        snapshot.method = HTTP_GET;
                        snapshot.handler = WorkbenchSnapshot;
                        snapshot.user_ctx = context;
                        httpd_register_uri_handler(server, &page);
                        httpd_register_uri_handler(server, &api);
                        httpd_register_uri_handler(server, &snapshot);
                        ESP_LOGI(TAG, "Workbench HTTP ready on port 8080");
                    }
                }
                vTaskDelay(pdMS_TO_TICKS(2000));
            }
        }, "xiaofei_web", 4096, this, 3, nullptr);
    }

    void InitializeTouch() {
        constexpr gpio_num_t touch_reset = GPIO_NUM_7;
        gpio_reset_pin(touch_reset);
        gpio_set_direction(touch_reset, GPIO_MODE_OUTPUT);
        gpio_set_level(touch_reset, 0);
        vTaskDelay(pdMS_TO_TICKS(15));
        gpio_set_level(touch_reset, 1);
        vTaskDelay(pdMS_TO_TICKS(80));
        i2c_device_config_t config = {};
        config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        config.device_address = 0x15;
        config.scl_speed_hz = 100000;
        if (i2c_master_probe(i2c_bus_, config.device_address, 30) != ESP_OK ||
            i2c_master_bus_add_device(i2c_bus_, &config, &disp_touch_dev_handle) != ESP_OK) {
            ESP_LOGW(TAG, "Touch controller unavailable");
            return;
        }
        xTaskCreate([](void* arg) {
            auto* board = static_cast<CustomBoard*>(arg);
            bool down = false;
            bool consumed_by_ui = false;
            int64_t touch_start = 0;
            int x0 = 0, y0 = 0, x = 0, y = 0;
            for (;;) {
                const uint8_t reg = 0x02;
                uint8_t report[5] = {};
                auto result = i2c_master_transmit_receive(
                    board->disp_touch_dev_handle, &reg, 1, report, sizeof(report), 20);
                if (result == ESP_OK && (report[0] & 0x0f) == 1) {
                    x = 465 - (((report[1] & 0x0f) << 8) | report[2]);
                    y = 465 - (((report[3] & 0x0f) << 8) | report[4]);
                    if (!down) {
                        x0 = x;
                        y0 = y;
                        touch_start = esp_timer_get_time();
                        consumed_by_ui = board->display_->WifiUiActive();
                    }
                    down = true;
                    board->display_->SetTouchState(true, x, y);
                } else if (result == ESP_OK && down) {
                    down = false;
                    board->display_->SetTouchState(false, x, y);
                    if (!consumed_by_ui) {
                        board->display_->HandleTouch(x - x0, y - y0,
                                                     esp_timer_get_time() - touch_start, x0, y0);
                    }
                }
                vTaskDelay(pdMS_TO_TICKS(16));
            }
        }, "xiaofei_touch", 4096, this, 3, nullptr);
    }

    void InitializeTools() {
        auto &mcp_server = McpServer::GetInstance();
        mcp_server.AddTool("self.todo.add", "将一条待办保存到小菲的设备列表。用户请你记下要做的事、添加任务或加入待办时调用。每次传一条简短任务，可含用户指定的时间，按实际工具结果回复。",
            PropertyList({Property("task", kPropertyTypeString)}),
            [this](const PropertyList& properties) -> ReturnValue {
                return display_->AddTodo(properties["task"].value<std::string>());
            });
        mcp_server.AddTool("self.disp.setbacklight", "设置屏幕亮度", PropertyList({Property("level", kPropertyTypeInteger, 0, 255)}), [this](const PropertyList &properties) -> ReturnValue {
            int level = properties["level"].value<int>();
            ESP_LOGI("setbacklight", "%d", level);
            SetDispbacklight(level);
            return true;
        });

        mcp_server.AddTool("self.disp.network", "打开屏幕上的 Wi-Fi 配网页面", PropertyList(), [this](const PropertyList &) -> ReturnValue {
            display_->OpenWifiSetup();
            return true;
        });
    }

    void CheckPowerKeyState() {
        gpio_config_t gpio_conf = {};
        gpio_conf.intr_type     = GPIO_INTR_DISABLE;
        gpio_conf.mode          = GPIO_MODE_OUTPUT;
        gpio_conf.pin_bit_mask  = (0x1ULL << PWR_EN_GPIO);
        gpio_conf.pull_down_en  = GPIO_PULLDOWN_DISABLE;
        gpio_conf.pull_up_en    = GPIO_PULLUP_ENABLE;
        ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_config(&gpio_conf));
        gpio_set_level(PWR_EN_GPIO, 1);
        do {
            vTaskDelay(pdMS_TO_TICKS(10));
        } while (!gpio_get_level(PWR_BUTTON_GPIO));
    }

  public:
    void PrepareForVoiceConnection() override {
        XiaofeiMediaRemote::GetInstance().PauseForVoice();
        display_->CloseMusic();
    }

    CustomBoard() : boot_button_(BOOT_BUTTON_GPIO), pwr_button_(PWR_BUTTON_GPIO) {
        CheckPowerKeyState();
        InitializeI2c();
        InitializeSpi();
        InitializeLcdDisplay();
        InitializeButtons();
        InitializeTools();
        InitializeTouch();
        XiaofeiMediaRemote::GetInstance().Init();
        InitializeWorkbench();
        InitializeSerialDebug();
        if (xTaskCreateWithCaps([](void* context) {
                static_cast<CustomBoard*>(context)->RunPerception();
            }, "xiaofei_perception", 4096, this, 1, nullptr, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGE(TAG, "Perception task could not be created");
        }
    }

    virtual AudioCodec *GetAudioCodec() override {
        static Es8311AudioCodec audio_codec(i2c_bus_, I2C_NUM_0, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE, AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN, AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8311_ADDR);
        return &audio_codec;
    }

    virtual Display *GetDisplay() override {
        return display_;
    }
};

DECLARE_BOARD(CustomBoard);























