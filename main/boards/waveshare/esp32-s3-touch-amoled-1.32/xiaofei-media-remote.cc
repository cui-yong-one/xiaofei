#include "xiaofei-media-remote.h"

#include <esp_bt.h>
#include <esp_bt_main.h>
#include <esp_gap_ble_api.h>
#include <esp_gatts_api.h>
#include <esp_hidd.h>
#include <esp_hidd_gatts.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <wifi_manager.h>
#include "application.h"

namespace {
constexpr char kTag[] = "XiaofeiMedia";
constexpr char kDeviceName[] = "小菲遥控";
constexpr uint8_t kReportId = 1;
std::atomic<bool> s_adv_data_ready{false};
std::atomic<bool> s_scan_rsp_ready{false};
std::atomic<bool> s_hid_ready{false};

// Five one-bit Consumer Control keys and three padding bits.
constexpr uint8_t kReportMap[] = {
    0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x85, kReportId,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x05,
    0x09, 0xcd, // Play/Pause
    0x09, 0xb5, // Next track
    0x09, 0xb6, // Previous track
    0x09, 0xe9, // Volume up
    0x09, 0xea, // Volume down
    0x81, 0x02, 0x75, 0x03, 0x95, 0x01, 0x81, 0x03, 0xc0,
};

esp_hid_raw_report_map_t kMaps[] = {
    {kReportMap, sizeof(kReportMap)},
};

esp_hid_device_config_t kConfig = {
    .vendor_id = 0x16c0,
    .product_id = 0x05df,
    .version = 0x0100,
    .device_name = kDeviceName,
    .manufacturer_name = "Xiaofei",
    .serial_number = "1",
    .report_maps = kMaps,
    .report_maps_len = 1,
};

esp_ble_adv_params_t kAdvParams = {
    .adv_int_min = 0x20,
    .adv_int_max = 0x40,
    .adv_type = ADV_TYPE_IND,
    .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
    .channel_map = ADV_CHNL_ALL,
    .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};

void StartAdvertising() {
    const esp_err_t err = esp_ble_gap_start_advertising(&kAdvParams);
    ESP_LOGI(kTag, "Advertising request: %s", esp_err_to_name(err));
}

void GapCallback(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t* param) {
    if (event == ESP_GAP_BLE_ADV_DATA_SET_COMPLETE_EVT) {
        ESP_LOGI(kTag, "Advertising data configured: %d", param->adv_data_cmpl.status);
        s_adv_data_ready = true;
        if (s_scan_rsp_ready && s_hid_ready) StartAdvertising();
    } else if (event == ESP_GAP_BLE_SCAN_RSP_DATA_SET_COMPLETE_EVT) {
        ESP_LOGI(kTag, "Scan response configured: %d", param->scan_rsp_data_cmpl.status);
        s_scan_rsp_ready = true;
        if (s_adv_data_ready && s_hid_ready) StartAdvertising();
    } else if (event == ESP_GAP_BLE_ADV_START_COMPLETE_EVT) {
        ESP_LOGI(kTag, "Advertising started: %d", param->adv_start_cmpl.status);
    } else if (event == ESP_GAP_BLE_SEC_REQ_EVT) {
        esp_ble_gap_security_rsp(param->ble_security.ble_req.bd_addr, true);
    } else if (event == ESP_GAP_BLE_AUTH_CMPL_EVT) {
        ESP_LOGI(kTag, "Phone pairing %s", param->ble_security.auth_cmpl.success ? "ok" : "failed");
    }
}

void HidCallback(void*, esp_event_base_t, int32_t id, void* event_data) {
    auto* remote = &XiaofeiMediaRemote::GetInstance();
    if (id == ESP_HIDD_START_EVENT) {
        s_hid_ready = true;
        if (s_adv_data_ready && s_scan_rsp_ready) StartAdvertising();
    } else if (id == ESP_HIDD_CONNECT_EVENT) {
        remote->SetConnected(true);
        ESP_LOGI(kTag, "Phone connected");
    } else if (id == ESP_HIDD_DISCONNECT_EVENT) {
        remote->SetConnected(false);
        auto* data = static_cast<esp_hidd_event_data_t*>(event_data);
        ESP_LOGI(kTag, "Phone disconnected, reason=%d", data ? data->disconnect.reason : -1);
        StartAdvertising();
    }
}
} // namespace

XiaofeiMediaRemote& XiaofeiMediaRemote::GetInstance() {
    static XiaofeiMediaRemote instance;
    return instance;
}

void XiaofeiMediaRemote::Init() {
    if (worker_started_) return;
    worker_started_ = true;
    if (xTaskCreate(Worker, "xiaofei_media", 4096, this, 2, nullptr) != pdPASS) {
        worker_started_ = false;
        ESP_LOGE(kTag, "Worker creation failed");
    }
}

void XiaofeiMediaRemote::RequestStart() { wanted_.store(true); }
void XiaofeiMediaRemote::PauseForVoice() {
    wanted_.store(false);
    std::lock_guard<std::mutex> guard(mutex_);
    if (ready_.load() || hid_device_ != nullptr) Stop();
}
void XiaofeiMediaRemote::Send(Key key) { pending_.store(static_cast<int>(key)); }
void XiaofeiMediaRemote::SetConnected(bool value) { connected_.store(value); }

void XiaofeiMediaRemote::Worker(void* arg) {
    auto* self = static_cast<XiaofeiMediaRemote*>(arg);
    int64_t next_attempt = 0;
    for (;;) {
        const bool wifi_connected = WifiManager::GetInstance().IsConnected();
        const bool provisioning = Application::GetInstance().GetDeviceState() ==
            kDeviceStateWifiConfiguring;
        {
            std::lock_guard<std::mutex> guard(self->mutex_);
            if (self->wanted_.load() && wifi_connected && !provisioning && !self->ready_.load() &&
                esp_timer_get_time() >= next_attempt) {
                if (!self->Start()) next_attempt = esp_timer_get_time() + 5000000;
            }
            if ((!self->wanted_.load() || provisioning) && self->ready_.load()) self->Stop();
            const int key = self->pending_.exchange(0);
            if (key != 0 && self->connected_.load()) self->SendNow(static_cast<Key>(key));
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

bool XiaofeiMediaRemote::Start() {
    esp_log_level_set("BLE_HIDD", ESP_LOG_VERBOSE);
    s_adv_data_ready = false;
    s_scan_rsp_ready = false;
    s_hid_ready = false;
    esp_bt_controller_config_t bt_config = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    const char* stage = "controller init";
    esp_err_t err = esp_bt_controller_init(&bt_config);
    if (err != ESP_OK) goto fail;
    stage = "controller enable";
    err = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (err != ESP_OK) goto fail;
    stage = "bluedroid init";
    err = esp_bluedroid_init();
    if (err != ESP_OK) goto fail;
    stage = "bluedroid enable";
    err = esp_bluedroid_enable();
    if (err != ESP_OK) goto fail;
    stage = "GAP callback";
    err = esp_ble_gap_register_callback(GapCallback);
    if (err != ESP_OK) goto fail;
    stage = "GATTS callback";
    err = esp_ble_gatts_register_callback(esp_hidd_gatts_event_handler);
    if (err != ESP_OK) goto fail;

    {
        esp_ble_auth_req_t auth = ESP_LE_AUTH_BOND;
        esp_ble_io_cap_t io = ESP_IO_CAP_NONE;
        uint8_t keys = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
        uint8_t key_size = 16;
        esp_ble_gap_set_security_param(ESP_BLE_SM_AUTHEN_REQ_MODE, &auth, sizeof(auth));
        esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &io, sizeof(io));
        esp_ble_gap_set_security_param(ESP_BLE_SM_SET_INIT_KEY, &keys, sizeof(keys));
        esp_ble_gap_set_security_param(ESP_BLE_SM_SET_RSP_KEY, &keys, sizeof(keys));
        esp_ble_gap_set_security_param(ESP_BLE_SM_MAX_KEY_SIZE, &key_size, sizeof(key_size));
    }
    stage = "device name";
    err = esp_ble_gap_set_device_name(kDeviceName);
    if (err != ESP_OK) goto fail;
    {
        static uint8_t hid_uuid128[] = {
            0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
            0x00, 0x10, 0x00, 0x00, 0x12, 0x18, 0x00, 0x00,
        };
        esp_ble_adv_data_t data = {};
        data.include_name = false;
        data.include_txpower = false;
        data.appearance = ESP_HID_APPEARANCE_GENERIC;
        data.service_uuid_len = sizeof(hid_uuid128);
        data.p_service_uuid = hid_uuid128;
        data.flag = ESP_BLE_ADV_FLAG_GEN_DISC | ESP_BLE_ADV_FLAG_BREDR_NOT_SPT;
        stage = "advertising data";
        err = esp_ble_gap_config_adv_data(&data);
        if (err != ESP_OK) goto fail;
        esp_ble_adv_data_t scan_response = {};
        scan_response.set_scan_rsp = true;
        scan_response.include_name = true;
        stage = "scan response";
        err = esp_ble_gap_config_adv_data(&scan_response);
        if (err != ESP_OK) goto fail;
    }
    {
        esp_hidd_dev_t* device = nullptr;
        stage = "HID service";
        err = esp_hidd_dev_init(&kConfig, ESP_HID_TRANSPORT_BLE, HidCallback, &device);
        if (err != ESP_OK) goto fail;
        hid_device_ = device;
    }
    ready_.store(true);
    ESP_LOGI(kTag, "BLE media remote ready");
    return true;

fail:
    ESP_LOGE(kTag, "BLE media remote %s failed: %s", stage, esp_err_to_name(err));
    Stop();
    return false;
}

void XiaofeiMediaRemote::Stop() {
    ESP_LOGI(kTag, "Stopping BLE media remote");
    s_adv_data_ready = false;
    s_scan_rsp_ready = false;
    s_hid_ready = false;
    ready_.store(false);
    connected_.store(false);
    if (hid_device_ != nullptr) {
        esp_hidd_dev_deinit(static_cast<esp_hidd_dev_t*>(hid_device_));
        hid_device_ = nullptr;
    }
    if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_ENABLED) esp_bluedroid_disable();
    if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_INITIALIZED) esp_bluedroid_deinit();
    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED) esp_bt_controller_disable();
    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_INITED) esp_bt_controller_deinit();
}

void XiaofeiMediaRemote::SendNow(Key key) {
    if (hid_device_ == nullptr) return;
    uint8_t report = 1u << (static_cast<int>(key) - 1);
    auto* device = static_cast<esp_hidd_dev_t*>(hid_device_);
    const esp_err_t pressed = esp_hidd_dev_input_set(device, 0, kReportId, &report, 1);
    vTaskDelay(pdMS_TO_TICKS(40));
    report = 0;
    const esp_err_t released = esp_hidd_dev_input_set(device, 0, kReportId, &report, 1);
    ESP_LOGI(kTag, "Media key %d: press=%s release=%s", static_cast<int>(key),
             esp_err_to_name(pressed), esp_err_to_name(released));
}
