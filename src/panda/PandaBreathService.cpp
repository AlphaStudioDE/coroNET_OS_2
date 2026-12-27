#include "PandaBreathService.h"

#include <ArduinoJson.h>
#include <ESPmDNS.h>
#include <WiFi.h>

#include "../settings/SettingsService.h"
#include "../wifi/WifiService.h"

namespace coronet {

namespace {

PandaBreathService gPandaBreathService;
constexpr uint32_t kConnectRetryMs = 5000;
constexpr uint32_t kWorkflowIntervalMs = 500;
constexpr uint32_t kCommandRefreshMs = 15000;
constexpr uint32_t kDiscoveryQueryMs = 1200;
constexpr uint32_t kDiscoveryMessageMs = 5000;
constexpr uint32_t kTemperatureStaleMs = 10000;
constexpr float kHeatOnMarginC = 0.6f;
constexpr float kHeatOffMarginC = 0.2f;
constexpr float kPreheatReadyMarginC = 0.5f;
constexpr uint32_t kWorkerStackBytes = 8192;

bool chamberDataFresh(const SystemState& system, uint32_t now) {
    return system.printerConnected && system.printerTelemetryValid &&
           system.lastPrinterUpdateMs != 0U &&
           now - system.lastPrinterUpdateMs <= kTemperatureStaleMs &&
           now - system.lastChamberUpdateMs <= kChamberMeasurementStaleMs &&
           isfinite(system.chamberTempC);
}

}

PandaBreathService& pandaBreathService() {
    return gPandaBreathService;
}

void PandaBreathService::begin() {
    initialized_ = true;
    socket_.onEvent([this](WStype_t type, uint8_t* payload, size_t length) {
        handleEvent(type, payload, length);
    });
    socket_.setReconnectInterval(kConnectRetryMs);
    socket_.enableHeartbeat(15000, 3000, 2);
    configureFromSettings();
    Serial.println("[panda] service ready; hardware connection is optional");
}

void PandaBreathService::loop() {
    if (!initialized_) return;
    if (workerTask_) return;
    const SystemState system = stateSnapshot();
    if (system.maintenanceMode || system.otaTlsWindowActive) return;
    if (!settingsService().settings().pandaEnabled && !discoveryRequested_.load()) return;
    const uint32_t now = millis();
    if (lastWorkerStartAttemptMs_ && now - lastWorkerStartAttemptMs_ < 5000U) return;
    lastWorkerStartAttemptMs_ = now;
    if (xTaskCreatePinnedToCore(workerEntry, "coronet-panda", kWorkerStackBytes,
                               this, 2, &workerTask_, 0) != pdPASS) {
        workerTask_ = nullptr;
        updateState([](SystemState& current) {
            current.pandaConnected = false;
            current.pandaPhase = PandaWorkflowPhase::Fault;
            strlcpy(current.pandaStatusText, "Panda worker unavailable", sizeof(current.pandaStatusText));
        });
    }
}

void PandaBreathService::workerEntry(void* context) {
    static_cast<PandaBreathService*>(context)->workerLoop();
}

void PandaBreathService::workerLoop() {
    for (;;) {
        if (resourcesReleased_.load()) {
            const SystemState system = stateSnapshot();
            if (system.maintenanceMode || system.otaTlsWindowActive) {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
        }
        // Publish busy before reading the maintenance flag; only this task owns socket_.
        resourcesReleased_.store(false);
        service();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void PandaBreathService::service() {
    SystemState system = stateSnapshot();
    if (system.maintenanceMode || system.otaTlsWindowActive) {
        observedPrinterEventSequence_ = system.printerStateEventSequence;
        if (socketConfigured_) disconnect();
        resourcesReleased_.store(true);
        return;
    }
    if (applyRequested_.exchange(false)) {
        observedSettingsRevision_ = 0;
    }
    if (observedSettingsRevision_ != settingsService().revision()) configureFromSettings();

    if (discoveryRequested_.exchange(false)) {
        performDiscovery();
        return;
    }

    if (!observedEnabled_ || !configuredHost_[0]) {
        observedPrinterEventSequence_ = system.printerStateEventSequence;
        if (socketConfigured_) disconnect();
        resourcesReleased_.store(true);
        updateState([](SystemState& current) { current.pandaConnected = false; });
        if (static_cast<int32_t>(discoveryStatusUntilMs_ - millis()) <= 0) {
            if (!observedEnabled_ && oneShotComplete_) {
                setPhase(PandaWorkflowPhase::Complete, "Panda cycle complete");
            } else {
                setPhase(PandaWorkflowPhase::Idle,
                         observedEnabled_ ? "Panda address required" : "Panda disabled");
            }
        }
        return;
    }
    if (WiFi.status() != WL_CONNECTED) {
        observedPrinterEventSequence_ = system.printerStateEventSequence;
        updateState([](SystemState& current) { current.pandaConnected = false; });
        setPhase(PandaWorkflowPhase::Idle, "Waiting for Wi-Fi");
        return;
    }

    connectIfNeeded();
    if (socketConfigured_) socket_.loop();

    // A maintenance request may have arrived during a blocking TCP operation.
    system = stateSnapshot();
    if (system.maintenanceMode || system.otaTlsWindowActive) {
        disconnect();
        resourcesReleased_.store(true);
        return;
    }

    if (settingsService().revision() != observedSettingsRevision_) return;
    const uint32_t now = millis();
    if ((connected_ && commandDirty_) || now - lastWorkflowMs_ >= kWorkflowIntervalMs) {
        lastWorkflowMs_ = now;
        updateWorkflow(now);
    }
    sendDesired(false);
}

void PandaBreathService::applyNow() {
    applyRequested_.store(true);
}

void PandaBreathService::requestDiscovery() {
    discoveryRequested_.store(true);
    updateState([](SystemState& system) {
        strlcpy(system.pandaStatusText, "Panda discovery queued", sizeof(system.pandaStatusText));
    });
}

void PandaBreathService::performDiscovery() {
    if (WiFi.status() != WL_CONNECTED) {
        updateState([](SystemState& system) {
            strlcpy(system.pandaStatusText, "Connect Wi-Fi before discovery",
                    sizeof(system.pandaStatusText));
        });
        discoveryStatusUntilMs_ = millis() + kDiscoveryMessageMs;
        return;
    }

    updateState([](SystemState& system) {
        strlcpy(system.pandaStatusText, "Searching for Panda Breath",
                sizeof(system.pandaStatusText));
    });
    if (!wifiService().acquireMdns(1500, pdMS_TO_TICKS(250))) {
        updateState([](SystemState& system) {
            strlcpy(system.pandaStatusText, "Panda discovery unavailable",
                    sizeof(system.pandaStatusText));
        });
        discoveryStatusUntilMs_ = millis() + kDiscoveryMessageMs;
        return;
    }

    const IPAddress address = MDNS.queryHost("PandaBreath", kDiscoveryQueryMs);
    wifiService().releaseMdns();
    if (!address || address == IPAddress(0, 0, 0, 0)) {
        updateState([](SystemState& system) {
            strlcpy(system.pandaStatusText, "Panda Breath not found",
                    sizeof(system.pandaStatusText));
        });
        discoveryStatusUntilMs_ = millis() + kDiscoveryMessageMs;
        return;
    }

    const String host = address.toString();
    settingsService().update([&host](AppSettings& settings) {
        strlcpy(settings.pandaHost, host.c_str(), sizeof(settings.pandaHost));
        settings.pandaEnabled = true;
    });
    configureFromSettings();
    updateState([](SystemState& system) {
        strlcpy(system.pandaStatusText, "Panda Breath found; connecting",
                sizeof(system.pandaStatusText));
    });
    discoveryStatusUntilMs_ = millis() + kDiscoveryMessageMs;
}

void PandaBreathService::disconnect() {
    if (connected_) sendOff();
    socket_.disconnect();
    connected_ = false;
    socketConfigured_ = false;
    updateState([](SystemState& system) { system.pandaConnected = false; });
}

void PandaBreathService::logStatus() const {
    const AppSettings settings = settingsService().settings();
    const SystemState system = stateSnapshot();
    Serial.printf(
        "[panda] enabled=%u host=%s socket=%u phase=%u target=%uC current=%.1fC heating=%u status=%s\n",
        settings.pandaEnabled ? 1U : 0U,
        settings.pandaHost[0] ? settings.pandaHost : "-", system.pandaConnected ? 1U : 0U,
        static_cast<unsigned>(system.pandaPhase), static_cast<unsigned>(system.pandaTargetTempC),
        system.pandaCurrentTempC, system.pandaHeating ? 1U : 0U, system.pandaStatusText);
}

void PandaBreathService::configureFromSettings() {
    const AppSettings settings = settingsService().snapshot(&observedSettingsRevision_);
    const bool workflowChanged = observedWorkflowSettings_ &&
        (settings.pandaMode != observedMode_ ||
         (settings.pandaEnabled && !observedEnabled_));
    if (workflowChanged) {
        automaticSawPrint_ = false;
        holdStartedMs_ = 0;
        phaseStartedMs_ = 0;
        temperingStartTempC_ = NAN;
        oneShotComplete_ = false;
        temperingInitialized_ = false;
        dryingInitialized_ = false;
        observedPrinterEventSequence_ = stateSnapshot().printerStateEventSequence;
        requestOff();
        commandDirty_ = true;
    }
    observedMode_ = settings.pandaMode;
    observedEnabled_ = settings.pandaEnabled;
    observedWorkflowSettings_ = true;
    char normalized[65] = "";
    normalizeHost(settings.pandaHost, normalized);
    if (strcmp(normalized, configuredHost_) != 0) {
        disconnect();
        strlcpy(configuredHost_, normalized, sizeof(configuredHost_));
    }
    // Re-evaluate the current cycle without restarting a drying timer for unrelated edits.
    lastWorkflowMs_ = millis() - kWorkflowIntervalMs;
}

void PandaBreathService::connectIfNeeded() {
    if (socketConfigured_ || !configuredHost_[0]) return;
    const uint32_t now = millis();
    if (now - lastConnectAttemptMs_ < kConnectRetryMs) return;
    lastConnectAttemptMs_ = now;
    socket_.begin(configuredHost_, 80, "/ws");
    socketConfigured_ = true;
    updateState([](SystemState& system) {
        strlcpy(system.pandaStatusText, "Connecting to Panda Breath", sizeof(system.pandaStatusText));
    });
}

void PandaBreathService::handleEvent(WStype_t type, uint8_t* payload, size_t length) {
    switch (type) {
        case WStype_CONNECTED:
            connected_ = true;
            updateState([](SystemState& system) { system.pandaConnected = true; });
            commandDirty_ = true;
            Serial.printf("[panda] connected to %s\n", configuredHost_);
            break;
        case WStype_DISCONNECTED:
            connected_ = false;
            updateState([](SystemState& system) {
                system.pandaConnected = false;
                strlcpy(system.pandaStatusText, "Panda disconnected", sizeof(system.pandaStatusText));
            });
            break;
        case WStype_TEXT:
            handleMessage(payload, length);
            break;
        default:
            break;
    }
}

void PandaBreathService::handleMessage(const uint8_t* payload, size_t length) {
    JsonDocument document;
    if (deserializeJson(document, payload, length) != DeserializationError::Ok) return;
    JsonVariantConst root = document["settings"].is<JsonObjectConst>()
                                ? document["settings"].as<JsonVariantConst>()
                                : document.as<JsonVariantConst>();
    const bool hasCurrent = root["current_temp"].is<float>() || root["temp"].is<float>() ||
                            root["temperature"].is<float>();
    const float current = root["current_temp"].is<float>() ? root["current_temp"].as<float>() :
                          root["temp"].is<float>() ? root["temp"].as<float>() :
                          root["temperature"].as<float>();
    const bool hasTarget = root["target_temp"].is<int>();
    const uint8_t target = hasTarget ? root["target_temp"].as<uint8_t>() : 0;
    const bool hasHeating = root["work_on"].is<bool>() || root["isrunning"].is<int>();
    const bool heating = root["work_on"].is<bool>() ? root["work_on"].as<bool>() :
                         root["isrunning"].as<int>() != 0;
    updateState([&](SystemState& system) {
        if (hasCurrent) system.pandaCurrentTempC = current;
        if (hasTarget) system.pandaTargetTempC = target;
        if (hasHeating) system.pandaHeating = heating;
    });
}

void PandaBreathService::updateWorkflow(uint32_t now) {
    // Keep an expired cycle off while waiting for the transport to accept both STOP writes.
    if (oneShotComplete_) return;
    const AppSettings& settings = settingsService().settings();
    const SystemState system = stateSnapshot();
    const PrinterState printer = system.printerState;
    const bool printerError = printer == PrinterState::Error;
    const bool printCompleted = system.printerStateEventSequence != observedPrinterEventSequence_ &&
                                (system.printerEventFrom == PrinterState::Printing ||
                                 system.printerEventFrom == PrinterState::Paused) &&
                                system.printerEventTo == PrinterState::Complete;
    observedPrinterEventSequence_ = system.printerStateEventSequence;
    if (!settings.pandaEnabled || settings.pandaMode == PandaBreathMode::Off || printerError) {
        automaticSawPrint_ = false;
        holdStartedMs_ = 0;
        requestOff();
        setPhase(printerError ? PandaWorkflowPhase::Fault : PandaWorkflowPhase::Idle,
                 printerError ? "Panda stopped: printer error" : "Panda off");
    } else if (settings.pandaMode == PandaBreathMode::FilamentDrying) {
        automaticSawPrint_ = false;
        const DryProfile profile = dryProfile();
        if (!dryingInitialized_) {
            dryingStartedMs_ = now;
            dryingInitialized_ = true;
        }
        const uint32_t durationMs = static_cast<uint32_t>(profile.hours) * 3600000UL;
        if (now - dryingStartedMs_ >= durationMs) {
            finishOneShotMode(PandaWorkflowPhase::Complete, "Filament drying complete");
            return;
        }
        requestDry(profile.temperatureC, profile.hours);
        setPhase(PandaWorkflowPhase::Drying, "Filament drying");
    } else {
        if (settings.pandaMode == PandaBreathMode::Automatic &&
            (printer == PrinterState::Printing || printer == PrinterState::Paused)) {
            automaticSawPrint_ = true;
            temperingInitialized_ = false;
        }
        float controlTempC = NAN;
        if (!controlTemperature(now, controlTempC)) {
            requestOff();
            setPhase(PandaWorkflowPhase::Fault, "Waiting for printer chamber temperature");
            return;
        }

        if (settings.pandaMode == PandaBreathMode::ForcedOn) {
            automaticSawPrint_ = false;
            requestControlledHeat(settings.pandaTargetTempC, controlTempC,
                                  PandaWorkflowPhase::Holding, "Forced chamber hold");
        } else if (settings.pandaMode == PandaBreathMode::PreheatHold) {
            automaticSawPrint_ = false;
            if (printer == PrinterState::Printing || printer == PrinterState::Paused) {
                holdStartedMs_ = 0;
                settingsService().update([](AppSettings& current) {
                    current.pandaMode = PandaBreathMode::Automatic;
                });
                requestControlledHeat(settings.pandaPrintTargetTempC, controlTempC,
                                      PandaWorkflowPhase::PrintHold, "Print chamber hold");
                return;
            }
            if (!holdStartedMs_ &&
                controlTempC >= static_cast<float>(settings.pandaTargetTempC) - kPreheatReadyMarginC) {
                holdStartedMs_ = now;
            }
            const PandaWorkflowPhase phase = holdStartedMs_ ? PandaWorkflowPhase::Holding
                                                            : PandaWorkflowPhase::Preheating;
            requestControlledHeat(settings.pandaTargetTempC, controlTempC, phase,
                                  holdStartedMs_ ? "Preheat hold" : "Preheating chamber");
            const uint32_t holdMs = static_cast<uint32_t>(settings.pandaPreheatHoldMinutes) * 60000UL;
            if (holdStartedMs_ && now - holdStartedMs_ >= holdMs) {
                finishOneShotMode(PandaWorkflowPhase::Complete, "Preheat hold complete");
            }
        } else if (settings.pandaMode == PandaBreathMode::Automatic) {
            if (printer == PrinterState::Printing || printer == PrinterState::Paused) {
                automaticSawPrint_ = true;
                requestControlledHeat(settings.pandaPrintTargetTempC, controlTempC,
                                      PandaWorkflowPhase::PrintHold,
                                      printer == PrinterState::Paused
                                          ? "Print paused: chamber hold"
                                          : "Automatic print hold");
            } else if (printer == PrinterState::Complete && (automaticSawPrint_ || printCompleted) &&
                       settings.pandaTemperingAfterPrint) {
                automaticSawPrint_ = false;
                temperingStartTempC_ = constrain(controlTempC, 0.0f, 80.0f);
                phaseStartedMs_ = now;
                temperingInitialized_ = true;
                requestControlledHeat(temperingTarget(now), controlTempC,
                                      PandaWorkflowPhase::Tempering, "Post-print tempering");
            } else if (temperingInitialized_ &&
                       settings.pandaTemperingAfterPrint) {
                const uint32_t durationMs =
                    static_cast<uint32_t>(settings.pandaTemperingDurationMinutes) * 60000UL;
                if (!durationMs || now - phaseStartedMs_ >= durationMs) {
                    finishOneShotMode(PandaWorkflowPhase::Complete,
                                      "Post-print tempering complete");
                } else {
                    const uint8_t target = temperingTarget(now);
                    if (target == 0U) {
                        requestOff();
                        setPhase(PandaWorkflowPhase::Tempering, "Post-print tempering to off");
                    } else {
                        requestControlledHeat(target, controlTempC,
                                              PandaWorkflowPhase::Tempering,
                                              "Post-print tempering");
                    }
                }
            } else if (automaticSawPrint_ || printCompleted || temperingInitialized_) {
                automaticSawPrint_ = false;
                finishOneShotMode(PandaWorkflowPhase::Complete, "Print ended: Panda off");
            } else {
                requestOff();
                setPhase(PandaWorkflowPhase::WaitingForPrint, "Automatic: waiting for print");
            }
        } else if (settings.pandaMode == PandaBreathMode::Tempering) {
            automaticSawPrint_ = false;
            if (!temperingInitialized_) {
                temperingStartTempC_ = constrain(controlTempC, 0.0f, 80.0f);
                phaseStartedMs_ = now;
                temperingInitialized_ = true;
                setPhase(PandaWorkflowPhase::Tempering, "Controlled tempering");
            }
            const uint32_t durationMs =
                static_cast<uint32_t>(settings.pandaTemperingDurationMinutes) * 60000UL;
            if (!durationMs || now - phaseStartedMs_ >= durationMs) {
                finishOneShotMode(PandaWorkflowPhase::Complete, "Tempering complete");
            } else {
                const uint8_t target = temperingTarget(now);
                if (target == 0U) {
                    requestOff();
                    setPhase(PandaWorkflowPhase::Tempering, "Tempering ramp to off");
                } else {
                    requestControlledHeat(target, controlTempC,
                                          PandaWorkflowPhase::Tempering,
                                          "Controlled tempering");
                }
            }
        }
    }
}

void PandaBreathService::setPhase(PandaWorkflowPhase phase, const char* text) {
    updateState([&](SystemState& system) {
        system.pandaPhase = phase;
        strlcpy(system.pandaStatusText, text ? text : "", sizeof(system.pandaStatusText));
    });
}

void PandaBreathService::requestOff() {
    if (desiredOn_ || desiredDrying_ || desiredTargetC_ != 0U) commandDirty_ = true;
    desiredOn_ = false;
    desiredDrying_ = false;
    desiredTargetC_ = 0;
    desiredHours_ = 0;
    updateState([](SystemState& system) { system.pandaTargetTempC = 0; });
}

void PandaBreathService::requestControlledHeat(uint8_t targetC, float currentTempC,
                                               PandaWorkflowPhase phase, const char* text) {
    bool wantsHeat = desiredOn_ && !desiredDrying_;
    if (currentTempC <= static_cast<float>(targetC) - kHeatOnMarginC) wantsHeat = true;
    else if (currentTempC >= static_cast<float>(targetC) + kHeatOffMarginC) wantsHeat = false;
    if (desiredOn_ != wantsHeat || desiredDrying_ || desiredTargetC_ != targetC) commandDirty_ = true;
    desiredOn_ = wantsHeat;
    desiredDrying_ = false;
    desiredTargetC_ = targetC;
    desiredHours_ = 0;
    updateState([targetC](SystemState& system) { system.pandaTargetTempC = targetC; });
    setPhase(phase, text);
}

void PandaBreathService::requestDry(uint8_t targetC, uint8_t hours) {
    if (!desiredOn_ || !desiredDrying_ || desiredTargetC_ != targetC || desiredHours_ != hours) commandDirty_ = true;
    desiredOn_ = true;
    desiredDrying_ = true;
    desiredTargetC_ = targetC;
    desiredHours_ = hours;
    updateState([targetC](SystemState& system) { system.pandaTargetTempC = targetC; });
}

void PandaBreathService::sendDesired(bool force) {
    if (!connected_) return;
    const uint32_t now = millis();
    if (!force && !commandDirty_) {
        if (commandFailed_) {
            if (now - lastCommandMs_ < kWorkflowIntervalMs) return;
        } else if (desiredDrying_ || now - lastCommandMs_ < kCommandRefreshMs) {
            return;
        }
    }
    bool sent = false;
    if (!desiredOn_) sent = sendOff();
    else if (desiredDrying_) {
        const uint32_t elapsedHours = (now - dryingStartedMs_) / 3600000UL;
        if (elapsedHours < desiredHours_) {
            sent = sendDry(desiredTargetC_, desiredHours_ - elapsedHours);
        }
    } else sent = sendHeat(desiredTargetC_);
    if (!sent && desiredOn_) sendOff();
    if (oneShotComplete_ && !desiredOn_) {
        if (sent) {
            AppSettings finished = settingsService().snapshot();
            finished.pandaEnabled = false;
            sent = settingsService().replaceIfRevision(finished, observedSettingsRevision_);
            if (sent) observedEnabled_ = false;
        }
        if (!sent) setPhase(PandaWorkflowPhase::Fault, "Panda stop pending");
    }
    commandFailed_ = !sent;
    commandDirty_ = false;
    lastCommandMs_ = millis();
}

bool PandaBreathService::sendSettings(const char* fieldsJson) {
    if (!connected_ || !fieldsJson || !fieldsJson[0]) return false;
    String message = "{\"settings\":";
    message += fieldsJson;
    message += '}';
    return socket_.sendTXT(message);
}

bool PandaBreathService::sendOff() {
    const bool first = sendSettings("{\"isrunning\":0,\"drying_running\":false,\"target_temp\":0}");
    const bool second = sendSettings("{\"work_on\":false}");
    if (first && second) updateState([](SystemState& system) { system.pandaHeating = false; });
    return first && second;
}

bool PandaBreathService::canStart() const {
    const SystemState system = stateSnapshot();
    if (!connected_ || !observedEnabled_ || system.maintenanceMode || system.otaTlsWindowActive ||
        system.printerState == PrinterState::Error ||
        settingsService().revision() != observedSettingsRevision_) return false;
    const uint32_t now = millis();
    if (desiredDrying_) {
        return dryingInitialized_ && now - dryingStartedMs_ < desiredHours_ * 3600000UL;
    }
    return system.printerStateEventSequence == observedPrinterEventSequence_ &&
           chamberDataFresh(system, now);
}

bool PandaBreathService::sendHeat(uint8_t targetC) {
    char message[96] = "";
    if (!canStart() || !sendSettings("{\"isrunning\":0,\"drying_running\":false}") ||
        !sendSettings("{\"work_mode\":2}")) return false;
    snprintf(message, sizeof(message), "{\"set_temp\":%u,\"target_temp\":%u}", targetC, targetC);
    const bool ok = sendSettings(message) && canStart() && sendSettings("{\"work_on\":true}");
    if (ok) updateState([](SystemState& system) { system.pandaHeating = true; });
    return ok;
}

bool PandaBreathService::sendDry(uint8_t targetC, uint8_t hours) {
    char message[64] = "";
    if (!canStart() || !sendSettings("{\"work_mode\":3}")) return false;
    snprintf(message, sizeof(message), "{\"custom_temp\":%u}", targetC);
    if (!sendSettings(message)) return false;
    snprintf(message, sizeof(message), "{\"custom_timer\":%u}", hours);
    if (!sendSettings(message)) return false;
    snprintf(message, sizeof(message), "{\"filament_temp\":%u}", targetC);
    if (!sendSettings(message)) return false;
    snprintf(message, sizeof(message), "{\"filament_timer\":%u}", hours);
    const bool ok = sendSettings(message) && canStart() &&
                    sendSettings("{\"isrunning\":1,\"drying_running\":true}") &&
                    canStart() && sendSettings("{\"work_on\":true}");
    if (ok) updateState([](SystemState& system) { system.pandaHeating = true; });
    return ok;
}

bool PandaBreathService::controlTemperature(uint32_t now, float& temperatureC) const {
    const SystemState system = stateSnapshot();
    if (!chamberDataFresh(system, now)) {
        temperatureC = NAN;
        return false;
    }
    temperatureC = system.chamberTempC;
    return true;
}

void PandaBreathService::finishOneShotMode(PandaWorkflowPhase phase, const char* text) {
    requestOff();
    automaticSawPrint_ = false;
    holdStartedMs_ = 0;
    temperingStartTempC_ = NAN;
    oneShotComplete_ = true;
    commandDirty_ = true;
    if (connected_) setPhase(phase, text);
    else setPhase(PandaWorkflowPhase::Fault, "Panda stop pending");
}

PandaBreathService::DryProfile PandaBreathService::dryProfile() const {
    const AppSettings& settings = settingsService().settings();
    switch (settings.pandaDryPreset) {
        case PandaDryPreset::Petg: return {60, settings.pandaDryHours};
        case PandaDryPreset::AbsAsa: return {60, settings.pandaDryHours};
        case PandaDryPreset::Tpu: return {45, settings.pandaDryHours};
        case PandaDryPreset::NylonPa: return {60, settings.pandaDryHours};
        case PandaDryPreset::Pc: return {60, settings.pandaDryHours};
        case PandaDryPreset::Custom: return {settings.pandaTargetTempC, settings.pandaDryHours};
        case PandaDryPreset::Pla:
        default: return {55, settings.pandaDryHours};
    }
}

uint8_t PandaBreathService::temperingTarget(uint32_t now) const {
    const AppSettings& settings = settingsService().settings();
    const float start = isnan(temperingStartTempC_)
                            ? static_cast<float>(settings.pandaPrintTargetTempC)
                            : temperingStartTempC_;
    const uint8_t end = settings.pandaTemperingEndTempC;
    const uint32_t duration = static_cast<uint32_t>(settings.pandaTemperingDurationMinutes) * 60000UL;
    if (!duration || now - phaseStartedMs_ >= duration) return 0;
    const uint32_t elapsed = now - phaseStartedMs_;
    const float ratio = static_cast<float>(elapsed) / static_cast<float>(duration);
    const float target = start + (static_cast<float>(end) - start) * ratio;
    if (target <= 0.5f) return 0;
    return static_cast<uint8_t>(constrain(static_cast<int>(roundf(target)), 1, 60));
}

void PandaBreathService::normalizeHost(const char* input, char output[65]) {
    output[0] = '\0';
    if (!input) return;
    const char* start = input;
    if (strncmp(start, "http://", 7) == 0) start += 7;
    else if (strncmp(start, "https://", 8) == 0) start += 8;
    size_t length = strcspn(start, "/:");
    length = min(length, static_cast<size_t>(64));
    memcpy(output, start, length);
    output[length] = '\0';
}

}
