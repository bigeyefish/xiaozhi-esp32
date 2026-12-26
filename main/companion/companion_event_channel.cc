#include "companion_event_channel.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <sdkconfig.h>

#include "application.h"
#include "board.h"
#include "cjson_utils.h"
#include "display.h"
#include "http.h"
#include "notify/notify_player.h"
#include "settings.h"
#include "system_info.h"

namespace {
const char* TAG = "CompanionChannel";

constexpr uint32_t kTaskStackSize = 6144;
constexpr UBaseType_t kTaskPriority = 2;
constexpr int kHttpTimeoutMs = 5000;
constexpr int kPairClaimIntervalMs = 2000;
constexpr int kMinBackoffMs = 1000;
constexpr int kMaxBackoffMs = 60000;
constexpr int kPairMinBackoffMs = 5000;
constexpr int kPairMaxBackoffMs = 30000;
constexpr int kReadyTimeoutMs = 10000;

constexpr EventBits_t kEvtNetworkUp = (1 << 0);
constexpr EventBits_t kEvtNetworkDown = (1 << 1);
constexpr EventBits_t kEvtWsClosed = (1 << 2);
constexpr EventBits_t kEvtReady = (1 << 3);
constexpr EventBits_t kEvtStop = (1 << 4);

std::string TrimTrailingSlashes(std::string s) {
    while (!s.empty() && s.back() == '/') {
        s.pop_back();
    }
    return s;
}

bool IsHttpUrl(const std::string& url) {
    return url.compare(0, 7, "http://") == 0 || url.compare(0, 8, "https://") == 0;
}

std::string GetStringField(const cJSON* obj, const char* key) {
    if (!obj) {
        return {};
    }
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(item) && item->valuestring != nullptr) {
        return item->valuestring;
    }
    return {};
}
}  // namespace

CompanionEventChannel::CompanionEventChannel() {
    events_ = xEventGroupCreate();
    device_id_ = SystemInfo::GetMacAddress();
#ifdef CONFIG_POTATO_COMPANION_NAME
    device_name_ = CONFIG_POTATO_COMPANION_NAME;
#else
    device_name_ = "桌面土豆";
#endif
    if (device_name_.empty()) {
        device_name_ = "桌面土豆";
    }
    if (const auto* app_desc = esp_app_get_description(); app_desc && app_desc->version[0] != '\0') {
        firmware_version_ = app_desc->version;
        if (firmware_version_.size() > 64) {
            firmware_version_.resize(64);
        }
    }
}

CompanionEventChannel::~CompanionEventChannel() {
    if (events_) {
        xEventGroupSetBits(events_, kEvtStop);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ws_.reset();
    }
    if (events_) {
        vEventGroupDelete(events_);
        events_ = nullptr;
    }
}

std::string CompanionEventChannel::LoadServerUrl() const {
    Settings settings("companion", false);
    std::string url = TrimTrailingSlashes(settings.GetString("url"));
    if (IsHttpUrl(url)) {
        return url;
    }
#ifdef CONFIG_POTATO_COMPANION_URL
    url = TrimTrailingSlashes(CONFIG_POTATO_COMPANION_URL);
    if (IsHttpUrl(url)) {
        return url;
    }
#endif
    return {};
}

std::string CompanionEventChannel::LoadToken() const {
    Settings settings("companion", false);
    return settings.GetString("token");
}

void CompanionEventChannel::SaveToken(const std::string& token) const {
    Settings settings("companion", true);
    settings.SetString("token", token);
}

void CompanionEventChannel::ClearToken() const {
    Settings settings("companion", true);
    settings.EraseKey("token");
}

std::string CompanionEventChannel::BuildWsUrl() const {
    if (server_url_.compare(0, 8, "https://") == 0) {
        return "wss://" + server_url_.substr(8) + "/companion/v1/events";
    }
    if (server_url_.compare(0, 7, "http://") == 0) {
        return "ws://" + server_url_.substr(7) + "/companion/v1/events";
    }
    return {};
}

int64_t CompanionEventChannel::NowMs() {
    return esp_timer_get_time() / 1000;
}

void CompanionEventChannel::Start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) {
        return;
    }
    server_url_ = LoadServerUrl();
    if (server_url_.empty()) {
        ESP_LOGI(TAG, "Companion Event Channel disabled (no server URL configured)");
        return;
    }
    started_ = true;
    ESP_LOGI(TAG, "Companion Event Channel enabled: %s (device_id=%s)", server_url_.c_str(),
             device_id_.c_str());

    BaseType_t ok = xTaskCreate(TaskEntry, "companion_evt", kTaskStackSize, this, kTaskPriority,
                                &task_handle_);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create CompanionEventChannel task");
        started_ = false;
        task_handle_ = nullptr;
    }
}

void CompanionEventChannel::OnNetworkConnected() {
    std::lock_guard<std::mutex> lock(mutex_);
    network_connected_ = true;
    if (events_) {
        xEventGroupClearBits(events_, kEvtNetworkDown);
        xEventGroupSetBits(events_, kEvtNetworkUp);
    }
}

void CompanionEventChannel::OnNetworkDisconnected() {
    std::shared_ptr<WebSocket> old_ws;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        network_connected_ = false;
        ready_received_ = false;
        online_sent_ = false;
        old_ws = std::move(ws_);
        if (events_) {
            xEventGroupClearBits(events_, kEvtNetworkUp | kEvtReady);
            xEventGroupSetBits(events_, kEvtNetworkDown | kEvtWsClosed);
        }
    }
    old_ws.reset();
}

void CompanionEventChannel::OnDeviceStateChanged(bool busy) {
    bool should_send = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (busy_ == busy) {
            return;
        }
        busy_ = busy;
        should_send = online_sent_ && ws_ != nullptr && ws_->IsConnected();
    }
    if (should_send) {
        CJsonUniquePtr data(cJSON_CreateObject());
        if (data) {
            cJSON_AddStringToObject(data.get(), "state", busy ? "busy" : "idle");
            SendEvent("state", data.get());
        }
    }
}

void CompanionEventChannel::OnPostureChanged(bool face_down) {
    bool should_send = false;
    bool is_busy = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (face_down_ == face_down) {
            return;
        }
        face_down_ = face_down;
        is_busy = busy_;
        should_send = online_sent_ && ws_ != nullptr && ws_->IsConnected();
    }
    ESP_LOGI(TAG, "Posture changed: face_down=%s", face_down ? "true" : "false");
    if (should_send) {
        CJsonUniquePtr data(cJSON_CreateObject());
        if (data) {
            cJSON_AddStringToObject(data.get(), "state", is_busy ? "busy" : "idle");
            cJSON_AddBoolToObject(data.get(), "face_down", face_down);
            SendEvent("posture", data.get());
        }
    }
}

void CompanionEventChannel::OnTouchGesture(const char* gesture) {
    if (gesture == nullptr || gesture[0] == '\0') {
        return;
    }
    bool should_send = false;
    bool is_busy = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (face_down_) {
            return;
        }
        is_busy = busy_;
        should_send = online_sent_ && ws_ != nullptr && ws_->IsConnected();
    }
    ESP_LOGI(TAG, "Touch gesture: %s (busy=%s)", gesture, is_busy ? "true" : "false");
    if (should_send) {
        CJsonUniquePtr data(cJSON_CreateObject());
        if (data) {
            cJSON_AddStringToObject(data.get(), "state", is_busy ? "busy" : "idle");
            cJSON_AddStringToObject(data.get(), "gesture", gesture);
            SendEvent("touch", data.get());
        }
    }
}

void CompanionEventChannel::TaskEntry(void* arg) {
    auto* self = static_cast<CompanionEventChannel*>(arg);
    self->TaskLoop();
    vTaskDelete(nullptr);
}

void CompanionEventChannel::TaskLoop() {
    int ws_backoff_ms = kMinBackoffMs;
    int pair_backoff_ms = kPairMinBackoffMs;

    while (true) {
        EventBits_t stop_bits = xEventGroupGetBits(events_);
        if (stop_bits & kEvtStop) {
            break;
        }

        bool net_up = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            net_up = network_connected_;
        }
        if (!net_up) {
            EventBits_t bits =
                xEventGroupWaitBits(events_, kEvtNetworkUp | kEvtStop, pdFALSE, pdFALSE,
                                    portMAX_DELAY);
            if (bits & kEvtStop) {
                break;
            }
            continue;
        }

        std::string token = LoadToken();
        if (token.empty()) {
            std::string paired_token;
            if (RunPairingStep(paired_token, pair_backoff_ms)) {
                SaveToken(paired_token);
                pair_backoff_ms = kPairMinBackoffMs;
                ws_backoff_ms = kMinBackoffMs;
                Application::GetInstance().Schedule([]() {
                    auto& board = Board::GetInstance();
                    board.WakeUpDisplay();
                    board.GetDisplay()->ShowNotification("配对成功");
                });
            } else {
                xEventGroupWaitBits(events_, kEvtNetworkDown | kEvtStop, pdFALSE, pdFALSE,
                                    pdMS_TO_TICKS(pair_backoff_ms));
            }
            continue;
        }

        bool token_rejected = false;
        bool was_ready = RunWebSocketSession(token, token_rejected);
        if (token_rejected) {
            ESP_LOGW(TAG, "Companion token rejected (401), clearing saved token for re-pairing");
            ClearToken();
            pair_backoff_ms = kPairMinBackoffMs;
            ws_backoff_ms = kMinBackoffMs;
            continue;
        }
        if (was_ready) {
            ws_backoff_ms = kMinBackoffMs;
        }
        EventBits_t wait_bits =
            xEventGroupWaitBits(events_, kEvtNetworkDown | kEvtStop, pdFALSE, pdFALSE,
                                pdMS_TO_TICKS(ws_backoff_ms));
        if (wait_bits & kEvtStop) {
            break;
        }
        ws_backoff_ms = std::min(ws_backoff_ms * 2, kMaxBackoffMs);
    }
}

bool CompanionEventChannel::RunPairingStep(std::string& out_token, int& backoff_ms) {
    auto network = Board::GetInstance().GetNetwork();
    if (!network) {
        return false;
    }

    auto http = network->CreateHttp(0);
    if (!http) {
        return false;
    }
    http->SetTimeout(kHttpTimeoutMs);
    http->SetHeader("Content-Type", "application/json");

    CJsonUniquePtr req(cJSON_CreateObject());
    if (!req) {
        return false;
    }
    cJSON_AddStringToObject(req.get(), "device_id", device_id_.c_str());
    cJSON_AddStringToObject(req.get(), "name", device_name_.c_str());
    CJsonStringUniquePtr body(cJSON_PrintUnformatted(req.get()));
    if (!body) {
        return false;
    }
    http->SetContent(std::string(body.get()));

    std::string pair_url = server_url_ + "/companion/v1/pair";
    auto opened = http->Open("POST", pair_url);
    if (!opened) {
        ESP_LOGD(TAG, "Pair request open failed: %s", opened.error().ToString().c_str());
        backoff_ms = std::min(backoff_ms * 2, kPairMaxBackoffMs);
        return false;
    }
    auto status = http->GetStatusCode();
    std::string resp_body = http->ReadAll();
    http->Close();
    http.reset();

    if (!status) {
        backoff_ms = std::min(backoff_ms * 2, kPairMaxBackoffMs);
        return false;
    }
    if (*status == 403) {
        // User has not opened pairing on PC yet; stay quiet and poll gently.
        backoff_ms = std::min(backoff_ms * 2, kPairMaxBackoffMs);
        return false;
    }
    if (*status != 200) {
        ESP_LOGW(TAG, "Pair request returned HTTP %d", *status);
        backoff_ms = std::min(backoff_ms * 2, kPairMaxBackoffMs);
        return false;
    }

    CJsonUniquePtr parsed(cJSON_Parse(resp_body.c_str()));
    std::string request_id = GetStringField(parsed.get(), "request_id");
    std::string code = GetStringField(parsed.get(), "code");
    int expires_in = 180;
    if (parsed) {
        const cJSON* exp = cJSON_GetObjectItemCaseSensitive(parsed.get(), "expires_in");
        if (cJSON_IsNumber(exp) && exp->valueint > 0) {
            expires_in = exp->valueint;
        }
    }
    if (request_id.empty() || code.empty()) {
        ESP_LOGW(TAG, "Pair response missing request_id or code");
        return false;
    }

    ESP_LOGI(TAG, "Pairing code issued (expires in %ds)", expires_in);
    std::string code_banner = "配对码: " + code;
    Application::GetInstance().Schedule([code_banner]() {
        auto& board = Board::GetInstance();
        board.WakeUpDisplay();
        board.GetDisplay()->ShowNotification(code_banner.c_str());
    });

    int64_t deadline_ms = NowMs() + static_cast<int64_t>(expires_in) * 1000;
    std::string claim_url = server_url_ + "/companion/v1/pair/claim";

    while (NowMs() < deadline_ms) {
        EventBits_t wait_bits =
            xEventGroupWaitBits(events_, kEvtNetworkDown | kEvtStop, pdFALSE, pdFALSE,
                                pdMS_TO_TICKS(kPairClaimIntervalMs));
        if (wait_bits & (kEvtNetworkDown | kEvtStop)) {
            return false;
        }

        auto claim_http = network->CreateHttp(0);
        if (!claim_http) {
            return false;
        }
        claim_http->SetTimeout(kHttpTimeoutMs);
        claim_http->SetHeader("Content-Type", "application/json");
        CJsonUniquePtr claim_req(cJSON_CreateObject());
        if (!claim_req) {
            return false;
        }
        cJSON_AddStringToObject(claim_req.get(), "request_id", request_id.c_str());
        CJsonStringUniquePtr claim_body(cJSON_PrintUnformatted(claim_req.get()));
        if (!claim_body) {
            return false;
        }
        claim_http->SetContent(std::string(claim_body.get()));

        auto claim_open = claim_http->Open("POST", claim_url);
        if (!claim_open) {
            claim_http->Close();
            continue;
        }
        auto claim_status = claim_http->GetStatusCode();
        std::string claim_resp = claim_http->ReadAll();
        claim_http->Close();
        claim_http.reset();

        if (!claim_status) {
            continue;
        }
        if (*claim_status == 202) {
            continue;
        }
        if (*claim_status == 200) {
            CJsonUniquePtr claim_json(cJSON_Parse(claim_resp.c_str()));
            std::string token = GetStringField(claim_json.get(), "token");
            if (!token.empty()) {
                out_token = std::move(token);
                ESP_LOGI(TAG, "Pairing completed and token received");
                return true;
            }
            return false;
        }
        if (*claim_status == 410) {
            ESP_LOGI(TAG, "Pairing request expired (410)");
            backoff_ms = kPairMinBackoffMs;
            return false;
        }
        ESP_LOGW(TAG, "Pair claim returned HTTP %d", *claim_status);
        return false;
    }

    backoff_ms = kPairMinBackoffMs;
    return false;
}

bool CompanionEventChannel::RunWebSocketSession(const std::string& token, bool& token_rejected) {
    token_rejected = false;
    auto network = Board::GetInstance().GetNetwork();
    if (!network) {
        return false;
    }

    std::string ws_url = BuildWsUrl();
    if (ws_url.empty()) {
        return false;
    }

    std::shared_ptr<WebSocket> ws = network->CreateWebSocket(2);
    if (!ws) {
        ESP_LOGE(TAG, "Failed to create Companion Event Channel WebSocket");
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        ws_ = ws;
        seq_ = 0;
        ready_received_ = false;
        online_sent_ = false;
        heartbeat_seconds_ = 30;
    }
    xEventGroupClearBits(events_, kEvtWsClosed | kEvtReady);

    std::string auth_header = "Bearer " + token;
    ws->SetHeader("Authorization", auth_header.c_str());

    ws->OnData([this](const char* data, size_t len, bool binary) {
        if (!binary && data != nullptr && len > 0) {
            HandleInboundMessage(data, len);
        }
    });

    std::weak_ptr<WebSocket> weak_ws = ws;
    ws->OnPing([weak_ws](const char* data, size_t len) {
        Application::GetInstance().Schedule(
            [weak_ws, payload = std::string(data ? data : "", data ? len : 0)]() {
                if (auto locked = weak_ws.lock()) {
                    locked->SendPong(payload.data(), payload.size());
                }
            });
    });

    ws->OnDisconnected([this]() {
        ESP_LOGI(TAG, "Companion Event Channel disconnected");
        if (events_) {
            xEventGroupSetBits(events_, kEvtWsClosed);
        }
    });

    ESP_LOGI(TAG, "Connecting Companion Event Channel: %s", ws_url.c_str());
    auto connected = ws->Connect(ws_url.c_str());
    if (!connected) {
        std::string err = connected.error().ToString();
        ESP_LOGW(TAG, "Companion Event Channel connect failed: %s", err.c_str());
        if (err.find("401") != std::string::npos) {
            token_rejected = true;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (ws_ == ws) {
            ws_.reset();
        }
        return false;
    }

    EventBits_t ready_bits =
        xEventGroupWaitBits(events_, kEvtReady | kEvtWsClosed | kEvtNetworkDown | kEvtStop,
                            pdFALSE, pdFALSE, pdMS_TO_TICKS(kReadyTimeoutMs));
    if (!(ready_bits & kEvtReady)) {
        ESP_LOGW(TAG, "Timed out waiting for ready frame");
        std::lock_guard<std::mutex> lock(mutex_);
        if (ws_ == ws) {
            ws_.reset();
        }
        return false;
    }

    // Send initial online event.
    {
        bool is_busy = false;
        bool is_face_down = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            is_busy = busy_;
            is_face_down = face_down_;
        }
        CJsonUniquePtr data(cJSON_CreateObject());
        if (data) {
            cJSON_AddStringToObject(data.get(), "state", is_busy ? "busy" : "idle");
            cJSON_AddBoolToObject(data.get(), "face_down", is_face_down);
            if (!firmware_version_.empty()) {
                cJSON_AddStringToObject(data.get(), "firmware", firmware_version_.c_str());
            }
            if (SendEvent("online", data.get())) {
                std::lock_guard<std::mutex> lock(mutex_);
                online_sent_ = true;
            }
        }
    }

    while (true) {
        int hb_sec = 30;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            hb_sec = heartbeat_seconds_;
        }
        EventBits_t bits =
            xEventGroupWaitBits(events_, kEvtWsClosed | kEvtNetworkDown | kEvtStop, pdFALSE,
                                pdFALSE, pdMS_TO_TICKS(hb_sec * 1000));
        if (bits & (kEvtWsClosed | kEvtNetworkDown | kEvtStop)) {
            break;
        }
        if (!ws->IsConnected()) {
            break;
        }
        bool is_busy = false;
        bool is_face_down = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            is_busy = busy_;
            is_face_down = face_down_;
        }
        CJsonUniquePtr data(cJSON_CreateObject());
        if (data) {
            cJSON_AddStringToObject(data.get(), "state", is_busy ? "busy" : "idle");
            cJSON_AddBoolToObject(data.get(), "face_down", is_face_down);
            if (!SendEvent("heartbeat", data.get())) {
                break;
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        ready_received_ = false;
        online_sent_ = false;
        if (ws_ == ws) {
            ws_.reset();
        }
    }
    return true;
}

void CompanionEventChannel::HandleInboundMessage(const char* data, size_t len) {
    if (len > kMaxInboundBytes) {
        ESP_LOGW(TAG, "Ignoring oversized inbound frame (%u bytes)", static_cast<unsigned>(len));
        return;
    }
    CJsonUniquePtr root(cJSON_ParseWithLength(data, len));
    if (!root || !cJSON_IsObject(root.get())) {
        ESP_LOGW(TAG, "Ignoring invalid JSON frame");
        return;
    }
    const cJSON* version = cJSON_GetObjectItemCaseSensitive(root.get(), "v");
    if (!cJSON_IsNumber(version) || version->valueint != 1) {
        return;
    }
    std::string type = GetStringField(root.get(), "type");
    if (type == "ready") {
        HandleReady(root.get());
    } else if (type == "expression") {
        HandleExpression(root.get());
    } else if (type == "text") {
        HandleText(root.get());
    } else if (type == "notice") {
        HandleNotice(root.get());
    } else if (type == "notify") {
        HandleNotify(root.get());
    } else if (type == "error") {
        std::string code = GetStringField(root.get(), "code");
        ESP_LOGW(TAG, "PC rejected event: %s", code.c_str());
    }
    // Unknown types are intentionally ignored per protocol.
}

void CompanionEventChannel::HandleReady(const cJSON* root) {
    int hb = 30;
    const cJSON* hb_item = cJSON_GetObjectItemCaseSensitive(root, "heartbeat_seconds");
    if (cJSON_IsNumber(hb_item) && hb_item->valueint >= 5 && hb_item->valueint <= 60) {
        hb = hb_item->valueint;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        heartbeat_seconds_ = hb;
        ready_received_ = true;
    }
    ESP_LOGI(TAG, "Companion Event Channel ready (heartbeat=%ds)", hb);
    if (events_) {
        xEventGroupSetBits(events_, kEvtReady);
    }
}

void CompanionEventChannel::HandleExpression(const cJSON* root) {
    std::string emotion = GetStringField(root, "emotion");
    if (emotion.empty()) {
        return;
    }
    Application::GetInstance().Schedule([emotion]() {
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() != kDeviceStateIdle) {
            return;
        }
        Board::GetInstance().GetDisplay()->SetEmotion(emotion.c_str());
    });
}

void CompanionEventChannel::HandleText(const cJSON* root) {
    std::string text = GetStringField(root, "text");
    if (text.empty()) {
        return;
    }
    Application::GetInstance().Schedule([text]() {
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() != kDeviceStateIdle) {
            return;
        }
        auto& board = Board::GetInstance();
        board.WakeUpDisplay();
        board.GetDisplay()->ShowNotification(text.c_str());
    });
}

void CompanionEventChannel::HandleNotice(const cJSON* root) {
    std::string id = GetStringField(root, "id");
    std::string emotion = GetStringField(root, "emotion");
    std::string text = GetStringField(root, "text");
    if (id.empty() || text.empty()) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::string prior_result;
        if (LookupReceiptLocked(id, prior_result)) {
            bool is_busy = busy_;
            // Release lock before sending.
            (void)is_busy;
            Application::GetInstance().Schedule([this, id, prior_result]() {
                bool now_busy = Application::GetInstance().GetDeviceState() != kDeviceStateIdle;
                SendReceipt(id, prior_result.c_str(), now_busy);
            });
            return;
        }
    }

    Application::GetInstance().Schedule([this, id, emotion, text]() {
        auto& app = Application::GetInstance();
        if (!app.ShowCompanionNotice(text, emotion)) {
            SendReceipt(id, "busy", true);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            RecordReceiptLocked(id, "completed");
        }
        SendReceipt(id, "completed", false);
    });
}

void CompanionEventChannel::HandleNotify(const cJSON* root) {
    std::string id = GetStringField(root, "id");
    std::string emotion = GetStringField(root, "emotion");
    std::string audio_url = GetStringField(root, "audio_url");
    if (id.empty() || audio_url.empty()) {
        return;
    }

    std::vector<NotifySubtitle> subtitles;
    const cJSON* subs_arr = cJSON_GetObjectItemCaseSensitive(root, "subtitles");
    if (cJSON_IsArray(subs_arr)) {
        const cJSON* item = nullptr;
        cJSON_ArrayForEach(item, subs_arr) {
            if (!cJSON_IsObject(item)) {
                continue;
            }
            const cJSON* start_ms = cJSON_GetObjectItemCaseSensitive(item, "start_ms");
            std::string sub_text = GetStringField(item, "text");
            if (cJSON_IsNumber(start_ms) && start_ms->valueint >= 0 && !sub_text.empty()) {
                subtitles.push_back(NotifySubtitle{
                    .start_ms = static_cast<uint32_t>(start_ms->valueint),
                    .text = std::move(sub_text),
                });
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::string prior_result;
        if (LookupReceiptLocked(id, prior_result)) {
            Application::GetInstance().Schedule([this, id, prior_result]() {
                bool now_busy = Application::GetInstance().GetDeviceState() != kDeviceStateIdle;
                SendReceipt(id, prior_result.c_str(), now_busy);
            });
            return;
        }
    }

    Application::GetInstance().Schedule(
        [this, id, audio_url = std::move(audio_url), subtitles = std::move(subtitles),
         emotion = std::move(emotion)]() mutable {
            auto& app = Application::GetInstance();
            app.StartCompanionNotification(
                std::move(audio_url), std::move(subtitles), std::move(emotion),
                [this, id](const char* result) {
                    if (std::strcmp(result, "completed") == 0 ||
                        std::strcmp(result, "interrupted") == 0) {
                        std::lock_guard<std::mutex> lock(mutex_);
                        RecordReceiptLocked(id, result);
                    }
                    bool now_busy =
                        Application::GetInstance().GetDeviceState() != kDeviceStateIdle;
                    SendReceipt(id, result, now_busy);
                });
        });
}

bool CompanionEventChannel::SendEvent(const char* event_name, cJSON* data_obj) {
    std::lock_guard<std::mutex> send_lock(send_mutex_);
    std::shared_ptr<WebSocket> ws;
    uint32_t next_seq = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ws_ || !ws_->IsConnected()) {
            return false;
        }
        ws = ws_;
        next_seq = ++seq_;
    }

    CJsonUniquePtr msg(cJSON_CreateObject());
    if (!msg) {
        return false;
    }
    cJSON* data_copy = cJSON_Duplicate(data_obj, true);
    if (!data_copy) {
        return false;
    }
    cJSON_AddNumberToObject(msg.get(), "v", 1);
    cJSON_AddStringToObject(msg.get(), "type", "event");
    cJSON_AddStringToObject(msg.get(), "device_id", device_id_.c_str());
    cJSON_AddStringToObject(msg.get(), "event", event_name);
    cJSON_AddNumberToObject(msg.get(), "seq", static_cast<double>(next_seq));
    cJSON_AddNumberToObject(msg.get(), "time_ms", static_cast<double>(NowMs()));
    cJSON_AddItemToObject(msg.get(), "data", data_copy);

    CJsonStringUniquePtr encoded(cJSON_PrintUnformatted(msg.get()));
    if (!encoded) {
        return false;
    }
    return ws->Send(std::string(encoded.get()));
}

void CompanionEventChannel::SendReceipt(const std::string& notification_id, const char* result,
                                        bool busy) {
    CJsonUniquePtr data(cJSON_CreateObject());
    if (!data) {
        return;
    }
    cJSON_AddStringToObject(data.get(), "state", busy ? "busy" : "idle");
    cJSON_AddStringToObject(data.get(), "notification_id", notification_id.c_str());
    cJSON_AddStringToObject(data.get(), "result", result);
    SendEvent("receipt", data.get());
}

bool CompanionEventChannel::LookupReceiptLocked(const std::string& id, std::string& result) const {
    for (const auto& entry : recent_receipts_) {
        if (entry.first == id) {
            result = entry.second;
            return true;
        }
    }
    return false;
}

void CompanionEventChannel::RecordReceiptLocked(const std::string& id, const std::string& result) {
    for (auto& entry : recent_receipts_) {
        if (entry.first == id) {
            entry.second = result;
            return;
        }
    }
    recent_receipts_.emplace_back(id, result);
    while (recent_receipts_.size() > kDedupCapacity) {
        recent_receipts_.pop_front();
    }
}

bool CompanionEventChannel::IsChannelOnline() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ready_received_ && network_connected_;
}

bool CompanionEventChannel::FetchWorkbenchSnapshot(WorkbenchSnapshot& out) const {
    std::string server_url;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!network_connected_ || server_url_.empty()) {
            return false;
        }
        server_url = server_url_;
    }
    std::string token = LoadToken();
    if (token.empty()) {
        return false;
    }

    auto network = Board::GetInstance().GetNetwork();
    if (!network) {
        return false;
    }
    auto http = network->CreateHttp(3);
    if (!http) {
        return false;
    }
    http->SetTimeout(3000);
    std::string auth_header = "Bearer " + token;
    http->SetHeader("Authorization", auth_header.c_str());

    std::string url = server_url;
    while (!url.empty() && url.back() == '/') {
        url.pop_back();
    }
    url += "/companion/v1/workbench";

    if (!http->Open("GET", url)) {
        return false;
    }
    int status = http->GetStatusCode();
    if (status != 200) {
        http->Close();
        return false;
    }
    std::string body = http->ReadAll();
    http->Close();

    CJsonUniquePtr root(cJSON_Parse(body.c_str()));
    if (!root || !cJSON_IsObject(root.get())) {
        return false;
    }

    WorkbenchSnapshot next;
    const cJSON* active = cJSON_GetObjectItemCaseSensitive(root.get(), "active_jobs");
    const cJSON* approvals = cJSON_GetObjectItemCaseSensitive(root.get(), "pending_approvals");
    const cJSON* epoch = cJSON_GetObjectItemCaseSensitive(root.get(), "epoch_ms");
    const cJSON* tz = cJSON_GetObjectItemCaseSensitive(root.get(), "tz_offset_min");
    if (cJSON_IsNumber(active)) {
        next.active_jobs = active->valueint;
    }
    if (cJSON_IsNumber(approvals)) {
        next.pending_approvals = approvals->valueint;
    }
    next.focus_label = GetStringField(root.get(), "focus_label");
    next.focus_status = GetStringField(root.get(), "focus_status");
    if (cJSON_IsNumber(epoch)) {
        next.epoch_ms = static_cast<int64_t>(epoch->valuedouble);
    }
    if (cJSON_IsNumber(tz)) {
        next.tz_offset_min = tz->valueint;
    }
    next.fetched_uptime_ms = NowMs();
    next.valid = true;
    out = std::move(next);
    return true;
}
