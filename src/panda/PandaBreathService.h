#pragma once

#include <Arduino.h>
#include <WebSocketsClient.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "../core/ProductTypes.h"
#include "../core/SystemState.h"

namespace coronet {

class PandaBreathService {
public:
    void begin();
    void loop();
    void applyNow();
    void requestDiscovery();
    bool realtimeResourcesReleased() const { return resourcesReleased_.load(); }
    void logStatus() const;

private:
    static void workerEntry(void* context);
    void workerLoop();
    void service();
    void disconnect();
    struct DryProfile {
        uint8_t temperatureC;
        uint8_t hours;
    };

    void configureFromSettings();
    void performDiscovery();
    void connectIfNeeded();
    void handleEvent(WStype_t type, uint8_t* payload, size_t length);
    void handleMessage(const uint8_t* payload, size_t length);
    void updateWorkflow(uint32_t now);
    void setPhase(PandaWorkflowPhase phase, const char* text);
    void requestOff();
    void requestControlledHeat(uint8_t targetC, float currentTempC,
                               PandaWorkflowPhase phase, const char* text);
    void requestDry(uint8_t targetC, uint8_t hours);
    void sendDesired(bool force = false);
    bool sendSettings(const char* fieldsJson);
    bool canStart() const;
    bool sendOff();
    bool sendHeat(uint8_t targetC);
    bool sendDry(uint8_t targetC, uint8_t hours);
    bool controlTemperature(uint32_t now, float& temperatureC) const;
    void finishOneShotMode(PandaWorkflowPhase phase, const char* text);
    DryProfile dryProfile() const;
    uint8_t temperingTarget(uint32_t now) const;
    static void normalizeHost(const char* input, char output[65]);

    WebSocketsClient socket_;
    TaskHandle_t workerTask_ = nullptr;
    uint32_t lastWorkerStartAttemptMs_ = 0;
    std::atomic<bool> resourcesReleased_{true};
    std::atomic<bool> applyRequested_{false};
    bool initialized_ = false;
    bool connected_ = false;
    bool socketConfigured_ = false;
    bool desiredOn_ = false;
    bool desiredDrying_ = false;
    uint8_t desiredTargetC_ = 0;
    uint8_t desiredHours_ = 0;
    bool commandDirty_ = false;
    bool commandFailed_ = false;
    char configuredHost_[65] = "";
    uint32_t observedSettingsRevision_ = 0;
    PandaBreathMode observedMode_ = PandaBreathMode::Off;
    bool observedEnabled_ = false;
    bool observedWorkflowSettings_ = false;
    uint32_t lastConnectAttemptMs_ = 0;
    uint32_t lastWorkflowMs_ = 0;
    uint32_t lastCommandMs_ = 0;
    uint32_t phaseStartedMs_ = 0;
    uint32_t holdStartedMs_ = 0;
    uint32_t dryingStartedMs_ = 0;
    bool dryingInitialized_ = false;
    uint32_t observedPrinterEventSequence_ = 0;
    float temperingStartTempC_ = NAN;
    bool automaticSawPrint_ = false;
    bool oneShotComplete_ = false;
    bool temperingInitialized_ = false;
    std::atomic<bool> discoveryRequested_{false};
    uint32_t discoveryStatusUntilMs_ = 0;
};

PandaBreathService& pandaBreathService();

}
