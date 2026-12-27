#pragma once

#include <Arduino.h>
#include <SPI.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "../core/ProductTypes.h"
#include "LedAnimations.h"
#include "LedPreviewFrame.h"

namespace coronet {

struct AppSettings;

enum class LedCalibrationColor : uint8_t {
    Red = 0,
    Orange,
    Yellow,
    Green,
    Cyan,
    Blue,
    Violet,
    Magenta,
    Count,
};

RgbwColor ledCalibrationReferenceColor(LedCalibrationColor color);

class LedService {
public:
    void begin();
    void loop();
    bool requestPreview(LedCategory category, uint8_t animation,
                        uint32_t durationMs = 10000, bool legacy = false);
    void cancelPreview();
    bool startColorCalibration(LedCalibrationColor color = LedCalibrationColor::Red);
    void setColorCalibrationColor(LedCalibrationColor color);
    void stopColorCalibration();
    bool copyFrame(RgbwColor* output, size_t count) const;
    bool copyPreviewFrame(ledpreview::Frame& output) const;
    void logStatus();

private:
    static constexpr uint32_t FrameIntervalMs = 20;
    static constexpr uint32_t SpiClockHz = 3200000;
    static constexpr uint32_t TaskStackBytes = 5120;
    // LED deadlines outrank LVGL (priority 16); system WiFi/BT tasks remain higher.
    static constexpr UBaseType_t TaskPriority = 18;
    static constexpr UBaseType_t BootTaskPriority = 22;
    static constexpr BaseType_t TaskCore = 1;

    static void taskEntry(void* context);
    void taskLoop();
    bool allocateBuffers();
    void releaseBuffers();
    void render(uint32_t now);
    bool renderColorCalibration(uint32_t now);
    void renderBoot(uint32_t elapsedMs, bool full, bool performanceStarted,
                    const AppSettings& settings);
    void renderCategory(LedCategory category, uint8_t animation,
                        const LedAnimationContext& context, bool legacy = false);
    void renderIdle(uint8_t animation, const LedAnimationContext& context);
    void renderPrint(uint8_t animation, const LedAnimationContext& context);
    void renderPause(uint8_t animation, const LedAnimationContext& context);
    void renderError(uint8_t animation, const LedAnimationContext& context);
    void renderFinish(uint8_t animation, const LedAnimationContext& context);
    void renderOther(uint8_t animation, const LedAnimationContext& context);
    void applyInsidePolicy(const AppSettings& settings);
    void applyOutputPolicies(const AppSettings& settings);
    bool smoothAndEncode(const AppSettings& settings, bool immediate = false,
                         uint8_t step = 12U);
    void encodeFrame();
    void transmitEncodedFrame(int64_t deadlineUs = 0);

    void clearTarget();
    void setPhysical(uint16_t index, const RgbwColor& color);
    void addPhysical(uint16_t index, const RgbwColor& color);
    void setSection(LedSection section, uint16_t logical, const RgbwColor& color);
    void addSectionSubpixel(LedSection section, uint32_t positionQ8,
                            const RgbwColor& color, bool wrap = false);
    void setOuterVisualPathPixel(uint16_t path, const RgbwColor& color);
    void addOuterVisualPathSubpixel(uint32_t pathQ8, const RgbwColor& color,
                                    bool wrap = true);
    void fillSection(LedSection section, const RgbwColor& color);
    uint16_t sectionCount(LedSection section) const;
    uint16_t sectionPhysicalIndex(LedSection section, uint16_t logical) const;
    RgbwColor decorativeHsv(LedCategory category, uint8_t hue, uint8_t saturation,
                            uint8_t value) const;
    RgbwColor decorativeSpectrumAt(LedCategory category, uint32_t now,
                                   uint16_t msPerHue, uint32_t phaseOffset,
                                   uint8_t saturation, uint8_t value) const;

    SPIClass* spi_ = nullptr;
    TaskHandle_t task_ = nullptr;
    RgbwColor* targetFrame_ = nullptr;
    RgbwColor* currentFrame_ = nullptr;
    RgbwColor* previewFrame_ = nullptr;
    uint8_t* txBuffer_ = nullptr;
    mutable portMUX_TYPE frameMux_ = portMUX_INITIALIZER_UNLOCKED;
    mutable portMUX_TYPE previewMux_ = portMUX_INITIALIZER_UNLOCKED;
    portMUX_TYPE outputMux_ = portMUX_INITIALIZER_UNLOCKED;
    bool started_ = false;
    bool bootActive_ = false;
    bool bootFrameInitialized_ = false;
    bool encodedMirror_ = false;
    bool previewActive_ = false;
    bool previewLegacy_ = false;
    bool colorCalibrationActive_ = false;
    uint32_t calibrationActivityMs_ = 0;
    bool frameMirror_ = false;
    int16_t frameColorRemixDegrees_[enumCount(LedCategory{})] = {};
    LedCategory previewCategory_ = LedCategory::Idle;
    uint8_t previewAnimation_ = 0;
    uint32_t previewStartedMs_ = 0;
    uint32_t previewDurationMs_ = 10000;
    uint32_t previewUntilMs_ = 0;
    LedCalibrationColor colorCalibrationColor_ = LedCalibrationColor::Red;
    uint32_t lastFrameMs_ = 0;
    uint32_t shows_ = 0;
    uint32_t skippedShows_ = 0;
    uint32_t lastFrameStartedUs_ = 0;
    uint32_t frameIntervalMinUs_ = 0;
    uint32_t frameIntervalMaxUs_ = 0;
    uint32_t frameIntervalAverageUs_ = 0;
    uint32_t maxRenderUs_ = 0;
    uint32_t lastTransmitUs_ = 0;
    uint32_t transmitIntervalMinUs_ = 0;
    uint32_t transmitIntervalMaxUs_ = 0;
    uint32_t maxTransmitUs_ = 0;
    UBaseType_t appliedTaskPriority_ = TaskPriority;
    uint32_t lastPrinterEventSequence_ = 0;
    bool snakeFinishActive_ = false;
    uint32_t snakeFinishStartedMs_ = 0;
    uint8_t lastPrintAnimation_ = 0xFF;
    bool snakeWasPreview_ = false;
    uint32_t snakePreviewStartedMs_ = 0;
    uint32_t snakeLastStepMs_ = 0;
    uint16_t snakeHead_ = 0;
    uint16_t snakeFood_ = 0;
    uint8_t snakeLength_ = 2;
    uint8_t snakeGrowthBucket_ = 0;
    uint32_t stabilitySampleMs_ = 0;
    float stabilityLastToolC_ = NAN;
    float stabilityLastChamberC_ = NAN;
    uint8_t stabilityJitter_ = 0;
    bool stabilityWasPreview_ = false;
};

LedService& ledService();

}
