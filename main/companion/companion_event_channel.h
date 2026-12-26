#ifndef COMPANION_EVENT_CHANNEL_H_
#define COMPANION_EVENT_CHANNEL_H_

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include <cJSON.h>
#include <web_socket.h>

struct WorkbenchSnapshot {
    int active_jobs = 0;
    int pending_approvals = 0;
    std::string focus_label;
    std::string focus_status;
    int64_t epoch_ms = 0;
    int tz_offset_min = 480;
    int64_t fetched_uptime_ms = 0;
    bool valid = false;
};

class CompanionEventChannel {
public:
    CompanionEventChannel();
    ~CompanionEventChannel();

    CompanionEventChannel(const CompanionEventChannel&) = delete;
    CompanionEventChannel& operator=(const CompanionEventChannel&) = delete;

    void Start();
    void OnNetworkConnected();
    void OnNetworkDisconnected();
    void OnDeviceStateChanged(bool busy);
    void OnPostureChanged(bool face_down);
    void OnTouchGesture(const char* gesture);
    bool IsChannelOnline() const;
    bool FetchWorkbenchSnapshot(WorkbenchSnapshot& out) const;

private:
    static constexpr size_t kDedupCapacity = 8;
    static constexpr size_t kMaxInboundBytes = 4096;

    std::string server_url_;
    std::string device_id_;
    std::string device_name_;
    std::string firmware_version_;

    mutable std::mutex mutex_;
    std::mutex send_mutex_;
    std::shared_ptr<WebSocket> ws_;
    EventGroupHandle_t events_ = nullptr;
    TaskHandle_t task_handle_ = nullptr;

    bool started_ = false;
    bool network_connected_ = false;
    bool busy_ = false;
    bool face_down_ = false;
    bool ready_received_ = false;
    bool online_sent_ = false;
    int heartbeat_seconds_ = 30;
    uint32_t seq_ = 0;
    std::deque<std::pair<std::string, std::string>> recent_receipts_;

    static void TaskEntry(void* arg);
    void TaskLoop();

    std::string LoadServerUrl() const;
    std::string LoadToken() const;
    void SaveToken(const std::string& token) const;
    void ClearToken() const;
    std::string BuildWsUrl() const;

    bool RunPairingStep(std::string& out_token, int& backoff_ms);
    bool RunWebSocketSession(const std::string& token, bool& token_rejected);

    void HandleInboundMessage(const char* data, size_t len);
    void HandleReady(const cJSON* root);
    void HandleExpression(const cJSON* root);
    void HandleText(const cJSON* root);
    void HandleNotice(const cJSON* root);
    void HandleNotify(const cJSON* root);

    bool SendEvent(const char* event_name, cJSON* data_obj);
    void SendReceipt(const std::string& notification_id, const char* result, bool busy);

    bool LookupReceiptLocked(const std::string& id, std::string& result) const;
    void RecordReceiptLocked(const std::string& id, const std::string& result);
    static int64_t NowMs();
};

#endif  // COMPANION_EVENT_CHANNEL_H_
