#ifndef TELEGRAM_SERVICE_H
#define TELEGRAM_SERVICE_H

#include <Arduino.h>
#include <WiFiClientSecure.h>
#include <AsyncTelegram2.h>
#include <Preferences.h>
#include <atomic>
#include "LD2412Service.h"
#include "services/TelegramTestState.h"
#include "services/TimePolicy.h"

class SecurityMonitor;

// Message queue entry for async send
struct TelegramQueueItem {
    char text[512];
    uint8_t retries = 0;
    uint8_t heapDeferrals = 0;   // postponed for lack of TLS heap (TelegramSendPolicy.h)
    uint32_t requestId = 0;
};

class TelegramService {
public:
    TelegramService();

    void begin(Preferences* prefs);
    void update();
    void setRadarService(LD2412Service* radar) { _radar = radar; }
    void setSecurityMonitor(SecurityMonitor* secMon) { _secMon = secMon; }
    void setRebootFlag(std::atomic<bool>* flag) { _shouldReboot = flag; }

    // Send messages (non-blocking — enqueues to background task)
    bool sendMessage(const String& text);
    bool sendAlert(const String& title, const String& details = "");
    uint32_t enqueueTestMessage(const String& text);
    TelegramTestState getTestState(uint32_t requestId) const;

    // Configuration
    void setEnabled(bool enabled);
    void setToken(const char* token);
    void setChatId(const char* chatId);

    bool isEnabled() const { return _enabled; }
    bool isConnected() const { return _connected; }
    const char* getToken() const { return _token; }
    const char* getChatId() const { return _chatId; }

private:
    // Background task function
    static void telegramTaskFunc(void* param);
    void telegramLoop();
    bool sendMessageDirect(const String& text);
    bool tlsHandshakeAllowed() const;
    void finishTest(const TelegramQueueItem& item, TelegramTestState state);
    void handleNewMessages();
    void processCommand(const String& command, const String& chatId);

    WiFiClientSecure _client;
    AsyncTelegram2* _bot;
    Preferences* _prefs = nullptr;
    LD2412Service* _radar = nullptr;
    SecurityMonitor* _secMon = nullptr;
    std::atomic<bool>* _shouldReboot = nullptr;

    char _token[50];
    char _chatId[20];
    String _tlsCa;
    bool _enabled;
    bool _connected;

    unsigned long _lastCheck;
    unsigned long _checkInterval;
    // Written by the telegram task (/mute, /unmute, expiry), read by sendAlert()
    // from other tasks. Writer publishes start before duration (release);
    // readers load duration first (acquire), so a non-zero duration always
    // comes with its matching start. Use muteRunning() to read both.
    std::atomic<uint32_t> _muteStartTime;
    std::atomic<uint32_t> _muteDuration;
    bool muteRunning() const {
        const uint32_t dur = _muteDuration.load(std::memory_order_acquire);
        const uint32_t start = _muteStartTime.load(std::memory_order_relaxed);
        return timerRunning((uint32_t)millis(), start, dur);
    }

    // Async send queue
    QueueHandle_t _sendQueue = nullptr;
    TaskHandle_t _taskHandle = nullptr;
    SemaphoreHandle_t _sendMutex = nullptr;
    static constexpr size_t QUEUE_SIZE = 32; // alarm bursts produce 5+ messages, 16 was tight
    uint16_t _droppedMessages = 0;
    std::atomic<uint32_t> _nextTestRequestId{0};
    TelegramTestTracker _testTracker;
};

#endif
