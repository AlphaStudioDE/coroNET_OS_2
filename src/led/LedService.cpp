#include "LedService.h"
#include "LegacyLedRenderer.h"

#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <time.h>

#include "../config/HardwareConfig.h"
#include "../boot/BootExperience.h"
#include "../core/SystemState.h"
#include "../settings/SettingsService.h"
#include "LedBrightnessCurve.h"

namespace coronet {

namespace {

#if defined(HSPI)
constexpr uint8_t LedSpiHost = HSPI;
#else
constexpr uint8_t LedSpiHost = FSPI;
#endif

constexpr uint8_t NibbleLutHi[16] = {
    0x88, 0x88, 0x88, 0x88, 0x8C, 0x8C, 0x8C, 0x8C,
    0xC8, 0xC8, 0xC8, 0xC8, 0xCC, 0xCC, 0xCC, 0xCC,
};
constexpr uint8_t NibbleLutLo[16] = {
    0x88, 0x8C, 0xC8, 0xCC, 0x88, 0x8C, 0xC8, 0xCC,
    0x88, 0x8C, 0xC8, 0xCC, 0x88, 0x8C, 0xC8, 0xCC,
};
constexpr uint32_t FullLedHandoffStartMs = 31800U;
constexpr uint32_t QuickLedHandoffStartMs = 2700U;
constexpr uint8_t CalibrationPointCount = 8U;
constexpr uint8_t CalibrationReferenceHues[CalibrationPointCount] = {
    0U, 21U, 43U, 85U, 128U, 170U, 191U, 213U,
};

void previewRgb(const RgbwColor& color, bool linearWhite, uint8_t* output) {
    const uint8_t peak = max(color.r, max(color.g, color.b));
    const uint8_t linearPeak = ledcurve::decode(peak);
    const uint8_t rgbR = peak ? static_cast<uint8_t>(
        (static_cast<uint16_t>(color.r) * linearPeak + peak / 2U) / peak) : 0U;
    const uint8_t rgbG = peak ? static_cast<uint8_t>(
        (static_cast<uint16_t>(color.g) * linearPeak + peak / 2U) / peak) : 0U;
    const uint8_t rgbB = peak ? static_cast<uint8_t>(
        (static_cast<uint16_t>(color.b) * linearPeak + peak / 2U) / peak) : 0U;
    const uint8_t white = linearWhite ? color.w : ledcurve::decode(color.w);
    output[0] = static_cast<uint8_t>(min<uint16_t>(255U, rgbR + white));
    output[1] = static_cast<uint8_t>(min<uint16_t>(255U, rgbG + white));
    output[2] = static_cast<uint8_t>(min<uint16_t>(255U, rgbB + white));
}
constexpr uint8_t CalibrationReferenceSaturation = 220U;

LedService gLedService;

struct LedRuntimeState {
    uint32_t bootMs = 0;
    bool quietActive = false;
    PrinterState printerState = PrinterState::Unknown;
    uint32_t printerStateEventSequence = 0;
    PrinterState printerEventFrom = PrinterState::Unknown;
    PrinterState printerEventTo = PrinterState::Unknown;
    uint8_t printProgress = 0;
    uint8_t activeTool = 0;
    float activeToolTempC = NAN;
    float bedTempC = NAN;
    float chamberTempC = NAN;
    uint32_t filamentColorRgb = 0xFFFFFF;
    uint32_t filamentColorsRgb[4] = {};
    uint8_t filamentColorMask = 0;
    uint32_t printDurationSec = 0;
    uint32_t printEtaSec = 0;
    bool printerConnected = false;
    bool printerTelemetryValid = false;
    bool wifiConnected = false;
    bool audioPlaying = false;
    bool timeReady = false;
    bool ventFailsafe = false;
    uint32_t lastPrinterUpdateMs = 0;
    uint32_t lastTouchMs = 0;
};

LedRuntimeState captureLedRuntimeState() {
    const SystemState source = stateSnapshot();
    LedRuntimeState copy;
    copy.bootMs = source.bootMs;
    copy.quietActive = source.quietActive;
    copy.printerState = source.printerState;
    copy.printerStateEventSequence = source.printerStateEventSequence;
    copy.printerEventFrom = source.printerEventFrom;
    copy.printerEventTo = source.printerEventTo;
    copy.printProgress = source.printProgress;
    copy.activeTool = source.activeTool;
    copy.activeToolTempC = source.activeToolTempC;
    copy.bedTempC = source.bedTempC;
    copy.chamberTempC = source.chamberTempC;
    copy.filamentColorRgb = source.filamentColorRgb;
    memcpy(copy.filamentColorsRgb, source.filamentColorsRgb, sizeof(copy.filamentColorsRgb));
    copy.filamentColorMask = source.filamentColorMask;
    copy.printDurationSec = source.printDurationSec;
    copy.printEtaSec = source.printEtaSec;
    copy.printerConnected = source.printerConnected;
    copy.printerTelemetryValid = source.printerTelemetryValid;
    copy.wifiConnected = source.wifiConnected;
    copy.audioPlaying = source.audioPlaying;
    copy.timeReady = source.timeReady;
    copy.ventFailsafe = source.ventFailsafe;
    copy.lastPrinterUpdateMs = source.lastPrinterUpdateMs;
    copy.lastTouchMs = source.lastTouchMs;
    return copy;
}

constexpr LedSection VisualOuterSections[3] = {
    LedSection::Left,
    LedSection::Center,
    LedSection::Right,
};

constexpr LedSection VisualAllSections[4] = {
    LedSection::Left,
    LedSection::Center,
    LedSection::Right,
    LedSection::Inside,
};

constexpr uint16_t mappedSectionIndex(LedSection section, uint16_t logical, bool mirror) {
    if (mirror) {
        switch (section) {
            case LedSection::Left: return hw::RightStart + logical;
            case LedSection::Center: return hw::CenterStart + logical;
            case LedSection::Right: return hw::LeftEnd - logical;
            case LedSection::Inside: return hw::InsideEnd - logical;
            default: return 0;
        }
    }
    switch (section) {
        case LedSection::Left: return hw::LeftEnd - logical;
        case LedSection::Center: return hw::CenterEnd - logical;
        case LedSection::Right: return hw::RightStart + logical;
        case LedSection::Inside: return hw::InsideStart + logical;
        default: return 0;
    }
}

static_assert(mappedSectionIndex(LedSection::Right, 0, false) == 0);
static_assert(mappedSectionIndex(LedSection::Right, hw::RightCount - 1U, false) == 10);
static_assert(mappedSectionIndex(LedSection::Center, 0, false) == 30);
static_assert(mappedSectionIndex(LedSection::Center, hw::CenterCount - 1U, false) == 11);
static_assert(mappedSectionIndex(LedSection::Left, 0, false) == 41);
static_assert(mappedSectionIndex(LedSection::Left, hw::LeftCount - 1U, false) == 31);
static_assert(mappedSectionIndex(LedSection::Inside, 0, false) == 42);
static_assert(mappedSectionIndex(LedSection::Inside, hw::InsideCount - 1U, false) == 59);
static_assert(mappedSectionIndex(LedSection::Left, 0, true) == 0);
static_assert(mappedSectionIndex(LedSection::Center, 0, true) == 11);
static_assert(mappedSectionIndex(LedSection::Right, 0, true) == 41);
static_assert(mappedSectionIndex(LedSection::Inside, 0, true) == 59);

uint8_t clampByte(int value) {
    if (value < 0) return 0;
    if (value > 255) return 255;
    return static_cast<uint8_t>(value);
}

uint8_t wave8(uint8_t phase) {
    const uint8_t triangle = phase < 128 ? static_cast<uint8_t>(phase * 2U)
                                         : static_cast<uint8_t>((255U - phase) * 2U);
    return static_cast<uint8_t>((static_cast<uint16_t>(triangle) * triangle + 255U) / 255U);
}

uint8_t wave8At(uint32_t now, uint16_t msPerPhase, uint32_t phaseOffset = 0U) {
    if (!msPerPhase) return wave8(static_cast<uint8_t>(phaseOffset));
    const uint32_t whole = now / msPerPhase;
    const uint16_t fraction = static_cast<uint16_t>(now % msPerPhase);
    const uint8_t firstPhase = static_cast<uint8_t>(whole + phaseOffset);
    const uint8_t first = wave8(firstPhase);
    const uint8_t second = wave8(static_cast<uint8_t>(firstPhase + 1U));
    return static_cast<uint8_t>(
        (static_cast<uint32_t>(first) * (msPerPhase - fraction) +
         static_cast<uint32_t>(second) * fraction + msPerPhase / 2U) /
        msPerPhase);
}

uint8_t wave8AtReverse(uint32_t now, uint16_t msPerPhase,
                       uint32_t phaseOffset = 0U) {
    if (!msPerPhase) return wave8(static_cast<uint8_t>(phaseOffset));
    const uint32_t whole = now / msPerPhase;
    const uint16_t fraction = static_cast<uint16_t>(now % msPerPhase);
    const uint8_t firstPhase = static_cast<uint8_t>(phaseOffset - whole);
    const uint8_t first = wave8(firstPhase);
    const uint8_t second = wave8(static_cast<uint8_t>(firstPhase - 1U));
    return static_cast<uint8_t>(
        (static_cast<uint32_t>(first) * (msPerPhase - fraction) +
         static_cast<uint32_t>(second) * fraction + msPerPhase / 2U) /
        msPerPhase);
}

uint32_t loopingPixelPositionQ8(uint32_t now, uint16_t msPerPixel,
                                uint16_t pixelCount, uint16_t offsetPixels = 0U) {
    if (!msPerPixel || !pixelCount) return 0U;
    const uint32_t cycleQ8 = static_cast<uint32_t>(pixelCount) << 8U;
    const uint64_t travelledQ8 = (static_cast<uint64_t>(now) << 8U) / msPerPixel;
    const uint32_t offsetQ8 = static_cast<uint32_t>(offsetPixels) << 8U;
    return static_cast<uint32_t>((travelledQ8 + offsetQ8) % cycleQ8);
}

uint32_t pingPongPixelPositionQ8(uint32_t now, uint16_t msPerPixel,
                                 uint16_t pixelCount) {
    if (!msPerPixel || pixelCount < 2U) return 0U;
    const uint32_t spanQ8 = static_cast<uint32_t>(pixelCount - 1U) << 8U;
    const uint32_t cycleQ8 = spanQ8 * 2U;
    const uint32_t travelledQ8 = static_cast<uint32_t>(
        ((static_cast<uint64_t>(now) << 8U) / msPerPixel) % cycleQ8);
    return travelledQ8 <= spanQ8 ? travelledQ8 : cycleQ8 - travelledQ8;
}

uint32_t trailingDistanceQ8(uint32_t headQ8, uint16_t pixel,
                            uint16_t pixelCount) {
    const uint32_t cycleQ8 = static_cast<uint32_t>(pixelCount) << 8U;
    return (headQ8 + cycleQ8 - (static_cast<uint32_t>(pixel) << 8U)) % cycleQ8;
}

uint32_t circularDistanceQ8(uint32_t headQ8, uint16_t pixel,
                            uint16_t pixelCount) {
    const uint32_t cycleQ8 = static_cast<uint32_t>(pixelCount) << 8U;
    const uint32_t pixelQ8 = static_cast<uint32_t>(pixel) << 8U;
    const uint32_t direct = headQ8 >= pixelQ8 ? headQ8 - pixelQ8 : pixelQ8 - headQ8;
    return min<uint32_t>(direct, cycleQ8 - direct);
}

uint8_t q8Falloff(uint8_t peak, uint8_t perPixel, uint32_t distanceQ8) {
    const uint32_t reduction =
        (distanceQ8 * static_cast<uint32_t>(perPixel) + 128U) >> 8U;
    return reduction >= peak ? 0U : static_cast<uint8_t>(peak - reduction);
}

uint8_t hash8(uint32_t value) {
    value ^= value >> 16U;
    value *= 0x7FEB352DU;
    value ^= value >> 15U;
    value *= 0x846CA68BU;
    value ^= value >> 16U;
    return static_cast<uint8_t>(value);
}

uint8_t evolvingHash8(uint32_t now, uint16_t intervalMs, uint32_t seed) {
    if (!intervalMs) return hash8(seed);
    const uint32_t tick = now / intervalMs;
    const uint16_t fraction = static_cast<uint16_t>(now % intervalMs);
    const uint8_t first = hash8(tick * 0x9E3779B9U + seed);
    const uint8_t second = hash8((tick + 1U) * 0x9E3779B9U + seed);
    return static_cast<uint8_t>(
        (static_cast<uint32_t>(first) * (intervalMs - fraction) +
         static_cast<uint32_t>(second) * fraction + intervalMs / 2U) /
        intervalMs);
}

RgbwColor hsv(uint8_t hue, uint8_t saturation, uint8_t value) {
    if (saturation == 0) return RgbwColor(value, value, value, 0);
    const uint8_t region = hue / 43U;
    const uint8_t remainder = static_cast<uint8_t>((hue - region * 43U) * 6U);
    const uint8_t p = static_cast<uint8_t>(static_cast<uint16_t>(value) * (255U - saturation) / 255U);
    const uint8_t q = static_cast<uint8_t>((static_cast<uint16_t>(value) *
                                            (255U - (static_cast<uint16_t>(saturation) * remainder / 255U))) / 255U);
    const uint8_t t = static_cast<uint8_t>((static_cast<uint16_t>(value) *
                                            (255U - (static_cast<uint16_t>(saturation) * (255U - remainder) / 255U))) / 255U);
    switch (region) {
        case 0: return RgbwColor(value, t, p);
        case 1: return RgbwColor(q, value, p);
        case 2: return RgbwColor(p, value, t);
        case 3: return RgbwColor(p, q, value);
        case 4: return RgbwColor(t, p, value);
        default: return RgbwColor(value, p, q);
    }
}

uint8_t vividSpectrumHue(uint8_t phase) {
    // A narrow pure-red plateau keeps red visibly red after neighbouring LEDs
    // mix under the status-bar diffuser. The rest of the wheel remains smooth.
    constexpr uint8_t RedPlateau = 12U;
    if (phase <= RedPlateau || phase >= 255U - RedPlateau) return 0U;

    const uint16_t activeSpan = 255U - 2U * RedPlateau;
    return static_cast<uint8_t>(1U +
        (static_cast<uint16_t>(phase - RedPlateau) * 253U + activeSpan / 2U) /
            activeSpan);
}

RgbwColor fromRgb(uint32_t rgb) {
    return RgbwColor(static_cast<uint8_t>(rgb >> 16U),
                     static_cast<uint8_t>(rgb >> 8U),
                     static_cast<uint8_t>(rgb));
}

RgbwColor complementary(const RgbwColor& color) {
    const uint8_t maximum = max(color.r, max(color.g, color.b));
    const uint8_t minimum = min(color.r, min(color.g, color.b));
    if (maximum < 28 || maximum - minimum < 24) return RgbwColor();
    return RgbwColor(static_cast<uint8_t>(255U - color.r),
                     static_cast<uint8_t>(255U - color.g),
                     static_cast<uint8_t>(255U - color.b));
}

bool rgbHue(const RgbwColor& color, uint8_t& hue) {
    const uint8_t maximum = max(color.r, max(color.g, color.b));
    const uint8_t minimum = min(color.r, min(color.g, color.b));
    const uint8_t delta = maximum - minimum;
    if (maximum < 25U || delta < 20U) {
        hue = 0U;
        return false;
    }

    int16_t value = 0;
    if (maximum == color.r) {
        value = static_cast<int16_t>(43L * (static_cast<int16_t>(color.g) - color.b) / delta);
    } else if (maximum == color.g) {
        value = static_cast<int16_t>(85 + 43L * (static_cast<int16_t>(color.b) - color.r) / delta);
    } else {
        value = static_cast<int16_t>(171 + 43L * (static_cast<int16_t>(color.r) - color.g) / delta);
    }
    if (value < 0) value += 256;
    hue = static_cast<uint8_t>(value);
    return true;
}

int16_t interpolateSigned(int16_t first, int16_t second,
                          uint16_t position, uint16_t span) {
    if (!span) return first;
    return static_cast<int16_t>((static_cast<int32_t>(first) * (span - position) +
                                 static_cast<int32_t>(second) * position) /
                                span);
}

uint16_t interpolateUnsigned(uint16_t first, uint16_t second,
                             uint16_t position, uint16_t span) {
    if (!span) return first;
    return static_cast<uint16_t>((static_cast<uint32_t>(first) * (span - position) +
                                  static_cast<uint32_t>(second) * position + span / 2U) /
                                 span);
}

RgbwColor applyUserColorCalibration(const RgbwColor& color,
                                    const AppSettings& settings) {
    const uint8_t peak = max(color.r, max(color.g, color.b));
    const uint8_t low = min(color.r, min(color.g, color.b));
    const uint8_t delta = static_cast<uint8_t>(peak - low);
    uint8_t hue = 0U;
    if (peak < 8U || delta < 8U || !rgbHue(color, hue)) return color;

    uint8_t left = CalibrationPointCount - 1U;
    for (uint8_t index = 0; index + 1U < CalibrationPointCount; ++index) {
        if (hue >= CalibrationReferenceHues[index] &&
            hue < CalibrationReferenceHues[index + 1U]) {
            left = index;
            break;
        }
    }
    const uint8_t right = static_cast<uint8_t>((left + 1U) % CalibrationPointCount);
    const uint16_t start = CalibrationReferenceHues[left];
    const uint16_t end = right == 0U ? 256U : CalibrationReferenceHues[right];
    const uint16_t position = static_cast<uint16_t>(hue) - start;
    const uint16_t span = end - start;

    const int16_t hueDegrees = interpolateSigned(
        settings.ledCalibrationHue[left], settings.ledCalibrationHue[right],
        position, span);
    const uint16_t saturationScale = interpolateUnsigned(
        settings.ledCalibrationSaturation[left], settings.ledCalibrationSaturation[right],
        position, span);
    const uint16_t brightnessScale = interpolateUnsigned(
        settings.ledCalibrationBrightness[left], settings.ledCalibrationBrightness[right],
        position, span);

    const uint8_t saturation = static_cast<uint8_t>(
        static_cast<uint16_t>(delta) * 255U / peak);
    const uint8_t calibratedSaturation = static_cast<uint8_t>(min<uint16_t>(
        255U, static_cast<uint16_t>(saturation) * saturationScale / 100U));
    const uint8_t calibratedValue = static_cast<uint8_t>(min<uint16_t>(
        255U, static_cast<uint16_t>(peak) * brightnessScale / 100U));
    int16_t calibratedHue = static_cast<int16_t>(hue) +
        static_cast<int16_t>(hueDegrees * 256L / 360L);
    while (calibratedHue < 0) calibratedHue += 256;
    while (calibratedHue > 255) calibratedHue -= 256;
    RgbwColor result = hsv(static_cast<uint8_t>(calibratedHue),
                           calibratedSaturation, calibratedValue);
    result.w = color.w;
    return result;
}

uint8_t progressCoverage(uint8_t progress, uint16_t count, uint16_t index) {
    if (!count || index >= count) return 0U;
    progress = min<uint8_t>(progress, 100U);
    const uint32_t edge = static_cast<uint32_t>(progress) * count * 255U / 100U;
    const uint32_t pixelStart = static_cast<uint32_t>(index) * 255U;
    if (edge <= pixelStart) return 0U;
    return static_cast<uint8_t>(min<uint32_t>(255U, edge - pixelStart));
}

RgbwColor blend(const RgbwColor& a, const RgbwColor& b, uint8_t amount) {
    const uint16_t inverse = 255U - amount;
    return RgbwColor(
        static_cast<uint8_t>((static_cast<uint16_t>(a.r) * inverse + static_cast<uint16_t>(b.r) * amount) / 255U),
        static_cast<uint8_t>((static_cast<uint16_t>(a.g) * inverse + static_cast<uint16_t>(b.g) * amount) / 255U),
        static_cast<uint8_t>((static_cast<uint16_t>(a.b) * inverse + static_cast<uint16_t>(b.b) * amount) / 255U),
        static_cast<uint8_t>((static_cast<uint16_t>(a.w) * inverse + static_cast<uint16_t>(b.w) * amount) / 255U));
}

uint8_t smoothStepChannel(uint8_t current, uint8_t target, uint8_t step) {
    if (current == target) return target;
    if (current < target) {
        const uint16_t next = static_cast<uint16_t>(current) + step;
        return next > target ? target : static_cast<uint8_t>(next);
    }
    return current - target <= step ? target : static_cast<uint8_t>(current - step);
}

RgbwColor scaled(const RgbwColor& color, uint8_t scale) {
    return RgbwColor(
        static_cast<uint8_t>(static_cast<uint16_t>(color.r) * scale / 255U),
        static_cast<uint8_t>(static_cast<uint16_t>(color.g) * scale / 255U),
        static_cast<uint8_t>(static_cast<uint16_t>(color.b) * scale / 255U),
        static_cast<uint8_t>(static_cast<uint16_t>(color.w) * scale / 255U));
}

uint8_t effectiveSectionBrightnessPercent(const AppSettings& settings,
                                           const LedRuntimeState& system,
                                          LedSection section,
                                          uint32_t now) {
    const uint8_t index = static_cast<uint8_t>(section);
    const uint32_t activityBase = system.lastTouchMs ? system.lastTouchMs : system.bootMs;
    const bool inactive = now - activityBase >= 5UL * 60UL * 1000UL;
    const bool dimmed = system.printerState != PrinterState::Error && inactive &&
                        settings.ledDimmEnabled[index];
    return dimmed ? settings.ledDimmPercent[index] : settings.ledBrightness[index];
}

uint8_t brightnessPercentToScale(uint8_t percent) {
    return static_cast<uint8_t>(static_cast<uint16_t>(min<uint8_t>(percent, 100U)) *
                                255U / 100U);
}

RgbwColor perceptualOutput(const RgbwColor& color) {
    uint8_t red = color.r;
    uint8_t green = color.g;
    uint8_t blue = color.b;
    const uint8_t rgbPeak = max(red, max(green, blue));
    const uint8_t rgbLow = min(red, min(green, blue));

    // Ported from the calibrated coroNET 1 output path. Neutral RGB is moved
    // smoothly to the dedicated SK6812 W die, while saturated colours remain
    // RGB-only. This avoids pastel contamination and visible low-level mixing
    // of the three coloured dies without flattening intentionally soft hues.
    uint8_t extractedWhite = 0U;
    if (rgbPeak > 0U && rgbLow > 0U) {
        constexpr uint8_t FullWhiteSaturation = 24U;
        constexpr uint8_t ZeroWhiteSaturation = 110U;
        constexpr uint8_t MaxExtractedWhite = 160U;
        const uint8_t saturation = static_cast<uint8_t>(
            static_cast<uint16_t>(rgbPeak - rgbLow) * 255U / rgbPeak);
        uint8_t whiteScale = 255U;
        if (saturation >= ZeroWhiteSaturation) {
            whiteScale = 0U;
        } else if (saturation > FullWhiteSaturation) {
            whiteScale = static_cast<uint8_t>(
                static_cast<uint16_t>(ZeroWhiteSaturation - saturation) * 255U /
                (ZeroWhiteSaturation - FullWhiteSaturation));
        }
        extractedWhite = static_cast<uint8_t>(
            static_cast<uint16_t>(rgbLow) * whiteScale / 255U);
        extractedWhite = min<uint8_t>(extractedWhite, MaxExtractedWhite);
        red = static_cast<uint8_t>(red - extractedWhite);
        green = static_cast<uint8_t>(green - extractedWhite);
        blue = static_cast<uint8_t>(blue - extractedWhite);
    }

    const uint8_t remainingPeak = max(red, max(green, blue));
    uint8_t outputRed = 0U;
    uint8_t outputGreen = 0U;
    uint8_t outputBlue = 0U;
    if (remainingPeak > 0U) {
        // Apply gamma to luminance and retain RGB ratios. Per-channel gamma
        // would shift dim orange toward red and dim cyan toward blue.
        const uint8_t correctedPeak = ledcurve::encode(remainingPeak);
        outputRed = static_cast<uint8_t>(
            (static_cast<uint16_t>(red) * correctedPeak + remainingPeak / 2U) /
            remainingPeak);
        outputGreen = static_cast<uint8_t>(
            (static_cast<uint16_t>(green) * correctedPeak + remainingPeak / 2U) /
            remainingPeak);
        outputBlue = static_cast<uint8_t>(
            (static_cast<uint16_t>(blue) * correctedPeak + remainingPeak / 2U) /
            remainingPeak);
    }

    // Explicit W is intentionally linear, as in coroNET 1. In particular this
    // preserves the user's inside brightness. Only W extracted from RGB needs
    // gamma because it originated in the linear RGB animation space.
    const uint8_t outputWhite = static_cast<uint8_t>(min<uint16_t>(
        255U, static_cast<uint16_t>(color.w) + ledcurve::encode(extractedWhite)));
    return RgbwColor(
        outputRed, outputGreen, outputBlue, outputWhite);
}

uint8_t temperaturePercent(float temperature, float minimum, float maximum,
                           uint8_t fallback) {
    if (isnan(temperature) || maximum <= minimum) return fallback;
    if (temperature <= minimum) return 0U;
    if (temperature >= maximum) return 100U;
    return static_cast<uint8_t>((temperature - minimum) * 100.0f / (maximum - minimum));
}

RgbwColor temperatureColor(uint8_t percent, uint8_t value = 255U) {
    percent = min<uint8_t>(percent, 100U);
    if (percent <= 33U) {
        return scaled(blend(RgbwColor(0, 35, 255), RgbwColor(0, 235, 210),
                            static_cast<uint8_t>(percent * 255U / 33U)), value);
    }
    if (percent <= 67U) {
        return scaled(blend(RgbwColor(0, 235, 210), RgbwColor(255, 150, 0),
                            static_cast<uint8_t>((percent - 33U) * 255U / 34U)), value);
    }
    return scaled(blend(RgbwColor(255, 150, 0), RgbwColor(255, 0, 0),
                        static_cast<uint8_t>((percent - 67U) * 255U / 33U)), value);
}

LedCategory categoryForState(const LedRuntimeState& system) {
    switch (system.printerState) {
        case PrinterState::Printing: return LedCategory::Print;
        case PrinterState::Paused: return LedCategory::Pause;
        case PrinterState::Error: return LedCategory::Error;
        case PrinterState::Complete: return LedCategory::Finish;
        case PrinterState::Unknown:
        case PrinterState::Idle:
        default: return LedCategory::Idle;
    }
}

bool quietSuppressesLeds(const AppSettings& settings, const LedRuntimeState& system) {
    if (!system.quietActive) return false;
    if (settings.quietErrorsBypass && system.printerState == PrinterState::Error) return false;
    return settings.quietTarget == QuietTarget::Leds ||
           settings.quietTarget == QuietTarget::SoundAndLeds;
}

}

LedService& ledService() {
    return gLedService;
}

RgbwColor ledCalibrationReferenceColor(LedCalibrationColor color) {
    const uint8_t index = min<uint8_t>(static_cast<uint8_t>(color),
                                       CalibrationPointCount - 1U);
    return hsv(CalibrationReferenceHues[index], CalibrationReferenceSaturation, 255U);
}

void LedService::begin() {
    updateState([](SystemState& system) { system.ledReady = false; });
    if (!allocateBuffers()) {
        Serial.println("[led] buffer allocation failed");
        return;
    }

    spi_ = new SPIClass(LedSpiHost);
    if (!spi_) {
        Serial.println("[led] SPI object allocation failed");
        releaseBuffers();
        return;
    }
    pinMode(hw::LedDataPin, OUTPUT);
    digitalWrite(hw::LedDataPin, LOW);
    spi_->begin(hw::LedSpiSckDummyPin, -1, hw::LedDataPin, -1);
    spi_->beginTransaction(SPISettings(SpiClockHz, MSBFIRST, SPI_MODE0));

    clearTarget();
    memset(currentFrame_, 0, sizeof(RgbwColor) * hw::LedCount);
    encodeFrame();
    transmitEncodedFrame();

    const BaseType_t created = xTaskCreatePinnedToCore(
        taskEntry, "coronet-led", TaskStackBytes, this, TaskPriority, &task_, TaskCore);
    if (created != pdPASS) {
        Serial.println("[led] task creation failed");
        spi_->endTransaction();
        spi_->end();
        delete spi_;
        spi_ = nullptr;
        releaseBuffers();
        digitalWrite(hw::LedDataPin, LOW);
        return;
    }

    bootActive_ = bootExperience().active();
    started_ = true;
    updateState([](SystemState& system) { system.ledReady = true; });
    Serial.printf("[led] ready SPI=%luHz frame=%lums buffers: psram=%uB internal=%uB\n",
                  static_cast<unsigned long>(SpiClockHz),
                  static_cast<unsigned long>(FrameIntervalMs),
                  static_cast<unsigned>(sizeof(RgbwColor) * hw::LedCount * 3U),
                  static_cast<unsigned>(hw::LedCount * 16U));
}

void LedService::loop() {
    portENTER_CRITICAL(&previewMux_);
    if (previewActive_ && static_cast<int32_t>(millis() - previewUntilMs_) >= 0) {
        previewActive_ = false;
    }
    portEXIT_CRITICAL(&previewMux_);
}

bool LedService::requestPreview(LedCategory category, uint8_t animation,
                                uint32_t durationMs, bool legacy) {
    if (!started_ || category >= LedCategory::Count) return false;
    stopColorCalibration();
    if (durationMs < 1000U) durationMs = 1000U;
    if (durationMs > 30000U) durationMs = 30000U;
    const uint32_t now = millis();
    portENTER_CRITICAL(&previewMux_);
    previewCategory_ = category;
    previewAnimation_ = normalizeLedAnimation(category, animation);
    previewLegacy_ = legacy;
    previewStartedMs_ = now;
    previewDurationMs_ = durationMs;
    previewUntilMs_ = previewStartedMs_ + durationMs;
    previewActive_ = true;
    portEXIT_CRITICAL(&previewMux_);
    return true;
}

void LedService::cancelPreview() {
    portENTER_CRITICAL(&previewMux_);
    previewActive_ = false;
    portEXIT_CRITICAL(&previewMux_);
}

bool LedService::startColorCalibration(LedCalibrationColor color) {
    if (!started_ || color >= LedCalibrationColor::Count) return false;
    portENTER_CRITICAL(&frameMux_);
    colorCalibrationColor_ = color;
    colorCalibrationActive_ = true;
    calibrationActivityMs_ = millis();
    portEXIT_CRITICAL(&frameMux_);
    return true;
}

void LedService::setColorCalibrationColor(LedCalibrationColor color) {
    if (color >= LedCalibrationColor::Count) return;
    portENTER_CRITICAL(&frameMux_);
    colorCalibrationColor_ = color;
    calibrationActivityMs_ = millis();
    portEXIT_CRITICAL(&frameMux_);
}

void LedService::stopColorCalibration() {
    portENTER_CRITICAL(&frameMux_);
    colorCalibrationActive_ = false;
    portEXIT_CRITICAL(&frameMux_);
}

bool LedService::copyFrame(RgbwColor* output, size_t count) const {
    if (!output || !previewFrame_ || count < hw::LedCount) return false;
    portENTER_CRITICAL(&frameMux_);
    memcpy(output, previewFrame_, sizeof(RgbwColor) * hw::LedCount);
    portEXIT_CRITICAL(&frameMux_);
    return true;
}

bool LedService::copyPreviewFrame(ledpreview::Frame& output) const {
    RgbwColor source[hw::LedCount] = {};
    if (!copyFrame(source, hw::LedCount)) return false;
    const AppSettings settings = settingsService().snapshot();

    output = {};
    output.version = ledpreview::Version;
    output.pixelFormat = ledpreview::PixelFormatRgb888;
    output.size = sizeof(output);
    output.sequence = stateSnapshot().ledFrameCount;
    output.outerCount = hw::OuterCount;
    output.insideCount = hw::InsideCount;

    for (uint16_t visual = 0; visual < hw::OuterCount; ++visual) {
        previewRgb(source[hw::OuterEnd - visual], false, &output.pixels[visual * 3U]);
    }
    const bool linearInsideWhite = settings.insideColorStyle == InsideColorStyle::White;
    for (uint16_t visual = 0; visual < hw::InsideCount; ++visual) {
        previewRgb(source[hw::InsideStart + visual], linearInsideWhite,
                   &output.pixels[(hw::OuterCount + visual) * 3U]);
    }
    return true;
}

void LedService::logStatus() {
    const UBaseType_t stackHeadroom = task_ ? uxTaskGetStackHighWaterMark(task_) : 0;
    portENTER_CRITICAL(&previewMux_);
    const bool previewActive = previewActive_;
    portEXIT_CRITICAL(&previewMux_);
    portENTER_CRITICAL(&frameMux_);
    const bool calibrationActive = colorCalibrationActive_;
    portEXIT_CRITICAL(&frameMux_);
    const SystemState system = stateSnapshot();
    Serial.printf("[led] up=%lums ready=%u boot=%u preview=%u calibration=%u mirror=%u shows=%lu unchanged=%lu frames=%lu dropped=%lu frameUs=%lu/%lu/%lu renderMax=%luus txGapUs=%lu/%lu txMax=%luus stackHeadroom=%uB\n",
                  static_cast<unsigned long>(millis()),
                  started_ ? 1U : 0U, bootActive_ ? 1U : 0U, previewActive ? 1U : 0U,
                  calibrationActive ? 1U : 0U,
                  settingsService().settings().mirrorLedLayout ? 1U : 0U,
                  static_cast<unsigned long>(shows_), static_cast<unsigned long>(skippedShows_),
                  static_cast<unsigned long>(system.ledFrameCount),
                  static_cast<unsigned long>(system.ledDroppedFrames),
                  static_cast<unsigned long>(frameIntervalMinUs_),
                  static_cast<unsigned long>(frameIntervalAverageUs_),
                  static_cast<unsigned long>(frameIntervalMaxUs_),
                  static_cast<unsigned long>(maxRenderUs_),
                  static_cast<unsigned long>(transmitIntervalMinUs_),
                  static_cast<unsigned long>(transmitIntervalMaxUs_),
                  static_cast<unsigned long>(maxTransmitUs_),
                  static_cast<unsigned>(stackHeadroom));
    frameIntervalMinUs_ = 0;
    frameIntervalMaxUs_ = 0;
    frameIntervalAverageUs_ = 0;
    maxRenderUs_ = 0;
    transmitIntervalMinUs_ = 0;
    transmitIntervalMaxUs_ = 0;
    maxTransmitUs_ = 0;
}

void LedService::taskEntry(void* context) {
    static_cast<LedService*>(context)->taskLoop();
}

void LedService::taskLoop() {
    constexpr uint32_t FrameIntervalUs = FrameIntervalMs * 1000U;
    int64_t presentationDeadlineUs = esp_timer_get_time() + FrameIntervalUs;
    for (;;) {
        const uint32_t frameStartedUs = static_cast<uint32_t>(esp_timer_get_time());
        if (lastFrameStartedUs_) {
            const uint32_t frameIntervalUs = frameStartedUs - lastFrameStartedUs_;
            if (!frameIntervalMinUs_ || frameIntervalUs < frameIntervalMinUs_) {
                frameIntervalMinUs_ = frameIntervalUs;
            }
            frameIntervalMaxUs_ = max(frameIntervalMaxUs_, frameIntervalUs);
            frameIntervalAverageUs_ = frameIntervalAverageUs_
                ? (frameIntervalAverageUs_ * 31U + frameIntervalUs + 16U) / 32U
                : frameIntervalUs;
        }
        lastFrameStartedUs_ = frameStartedUs;
        const uint32_t now = millis();
        const UBaseType_t desiredPriority = bootExperience().active()
            ? BootTaskPriority : TaskPriority;
        if (desiredPriority != appliedTaskPriority_) {
            vTaskPrioritySet(nullptr, desiredPriority);
            appliedTaskPriority_ = desiredPriority;
        }
        render(now);
        maxRenderUs_ = max(maxRenderUs_,
            static_cast<uint32_t>(esp_timer_get_time()) - frameStartedUs);

        int64_t remainingUs = presentationDeadlineUs - esp_timer_get_time();
        while (remainingUs > 300) {
            if (remainingUs > 2000) {
                const TickType_t coarseTicks = pdMS_TO_TICKS(
                    static_cast<uint32_t>((remainingUs - 1000) / 1000));
                if (coarseTicks) vTaskDelay(coarseTicks);
            } else {
                delayMicroseconds(static_cast<uint32_t>(remainingUs - 250));
            }
            remainingUs = presentationDeadlineUs - esp_timer_get_time();
        }

        const int64_t latenessUs = esp_timer_get_time() - presentationDeadlineUs;
        if (latenessUs >= static_cast<int64_t>(FrameIntervalUs)) {
            const uint32_t missed = static_cast<uint32_t>(latenessUs / FrameIntervalUs);
            updateState([missed](SystemState& system) {
                system.ledDroppedFrames += missed;
            });
            presentationDeadlineUs += static_cast<int64_t>(missed) * FrameIntervalUs;
        }

        // Match coroNET 1's stable refresh behaviour: latch every frame at a
        // fixed cadence even when 8-bit quantisation produced identical bytes.
        transmitEncodedFrame(presentationDeadlineUs);
        ++shows_;
        updateState([](SystemState& system) { ++system.ledFrameCount; });
        lastFrameMs_ = now;
        presentationDeadlineUs += FrameIntervalUs;
    }
}

bool LedService::allocateBuffers() {
    targetFrame_ = static_cast<RgbwColor*>(heap_caps_calloc(
        hw::LedCount, sizeof(RgbwColor), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    currentFrame_ = static_cast<RgbwColor*>(heap_caps_calloc(
        hw::LedCount, sizeof(RgbwColor), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    previewFrame_ = static_cast<RgbwColor*>(heap_caps_calloc(
        hw::LedCount, sizeof(RgbwColor), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    txBuffer_ = static_cast<uint8_t*>(heap_caps_malloc(
        hw::LedCount * 16U, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (targetFrame_ && currentFrame_ && previewFrame_ && txBuffer_) return true;
    releaseBuffers();
    return false;
}

void LedService::releaseBuffers() {
    free(targetFrame_);
    free(currentFrame_);
    free(previewFrame_);
    free(txBuffer_);
    targetFrame_ = nullptr;
    currentFrame_ = nullptr;
    previewFrame_ = nullptr;
    txBuffer_ = nullptr;
}

void LedService::render(uint32_t now) {
    clearTarget();
    const AppSettings settings = settingsService().snapshot();
    const LedRuntimeState system = captureLedRuntimeState();
    uint8_t smoothingStep = 12U;
    bool previewActive = false;
    bool previewLegacy = false;
    LedCategory previewCategory = LedCategory::Idle;
    uint8_t previewAnimation = 0;
    uint32_t previewStartedMs = 0;
    uint32_t previewDurationMs = 10000U;
    uint32_t previewUntilMs = 0;
    portENTER_CRITICAL(&previewMux_);
    previewActive = previewActive_;
    previewLegacy = previewLegacy_;
    previewCategory = previewCategory_;
    previewAnimation = previewAnimation_;
    previewStartedMs = previewStartedMs_;
    previewDurationMs = previewDurationMs_;
    previewUntilMs = previewUntilMs_;
    portEXIT_CRITICAL(&previewMux_);
    frameMirror_ = settings.mirrorLedLayout;
    memcpy(frameColorRemixDegrees_, settings.ledColorRemixDegrees,
           sizeof(frameColorRemixDegrees_));

    if (renderColorCalibration(now)) {
        bootActive_ = false;
        smoothAndEncode(settings, true);
        return;
    }

    if (system.printerStateEventSequence != lastPrinterEventSequence_) {
        lastPrinterEventSequence_ = system.printerStateEventSequence;
        const uint8_t selectedPrintAnimation = normalizeLedAnimation(
            LedCategory::Print,
            settings.ledAnimation[static_cast<uint8_t>(LedCategory::Print)]);
        if (settings.ledEnabled && !settings.ledOtherMode &&
            system.printerEventTo == PrinterState::Complete &&
            (system.printerEventFrom == PrinterState::Printing ||
             system.printerEventFrom == PrinterState::Paused) &&
            selectedPrintAnimation == static_cast<uint8_t>(PrintAnimation::Snake)) {
            snakeFinishActive_ = true;
            snakeFinishStartedMs_ = now;
        } else {
            snakeFinishActive_ = false;
        }
    }
    if (snakeFinishActive_ && now - snakeFinishStartedMs_ >= SnakeFinishDurationMs) {
        snakeFinishActive_ = false;
    }

    if (!settings.ledEnabled || quietSuppressesLeds(settings, system)) {
        bootActive_ = false;
        smoothAndEncode(settings);
        return;
    }

    bootActive_ = bootExperience().active();
    if (!bootActive_) bootFrameInitialized_ = false;
    const uint32_t bootElapsed = bootExperience().timelineMs();
    if (bootActive_) {
        renderBoot(bootExperience().performanceStarted() ? bootElapsed : bootExperience().preludeMs(),
                   bootExperience().full(), bootExperience().performanceStarted(), settings);
    } else {
        const bool preview = !snakeFinishActive_ && previewActive &&
                             static_cast<int32_t>(previewUntilMs - now) > 0;
        const LedCategory category = snakeFinishActive_ ? LedCategory::Print
            : (preview ? previewCategory
                       : (settings.ledOtherMode ? LedCategory::Other : categoryForState(system)));
        // Preserve coroNET 1's deliberately different response by printer state,
        // scaled from its 30 ms cadence to this engine's 20 ms cadence.
        if (category == LedCategory::Error) smoothingStep = 2U;
        else if (category == LedCategory::Print || category == LedCategory::Pause ||
                 category == LedCategory::Finish) smoothingStep = 7U;
        const bool legacy = preview ? previewLegacy : settings.ledLegacyAnimations;
        const uint8_t animation = snakeFinishActive_
            ? static_cast<uint8_t>(PrintAnimation::Snake)
            : (preview ? previewAnimation
                       : settings.ledAnimation[static_cast<uint8_t>(category)]);
        LedAnimationContext context;
        context.nowMs = now;
        context.progress = system.printProgress;
        context.activeTool = system.activeTool;
        context.activeToolTempC = system.activeToolTempC;
        context.bedTempC = system.bedTempC;
        context.chamberTempC = system.chamberTempC;
        context.filamentRgb = system.filamentColorRgb;
        memcpy(context.filamentColorsRgb, system.filamentColorsRgb,
               sizeof(context.filamentColorsRgb));
        context.filamentColorMask = system.filamentColorMask;
        context.printDurationSec = system.printDurationSec;
        context.printEtaSec = system.printEtaSec;
        context.printerOnline = system.printerConnected && system.printerTelemetryValid;
        context.wifiConnected = system.wifiConnected;
        context.audioPlaying = system.audioPlaying;
        context.timeReady = system.timeReady;
        if (context.timeReady) {
            const time_t epoch = time(nullptr);
            struct tm local {};
            if (localtime_r(&epoch, &local)) {
                context.secondOfMinute = static_cast<uint8_t>(local.tm_sec);
                context.minuteOfHour = static_cast<uint8_t>(local.tm_min);
            }
        }
        context.ventFailsafe = system.ventFailsafe;
        context.printerTelemetryAgeMs = system.lastPrinterUpdateMs
            ? now - system.lastPrinterUpdateMs : UINT32_MAX;
        context.lastTouchAgeMs = system.lastTouchMs
            ? now - system.lastTouchMs : UINT32_MAX;
        context.preview = preview;
        context.finishing = snakeFinishActive_;
        if (snakeFinishActive_) context.progress = 100U;
        if (preview) {
            const uint32_t elapsed = now - previewStartedMs;
            context.progress = static_cast<uint8_t>(min<uint32_t>(100U,
                3U + elapsed * 94U / max<uint32_t>(1000U, previewDurationMs)));
            context.activeTool = 1U;
            context.activeToolTempC = 205.0f + static_cast<float>(wave8At(now, 31U)) * 25.0f / 255.0f;
            context.bedTempC = 55.0f + static_cast<float>(wave8At(now, 39U, 67U)) * 10.0f / 255.0f;
            context.chamberTempC = 32.0f + static_cast<float>(wave8At(now, 47U, 121U)) * 18.0f / 255.0f;
            context.filamentRgb = 0xFF7A00UL;
            context.filamentColorsRgb[0] = 0xFF7A00UL;
            context.filamentColorsRgb[1] = 0x00C8FFUL;
            context.filamentColorsRgb[2] = 0x78E060UL;
            context.filamentColorsRgb[3] = 0xD050FFUL;
            context.filamentColorMask = 0x0FU;
            context.printDurationSec = 4260U;
            context.printEtaSec = 1740U;
            context.printerOnline = true;
            context.wifiConnected = true;
            context.audioPlaying = true;
            context.timeReady = true;
            context.secondOfMinute = static_cast<uint8_t>((now / 1000U) % 60U);
            context.minuteOfHour = 18U;
            context.ventFailsafe = false;
            context.printerTelemetryAgeMs = 0U;
            context.lastTouchAgeMs = 0U;
        }
        renderCategory(category, animation, context, legacy);
        applyInsidePolicy(settings);
    }

    applyOutputPolicies(settings);
    // coroNET 1 presented only the first boot frame immediately. Keeping the
    // bypass active while boot audio starts makes low-level RGB values jump
    // between gamma buckets and turns the intended breathing motion into a
    // visible blink. After the first frame, always use the normal smoother.
    const bool firstBootFrame = bootActive_ && !bootFrameInitialized_;
    smoothAndEncode(settings, firstBootFrame, smoothingStep);
    if (bootActive_) bootFrameInitialized_ = true;
}

bool LedService::renderColorCalibration(uint32_t now) {
    // A disconnected remote client cannot send the stop command.
    constexpr int32_t timeoutMs = 5 * 60 * 1000;
    bool active = false;
    LedCalibrationColor selected = LedCalibrationColor::Red;
    portENTER_CRITICAL(&frameMux_);
    if (colorCalibrationActive_ && static_cast<int32_t>(now - calibrationActivityMs_) >= timeoutMs) {
        colorCalibrationActive_ = false;
    }
    active = colorCalibrationActive_;
    selected = colorCalibrationColor_;
    portEXIT_CRITICAL(&frameMux_);
    if (!active) return false;

    RgbwColor color = ledCalibrationReferenceColor(selected);
    // Match the 80% RGB headroom used by ordinary animations at full section
    // brightness, while keeping the diagnostic independent of user dimming.
    color = scaled(color, 204U);
    fillSection(LedSection::Right, color);
    fillSection(LedSection::Center, color);
    fillSection(LedSection::Left, color);
    return true;
}

void LedService::renderBoot(uint32_t elapsedMs, bool full, bool performanceStarted,
                            const AppSettings& settings) {
    if (!performanceStarted) {
        const uint8_t breath = static_cast<uint8_t>(10U + wave8(static_cast<uint8_t>(elapsedMs / 20U)) / 5U);
        for (uint16_t i = 0; i < hw::InsideCount; ++i) {
            const uint16_t distance = i > hw::InsideCount / 2U ? i - hw::InsideCount / 2U
                                                               : hw::InsideCount / 2U - i;
            const uint8_t value = distance < 5U ? static_cast<uint8_t>(breath * (6U - distance) / 6U) : 0U;
            setSection(LedSection::Inside, i, hsv(126U, 235U, value));
        }
        return;
    }

    if (!full) {
        const uint8_t reveal = static_cast<uint8_t>(min<uint32_t>(255U, elapsedMs * 255U / 1050U));
        const uint8_t handoff = elapsedMs > QuickLedHandoffStartMs
            ? static_cast<uint8_t>(min<uint32_t>(255U,
                (elapsedMs - QuickLedHandoffStartMs) * 255U /
                (BootExperience::QuickDurationMs - QuickLedHandoffStartMs))) : 0U;
        RgbwColor signature[hw::LedCount] = {};
        for (uint16_t i = 0; i < hw::InsideCount; ++i) {
            const uint16_t distance = i > hw::InsideCount / 2U ? i - hw::InsideCount / 2U
                                                               : hw::InsideCount / 2U - i;
            const uint8_t value = distance * 24U < reveal ? static_cast<uint8_t>(180U - min<uint16_t>(150U, distance * 18U)) : 0U;
            const uint8_t hue = static_cast<uint8_t>(
                static_cast<uint32_t>(i) * 255U / (hw::InsideCount - 1U));
            signature[sectionPhysicalIndex(LedSection::Inside, i)] = hsv(hue, 235U, value);
        }
        for (uint16_t path = 0; path < hw::OuterCount; ++path) {
            const uint16_t distance = path > hw::OuterCount / 2U ? path - hw::OuterCount / 2U
                                                                 : hw::OuterCount / 2U - path;
            if (distance * 12U <= reveal) {
                uint16_t sectionPosition = path;
                uint16_t sectionSize = hw::LeftCount;
                if (path >= hw::LeftCount + hw::CenterCount) {
                    sectionPosition = path - hw::LeftCount - hw::CenterCount;
                    sectionSize = hw::RightCount;
                } else if (path >= hw::LeftCount) {
                    sectionPosition = path - hw::LeftCount;
                    sectionSize = hw::CenterCount;
                }
                const uint8_t hue = static_cast<uint8_t>(
                    static_cast<uint32_t>(sectionPosition) * 255U / (sectionSize - 1U));
                RgbwColor color = hsv(hue, 230U, static_cast<uint8_t>(80U + reveal / 2U));
                if (path < hw::LeftCount) signature[sectionPhysicalIndex(LedSection::Left, path)] = color;
                else if (path < hw::LeftCount + hw::CenterCount) signature[sectionPhysicalIndex(LedSection::Center, path - hw::LeftCount)] = color;
                else signature[sectionPhysicalIndex(LedSection::Right, hw::RightCount - 1U - (path - hw::LeftCount - hw::CenterCount))] = color;
            }
        }
        if (handoff) {
            const LedRuntimeState system = captureLedRuntimeState();
            const LedCategory category = settings.ledOtherMode
                ? LedCategory::Other : categoryForState(system);
            LedAnimationContext context;
            context.nowMs = millis();
            context.progress = system.printProgress;
            context.activeTool = system.activeTool;
            context.activeToolTempC = system.activeToolTempC;
            context.bedTempC = system.bedTempC;
            context.chamberTempC = system.chamberTempC;
            context.filamentRgb = system.filamentColorRgb;
            memcpy(context.filamentColorsRgb, system.filamentColorsRgb,
                   sizeof(context.filamentColorsRgb));
            context.filamentColorMask = system.filamentColorMask;
            context.printDurationSec = system.printDurationSec;
            context.printEtaSec = system.printEtaSec;
            context.printerOnline = system.printerConnected && system.printerTelemetryValid;
            context.wifiConnected = system.wifiConnected;
            context.audioPlaying = system.audioPlaying;
            context.timeReady = system.timeReady;
            context.ventFailsafe = system.ventFailsafe;
            context.printerTelemetryAgeMs = system.lastPrinterUpdateMs
                ? context.nowMs - system.lastPrinterUpdateMs : UINT32_MAX;
            context.lastTouchAgeMs = system.lastTouchMs
                ? context.nowMs - system.lastTouchMs : UINT32_MAX;
            renderCategory(category, settings.ledAnimation[static_cast<uint8_t>(category)],
                           context, settings.ledLegacyAnimations);
            applyInsidePolicy(settings);
        }
        for (uint16_t i = 0; i < hw::LedCount; ++i) {
            targetFrame_[i] = handoff ? blend(signature[i], targetFrame_[i], handoff) : signature[i];
        }
        return;
    }

    auto ease = [](uint32_t value, uint32_t duration) -> uint8_t {
        if (duration == 0U || value >= duration) return 255U;
        const uint32_t x = value * 255U / duration;
        return static_cast<uint8_t>((x * x * (765U - 2U * x) + 32512U) / 65025U);
    };
    auto envelope = [&](uint32_t start, uint32_t fadeIn, uint32_t end, uint32_t fadeOut) -> uint8_t {
        if (elapsedMs <= start || elapsedMs >= end) return 0U;
        if (fadeIn && elapsedMs < start + fadeIn) return ease(elapsedMs - start, fadeIn);
        if (fadeOut && elapsedMs > end - fadeOut) return static_cast<uint8_t>(255U - ease(elapsedMs - (end - fadeOut), fadeOut));
        return 255U;
    };
    auto saturatingAdd = [](const RgbwColor& base, const RgbwColor& addition) -> RgbwColor {
        return RgbwColor(
            static_cast<uint8_t>(min<uint16_t>(255U, static_cast<uint16_t>(base.r) + addition.r)),
            static_cast<uint8_t>(min<uint16_t>(255U, static_cast<uint16_t>(base.g) + addition.g)),
            static_cast<uint8_t>(min<uint16_t>(255U, static_cast<uint16_t>(base.b) + addition.b)),
            static_cast<uint8_t>(min<uint16_t>(255U, static_cast<uint16_t>(base.w) + addition.w)));
    };
    auto outerPhysical = [&](uint16_t path) -> uint16_t {
        if (path < hw::LeftCount) return sectionPhysicalIndex(LedSection::Left, path);
        path -= hw::LeftCount;
        if (path < hw::CenterCount) return sectionPhysicalIndex(LedSection::Center, path);
        path -= hw::CenterCount;
        return sectionPhysicalIndex(LedSection::Right, hw::RightCount - 1U - path);
    };
    auto addOuter = [&](uint16_t path, const RgbwColor& color, uint8_t power) {
        if (path >= hw::OuterCount || power == 0U) return;
        const uint16_t physical = outerPhysical(path);
        targetFrame_[physical] = saturatingAdd(targetFrame_[physical], scaled(color, power));
    };
    auto addComet = [&](uint32_t headQ8, const RgbwColor& color, uint8_t power,
                        uint8_t tailLength, bool reverse) {
        const uint32_t cycleQ8 = static_cast<uint32_t>(hw::OuterCount) << 8U;
        for (uint8_t tail = 0; tail < tailLength; ++tail) {
            const uint32_t tailQ8 = static_cast<uint32_t>(tail) << 8U;
            const uint32_t pathQ8 = reverse
                ? (headQ8 + tailQ8) % cycleQ8
                : (headQ8 + cycleQ8 - tailQ8) % cycleQ8;
            addOuterVisualPathSubpixel(pathQ8,
                scaled(color, static_cast<uint8_t>(
                    static_cast<uint16_t>(power) * (tailLength - tail) / tailLength)),
                true);
        }
    };

    const RgbwColor violet(66U, 0U, 160U);
    const RgbwColor cyan(0U, 205U, 255U);
    const RgbwColor orange(255U, 72U, 0U);
    const RgbwColor white(255U, 255U, 255U);
    const uint8_t rise = ease(elapsedMs, 9000U);
    const uint8_t resonanceEnv = envelope(1200U, 2600U, 16600U, 4200U);
    const uint8_t orbitEnv = envelope(6500U, 4200U, 31800U, 3200U);
    const uint8_t spectrumEnv = envelope(11800U, 2800U, 30500U, 2500U);
    const uint8_t powerEnv = envelope(22000U, 1900U, 31500U, 1800U);

    RgbwColor engineColor;
    if (elapsedMs < 4500U) engineColor = blend(violet, cyan, ease(elapsedMs, 4500U));
    else if (elapsedMs < 9000U) engineColor = blend(cyan, orange, ease(elapsedMs - 4500U, 4500U));
    else if (elapsedMs < 13500U) engineColor = blend(orange, violet, ease(elapsedMs - 9000U, 4500U));
    else if (elapsedMs < 20500U) engineColor = blend(violet, cyan, ease(elapsedMs - 13500U, 7000U));
    else engineColor = blend(cyan, orange, ease(elapsedMs - 20500U, 6500U));

    // A single breathing core remains visible throughout the show. Every later
    // movement grows out of this rhythm instead of replacing it with a new scene.
    const uint32_t breathDivisor = 42U - static_cast<uint32_t>(rise) * 24U / 255U;
    const uint8_t coreBreath = wave8At(
        elapsedMs, static_cast<uint16_t>(max<uint32_t>(18U, breathDivisor)));
    for (uint16_t i = 0; i < hw::InsideCount; ++i) {
        const uint8_t localWave = wave8At(elapsedMs, 24U, i * 17U);
        uint8_t value = static_cast<uint8_t>(12U + rise / 4U + coreBreath / 4U + localWave / 7U);
        if (powerEnv) value = static_cast<uint8_t>(min<uint16_t>(225U, value + static_cast<uint16_t>(powerEnv) * (35U + localWave / 5U) / 255U));
        const RgbwColor local = blend(engineColor, hsv(static_cast<uint8_t>(elapsedMs / 17U + i * 12U), 245U, 255U),
                                      static_cast<uint8_t>(static_cast<uint16_t>(spectrumEnv) * (35U + localWave / 6U) / 255U));
        setSection(LedSection::Inside, i, scaled(local, value));
    }

    // Low-frequency aura: deliberately dim and nearly monochromatic. It is the
    // connective tissue under the waves, not a full-ring rainbow effect.
    for (uint16_t path = 0; path < hw::OuterCount; ++path) {
        const uint8_t aura = wave8At(elapsedMs, 49U, path * 8U);
        const uint8_t value = static_cast<uint8_t>((5U + aura / 18U) * (65U + rise / 2U) / 255U);
        setOuterVisualPathPixel(path, scaled(engineColor, value));
    }

    // Mirrored ignition waves leave the center as one movement, gradually curl
    // around the outer path, and then tighten into the orbit below.
    if (resonanceEnv) {
        const uint32_t cycleQ8 = static_cast<uint32_t>(hw::OuterCount) << 8U;
        const uint32_t centerQ8 = static_cast<uint32_t>(hw::OuterCount / 2U) << 8U;
        const uint32_t travelQ8 = static_cast<uint32_t>(
            (static_cast<uint64_t>(elapsedMs) * (hw::OuterCount + 16UL) * 256U) / 5200UL);
        for (uint8_t tail = 0; tail < 11U; ++tail) {
            const uint32_t offsetQ8 = (travelQ8 + cycleQ8 -
                (static_cast<uint32_t>(tail) << 8U)) % cycleQ8;
            const uint32_t leftQ8 = (centerQ8 + cycleQ8 - offsetQ8) % cycleQ8;
            const uint32_t rightQ8 = (centerQ8 + offsetQ8) % cycleQ8;
            const uint8_t power = static_cast<uint8_t>(static_cast<uint16_t>(resonanceEnv) * (11U - tail) / 11U);
            addOuterVisualPathSubpixel(leftQ8, scaled(engineColor, power), true);
            addOuterVisualPathSubpixel(rightQ8, scaled(engineColor, power), true);
        }
    }

    if (orbitEnv) {
        const uint32_t period = 1760U - static_cast<uint32_t>(powerEnv) * 820U / 255U;
        const uint32_t cycleQ8 = static_cast<uint32_t>(hw::OuterCount) << 8U;
        const uint32_t headQ8 = static_cast<uint32_t>(
            (static_cast<uint64_t>(elapsedMs) * hw::OuterCount * 256U) /
            max<uint32_t>(760U, period)) % cycleQ8;
        const uint8_t cometPower = static_cast<uint8_t>(static_cast<uint16_t>(orbitEnv) * (175U + powerEnv / 4U) / 255U);
        addComet(headQ8, blend(engineColor, cyan, 80U), cometPower, 10U, false);
        addComet((headQ8 + (static_cast<uint32_t>(hw::OuterCount / 2U) << 8U)) % cycleQ8,
                 blend(engineColor, orange, 105U), static_cast<uint8_t>(cometPower * 9U / 10U), 9U, true);
    }

    // The spectrum is revealed as moving energy ribbons. Every color appears,
    // but dark valleys and bright crests preserve direction, force and depth.
    if (spectrumEnv) {
        const uint8_t drift = static_cast<uint8_t>(elapsedMs / 34U);
        for (uint16_t path = 0; path < hw::OuterCount; ++path) {
            const uint8_t position = static_cast<uint8_t>(path * 255U / hw::OuterCount);
            const uint8_t ribbonA = wave8AtReverse(elapsedMs, 12U, position * 2U);
            const uint8_t ribbonB = wave8At(elapsedMs, 18U, position * 3U);
            const uint8_t crest = max(ribbonA, static_cast<uint8_t>(ribbonB * 4U / 5U));
            const uint8_t shaped = static_cast<uint8_t>(static_cast<uint16_t>(crest) * crest / 255U);
            const uint8_t value = static_cast<uint8_t>(static_cast<uint16_t>(spectrumEnv) * (9U + shaped * 105U / 255U) / 255U);
            addOuter(path, hsv(static_cast<uint8_t>(position + drift), 255U, 255U), value);
        }
    }

    // The music briefly inhales around 20.5 s. Scaling the complete layered
    // frame makes all established motion contract together before full power.
    uint8_t masterScale = 255U;
    if (elapsedMs >= 20400U && elapsedMs < 22000U) {
        const uint32_t phase = elapsedMs - 20400U;
        masterScale = phase < 800U
            ? static_cast<uint8_t>(255U - static_cast<uint16_t>(ease(phase, 800U)) * 170U / 255U)
            : static_cast<uint8_t>(85U + static_cast<uint16_t>(ease(phase - 800U, 800U)) * 170U / 255U);
    }
    if (masterScale < 255U) {
        for (uint16_t i = 0; i < hw::LedCount; ++i) targetFrame_[i] = scaled(targetFrame_[i], masterScale);
    }

    // Full power adds a third orbit and restrained beat surges. These reinforce
    // the existing engine motion instead of flashing unrelated pixels.
    if (powerEnv) {
        const uint32_t cycleQ8 = static_cast<uint32_t>(hw::OuterCount) << 8U;
        const uint32_t fastHeadQ8 = static_cast<uint32_t>(
            (static_cast<uint64_t>(elapsedMs) * hw::OuterCount * 256U) / 690U) % cycleQ8;
        addComet((fastHeadQ8 + (static_cast<uint32_t>(hw::OuterCount / 3U) << 8U)) % cycleQ8,
                 hsv(static_cast<uint8_t>(elapsedMs / 15U + 90U), 255U, 255U),
                 static_cast<uint8_t>(static_cast<uint16_t>(powerEnv) * 205U / 255U), 8U, false);
        const uint16_t beatPhase = static_cast<uint16_t>((elapsedMs - 22000U) % 840U);
        uint8_t beat = 0U;
        if (beatPhase < 90U) {
            beat = ease(beatPhase, 90U);
        } else if (beatPhase < 330U) {
            beat = static_cast<uint8_t>(255U - ease(beatPhase - 90U, 240U));
        }
        if (beat) {
            const uint16_t center = hw::OuterCount / 2U;
            const uint8_t reach = static_cast<uint8_t>(2U + static_cast<uint16_t>(beat) * 7U / 255U);
            for (uint8_t d = 0; d < reach; ++d) {
                const uint8_t accent = static_cast<uint8_t>(static_cast<uint16_t>(beat) * (reach - d) / reach);
                addOuter((center + d) % hw::OuterCount, engineColor, accent / 2U);
                addOuter((center + hw::OuterCount - d) % hw::OuterCount, engineColor, accent / 2U);
            }
        }
    }

    // White is a short, symmetric finale gate. It resolves the accumulated
    // color energy, then immediately becomes the live-status crossfade.
    const uint8_t whiteGate = envelope(29200U, 1700U, 32500U, 900U);
    if (whiteGate) {
        const uint16_t center = hw::OuterCount / 2U;
        const uint16_t spread = static_cast<uint16_t>(static_cast<uint32_t>(whiteGate) * center / 255U);
        for (uint16_t path = 0; path < hw::OuterCount; ++path) {
            const uint16_t distance = path > center ? path - center : center - path;
            if (distance <= spread) {
                const uint8_t edge = static_cast<uint8_t>((spread + 1U - distance) * 255U / (spread + 1U));
                addOuter(path, white, static_cast<uint8_t>(static_cast<uint16_t>(edge) * 120U / 255U));
            }
        }
    }

    if (elapsedMs >= FullLedHandoffStartMs) {
        const uint8_t handoff = ease(elapsedMs - FullLedHandoffStartMs,
                                     BootExperience::FullDurationMs - FullLedHandoffStartMs);
        RgbwColor signature[hw::LedCount];
        memcpy(signature, targetFrame_, sizeof(signature));
        const LedRuntimeState system = captureLedRuntimeState();
        const LedCategory category = settings.ledOtherMode
            ? LedCategory::Other : categoryForState(system);
        LedAnimationContext context;
        context.nowMs = millis();
        context.progress = system.printProgress;
        context.activeTool = system.activeTool;
        context.activeToolTempC = system.activeToolTempC;
        context.bedTempC = system.bedTempC;
        context.chamberTempC = system.chamberTempC;
        context.filamentRgb = system.filamentColorRgb;
        memcpy(context.filamentColorsRgb, system.filamentColorsRgb,
               sizeof(context.filamentColorsRgb));
        context.filamentColorMask = system.filamentColorMask;
        context.printDurationSec = system.printDurationSec;
        context.printEtaSec = system.printEtaSec;
        context.printerOnline = system.printerConnected && system.printerTelemetryValid;
        context.wifiConnected = system.wifiConnected;
        context.audioPlaying = system.audioPlaying;
        context.timeReady = system.timeReady;
        context.ventFailsafe = system.ventFailsafe;
        context.printerTelemetryAgeMs = system.lastPrinterUpdateMs
            ? context.nowMs - system.lastPrinterUpdateMs : UINT32_MAX;
        context.lastTouchAgeMs = system.lastTouchMs
            ? context.nowMs - system.lastTouchMs : UINT32_MAX;
        renderCategory(category, settings.ledAnimation[static_cast<uint8_t>(category)],
                       context, settings.ledLegacyAnimations);
        applyInsidePolicy(settings);
        for (uint16_t i = 0; i < hw::LedCount; ++i) targetFrame_[i] = blend(signature[i], targetFrame_[i], handoff);
    }
}

void LedService::renderCategory(LedCategory category, uint8_t animation,
                                const LedAnimationContext& context, bool legacy) {
    animation = normalizeLedAnimation(category, animation);
    if (legacy) {
        renderLegacyLedAnimation(category, animation, context,
                                 frameColorRemixDegrees_[static_cast<uint8_t>(category)],
                                 targetFrame_, hw::LedCount);
        return;
    }
    switch (category) {
        case LedCategory::Print: renderPrint(animation, context); break;
        case LedCategory::Pause: renderPause(animation, context); break;
        case LedCategory::Error: renderError(animation, context); break;
        case LedCategory::Finish: renderFinish(animation, context); break;
        case LedCategory::Other: renderOther(animation, context); break;
        case LedCategory::Idle:
        default: renderIdle(animation, context); break;
    }
}

void LedService::renderIdle(uint8_t animation, const LedAnimationContext& context) {
    const uint32_t now = context.nowMs;
    switch (static_cast<IdleAnimation>(animation)) {
        case IdleAnimation::Rainbow: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t value = static_cast<uint8_t>(105U +
                    wave8At(now, 61U, path * 7U) / 4U);
                setOuterVisualPathPixel(path,
                    decorativeSpectrumAt(
                        LedCategory::Idle, now, 34U,
                        path * 256U / hw::OuterCount, 255U, value));
            }
            break;
        }
        case IdleAnimation::Fireplace: {
            constexpr LedSection sides[2] = {LedSection::Left, LedSection::Right};
            for (uint8_t sideIndex = 0; sideIndex < 2U; ++sideIndex) {
                const LedSection section = sides[sideIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t height = static_cast<uint8_t>(
                        i * 255U / max<uint16_t>(1U, count - 1U));
                    const uint8_t flameA = wave8At(now, 12U,
                        i * 29U + sideIndex * 83U);
                    const uint8_t flameB = evolvingHash8(now, 58U,
                        i * 97U + sideIndex * 503U);
                    const uint8_t heat = static_cast<uint8_t>(max<int>(12,
                        230 - height * 145 / 255 + flameA / 4 + flameB / 7));
                    const uint8_t hue = static_cast<uint8_t>(2U + heat * 34U / 255U);
                    setSection(section, i,
                        decorativeHsv(LedCategory::Idle, hue, 255U, heat));
                }
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t ember = wave8At(now, 37U, i * 19U);
                const uint8_t value = static_cast<uint8_t>(35U + ember * 75U / 255U);
                setSection(LedSection::Center, i,
                    decorativeHsv(LedCategory::Idle,
                        static_cast<uint8_t>(12U + ember / 18U), 255U, value));
            }
            break;
        }
        case IdleAnimation::Ocean: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t swell = wave8At(now, 42U, - path * 11U);
                const uint8_t ripple = wave8At(now, 19U, path * 23U);
                const uint8_t mix = static_cast<uint8_t>(
                    (static_cast<uint16_t>(swell) * 3U + ripple) / 4U);
                const uint8_t hue = static_cast<uint8_t>(132U + mix * 27U / 255U);
                const uint8_t value = static_cast<uint8_t>(42U + mix * 130U / 255U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, hue, 205U, value));
            }
            break;
        }
        case IdleAnimation::StarPulse: {
            const uint8_t pulse = wave8At(now, 54U);
            const uint32_t hueCycle = now % 28248U;
            const uint8_t hue = static_cast<uint8_t>(
                static_cast<uint64_t>(hueCycle) * 256U / 28248U);
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint8_t shape = static_cast<uint8_t>(max<int>(85,
                    255 - static_cast<int>(distance) * 7));
                const uint8_t value = static_cast<uint8_t>((45U + pulse * 115U / 255U) *
                    static_cast<uint16_t>(shape) / 255U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, hue, 255U, value));
            }
            break;
        }
        case IdleAnimation::Meteor: {
            const uint16_t route = hw::OuterCount + 12U;
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 46U, route);
            if (headQ8 < (static_cast<uint32_t>(hw::OuterCount) << 8U)) {
                // Step through deliberate spectral anchors. Incrementing an
                // 8-bit hue by 43 drifted around the wheel and eventually made
                // the nominal red pass land in pink/magenta territory.
                constexpr uint8_t MeteorHues[] = {
                    0U,    // red
                    21U,   // orange
                    43U,   // yellow
                    85U,   // green
                    128U,  // cyan
                    170U,  // blue
                    191U,  // violet
                };
                const uint32_t pass = now / (route * 46U);
                const uint8_t hue = MeteorHues[pass %
                    (sizeof(MeteorHues) / sizeof(MeteorHues[0]))];
                for (uint8_t tail = 0; tail < 11U; ++tail) {
                    const uint32_t tailOffsetQ8 = static_cast<uint32_t>(tail) << 8U;
                    if (headQ8 < tailOffsetQ8) continue;
                    const uint32_t pathQ8 = headQ8 - tailOffsetQ8;
                    const uint8_t value = static_cast<uint8_t>(245U - tail * 21U);
                    addOuterVisualPathSubpixel(pathQ8,
                        decorativeHsv(LedCategory::Idle, hue, 255U, value), false);
                }
            }
            break;
        }
        case IdleAnimation::Twinkle: {
            const uint32_t frame = now / 110U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t slot = static_cast<uint8_t>((frame + path * 5U) & 31U);
                const uint8_t seed = hash8((frame - slot) * 131U + path * 89U);
                if (seed < 214U || slot > 12U) continue;
                const uint8_t value = static_cast<uint8_t>(220U - slot * 15U);
                const uint8_t hue = static_cast<uint8_t>(20U + seed / 9U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, hue, 55U, value));
            }
            break;
        }
        case IdleAnimation::Larson: {
            const uint32_t headQ8 = pingPongPixelPositionQ8(now, 27U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t pathQ8 = static_cast<uint32_t>(path) << 8U;
                const uint32_t distanceQ8 = pathQ8 > headQ8
                    ? pathQ8 - headQ8 : headQ8 - pathQ8;
                if (distanceQ8 > (8U << 8U)) continue;
                const uint8_t value = q8Falloff(245U, 27U, distanceQ8);
                setOuterVisualPathPixel(path, RgbwColor(value, 0U, 0U));
            }
            break;
        }
        case IdleAnimation::Lava: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t flowA = wave8At(now, 67U, path * 17U);
                const uint8_t flowB = wave8At(now, 103U, - path * 11U + 49U);
                const uint8_t molten = static_cast<uint8_t>(
                    (static_cast<uint16_t>(flowA) + flowB) / 2U);
                const uint8_t value = static_cast<uint8_t>(35U + molten * 155U / 255U);
                // Keep lava on the physically convincing heat path: dark
                // crimson -> red -> orange. The previous 248..34 hue sweep
                // crossed magenta and made its red regions look pink.
                const uint8_t green = static_cast<uint8_t>(
                    static_cast<uint16_t>(value) * molten * 54U / 65025U);
                setOuterVisualPathPixel(path, RgbwColor(value, green, 0U));
            }
            break;
        }
        case IdleAnimation::Gradient: {
            constexpr uint16_t HueStepMs = 246U;
            const uint8_t hueA = static_cast<uint8_t>(now / HueStepMs);
            const uint8_t hueB = static_cast<uint8_t>(hueA + 92U);
            const uint8_t hueFraction = static_cast<uint8_t>(
                static_cast<uint32_t>(now % HueStepMs) * 255U / HueStepMs);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t amount = static_cast<uint8_t>(
                    path * 255U / max<uint16_t>(1U, hw::OuterCount - 1U));
                const RgbwColor first = blend(
                    decorativeHsv(LedCategory::Idle, hueA, 255U, 145U),
                    decorativeHsv(LedCategory::Idle,
                        static_cast<uint8_t>(hueA + 1U), 255U, 145U),
                    hueFraction);
                const RgbwColor second = blend(
                    decorativeHsv(LedCategory::Idle, hueB, 255U, 145U),
                    decorativeHsv(LedCategory::Idle,
                        static_cast<uint8_t>(hueB + 1U), 255U, 145U),
                    hueFraction);
                setOuterVisualPathPixel(path, blend(first, second, amount));
            }
            break;
        }
        case IdleAnimation::Plasma: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t fieldA = wave8At(now, 24U, path * 15U);
                const uint8_t fieldB = wave8At(now, 15U, - path * 9U + 61U);
                const uint8_t interference = static_cast<uint8_t>(
                    (static_cast<uint16_t>(fieldA) + fieldB) / 2U);
                const uint8_t hue = static_cast<uint8_t>(interference + now / 74U);
                const uint8_t value = static_cast<uint8_t>(62U +
                    max<uint8_t>(fieldA, fieldB) * 120U / 255U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, hue, 255U, value));
            }
            break;
        }
        case IdleAnimation::SectionBreathe: {
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint8_t breath = wave8At(now, 58U, sectionIndex * 85U);
                const uint8_t value = static_cast<uint8_t>(38U + breath * 125U / 255U);
                const uint8_t hue = static_cast<uint8_t>(24U + sectionIndex * 13U);
                fillSection(section,
                    decorativeHsv(LedCategory::Idle, hue, 255U, value));
            }
            break;
        }
        case IdleAnimation::Snow: {
            const RgbwColor winter = decorativeHsv(LedCategory::Idle, 158U, 75U, 15U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                fillSection(section, winter);
                for (uint8_t flake = 0; flake < 4U; ++flake) {
                    const uint16_t route = count + 5U;
                    const uint16_t speed = static_cast<uint16_t>(145U + flake * 23U);
                    const uint32_t positionQ8 = static_cast<uint32_t>(
                        (((static_cast<uint64_t>(now) << 8U) / speed) +
                         (static_cast<uint32_t>(hash8(sectionIndex * 97U + flake * 61U)) << 8U)) %
                        (static_cast<uint32_t>(route) << 8U));
                    if (positionQ8 >= (static_cast<uint32_t>(count) << 8U)) continue;
                    const uint8_t shimmer = static_cast<uint8_t>(175U +
                        hash8(flake * 43U + sectionIndex * 211U) / 3U);
                    addSectionSubpixel(
                        section, positionQ8, RgbwColor(shimmer, shimmer, 255U));
                }
            }
            break;
        }
        case IdleAnimation::ColorWipe: {
            const uint32_t cycleLength = 2U * hw::OuterCount * 48U + 720U;
            const uint32_t cycle = now % cycleLength;
            const uint32_t travelLength = hw::OuterCount * 48U;
            const uint8_t hue = static_cast<uint8_t>((now / cycleLength) * 47U);
            uint16_t coverage = 0U;
            bool reverse = false;
            if (cycle < travelLength) {
                coverage = static_cast<uint16_t>(cycle * hw::OuterCount * 255U / travelLength);
            } else if (cycle < travelLength + 720U) {
                coverage = hw::OuterCount * 255U;
            } else {
                reverse = true;
                coverage = static_cast<uint16_t>((cycle - travelLength - 720U) *
                    hw::OuterCount * 255U / travelLength);
            }
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t start = static_cast<uint32_t>(path) * 255U;
                uint8_t amount = coverage <= start ? 0U
                    : static_cast<uint8_t>(min<uint32_t>(255U, coverage - start));
                if (reverse) amount = static_cast<uint8_t>(255U - amount);
                if (amount) setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, hue, 255U, amount));
            }
            break;
        }
        case IdleAnimation::Moonlight: {
            const uint32_t moonQ8 = loopingPixelPositionQ8(now, 135U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t distanceQ8 = circularDistanceQ8(
                    moonQ8, path, hw::OuterCount);
                const uint8_t halo = distanceQ8 < (9U << 8U)
                    ? max<uint8_t>(44U, q8Falloff(150U, 11U, distanceQ8)) : 44U;
                const uint8_t ripple = wave8At(now, 79U, path * 5U);
                const uint8_t value = static_cast<uint8_t>(halo + ripple / 10U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, 164U, 72U, value));
            }
            break;
        }
        case IdleAnimation::Tetris: {
            const uint32_t tick = now / 155U;
            for (uint8_t block = 0; block < 7U; ++block) {
                const uint16_t route = hw::OuterCount + 11U;
                const uint16_t head = static_cast<uint16_t>((tick * (1U + block % 2U) +
                    hash8(block * 91U)) % route);
                if (head >= hw::OuterCount) continue;
                const uint8_t length = static_cast<uint8_t>(2U + block % 3U);
                const uint8_t hue = static_cast<uint8_t>(block * 39U +
                    (tick / route) * 17U);
                for (uint8_t part = 0; part < length; ++part) {
                    if (head < part) continue;
                    setOuterVisualPathPixel(head - part,
                        decorativeHsv(LedCategory::Idle, hue, 255U,
                            part == 0U ? 205U : 145U));
                }
            }
            break;
        }
        case IdleAnimation::Running: {
            constexpr uint8_t LaneValues[6] = {195U, 195U, 75U, 12U, 12U, 12U};
            const uint16_t shiftQ8 = static_cast<uint16_t>(
                ((static_cast<uint64_t>(now) << 8U) / 72U) % (6U << 8U));
            const uint8_t hue = static_cast<uint8_t>(now / 42U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t laneQ8 = static_cast<uint16_t>(
                    ((static_cast<uint32_t>(path) << 8U) + shiftQ8) % (6U << 8U));
                const uint8_t lane = static_cast<uint8_t>(laneQ8 >> 8U);
                const uint8_t nextLane = static_cast<uint8_t>((lane + 1U) % 6U);
                const uint8_t fraction = static_cast<uint8_t>(laneQ8 & 0xFFU);
                const uint8_t value = static_cast<uint8_t>(
                    (static_cast<uint16_t>(LaneValues[lane]) * (255U - fraction) +
                     static_cast<uint16_t>(LaneValues[nextLane]) * fraction + 127U) / 255U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, hue, 255U, value));
            }
            break;
        }
        case IdleAnimation::Bubbles: {
            fillSection(LedSection::Center,
                decorativeHsv(LedCategory::Idle, 150U, 180U, 14U));
            constexpr LedSection sides[2] = {LedSection::Left, LedSection::Right};
            for (uint8_t sideIndex = 0; sideIndex < 2U; ++sideIndex) {
                const LedSection section = sides[sideIndex];
                const uint16_t count = sectionCount(section);
                for (uint8_t bubble = 0; bubble < 5U; ++bubble) {
                    const uint16_t route = count + 4U;
                    const uint16_t speed = static_cast<uint16_t>(112U + bubble * 17U);
                    const uint32_t positionQ8 = static_cast<uint32_t>(
                        (((static_cast<uint64_t>(now) << 8U) / speed) +
                         (static_cast<uint32_t>(bubble * 3U + sideIndex * 2U) << 8U)) %
                        (static_cast<uint32_t>(route) << 8U));
                    const uint16_t position = static_cast<uint16_t>(positionQ8 >> 8U);
                    if (positionQ8 < (static_cast<uint32_t>(count) << 8U)) {
                        const uint8_t hue = static_cast<uint8_t>(143U + bubble * 15U);
                        addSectionSubpixel(section, positionQ8,
                            decorativeHsv(LedCategory::Idle, hue, 230U, 175U));
                    } else if (position == count) {
                        const uint16_t pop = sideIndex == 0U ? bubble * 4U % hw::CenterCount
                            : hw::CenterCount - 1U - bubble * 4U % hw::CenterCount;
                        setSection(LedSection::Center, pop, RgbwColor(180U, 225U, 255U));
                    }
                }
            }
            break;
        }
        case IdleAnimation::Drift: {
            const uint8_t base = static_cast<uint8_t>(now / 105U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t ribbon = wave8At(now, 91U, path * 8U);
                const uint8_t hue = static_cast<uint8_t>(base + path * 4U + ribbon / 9U);
                const uint8_t value = static_cast<uint8_t>(55U + ribbon * 95U / 255U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, hue, 210U, value));
            }
            break;
        }
        case IdleAnimation::Candle: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t slow = wave8At(now, 83U, path * 7U);
                const uint8_t noise = evolvingHash8(now, 62U, path * 101U);
                const uint8_t value = static_cast<uint8_t>(75U + slow / 5U + noise / 4U);
                const uint8_t hue = static_cast<uint8_t>(17U + noise / 24U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, hue, 250U, value));
            }
            break;
        }
        case IdleAnimation::Starfield: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t identity = hash8(path * 127U + 29U);
                const uint16_t twinklePeriod = static_cast<uint16_t>(56U + identity % 59U);
                const uint16_t combinedPeriod = static_cast<uint16_t>(
                    static_cast<uint32_t>(twinklePeriod) * 170U /
                    (twinklePeriod + 170U));
                const uint8_t twinkle = wave8At(now, combinedPeriod, identity);
                const uint8_t floor = static_cast<uint8_t>(identity / 12U);
                const uint8_t value = static_cast<uint8_t>(floor + twinkle *
                    (65U + identity / 2U) / 255U);
                const uint8_t hue = static_cast<uint8_t>(150U + identity / 8U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, hue, 48U, value));
            }
            break;
        }
        case IdleAnimation::AuroraRibbon: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t ribbonA = wave8At(now, 73U, path * 10U);
                const uint8_t ribbonB = wave8At(now, 109U, - path * 7U + 96U);
                const uint8_t crossing = min<uint8_t>(ribbonA, ribbonB);
                const uint8_t hue = static_cast<uint8_t>(96U + ribbonA / 5U + ribbonB / 8U);
                const uint8_t value = static_cast<uint8_t>(22U +
                    max<uint8_t>(ribbonA, ribbonB) * 120U / 255U + crossing / 7U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, hue, 210U, value));
            }
            break;
        }
        case IdleAnimation::RainbowGlitter: {
            const uint32_t frame = now / 95U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                RgbwColor color = decorativeSpectrumAt(
                    LedCategory::Idle, now, 45U,
                    path * 256U / hw::OuterCount, 255U, 82U);
                const uint8_t glitter = hash8(frame * 149U + path * 83U);
                if (glitter > 244U) {
                    color = blend(color, RgbwColor(255U, 255U, 245U),
                                  static_cast<uint8_t>(120U + (glitter - 244U) * 12U));
                }
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case IdleAnimation::SoftComet: {
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 145U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t trailQ8 = trailingDistanceQ8(headQ8, path, hw::OuterCount);
                const uint8_t value = trailQ8 <= (15U << 8U)
                    ? q8Falloff(178U, 9U, trailQ8) : 5U;
                const uint8_t hue = static_cast<uint8_t>(143U + (trailQ8 >> 7U));
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, hue, 180U, value));
            }
            break;
        }
        case IdleAnimation::Kaleidoscope: {
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            const uint8_t rotation = static_cast<uint8_t>(now / 39U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t folded = path > center ? hw::OuterCount - 1U - path : path;
                const uint8_t facet = static_cast<uint8_t>((folded % 6U) * 42U);
                const uint8_t pulse = wave8At(now, 39U, folded * 24U);
                const uint8_t hue = static_cast<uint8_t>(rotation / 3U + facet);
                const uint8_t value = static_cast<uint8_t>(52U + pulse * 145U / 255U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, hue, 245U, value));
            }
            break;
        }
        case IdleAnimation::BreathingOrbit: {
            const uint8_t breath = static_cast<uint8_t>(45U + wave8At(now, 68U) * 185U / 255U);
            const uint32_t firstQ8 = loopingPixelPositionQ8(now, 92U, hw::OuterCount);
            const uint32_t secondQ8 = (firstQ8 +
                (static_cast<uint32_t>(hw::OuterCount / 2U) << 8U)) %
                (static_cast<uint32_t>(hw::OuterCount) << 8U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t distanceQ8 = min<uint32_t>(
                    circularDistanceQ8(firstQ8, path, hw::OuterCount),
                    circularDistanceQ8(secondQ8, path, hw::OuterCount));
                const uint8_t shape = distanceQ8 <= (6U << 8U)
                    ? q8Falloff(255U, 34U, distanceQ8) : 10U;
                const uint8_t value = static_cast<uint8_t>(
                    static_cast<uint16_t>(shape) * breath / 255U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle,
                        static_cast<uint8_t>(167U + q8Falloff(13U, 3U, distanceQ8)),
                        185U, value));
            }
            break;
        }
        case IdleAnimation::PixelFireflies: {
            const RgbwColor dusk = decorativeHsv(LedCategory::Idle, 105U, 205U, 5U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                setOuterVisualPathPixel(path, dusk);
            }
            const uint32_t epoch = now / 1450U;
            const uint16_t travel = static_cast<uint16_t>((now % 1450U) * 256U / 1450U);
            const int32_t cycleQ8 = static_cast<int32_t>(hw::OuterCount) << 8U;
            for (uint8_t fly = 0; fly < 6U; ++fly) {
                const int16_t from = hash8(epoch * 101U + fly * 59U) % hw::OuterCount;
                const int16_t to = hash8((epoch + 1U) * 101U + fly * 59U) % hw::OuterCount;
                int16_t delta = to - from;
                if (delta > static_cast<int16_t>(hw::OuterCount / 2U)) delta -= hw::OuterCount;
                if (delta < -static_cast<int16_t>(hw::OuterCount / 2U)) delta += hw::OuterCount;
                int32_t positionQ8 = (static_cast<int32_t>(from) << 8U) + delta * travel;
                while (positionQ8 < 0) positionQ8 += cycleQ8;
                while (positionQ8 >= cycleQ8) positionQ8 -= cycleQ8;
                const uint8_t pulse = static_cast<uint8_t>(125U +
                    wave8At(now, static_cast<uint16_t>(27U + fly * 4U), fly * 37U) / 2U);
                addOuterVisualPathSubpixel(static_cast<uint32_t>(positionQ8),
                    decorativeHsv(LedCategory::Idle,
                        static_cast<uint8_t>(48U + fly * 5U), 220U, pulse));
                const uint32_t glowQ8 = static_cast<uint32_t>(
                    (positionQ8 + cycleQ8 - 256) % cycleQ8);
                addOuterVisualPathSubpixel(glowQ8,
                    decorativeHsv(LedCategory::Idle, 58U, 205U, pulse / 4U));
            }
            break;
        }
        case IdleAnimation::CosmicDust: {
            const uint32_t driftQ8 = static_cast<uint32_t>(
                ((static_cast<uint64_t>(now) << 8U) / 180U) %
                (static_cast<uint32_t>(hw::OuterCount) << 8U));
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t sampleQ8 = ((static_cast<uint32_t>(path) << 8U) + driftQ8) %
                    (static_cast<uint32_t>(hw::OuterCount) << 8U);
                const uint16_t first = static_cast<uint16_t>(sampleQ8 >> 8U);
                const uint16_t second = static_cast<uint16_t>((first + 1U) % hw::OuterCount);
                const uint8_t fraction = static_cast<uint8_t>(sampleQ8 & 0xFFU);
                const uint8_t firstGrain = hash8(first * 109U + 43U);
                const uint8_t secondGrain = hash8(second * 109U + 43U);
                const uint8_t grain = static_cast<uint8_t>(
                    (static_cast<uint16_t>(firstGrain) * (255U - fraction) +
                     static_cast<uint16_t>(secondGrain) * fraction + 127U) / 255U);
                const uint8_t cloud = wave8At(now, 119U, path * 6U);
                const uint8_t value = static_cast<uint8_t>(8U + grain / 7U + cloud / 8U);
                const uint8_t hue = static_cast<uint8_t>(177U + grain / 7U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, hue, 190U, value));
            }
            break;
        }
        case IdleAnimation::TheaterGlow: {
            constexpr uint8_t BulbValues[5] = {185U, 95U, 0U, 0U, 0U};
            const uint16_t shiftQ8 = static_cast<uint16_t>(
                ((static_cast<uint64_t>(now) << 8U) / 130U) % (5U << 8U));
            const uint8_t breath = static_cast<uint8_t>(62U + wave8At(now, 82U) / 5U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t bulbQ8 = static_cast<uint16_t>(
                    ((static_cast<uint32_t>(path) << 8U) + shiftQ8) % (5U << 8U));
                const uint8_t bulb = static_cast<uint8_t>(bulbQ8 >> 8U);
                const uint8_t nextBulb = static_cast<uint8_t>((bulb + 1U) % 5U);
                const uint8_t fraction = static_cast<uint8_t>(bulbQ8 & 0xFFU);
                const uint8_t moving = static_cast<uint8_t>(
                    (static_cast<uint16_t>(BulbValues[bulb]) * (255U - fraction) +
                     static_cast<uint16_t>(BulbValues[nextBulb]) * fraction + 127U) / 255U);
                const uint8_t value = max<uint8_t>(moving, breath / 3U);
                const uint8_t hue = static_cast<uint8_t>(130U + (path / 5U) * 9U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, hue, 175U, value));
            }
            break;
        }
        case IdleAnimation::TidalPool: {
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                const uint16_t origin = (count - 1U) / 2U;
                const uint32_t radiusQ8 = static_cast<uint32_t>(
                    (((static_cast<uint64_t>(now) << 8U) / 105U +
                      (static_cast<uint32_t>(sectionIndex * 4U) << 8U)) %
                     (static_cast<uint32_t>(count + 5U) << 8U)));
                for (uint16_t i = 0; i < count; ++i) {
                    const uint16_t distance = i > origin ? i - origin : origin - i;
                    const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                    const uint32_t deltaQ8 = distanceQ8 > radiusQ8
                        ? distanceQ8 - radiusQ8 : radiusQ8 - distanceQ8;
                    const uint8_t value = deltaQ8 <= (2U << 8U)
                        ? q8Falloff(175U, 55U, deltaQ8) : 24U;
                    const uint8_t hue = static_cast<uint8_t>(132U + sectionIndex * 8U + distance * 2U);
                    setSection(section, i,
                        decorativeHsv(LedCategory::Idle, hue, 210U, value));
                }
            }
            break;
        }
        case IdleAnimation::NeonDrift: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t cyanBand = wave8At(now, 63U, path * 13U);
                const uint8_t pinkBand = wave8At(now, 87U, - path * 9U + 128U);
                const RgbwColor cyan = decorativeHsv(LedCategory::Idle, 132U, 250U, 255U);
                const RgbwColor pink = decorativeHsv(LedCategory::Idle, 226U, 250U, 255U);
                const uint8_t amount = static_cast<uint8_t>(
                    static_cast<uint16_t>(pinkBand) * 255U /
                    max<uint16_t>(1U, static_cast<uint16_t>(cyanBand) + pinkBand));
                const uint8_t value = static_cast<uint8_t>(30U +
                    max<uint8_t>(cyanBand, pinkBand) * 155U / 255U);
                setOuterVisualPathPixel(path, scaled(blend(cyan, pink, amount), value));
            }
            break;
        }
        case IdleAnimation::ReadyBreath: {
            const uint8_t breath = static_cast<uint8_t>(52U + wave8At(now, 74U) * 115U / 255U);
            const RgbwColor ready = context.printerOnline
                ? decorativeHsv(LedCategory::Idle, 139U, 210U, 255U)
                : decorativeHsv(LedCategory::Idle, 24U, 225U, 255U);
            fillSection(LedSection::Left, scaled(ready, breath));
            fillSection(LedSection::Right, scaled(ready, breath));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t center = static_cast<uint8_t>(70U +
                    wave8At(now, 74U, i * 4U) * 80U / 255U);
                setSection(LedSection::Center, i,
                    context.printerOnline ? RgbwColor(center, center, center)
                                          : scaled(ready, center));
            }
            break;
        }
        case IdleAnimation::AmbientClock: {
            const uint8_t second = context.timeReady
                ? context.secondOfMinute : static_cast<uint8_t>((now / 1000U) % 60U);
            const uint8_t minute = context.timeReady
                ? context.minuteOfHour : static_cast<uint8_t>((now / 60000U) % 60U);
            const uint16_t secondPosition = static_cast<uint16_t>(
                static_cast<uint32_t>(second) * hw::OuterCount / 60U);
            const uint16_t minutePosition = static_cast<uint16_t>(
                static_cast<uint32_t>(minute) * hw::OuterCount / 60U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, 150U, 160U, path % 7U == 0U ? 28U : 8U));
            }
            for (uint8_t tail = 0; tail < 5U; ++tail) {
                const uint16_t path = static_cast<uint16_t>(
                    (secondPosition + hw::OuterCount - tail) % hw::OuterCount);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, 143U, 145U,
                        static_cast<uint8_t>(215U - tail * 38U)));
            }
            setOuterVisualPathPixel(minutePosition,
                decorativeHsv(LedCategory::Idle, 30U, 205U, 230U));
            break;
        }
        case IdleAnimation::TemperatureIdle: {
            const uint8_t chamber = temperaturePercent(context.chamberTempC, 20.0f, 65.0f, 22U);
            const RgbwColor temperature = temperatureColor(chamber);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t leftCoverage = progressCoverage(chamber, hw::LeftCount, i);
                const uint8_t rightCoverage = progressCoverage(chamber, hw::RightCount,
                    hw::RightCount - 1U - i);
                setSection(LedSection::Left, i,
                    scaled(temperature, leftCoverage ? static_cast<uint8_t>(55U + leftCoverage * 165U / 255U) : 8U));
                setSection(LedSection::Right, i,
                    scaled(temperature, rightCoverage ? static_cast<uint8_t>(55U + rightCoverage * 165U / 255U) : 8U));
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t position = static_cast<uint8_t>(
                    i * 255U / max<uint16_t>(1U, hw::CenterCount - 1U));
                setSection(LedSection::Center, i,
                    blend(scaled(temperature, 28U), scaled(temperature, 85U), position));
            }
            break;
        }
        case IdleAnimation::LastPrintEcho: {
            RgbwColor filament = fromRgb(context.filamentRgb);
            if (max(filament.r, max(filament.g, filament.b)) < 12U) {
                filament = decorativeHsv(LedCategory::Idle, static_cast<uint8_t>(now / 90U), 255U, 255U);
            }
            const uint8_t breath = static_cast<uint8_t>(38U + wave8At(now, 86U) / 5U);
            fillSection(LedSection::Left, scaled(filament, breath));
            fillSection(LedSection::Right, scaled(filament, breath));
            const uint8_t remembered = context.progress ? min<uint8_t>(context.progress, 100U) : 100U;
            const uint32_t echoQ8 = loopingPixelPositionQ8(now, 145U, hw::CenterCount);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(remembered, hw::CenterCount, i);
                const uint32_t distanceQ8 = circularDistanceQ8(
                    echoQ8, i, hw::CenterCount);
                uint8_t value = coverage ? static_cast<uint8_t>(42U + coverage / 4U) : 4U;
                if (distanceQ8 <= (3U << 8U)) {
                    value = max<uint8_t>(value, q8Falloff(175U, 42U, distanceQ8));
                }
                setSection(LedSection::Center, i, scaled(filament, value));
            }
            break;
        }
        case IdleAnimation::WifiBeacon: {
            const RgbwColor status = !context.wifiConnected
                ? decorativeHsv(LedCategory::Idle, 18U, 245U, 255U)
                : context.printerOnline
                    ? decorativeHsv(LedCategory::Idle, 96U, 225U, 255U)
                    : decorativeHsv(LedCategory::Idle, 143U, 215U, 255U);
            const uint16_t speed = !context.wifiConnected ? 48U
                : context.printerOnline ? 125U : 82U;
            const uint32_t headQ8 = loopingPixelPositionQ8(now, speed, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t trailQ8 = trailingDistanceQ8(headQ8, path, hw::OuterCount);
                const uint8_t value = trailQ8 <= (6U << 8U)
                    ? q8Falloff(215U, 30U, trailQ8) : 12U;
                setOuterVisualPathPixel(path, scaled(status, value));
            }
            break;
        }
        case IdleAnimation::SleepyCore: {
            const uint8_t core = static_cast<uint8_t>(16U + wave8At(now, 118U) / 9U);
            fillSection(LedSection::Left,
                decorativeHsv(LedCategory::Idle, 160U, 210U, 5U));
            fillSection(LedSection::Right,
                decorativeHsv(LedCategory::Idle, 160U, 210U, 5U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t center = hw::CenterCount / 2U;
                const uint16_t distance = i > center ? i - center : center - i;
                const uint8_t value = static_cast<uint8_t>(max<int>(4,
                    core - static_cast<int>(distance)));
                setSection(LedSection::Center, i,
                    decorativeHsv(LedCategory::Idle, 191U, 220U, value));
            }
            break;
        }
        case IdleAnimation::MaterialShelf: {
            RgbwColor palette[4];
            for (uint8_t slot = 0; slot < 4U; ++slot) {
                palette[slot] = (context.filamentColorMask & (1U << slot))
                    ? fromRgb(context.filamentColorsRgb[slot])
                    : decorativeHsv(LedCategory::Idle,
                        static_cast<uint8_t>(34U + slot * 58U), 190U, 130U);
                if (max(palette[slot].r, max(palette[slot].g, palette[slot].b)) < 12U) {
                    palette[slot] = decorativeHsv(LedCategory::Idle,
                        static_cast<uint8_t>(34U + slot * 58U), 190U, 190U);
                }
            }
            const uint8_t shimmer = static_cast<uint8_t>(78U + wave8At(now, 103U) / 6U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t slot = min<uint8_t>(3U,
                    static_cast<uint8_t>(path * 4U / hw::OuterCount));
                const bool divider = path > 0U && (path * 4U / hw::OuterCount) !=
                    ((path - 1U) * 4U / hw::OuterCount);
                setOuterVisualPathPixel(path, divider
                    ? RgbwColor(145U, 145U, 135U) : scaled(palette[slot], shimmer));
            }
            break;
        }
        case IdleAnimation::StatusRing: {
            const bool telemetryFresh = context.printerTelemetryAgeMs < 15000U;
            const RgbwColor wifi = context.wifiConnected
                ? decorativeHsv(LedCategory::Idle, 143U, 210U, 255U)
                : decorativeHsv(LedCategory::Idle, 18U, 240U, 255U);
            const RgbwColor printer = context.printerOnline
                ? decorativeHsv(LedCategory::Idle, 96U, 225U, 255U)
                : decorativeHsv(LedCategory::Idle, 24U, 235U, 255U);
            const RgbwColor telemetry = telemetryFresh
                ? decorativeHsv(LedCategory::Idle, 96U, 225U, 255U)
                : decorativeHsv(LedCategory::Idle, 0U, 235U, 255U);
            const uint8_t pulse = static_cast<uint8_t>(55U + wave8At(now, 62U) / 3U);
            fillSection(LedSection::Left, scaled(wifi, pulse));
            fillSection(LedSection::Center, scaled(printer, pulse));
            fillSection(LedSection::Right, scaled(telemetry, pulse));
            break;
        }
        case IdleAnimation::ChamberLantern: {
            const uint8_t chamber = temperaturePercent(context.chamberTempC, 20.0f, 65.0f, 22U);
            const RgbwColor temperature = temperatureColor(chamber);
            const uint8_t breath = static_cast<uint8_t>(52U + wave8At(now, 105U) / 8U);
            fillSection(LedSection::Left, scaled(temperature, breath));
            fillSection(LedSection::Right, scaled(temperature, breath));
            const uint16_t half = hw::CenterCount / 2U;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t distance = i < half ? half - 1U - i : i - half;
                const uint8_t lantern = static_cast<uint8_t>(max<int>(50,
                    150 - static_cast<int>(distance) * 10));
                setSection(LedSection::Center, i, scaled(temperature, lantern));
            }
            break;
        }
        case IdleAnimation::PrintReadySplit: {
            RgbwColor filament = fromRgb(context.filamentRgb);
            if (max(filament.r, max(filament.g, filament.b)) < 12U) {
                filament = decorativeHsv(LedCategory::Idle, 139U, 220U, 210U);
            }
            fillSection(LedSection::Left, scaled(filament, 112U));
            fillSection(LedSection::Right, scaled(filament, 112U));
            const RgbwColor ready = context.printerOnline
                ? decorativeHsv(LedCategory::Idle, 96U, 230U, 255U)
                : decorativeHsv(LedCategory::Idle, 24U, 230U, 255U);
            constexpr uint8_t LaneValues[7] = {185U, 185U, 185U, 24U, 24U, 24U, 24U};
            const uint16_t speed = context.printerOnline ? 145U : 78U;
            const uint16_t shiftQ8 = static_cast<uint16_t>(
                ((static_cast<uint64_t>(now) << 8U) / speed) % (7U << 8U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t laneQ8 = static_cast<uint16_t>(
                    ((static_cast<uint32_t>(i) << 8U) + shiftQ8) % (7U << 8U));
                const uint8_t lane = static_cast<uint8_t>(laneQ8 >> 8U);
                const uint8_t nextLane = static_cast<uint8_t>((lane + 1U) % 7U);
                const uint8_t fraction = static_cast<uint8_t>(laneQ8 & 0xFFU);
                const uint8_t value = static_cast<uint8_t>(
                    (static_cast<uint16_t>(LaneValues[lane]) * (255U - fraction) +
                     static_cast<uint16_t>(LaneValues[nextLane]) * fraction + 127U) / 255U);
                setSection(LedSection::Center, i,
                    scaled(ready, value));
            }
            break;
        }
        case IdleAnimation::CalmTide: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t swell = wave8At(now, 94U, path * 7U);
                const uint8_t returnWave = wave8At(now, 137U, - path * 5U + 81U);
                const uint8_t crest = static_cast<uint8_t>(
                    (static_cast<uint16_t>(swell) * 3U + returnWave) / 4U);
                const uint8_t hue = static_cast<uint8_t>(126U + crest * 20U / 255U);
                const uint8_t value = static_cast<uint8_t>(18U + crest * 82U / 255U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, hue, 185U, value));
            }
            break;
        }
        case IdleAnimation::ZenGarden: {
            constexpr LedSection sections[3] = {
                LedSection::Left, LedSection::Center, LedSection::Right,
            };
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = sections[sectionIndex];
                const uint16_t count = sectionCount(section);
                const RgbwColor sand = section == LedSection::Center
                    ? decorativeHsv(LedCategory::Idle, 31U, 105U, 44U)
                    : decorativeHsv(LedCategory::Idle, 91U, 145U, 28U);
                fillSection(section, sand);
                for (uint8_t stone = 0; stone < 2U; ++stone) {
                    const uint8_t orbit = wave8At(
                        now, static_cast<uint16_t>(122U + stone * 31U),
                        sectionIndex * 73U + stone * 109U);
                    const uint32_t positionQ8 = static_cast<uint32_t>(orbit) *
                        max<uint16_t>(1U, count - 1U) * 256U / 255U;
                    addSectionSubpixel(section, positionQ8,
                        decorativeHsv(LedCategory::Idle,
                            static_cast<uint8_t>(72U + stone * 12U), 105U, 118U));
                }
            }
            break;
        }
        case IdleAnimation::DuskHorizon: {
            constexpr LedSection sections[3] = {
                LedSection::Left, LedSection::Center, LedSection::Right,
            };
            const uint8_t dusk = static_cast<uint8_t>(now / 151U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = sections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t position = static_cast<uint8_t>(
                        i * 255U / max<uint16_t>(1U, count - 1U));
                    const uint8_t glow = wave8(static_cast<uint8_t>(
                        dusk + position / 5U + sectionIndex * 17U));
                    const RgbwColor night = decorativeHsv(LedCategory::Idle, 184U, 225U,
                        static_cast<uint8_t>(24U + glow / 10U));
                    const RgbwColor sunset = decorativeHsv(LedCategory::Idle,
                        static_cast<uint8_t>(5U + position * 24U / 255U), 230U,
                        static_cast<uint8_t>(82U + glow / 5U));
                    const uint8_t horizon = static_cast<uint8_t>(
                        70U + wave8At(now, 211U, sectionIndex * 61U) / 3U);
                    setSection(section, i, blend(night, sunset,
                        position < horizon ? static_cast<uint8_t>(position * 255U / max<uint8_t>(1U, horizon))
                                           : static_cast<uint8_t>(255U - (position - horizon) * 155U /
                                               max<uint8_t>(1U, static_cast<uint8_t>(255U - horizon)))));
                }
            }
            break;
        }
        case IdleAnimation::SilkFlow: {
            const RgbwColor violet = decorativeHsv(LedCategory::Idle, 202U, 215U, 150U);
            const RgbwColor turquoise = decorativeHsv(LedCategory::Idle, 128U, 205U, 150U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t foldA = wave8At(now, 42U, path * 13U);
                const uint8_t foldB = wave8At(now, 69U, - path * 9U + 47U);
                RgbwColor silk = blend(violet, turquoise, foldA);
                const uint8_t sheen = static_cast<uint8_t>(34U +
                    max<uint8_t>(foldA, static_cast<uint8_t>(255U - foldB)) * 118U / 255U);
                if (abs(static_cast<int16_t>(foldA) - static_cast<int16_t>(foldB)) < 18) {
                    silk = blend(silk, RgbwColor(180U, 205U, 205U), 74U);
                }
                setOuterVisualPathPixel(path, scaled(silk, sheen));
            }
            break;
        }
        case IdleAnimation::NorthernSleep: {
            const RgbwColor night = decorativeHsv(LedCategory::Idle, 171U, 235U, 8U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                setOuterVisualPathPixel(path, night);
            }
            for (uint8_t curtain = 0; curtain < 6U; ++curtain) {
                const uint16_t anchor = static_cast<uint16_t>(
                    curtain * hw::OuterCount / 6U);
                const int32_t swayQ8 =
                    (static_cast<int32_t>(wave8At(now,
                        static_cast<uint16_t>(121U + curtain * 13U),
                        curtain * 39U)) - 128) * 6 * 256 / 255;
                const uint8_t hue = static_cast<uint8_t>(96U + curtain * 13U);
                const uint8_t breath = static_cast<uint8_t>(54U +
                    wave8At(now, 151U, curtain * 31U) / 3U);
                for (int8_t width = -2; width <= 2; ++width) {
                    int32_t positionQ8 =
                        ((static_cast<int32_t>(anchor) + width) * 256) + swayQ8;
                    const int32_t cycleQ8 = static_cast<int32_t>(hw::OuterCount) << 8U;
                    while (positionQ8 < 0) positionQ8 += cycleQ8;
                    positionQ8 %= cycleQ8;
                    const uint8_t shape = static_cast<uint8_t>(255U - abs(width) * 73U);
                    addOuterVisualPathSubpixel(static_cast<uint32_t>(positionQ8),
                        decorativeHsv(LedCategory::Idle, hue, 190U,
                            static_cast<uint8_t>(static_cast<uint16_t>(breath) * shape / 255U)));
                }
            }
            break;
        }
        case IdleAnimation::DewSparks: {
            const uint32_t epoch = now / 2100U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t mist = wave8At(now, 133U, path * 5U);
                RgbwColor color = decorativeHsv(LedCategory::Idle, 132U, 185U,
                    static_cast<uint8_t>(13U + mist / 12U));
                const uint16_t local = static_cast<uint16_t>((now +
                    static_cast<uint32_t>(hash8(path * 113U + epoch * 29U)) * 7U) % 2100U);
                if (hash8(path * 79U + epoch * 137U) > 211U && local < 520U) {
                    const uint8_t rise = local < 260U
                        ? static_cast<uint8_t>(local * 255U / 260U)
                        : static_cast<uint8_t>((520U - local) * 255U / 260U);
                    color = blend(color, RgbwColor(170U, 235U, 255U), rise);
                }
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case IdleAnimation::LampGlow: {
            // Keep the exact warm RGB ratios and section levels proven on the
            // physical RGBNW strip in coroNET 1. Scaling a spatial bell per
            // pixel altered the blue/green ratio in its dim edges and made the
            // lamp read as lemon-white through the diffuser.
            const uint8_t core = static_cast<uint8_t>(78U + wave8At(now, 122U) / 7U);
            fillSection(LedSection::Center,
                        RgbwColor(core, static_cast<uint8_t>(core * 5U / 7U), 18U));
            const RgbwColor side(static_cast<uint8_t>(core / 3U),
                                 static_cast<uint8_t>(core / 5U), 6U);
            fillSection(LedSection::Left, side);
            fillSection(LedSection::Right, side);
            break;
        }
        case IdleAnimation::CloudDrift: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t cloudA = wave8At(now, 112U, path * 8U);
                const uint8_t cloudB = wave8At(now, 173U, - path * 5U + 67U);
                const uint8_t cloudC = wave8At(now, 241U, path * 3U + 151U);
                const uint8_t density = static_cast<uint8_t>(
                    (static_cast<uint16_t>(cloudA) * 2U + cloudB + cloudC) / 4U);
                const uint8_t hue = static_cast<uint8_t>(150U + density / 18U);
                const uint8_t saturation = static_cast<uint8_t>(105U - density * 55U / 255U);
                const uint8_t value = static_cast<uint8_t>(15U + density * 96U / 255U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Idle, hue, saturation, value));
            }
            break;
        }
        case IdleAnimation::QuietComet: {
            constexpr uint32_t TravelMs = 5400U;
            constexpr uint32_t RestMs = 2600U;
            const uint32_t cycle = now % (TravelMs + RestMs);
            if (cycle < TravelMs) {
                const int32_t headQ8 = static_cast<int32_t>(
                    static_cast<uint64_t>(cycle) * (hw::OuterCount + 12U) * 256U /
                    TravelMs) - 6 * 256;
                for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                    const int32_t distanceQ8 = headQ8 -
                        (static_cast<int32_t>(path) << 8U);
                    if (distanceQ8 < -3 * 256 || distanceQ8 > 8 * 256) continue;
                    const uint8_t shape = distanceQ8 <= 0
                        ? clampByte(220 + distanceQ8 * 42 / 256)
                        : clampByte(220 - distanceQ8 * 25 / 256);
                    setOuterVisualPathPixel(path,
                        decorativeHsv(LedCategory::Idle, 118U, 125U, shape));
                }
            }
            break;
        }
        case IdleAnimation::SectionCalm: {
            constexpr LedSection sections[3] = {
                LedSection::Left, LedSection::Center, LedSection::Right,
            };
            constexpr uint8_t hues[3] = {112U, 143U, 185U};
            const uint8_t breath = wave8At(now, 118U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = sections[sectionIndex];
                const uint16_t count = sectionCount(section);
                const uint16_t middle = (count - 1U) / 2U;
                for (uint16_t i = 0; i < count; ++i) {
                    const uint16_t distance = i > middle ? i - middle : middle - i;
                    const uint8_t bell = static_cast<uint8_t>(max<int>(65,
                        255 - static_cast<int>(distance) * 25));
                    const uint8_t value = static_cast<uint8_t>((30U + breath * 62U / 255U) *
                        static_cast<uint16_t>(bell) / 255U);
                    setSection(section, i,
                        decorativeHsv(LedCategory::Idle, hues[sectionIndex], 155U, value));
                }
            }
            break;
        }
        case IdleAnimation::Count:
        default:
            break;
    }
}

void LedService::renderPrint(uint8_t animation, const LedAnimationContext& context) {
    const uint32_t now = context.nowMs;
    const uint8_t progress = min<uint8_t>(context.progress, 100U);
    const RgbwColor rawFilament = fromRgb(context.filamentRgb);
    const uint8_t rawMaximum = max(rawFilament.r, max(rawFilament.g, rawFilament.b));
    const RgbwColor filament = rawMaximum < 12U
        ? decorativeHsv(LedCategory::Print, static_cast<uint8_t>(now / 20U), 255U, 230U)
        : rawFilament;
    const uint16_t lit = static_cast<uint16_t>((progress * hw::CenterCount + 99U) / 100U);
    uint8_t filamentHue = 18U;
    const bool filamentHasHue = rgbHue(filament, filamentHue);
    RgbwColor filamentPalette[4];
    for (uint8_t slot = 0; slot < 4U; ++slot) {
        if (context.filamentColorMask & (1U << slot)) {
            filamentPalette[slot] = fromRgb(context.filamentColorsRgb[slot]);
            const uint8_t maximum = max(filamentPalette[slot].r,
                                        max(filamentPalette[slot].g, filamentPalette[slot].b));
            if (maximum >= 12U) continue;
        }
        const uint8_t fallbackHue = filamentHasHue
            ? static_cast<uint8_t>(filamentHue + 53U + slot * 59U)
            : static_cast<uint8_t>(20U + slot * 61U);
        filamentPalette[slot] = decorativeHsv(LedCategory::Print, fallbackHue, 245U, 255U);
    }
    auto fillFilamentSides = [&](uint8_t value = 255U) {
        fillSection(LedSection::Left, scaled(filament, value));
        fillSection(LedSection::Right, scaled(filament, value));
    };

    const bool animationChanged = lastPrintAnimation_ != animation;
    if (animationChanged) lastPrintAnimation_ = animation;

    switch (static_cast<PrintAnimation>(animation)) {
        case PrintAnimation::FinishPressure: {
            const uint8_t pressure = progress <= 80U ? 0U
                : static_cast<uint8_t>((progress - 80U) * 255U / 20U);
            const uint8_t sidePulse = static_cast<uint8_t>(64U +
                static_cast<uint16_t>(wave8At(now, max<uint16_t>(8U, 34U - pressure / 12U))) *
                    (45U + pressure / 2U) / 255U);
            fillSection(LedSection::Left, scaled(filament, sidePulse));
            fillSection(LedSection::Right, scaled(filament, sidePulse));
            RgbwColor pressureColor = complementary(filament);
            if (pressureColor.r == 0U && pressureColor.g == 0U && pressureColor.b == 0U) {
                pressureColor = decorativeHsv(LedCategory::Print, 28U, 245U, 255U);
            }
            const uint16_t half = hw::CenterCount / 2U;
            const uint32_t reach = static_cast<uint32_t>(pressure) * half * 255U / 255U;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t progressBase = progressCoverage(progress, hw::CenterCount, i);
                RgbwColor color = scaled(filament,
                    static_cast<uint8_t>(14U + progressBase * 48U / 255U));
                const uint16_t distanceFromEdge = min<uint16_t>(i, hw::CenterCount - 1U - i);
                const uint32_t pixelStart = static_cast<uint32_t>(distanceFromEdge) * 255U;
                const uint8_t compression = reach <= pixelStart ? 0U
                    : reach >= pixelStart + 255U ? 255U
                    : static_cast<uint8_t>(reach - pixelStart);
                if (compression) color = blend(color, pressureColor, compression);
                setSection(LedSection::Center, i, color);
            }
            break;
        }

        case PrintAnimation::DualTempMeter: {
            const uint8_t chamberPercent = temperaturePercent(context.chamberTempC, 20.0f, 80.0f, 35U);
            const uint8_t toolPercent = temperaturePercent(context.activeToolTempC, 20.0f, 300.0f, 68U);
            const RgbwColor chamber = temperatureColor(chamberPercent);
            const RgbwColor tool = temperatureColor(toolPercent);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t leftCoverage = progressCoverage(chamberPercent, hw::LeftCount, i);
                const uint8_t rightCoverage = progressCoverage(toolPercent, hw::RightCount, i);
                setSection(LedSection::Left, i, scaled(chamber,
                    leftCoverage ? static_cast<uint8_t>(55U + leftCoverage * 175U / 255U) : 8U));
                setSection(LedSection::Right, i, scaled(tool,
                    rightCoverage ? static_cast<uint8_t>(55U + rightCoverage * 175U / 255U) : 8U));
            }
            const uint16_t half = hw::CenterCount / 2U;
            for (uint16_t i = 0; i < half; ++i) {
                const uint8_t chamberCoverage = progressCoverage(chamberPercent, half, i);
                const uint8_t toolCoverage = progressCoverage(toolPercent, half, i);
                const uint8_t shimmerA = static_cast<uint8_t>(80U + wave8(
                    static_cast<uint8_t>(now / 29U + i * 18U)) / 3U);
                const uint8_t shimmerB = static_cast<uint8_t>(80U + wave8(
                    static_cast<uint8_t>(now / 23U + i * 18U + 96U)) / 3U);
                setSection(LedSection::Center, half - 1U - i,
                           scaled(chamber, chamberCoverage ?
                               static_cast<uint8_t>(chamberCoverage * shimmerA / 255U) : 7U));
                setSection(LedSection::Center, half + i,
                           scaled(tool, toolCoverage ?
                               static_cast<uint8_t>(toolCoverage * shimmerB / 255U) : 7U));
            }
            break;
        }

        case PrintAnimation::LayerPulse: {
            fillSection(LedSection::Left, scaled(filament, 30U));
            fillSection(LedSection::Right, scaled(filament, 30U));
            const uint16_t marker = min<uint16_t>(hw::CenterCount - 1U,
                static_cast<uint16_t>(progress * (hw::CenterCount - 1U) / 100U));
            const uint32_t pulseRadiusQ8 = lit
                ? loopingPixelPositionQ8(now, 72U, static_cast<uint16_t>(lit + 5U)) : 0U;
            RgbwColor pulseColor = complementary(filament);
            if (pulseColor.r == 0U && pulseColor.g == 0U && pulseColor.b == 0U) {
                pulseColor = decorativeHsv(LedCategory::Print, 145U, 235U, 255U);
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                if (!coverage) continue;
                RgbwColor color = scaled(filament,
                    static_cast<uint8_t>(35U + coverage * 70U / 255U));
                const uint32_t distanceQ8 =
                    static_cast<uint32_t>(marker - min<uint16_t>(marker, i)) << 8U;
                const uint32_t ringDistanceQ8 = distanceQ8 > pulseRadiusQ8
                    ? distanceQ8 - pulseRadiusQ8 : pulseRadiusQ8 - distanceQ8;
                if (i <= marker && ringDistanceQ8 <= (2U << 8U)) {
                    color = scaled(pulseColor, q8Falloff(245U, 90U, ringDistanceQ8));
                }
                setSection(LedSection::Center, i, color);
            }
            if (pulseRadiusQ8 < (2U << 8U)) {
                fillSection(LedSection::Left, scaled(filament, 105U));
                fillSection(LedSection::Right, scaled(filament, 105U));
            }
            break;
        }

        case PrintAnimation::ToolpathEcho: {
            fillSection(LedSection::Left, scaled(filament, 12U));
            fillSection(LedSection::Right, scaled(filament, 12U));
            const uint16_t workingSpan = max<uint16_t>(2U, lit);
            const uint16_t travelSpan = workingSpan - 1U;
            const uint16_t cycle = max<uint16_t>(1U, travelSpan * 2U);
            const uint32_t cycleQ8 = static_cast<uint32_t>(cycle) << 8U;
            const uint32_t phaseQ8 = static_cast<uint32_t>(
                ((static_cast<uint64_t>(now) << 8U) / 54U) % cycleQ8);
            const uint32_t travelSpanQ8 = static_cast<uint32_t>(travelSpan) << 8U;
            const uint32_t headQ8 = phaseQ8 <= travelSpanQ8
                ? phaseQ8 : cycleQ8 - phaseQ8;
            const bool forward = phaseQ8 <= travelSpanQ8;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                if (coverage) setSection(LedSection::Center, i,
                    scaled(filament, static_cast<uint8_t>(16U + coverage * 42U / 255U)));
                const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                const uint32_t distanceQ8 = pixelQ8 > headQ8
                    ? pixelQ8 - headQ8 : headQ8 - pixelQ8;
                if (distanceQ8 <= (4U << 8U) &&
                    ((forward && pixelQ8 <= headQ8) || (!forward && pixelQ8 >= headQ8))) {
                    setSection(LedSection::Center, i,
                               scaled(filament, q8Falloff(255U, 46U, distanceQ8)));
                }
            }
            constexpr uint8_t EchoDelays[4] = {3U, 7U, 12U, 18U};
            for (uint8_t echo = 0; echo < 4U; ++echo) {
                const uint32_t delayQ8 =
                    (static_cast<uint32_t>(EchoDelays[echo]) << 8U) % cycleQ8;
                const uint32_t delayedPhaseQ8 =
                    (phaseQ8 + cycleQ8 - delayQ8) % cycleQ8;
                const uint32_t delayedHeadQ8 = delayedPhaseQ8 <= travelSpanQ8
                    ? delayedPhaseQ8 : cycleQ8 - delayedPhaseQ8;
                const uint32_t sidePositionQ8 = delayedHeadQ8 * (hw::LeftCount - 1U) /
                    max<uint16_t>(1U, travelSpan);
                const uint8_t value = static_cast<uint8_t>(170U - echo * 32U);
                addSectionSubpixel(LedSection::Left, sidePositionQ8,
                                   scaled(filament, value));
                addSectionSubpixel(
                    LedSection::Right,
                    (static_cast<uint32_t>(hw::RightCount - 1U) << 8U) - sidePositionQ8,
                    scaled(filament, value));
            }
            break;
        }

        case PrintAnimation::ThermalRibbon: {
            const uint8_t bedPercent = temperaturePercent(context.bedTempC, 20.0f, 110.0f, 45U);
            const uint8_t toolPercent = temperaturePercent(context.activeToolTempC, 20.0f, 300.0f, 68U);
            const RgbwColor bed = temperatureColor(bedPercent);
            const RgbwColor tool = temperatureColor(toolPercent);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t foldA = wave8At(now, 25U, i * 28U);
                const uint8_t foldB = wave8At(now, 19U, - i * 28U);
                setSection(LedSection::Left, i,
                           scaled(bed, static_cast<uint8_t>(42U + foldA * 145U / 255U)));
                setSection(LedSection::Right, hw::RightCount - 1U - i,
                           scaled(tool, static_cast<uint8_t>(42U + foldB * 145U / 255U)));
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                const uint8_t amount = static_cast<uint8_t>(i * 255U / (hw::CenterCount - 1U));
                const uint8_t fold = wave8At(now, 21U, i * 24U);
                const uint8_t value = coverage
                    ? static_cast<uint8_t>(55U + fold * coverage * 155UL / 65025UL) : 8U;
                setSection(LedSection::Center, i, scaled(blend(bed, tool, amount), value));
            }
            break;
        }

        case PrintAnimation::InfillGrid: {
            const uint8_t phaseA = static_cast<uint8_t>(now / 94U);
            const uint8_t phaseB = static_cast<uint8_t>(now / 121U);
            RgbwColor crossColor = complementary(filament);
            if (crossColor.r == 0U && crossColor.g == 0U && crossColor.b == 0U) {
                crossColor = decorativeHsv(LedCategory::Print, 145U, 245U, 255U);
            }
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const bool diagonalA = ((path + phaseA) % 8U) == 0U;
                const bool diagonalB = ((path * 3U + phaseB) % 11U) == 0U;
                uint8_t value = 14U;
                RgbwColor color = filament;
                if (diagonalA || diagonalB) value = 150U;
                if (diagonalA && diagonalB) {
                    value = 255U;
                    color = crossColor;
                }
                if (path >= hw::LeftCount && path < hw::LeftCount + hw::CenterCount) {
                    const uint16_t centerIndex = path - hw::LeftCount;
                    const uint8_t coverage = progressCoverage(progress, hw::CenterCount, centerIndex);
                    value = static_cast<uint8_t>(static_cast<uint16_t>(value) * coverage / 255U);
                }
                setOuterVisualPathPixel(path, scaled(color, value));
            }
            break;
        }

        case PrintAnimation::FilamentBeads: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                setOuterVisualPathPixel(path, scaled(filament, 8U));
            }
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 82U, hw::OuterCount);
            for (uint8_t bead = 0; bead < 8U; ++bead) {
                const uint8_t paletteIndex = bead & 3U;
                addOuterVisualPathSubpixel(
                    headQ8 + (static_cast<uint32_t>(bead * 6U) << 8U),
                    scaled(filamentPalette[paletteIndex], 235U));
            }
            const uint16_t fixedBeads = static_cast<uint16_t>(progress * 5U / 100U);
            for (uint16_t bead = 0; bead < fixedBeads; ++bead) {
                const uint16_t position = min<uint16_t>(hw::CenterCount - 1U,
                    static_cast<uint16_t>(bead * 4U + 1U));
                setSection(LedSection::Center, position,
                           scaled(filamentPalette[bead & 3U], 255U));
            }
            break;
        }

        case PrintAnimation::TimeFlow: {
            const uint64_t totalSeconds = static_cast<uint64_t>(context.printDurationSec) +
                                          context.printEtaSec;
            const uint8_t elapsedPercent = totalSeconds
                ? static_cast<uint8_t>(min<uint64_t>(100U,
                    static_cast<uint64_t>(context.printDurationSec) * 100U / totalSeconds))
                : progress;
            const uint8_t remainingPercent = static_cast<uint8_t>(100U - elapsedPercent);
            RgbwColor remainingColor = complementary(filament);
            if (remainingColor.r == 0U && remainingColor.g == 0U && remainingColor.b == 0U) {
                remainingColor = decorativeHsv(LedCategory::Print, 145U, 240U, 255U);
            }
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t elapsedCoverage = progressCoverage(elapsedPercent, hw::LeftCount, i);
                const uint8_t remainingCoverage = progressCoverage(remainingPercent, hw::RightCount, i);
                setSection(LedSection::Left, i,
                           scaled(filament, elapsedCoverage ? elapsedCoverage : 8U));
                setSection(LedSection::Right, hw::RightCount - 1U - i,
                           scaled(remainingColor, remainingCoverage ? remainingCoverage : 8U));
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                setSection(LedSection::Center, i,
                           coverage ? scaled(filament, static_cast<uint8_t>(45U + coverage * 110U / 255U))
                                    : scaled(remainingColor, 12U));
            }
            const uint16_t period = static_cast<uint16_t>(45U + remainingPercent);
            const uint32_t dropletQ8 = loopingPixelPositionQ8(now, period, hw::OuterCount);
            addOuterVisualPathSubpixel(
                ((static_cast<uint32_t>(hw::OuterCount) << 8U) +
                 (static_cast<uint32_t>(hw::OuterCount - 1U) << 8U) - dropletQ8) %
                    (static_cast<uint32_t>(hw::OuterCount) << 8U),
                blend(filament, remainingColor, 128U));
            break;
        }

        case PrintAnimation::StepperTicks: {
            const uint16_t tick = static_cast<uint16_t>((now / 74U) % hw::CenterCount);
            const uint8_t phase = static_cast<uint8_t>((now / 74U) & 3U);
            RgbwColor tickColor = complementary(filament);
            if (tickColor.r == 0U && tickColor.g == 0U && tickColor.b == 0U) {
                tickColor = decorativeHsv(LedCategory::Print, 145U, 245U, 255U);
            }
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const bool phaseLeft = (i & 3U) == phase;
                const bool phaseRight = (i & 3U) == ((phase + 2U) & 3U);
                setSection(LedSection::Left, i,
                           scaled(phaseLeft ? tickColor : filament, phaseLeft ? 230U : 14U));
                setSection(LedSection::Right, i,
                           scaled(phaseRight ? tickColor : filament, phaseRight ? 230U : 14U));
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                const bool ruler = (i % 5U) == 0U;
                uint8_t value = coverage
                    ? static_cast<uint8_t>((ruler ? 92U : 35U) + coverage / 5U) : 6U;
                RgbwColor color = filament;
                if (i == tick) {
                    value = 255U;
                    color = tickColor;
                }
                setSection(LedSection::Center, i, scaled(color, value));
            }
            break;
        }

        case PrintAnimation::CalmBuild: {
            const uint8_t breath = static_cast<uint8_t>(65U + wave8At(now, 86U) / 8U);
            fillSection(LedSection::Left, scaled(filament, breath));
            fillSection(LedSection::Right, scaled(filament, breath));
            const uint8_t terraces = static_cast<uint8_t>(3U + progress / 17U);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                if (!coverage) continue;
                const uint8_t terrace = static_cast<uint8_t>(i * terraces / hw::CenterCount);
                const uint8_t drift = wave8At(now, 83U, terrace * 31U);
                const uint8_t value = static_cast<uint8_t>(50U + terrace * 10U + drift / 12U);
                setSection(LedSection::Center, i,
                           scaled(filament, static_cast<uint8_t>(value * coverage / 255U)));
            }
            break;
        }

        case PrintAnimation::QualityGuard: {
            const bool stale = context.printerTelemetryAgeMs > 20000U;
            const bool invalidTool = isnan(context.activeToolTempC) ||
                context.activeToolTempC < 100.0f || context.activeToolTempC > 320.0f;
            const bool invalidChamber = !isnan(context.chamberTempC) &&
                (context.chamberTempC < 0.0f || context.chamberTempC > 75.0f);
            const bool warning = !context.printerOnline || context.ventFailsafe || stale ||
                                 invalidTool || invalidChamber;
            const RgbwColor guard = warning ? RgbwColor(255U, 55U, 0U)
                                            : RgbwColor(0U, 215U, 150U);
            const uint8_t railValue = warning
                ? static_cast<uint8_t>(55U + wave8At(now, 13U) * 180U / 255U) : 72U;
            fillSection(LedSection::Left, scaled(guard, railValue));
            fillSection(LedSection::Right, scaled(guard, railValue));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                setSection(LedSection::Center, i, coverage
                    ? blend(scaled(filament, 76U), scaled(guard, 160U), 92U)
                    : scaled(guard, 8U));
            }
            const uint32_t scanQ8 = loopingPixelPositionQ8(
                now, warning ? 48U : 145U, hw::CenterCount);
            addSectionSubpixel(
                LedSection::Center, scanQ8,
                warning ? RgbwColor(255U, 155U, 0U) : RgbwColor(120U, 255U, 215U),
                true);
            break;
        }

        case PrintAnimation::NozzleHeat: {
            const uint8_t toolPercent = temperaturePercent(context.activeToolTempC, 20.0f, 300.0f, 68U);
            const RgbwColor heat = temperatureColor(toolPercent);
            const uint16_t marker = min<uint16_t>(hw::CenterCount - 1U,
                static_cast<uint16_t>(progress * (hw::CenterCount - 1U) / 100U));
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t coverage = progressCoverage(toolPercent, hw::LeftCount, i);
                setSection(LedSection::Left, i,
                           scaled(heat, coverage ? static_cast<uint8_t>(55U + coverage * 175U / 255U) : 8U));
                setSection(LedSection::Right, hw::RightCount - 1U - i,
                           scaled(filament, static_cast<uint8_t>(30U + coverage * 65U / 255U)));
            }
            const uint16_t radius = static_cast<uint16_t>(1U + toolPercent / 24U);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                RgbwColor color = coverage ? scaled(filament,
                    static_cast<uint8_t>(38U + coverage * 72U / 255U)) : RgbwColor();
                const uint16_t distance = i > marker ? i - marker : marker - i;
                if (distance <= radius) {
                    const uint8_t intensity = static_cast<uint8_t>(
                        255U - static_cast<uint32_t>(distance) * 205U / max<uint16_t>(1U, radius));
                    color = blend(color, heat, intensity);
                }
                setSection(LedSection::Center, i, color);
            }
            break;
        }

        case PrintAnimation::LayerFill: {
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t leftWave = wave8At(now, 38U, i * 17U);
                const uint8_t rightWave = wave8At(now, 43U, - i * 17U + 90U);
                setSection(LedSection::Left, i,
                           scaled(filament, static_cast<uint8_t>(68U + leftWave / 5U)));
                setSection(LedSection::Right, i,
                           scaled(filament, static_cast<uint8_t>(68U + rightWave / 5U)));
            }
            const uint32_t exactFill = static_cast<uint32_t>(progress) * hw::CenterCount * 255U / 100U;
            const uint16_t activeLayer = min<uint16_t>(hw::CenterCount - 1U,
                static_cast<uint16_t>(exactFill / 255U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                const uint8_t layerTexture = (i & 1U) ? 96U : 122U;
                uint8_t value = coverage
                    ? static_cast<uint8_t>(static_cast<uint16_t>(layerTexture) * coverage / 255U) : 10U;
                RgbwColor color = filament;
                const uint16_t distance = i > activeLayer ? i - activeLayer : activeLayer - i;
                if (distance <= 2U && progress < 100U) {
                    const uint8_t fresh = static_cast<uint8_t>(230U - distance * 58U);
                    value = max<uint8_t>(value, fresh);
                    color = blend(filament, RgbwColor(255U, 78U, 0U), 72U);
                }
                setSection(LedSection::Center, i, scaled(color, value));
            }
            break;
        }

        case PrintAnimation::ThermalBalance: {
            const uint8_t bedPercent = temperaturePercent(context.bedTempC, 20.0f, 110.0f, 45U);
            const uint8_t chamberPercent = temperaturePercent(context.chamberTempC, 20.0f, 80.0f, 35U);
            const RgbwColor bed = temperatureColor(bedPercent);
            const RgbwColor chamber = temperatureColor(chamberPercent);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t bedCoverage = progressCoverage(bedPercent, hw::LeftCount, i);
                const uint8_t chamberCoverage = progressCoverage(chamberPercent, hw::RightCount, i);
                const uint8_t leftValue = bedCoverage
                    ? static_cast<uint8_t>(58U + static_cast<uint16_t>(bedCoverage) * 145U / 255U) : 12U;
                const uint8_t rightValue = chamberCoverage
                    ? static_cast<uint8_t>(58U + static_cast<uint16_t>(chamberCoverage) * 145U / 255U) : 12U;
                setSection(LedSection::Left, i, scaled(bed, leftValue));
                setSection(LedSection::Right, i, scaled(chamber, rightValue));
            }
            const uint16_t thermalTotal = static_cast<uint16_t>(bedPercent) + chamberPercent;
            const uint16_t balance = thermalTotal
                ? static_cast<uint16_t>(static_cast<uint32_t>(bedPercent) *
                    (hw::CenterCount - 1U) / thermalTotal)
                : hw::CenterCount / 2U;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t amount = static_cast<uint8_t>(i * 255U / (hw::CenterCount - 1U));
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                uint8_t value = static_cast<uint8_t>(38U + static_cast<uint16_t>(coverage) * 82U / 255U);
                const uint16_t distance = i > balance ? i - balance : balance - i;
                if (distance <= 1U) {
                    const uint8_t pulse = static_cast<uint8_t>(165U + wave8At(now, 31U) * 90U / 255U);
                    value = max<uint8_t>(value, distance ? pulse / 2U : pulse);
                }
                setSection(LedSection::Center, i, scaled(blend(bed, chamber, amount), value));
            }
            break;
        }

        case PrintAnimation::MaterialCore: {
            const uint8_t breath = static_cast<uint8_t>(36U + wave8At(now, 42U) / 5U);
            fillSection(LedSection::Left, scaled(filament, breath));
            fillSection(LedSection::Right, scaled(filament, breath));
            RgbwColor coreColor = complementary(filament);
            if (coreColor.r == 0U && coreColor.g == 0U && coreColor.b == 0U) {
                coreColor = decorativeHsv(LedCategory::Print, 138U, 245U, 255U);
            }
            const uint16_t half = hw::CenterCount / 2U;
            const uint32_t leftCoreQ8 = pingPongPixelPositionQ8(now, 78U, half);
            const uint32_t rightCoreQ8 =
                (static_cast<uint32_t>(hw::CenterCount - 1U) << 8U) - leftCoreQ8;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                setSection(LedSection::Center, i,
                           scaled(filament, static_cast<uint8_t>(16U + coverage * 55U / 255U)));
                const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                const uint32_t leftDistanceQ8 = pixelQ8 > leftCoreQ8
                    ? pixelQ8 - leftCoreQ8 : leftCoreQ8 - pixelQ8;
                const uint32_t rightDistanceQ8 = pixelQ8 > rightCoreQ8
                    ? pixelQ8 - rightCoreQ8 : rightCoreQ8 - pixelQ8;
                const uint32_t distanceQ8 = min<uint32_t>(leftDistanceQ8, rightDistanceQ8);
                if (distanceQ8 <= (3U << 8U)) {
                    const uint8_t value = q8Falloff(255U, 64U, distanceQ8);
                    setSection(LedSection::Center, i,
                               blend(scaled(filament, value), scaled(coreColor, value), 120U));
                }
            }
            break;
        }

        case PrintAnimation::HeatSoak: {
            float chamberC = isnan(context.chamberTempC) ? 30.0f : context.chamberTempC;
            chamberC = max<float>(0.0f, min<float>(80.0f, chamberC));
            const uint8_t heatPercent = temperaturePercent(chamberC, 20.0f, 60.0f, 25U);
            const RgbwColor heat = temperatureColor(heatPercent);
            const uint16_t halfPath = (hw::OuterCount + 1U) / 2U;
            const uint32_t front = static_cast<uint32_t>(heatPercent) * halfPath * 255U / 100U;
            const uint8_t breathing = static_cast<uint8_t>(165U + wave8At(now, 48U) * 70U / 255U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distanceFromEnd = min<uint16_t>(path, hw::OuterCount - 1U - path);
                const uint32_t pixelStart = static_cast<uint32_t>(distanceFromEnd) * 255U;
                const uint8_t coverage = front <= pixelStart ? 0U
                    : front >= pixelStart + 255U ? 255U
                    : static_cast<uint8_t>(front - pixelStart);
                const uint8_t value = coverage
                    ? static_cast<uint8_t>(25U + static_cast<uint16_t>(coverage) * breathing / 255U)
                    : 8U;
                setOuterVisualPathPixel(path, scaled(heat, value));
            }
            break;
        }

        case PrintAnimation::StabilityMonitor: {
            if (animationChanged || stabilityWasPreview_ != context.preview) {
                stabilityWasPreview_ = context.preview;
                stabilitySampleMs_ = now;
                stabilityLastToolC_ = context.activeToolTempC;
                stabilityLastChamberC_ = context.chamberTempC;
                stabilityJitter_ = 0U;
            }
            if (context.preview) {
                stabilityJitter_ = static_cast<uint8_t>(12U + wave8At(now, 19U) * 54U / 255U);
            } else if (now - stabilitySampleMs_ >= 1000U) {
                float jitter = 0.0f;
                if (!isnan(context.activeToolTempC) && !isnan(stabilityLastToolC_)) {
                    jitter += fabsf(context.activeToolTempC - stabilityLastToolC_) * 18.0f;
                }
                if (!isnan(context.chamberTempC) && !isnan(stabilityLastChamberC_)) {
                    jitter += fabsf(context.chamberTempC - stabilityLastChamberC_) * 35.0f;
                }
                stabilityJitter_ = static_cast<uint8_t>(min<float>(100.0f, jitter));
                stabilityLastToolC_ = context.activeToolTempC;
                stabilityLastChamberC_ = context.chamberTempC;
                stabilitySampleMs_ = now;
            }
            const RgbwColor stable(0U, 190U, 150U);
            const RgbwColor warning(255U, 92U, 0U);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                const uint8_t baseline = static_cast<uint8_t>(26U + coverage * 48U / 255U);
                setSection(LedSection::Center, i, scaled(stable, baseline));
                const uint8_t sample = hash8(i * 79U + now / 125U * 37U);
                if (sample > static_cast<uint8_t>(250U - stabilityJitter_ / 2U)) {
                    setSection(LedSection::Center, i, scaled(warning,
                        static_cast<uint8_t>(130U + sample / 2U)));
                }
            }
            const uint8_t calm = static_cast<uint8_t>(48U + wave8At(now, 46U) / 5U);
            const uint8_t alert = static_cast<uint8_t>(80U + stabilityJitter_ * 7U / 4U);
            fillSection(LedSection::Left,
                        scaled(stabilityJitter_ > 35U ? warning : stable,
                               stabilityJitter_ > 35U ? alert : calm));
            fillSection(LedSection::Right,
                        scaled(stabilityJitter_ > 35U ? warning : stable,
                               stabilityJitter_ > 35U ? alert : calm));
            break;
        }

        case PrintAnimation::LayerEngine: {
            RgbwColor phaseColor = complementary(filament);
            if (phaseColor.r == 0U && phaseColor.g == 0U && phaseColor.b == 0U) {
                phaseColor = decorativeHsv(LedCategory::Print, 145U, 235U, 255U);
            }
            const uint8_t phase = static_cast<uint8_t>(now / 68U);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t leftCoil = static_cast<uint8_t>((i + phase) % 6U);
                const uint8_t rightCoil = static_cast<uint8_t>((hw::RightCount - 1U - i + phase) % 6U);
                setSection(LedSection::Left, i,
                           scaled(leftCoil < 2U ? phaseColor : filament, leftCoil < 2U ? 220U : 24U));
                setSection(LedSection::Right, i,
                           scaled(rightCoil < 2U ? phaseColor : filament, rightCoil < 2U ? 220U : 24U));
            }
            const uint32_t activeLayerQ8 = lit
                ? loopingPixelPositionQ8(now, 92U, lit) : 0U;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                if (!coverage) continue;
                const bool seam = ((i + phase / 3U) % 4U) == 0U;
                uint8_t value = static_cast<uint8_t>(32U + coverage * (seam ? 88U : 48U) / 255U);
                const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                const uint32_t distanceQ8 = pixelQ8 > activeLayerQ8
                    ? pixelQ8 - activeLayerQ8 : activeLayerQ8 - pixelQ8;
                if (distanceQ8 <= (2U << 8U)) value = max<uint8_t>(
                    value, q8Falloff(238U, 66U, distanceQ8));
                setSection(LedSection::Center, i,
                           scaled(distanceQ8 < 128U ? phaseColor : filament, value));
            }
            break;
        }

        case PrintAnimation::TimeTunnel: {
            const uint32_t totalSeconds = context.printDurationSec + context.printEtaSec;
            const uint8_t remainingPercent = totalSeconds
                ? static_cast<uint8_t>(min<uint32_t>(100U,
                    context.printEtaSec * 100U / totalSeconds))
                : static_cast<uint8_t>(100U - progress);
            const uint16_t stepMs = static_cast<uint16_t>(38U + remainingPercent);
            const uint32_t phaseQ8 = static_cast<uint32_t>(
                (static_cast<uint64_t>(now) << 8U) / stepMs);
            RgbwColor horizon = complementary(filament);
            if (horizon.r == 0U && horizon.g == 0U && horizon.b == 0U) {
                horizon = decorativeHsv(LedCategory::Print, 24U, 240U, 255U);
            }
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint32_t bandQ8 =
                    ((static_cast<uint32_t>(distance * 3U) << 8U) + phaseQ8) %
                    (12U << 8U);
                const uint8_t depth = static_cast<uint8_t>(255U -
                    min<uint16_t>(210U, distance * 210U / max<uint16_t>(1U, center)));
                const uint8_t value = bandQ8 < (3U << 8U)
                    ? static_cast<uint8_t>(70U +
                        static_cast<uint32_t>(depth) * ((3U << 8U) - bandQ8) /
                        (3U << 8U))
                    : static_cast<uint8_t>(10U + depth / 10U);
                const uint8_t horizonMix = bandQ8 < (1U << 8U)
                    ? static_cast<uint8_t>(255U - bandQ8 * 255U / 256U) : 0U;
                setOuterVisualPathPixel(path,
                    scaled(blend(filament, horizon, horizonMix), value));
            }
            break;
        }

        case PrintAnimation::ChamberAura: {
            float chamberC = isnan(context.chamberTempC) ? 35.0f : context.chamberTempC;
            chamberC = max<float>(0.0f, min<float>(80.0f, chamberC));
            const uint8_t chamberPercent = temperaturePercent(chamberC, 20.0f, 60.0f, 35U);
            const RgbwColor aura = temperatureColor(chamberPercent);
            uint16_t divisor = 44U;
            if (chamberC < 20.0f) divisor = max<uint16_t>(9U,
                static_cast<uint16_t>(44.0f - (20.0f - chamberC) * 1.5f));
            else if (chamberC > 60.0f) divisor = max<uint16_t>(9U,
                static_cast<uint16_t>(44.0f - (chamberC - 60.0f) * 1.5f));
            const uint8_t breathe = static_cast<uint8_t>(52U + wave8At(now, divisor) * 128U / 255U);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t halo = static_cast<uint8_t>(breathe +
                    wave8At(now, 31U, i * 13U) / 5U);
                setSection(LedSection::Left, i, scaled(aura, halo));
                setSection(LedSection::Right, hw::RightCount - 1U - i, scaled(aura, halo));
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                const RgbwColor silhouette = blend(aura, filament, 155U);
                setSection(LedSection::Center, i,
                           scaled(silhouette, static_cast<uint8_t>(18U + coverage * 112U / 255U)));
            }
            break;
        }

        case PrintAnimation::FilamentFlow: {
            constexpr uint16_t Sources[4] = {1U, 9U, 32U, 40U};
            const uint8_t active = context.activeTool & 3U;
            const uint16_t destination = static_cast<uint16_t>(hw::LeftCount +
                min<uint16_t>(hw::CenterCount - 1U,
                    static_cast<uint16_t>(progress * (hw::CenterCount - 1U) / 100U)));
            for (uint8_t tool = 0; tool < 4U; ++tool) {
                setOuterVisualPathPixel(Sources[tool], scaled(filamentPalette[tool],
                    tool == active ? 230U : 58U));
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                if (coverage) setSection(LedSection::Center, i,
                    scaled(filamentPalette[active], static_cast<uint8_t>(20U + coverage * 62U / 255U)));
            }
            const uint16_t source = Sources[active];
            const int32_t span = static_cast<int32_t>(destination) - source;
            constexpr uint32_t TravelMs = 18U * 256U;
            const uint32_t travelQ16 = static_cast<uint32_t>(
                static_cast<uint64_t>(now % TravelMs) * 65535U / TravelMs);
            const int32_t headQ8 = (static_cast<int32_t>(source) << 8U) +
                static_cast<int32_t>(static_cast<int64_t>(span) * 256LL * travelQ16 / 65535LL);
            const int8_t direction = span >= 0 ? 1 : -1;
            for (uint8_t tail = 0; tail < 5U; ++tail) {
                const int32_t positionQ8 = headQ8 -
                    static_cast<int32_t>(direction) * (static_cast<int32_t>(tail) << 8U);
                if (positionQ8 < 0 ||
                    positionQ8 >= static_cast<int32_t>(hw::OuterCount << 8U)) continue;
                addOuterVisualPathSubpixel(
                    static_cast<uint32_t>(positionQ8),
                    scaled(filamentPalette[active], static_cast<uint8_t>(255U - tail * 45U)),
                    false);
            }
            break;
        }

        case PrintAnimation::ProcessStack: {
            const uint8_t toolPercent = temperaturePercent(context.activeToolTempC, 20.0f, 300.0f, 68U);
            const uint8_t chamberPercent = temperaturePercent(context.chamberTempC, 20.0f, 80.0f, 35U);
            const RgbwColor toolHeat = temperatureColor(toolPercent);
            const RgbwColor chamberHeat = temperatureColor(chamberPercent);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t toolCoverage = progressCoverage(toolPercent, hw::LeftCount, i);
                const uint8_t chamberCoverage = progressCoverage(chamberPercent, hw::RightCount, i);
                setSection(LedSection::Left, i, toolCoverage
                    ? blend(scaled(filament, 105U), scaled(toolHeat, 220U), toolCoverage)
                    : scaled(filament, 12U));
                setSection(LedSection::Right, i, scaled(chamberHeat,
                    chamberCoverage ? static_cast<uint8_t>(55U + chamberCoverage * 165U / 255U) : 12U));
            }
            RgbwColor progressColor = complementary(filament);
            if (progressColor.r == 0U && progressColor.g == 0U && progressColor.b == 0U) {
                progressColor = decorativeHsv(LedCategory::Print, 132U, 245U, 255U);
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                setSection(LedSection::Center, i,
                           coverage ? scaled(progressColor, coverage) : RgbwColor(2U, 2U, 2U));
            }
            addOuterVisualPathSubpixel(
                loopingPixelPositionQ8(now, 105U, hw::OuterCount),
                RgbwColor(230U, 230U, 230U));
            break;
        }

        case PrintAnimation::HealthBeacon: {
            const bool stale = context.printerTelemetryAgeMs > 20000U;
            const bool healthy = context.printerOnline && !context.ventFailsafe && !stale;
            const RgbwColor status = healthy ? RgbwColor(0U, 220U, 135U)
                                            : RgbwColor(255U, 45U, 0U);
            const uint32_t cycle = now % (healthy ? 2400U : 760U);
            const bool firstBeat = cycle < (healthy ? 150U : 110U);
            const bool secondBeat = cycle >= (healthy ? 270U : 200U) &&
                                    cycle < (healthy ? 410U : 310U);
            const uint8_t value = firstBeat || secondBeat ? 255U : healthy ? 28U : 16U;
            fillSection(LedSection::Left, scaled(status, value));
            fillSection(LedSection::Right, scaled(status, value));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                const uint8_t baseline = static_cast<uint8_t>((healthy ? 24U : 10U) + coverage / 4U);
                setSection(LedSection::Center, i, scaled(status, baseline));
            }
            addSectionSubpixel(
                LedSection::Center,
                loopingPixelPositionQ8(now, healthy ? 135U : 62U, hw::CenterCount),
                healthy ? RgbwColor(120U, 255U, 205U) : RgbwColor(255U, 120U, 0U),
                true);
            break;
        }

        case PrintAnimation::ExtruderSpark: {
            const uint8_t toolPercent = temperaturePercent(context.activeToolTempC, 20.0f, 300.0f, 68U);
            const RgbwColor heat = temperatureColor(toolPercent);
            const uint16_t marker = min<uint16_t>(hw::CenterCount - 1U,
                static_cast<uint16_t>(progress * (hw::CenterCount - 1U) / 100U));
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t packet = static_cast<uint8_t>((i * 3U + now / 42U) % 9U);
                const uint8_t value = packet == 0U ? 235U : packet == 1U ? 105U : 24U;
                setSection(LedSection::Left, i, scaled(filament, value));
                setSection(LedSection::Right, hw::RightCount - 1U - i,
                           scaled(filament, value));
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                if (coverage) setSection(LedSection::Center, i,
                    scaled(filament, static_cast<uint8_t>(35U + coverage * 105U / 255U)));
                const uint16_t distance = i > marker ? i - marker : marker - i;
                if (distance <= 1U) {
                    setSection(LedSection::Center, i,
                               scaled(heat, distance == 0U ? 255U : 130U));
                } else {
                    const uint8_t spark = hash8(i * 83U + now / 48U * 37U);
                    const uint8_t threshold = static_cast<uint8_t>(250U - toolPercent / 10U);
                    if (spark > threshold && distance <= 5U) {
                        setSection(LedSection::Center, i,
                                   scaled(heat, static_cast<uint8_t>(120U + spark / 2U)));
                    }
                }
            }
            break;
        }

        case PrintAnimation::LayerScan: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                setOuterVisualPathPixel(path, scaled(filament, 20U));
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                if (coverage) setSection(LedSection::Center, i,
                    scaled(filament, static_cast<uint8_t>(32U + coverage * 80U / 255U)));
            }
            const uint32_t scanQ8 = pingPongPixelPositionQ8(now, 46U, hw::OuterCount);
            RgbwColor scanColor = complementary(filament);
            if (scanColor.r == 0U && scanColor.g == 0U && scanColor.b == 0U) {
                scanColor = decorativeHsv(LedCategory::Print, 132U, 220U, 255U);
            }
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t pathQ8 = static_cast<uint32_t>(path) << 8U;
                const uint32_t distanceQ8 = pathQ8 > scanQ8
                    ? pathQ8 - scanQ8 : scanQ8 - pathQ8;
                if (distanceQ8 <= (3U << 8U)) {
                    setOuterVisualPathPixel(path, scaled(scanColor,
                        q8Falloff(255U, 82U, distanceQ8)));
                }
            }
            break;
        }

        case PrintAnimation::HeatRipple: {
            const uint8_t bedPercent = temperaturePercent(context.bedTempC, 20.0f, 110.0f, 45U);
            const uint8_t chamberPercent = temperaturePercent(context.chamberTempC, 20.0f, 80.0f, 35U);
            const uint8_t toolPercent = temperaturePercent(context.activeToolTempC, 20.0f, 300.0f, 68U);
            const RgbwColor bed = temperatureColor(bedPercent);
            const RgbwColor chamber = temperatureColor(chamberPercent);
            const RgbwColor tool = temperatureColor(toolPercent);
            const uint16_t marker = min<uint16_t>(hw::CenterCount - 1U,
                static_cast<uint16_t>(progress * (hw::CenterCount - 1U) / 100U));
            const uint16_t origin = hw::LeftCount + marker;
            const uint32_t ripplePhaseQ8 = loopingPixelPositionQ8(now, 58U, 11U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                RgbwColor base;
                if (path < hw::LeftCount) base = scaled(bed, 28U);
                else if (path < hw::LeftCount + hw::CenterCount) {
                    const uint16_t centerIndex = path - hw::LeftCount;
                    base = scaled(filament, progressCoverage(progress, hw::CenterCount, centerIndex) / 4U);
                } else base = scaled(chamber, 28U);
                const uint16_t distance = path > origin ? path - origin : origin - path;
                const uint32_t bandQ8 =
                    ((static_cast<uint32_t>(distance + 11U) << 8U) - ripplePhaseQ8) %
                    (11U << 8U);
                const uint8_t ripple = bandQ8 <= (3U << 8U)
                    ? q8Falloff(210U, 72U, bandQ8) : 0U;
                setOuterVisualPathPixel(path, ripple ? blend(base, tool, ripple) : base);
            }
            break;
        }

        case PrintAnimation::FilamentComets: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                setOuterVisualPathPixel(path, scaled(filament, 10U));
            }
            for (uint8_t comet = 0; comet < 4U; ++comet) {
                const uint32_t cycleQ8 = static_cast<uint32_t>(hw::OuterCount) << 8U;
                const uint32_t headQ8 = loopingPixelPositionQ8(
                    now, static_cast<uint16_t>(42U + comet * 7U), hw::OuterCount,
                    static_cast<uint16_t>(comet * (hw::OuterCount / 4U)));
                for (uint8_t tail = 0; tail < 5U; ++tail) {
                    const uint32_t pathQ8 =
                        (headQ8 + cycleQ8 - (static_cast<uint32_t>(tail) << 8U)) % cycleQ8;
                    const uint8_t value = static_cast<uint8_t>(255U - tail * 48U);
                    addOuterVisualPathSubpixel(pathQ8, scaled(filamentPalette[comet], value));
                }
            }
            break;
        }

        case PrintAnimation::ProgressTheater: {
            RgbwColor marquee = complementary(filament);
            if (marquee.r == 0U && marquee.g == 0U && marquee.b == 0U) {
                marquee = decorativeHsv(LedCategory::Print, 26U, 235U, 255U);
            }
            const uint16_t curtainOpen = static_cast<uint16_t>(
                static_cast<uint32_t>(progress) * hw::LeftCount / 100U);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const bool open = i < curtainOpen;
                const uint8_t fold = wave8At(now, 38U, i * 28U);
                const uint8_t value = open ? 20U
                    : static_cast<uint8_t>(95U + fold * 125U / 255U);
                const RgbwColor curtain = decorativeHsv(LedCategory::Print, 1U, 250U, value);
                setSection(LedSection::Left, i, curtain);
                setSection(LedSection::Right, hw::RightCount - 1U - i, curtain);
            }
            const uint16_t chase = static_cast<uint16_t>(now / 105U);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                if (!coverage) continue;
                const bool bulb = ((i + chase) % 4U) == 0U;
                const uint8_t value = bulb ? 255U : 92U;
                setSection(LedSection::Center, i, scaled(bulb ? marquee : filament,
                    static_cast<uint8_t>(static_cast<uint16_t>(coverage) * value / 255U)));
            }
            break;
        }

        case PrintAnimation::NozzleTrace: {
            const uint8_t toolPercent = temperaturePercent(context.activeToolTempC, 20.0f, 300.0f, 68U);
            const RgbwColor heat = temperatureColor(toolPercent);
            fillSection(LedSection::Left, scaled(heat, 34U));
            fillSection(LedSection::Right, scaled(heat, 34U));
            const uint16_t scanCount = max<uint16_t>(1U, lit);
            const uint32_t spanQ8 = static_cast<uint32_t>(scanCount - 1U) << 8U;
            const uint32_t cycleQ8 = max<uint32_t>(1U, spanQ8 * 2U);
            const uint32_t phaseQ8 = scanCount <= 1U ? 0U : static_cast<uint32_t>(
                ((static_cast<uint64_t>(now) << 8U) / 64U) % cycleQ8);
            const uint32_t nozzleQ8 = phaseQ8 <= spanQ8 ? phaseQ8 : cycleQ8 - phaseQ8;
            const bool movingForward = scanCount <= 1U || phaseQ8 <= spanQ8;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                if (coverage) setSection(LedSection::Center, i,
                    scaled(filament, static_cast<uint8_t>(28U + coverage * 72U / 255U)));
                const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                const bool behind = movingForward ? pixelQ8 <= nozzleQ8 : pixelQ8 >= nozzleQ8;
                const uint32_t distanceQ8 = pixelQ8 > nozzleQ8
                    ? pixelQ8 - nozzleQ8 : nozzleQ8 - pixelQ8;
                if (i < scanCount && behind && distanceQ8 <= (6U << 8U)) {
                    setSection(LedSection::Center, i, scaled(filament,
                        q8Falloff(210U, 28U, distanceQ8)));
                }
            }
            addSectionSubpixel(LedSection::Center, nozzleQ8, heat);
            break;
        }

        case PrintAnimation::BuildPlate: {
            const uint8_t bedPercent = temperaturePercent(context.bedTempC, 20.0f, 110.0f, 45U);
            const RgbwColor bed = temperatureColor(bedPercent);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t coverage = progressCoverage(bedPercent, hw::LeftCount, i);
                const uint8_t value = coverage ? static_cast<uint8_t>(45U + coverage * 155U / 255U) : 12U;
                setSection(LedSection::Left, i, scaled(bed, value));
                setSection(LedSection::Right, i, scaled(bed, value));
            }
            const uint16_t pairCount = (hw::CenterCount + 1U) / 2U;
            const uint32_t footprint = static_cast<uint32_t>(progress) * pairCount * 255U / 100U;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t pair = i < hw::CenterCount / 2U
                    ? hw::CenterCount / 2U - 1U - i : i - hw::CenterCount / 2U;
                const uint32_t start = static_cast<uint32_t>(pair) * 255U;
                const uint8_t coverage = footprint <= start ? 0U
                    : static_cast<uint8_t>(min<uint32_t>(255U, footprint - start));
                const uint8_t grid = (i % 2U) ? 30U : 48U;
                setSection(LedSection::Center, i,
                    coverage ? blend(scaled(bed, grid), filament, coverage)
                             : scaled(bed, grid));
            }
            break;
        }

        case PrintAnimation::MicroSteps: {
            RgbwColor phaseB = complementary(filament);
            if (phaseB.r == 0U && phaseB.g == 0U && phaseB.b == 0U) {
                phaseB = decorativeHsv(LedCategory::Print, 134U, 240U, 255U);
            }
            const uint8_t phase = static_cast<uint8_t>((now / 80U) % 4U);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t coil = static_cast<uint8_t>((i + phase) % 4U);
                const uint8_t value = coil == 0U ? 255U : coil == 1U ? 105U : 18U;
                setSection(LedSection::Left, i, scaled(coil < 2U ? filament : phaseB, value));
                setSection(LedSection::Right, i, scaled(coil < 2U ? phaseB : filament, value));
            }
            const uint32_t edge = static_cast<uint32_t>(progress) * hw::CenterCount * 255U / 100U;
            const uint16_t marker = min<uint16_t>(hw::CenterCount - 1U,
                static_cast<uint16_t>(edge / 255U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                if (coverage) setSection(LedSection::Center, i, scaled(filament,
                    static_cast<uint8_t>(32U + coverage * 88U / 255U)));
            }
            const int16_t offset = static_cast<int16_t>(phase) - 2;
            const int16_t microPosition = static_cast<int16_t>(marker) + (offset > 0 ? 1 : 0);
            if (microPosition >= 0 && microPosition < static_cast<int16_t>(hw::CenterCount)) {
                setSection(LedSection::Center, static_cast<uint16_t>(microPosition),
                           phase & 1U ? phaseB : filament);
            }
            break;
        }

        case PrintAnimation::FlowWave: {
            const uint8_t speed = static_cast<uint8_t>(16U + progress / 8U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t center = hw::OuterCount / 2U;
                const uint16_t distance = path > center ? path - center : center - path;
                const uint8_t wave = wave8At(now, speed, - distance * 24U);
                uint8_t value = static_cast<uint8_t>(22U + wave * 190U / 255U);
                RgbwColor color = filament;
                if (path >= hw::LeftCount && path < hw::LeftCount + hw::CenterCount) {
                    const uint16_t centerIndex = path - hw::LeftCount;
                    const uint8_t coverage = progressCoverage(progress, hw::CenterCount, centerIndex);
                    value = static_cast<uint8_t>(value * coverage / 255U);
                    if (!coverage) color = RgbwColor();
                }
                setOuterVisualPathPixel(path, scaled(color, value));
            }
            break;
        }

        case PrintAnimation::ToolheadOrbit: {
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                if (coverage) setSection(LedSection::Center, i,
                    scaled(filament, static_cast<uint8_t>(28U + coverage * 75U / 255U)));
            }
            constexpr uint16_t Anchors[4] = {2U, 10U, 31U, 39U};
            for (uint8_t tool = 0; tool < 4U; ++tool) {
                setOuterVisualPathPixel(Anchors[tool],
                    scaled(filamentPalette[tool], tool == (context.activeTool & 3U) ? 210U : 42U));
            }
            const uint8_t active = context.activeTool & 3U;
            const uint16_t anchor = Anchors[active];
            const int32_t localOffsetQ8 =
                static_cast<int32_t>(pingPongPixelPositionQ8(now, 62U, 8U)) - (4 << 8U);
            int32_t orbitQ8 = (static_cast<int32_t>(anchor) << 8U) + localOffsetQ8;
            const int32_t outerCycleQ8 = static_cast<int32_t>(hw::OuterCount) << 8U;
            while (orbitQ8 < 0) orbitQ8 += outerCycleQ8;
            orbitQ8 %= outerCycleQ8;
            const uint8_t toolPercent = temperaturePercent(context.activeToolTempC, 20.0f, 300.0f, 68U);
            addOuterVisualPathSubpixel(static_cast<uint32_t>(orbitQ8), temperatureColor(toolPercent));
            int32_t trailQ8 = orbitQ8 + (localOffsetQ8 >= 0 ? -256 : 256);
            while (trailQ8 < 0) trailQ8 += outerCycleQ8;
            trailQ8 %= outerCycleQ8;
            addOuterVisualPathSubpixel(
                static_cast<uint32_t>(trailQ8), scaled(filamentPalette[active], 110U));
            break;
        }

        case PrintAnimation::Wipe: {
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t value = static_cast<uint8_t>(165U +
                    wave8At(now, 34U, i * 16U) * 90U / 255U);
                setSection(LedSection::Left, i, scaled(filament, value));
                setSection(LedSection::Right, i, scaled(filament, value));
            }

            RgbwColor curtain = complementary(filament);
            const bool rainbowFallback = curtain.r == 0U && curtain.g == 0U && curtain.b == 0U;
            const uint16_t pairCount = (hw::CenterCount + 1U) / 2U;
            const uint32_t extinguished = static_cast<uint32_t>(progress) * pairCount * 255U / 100U;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t pair = i < hw::CenterCount / 2U
                    ? hw::CenterCount / 2U - 1U - i : i - hw::CenterCount / 2U;
                const uint32_t pairStart = static_cast<uint32_t>(pair) * 255U;
                const uint8_t remaining = extinguished <= pairStart ? 255U
                    : extinguished >= pairStart + 255U ? 0U
                    : static_cast<uint8_t>(pairStart + 255U - extinguished);
                const RgbwColor color = rainbowFallback
                    ? decorativeHsv(LedCategory::Print,
                        static_cast<uint8_t>(i * 17U + now / 28U), 245U, remaining)
                    : scaled(curtain, remaining);
                setSection(LedSection::Center, i, color);
            }
            break;
        }

        case PrintAnimation::Shimmer: {
            const uint32_t tick = now / 72U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t grain = hash8(path * 73U + tick * 47U);
                const uint8_t slow = wave8At(now, 31U, path * 9U);
                uint8_t value = static_cast<uint8_t>(78U + static_cast<uint16_t>(slow) * 62U / 255U);
                if (grain > 218U) value = static_cast<uint8_t>(170U + (grain - 218U) * 85U / 37U);
                setOuterVisualPathPixel(path, scaled(filament, value));
            }
            break;
        }

        case PrintAnimation::Bicolor: {
            fillFilamentSides(205U);
            uint8_t filamentHue = 0U;
            const bool chromatic = rgbHue(filament, filamentHue);
            const RgbwColor first = chromatic ? filament
                : decorativeHsv(LedCategory::Print, 132U, 245U, 255U);
            RgbwColor second = chromatic ? complementary(filament) : RgbwColor();
            if (second.r == 0U && second.g == 0U && second.b == 0U) {
                second = decorativeHsv(LedCategory::Print, 20U, 245U, 255U);
            }
            const uint16_t shift = static_cast<uint16_t>(now / 115U);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const bool alternate = ((i + shift) / 2U) % 2U;
                const uint8_t edge = wave8At(now, 28U, i * 12U);
                setSection(LedSection::Center, i,
                           scaled(alternate ? second : first,
                                  static_cast<uint8_t>(150U + edge * 105U / 255U)));
            }
            break;
        }

        case PrintAnimation::Thermometer: {
            const uint8_t bedPercent = temperaturePercent(context.bedTempC, 20.0f, 110.0f, 45U);
            const uint8_t chamberPercent = temperaturePercent(context.chamberTempC, 20.0f, 80.0f, 35U);
            const uint8_t toolPercent = temperaturePercent(context.activeToolTempC, 20.0f, 300.0f, 68U);
            auto renderMeter = [&](LedSection section, uint8_t percent, const RgbwColor& color) {
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t coverage = progressCoverage(percent, count, i);
                    const uint8_t value = coverage
                        ? static_cast<uint8_t>(70U + static_cast<uint16_t>(coverage) * 185U / 255U)
                        : 18U;
                    setSection(section, i, scaled(color, value));
                }
            };
            renderMeter(LedSection::Left, bedPercent, temperatureColor(bedPercent));
            renderMeter(LedSection::Right, chamberPercent, temperatureColor(chamberPercent));
            const RgbwColor toolColor = temperatureColor(toolPercent);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                const uint8_t value = static_cast<uint8_t>(62U + static_cast<uint16_t>(coverage) * 193U / 255U);
                setSection(LedSection::Center, i, scaled(toolColor, value));
            }
            break;
        }

        case PrintAnimation::Snake: {
            const bool previewChanged = snakeWasPreview_ != context.preview ||
                (context.preview && snakePreviewStartedMs_ != previewStartedMs_);
            if (animationChanged || previewChanged) {
                snakeWasPreview_ = context.preview;
                snakePreviewStartedMs_ = previewStartedMs_;
                snakeLastStepMs_ = now;
                snakeHead_ = 0U;
                snakeFood_ = 8U;
                snakeLength_ = 2U;
                snakeGrowthBucket_ = 0U;
            }

            if (context.finishing) {
                const uint32_t elapsed = now - snakeFinishStartedMs_;
                const uint16_t origin = snakeHead_ % hw::OuterCount;
                const uint16_t radius = elapsed < 120U ? 0U
                    : min<uint16_t>(hw::OuterCount / 2U,
                        static_cast<uint16_t>((elapsed - 120U) * (hw::OuterCount / 2U + 3U) /
                                              (SnakeFinishDurationMs - 120U)));
                const uint8_t fade = elapsed >= SnakeFinishDurationMs ? 0U
                    : static_cast<uint8_t>(255U - elapsed * 190U / SnakeFinishDurationMs);
                for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                    const uint16_t direct = path > origin ? path - origin : origin - path;
                    const uint16_t distance = min<uint16_t>(direct, hw::OuterCount - direct);
                    const uint16_t ringDistance = distance > radius ? distance - radius : radius - distance;
                    const uint8_t spark = hash8(path * 97U + elapsed / 55U * 31U);
                    uint8_t value = ringDistance <= 2U
                        ? static_cast<uint8_t>(max<int16_t>(0, static_cast<int16_t>(fade) - ringDistance * 55))
                        : 0U;
                    if (spark > 238U && distance <= radius + 5U) value = max<uint8_t>(value, spark);
                    if (value) {
                        setOuterVisualPathPixel(path, decorativeHsv(LedCategory::Print,
                            static_cast<uint8_t>(path * 19U + elapsed / 7U), 245U, value));
                    }
                }
                break;
            }

            const uint16_t stepMs = max<uint16_t>(55U, static_cast<uint16_t>(125U - progress / 2U));
            if (now - snakeLastStepMs_ >= stepMs) {
                const uint16_t steps = min<uint16_t>(4U, (now - snakeLastStepMs_) / stepMs);
                snakeLastStepMs_ += steps * stepMs;
                for (uint16_t step = 0; step < steps; ++step) {
                    snakeHead_ = static_cast<uint16_t>((snakeHead_ + 1U) % hw::OuterCount);
                    if (snakeHead_ == snakeFood_) {
                        const uint8_t targetLength = min<uint8_t>(24U, static_cast<uint8_t>(2U + progress / 5U));
                        if (snakeLength_ < targetLength) ++snakeLength_;
                        snakeFood_ = static_cast<uint16_t>((snakeFood_ + 7U +
                            hash8(now + snakeGrowthBucket_++ * 43U) % 17U) % hw::OuterCount);
                    }
                }
            }
            for (uint8_t body = 0; body < snakeLength_; ++body) {
                const uint16_t path = static_cast<uint16_t>(
                    (snakeHead_ + hw::OuterCount - body) % hw::OuterCount);
                const uint8_t value = snakeLength_ <= 1U ? 255U
                    : static_cast<uint8_t>(255U - static_cast<uint16_t>(body) * 175U /
                                                        (snakeLength_ - 1U));
                setOuterVisualPathPixel(path, scaled(filament, value));
            }
            setOuterVisualPathPixel(snakeFood_, decorativeHsv(
                LedCategory::Print, 20U, 255U,
                static_cast<uint8_t>(175U + wave8At(now, 13U) * 80U / 255U)));
            break;
        }

        case PrintAnimation::RainbowProgress: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t coverage = progressCoverage(progress, hw::OuterCount, path);
                if (!coverage) continue;
                setOuterVisualPathPixel(path, decorativeSpectrumAt(
                    LedCategory::Print, now, 70U,
                    path * 256U / hw::OuterCount, 255U,
                    static_cast<uint8_t>(static_cast<uint16_t>(coverage) * 225U / 255U)));
            }
            break;
        }

        case PrintAnimation::Heartbeat: {
            const uint16_t cycle = static_cast<uint16_t>(now % 1320U);
            auto beat = [&](uint16_t center, uint16_t width) {
                const uint16_t distance = cycle > center ? cycle - center : center - cycle;
                if (distance >= width) return static_cast<uint8_t>(0U);
                return wave8(static_cast<uint8_t>((width - distance) * 128U / width));
            };
            const uint8_t pulse = max<uint8_t>(beat(180U, 150U), beat(475U, 115U));
            const uint8_t strength = static_cast<uint8_t>(65U + progress * 190U / 100U);
            const uint8_t value = static_cast<uint8_t>(25U + static_cast<uint16_t>(pulse) * strength / 255U);
            fillSection(LedSection::Left, scaled(filament, value));
            fillSection(LedSection::Center, scaled(filament, value));
            fillSection(LedSection::Right, scaled(filament, value));
            const uint16_t marker = min<uint16_t>(hw::CenterCount - 1U,
                static_cast<uint16_t>(progress * (hw::CenterCount - 1U) / 100U));
            if (pulse > 80U) setSection(LedSection::Center, marker, filament);
            break;
        }

        case PrintAnimation::DnaHelix: {
            uint8_t filamentHue = 0U;
            const bool chromatic = rgbHue(filament, filamentHue);
            const RgbwColor strandA = chromatic ? filament
                : decorativeHsv(LedCategory::Print, 138U, 255U, 255U);
            RgbwColor strandB = chromatic ? complementary(filament) : RgbwColor();
            if (strandB.r == 0U && strandB.g == 0U && strandB.b == 0U) {
                strandB = decorativeHsv(LedCategory::Print, 232U, 255U, 255U);
            }
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t helixA = wave8At(now, 22U, path * 31U);
                const uint8_t helixB = wave8At(now, 22U, path * 31U + 128U);
                const bool useA = helixA >= helixB;
                const uint8_t value = static_cast<uint8_t>(48U + max<uint8_t>(helixA, helixB) * 207U / 255U);
                setOuterVisualPathPixel(path, scaled(useA ? strandA : strandB, value));
            }
            break;
        }

        case PrintAnimation::PixelRain: {
            constexpr LedSection Sides[2] = {LedSection::Left, LedSection::Right};
            for (uint8_t sideIndex = 0; sideIndex < 2U; ++sideIndex) {
                const LedSection section = Sides[sideIndex];
                const uint16_t count = sectionCount(section);
                for (uint8_t drop = 0; drop < 4U; ++drop) {
                    const uint16_t cycle = count + 7U;
                    const uint32_t cycleQ8 = static_cast<uint32_t>(cycle) << 8U;
                    const uint32_t headQ8 = static_cast<uint32_t>(
                        (((static_cast<uint64_t>(now) << 8U) * (drop + 1U) / 85U) +
                         (static_cast<uint32_t>(hash8(drop * 71U + sideIndex * 137U)) << 8U)) %
                        cycleQ8);
                    for (uint8_t tail = 0; tail < 4U; ++tail) {
                        const uint32_t tailQ8 = static_cast<uint32_t>(tail) << 8U;
                        if (headQ8 < tailQ8) continue;
                        const uint32_t positionQ8 = headQ8 - tailQ8;
                        if (positionQ8 >= (static_cast<uint32_t>(count) << 8U)) continue;
                        const uint8_t value = static_cast<uint8_t>(235U - tail * 55U);
                        addSectionSubpixel(section, positionQ8, scaled(filament, value));
                    }
                }
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                if (!coverage) continue;
                const uint8_t shimmer = wave8At(now, 24U, i * 23U);
                const uint8_t value = static_cast<uint8_t>(72U + shimmer * 95U / 255U);
                setSection(LedSection::Center, i, scaled(filament,
                    static_cast<uint8_t>(static_cast<uint16_t>(coverage) * value / 255U)));
            }
            if (lit) setSection(LedSection::Center, lit - 1U, filament);
            break;
        }

        case PrintAnimation::Orbit: {
            const uint16_t period = max<uint16_t>(38U, static_cast<uint16_t>(92U - progress / 2U));
            const uint32_t firstQ8 = loopingPixelPositionQ8(now, period, hw::OuterCount);
            const uint32_t secondQ8 = (firstQ8 +
                (static_cast<uint32_t>(hw::OuterCount / 2U) << 8U)) %
                (static_cast<uint32_t>(hw::OuterCount) << 8U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t d1Q8 = circularDistanceQ8(firstQ8, path, hw::OuterCount);
                const uint32_t d2Q8 = circularDistanceQ8(secondQ8, path, hw::OuterCount);
                const uint32_t distanceQ8 = min<uint32_t>(d1Q8, d2Q8);
                const uint8_t value = distanceQ8 > (3U << 8U) ? 18U
                    : q8Falloff(255U, 63U, distanceQ8);
                const RgbwColor color = distanceQ8 < 128U
                    ? decorativeHsv(LedCategory::Print,
                        static_cast<uint8_t>(path * 9U + now / 18U), 245U, value)
                    : scaled(filament, value);
                setOuterVisualPathPixel(path, color);
            }
            break;
        }

        case PrintAnimation::Laser: {
            fillFilamentSides();
            uint8_t filamentHue = 0U;
            const bool chromatic = rgbHue(filament, filamentHue);
            const bool redFilament = chromatic && (filamentHue <= 18U || filamentHue >= 238U);
            const RgbwColor laser = redFilament ? RgbwColor(0, 255, 40) : RgbwColor(255, 0, 0);
            const uint16_t span = max<uint16_t>(1U, lit);
            const uint32_t headQ8 = pingPongPixelPositionQ8(now, 34U, span);
            const uint16_t tip = lit ? lit - 1U : 0U;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                uint8_t value = static_cast<uint8_t>(progressCoverage(progress, hw::CenterCount, i) * 18U / 255U);
                const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                const uint32_t headDistanceQ8 = pixelQ8 > headQ8
                    ? pixelQ8 - headQ8 : headQ8 - pixelQ8;
                if (lit && i < lit && headDistanceQ8 <= (3U << 8U)) {
                    value = max<uint8_t>(value, q8Falloff(255U, 53U, headDistanceQ8));
                }
                const uint16_t tipDistance = i > tip ? i - tip : tip - i;
                if (lit && tipDistance <= 1U) value = max<uint8_t>(value, tipDistance ? 95U : 255U);
                if (value) setSection(LedSection::Center, i, scaled(laser, value));
            }
            break;
        }

        case PrintAnimation::Wave: {
            const uint8_t sidePulse = static_cast<uint8_t>(60U + wave8At(now, 20U) / 2U);
            fillFilamentSides(sidePulse);
            const RgbwColor opposite = complementary(filament);
            const bool rainbowFallback = opposite.r == 0U && opposite.g == 0U && opposite.b == 0U;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                if (!coverage) continue;
                const uint8_t waveA = wave8At(now, 18U, i * 26U);
                const uint8_t waveB = wave8At(now, 29U, i * 13U + 85U);
                const uint8_t crest = static_cast<uint8_t>((static_cast<uint16_t>(waveA) * 3U + waveB) / 4U);
                const uint8_t value = static_cast<uint8_t>(24U + static_cast<uint16_t>(crest) * 231U / 255U);
                const RgbwColor color = rainbowFallback
                    ? decorativeHsv(LedCategory::Print, static_cast<uint8_t>(now / 20U + i * 10U), 255U, value)
                    : scaled(opposite, value);
                setSection(LedSection::Center, i, scaled(color, coverage));
            }
            break;
        }

        case PrintAnimation::Thermal: {
            float temperature = isnan(context.chamberTempC) ? 40.0f : context.chamberTempC;
            if (temperature < 0.0f) temperature = 0.0f;
            if (temperature > 80.0f) temperature = 80.0f;
            const uint8_t redAmount = temperature <= 20.0f ? 0U : temperature >= 60.0f ? 255U
                : static_cast<uint8_t>((temperature - 20.0f) * 255.0f / 40.0f);
            uint8_t thermalValue = static_cast<uint8_t>(155.0f + fabsf(temperature - 40.0f) * 65.0f / 40.0f);
            if (temperature < 20.0f || temperature > 60.0f) {
                const float edge = temperature < 20.0f ? 20.0f - temperature : temperature - 60.0f;
                const uint16_t period = max<uint16_t>(460U, static_cast<uint16_t>(1700.0f - edge * 62.0f));
                const uint8_t breath = wave8At(now, max<uint16_t>(2U, period / 256U));
                thermalValue = static_cast<uint8_t>(static_cast<uint16_t>(thermalValue) *
                    (145U + static_cast<uint16_t>(breath) * 110U / 255U) / 255U);
            }
            auto thermalPixel = [&](LedSection section, uint16_t i, uint16_t count) {
                const uint8_t position = static_cast<uint8_t>(i * 255U / (count - 1U));
                const int16_t threshold = 255 - redAmount;
                int16_t mix = (static_cast<int16_t>(position) - (threshold - 58)) * 255 / 116;
                mix = max<int16_t>(0, min<int16_t>(255, mix));
                const uint8_t red = static_cast<uint8_t>(mix);
                const uint8_t blue = static_cast<uint8_t>(255U - red);
                const uint8_t green = static_cast<uint8_t>(
                    static_cast<uint16_t>(min<uint8_t>(red, blue)) * 45U / 128U);
                setSection(section, i, scaled(RgbwColor(red, green, blue), thermalValue));
            };
            for (uint16_t i = 0; i < hw::LeftCount; ++i) thermalPixel(LedSection::Left, i, hw::LeftCount);
            for (uint16_t i = 0; i < hw::RightCount; ++i) thermalPixel(LedSection::Right, i, hw::RightCount);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                setSection(LedSection::Center, i,
                           scaled(filament, progressCoverage(progress, hw::CenterCount, i)));
            }
            break;
        }

        case PrintAnimation::Stripes: {
            fillFilamentSides();
            uint8_t baseHue = 18U;
            const bool filamentHasHue = rgbHue(filament, baseHue);
            RgbwColor colors[4] = {
                filamentHasHue ? filament : decorativeHsv(LedCategory::Print, 18U, 240U, 255U),
                decorativeHsv(LedCategory::Print, static_cast<uint8_t>(baseHue + 53U), 235U, 255U),
                decorativeHsv(LedCategory::Print, static_cast<uint8_t>(baseHue + 117U), 235U, 255U),
                decorativeHsv(LedCategory::Print, static_cast<uint8_t>(baseHue + 181U), 235U, 255U),
            };
            const uint32_t shift = now / 95U;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                if (!coverage) continue;
                const uint8_t colorIndex = static_cast<uint8_t>((i + shift) % 4U);
                const uint8_t shimmer = wave8At(now, 13U, i * 31U + colorIndex * 47U);
                const uint8_t value = static_cast<uint8_t>(90U + static_cast<uint16_t>(shimmer) * 165U / 255U);
                setSection(LedSection::Center, i, scaled(colors[colorIndex],
                    static_cast<uint8_t>(static_cast<uint16_t>(coverage) * value / 255U)));
            }
            break;
        }

        case PrintAnimation::ProgressPulse: {
            const uint16_t period = max<uint16_t>(200U, static_cast<uint16_t>(800U - progress * 6U));
            const uint8_t pulse = static_cast<uint8_t>(35U + static_cast<uint16_t>(wave8(
                static_cast<uint8_t>(now * 256U / period))) * 180U / 255U);
            fillSection(LedSection::Left, scaled(filament, pulse));
            fillSection(LedSection::Center, scaled(filament, pulse));
            fillSection(LedSection::Right, scaled(filament, pulse));
            const uint16_t marker = static_cast<uint16_t>((progress * (hw::CenterCount - 1U) + 50U) / 100U);
            for (int8_t offset = -1; offset <= 1; ++offset) {
                const int16_t position = static_cast<int16_t>(marker) + offset;
                if (position >= 0 && position < static_cast<int16_t>(hw::CenterCount)) {
                    setSection(LedSection::Center, static_cast<uint16_t>(position), filament);
                }
            }
            break;
        }

        case PrintAnimation::Comet: {
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 30U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t trailQ8 = trailingDistanceQ8(headQ8, path, hw::OuterCount);
                if (trailQ8 > (9U << 8U)) continue;
                setOuterVisualPathPixel(path, scaled(filament, q8Falloff(255U, 25U, trailQ8)));
            }
            break;
        }

        case PrintAnimation::ActiveSection: {
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                setSection(LedSection::Center, i,
                           scaled(filament, progressCoverage(progress, hw::CenterCount, i)));
            }
            const uint8_t density = static_cast<uint8_t>(18U + static_cast<uint16_t>(progress) * 150U / 100U);
            const uint16_t tempo = max<uint16_t>(45U, static_cast<uint16_t>(190U - progress * 130U / 100U));
            const uint32_t tick = now / tempo;
            constexpr LedSection Sides[2] = {LedSection::Left, LedSection::Right};
            for (LedSection section : Sides) {
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t seed = hash8(i * 97U + static_cast<uint8_t>(section) * 701U + tick * 41U);
                    if (seed >= density) continue;
                    const uint8_t hue = hash8(i * 53U + tick * 23U + 7U);
                    const uint8_t value = static_cast<uint8_t>(80U + hash8(i * 31U + tick * 13U) * 150U / 255U);
                    setSection(section, i, decorativeHsv(LedCategory::Print, hue, 255U, value));
                }
            }
            break;
        }

        case PrintAnimation::Running: {
            fillFilamentSides();
            const uint16_t completed = static_cast<uint16_t>(
                (static_cast<uint32_t>(progress) * hw::CenterCount + 99U) / 100U);
            if (!completed) break;

            const uint32_t headQ8 = loopingPixelPositionQ8(now, 60U, completed);
            for (uint16_t i = 0; i < completed; ++i) {
                const uint32_t trailQ8 = trailingDistanceQ8(headQ8, i, completed);
                const uint8_t value = trailQ8 < 256U
                    ? static_cast<uint8_t>(255U - (trailQ8 * 105U >> 8U))
                    : trailQ8 < 512U
                        ? static_cast<uint8_t>(150U - ((trailQ8 - 256U) * 80U >> 8U))
                        : trailQ8 < 768U
                            ? static_cast<uint8_t>(70U - ((trailQ8 - 512U) * 54U >> 8U))
                            : 16U;
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                setSection(LedSection::Center, i,
                           scaled(filament, static_cast<uint8_t>(static_cast<uint16_t>(value) * coverage / 255U)));
            }
            break;
        }

        case PrintAnimation::Breathe: {
            const uint8_t value = static_cast<uint8_t>(60U + wave8At(now, 32U) * 195U / 255U);
            fillSection(LedSection::Left, scaled(filament, value));
            fillSection(LedSection::Center, scaled(filament, value));
            fillSection(LedSection::Right, scaled(filament, value));
            break;
        }

        case PrintAnimation::ProgressBar:
        case PrintAnimation::Count:
        default: {
            fillFilamentSides();
            const RgbwColor opposite = complementary(filament);
            const bool rainbowFallback = opposite.r == 0U && opposite.g == 0U && opposite.b == 0U;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                if (!coverage) continue;
                const RgbwColor color = rainbowFallback
                    ? decorativeHsv(LedCategory::Print, static_cast<uint8_t>(i * 13U + now / 20U), 255U, 230U)
                    : opposite;
                setSection(LedSection::Center, i, scaled(color, coverage));
            }
            break;
        }
    }
}

void LedService::renderPause(uint8_t animation, const LedAnimationContext& context) {
    const uint32_t now = context.nowMs;
    const uint8_t progress = min<uint8_t>(context.progress, 100U);
    const RgbwColor rawFilament = fromRgb(context.filamentRgb);
    const uint8_t filamentMaximum = max(rawFilament.r, max(rawFilament.g, rawFilament.b));
    const RgbwColor filament = filamentMaximum < 12U
        ? decorativeHsv(LedCategory::Pause, static_cast<uint8_t>(now / 24U), 245U, 235U)
        : rawFilament;
    const uint16_t marker = min<uint16_t>(hw::CenterCount - 1U,
        static_cast<uint16_t>(progress) * (hw::CenterCount - 1U) / 100U);
    const uint16_t lit = static_cast<uint16_t>((progress * hw::CenterCount + 99U) / 100U);
    const RgbwColor amber = decorativeHsv(LedCategory::Pause, 24U, 255U, 255U);
    const RgbwColor cool = decorativeHsv(LedCategory::Pause, 145U, 235U, 255U);

    auto frozenProgress = [&](const RgbwColor& color, uint8_t filledValue,
                              uint8_t emptyValue, uint8_t markerValue) {
        for (uint16_t i = 0; i < hw::CenterCount; ++i) {
            const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
            uint8_t value = coverage
                ? static_cast<uint8_t>(static_cast<uint16_t>(coverage) * filledValue / 255U)
                : emptyValue;
            const uint16_t distance = i > marker ? i - marker : marker - i;
            if (distance == 0U) value = markerValue;
            else if (distance == 1U) value = max<uint8_t>(value, markerValue / 3U);
            setSection(LedSection::Center, i, scaled(color, value));
        }
    };
    auto sectionMeter = [&](LedSection section, uint8_t percent, const RgbwColor& color,
                            bool reverse = false) {
        const uint16_t count = sectionCount(section);
        for (uint16_t i = 0; i < count; ++i) {
            const uint16_t meterIndex = reverse ? count - 1U - i : i;
            const uint8_t coverage = progressCoverage(percent, count, meterIndex);
            setSection(section, i, scaled(color, coverage ? coverage : 5U));
        }
    };

    switch (static_cast<PauseAnimation>(animation)) {
        case PauseAnimation::Amber: {
            const uint8_t breath = static_cast<uint8_t>(52U + wave8At(now, 34U) * 118U / 255U);
            fillSection(LedSection::Left, scaled(amber, breath));
            fillSection(LedSection::Right, scaled(amber, breath));
            frozenProgress(amber, static_cast<uint8_t>(34U + breath / 3U), 5U,
                           static_cast<uint8_t>(145U + breath / 3U));
            break;
        }
        case PauseAnimation::Hazard: {
            const uint32_t cycle = now % 1800U;
            const bool firstFlash = cycle < 120U;
            const bool secondFlash = cycle >= 230U && cycle < 350U;
            const bool leftActive = cycle < 900U;
            const uint8_t activeValue = (firstFlash || secondFlash) ? 235U : 24U;
            fillSection(LedSection::Left, scaled(amber, leftActive ? activeValue : 12U));
            fillSection(LedSection::Right, scaled(amber, leftActive ? 12U : activeValue));
            frozenProgress(amber, 42U, 4U, (firstFlash || secondFlash) ? 210U : 100U);
            break;
        }
        case PauseAnimation::Freeze: {
            const uint8_t frostBreath = static_cast<uint8_t>(42U + wave8At(now, 62U) / 5U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t crystal = hash8(i * 89U + sectionIndex * 977U + now / 620U);
                    uint8_t value = frostBreath;
                    if (crystal > 238U) value = static_cast<uint8_t>(170U + (crystal - 238U) * 5U);
                    if (section == LedSection::Center && i >= lit) value /= 5U;
                    setSection(section, i, scaled(cool, value));
                }
            }
            setSection(LedSection::Center, marker, scaled(RgbwColor(220U, 245U, 255U), 205U));
            break;
        }
        case PauseAnimation::Radar: {
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 78U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t distanceQ8 = trailingDistanceQ8(headQ8, path, hw::OuterCount);
                uint8_t value = 6U;
                if (distanceQ8 < (9U << 8U)) {
                    value = q8Falloff(220U, 23U, distanceQ8);
                } else if ((path + now / 420U) % 11U == 0U) {
                    value = 24U;
                }
                setOuterVisualPathPixel(path, scaled(amber, value));
            }
            setSection(LedSection::Center, marker, scaled(filament, 220U));
            break;
        }
        case PauseAnimation::Heartbeat: {
            const uint32_t beat = now % 1900U;
            uint8_t strength = 18U;
            if (beat < 95U) strength = static_cast<uint8_t>(90U + beat * 165U / 95U);
            else if (beat < 190U) strength = static_cast<uint8_t>(255U - (beat - 95U) * 225U / 95U);
            else if (beat >= 280U && beat < 370U) strength = static_cast<uint8_t>(70U + (beat - 280U) * 160U / 90U);
            else if (beat >= 370U && beat < 500U) strength = static_cast<uint8_t>(230U - (beat - 370U) * 212U / 130U);
            fillSection(LedSection::Left, scaled(amber, strength));
            fillSection(LedSection::Right, scaled(amber, strength));
            frozenProgress(filament, 42U, 3U, max<uint8_t>(100U, strength));
            break;
        }
        case PauseAnimation::ProgressBar: {
            const uint8_t boundaryPulse = static_cast<uint8_t>(145U + wave8At(now, 25U) / 3U);
            fillSection(LedSection::Left, scaled(filament, 72U));
            fillSection(LedSection::Right, scaled(filament, 72U));
            frozenProgress(amber, 118U, 4U, boundaryPulse);
            break;
        }
        case PauseAnimation::Crossfade: {
            const uint8_t amount = wave8At(now, 47U);
            const RgbwColor mixed = blend(amber, cool, amount);
            fillSection(LedSection::Left, scaled(mixed, 100U));
            fillSection(LedSection::Right, scaled(blend(cool, amber, amount), 100U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t localAmount = static_cast<uint8_t>(amount + i * 255U / hw::CenterCount);
                const RgbwColor color = blend(amber, cool, wave8(localAmount));
                const uint16_t distance = i > marker ? i - marker : marker - i;
                setSection(LedSection::Center, i,
                           scaled(color, distance == 0U ? 205U : (i < lit ? 58U : 8U)));
            }
            break;
        }
        case PauseAnimation::Phase: {
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint8_t value = static_cast<uint8_t>(20U +
                    wave8At(now, 31U, sectionIndex * 85U) * 155U / 255U);
                fillSection(section, scaled(amber, value));
            }
            setSection(LedSection::Center, marker, scaled(filament, 230U));
            break;
        }
        case PauseAnimation::YellowWhite: {
            const uint8_t amount = wave8At(now, 43U);
            const RgbwColor warmWhite(235U, 225U, 190U);
            const RgbwColor color = blend(amber, warmWhite, amount);
            const uint8_t value = static_cast<uint8_t>(75U + wave8At(now, 61U) / 3U);
            fillSection(LedSection::Left, scaled(color, value));
            fillSection(LedSection::Right, scaled(color, value));
            frozenProgress(color, 90U, 5U, 205U);
            break;
        }
        case PauseAnimation::WatchfulEyes: {
            const uint32_t cycle = now % 5600U;
            int32_t glanceQ8 = 0;
            if (cycle >= 1100U && cycle < 1900U) {
                glanceQ8 = static_cast<int32_t>((cycle - 1100U) * (4U << 8U) / 800U);
            } else if (cycle >= 1900U && cycle < 2700U) {
                glanceQ8 = (4 << 8U) -
                    static_cast<int32_t>((cycle - 1900U) * (4U << 8U) / 800U);
            } else if (cycle >= 3300U && cycle < 4100U) {
                glanceQ8 = -static_cast<int32_t>((cycle - 3300U) * (4U << 8U) / 800U);
            } else if (cycle >= 4100U && cycle < 4900U) {
                glanceQ8 = -(4 << 8U) +
                    static_cast<int32_t>((cycle - 4100U) * (4U << 8U) / 800U);
            }
            const int32_t eyeQ8 = max<int32_t>(1 << 8U,
                min<int32_t>((hw::LeftCount - 2U) << 8U,
                    (static_cast<int32_t>(hw::LeftCount / 2U) << 8U) + glanceQ8));
            fillSection(LedSection::Left, scaled(amber, 10U));
            fillSection(LedSection::Right, scaled(amber, 10U));
            for (int8_t offset = -1; offset <= 1; ++offset) {
                const uint8_t value = offset == 0 ? 225U : 58U;
                const uint32_t positionQ8 = static_cast<uint32_t>(
                    eyeQ8 + static_cast<int32_t>(offset) * 256);
                addSectionSubpixel(LedSection::Left, positionQ8, scaled(amber, value));
                addSectionSubpixel(LedSection::Right, positionQ8, scaled(amber, value));
            }
            frozenProgress(filament, 24U, 2U, 85U);
            break;
        }
        case PauseAnimation::AmberStrobe: {
            const uint32_t cycle = now % 2400U;
            const bool flash = cycle < 65U || (cycle >= 120U && cycle < 185U) ||
                               (cycle >= 240U && cycle < 305U);
            const uint16_t origin = hw::OuterCount / 2U;
            const uint32_t radiusQ8 = min<uint32_t>(hw::OuterCount << 8U,
                static_cast<uint32_t>(static_cast<uint64_t>(cycle) *
                    (hw::OuterCount << 8U) / 620U));
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t distanceQ8 = static_cast<uint32_t>(
                    path > origin ? path - origin : origin - path) << 8U;
                uint8_t value = 4U;
                if (flash && distanceQ8 <= radiusQ8 && radiusQ8 - distanceQ8 < (5U << 8U)) {
                    value = q8Falloff(235U, 42U, radiusQ8 - distanceQ8);
                }
                setOuterVisualPathPixel(path, scaled(amber, value));
            }
            setSection(LedSection::Center, marker, scaled(amber, flash ? 255U : 54U));
            break;
        }
        case PauseAnimation::Zigzag: {
            const uint8_t step = static_cast<uint8_t>((now / 210U) % 6U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const bool high = ((i + sectionIndex * 2U + step) % 6U) < 2U;
                    const bool reverse = (sectionIndex & 1U) != 0U;
                    const uint16_t logical = reverse ? count - 1U - i : i;
                    setSection(section, logical, scaled(amber, high ? 175U : 12U));
                }
            }
            setSection(LedSection::Center, marker, scaled(filament, 225U));
            break;
        }
        case PauseAnimation::Neon: {
            const uint32_t cycle = now % 5200U;
            const uint8_t warmValue = cycle < 130U || (cycle >= 210U && cycle < 280U)
                ? 230U : static_cast<uint8_t>(74U + wave8At(now, 55U) / 8U);
            const RgbwColor magenta = decorativeHsv(LedCategory::Pause, 224U, 255U, 255U);
            const RgbwColor cyan = decorativeHsv(LedCategory::Pause, 132U, 255U, 255U);
            fillSection(LedSection::Left, scaled(magenta, warmValue));
            fillSection(LedSection::Right, scaled(cyan, warmValue));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const bool tube = ((i + 1U) % 4U) < 2U;
                const RgbwColor color = tube ? magenta : cyan;
                const uint8_t value = i < lit ? warmValue : 10U;
                setSection(LedSection::Center, i, scaled(color, value));
            }
            setSection(LedSection::Center, marker, scaled(amber, 245U));
            break;
        }
        case PauseAnimation::Hourglass: {
            const uint32_t cycle = now % 6000U;
            const uint8_t phase = static_cast<uint8_t>(cycle * 255U / 6000U);
            const uint16_t grains = static_cast<uint16_t>((255U - phase) * hw::LeftCount / 255U);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t leftValue = i >= hw::LeftCount - grains ? 150U : 7U;
                const uint8_t rightValue = i < hw::RightCount - grains ? 150U : 7U;
                setSection(LedSection::Left, i, scaled(amber, leftValue));
                setSection(LedSection::Right, i, scaled(amber, rightValue));
            }
            frozenProgress(filament, 44U, 2U, 145U);
            addSectionSubpixel(
                LedSection::Center,
                loopingPixelPositionQ8(cycle, 95U, hw::CenterCount),
                scaled(amber, 210U), true);
            break;
        }
        case PauseAnimation::AmberWave: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t first = wave8At(now, 29U, - path * 17U);
                const uint8_t second = wave8At(now, 47U, path * 9U);
                const uint8_t value = static_cast<uint8_t>(8U +
                    static_cast<uint16_t>(first) * first / 640U + second / 9U);
                setOuterVisualPathPixel(path, scaled(amber, value));
            }
            setSection(LedSection::Center, marker, scaled(filament, 180U));
            break;
        }
        case PauseAnimation::Bounce: {
            const uint32_t headQ8 = pingPongPixelPositionQ8(
                now, static_cast<uint16_t>(1600U / (hw::OuterCount - 1U)), hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t pathQ8 = static_cast<uint32_t>(path) << 8U;
                const uint32_t distanceQ8 = pathQ8 > headQ8
                    ? pathQ8 - headQ8 : headQ8 - pathQ8;
                if (distanceQ8 > (4U << 8U)) continue;
                setOuterVisualPathPixel(path, scaled(cool, q8Falloff(230U, 47U, distanceQ8)));
            }
            frozenProgress(amber, 30U, 2U, 150U);
            break;
        }
        case PauseAnimation::SlowComet: {
            const uint32_t cycleQ8 = static_cast<uint32_t>(hw::OuterCount) << 8U;
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 135U, hw::OuterCount);
            for (uint8_t tail = 0; tail < 14U; ++tail) {
                const uint32_t pathQ8 =
                    (headQ8 + cycleQ8 - (static_cast<uint32_t>(tail) << 8U)) % cycleQ8;
                const uint8_t value = static_cast<uint8_t>(220U - tail * 15U);
                addOuterVisualPathSubpixel(pathQ8, scaled(filament, value));
            }
            frozenProgress(amber, 24U, 2U, 125U);
            break;
        }
        case PauseAnimation::Spinner: {
            const uint32_t cycleQ8 = static_cast<uint32_t>(hw::OuterCount) << 8U;
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 52U, hw::OuterCount);
            const uint32_t oppositeQ8 =
                (headQ8 + (static_cast<uint32_t>(hw::OuterCount / 2U) << 8U)) % cycleQ8;
            for (uint8_t tail = 0; tail < 7U; ++tail) {
                const uint8_t value = static_cast<uint8_t>(220U - tail * 31U);
                const uint32_t tailQ8 = static_cast<uint32_t>(tail) << 8U;
                addOuterVisualPathSubpixel(
                    (headQ8 + cycleQ8 - tailQ8) % cycleQ8, scaled(amber, value));
                addOuterVisualPathSubpixel(
                    (oppositeQ8 + tailQ8) % cycleQ8, scaled(cool, value));
            }
            setSection(LedSection::Center, marker, scaled(filament, 150U));
            break;
        }
        case PauseAnimation::MorseWait: {
            static constexpr uint8_t Pattern[] = {
                1U, 3U, 3U, 0U, 1U, 3U, 0U, 1U, 1U, 0U, 3U,
            };
            const uint16_t tick = static_cast<uint16_t>((now / 170U) % 38U);
            uint16_t cursor = 0U;
            int8_t active = -1;
            for (uint8_t symbol = 0; symbol < sizeof(Pattern); ++symbol) {
                const uint8_t units = Pattern[symbol] ? Pattern[symbol] : 2U;
                if (Pattern[symbol] && tick >= cursor && tick < cursor + units) active = symbol;
                cursor += units + (Pattern[symbol] ? 1U : 0U);
            }
            fillSection(LedSection::Left, scaled(amber, active >= 0 ? 105U : 12U));
            fillSection(LedSection::Right, scaled(amber, active >= 0 ? 105U : 12U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t symbol = static_cast<uint8_t>(i * sizeof(Pattern) / hw::CenterCount);
                uint8_t value = 4U;
                if (Pattern[symbol] == 0U) value = 0U;
                else if (active == symbol) value = 225U;
                else value = Pattern[symbol] == 3U ? 55U : 28U;
                setSection(LedSection::Center, i, scaled(amber, value));
            }
            break;
        }
        case PauseAnimation::BlueBreathe: {
            const uint8_t breath = wave8At(now, 54U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint16_t edgeDistance = min<uint16_t>(i, count - 1U - i);
                    const uint8_t local = wave8At(now, 54U, edgeDistance * 15U);
                    const uint8_t value = static_cast<uint8_t>(12U +
                        static_cast<uint16_t>(breath + local) * 72U / 510U);
                    setSection(section, i, scaled(cool, value));
                }
            }
            setSection(LedSection::Center, marker, scaled(filament, 145U));
            break;
        }
        case PauseAnimation::SoftHold: {
            const uint8_t breath = static_cast<uint8_t>(36U + wave8At(now, 73U) / 7U);
            fillSection(LedSection::Left, scaled(filament, breath));
            fillSection(LedSection::Right, scaled(filament, breath));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t distance = i > marker ? i - marker : marker - i;
                const uint8_t value = distance < 5U
                    ? static_cast<uint8_t>(95U - distance * 17U + wave8At(now, 67U, distance * 23U) / 10U)
                    : (i < lit ? 20U : 3U);
                setSection(LedSection::Center, i, scaled(amber, value));
            }
            break;
        }
        case PauseAnimation::AmberTheater: {
            const uint8_t step = static_cast<uint8_t>((now / 145U) % 6U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint16_t inward = i <= (count - 1U) / 2U ? i : count - 1U - i;
                    const bool lamp = ((inward + step) % 6U) < 2U;
                    setSection(section, i, scaled(amber, lamp ? 190U : 8U));
                }
            }
            setSection(LedSection::Center, marker, scaled(filament, 230U));
            break;
        }
        case PauseAnimation::BreathingDots: {
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    uint8_t value = 2U;
                    if ((i + sectionIndex) % 4U == 0U) {
                        value = static_cast<uint8_t>(20U + wave8At(now, 49U, i * 29U + sectionIndex * 61U) / 2U);
                    }
                    setSection(section, i, scaled(amber, value));
                }
            }
            setSection(LedSection::Center, marker, scaled(filament, 145U));
            break;
        }
        case PauseAnimation::WaitingRipple: {
            const uint16_t origin = static_cast<uint16_t>(hw::LeftCount + marker);
            const uint32_t radiusQ8 = loopingPixelPositionQ8(
                now, 92U, static_cast<uint16_t>(hw::OuterCount / 2U + 7U));
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t direct = path > origin ? path - origin : origin - path;
                const uint16_t distance = min<uint16_t>(direct, hw::OuterCount - direct);
                const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                const uint32_t deltaQ8 = distanceQ8 > radiusQ8
                    ? distanceQ8 - radiusQ8 : radiusQ8 - distanceQ8;
                const uint8_t value = deltaQ8 < (4U << 8U)
                    ? q8Falloff(185U, 43U, deltaQ8) : 4U;
                setOuterVisualPathPixel(path, scaled(amber, value));
            }
            setSection(LedSection::Center, marker, scaled(filament, 210U));
            break;
        }
        case PauseAnimation::ParkingLights: {
            const uint32_t cycle = now % 3000U;
            const uint8_t signal = cycle < 110U || (cycle >= 230U && cycle < 340U) ? 225U : 48U;
            fillSection(LedSection::Left, scaled(amber, 8U));
            fillSection(LedSection::Right, scaled(amber, 8U));
            setSection(LedSection::Left, 0U, scaled(amber, signal));
            setSection(LedSection::Left, hw::LeftCount - 1U, scaled(amber, signal));
            setSection(LedSection::Right, 0U, scaled(amber, signal));
            setSection(LedSection::Right, hw::RightCount - 1U, scaled(amber, signal));
            frozenProgress(filament, 35U, 2U, 115U);
            break;
        }
        case PauseAnimation::DimSparks: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t seed = hash8(path * 127U + now / 125U);
                uint8_t value = 3U;
                if (seed > 244U) value = static_cast<uint8_t>(45U + (seed - 244U) * 10U);
                setOuterVisualPathPixel(path, scaled(amber, value));
            }
            setSection(LedSection::Center, marker, scaled(filament, 115U));
            break;
        }
        case PauseAnimation::SlowScan: {
            const uint32_t scanQ8 = pingPongPixelPositionQ8(
                now, static_cast<uint16_t>(3100U / (hw::CenterCount - 1U)),
                hw::CenterCount);
            fillSection(LedSection::Left, scaled(filament, 32U));
            fillSection(LedSection::Right, scaled(filament, 32U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                const uint32_t distanceQ8 = pixelQ8 > scanQ8
                    ? pixelQ8 - scanQ8 : scanQ8 - pixelQ8;
                uint8_t value = i < lit ? 26U : 3U;
                if (distanceQ8 < (5U << 8U)) value = q8Falloff(195U, 38U, distanceQ8);
                setSection(LedSection::Center, i, scaled(cool, value));
            }
            setSection(LedSection::Center, marker, scaled(amber, 150U));
            break;
        }
        case PauseAnimation::FrozenGold: {
            const RgbwColor gold = decorativeHsv(LedCategory::Pause, 31U, 220U, 255U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t facet = hash8(i * 73U + sectionIndex * 113U);
                    const uint8_t value = static_cast<uint8_t>(18U + facet / 5U);
                    setSection(section, i, scaled(gold, value));
                }
            }
            setSection(LedSection::Center, marker, scaled(RgbwColor(255U, 238U, 170U), 205U));
            break;
        }
        case PauseAnimation::ClockTick: {
            const uint16_t second = static_cast<uint16_t>((now / 1000U) % hw::CenterCount);
            const uint8_t tickPulse = static_cast<uint8_t>(255U - min<uint32_t>(220U, (now % 1000U) * 220U / 1000U));
            fillSection(LedSection::Left, scaled(amber, 10U));
            fillSection(LedSection::Right, scaled(amber, 10U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const bool quarter = i % 5U == 0U;
                const uint8_t value = i == second ? tickPulse : (quarter ? 36U : 4U);
                setSection(LedSection::Center, i, scaled(amber, value));
            }
            setSection(LedSection::Left, progress / 10U, scaled(filament, 120U));
            setSection(LedSection::Right, progress / 10U, scaled(filament, 120U));
            break;
        }
        case PauseAnimation::CalmOrbit: {
            const uint32_t cycleQ8 = static_cast<uint32_t>(hw::OuterCount) << 8U;
            const uint32_t firstQ8 = loopingPixelPositionQ8(now, 105U, hw::OuterCount);
            const uint32_t secondQ8 = (firstQ8 +
                (static_cast<uint32_t>(hw::OuterCount / 2U) << 8U)) % cycleQ8;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t distanceAQ8 = circularDistanceQ8(firstQ8, path, hw::OuterCount);
                const uint32_t distanceBQ8 = circularDistanceQ8(secondQ8, path, hw::OuterCount);
                const uint8_t valueA = distanceAQ8 < (4U << 8U)
                    ? q8Falloff(135U, 31U, distanceAQ8) : 0U;
                const uint8_t valueB = distanceBQ8 < (4U << 8U)
                    ? q8Falloff(120U, 27U, distanceBQ8) : 0U;
                const RgbwColor color = blend(scaled(amber, valueA), scaled(cool, valueB), 128U);
                setOuterVisualPathPixel(path, color);
            }
            setSection(LedSection::Center, marker, scaled(filament, 105U));
            break;
        }
        case PauseAnimation::HoldingPattern: {
            frozenProgress(amber, 72U, 3U, 175U);
            const uint32_t sidePositionQ8 = pingPongPixelPositionQ8(
                now, 155U, hw::LeftCount);
            fillSection(LedSection::Left, scaled(filament, 12U));
            fillSection(LedSection::Right, scaled(filament, 12U));
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                const uint32_t distanceQ8 = pixelQ8 > sidePositionQ8
                    ? pixelQ8 - sidePositionQ8 : sidePositionQ8 - pixelQ8;
                if (distanceQ8 > (2U << 8U)) continue;
                const uint8_t value = q8Falloff(170U, 58U, distanceQ8);
                setSection(LedSection::Left, i, scaled(amber, value));
                setSection(LedSection::Right, hw::RightCount - 1U - i, scaled(amber, value));
            }
            break;
        }
        case PauseAnimation::BreathingAmber: {
            const uint8_t breath = static_cast<uint8_t>(26U + wave8At(now, 48U) * 144U / 255U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t local = wave8At(now, 48U, i * 6U);
                    const uint8_t value = static_cast<uint8_t>(breath * (190U + local / 4U) / 255U);
                    setSection(section, i, scaled(amber, value));
                }
            }
            setSection(LedSection::Center, marker, scaled(filament, max<uint8_t>(115U, breath)));
            break;
        }
        case PauseAnimation::ResumeGate: {
            const uint8_t opening = wave8At(now, 42U);
            const uint16_t center = hw::OuterCount / 2U;
            const uint32_t spanQ8 = static_cast<uint32_t>(opening) *
                (hw::OuterCount / 2U << 8U) / 255U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                const uint32_t edgeDistanceQ8 = distanceQ8 > spanQ8
                    ? distanceQ8 - spanQ8 : spanQ8 - distanceQ8;
                const uint8_t value = edgeDistanceQ8 < (5U << 8U)
                    ? q8Falloff(205U, 38U, edgeDistanceQ8)
                    : (distanceQ8 < spanQ8 ? 20U : 3U);
                setOuterVisualPathPixel(path, scaled(amber, value));
            }
            setSection(LedSection::Center, marker, scaled(filament, 200U));
            break;
        }
        case PauseAnimation::TempKeepalive: {
            const uint8_t toolPercent = temperaturePercent(context.activeToolTempC, 20.0f, 300.0f, 68U);
            const uint8_t bedPercent = temperaturePercent(context.bedTempC, 20.0f, 110.0f, 45U);
            const uint8_t chamberPercent = temperaturePercent(context.chamberTempC, 20.0f, 80.0f, 35U);
            sectionMeter(LedSection::Left, toolPercent, temperatureColor(toolPercent));
            sectionMeter(LedSection::Right, chamberPercent, temperatureColor(chamberPercent), true);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t bedCoverage = progressCoverage(bedPercent, hw::CenterCount, i);
                const uint8_t printCoverage = progressCoverage(progress, hw::CenterCount, i);
                RgbwColor color = scaled(temperatureColor(bedPercent), bedCoverage ? 70U : 4U);
                if (printCoverage) color = blend(color, filament, static_cast<uint8_t>(printCoverage * 3U / 5U));
                setSection(LedSection::Center, i, color);
            }
            setSection(LedSection::Center, marker, scaled(amber, 225U));
            break;
        }
        case PauseAnimation::SoftAttention: {
            const uint32_t cycle = now % 5200U;
            uint8_t attention = 20U;
            if (cycle < 650U) attention = static_cast<uint8_t>(20U + wave8(static_cast<uint8_t>(cycle * 255U / 650U)) * 155U / 255U);
            fillSection(LedSection::Left, scaled(amber, attention));
            fillSection(LedSection::Right, scaled(amber, attention));
            frozenProgress(filament, 34U, 2U, static_cast<uint8_t>(80U + attention / 2U));
            break;
        }
        case PauseAnimation::OperatorWait: {
            const uint32_t cycle = now % 2600U;
            const bool prompt = cycle < 650U || (cycle >= 900U && cycle < 1550U);
            fillSection(LedSection::Left, scaled(amber, prompt ? 84U : 16U));
            fillSection(LedSection::Right, scaled(amber, prompt ? 84U : 16U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const bool bracket = i < 3U || i >= hw::CenterCount - 3U;
                const bool progressPixel = i < lit;
                const uint8_t value = bracket ? (prompt ? 205U : 48U) : (progressPixel ? 42U : 3U);
                setSection(LedSection::Center, i, scaled(bracket ? amber : filament, value));
            }
            break;
        }
        case PauseAnimation::FrozenLayer: {
            fillSection(LedSection::Left, scaled(cool, 12U));
            fillSection(LedSection::Right, scaled(cool, 12U));
            for (uint16_t i = 0; i < hw::LeftCount; i += 3U) {
                const uint8_t shimmer = static_cast<uint8_t>(35U + wave8At(now, 82U, i * 21U) / 5U);
                setSection(LedSection::Left, i, scaled(cool, shimmer));
                setSection(LedSection::Right, hw::RightCount - 1U - i, scaled(cool, shimmer));
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                const uint8_t facet = hash8(i * 91U);
                const uint8_t value = coverage
                    ? static_cast<uint8_t>(48U + facet / 8U)
                    : 3U;
                setSection(LedSection::Center, i, scaled(cool, value));
            }
            setSection(LedSection::Center, marker, scaled(RgbwColor(225U, 248U, 255U), 215U));
            break;
        }
        case PauseAnimation::FilamentHold: {
            frozenProgress(filament, 70U, 2U, 205U);
            const uint32_t cycleQ8 = static_cast<uint32_t>(hw::OuterCount) << 8U;
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 125U, hw::OuterCount);
            for (uint8_t tail = 0; tail < 8U; ++tail) {
                const uint32_t pathQ8 =
                    (headQ8 + cycleQ8 - (static_cast<uint32_t>(tail) << 8U)) % cycleQ8;
                addOuterVisualPathSubpixel(
                    pathQ8, scaled(filament, static_cast<uint8_t>(210U - tail * 24U)));
            }
            setSection(LedSection::Center, marker, scaled(amber, 205U));
            break;
        }
        case PauseAnimation::DoNotTouch: {
            const uint32_t cycle = now % 2100U;
            const bool warning = cycle < 115U || (cycle >= 235U && cycle < 350U);
            const RgbwColor warningColor = decorativeHsv(LedCategory::Pause, 5U, 255U, 255U);
            fillSection(LedSection::Left, scaled(warningColor, warning ? 240U : 24U));
            fillSection(LedSection::Right, scaled(warningColor, warning ? 240U : 24U));
            frozenProgress(amber, 50U, 3U, warning ? 230U : 105U);
            break;
        }
        case PauseAnimation::HeatHoldSplit: {
            const uint8_t toolPercent = temperaturePercent(context.activeToolTempC, 20.0f, 300.0f, 68U);
            const uint8_t chamberPercent = temperaturePercent(context.chamberTempC, 20.0f, 80.0f, 35U);
            const RgbwColor toolColor = temperatureColor(toolPercent);
            const RgbwColor chamberColor = temperatureColor(chamberPercent);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t amount = static_cast<uint8_t>(i * 255U / (hw::LeftCount - 1U));
                setSection(LedSection::Left, i, scaled(blend(chamberColor, toolColor, amount), 105U));
                setSection(LedSection::Right, i, scaled(blend(toolColor, chamberColor, amount), 105U));
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t amount = static_cast<uint8_t>(i * 255U / (hw::CenterCount - 1U));
                const RgbwColor heat = blend(chamberColor, toolColor, amount);
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                setSection(LedSection::Center, i, scaled(heat, coverage ? 130U : 24U));
            }
            setSection(LedSection::Center, marker, scaled(filament, 220U));
            break;
        }
        case PauseAnimation::CalmDown: {
            const uint8_t level = static_cast<uint8_t>(33U + wave8At(now, 28U) * 112U / 255U);
            const uint16_t center = hw::OuterCount / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint8_t spatial = distance * 4U < level ? static_cast<uint8_t>(level - distance * 4U) : 5U;
                setOuterVisualPathPixel(path, scaled(amber, spatial));
            }
            setSection(LedSection::Center, marker, scaled(filament, static_cast<uint8_t>(70U + level / 2U)));
            break;
        }
        case PauseAnimation::StillWater: {
            const RgbwColor water = decorativeHsv(LedCategory::Pause, 139U, 210U, 255U);
            const uint16_t origin = static_cast<uint16_t>(hw::LeftCount + marker);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t direct = path > origin ? path - origin : origin - path;
                const uint16_t distance = min<uint16_t>(direct, hw::OuterCount - direct);
                const uint8_t rippleA = wave8AtReverse(now, 61U, distance * 19U);
                const uint8_t rippleB = wave8AtReverse(now, 97U, distance * 11U);
                const uint8_t value = static_cast<uint8_t>(9U + rippleA / 8U + rippleB / 12U);
                setOuterVisualPathPixel(path, scaled(water, value));
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                if (coverage) setSection(LedSection::Center, i, scaled(water, static_cast<uint8_t>(45U + coverage / 5U)));
            }
            setSection(LedSection::Center, marker, scaled(RgbwColor(185U, 240U, 255U), 180U));
            break;
        }
        case PauseAnimation::SoftLantern: {
            const RgbwColor lantern = decorativeHsv(LedCategory::Pause, 21U, 205U, 255U);
            const uint8_t flame = static_cast<uint8_t>(105U + wave8At(now, 59U) / 5U +
                evolvingHash8(now, 180U, 0x51A7U) / 12U);
            const uint16_t center = hw::CenterCount / 2U;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t distance = i > center ? i - center : center - i;
                const uint8_t value = flame > distance * 13U ? static_cast<uint8_t>(flame - distance * 13U) : 4U;
                setSection(LedSection::Center, i, scaled(lantern, value));
            }
            fillSection(LedSection::Left, scaled(lantern, 20U));
            fillSection(LedSection::Right, scaled(lantern, 20U));
            setSection(LedSection::Center, marker, scaled(filament, 150U));
            break;
        }
        case PauseAnimation::HoldOrb: {
            const uint8_t pulse = static_cast<uint8_t>(145U + wave8At(now, 52U) / 4U);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t distance = i > marker ? i - marker : marker - i;
                const uint8_t value = distance < 7U
                    ? static_cast<uint8_t>(pulse > distance * 23U ? pulse - distance * 23U : 0U)
                    : 2U;
                setSection(LedSection::Center, i, scaled(filament, value));
            }
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint16_t edgeDistance = hw::LeftCount - 1U - i;
                const uint8_t value = edgeDistance < 4U ? static_cast<uint8_t>(55U - edgeDistance * 13U) : 3U;
                setSection(LedSection::Left, i, scaled(amber, value));
                setSection(LedSection::Right, hw::RightCount - 1U - i, scaled(amber, value));
            }
            break;
        }
        case PauseAnimation::SuspendedLayer: {
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                const bool layerLine = i % 3U == 0U;
                const uint8_t value = coverage ? (layerLine ? 105U : 34U) : 3U;
                setSection(LedSection::Center, i, scaled(filament, value));
            }
            const uint8_t drift = static_cast<uint8_t>((now / 330U) % 4U);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const bool suspended = (i + drift) % 4U == 0U;
                const uint8_t value = suspended ? 82U : 7U;
                setSection(LedSection::Left, i, scaled(amber, value));
                setSection(LedSection::Right, i, scaled(amber, value));
            }
            setSection(LedSection::Center, marker, scaled(amber, 205U));
            break;
        }
        case PauseAnimation::GentleReminder: {
            const uint8_t second = static_cast<uint8_t>((now / 1000U) % 10U);
            fillSection(LedSection::Left, scaled(amber, 16U));
            fillSection(LedSection::Right, scaled(amber, 16U));
            frozenProgress(filament, 28U, 2U, 90U);
            for (uint8_t dot = 0; dot < 10U; ++dot) {
                const uint16_t position = static_cast<uint16_t>(dot * (hw::CenterCount - 1U) / 9U);
                const uint8_t value = dot <= second ? 130U : 15U;
                setSection(LedSection::Center, position, scaled(amber, value));
            }
            if ((now % 10000U) < 320U) {
                fillSection(LedSection::Left, scaled(amber, 105U));
                fillSection(LedSection::Right, scaled(amber, 105U));
            }
            break;
        }
        case PauseAnimation::BreathGate: {
            const uint8_t breath = wave8At(now, 58U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                const uint32_t gateQ8 = static_cast<uint32_t>(breath) *
                    (count / 2U << 8U) / 255U;
                for (uint16_t i = 0; i < count; ++i) {
                    const uint16_t edge = min<uint16_t>(i, count - 1U - i);
                    const uint32_t edgeQ8 = static_cast<uint32_t>(edge) << 8U;
                    const uint32_t distanceQ8 = edgeQ8 > gateQ8
                        ? edgeQ8 - gateQ8 : gateQ8 - edgeQ8;
                    const uint8_t value = distanceQ8 < (3U << 8U)
                        ? q8Falloff(155U, 46U, distanceQ8) : 5U;
                    setSection(section, i, scaled(amber, value));
                }
            }
            setSection(LedSection::Center, marker, scaled(filament, 180U));
            break;
        }
        case PauseAnimation::WaitingRoom: {
            const uint8_t occupied = static_cast<uint8_t>((now / 900U) % 8U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const bool seat = i % 3U == 1U;
                    const uint8_t seatNumber = static_cast<uint8_t>((i / 3U + sectionIndex * 3U) % 8U);
                    const uint8_t value = !seat ? 2U : (seatNumber == occupied ? 145U : 28U);
                    setSection(section, i, scaled(amber, value));
                }
            }
            setSection(LedSection::Center, marker, scaled(filament, 115U));
            break;
        }
        case PauseAnimation::ToolPark: {
            frozenProgress(amber, 30U, 2U, 110U);
            const bool parkLeft = context.activeTool < 2U;
            const LedSection parkSection = parkLeft ? LedSection::Left : LedSection::Right;
            const LedSection quietSection = parkLeft ? LedSection::Right : LedSection::Left;
            const uint16_t count = sectionCount(parkSection);
            const uint16_t anchor = (context.activeTool & 1U) ? count - 2U : 1U;
            fillSection(quietSection, scaled(filament, 8U));
            fillSection(parkSection, scaled(filament, 14U));
            const uint8_t blink = static_cast<uint8_t>(125U + wave8At(now, 38U) / 2U);
            for (int8_t offset = -1; offset <= 1; ++offset) {
                const int16_t position = static_cast<int16_t>(anchor) + offset;
                if (position < 0 || position >= static_cast<int16_t>(count)) continue;
                setSection(parkSection, static_cast<uint16_t>(position),
                           scaled(filament, offset == 0 ? blink : blink / 3U));
            }
            break;
        }
        case PauseAnimation::ResumeRamp: {
            const uint32_t cycle = now % 4600U;
            const uint8_t ramp = cycle < 3000U
                ? static_cast<uint8_t>(cycle * 255U / 3000U)
                : cycle < 3900U ? 255U
                : static_cast<uint8_t>((4600U - cycle) * 255U / 700U);
            const RgbwColor ready = decorativeHsv(LedCategory::Pause, 92U, 240U, 255U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t threshold = static_cast<uint8_t>(path * 255U / (hw::OuterCount - 1U));
                uint8_t value = 4U;
                if (ramp >= threshold) value = static_cast<uint8_t>(60U + (ramp - threshold) / 2U);
                setOuterVisualPathPixel(path, scaled(ready, value));
            }
            if (cycle >= 3000U && cycle < 3900U) {
                const uint8_t settle = static_cast<uint8_t>(70U + wave8At(now, 46U) / 4U);
                fillSection(LedSection::Left, scaled(ready, settle));
                fillSection(LedSection::Right, scaled(ready, settle));
            }
            setSection(LedSection::Center, marker, scaled(filament, 210U));
            break;
        }
        case PauseAnimation::Count:
        default:
            break;
    }
}

void LedService::renderError(uint8_t animation, const LedAnimationContext& context) {
    const uint32_t now = context.nowMs;
    const RgbwColor red = decorativeHsv(LedCategory::Error, 0U, 255U, 255U);
    const RgbwColor amber = decorativeHsv(LedCategory::Error, 22U, 255U, 255U);
    const RgbwColor blue = decorativeHsv(LedCategory::Error, 166U, 255U, 255U);
    const RgbwColor green = decorativeHsv(LedCategory::Error, 92U, 235U, 255U);
    const bool networkFault = !context.printerOnline || context.printerTelemetryAgeMs > 15000U;
    const bool thermalFault = context.ventFailsafe ||
        (!isnan(context.chamberTempC) && context.chamberTempC > 70.0f) ||
        (!isnan(context.activeToolTempC) && context.activeToolTempC > 295.0f);

    switch (static_cast<ErrorAnimation>(animation)) {
        case ErrorAnimation::Blink: {
            const bool sides = ((now / 330U) & 1U) == 0U;
            fillSection(LedSection::Left, scaled(blue, sides ? 220U : 5U));
            fillSection(LedSection::Right, scaled(blue, sides ? 220U : 5U));
            fillSection(LedSection::Center, scaled(red, sides ? 5U : 235U));
            break;
        }
        case ErrorAnimation::Sos: {
            static constexpr uint16_t Durations[] = {
                150U, 150U, 150U, 150U, 150U, 300U,
                450U, 150U, 450U, 150U, 450U, 300U,
                150U, 150U, 150U, 150U, 150U, 850U,
            };
            uint32_t phase = now % 4800U;
            uint8_t slot = 0U;
            while (slot < sizeof(Durations) / sizeof(Durations[0]) && phase >= Durations[slot]) {
                phase -= Durations[slot++];
            }
            const bool on = slot < sizeof(Durations) / sizeof(Durations[0]) && (slot & 1U) == 0U;
            const uint8_t value = on ? 235U : 3U;
            fillSection(LedSection::Left, scaled(red, value));
            fillSection(LedSection::Center, scaled(red, value));
            fillSection(LedSection::Right, scaled(red, value));
            break;
        }
        case ErrorAnimation::Alarm: {
            const uint32_t cycle = now % 1450U;
            const bool sideFlash = cycle < 80U || (cycle >= 150U && cycle < 230U) ||
                                   (cycle >= 300U && cycle < 380U);
            fillSection(LedSection::Left, scaled(amber, sideFlash ? 245U : 10U));
            fillSection(LedSection::Right, scaled(amber, sideFlash ? 245U : 10U));
            const uint8_t core = static_cast<uint8_t>(70U + wave8At(now, 12U) * 165U / 255U);
            fillSection(LedSection::Center, scaled(red, core));
            break;
        }
        case ErrorAnimation::Critical: {
            const uint32_t cycle = now % 1250U;
            const uint8_t value = cycle < 1040U ? 225U : cycle < 1110U ? 0U : 255U;
            fillSection(LedSection::Left, scaled(red, value));
            fillSection(LedSection::Center, scaled(red, value));
            fillSection(LedSection::Right, scaled(red, value));
            break;
        }
        case ErrorAnimation::Police: {
            const uint32_t cycle = now % 960U;
            const bool leftActive = cycle < 480U;
            const uint32_t local = cycle % 480U;
            const bool flash = local < 85U || (local >= 150U && local < 235U);
            fillSection(LedSection::Left, scaled(blue, leftActive && flash ? 245U : 6U));
            fillSection(LedSection::Right, scaled(red, !leftActive && flash ? 245U : 6U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const bool leftHalf = i < hw::CenterCount / 2U;
                const RgbwColor color = leftHalf ? blue : red;
                const bool active = leftHalf == leftActive;
                setSection(LedSection::Center, i, scaled(color, active && flash ? 145U : 4U));
            }
            break;
        }
        case ErrorAnimation::RedBreathe: {
            const uint8_t value = static_cast<uint8_t>(28U + wave8At(now, 31U) * 180U / 255U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t local = wave8At(now, 31U, i * 4U);
                    setSection(section, i, scaled(red,
                        static_cast<uint8_t>(value * (205U + local / 5U) / 255U)));
                }
            }
            break;
        }
        case ErrorAnimation::Heartbeat: {
            const uint32_t cycle = now % 1580U;
            uint8_t value = 12U;
            if (cycle < 80U) value = static_cast<uint8_t>(50U + cycle * 205U / 80U);
            else if (cycle < 155U) value = static_cast<uint8_t>(255U - (cycle - 80U) * 238U / 75U);
            else if (cycle >= 230U && cycle < 305U) value = static_cast<uint8_t>(45U + (cycle - 230U) * 190U / 75U);
            else if (cycle >= 305U && cycle < 410U) value = static_cast<uint8_t>(235U - (cycle - 305U) * 220U / 105U);
            fillSection(LedSection::Left, scaled(red, value));
            fillSection(LedSection::Center, scaled(red, value));
            fillSection(LedSection::Right, scaled(red, value));
            break;
        }
        case ErrorAnimation::Strobe: {
            const uint32_t cycle = now % 1700U;
            const bool flash = cycle < 55U || (cycle >= 105U && cycle < 160U) ||
                               (cycle >= 210U && cycle < 265U) || (cycle >= 315U && cycle < 370U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const bool alternating = ((path / 3U) & 1U) == ((cycle / 55U) & 1U);
                setOuterVisualPathPixel(path, scaled(red, flash && alternating ? 250U : 2U));
            }
            break;
        }
        case ErrorAnimation::RedWave: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t first = wave8At(now, 18U, - path * 14U);
                const uint8_t second = wave8At(now, 27U, path * 9U);
                const uint8_t value = static_cast<uint8_t>(20U + first / 2U + second / 5U);
                setOuterVisualPathPixel(path, scaled(red, value));
            }
            break;
        }
        case ErrorAnimation::Xenon: {
            const uint32_t cycle = now % 2300U;
            const bool first = cycle < 28U;
            const bool second = cycle >= 95U && cycle < 125U;
            const uint8_t value = first || second ? 255U : 2U;
            const RgbwColor xenon = first ? RgbwColor(245U, 252U, 255U)
                                         : RgbwColor(185U, 220U, 255U);
            fillSection(LedSection::Left, scaled(xenon, value));
            fillSection(LedSection::Center, scaled(xenon, value));
            fillSection(LedSection::Right, scaled(xenon, value));
            break;
        }
        case ErrorAnimation::Siren: {
            const uint32_t cycleQ8 = static_cast<uint32_t>(hw::OuterCount) << 8U;
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 30U, hw::OuterCount);
            for (uint8_t tail = 0; tail < 12U; ++tail) {
                const uint32_t pathQ8 =
                    (headQ8 + cycleQ8 - (static_cast<uint32_t>(tail) << 8U)) % cycleQ8;
                const uint8_t value = static_cast<uint8_t>(245U - tail * 19U);
                addOuterVisualPathSubpixel(pathQ8, scaled(red, value));
            }
            addOuterVisualPathSubpixel(headQ8, RgbwColor(245U, 245U, 245U));
            break;
        }
        case ErrorAnimation::Thunder: {
            const uint32_t bucket = now / 1250U;
            const uint32_t local = now % 1250U;
            const uint8_t strikeSection = hash8(bucket * 97U) % 3U;
            const bool strike = local < 45U || (local >= 105U && local < 145U) ||
                                ((hash8(bucket * 313U) > 150U) && local >= 210U && local < 250U);
            if (strike) {
                const LedSection section = VisualOuterSections[strikeSection];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const bool branch = ((i + hash8(bucket + i * 31U)) % 3U) != 0U;
                    if (branch) setSection(section, i, RgbwColor(205U, 225U, 255U));
                }
            } else {
                fillSection(LedSection::Left, scaled(red, 4U));
                fillSection(LedSection::Center, scaled(red, 2U));
                fillSection(LedSection::Right, scaled(red, 4U));
            }
            break;
        }
        case ErrorAnimation::Countdown: {
            const uint32_t elapsed = now % 8000U;
            const uint32_t period = max<uint32_t>(120U, 820U - elapsed * 700U / 8000U);
            const uint32_t pulsePhase = elapsed % period;
            const uint8_t pulse = pulsePhase < period / 3U
                ? static_cast<uint8_t>(255U - pulsePhase * 210U / max<uint32_t>(1U, period / 3U))
                : 20U;
            const uint32_t contractionQ8 = static_cast<uint32_t>(
                static_cast<uint64_t>(elapsed) * (hw::OuterCount / 2U << 8U) / 8000U);
            const uint16_t center = hw::OuterCount / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint32_t remainingQ8 = (hw::OuterCount / 2U << 8U) - contractionQ8;
                const int32_t coverageQ8 = static_cast<int32_t>(remainingQ8) -
                    static_cast<int32_t>(distance << 8U) + 256;
                const uint8_t coverage = static_cast<uint8_t>(max<int32_t>(0,
                    min<int32_t>(255, coverageQ8)));
                const uint8_t value = coverage
                    ? static_cast<uint8_t>(static_cast<uint16_t>(pulse) * coverage / 255U) : 3U;
                setOuterVisualPathPixel(path, scaled(red, value));
            }
            break;
        }
        case ErrorAnimation::Glitch: {
            const uint32_t frame = now / 72U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t noise = hash8(frame * 977U + path * 131U);
                uint8_t value = noise > 202U ? noise : 3U;
                RgbwColor color = red;
                if (noise > 246U) color = amber;
                if ((frame + path) % 23U == 0U) color = RgbwColor(235U, 235U, 235U);
                setOuterVisualPathPixel(path, scaled(color, value));
            }
            break;
        }
        case ErrorAnimation::AlarmChase: {
            const uint32_t offsetQ8 = loopingPixelPositionQ8(now, 42U, 10U);
            auto sampleBand = [&](uint8_t band) {
                const bool whiteBand = band < 2U;
                const bool redBand = band < 6U;
                const RgbwColor color = whiteBand ? RgbwColor(235U, 235U, 235U) : red;
                return scaled(color, redBand ? 220U : 5U);
            };
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t positionQ8 = (static_cast<uint32_t>(path) << 8U) + offsetQ8;
                const uint8_t band = static_cast<uint8_t>((positionQ8 >> 8U) % 10U);
                const uint8_t fraction = static_cast<uint8_t>(positionQ8 & 0xFFU);
                setOuterVisualPathPixel(path,
                    blend(sampleBand(band), sampleBand(static_cast<uint8_t>((band + 1U) % 10U)),
                          fraction));
            }
            break;
        }
        case ErrorAnimation::DangerStripe: {
            const uint32_t offsetQ8 = loopingPixelPositionQ8(now, 95U, 12U);
            auto sampleStripe = [&](uint8_t stripe) {
                const bool warningBand = stripe < 5U;
                const RgbwColor color = warningBand ? amber : red;
                const uint8_t value = warningBand ? 205U : (stripe < 9U ? 55U : 4U);
                return scaled(color, value);
            };
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t positionQ8 = (static_cast<uint32_t>(path) << 8U) + offsetQ8;
                const uint8_t stripe = static_cast<uint8_t>((positionQ8 >> 8U) % 12U);
                const uint8_t fraction = static_cast<uint8_t>(positionQ8 & 0xFFU);
                setOuterVisualPathPixel(path,
                    blend(sampleStripe(stripe),
                          sampleStripe(static_cast<uint8_t>((stripe + 1U) % 12U)), fraction));
            }
            break;
        }
        case ErrorAnimation::PulseAlert: {
            const uint32_t cycle = now % 1050U;
            const uint8_t envelope = cycle < 90U
                ? static_cast<uint8_t>(cycle * 255U / 90U)
                : static_cast<uint8_t>(255U - (cycle - 90U) * 238U / 960U);
            const uint32_t radiusQ8 = static_cast<uint32_t>(
                static_cast<uint64_t>(cycle) * (hw::OuterCount / 2U + 5U) * 256U / 1050U);
            const uint16_t center = hw::OuterCount / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                const uint32_t deltaQ8 = distanceQ8 > radiusQ8
                    ? distanceQ8 - radiusQ8 : radiusQ8 - distanceQ8;
                const uint8_t value = deltaQ8 < (5U << 8U)
                    ? static_cast<uint8_t>(static_cast<uint32_t>(envelope) *
                        ((5U << 8U) - deltaQ8) / (5U << 8U))
                    : static_cast<uint8_t>(envelope / 14U);
                setOuterVisualPathPixel(path, scaled(red, value));
            }
            break;
        }
        case ErrorAnimation::Redout: {
            const uint8_t collapse = wave8At(now, 44U);
            const uint16_t center = hw::OuterCount / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint8_t edge = static_cast<uint8_t>(distance * 255U / (hw::OuterCount / 2U));
                const uint8_t value = edge > collapse
                    ? static_cast<uint8_t>(30U + (edge - collapse) / 2U)
                    : 7U;
                setOuterVisualPathPixel(path, scaled(red, value));
            }
            break;
        }
        case ErrorAnimation::Emergency: {
            const uint8_t phase = static_cast<uint8_t>((now / 135U) % 6U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t block = static_cast<uint8_t>((i / 3U + sectionIndex + phase) % 6U);
                    const RgbwColor color = block < 2U ? RgbwColor(240U, 240U, 240U) : red;
                    const uint8_t value = block < 4U ? 235U : 5U;
                    setSection(section, i, scaled(color, value));
                }
            }
            break;
        }
        case ErrorAnimation::Meltdown: {
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t heat = evolvingHash8(
                        now, 58U, i * 43U + sectionIndex * 181U + 0x4D31U);
                    const uint8_t height = static_cast<uint8_t>(i * 255U / max<uint16_t>(1U, count - 1U));
                    const uint8_t value = static_cast<uint8_t>(80U + heat / 2U);
                    const RgbwColor color = blend(red, amber,
                        static_cast<uint8_t>(min<uint16_t>(255U, heat / 2U + height / 3U)));
                    setSection(section, i, scaled(color, value));
                }
            }
            break;
        }
        case ErrorAnimation::Crash: {
            const uint32_t cycle = now % 1900U;
            const uint16_t center = hw::OuterCount / 2U;
            if (cycle < 820U) {
                const uint32_t radiusQ8 = static_cast<uint32_t>(
                    static_cast<uint64_t>(cycle) * (hw::OuterCount / 2U + 5U) * 256U / 820U);
                for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                    const uint16_t distance = path > center ? path - center : center - path;
                    const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                    const uint32_t deltaQ8 = distanceQ8 > radiusQ8
                        ? distanceQ8 - radiusQ8 : radiusQ8 - distanceQ8;
                    if (deltaQ8 >= (4U << 8U)) continue;
                    const RgbwColor color = deltaQ8 < 128U
                        ? RgbwColor(255U, 230U, 175U) : amber;
                    setOuterVisualPathPixel(path, scaled(color, q8Falloff(240U, 55U, deltaQ8)));
                }
            } else if (cycle > 1550U) {
                const uint8_t warning = static_cast<uint8_t>((cycle - 1550U) * 75U / 350U);
                fillSection(LedSection::Center, scaled(red, warning));
            }
            break;
        }
        case ErrorAnimation::RedTheater: {
            const uint8_t offset = static_cast<uint8_t>((now / 115U) % 8U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t bulb = static_cast<uint8_t>((path + offset) % 8U);
                const uint8_t value = bulb == 0U ? 230U : bulb == 1U ? 85U : 8U;
                setOuterVisualPathPixel(path, scaled(red, value));
            }
            break;
        }
        case ErrorAnimation::FaultRipple: {
            const uint32_t cycle = now % 2600U;
            const uint32_t epoch = now / 2600U;
            const uint16_t origin = hash8(epoch * 151U) % hw::OuterCount;
            const uint32_t radiusQ8 = static_cast<uint32_t>(
                static_cast<uint64_t>(cycle) * (hw::OuterCount / 2U + 4U) * 256U / 1900U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t direct = path > origin ? path - origin : origin - path;
                const uint16_t distance = min<uint16_t>(direct, hw::OuterCount - direct);
                const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                const uint32_t deltaQ8 = distanceQ8 > radiusQ8
                    ? distanceQ8 - radiusQ8 : radiusQ8 - distanceQ8;
                const uint8_t value = cycle < 1900U && deltaQ8 < (4U << 8U)
                    ? q8Falloff(210U, 50U, deltaQ8)
                    : (path == origin ? 75U : 3U);
                setOuterVisualPathPixel(path, scaled(red, value));
            }
            break;
        }
        case ErrorAnimation::HotZone: {
            const uint8_t toolPercent = temperaturePercent(context.activeToolTempC, 20.0f, 300.0f, 70U);
            const uint8_t chamberPercent = temperaturePercent(context.chamberTempC, 20.0f, 80.0f, 40U);
            const uint8_t bedPercent = temperaturePercent(context.bedTempC, 20.0f, 110.0f, 50U);
            const uint8_t peak = max(toolPercent, max(chamberPercent, bedPercent));
            const uint8_t pulse = static_cast<uint8_t>(80U +
                static_cast<uint16_t>(wave8At(now, max<uint8_t>(7U, 24U - peak / 7U))) * 165U / 255U);
            auto hotMeter = [&](LedSection section, uint8_t percent, bool reverse) {
                const uint16_t count = sectionCount(section);
                const RgbwColor heat = temperatureColor(percent);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint16_t meterIndex = reverse ? count - 1U - i : i;
                    const uint8_t coverage = progressCoverage(percent, count, meterIndex);
                    setSection(section, i, scaled(heat, coverage ? static_cast<uint8_t>(pulse * coverage / 255U) : 4U));
                }
            };
            hotMeter(LedSection::Left, chamberPercent, false);
            hotMeter(LedSection::Center, bedPercent, false);
            hotMeter(LedSection::Right, toolPercent, true);
            break;
        }
        case ErrorAnimation::PanicComets: {
            static constexpr uint8_t Speeds[3] = {24U, 31U, 39U};
            static constexpr uint8_t Tails[3] = {5U, 8U, 11U};
            const uint32_t cycleQ8 = static_cast<uint32_t>(hw::OuterCount) << 8U;
            for (uint8_t comet = 0; comet < 3U; ++comet) {
                const uint32_t headQ8 = loopingPixelPositionQ8(
                    now, Speeds[comet], hw::OuterCount,
                    static_cast<uint16_t>(comet * 13U));
                for (uint8_t tail = 0; tail < Tails[comet]; ++tail) {
                    const uint32_t pathQ8 =
                        (headQ8 + cycleQ8 - (static_cast<uint32_t>(tail) << 8U)) % cycleQ8;
                    const uint8_t value = static_cast<uint8_t>(235U - tail * (190U / Tails[comet]));
                    addOuterVisualPathSubpixel(
                        pathQ8, scaled(comet == 1U ? amber : red, value));
                }
            }
            break;
        }
        case ErrorAnimation::Lockdown: {
            const uint32_t cycle = now % 3000U;
            const uint32_t gateQ8 = cycle < 1500U
                ? static_cast<uint32_t>(static_cast<uint64_t>(cycle) *
                    (hw::OuterCount / 2U << 8U) / 1500U)
                : static_cast<uint32_t>(hw::OuterCount / 2U) << 8U;
            const uint16_t center = hw::OuterCount / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t edgeDistance = min<uint16_t>(path, hw::OuterCount - 1U - path);
                const uint16_t distance = path > center ? path - center : center - path;
                const int32_t coverageQ8 = static_cast<int32_t>(gateQ8) -
                    static_cast<int32_t>(edgeDistance << 8U) + 256;
                const uint8_t coverage = static_cast<uint8_t>(max<int32_t>(0,
                    min<int32_t>(255, coverageQ8)));
                uint8_t value = coverage
                    ? static_cast<uint8_t>(3U + static_cast<uint16_t>(coverage) * 59U / 255U)
                    : 3U;
                if (distance <= 1U && cycle >= 1500U) value = ((now / 170U) & 1U) ? 235U : 85U;
                setOuterVisualPathPixel(path, scaled(red, value));
            }
            break;
        }
        case ErrorAnimation::WarningTicks: {
            const uint8_t tick = static_cast<uint8_t>((now / 190U) % 12U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const bool mark = i % 3U == 0U;
                    const uint8_t markNumber = static_cast<uint8_t>((i / 3U + sectionIndex * 4U) % 12U);
                    const uint8_t value = !mark ? 3U : markNumber == tick ? 230U : 35U;
                    setSection(section, i, scaled(markNumber == tick ? amber : red, value));
                }
            }
            break;
        }
        case ErrorAnimation::BreachScan: {
            const uint32_t cycle = now % 4200U;
            const uint32_t epoch = now / 4200U;
            const uint16_t breach = hash8(epoch * 211U) % hw::OuterCount;
            const uint32_t scanQ8 = cycle < 3000U
                ? static_cast<uint32_t>(static_cast<uint64_t>(cycle) *
                    ((hw::OuterCount - 1U) << 8U) / 3000U)
                : static_cast<uint32_t>(breach) << 8U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t pathQ8 = static_cast<uint32_t>(path) << 8U;
                const uint32_t distanceQ8 = pathQ8 > scanQ8
                    ? pathQ8 - scanQ8 : scanQ8 - pathQ8;
                uint8_t value = distanceQ8 < (4U << 8U)
                    ? q8Falloff(200U, 48U, distanceQ8) : 3U;
                RgbwColor color = red;
                if (cycle >= 3000U && path == breach) {
                    value = ((now / 120U) & 1U) ? 250U : 55U;
                    color = amber;
                }
                setOuterVisualPathPixel(path, scaled(color, value));
            }
            break;
        }
        case ErrorAnimation::FaultSparks: {
            const uint32_t frame = now / 85U;
            const uint16_t center = hw::OuterCount / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint8_t noise = hash8(frame * 83U + path * 197U);
                const uint8_t chance = distance < 8U ? 205U : 238U;
                const uint8_t value = noise > chance ? static_cast<uint8_t>(95U + (noise - chance) * 6U) : 2U;
                setOuterVisualPathPixel(path, scaled(noise > 248U ? amber : red, value));
            }
            break;
        }
        case ErrorAnimation::RedJuggle: {
            static constexpr uint16_t Periods[3] = {1700U, 2300U, 2900U};
            for (uint8_t ball = 0; ball < 3U; ++ball) {
                const uint32_t phase = (now + ball * 430U) % Periods[ball];
                const uint32_t half = Periods[ball] / 2U;
                const uint32_t travel = phase < half ? phase : Periods[ball] - phase;
                const uint32_t headQ8 = static_cast<uint32_t>(
                    static_cast<uint64_t>(travel) * ((hw::OuterCount - 1U) << 8U) / half);
                for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                    const uint32_t pathQ8 = static_cast<uint32_t>(path) << 8U;
                    const uint32_t distanceQ8 = pathQ8 > headQ8
                        ? pathQ8 - headQ8 : headQ8 - pathQ8;
                    if (distanceQ8 > (2U << 8U)) continue;
                    setOuterVisualPathPixel(path, scaled(
                        ball == 1U ? amber : red, q8Falloff(220U, 68U, distanceQ8)));
                }
            }
            break;
        }
        case ErrorAnimation::Evacuate: {
            const uint8_t step = static_cast<uint8_t>((now / 95U) % 8U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint16_t outward = i < count / 2U ? count / 2U - i : i - count / 2U;
                    const uint8_t arrow = static_cast<uint8_t>((outward + step) % 8U);
                    const uint8_t value = arrow < 2U ? 225U : arrow < 4U ? 65U : 4U;
                    setSection(section, i, scaled(amber, value));
                }
            }
            break;
        }
        case ErrorAnimation::CauseHint: {
            const uint8_t beat = ((now % 1250U) < 140U || ((now % 1250U) >= 260U && (now % 1250U) < 400U))
                ? 230U : 28U;
            fillSection(LedSection::Left, scaled(networkFault ? blue : green, networkFault ? beat : 48U));
            fillSection(LedSection::Right, scaled(thermalFault ? amber : green, thermalFault ? beat : 48U));
            const bool unknown = !networkFault && !thermalFault;
            fillSection(LedSection::Center, scaled(unknown ? red : amber, unknown ? beat : 75U));
            break;
        }
        case ErrorAnimation::StackLight: {
            const uint32_t cycle = now % 1800U;
            const uint8_t active = static_cast<uint8_t>((cycle / 600U) % 3U);
            fillSection(LedSection::Left, scaled(red, active == 0U ? 230U : 34U));
            fillSection(LedSection::Center, scaled(amber, active == 1U ? 230U : 34U));
            fillSection(LedSection::Right, scaled(networkFault || thermalFault ? red : green,
                                                  active == 2U ? 230U : 34U));
            break;
        }
        case ErrorAnimation::SmartHeartbeat: {
            uint8_t severity = 1U;
            if (networkFault) ++severity;
            if (thermalFault) severity += 2U;
            const uint32_t period = max<uint32_t>(650U, 1750U - severity * 270U);
            const uint32_t cycle = now % period;
            const uint32_t beatWidth = 70U + severity * 8U;
            const bool beat = cycle < beatWidth || (cycle >= beatWidth * 2U && cycle < beatWidth * 3U);
            const uint8_t value = beat ? 245U : static_cast<uint8_t>(14U + severity * 5U);
            fillSection(LedSection::Left, scaled(red, value));
            fillSection(LedSection::Center, scaled(thermalFault ? amber : red, value));
            fillSection(LedSection::Right, scaled(red, value));
            break;
        }
        case ErrorAnimation::LocationSplit: {
            const uint32_t scanQ8 = loopingPixelPositionQ8(now, 80U, hw::CenterCount);
            fillSection(LedSection::Left, scaled(networkFault ? blue : green, networkFault ? 155U : 35U));
            fillSection(LedSection::Right, scaled(thermalFault ? amber : green, thermalFault ? 155U : 35U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                const uint32_t distanceQ8 = pixelQ8 > scanQ8
                    ? pixelQ8 - scanQ8 : scanQ8 - pixelQ8;
                const uint8_t value = distanceQ8 < (4U << 8U)
                    ? q8Falloff(190U, 48U, distanceQ8) : 8U;
                setSection(LedSection::Center, i, scaled(red, value));
            }
            break;
        }
        case ErrorAnimation::BlackoutFlash: {
            const uint32_t cycle = now % 2100U;
            const bool flash = cycle < 42U || (cycle >= 115U && cycle < 150U);
            const RgbwColor color = flash ? RgbwColor(255U, 255U, 255U) : red;
            const uint8_t value = flash ? 255U : (cycle > 1500U ? 12U : 0U);
            fillSection(LedSection::Left, scaled(color, value));
            fillSection(LedSection::Center, scaled(color, value));
            fillSection(LedSection::Right, scaled(color, value));
            break;
        }
        case ErrorAnimation::RecoveryWait: {
            const bool recovering = !networkFault && !thermalFault;
            const RgbwColor stateColor = recovering ? green : amber;
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 105U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t distanceQ8 = trailingDistanceQ8(headQ8, path, hw::OuterCount);
                const uint8_t value = distanceQ8 < (8U << 8U)
                    ? q8Falloff(170U, 19U, distanceQ8)
                    : 5U;
                setOuterVisualPathPixel(path, scaled(stateColor, value));
            }
            const uint8_t centerPulse = static_cast<uint8_t>(35U + wave8At(now, 45U) / 3U);
            fillSection(LedSection::Center, scaled(stateColor, centerPulse));
            break;
        }
        case ErrorAnimation::SirenScan: {
            const uint32_t scanQ8 = pingPongPixelPositionQ8(
                now, static_cast<uint16_t>(1200U / (hw::OuterCount - 1U)),
                hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t pathQ8 = static_cast<uint32_t>(path) << 8U;
                const uint32_t distanceQ8 = pathQ8 > scanQ8
                    ? pathQ8 - scanQ8 : scanQ8 - pathQ8;
                const uint8_t value = distanceQ8 < (7U << 8U)
                    ? q8Falloff(235U, 32U, distanceQ8) : 7U;
                setOuterVisualPathPixel(path, scaled(red, value));
            }
            break;
        }
        case ErrorAnimation::DiagnosticBits: {
            uint8_t bits = 0U;
            if (networkFault) bits |= 0x01U;
            if (thermalFault) bits |= 0x02U;
            if (context.ventFailsafe) bits |= 0x04U;
            if (context.printerTelemetryAgeMs > 60000U) bits |= 0x08U;
            fillSection(LedSection::Left, scaled(networkFault ? blue : green, networkFault ? 130U : 30U));
            fillSection(LedSection::Right, scaled(thermalFault ? amber : green, thermalFault ? 130U : 30U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t bit = static_cast<uint8_t>(1U << (i % 4U));
                const bool set = (bits & bit) != 0U;
                const bool separator = i % 5U == 4U;
                setSection(LedSection::Center, i,
                           scaled(set ? red : green, separator ? 2U : (set ? 210U : 22U)));
            }
            break;
        }
        case ErrorAnimation::ServiceBeacon: {
            const uint32_t cycle = now % 3200U;
            const uint8_t pulse = cycle < 600U
                ? wave8(static_cast<uint8_t>(cycle * 255U / 600U))
                : 0U;
            const uint16_t center = hw::OuterCount / 2U;
            const uint32_t radiusQ8 = cycle < 1200U
                ? static_cast<uint32_t>(static_cast<uint64_t>(cycle) * (center << 8U) / 1200U)
                : static_cast<uint32_t>(center) << 8U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                const uint32_t deltaQ8 = distanceQ8 > radiusQ8
                    ? distanceQ8 - radiusQ8 : radiusQ8 - distanceQ8;
                const uint8_t peak = static_cast<uint8_t>(80U + pulse / 2U);
                const uint8_t value = deltaQ8 < (3U << 8U)
                    ? q8Falloff(peak, static_cast<uint8_t>(peak / 3U), deltaQ8) : 6U;
                setOuterVisualPathPixel(path, scaled(amber, value));
            }
            setOuterVisualPathPixel(center, scaled(red, static_cast<uint8_t>(95U + pulse / 2U)));
            break;
        }
        case ErrorAnimation::SafeShutdown: {
            const uint32_t cycle = now % 5200U;
            const uint8_t fade = cycle < 3600U
                ? static_cast<uint8_t>(255U - cycle * 235U / 3600U)
                : 20U;
            const uint16_t center = hw::OuterCount / 2U;
            const uint32_t boundaryQ8 = cycle < 3600U
                ? static_cast<uint32_t>(static_cast<uint64_t>(cycle) * (center << 8U) / 3600U)
                : static_cast<uint32_t>(center) << 8U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t edge = min<uint16_t>(path, hw::OuterCount - 1U - path);
                const int32_t coverageQ8 = static_cast<int32_t>(edge << 8U) -
                    static_cast<int32_t>(boundaryQ8) + 256;
                const uint8_t coverage = static_cast<uint8_t>(max<int32_t>(0,
                    min<int32_t>(255, coverageQ8)));
                const uint8_t value = coverage
                    ? static_cast<uint8_t>(static_cast<uint16_t>(fade) * coverage / 255U) : 2U;
                setOuterVisualPathPixel(path, scaled(red, value));
            }
            if (cycle >= 3900U && cycle < 4080U) {
                setOuterVisualPathPixel(center, scaled(amber, 145U));
            }
            break;
        }
        case ErrorAnimation::CalmAlert: {
            const uint8_t breath = static_cast<uint8_t>(38U + wave8At(now, 52U) * 125U / 255U);
            fillSection(LedSection::Left, scaled(red, breath));
            fillSection(LedSection::Right, scaled(red, breath));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t edge = min<uint16_t>(i, hw::CenterCount - 1U - i);
                const uint8_t value = static_cast<uint8_t>(breath * (150U + edge * 10U) / 255U);
                setSection(LedSection::Center, i, scaled(amber, value));
            }
            break;
        }
        case ErrorAnimation::FaultLocator: {
            uint16_t faultPath = hw::OuterCount / 2U;
            if (networkFault) faultPath = hw::LeftCount / 2U;
            else if (thermalFault) faultPath = hw::LeftCount + hw::CenterCount + hw::RightCount / 2U;
            const uint32_t scanQ8 = loopingPixelPositionQ8(now, 62U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t pixelQ8 = static_cast<uint32_t>(path) << 8U;
                const uint32_t scanDistanceQ8 = pixelQ8 > scanQ8
                    ? pixelQ8 - scanQ8 : scanQ8 - pixelQ8;
                uint8_t value = scanDistanceQ8 < (4U << 8U)
                    ? q8Falloff(165U, 38U, scanDistanceQ8) : 5U;
                RgbwColor color = red;
                const uint16_t faultDistance = path > faultPath ? path - faultPath : faultPath - path;
                if (faultDistance <= 1U) {
                    value = ((now / 145U) & 1U) ? 240U : 70U;
                    color = networkFault ? blue : amber;
                }
                setOuterVisualPathPixel(path, scaled(color, value));
            }
            break;
        }
        case ErrorAnimation::ThermalCut: {
            const uint8_t toolPercent = temperaturePercent(context.activeToolTempC, 20.0f, 300.0f, 75U);
            const uint8_t chamberPercent = temperaturePercent(context.chamberTempC, 20.0f, 80.0f, 45U);
            const uint8_t hottest = max(toolPercent, chamberPercent);
            const RgbwColor heat = temperatureColor(hottest);
            const uint8_t pulse = static_cast<uint8_t>(65U +
                wave8At(now, max<uint8_t>(7U, 30U - hottest / 5U)) * 175U / 255U);
            const uint16_t cut = static_cast<uint16_t>(hottest * hw::OuterCount / 100U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const bool severed = path == cut || path + 1U == cut;
                setOuterVisualPathPixel(path, severed ? RgbwColor() : scaled(heat, pulse));
            }
            if (cut < hw::OuterCount) setOuterVisualPathPixel(cut, scaled(RgbwColor(255U, 255U, 255U), 180U));
            break;
        }
        case ErrorAnimation::NetworkLost: {
            const uint8_t offset = static_cast<uint8_t>(now / 105U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t packet = static_cast<uint8_t>((path + offset) % 13U);
                const bool payload = packet < 4U;
                const bool dropped = hash8((now / 650U) * 83U + path * 17U) > 224U;
                const RgbwColor color = dropped ? red : blue;
                const uint8_t value = dropped ? 180U : (payload ? 165U : 5U);
                setOuterVisualPathPixel(path, scaled(color, value));
            }
            break;
        }
        case ErrorAnimation::ServiceCode: {
            uint8_t code = 1U;
            if (networkFault) code = 2U;
            if (thermalFault) code = 3U;
            if (networkFault && thermalFault) code = 4U;
            const uint32_t cycle = now % 4200U;
            const uint8_t flashIndex = static_cast<uint8_t>(cycle / 420U);
            const bool flash = flashIndex < code * 2U && (flashIndex & 1U) == 0U && (cycle % 420U) < 150U;
            fillSection(LedSection::Left, scaled(amber, flash ? 210U : 18U));
            fillSection(LedSection::Right, scaled(amber, flash ? 210U : 18U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const bool digit = i < code * 4U && (i % 4U) < 2U;
                setSection(LedSection::Center, i, scaled(red, digit ? 145U : 4U));
            }
            break;
        }
        case ErrorAnimation::Containment: {
            const uint32_t cycle = now % 3600U;
            const uint32_t gateQ8 = cycle < 1800U
                ? static_cast<uint32_t>(static_cast<uint64_t>(cycle) *
                    (hw::CenterCount / 2U << 8U) / 1800U)
                : static_cast<uint32_t>(hw::CenterCount / 2U) << 8U;
            fillSection(LedSection::Left, scaled(red, 80U));
            fillSection(LedSection::Right, scaled(red, 80U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t edge = min<uint16_t>(i, hw::CenterCount - 1U - i);
                const int32_t coverageQ8 = static_cast<int32_t>(gateQ8) -
                    static_cast<int32_t>(edge << 8U) + 256;
                const uint8_t coverage = static_cast<uint8_t>(max<int32_t>(0,
                    min<int32_t>(255, coverageQ8)));
                uint8_t value = coverage
                    ? static_cast<uint8_t>(5U + static_cast<uint16_t>(coverage) * 170U / 255U)
                    : 5U;
                if (gateQ8 >= (hw::CenterCount / 2U << 8U) &&
                    (i == hw::CenterCount / 2U || i + 1U == hw::CenterCount / 2U)) {
                    value = ((now / 160U) & 1U) ? 245U : 70U;
                }
                setSection(LedSection::Center, i, scaled(red, value));
            }
            break;
        }
        case ErrorAnimation::SafeBreath: {
            const uint8_t breath = wave8At(now, 64U);
            const uint16_t center = hw::OuterCount / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint8_t phase = static_cast<uint8_t>(breath + distance * 10U);
                const uint8_t value = static_cast<uint8_t>(18U + wave8(phase) * 80U / 255U);
                setOuterVisualPathPixel(path, scaled(red, value));
            }
            break;
        }
        case ErrorAnimation::Escalation: {
            const uint32_t cycle = now % 6000U;
            const uint8_t ramp = static_cast<uint8_t>(cycle * 255U / 6000U);
            const uint32_t period = max<uint32_t>(130U, 760U - ramp * 620U / 255U);
            const uint8_t pulse = (cycle % period) < period / 3U
                ? static_cast<uint8_t>(65U + ramp * 190U / 255U)
                : static_cast<uint8_t>(10U + ramp / 8U);
            fillSection(LedSection::Left, scaled(red, pulse));
            fillSection(LedSection::Center, scaled(blend(red, amber, ramp), pulse));
            fillSection(LedSection::Right, scaled(red, pulse));
            if (ramp > 220U) {
                addOuterVisualPathSubpixel(
                    loopingPixelPositionQ8(now, 45U, hw::OuterCount),
                    RgbwColor(245U, 245U, 245U));
            }
            break;
        }
        case ErrorAnimation::RepairBeacon: {
            const bool ready = !networkFault && !thermalFault;
            const RgbwColor stateColor = ready ? green : amber;
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 92U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t distanceQ8 = circularDistanceQ8(headQ8, path, hw::OuterCount);
                const uint8_t value = distanceQ8 < (5U << 8U)
                    ? q8Falloff(190U, 38U, distanceQ8) : 8U;
                setOuterVisualPathPixel(path, scaled(stateColor, value));
            }
            const uint8_t heartbeat = ((now % 1800U) < 110U) ? 220U : 42U;
            fillSection(LedSection::Center, scaled(ready ? green : red, heartbeat));
            break;
        }
        case ErrorAnimation::CoolingAlarm: {
            const uint8_t chamberPercent = temperaturePercent(context.chamberTempC, 20.0f, 80.0f, 45U);
            const RgbwColor heat = temperatureColor(chamberPercent);
            const RgbwColor cooling = decorativeHsv(LedCategory::Error, 145U, 235U, 255U);
            const uint8_t speed = max<uint8_t>(8U, 32U - chamberPercent / 4U);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t wave = wave8At(now, speed, i * 22U);
                setSection(LedSection::Left, i, scaled(cooling, static_cast<uint8_t>(25U + wave / 2U)));
                setSection(LedSection::Right, hw::RightCount - 1U - i,
                           scaled(heat, static_cast<uint8_t>(45U + wave * chamberPercent / 150U)));
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t amount = static_cast<uint8_t>(i * 255U / (hw::CenterCount - 1U));
                setSection(LedSection::Center, i,
                           scaled(blend(cooling, heat, amount), static_cast<uint8_t>(55U + wave8At(now, speed, i * 13U) / 3U)));
            }
            break;
        }
        case ErrorAnimation::Count:
        default:
            break;
    }
}

void LedService::renderFinish(uint8_t animation, const LedAnimationContext& context) {
    const uint32_t now = context.nowMs;
    RgbwColor filament = fromRgb(context.filamentRgb);
    const uint8_t filamentMaximum = max(filament.r, max(filament.g, filament.b));
    if (filamentMaximum < 12U) {
        filament = decorativeHsv(LedCategory::Finish,
                                 static_cast<uint8_t>(now / 18U), 245U, 235U);
    }
    const RgbwColor gold = decorativeHsv(LedCategory::Finish, 28U, 235U, 255U);
    const RgbwColor green = decorativeHsv(LedCategory::Finish, 92U, 235U, 255U);

    switch (static_cast<FinishAnimation>(animation)) {
        case FinishAnimation::Sweep: {
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 42U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t distanceQ8 = trailingDistanceQ8(headQ8, path, hw::OuterCount);
                if (distanceQ8 > (9U << 8U)) continue;
                const uint8_t value = q8Falloff(245U, 25U, distanceQ8);
                const RgbwColor color = distanceQ8 < 128U
                    ? RgbwColor(235U, 255U, 235U)
                    : blend(green, gold, static_cast<uint8_t>(min<uint32_t>(255U,
                          (distanceQ8 * 18U) >> 8U)));
                setOuterVisualPathPixel(path, scaled(color, value));
            }
            break;
        }
        case FinishAnimation::Rainbow: {
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t value = static_cast<uint8_t>(130U +
                        wave8At(now, 25U, i * 13U) / 3U);
                    setSection(section, i,
                               decorativeSpectrumAt(
                                   LedCategory::Finish, now, 16U,
                                   static_cast<uint32_t>(i) * 256U / count + sectionIndex * 9U,
                                   255U, value));
                }
            }
            break;
        }
        case FinishAnimation::Pulse: {
            const uint32_t cycle = now % 1900U;
            const uint16_t center = hw::OuterCount / 2U;
            const uint32_t radiusQ8 = cycle * (center + 5U) * 256U / 1900U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                const uint32_t deltaQ8 = distanceQ8 > radiusQ8
                    ? distanceQ8 - radiusQ8 : radiusQ8 - distanceQ8;
                const uint8_t base = static_cast<uint8_t>(18U + wave8At(now, 42U) / 8U);
                const uint8_t value = deltaQ8 < (5U << 8U)
                    ? q8Falloff(245U, 46U, deltaQ8) : base;
                setOuterVisualPathPixel(path,
                    scaled(deltaQ8 < 128U ? RgbwColor(255U, 248U, 218U) : gold, value));
            }
            break;
        }
        case FinishAnimation::Filament: {
            const uint8_t breath = static_cast<uint8_t>(95U + wave8At(now, 34U) / 2U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t crest = wave8At(now, 18U, - path * 13U);
                RgbwColor color = scaled(filament,
                    static_cast<uint8_t>(breath * (180U + crest / 4U) / 255U));
                if (crest > 238U) color = blend(color, RgbwColor(255U, 255U, 255U), 70U);
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case FinishAnimation::Fireworks: {
            const uint32_t cycle = now % 2400U;
            const uint32_t epoch = now / 2400U;
            const uint16_t origin = static_cast<uint16_t>(8U +
                hash8(epoch * 193U) % (hw::OuterCount - 16U));
            if (cycle < 650U) {
                const uint32_t launchQ8 = cycle * origin * 256U / 650U;
                for (uint8_t tail = 0; tail < 6U; ++tail) {
                    const uint32_t tailQ8 = static_cast<uint32_t>(tail) << 8U;
                    if (launchQ8 < tailQ8) continue;
                    addOuterVisualPathSubpixel(launchQ8 - tailQ8,
                        scaled(gold, static_cast<uint8_t>(235U - tail * 36U)), false);
                }
            } else if (cycle < 1850U) {
                const uint32_t radiusQ8 = (cycle - 650U) * 18U * 256U / 1200U;
                const uint8_t burstHue = hash8(epoch * 307U + 71U);
                for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                    const uint16_t direct = path > origin ? path - origin : origin - path;
                    const uint16_t distance = min<uint16_t>(direct, hw::OuterCount - direct);
                    const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                    const uint32_t deltaQ8 = distanceQ8 > radiusQ8
                        ? distanceQ8 - radiusQ8 : radiusQ8 - distanceQ8;
                    if (deltaQ8 > (2U << 8U)) continue;
                    const uint8_t fade = static_cast<uint8_t>(255U -
                        (cycle - 650U) * 150U / 1200U - ((deltaQ8 * 35U) >> 8U));
                    setOuterVisualPathPixel(path, decorativeHsv(LedCategory::Finish,
                        static_cast<uint8_t>(burstHue + path * 11U), 255U, fade));
                }
            }
            break;
        }
        case FinishAnimation::Curtain: {
            const uint32_t cycle = now % 4200U;
            const uint16_t half = hw::CenterCount / 2U;
            const uint32_t openingQ8 = min<uint32_t>(static_cast<uint32_t>(half) << 8U,
                cycle < 1900U ? cycle * half * 256U / 1900U
                              : static_cast<uint32_t>(half) << 8U);
            fillSection(LedSection::Left, scaled(gold,
                static_cast<uint8_t>(65U + wave8At(now, 45U) / 3U)));
            fillSection(LedSection::Right, scaled(gold,
                static_cast<uint8_t>(65U + wave8At(now, 45U, 96U) / 3U)));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t distance = i < half ? half - 1U - i : i - half;
                const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                if (distanceQ8 >= openingQ8) continue;
                const uint8_t coverage = static_cast<uint8_t>(
                    min<uint32_t>(255U, openingQ8 - distanceQ8));
                const uint8_t fold = wave8At(now, 31U, i * 28U);
                setSection(LedSection::Center, i,
                    scaled(gold, static_cast<uint8_t>(
                        coverage * (95U + fold / 2U) / 255U)));
            }
            break;
        }
        case FinishAnimation::Confetti: {
            const uint32_t frame = now / 95U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t age = static_cast<uint8_t>((frame + path * 7U) & 31U);
                const uint8_t seed = hash8((frame - age) * 157U + path * 83U);
                if (seed < 205U || age > 10U) continue;
                const uint8_t value = static_cast<uint8_t>(235U - age * 19U);
                setOuterVisualPathPixel(path, decorativeHsv(LedCategory::Finish,
                    static_cast<uint8_t>(seed + path * 29U), 255U, value));
            }
            break;
        }
        case FinishAnimation::GoldRain: {
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t drop = wave8At(now, 36U,
                        i * 37U + sectionIndex * 71U);
                    const uint8_t sparkle = drop > 220U
                        ? static_cast<uint8_t>(90U + (drop - 220U) * 4U) : 10U;
                    setSection(section, i, scaled(gold, sparkle));
                }
            }
            break;
        }
        case FinishAnimation::StrobeParty: {
            const uint32_t beat = now % 960U;
            const uint8_t step = static_cast<uint8_t>((now / 120U) & 7U);
            const bool accent = beat < 70U || (beat >= 240U && beat < 305U) ||
                                (beat >= 600U && beat < 690U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint8_t hue = static_cast<uint8_t>(step * 39U + sectionIndex * 73U);
                const uint8_t value = accent ? 235U : 18U;
                fillSection(section,
                    decorativeHsv(LedCategory::Finish, hue, 255U, value));
            }
            break;
        }
        case FinishAnimation::BouncingBalls: {
            static constexpr uint16_t Periods[4] = {2100U, 2670U, 3230U, 3810U};
            static constexpr uint8_t Hues[4] = {0U, 42U, 108U, 176U};
            for (uint8_t ball = 0; ball < 4U; ++ball) {
                const uint32_t phase = (now + ball * 431U) % Periods[ball];
                const uint32_t halfPeriod = Periods[ball] / 2U;
                const uint32_t travel = phase <= halfPeriod ? phase : Periods[ball] - phase;
                const uint32_t headQ8 = travel * (hw::OuterCount - 1U) * 256U / halfPeriod;
                for (uint8_t tail = 0; tail < 4U; ++tail) {
                    const uint32_t tailQ8 = static_cast<uint32_t>(tail) << 8U;
                    if (headQ8 < tailQ8) continue;
                    const uint8_t value = static_cast<uint8_t>(245U - tail * 55U);
                    addOuterVisualPathSubpixel(headQ8 - tailQ8,
                        decorativeHsv(LedCategory::Finish,
                            static_cast<uint8_t>(Hues[ball] + now / 70U), 255U, value),
                        false);
                }
            }
            break;
        }
        case FinishAnimation::RainbowExplosion: {
            const uint32_t cycle = now % 2600U;
            const uint16_t center = hw::OuterCount / 2U;
            const uint32_t radiusQ8 = min<uint32_t>(
                static_cast<uint32_t>(center + 6U) << 8U,
                cycle < 1250U ? cycle * (center + 6U) * 256U / 1250U
                              : static_cast<uint32_t>(center + 6U) << 8U);
            const uint8_t fade = cycle < 1250U ? 255U
                : cycle < 2250U ? static_cast<uint8_t>(255U - (cycle - 1250U) * 225U / 1000U)
                                : 20U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                if (distanceQ8 > radiusQ8) continue;
                const uint32_t wakeQ8 = radiusQ8 - distanceQ8;
                const uint8_t value = wakeQ8 < (5U << 8U)
                    ? static_cast<uint8_t>(fade * ((5U << 8U) - wakeQ8) / (5U << 8U))
                    : static_cast<uint8_t>(fade / 5U);
                setOuterVisualPathPixel(path, decorativeSpectrumAt(
                    LedCategory::Finish, now, 32U, distance * 17U, 255U, value));
            }
            break;
        }
        case FinishAnimation::Disco: {
            const uint32_t beat = now / 180U;
            const uint8_t local = static_cast<uint8_t>((now % 180U) * 255U / 180U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                const uint8_t baseHue = hash8(beat * 97U + sectionIndex * 83U);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t block = static_cast<uint8_t>(i / 3U);
                    const uint8_t hue = static_cast<uint8_t>(baseHue + block * 37U);
                    const bool active = ((block + beat + sectionIndex) & 1U) == 0U;
                    const uint8_t value = active
                        ? static_cast<uint8_t>(225U - local / 5U) : 12U;
                    setSection(section, i,
                        decorativeHsv(LedCategory::Finish, hue, 255U, value));
                }
            }
            break;
        }
        case FinishAnimation::Heart: {
            const uint32_t cycle = now % 1650U;
            uint8_t envelope = 12U;
            if (cycle < 100U) envelope = static_cast<uint8_t>(45U + cycle * 210U / 100U);
            else if (cycle < 220U) envelope = static_cast<uint8_t>(255U - (cycle - 100U) * 225U / 120U);
            else if (cycle >= 310U && cycle < 405U) envelope = static_cast<uint8_t>(45U + (cycle - 310U) * 195U / 95U);
            else if (cycle >= 405U && cycle < 560U) envelope = static_cast<uint8_t>(240U - (cycle - 405U) * 220U / 155U);
            const uint16_t center = hw::OuterCount / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint8_t shape = static_cast<uint8_t>(max<int>(70, 255 - distance * 8));
                const RgbwColor rose = decorativeHsv(LedCategory::Finish,
                    static_cast<uint8_t>(247U + distance / 3U), 235U, 255U);
                setOuterVisualPathPixel(path,
                    scaled(rose, static_cast<uint8_t>(envelope * shape / 255U)));
            }
            break;
        }
        case FinishAnimation::ColorSpiral: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t helix = wave8At(now, 13U, path * 19U);
                const uint8_t hue = static_cast<uint8_t>(now / 26U + path * 11U + helix / 6U);
                const uint8_t value = static_cast<uint8_t>(70U + helix * 165U / 255U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Finish, hue, 255U, value));
            }
            break;
        }
        case FinishAnimation::Sparkle: {
            const uint32_t frame = now / 125U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t shimmer = hash8(frame * 137U + path * 71U);
                RgbwColor color = scaled(filament, 42U);
                if (shimmer > 232U) {
                    const uint8_t glint = static_cast<uint8_t>(130U + (shimmer - 232U) * 5U);
                    color = blend(color, RgbwColor(255U, 250U, 225U), glint);
                }
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case FinishAnimation::Champagne: {
            fillSection(LedSection::Center, scaled(gold, 10U));
            for (uint8_t bubble = 0; bubble < 6U; ++bubble) {
                const uint32_t leftRouteQ8 = static_cast<uint32_t>(hw::LeftCount + 5U) << 8U;
                const uint32_t rightRouteQ8 = static_cast<uint32_t>(hw::RightCount + 5U) << 8U;
                const uint32_t stepQ8 = (static_cast<uint64_t>(now) << 8U) / 85U;
                const uint32_t leftPositionQ8 = (stepQ8 + (bubble * 4U << 8U)) % leftRouteQ8;
                const uint32_t rightPositionQ8 =
                    (stepQ8 + ((bubble * 6U + 2U) << 8U)) % rightRouteQ8;
                if (leftPositionQ8 < (static_cast<uint32_t>(hw::LeftCount) << 8U)) {
                    addSectionSubpixel(LedSection::Left, leftPositionQ8,
                        scaled(gold, static_cast<uint8_t>(150U + bubble * 15U)));
                } else {
                    const uint32_t burstQ8 =
                        (stepQ8 + (bubble * 3U << 8U)) %
                        (static_cast<uint32_t>(hw::CenterCount) << 8U);
                    addSectionSubpixel(LedSection::Center, burstQ8,
                        RgbwColor(255U, 248U, 210U), true);
                }
                if (rightPositionQ8 <=
                    (static_cast<uint32_t>(hw::RightCount - 1U) << 8U)) {
                    const uint32_t mirroredQ8 =
                        ((static_cast<uint32_t>(hw::RightCount - 1U) << 8U) - rightPositionQ8);
                    addSectionSubpixel(LedSection::Right, mirroredQ8,
                        scaled(gold, static_cast<uint8_t>(145U + bubble * 16U)));
                } else {
                    const uint32_t burstQ8 =
                        (stepQ8 + (bubble * 4U << 8U)) %
                        (static_cast<uint32_t>(hw::CenterCount) << 8U);
                    const uint32_t centerSpanQ8 =
                        static_cast<uint32_t>(hw::CenterCount) << 8U;
                    const uint32_t mirroredQ8 =
                        (centerSpanQ8 - 256U - burstQ8 + centerSpanQ8) % centerSpanQ8;
                    addSectionSubpixel(LedSection::Center, mirroredQ8,
                        RgbwColor(255U, 248U, 210U));
                }
            }
            break;
        }
        case FinishAnimation::WipeOut: {
            const uint32_t cycle = now % 3600U;
            const uint16_t half = (hw::OuterCount + 1U) / 2U;
            const uint32_t reachQ8 = cycle < 1800U
                ? cycle * half * 256U / 1800U
                : (3600U - cycle) * half * 256U / 1800U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t edge = min<uint16_t>(path, hw::OuterCount - 1U - path);
                const uint32_t edgeQ8 = static_cast<uint32_t>(edge) << 8U;
                if (edgeQ8 >= reachQ8) continue;
                const uint8_t coverage = static_cast<uint8_t>(
                    min<uint32_t>(255U, reachQ8 - edgeQ8));
                const uint8_t amount = static_cast<uint8_t>(path * 255U / (hw::OuterCount - 1U));
                const RgbwColor color = blend(filament, gold, amount);
                setOuterVisualPathPixel(path, scaled(color,
                    static_cast<uint8_t>(coverage *
                        (105U + wave8At(now, 26U, path * 9U) / 2U) / 255U)));
            }
            break;
        }
        case FinishAnimation::Fill: {
            const uint32_t cycle = now % 3900U;
            const uint32_t exact = min<uint32_t>(hw::OuterCount * 255U,
                cycle < 2600U ? cycle * hw::OuterCount * 255U / 2600U
                              : hw::OuterCount * 255U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t start = static_cast<uint32_t>(path) * 255U;
                const uint8_t coverage = exact <= start ? 0U
                    : exact >= start + 255U ? 255U : static_cast<uint8_t>(exact - start);
                if (!coverage) continue;
                const uint8_t shimmer = cycle >= 2600U
                    ? static_cast<uint8_t>(160U + wave8At(now, 18U, path * 15U) / 3U)
                    : 205U;
                setOuterVisualPathPixel(path,
                    scaled(gold, static_cast<uint8_t>(coverage * shimmer / 255U)));
            }
            break;
        }
        case FinishAnimation::Waterfall: {
            const uint32_t routeQ8 = static_cast<uint32_t>(hw::OuterCount + 12U) << 8U;
            const uint32_t phaseQ8 = static_cast<uint32_t>(
                ((static_cast<uint64_t>(now) << 8U) / 58U) % routeQ8);
            for (uint8_t stream = 0; stream < 3U; ++stream) {
                const uint32_t headQ8 = (phaseQ8 + (stream * 14U << 8U)) % routeQ8;
                if (headQ8 >= (static_cast<uint32_t>(hw::OuterCount) << 8U)) continue;
                for (uint8_t tail = 0; tail < 8U; ++tail) {
                    const uint32_t tailQ8 = static_cast<uint32_t>(tail) << 8U;
                    if (headQ8 < tailQ8) continue;
                    const uint8_t hue = static_cast<uint8_t>(145U + stream * 36U + tail * 2U);
                    const uint8_t value = static_cast<uint8_t>(225U - tail * 25U);
                    addOuterVisualPathSubpixel(headQ8 - tailQ8,
                        decorativeHsv(LedCategory::Finish, hue, 255U, value), false);
                }
            }
            break;
        }
        case FinishAnimation::Starburst: {
            const uint32_t cycle = now % 1550U;
            const uint16_t center = hw::OuterCount / 2U;
            const uint32_t radiusQ8 = cycle < 650U
                ? cycle * (center + 4U) * 256U / 650U
                : static_cast<uint32_t>(center + 4U) << 8U;
            const uint8_t fade = cycle < 650U ? 255U
                : static_cast<uint8_t>(max<int>(0, 255 - (cycle - 650U) * 255U / 900U));
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                const uint32_t deltaQ8 = distanceQ8 > radiusQ8
                    ? distanceQ8 - radiusQ8 : radiusQ8 - distanceQ8;
                if (deltaQ8 > (1U << 8U) && distance != 0U) continue;
                const uint8_t value = distance == 0U
                    ? static_cast<uint8_t>(fade / 2U)
                    : q8Falloff(fade, 70U, deltaQ8);
                const RgbwColor color = distance == 0U ? RgbwColor(255U, 255U, 245U)
                    : decorativeHsv(LedCategory::Finish,
                        static_cast<uint8_t>(now / 20U + path * 17U), 255U, 255U);
                setOuterVisualPathPixel(path, scaled(color, value));
            }
            break;
        }
        case FinishAnimation::VictoryLap: {
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 34U, hw::OuterCount);
            const uint16_t gate = hw::LeftCount + hw::CenterCount / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const bool checker = path >= gate - 2U && path <= gate + 2U;
                if (checker) {
                    const bool white = ((path + now / 180U) & 1U) == 0U;
                    setOuterVisualPathPixel(path, scaled(white ? RgbwColor(245U, 245U, 235U) : gold, 70U));
                }
                const uint32_t distanceQ8 = trailingDistanceQ8(headQ8, path, hw::OuterCount);
                if (distanceQ8 > (7U << 8U)) continue;
                const uint8_t value = q8Falloff(250U, 31U, distanceQ8);
                setOuterVisualPathPixel(
                    path, scaled(distanceQ8 < 128U ? green : filament, value));
            }
            break;
        }
        case FinishAnimation::GoldTheater: {
            const uint8_t offset = static_cast<uint8_t>((now / 115U) % 6U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t bulb = static_cast<uint8_t>((path + offset) % 6U);
                const uint8_t value = bulb == 0U ? 245U : bulb == 1U ? 110U : 22U;
                const RgbwColor color = bulb == 0U ? RgbwColor(255U, 245U, 205U) : gold;
                setOuterVisualPathPixel(path, scaled(color, value));
            }
            break;
        }
        case FinishAnimation::RibbonDance: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t first = wave8At(now, 17U, path * 18U);
                const uint8_t second = wave8At(now, 23U, - path * 18U + 128U);
                const uint8_t firstValue = first > 170U ? static_cast<uint8_t>((first - 170U) * 3U) : 0U;
                const uint8_t secondValue = second > 170U ? static_cast<uint8_t>((second - 170U) * 3U) : 0U;
                RgbwColor color = scaled(filament, firstValue);
                color = blend(color, scaled(gold, secondValue),
                              static_cast<uint8_t>(secondValue > firstValue ? 190U : 70U));
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case FinishAnimation::TrophyGlow: {
            const uint8_t breath = static_cast<uint8_t>(105U + wave8At(now, 52U) / 2U);
            const uint16_t half = hw::CenterCount / 2U;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t distance = i < half ? half - 1U - i : i - half;
                uint8_t value = distance < 3U ? 245U
                    : distance < 6U ? 150U : static_cast<uint8_t>(breath / 2U);
                if (i == 2U || i == hw::CenterCount - 3U) value = 95U;
                setSection(LedSection::Center, i, scaled(gold, value));
            }
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t handle = i >= 2U && i <= 7U
                    ? static_cast<uint8_t>(breath * (i == 2U || i == 7U ? 2U : 1U) / 2U) : 14U;
                setSection(LedSection::Left, i, scaled(gold, handle));
                setSection(LedSection::Right, hw::RightCount - 1U - i, scaled(gold, handle));
            }
            break;
        }
        case FinishAnimation::StarGlitter: {
            const uint32_t frame = now / 140U;
            const RgbwColor night = decorativeHsv(LedCategory::Finish, 168U, 210U, 255U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t star = hash8(path * 109U + frame * 31U);
                RgbwColor color = scaled(night, 10U);
                if (star > 236U) {
                    const uint8_t warmth = hash8(path * 53U) & 31U;
                    color = RgbwColor(255U, static_cast<uint8_t>(245U - warmth / 2U),
                                     static_cast<uint8_t>(210U + warmth));
                    color = scaled(color, static_cast<uint8_t>(135U + (star - 236U) * 6U));
                }
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case FinishAnimation::DualComets: {
            const uint32_t cycleQ8 = static_cast<uint32_t>(hw::OuterCount) << 8U;
            const uint32_t firstHeadQ8 = loopingPixelPositionQ8(now, 45U, hw::OuterCount);
            const uint32_t secondHeadQ8 =
                (cycleQ8 - 256U - firstHeadQ8 + cycleQ8) % cycleQ8;
            for (uint8_t tail = 0; tail < 10U; ++tail) {
                const uint8_t value = static_cast<uint8_t>(245U - tail * 23U);
                const uint32_t tailQ8 = static_cast<uint32_t>(tail) << 8U;
                addOuterVisualPathSubpixel(
                    (firstHeadQ8 + cycleQ8 - tailQ8) % cycleQ8,
                    scaled(filament, value));
                addOuterVisualPathSubpixel(
                    (secondHeadQ8 + tailQ8) % cycleQ8, scaled(gold, value));
            }
            break;
        }
        case FinishAnimation::Applause: {
            const uint32_t cycle = now % 1800U;
            const uint16_t half = (hw::OuterCount + 1U) / 2U;
            const bool firstClap = cycle < 650U;
            const bool secondClap = cycle >= 760U && cycle < 1410U;
            if (!firstClap && !secondClap) {
                fillSection(LedSection::Left, scaled(gold, 10U));
                fillSection(LedSection::Center, scaled(gold, 10U));
                fillSection(LedSection::Right, scaled(gold, 10U));
                break;
            }
            const uint32_t clapTime = firstClap ? cycle : cycle - 760U;
            const uint32_t inwardQ8 = min<uint32_t>(
                static_cast<uint32_t>(half - 1U) << 8U,
                clapTime * half * 256U / 650U);
            const uint8_t strength = secondClap ? 220U : 255U;
            for (uint8_t side = 0; side < 2U; ++side) {
                const uint32_t headQ8 = side == 0U
                    ? inwardQ8
                    : (static_cast<uint32_t>(hw::OuterCount - 1U) << 8U) - inwardQ8;
                for (uint8_t tail = 0; tail < 5U; ++tail) {
                    const uint32_t tailQ8 = static_cast<uint32_t>(tail) << 8U;
                    if (side == 0U && headQ8 < tailQ8) continue;
                    const uint32_t pathQ8 = side == 0U ? headQ8 - tailQ8 : headQ8 + tailQ8;
                    addOuterVisualPathSubpixel(pathQ8,
                        scaled(gold, static_cast<uint8_t>(strength - tail * 38U)), false);
                }
            }
            if (inwardQ8 >= (static_cast<uint32_t>(half - 2U) << 8U)) {
                setOuterVisualPathPixel(half - 1U, RgbwColor(255U, 255U, 240U));
                setOuterVisualPathPixel(half, RgbwColor(255U, 255U, 240U));
            }
            break;
        }
        case FinishAnimation::PrismBloom: {
            const uint32_t cycle = now % 3400U;
            const uint16_t center = hw::OuterCount / 2U;
            const uint32_t radiusQ8 = min<uint32_t>(
                static_cast<uint32_t>(center + 4U) << 8U,
                cycle < 1900U ? cycle * (center + 4U) * 256U / 1900U
                              : static_cast<uint32_t>(center + 4U) << 8U);
            const uint8_t hold = cycle < 2600U ? 255U
                : static_cast<uint8_t>(255U - (cycle - 2600U) * 235U / 800U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                if (distanceQ8 > radiusQ8) continue;
                const uint8_t coverage = static_cast<uint8_t>(
                    min<uint32_t>(255U, radiusQ8 - distanceQ8));
                const uint8_t saturation = static_cast<uint8_t>(min<uint16_t>(245U, distance * 16U));
                const uint8_t hue = static_cast<uint8_t>(distance * 15U + (path > center ? 20U : 150U));
                const uint8_t value = static_cast<uint8_t>(
                    hold * (220U - min<uint16_t>(160U, distance * 6U)) / 255U *
                    coverage / 255U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Finish, hue, saturation, value));
            }
            break;
        }
        case FinishAnimation::PixelToast: {
            const uint32_t cycle = now % 3000U;
            const uint32_t riseQ8 = min<uint32_t>(
                static_cast<uint32_t>(hw::CenterCount) << 8U,
                cycle < 1100U ? cycle * hw::CenterCount * 256U / 1100U
                              : static_cast<uint32_t>(hw::CenterCount) << 8U);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint32_t startQ8 = static_cast<uint32_t>(i) << 8U;
                if (startQ8 >= riseQ8) continue;
                const uint8_t coverage = static_cast<uint8_t>(
                    min<uint32_t>(255U, riseQ8 - startQ8));
                const uint8_t crisp = hash8(i * 79U + now / 210U);
                const RgbwColor color = crisp > 220U ? RgbwColor(255U, 245U, 210U) : gold;
                setSection(LedSection::Center, i,
                           scaled(color, static_cast<uint8_t>(
                               coverage * (150U + crisp / 3U) / 255U)));
            }
            if (cycle >= 1100U && cycle < 1600U) {
                const uint32_t popQ8 = (cycle - 1100U) * 5U * 256U / 500U;
                const uint32_t leftQ8 =
                    (static_cast<uint32_t>(hw::LeftCount - 1U) << 8U) - popQ8;
                addSectionSubpixel(LedSection::Left, leftQ8, filament);
                addSectionSubpixel(LedSection::Right, popQ8, filament);
            } else {
                fillSection(LedSection::Left, scaled(filament, 28U));
                fillSection(LedSection::Right, scaled(filament, 28U));
            }
            break;
        }
        case FinishAnimation::CrownChase: {
            const uint8_t jewel = static_cast<uint8_t>((now / 145U) % 5U);
            fillSection(LedSection::Left, scaled(gold, 45U));
            fillSection(LedSection::Right, scaled(gold, 45U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t tooth = static_cast<uint8_t>((i * 5U) / hw::CenterCount);
                const bool crownPeak = (i % 4U) == 1U || (i % 4U) == 2U;
                uint8_t value = crownPeak ? 185U : 85U;
                RgbwColor color = gold;
                if (tooth == jewel && crownPeak) {
                    value = 255U;
                    color = decorativeHsv(LedCategory::Finish,
                        static_cast<uint8_t>(jewel * 51U + now / 35U), 255U, 255U);
                }
                setSection(LedSection::Center, i, scaled(color, value));
            }
            const uint32_t sideMarkerQ8 = loopingPixelPositionQ8(now, 85U, hw::LeftCount);
            addSectionSubpixel(LedSection::Left, sideMarkerQ8,
                RgbwColor(255U, 250U, 220U), true);
            const uint32_t rightMarkerQ8 =
                ((static_cast<uint32_t>(hw::RightCount - 1U) << 8U) - sideMarkerQ8 +
                 (static_cast<uint32_t>(hw::RightCount) << 8U)) %
                (static_cast<uint32_t>(hw::RightCount) << 8U);
            addSectionSubpixel(LedSection::Right, rightMarkerQ8,
                RgbwColor(255U, 250U, 220U), true);
            break;
        }
        case FinishAnimation::CooldownProgress: {
            const uint8_t chamberHeat = temperaturePercent(context.chamberTempC, 20.0f, 70.0f, 25U);
            const uint8_t toolHeat = temperaturePercent(context.activeToolTempC, 30.0f, 260.0f, 35U);
            const uint8_t cooling = static_cast<uint8_t>(100U - max(chamberHeat, toolHeat));
            const RgbwColor chamberColor = temperatureColor(chamberHeat);
            const RgbwColor toolColor = temperatureColor(toolHeat);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t chamberCoverage = progressCoverage(chamberHeat, hw::LeftCount, i);
                const uint8_t toolCoverage = progressCoverage(toolHeat, hw::RightCount, i);
                setSection(LedSection::Left, i,
                           scaled(chamberColor, chamberCoverage ? static_cast<uint8_t>(55U + chamberCoverage * 160U / 255U) : 8U));
                setSection(LedSection::Right, hw::RightCount - 1U - i,
                           scaled(toolColor, toolCoverage ? static_cast<uint8_t>(55U + toolCoverage * 160U / 255U) : 8U));
            }
            const RgbwColor ready = cooling > 70U ? green
                : decorativeHsv(LedCategory::Finish, 145U, 225U, 255U);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(cooling, hw::CenterCount, i);
                setSection(LedSection::Center, i,
                           scaled(ready, coverage ? static_cast<uint8_t>(65U + coverage * 150U / 255U) : 7U));
            }
            break;
        }
        case FinishAnimation::PrintSignature: {
            fillSection(LedSection::Center, scaled(filament, 135U));
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 52U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t distanceQ8 = circularDistanceQ8(headQ8, path, hw::OuterCount);
                if (distanceQ8 > (7U << 8U)) continue;
                const uint8_t value = q8Falloff(235U, 29U, distanceQ8);
                const RgbwColor signature = distanceQ8 < 128U
                    ? RgbwColor(255U, 255U, 245U) : filament;
                setOuterVisualPathPixel(path, scaled(signature, value));
            }
            break;
        }
        case FinishAnimation::SmartApplause: {
            const uint8_t jobScale = static_cast<uint8_t>(min<uint32_t>(100U,
                context.printDurationSec / 180U));
            const uint32_t period = max<uint32_t>(620U, 1050U - jobScale * 4U);
            const uint32_t beat = now % period;
            const bool clap = beat < 85U || (beat >= 180U && beat < 265U);
            const uint8_t value = clap
                ? static_cast<uint8_t>(170U + jobScale * 85U / 100U) : 18U;
            fillSection(LedSection::Left, scaled(gold, value));
            fillSection(LedSection::Right, scaled(gold, value));
            const uint16_t half = hw::CenterCount / 2U;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t distance = i < half ? half - 1U - i : i - half;
                const uint8_t centerValue = clap
                    ? static_cast<uint8_t>(max<int>(45, value - distance * 17)) : 10U;
                setSection(LedSection::Center, i, scaled(gold, centerValue));
            }
            break;
        }
        case FinishAnimation::TakeMe: {
            const uint16_t half = hw::CenterCount / 2U;
            const uint8_t step = static_cast<uint8_t>((now / 180U) % 6U);
            fillSection(LedSection::Left, scaled(green, 48U));
            fillSection(LedSection::Right, scaled(green, 48U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t distance = i < half ? half - 1U - i : i - half;
                const bool arrow = distance < 9U && (distance / 2U) == step;
                setSection(LedSection::Center, i,
                           scaled(green, arrow ? 245U : (distance < 3U ? 105U : 8U)));
            }
            const uint8_t sidePulse = static_cast<uint8_t>(70U + wave8At(now, 42U) / 2U);
            setSection(LedSection::Left, hw::LeftCount - 1U, scaled(green, sidePulse));
            setSection(LedSection::Right, 0U, scaled(green, sidePulse));
            break;
        }
        case FinishAnimation::CoolToTouch: {
            const uint8_t toolHeat = temperaturePercent(context.activeToolTempC, 35.0f, 230.0f, 30U);
            const uint8_t bedHeat = temperaturePercent(context.bedTempC, 30.0f, 100.0f, 25U);
            const uint8_t hottest = max(toolHeat, bedHeat);
            const bool safe = hottest <= 18U;
            const RgbwColor statusColor = safe ? green : temperatureColor(hottest);
            const uint8_t pulse = safe ? static_cast<uint8_t>(70U + wave8At(now, 70U) / 5U)
                : static_cast<uint8_t>(65U + wave8At(now, max<uint8_t>(8U, 34U - hottest / 5U)) * 165U / 255U);
            fillSection(LedSection::Left, scaled(statusColor, pulse));
            fillSection(LedSection::Right, scaled(statusColor, pulse));
            const uint8_t safePercent = static_cast<uint8_t>(100U - hottest);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(safePercent, hw::CenterCount, i);
                setSection(LedSection::Center, i,
                           scaled(statusColor, coverage ? static_cast<uint8_t>(50U + coverage * 170U / 255U) : 6U));
            }
            break;
        }
        case FinishAnimation::LastLayerGlow: {
            const uint16_t half = hw::CenterCount / 2U;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t distance = i < half ? half - 1U - i : i - half;
                const uint8_t ridge = wave8At(now, 35U, distance * 21U);
                setSection(LedSection::Center, i,
                           scaled(filament, static_cast<uint8_t>(105U + ridge / 2U)));
            }
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t shimmerLeft = wave8At(now, 29U, i * 18U);
                const uint8_t shimmerRight = wave8At(now, 31U, - i * 18U);
                setSection(LedSection::Left, i, scaled(filament, static_cast<uint8_t>(35U + shimmerLeft / 3U)));
                setSection(LedSection::Right, i, scaled(filament, static_cast<uint8_t>(35U + shimmerRight / 3U)));
            }
            break;
        }
        case FinishAnimation::GalleryMode: {
            const uint8_t white = static_cast<uint8_t>(85U + wave8At(now, 92U) / 10U);
            fillSection(LedSection::Center, RgbwColor(white, white,
                                                     static_cast<uint8_t>(white * 9U / 10U)));
            const uint8_t side = static_cast<uint8_t>(42U + wave8At(now, 73U) / 10U);
            fillSection(LedSection::Left, scaled(filament, side));
            fillSection(LedSection::Right, scaled(filament, side));
            const uint32_t reflectionQ8 = loopingPixelPositionQ8(now, 160U, hw::CenterCount);
            addSectionSubpixel(LedSection::Center, reflectionQ8,
                RgbwColor(175U, 175U, 165U), true);
            break;
        }
        case FinishAnimation::FilamentFireworks: {
            RgbwColor palette[4];
            for (uint8_t slot = 0; slot < 4U; ++slot) {
                palette[slot] = (context.filamentColorMask & (1U << slot))
                    ? fromRgb(context.filamentColorsRgb[slot])
                    : decorativeHsv(LedCategory::Finish,
                        static_cast<uint8_t>(28U + slot * 61U), 255U, 255U);
                if (max(palette[slot].r, max(palette[slot].g, palette[slot].b)) < 12U) {
                    palette[slot] = decorativeHsv(LedCategory::Finish,
                        static_cast<uint8_t>(28U + slot * 61U), 255U, 255U);
                }
            }
            const uint32_t cycle = now % 2100U;
            const uint32_t epoch = now / 2100U;
            const uint8_t selected = static_cast<uint8_t>(epoch & 3U);
            const uint16_t origin = static_cast<uint16_t>(
                hash8(epoch * 151U + selected * 43U) % hw::OuterCount);
            const uint32_t radiusQ8 = cycle * 19U * 256U / 1500U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t direct = path > origin ? path - origin : origin - path;
                const uint16_t distance = min<uint16_t>(direct, hw::OuterCount - direct);
                const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                const uint32_t deltaQ8 = distanceQ8 > radiusQ8
                    ? distanceQ8 - radiusQ8 : radiusQ8 - distanceQ8;
                if (cycle >= 1500U || deltaQ8 > (2U << 8U)) continue;
                const uint8_t value = static_cast<uint8_t>(max<int>(20,
                    245 - static_cast<int>(cycle * 120U / 1500U) -
                    static_cast<int>((deltaQ8 * 45U) >> 8U)));
                setOuterVisualPathPixel(path, scaled(palette[selected], value));
            }
            break;
        }
        case FinishAnimation::InspectionLight: {
            const uint32_t headQ8 = pingPongPixelPositionQ8(now, 62U, hw::CenterCount);
            fillSection(LedSection::Left, RgbwColor(65U, 65U, 60U));
            fillSection(LedSection::Right, RgbwColor(65U, 65U, 60U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                const uint32_t distanceQ8 = pixelQ8 > headQ8
                    ? pixelQ8 - headQ8 : headQ8 - pixelQ8;
                const uint8_t value = distanceQ8 < (4U << 8U)
                    ? q8Falloff(245U, 48U, distanceQ8) : 58U;
                setSection(LedSection::Center, i,
                           RgbwColor(value, value, static_cast<uint8_t>(value * 9U / 10U)));
            }
            break;
        }
        case FinishAnimation::QuietPride: {
            const uint8_t breath = static_cast<uint8_t>(70U + wave8At(now, 88U) / 8U);
            fillSection(LedSection::Left, scaled(filament, breath));
            fillSection(LedSection::Right, scaled(filament, breath));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t arch = wave8(static_cast<uint8_t>(64U +
                    i * 128U / max<uint16_t>(1U, hw::CenterCount - 1U)));
                setSection(LedSection::Center, i,
                           scaled(gold, static_cast<uint8_t>(95U + arch / 3U)));
            }
            break;
        }
        case FinishAnimation::CalmDone: {
            const uint8_t breath = static_cast<uint8_t>(48U + wave8At(now, 96U) / 7U);
            const uint16_t half = hw::CenterCount / 2U;
            fillSection(LedSection::Left, scaled(filament, breath));
            fillSection(LedSection::Right, scaled(filament, breath));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t distance = i < half ? half - 1U - i : i - half;
                const uint8_t centerGlow = static_cast<uint8_t>(max<int>(54,
                    132 - static_cast<int>(distance) * 8));
                const uint8_t settle = static_cast<uint8_t>(centerGlow + breath / 4U);
                setSection(LedSection::Center, i,
                           blend(scaled(filament, settle), scaled(green, settle), 92U));
            }
            break;
        }
        case FinishAnimation::SilkUnveil: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t foldA = wave8At(now, 31U, path * 17U);
                const uint8_t foldB = wave8At(now, 62U, - path * 9U + 73U);
                const uint8_t sheen = static_cast<uint8_t>(
                    (static_cast<uint16_t>(foldA) * 3U + foldB) / 4U);
                const uint8_t value = static_cast<uint8_t>(38U + sheen * 145U / 255U);
                RgbwColor silk = scaled(filament, value);
                if (sheen > 176U) {
                    const uint8_t pearl = static_cast<uint8_t>((sheen - 176U) * 130U / 79U);
                    silk = blend(silk, RgbwColor(255U, 244U, 220U), pearl);
                }
                setOuterVisualPathPixel(path, silk);
            }
            break;
        }
        case FinishAnimation::GoldenHour: {
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint8_t horizon = static_cast<uint8_t>(
                    distance * 255U / max<uint16_t>(1U, center));
                const uint8_t hue = static_cast<uint8_t>(
                    10U + horizon * 27U / 255U + (now / 85U) / 18U);
                const uint8_t glow = wave8At(now, 85U, path * 5U);
                const uint8_t value = static_cast<uint8_t>(86U + glow * 92U / 255U +
                    (255U - horizon) * 45U / 255U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Finish, hue, 225U, value));
            }
            break;
        }
        case FinishAnimation::Starfall: {
            const RgbwColor night = decorativeHsv(LedCategory::Finish, 166U, 190U, 12U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                setOuterVisualPathPixel(path, night);
            }
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            for (uint8_t star = 0; star < 5U; ++star) {
                const uint16_t travel = center + 7U;
                const uint32_t stepQ8 = static_cast<uint32_t>(
                    (((static_cast<uint64_t>(now) << 8U) / (72U + star * 11U) +
                      (static_cast<uint32_t>(hash8(star * 67U)) << 8U)) %
                     (static_cast<uint32_t>(travel) << 8U)));
                if (stepQ8 > (static_cast<uint32_t>(center) << 8U)) continue;
                const uint32_t rightHeadQ8 =
                    (static_cast<uint32_t>(hw::OuterCount - 1U) << 8U) - stepQ8;
                const RgbwColor starColor = star & 1U
                    ? decorativeHsv(LedCategory::Finish, 33U, 95U, 255U)
                    : RgbwColor(220U, 235U, 255U);
                for (uint8_t tail = 0; tail < 4U; ++tail) {
                    const uint8_t value = static_cast<uint8_t>(245U - tail * 58U);
                    const uint32_t tailQ8 = static_cast<uint32_t>(tail) << 8U;
                    if (stepQ8 >= tailQ8) {
                        addOuterVisualPathSubpixel(stepQ8 - tailQ8,
                            scaled(starColor, value), false);
                    }
                    addOuterVisualPathSubpixel(rightHeadQ8 + tailQ8,
                        scaled(starColor, value), false);
                }
            }
            break;
        }
        case FinishAnimation::SignatureSweep: {
            const uint32_t cycle = now % 3100U;
            const uint32_t ink = min<uint32_t>(hw::CenterCount * 255U,
                cycle * hw::CenterCount * 255U / 2200U);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint32_t start = static_cast<uint32_t>(i) * 255U;
                if (ink <= start) continue;
                const uint8_t coverage = static_cast<uint8_t>(min<uint32_t>(255U, ink - start));
                const uint16_t age = static_cast<uint16_t>(
                    min<uint32_t>(255U, (ink - start) / 2U));
                RgbwColor color = scaled(filament,
                    static_cast<uint8_t>(90U + age * 95U / 255U));
                if (coverage < 255U) color = blend(color, RgbwColor(255U, 252U, 235U), 210U);
                setSection(LedSection::Center, i, scaled(color, coverage));
            }
            const uint8_t seal = static_cast<uint8_t>(62U + wave8At(now, 74U) / 5U);
            fillSection(LedSection::Left, scaled(gold, seal));
            fillSection(LedSection::Right, scaled(gold, seal));
            setSection(LedSection::Left, hw::LeftCount - 1U, scaled(filament, 210U));
            setSection(LedSection::Right, 0U, scaled(filament, 210U));
            break;
        }
        case FinishAnimation::InspectReady: {
            const uint32_t cycle = now % 6000U;
            const uint8_t phase = static_cast<uint8_t>(cycle / 1500U);
            const uint16_t phaseTime = static_cast<uint16_t>(cycle % 1500U);
            constexpr LedSection stages[3] = {
                LedSection::Left, LedSection::Center, LedSection::Right
            };
            fillSection(LedSection::Left, RgbwColor(28U, 28U, 25U));
            fillSection(LedSection::Center, RgbwColor(32U, 32U, 29U));
            fillSection(LedSection::Right, RgbwColor(28U, 28U, 25U));
            if (phase < 3U) {
                const LedSection section = stages[phase];
                const uint16_t count = sectionCount(section);
                const uint32_t headQ8 = min<uint32_t>(
                    static_cast<uint32_t>(count - 1U) << 8U,
                    static_cast<uint32_t>(phaseTime) * count * 256U / 1500U);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                    const uint32_t distanceQ8 = pixelQ8 > headQ8
                        ? pixelQ8 - headQ8 : headQ8 - pixelQ8;
                    if (distanceQ8 > (3U << 8U)) continue;
                    const uint8_t value = q8Falloff(235U, 56U, distanceQ8);
                    setSection(section, i, RgbwColor(value, value,
                                                     static_cast<uint8_t>(value * 9U / 10U)));
                }
            } else {
                fillSection(LedSection::Left, scaled(green, 82U));
                fillSection(LedSection::Right, scaled(green, 82U));
                for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                    const bool check = (i >= 5U && i <= 9U) || (i >= 9U && i <= 16U);
                    const uint8_t value = check ? 220U : 38U;
                    setSection(LedSection::Center, i, scaled(green, value));
                }
            }
            break;
        }
        case FinishAnimation::PrintEcho: {
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            const uint16_t reach = center + 5U;
            const uint32_t phaseQ8 = static_cast<uint32_t>(
                ((static_cast<uint64_t>(now) << 8U) / 58U) %
                (static_cast<uint32_t>(reach + 13U) << 8U));
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t distanceQ8 = static_cast<uint32_t>(
                    path > center ? path - center : center - path) << 8U;
                uint8_t strongest = 8U;
                bool goldEcho = false;
                for (uint8_t echo = 0; echo < 3U; ++echo) {
                    const uint32_t echoOffsetQ8 = static_cast<uint32_t>(echo * 7U) << 8U;
                    if (phaseQ8 < echoOffsetQ8) continue;
                    const uint32_t radiusQ8 = phaseQ8 - echoOffsetQ8;
                    const uint32_t deltaQ8 = distanceQ8 > radiusQ8
                        ? distanceQ8 - radiusQ8 : radiusQ8 - distanceQ8;
                    if (deltaQ8 <= (2U << 8U)) {
                        const uint8_t value = q8Falloff(
                            static_cast<uint8_t>(220U - echo * 40U), 52U, deltaQ8);
                        if (value > strongest) {
                            strongest = value;
                            goldEcho = (echo & 1U) != 0U;
                        }
                    }
                }
                setOuterVisualPathPixel(path, scaled(goldEcho ? gold : filament, strongest));
            }
            break;
        }
        case FinishAnimation::SoftApplause: {
            const uint32_t cycle = now % 3200U;
            const uint16_t half = hw::OuterCount / 2U;
            const uint32_t approachQ8 = min<uint32_t>(
                static_cast<uint32_t>(half) << 8U,
                cycle * half * 256U / 2300U);
            const uint8_t fade = cycle < 2300U ? 255U
                : static_cast<uint8_t>(max<int>(0, 255 - (cycle - 2300U) * 255U / 900U));
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t pixelQ8 = static_cast<uint32_t>(path) << 8U;
                const uint32_t leftDistanceQ8 = pixelQ8 > approachQ8
                    ? pixelQ8 - approachQ8 : approachQ8 - pixelQ8;
                const uint32_t rightHeadQ8 =
                    (static_cast<uint32_t>(hw::OuterCount - 1U) << 8U) - approachQ8;
                const uint32_t rightDistanceQ8 = pixelQ8 > rightHeadQ8
                    ? pixelQ8 - rightHeadQ8 : rightHeadQ8 - pixelQ8;
                const uint32_t distanceQ8 = min(leftDistanceQ8, rightDistanceQ8);
                const uint8_t value = distanceQ8 <= (5U << 8U)
                    ? static_cast<uint8_t>(fade * ((6U << 8U) - distanceQ8) / (6U << 8U))
                    : static_cast<uint8_t>(10U * fade / 255U);
                setOuterVisualPathPixel(path, scaled(gold, value));
            }
            break;
        }
        case FinishAnimation::CooldownAura: {
            const uint8_t toolHeat = temperaturePercent(context.activeToolTempC, 35.0f, 230.0f, 30U);
            const uint8_t bedHeat = temperaturePercent(context.bedTempC, 30.0f, 100.0f, 25U);
            const uint8_t heat = max(toolHeat, bedHeat);
            const RgbwColor hot = temperatureColor(heat);
            const RgbwColor cool = decorativeHsv(LedCategory::Finish, 140U, 220U, 255U);
            const RgbwColor aura = blend(cool, hot, heat);
            const uint16_t divisor = max<uint16_t>(20U, static_cast<uint16_t>(74U - heat / 2U));
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t breath = wave8At(now, divisor, path * 6U);
                const uint8_t value = static_cast<uint8_t>(42U + breath * 100U / 255U + heat / 5U);
                setOuterVisualPathPixel(path, scaled(aura, value));
            }
            break;
        }
        case FinishAnimation::ShowcaseLoop: {
            const uint32_t cycle = now % 12000U;
            const uint8_t segment = static_cast<uint8_t>(cycle / 3000U);
            const uint8_t transition = static_cast<uint8_t>((cycle % 3000U) * 255U / 3000U);
            auto sceneColor = [&](uint8_t scene, uint16_t path) {
                const uint16_t center = (hw::OuterCount - 1U) / 2U;
                const uint16_t distance = path > center ? path - center : center - path;
                switch (scene & 3U) {
                    case 0: {
                        const uint8_t reveal = wave8At(now, 34U, - distance * 13U);
                        return scaled(filament, static_cast<uint8_t>(55U + reveal * 155U / 255U));
                    }
                    case 1: {
                        const uint32_t headQ8 = loopingPixelPositionQ8(now, 76U, hw::OuterCount);
                        const uint32_t aroundQ8 = circularDistanceQ8(
                            headQ8, path, hw::OuterCount);
                        return scaled(gold, aroundQ8 < (7U << 8U)
                            ? q8Falloff(235U, 31U, aroundQ8) : 24U);
                    }
                    case 2: {
                        const uint8_t hue = static_cast<uint8_t>(now / 25U + path * 256U / hw::OuterCount);
                        const uint8_t value = static_cast<uint8_t>(
                            85U + wave8At(now, 25U,
                                path * 256U / hw::OuterCount + path * 7U) / 3U);
                        return decorativeHsv(LedCategory::Finish, hue, 235U, value);
                    }
                    case 3:
                    default: {
                        const uint8_t gallery = static_cast<uint8_t>(75U +
                            wave8At(now, 88U, path * 3U) / 8U);
                        return blend(scaled(filament, gallery),
                                     RgbwColor(235U, 225U, 200U), 105U);
                    }
                }
            };
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const RgbwColor current = sceneColor(segment, path);
                const RgbwColor next = sceneColor(static_cast<uint8_t>(segment + 1U), path);
                const uint8_t eased = wave8(static_cast<uint8_t>(transition / 2U));
                setOuterVisualPathPixel(path, blend(current, next, eased));
            }
            break;
        }
        case FinishAnimation::Count:
        default:
            break;
    }
}

void LedService::renderOther(uint8_t animation, const LedAnimationContext& context) {
    const uint32_t now = context.nowMs;
    switch (static_cast<OtherAnimation>(animation)) {
        case OtherAnimation::Matrix: {
            constexpr LedSection sections[3] = {
                LedSection::Left, LedSection::Center, LedSection::Right,
            };
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = sections[sectionIndex];
                const uint16_t count = sectionCount(section);
                fillSection(section, RgbwColor(0U, 5U, 0U));
                for (uint8_t stream = 0; stream < 3U; ++stream) {
                    const uint16_t route = count + 9U;
                    const uint16_t speed = static_cast<uint16_t>(72U + stream * 21U);
                    const uint32_t headQ8 = static_cast<uint32_t>(
                        (((static_cast<uint64_t>(now) << 8U) / speed) +
                         (static_cast<uint32_t>(hash8(sectionIndex * 79U + stream * 113U)) << 8U)) %
                        (static_cast<uint32_t>(route) << 8U));
                    for (uint8_t tail = 0; tail < 7U; ++tail) {
                        if (headQ8 < (static_cast<uint32_t>(tail) << 8U)) continue;
                        const uint32_t positionQ8 =
                            headQ8 - (static_cast<uint32_t>(tail) << 8U);
                        if (positionQ8 >= (static_cast<uint32_t>(count) << 8U)) continue;
                        const uint8_t value = static_cast<uint8_t>(230U - tail * 31U);
                        addSectionSubpixel(section, positionQ8,
                            tail == 0U ? RgbwColor(75U, 255U, 95U)
                                       : RgbwColor(0U, value, static_cast<uint8_t>(value / 8U)));
                    }
                }
            }
            break;
        }
        case OtherAnimation::Candle: {
            constexpr LedSection sections[3] = {
                LedSection::Left, LedSection::Center, LedSection::Right,
            };
            const uint32_t tick = now / 55U;
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = sections[sectionIndex];
                const uint16_t count = sectionCount(section);
                const uint16_t middle = (count - 1U) / 2U;
                const uint8_t flame = static_cast<uint8_t>(168U +
                    wave8At(now, 81U, sectionIndex * 57U) / 5U);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint16_t distance = i > middle ? i - middle : middle - i;
                    const uint8_t flicker = hash8(tick * 71U + i * 97U + sectionIndex * 443U);
                    const uint8_t shape = static_cast<uint8_t>(max<int>(42,
                        flame - static_cast<int>(distance) * 22 + flicker / 10));
                    setSection(section, i,
                        decorativeHsv(LedCategory::Other,
                            static_cast<uint8_t>(17U + flicker / 32U), 245U, shape));
                }
            }
            break;
        }
        case OtherAnimation::StaticRainbow: {
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t hue = vividSpectrumHue(static_cast<uint8_t>(
                        i * 255U / max<uint16_t>(1U, count - 1U)));
                    setSection(section, i,
                        decorativeHsv(LedCategory::Other, hue, 255U, 175U));
                }
            }
            break;
        }
        case OtherAnimation::NeonClub: {
            const uint16_t beat = static_cast<uint16_t>(now % 640U);
            const uint8_t hit = beat < 95U
                ? static_cast<uint8_t>(255U - beat * 180U / 95U) : 75U;
            const uint8_t active = static_cast<uint8_t>((now / 640U) % 3U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                const uint8_t hue = sectionIndex == 1U ? 132U : 220U;
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t bars = static_cast<uint8_t>((i + now / 86U) % 4U);
                    const uint8_t value = sectionIndex == active
                        ? static_cast<uint8_t>(min<uint16_t>(225U, 48U + hit))
                        : bars == 0U ? 92U : 16U;
                    setSection(section, i,
                        decorativeHsv(LedCategory::Other, hue, 255U, value));
                }
            }
            break;
        }
        case OtherAnimation::Synthwave: {
            const RgbwColor cyan = decorativeHsv(LedCategory::Other, 132U, 240U, 190U);
            const RgbwColor magenta = decorativeHsv(LedCategory::Other, 221U, 240U, 190U);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t depth = static_cast<uint8_t>(
                    i * 255U / max<uint16_t>(1U, hw::LeftCount - 1U));
                setSection(LedSection::Left, i, scaled(magenta,
                    static_cast<uint8_t>(55U + depth / 2U)));
                setSection(LedSection::Right, i, scaled(cyan,
                    static_cast<uint8_t>(182U - depth / 2U)));
            }
            const uint32_t horizonQ8 = loopingPixelPositionQ8(now, 95U, hw::CenterCount);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t amount = static_cast<uint8_t>(
                    i * 255U / max<uint16_t>(1U, hw::CenterCount - 1U));
                RgbwColor color = blend(cyan, magenta, amount);
                const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                const uint32_t distanceQ8 = pixelQ8 > horizonQ8
                    ? pixelQ8 - horizonQ8 : horizonQ8 - pixelQ8;
                const uint8_t grid = ((i + now / 170U) % 5U == 0U) ? 155U : 58U;
                if (distanceQ8 <= (1U << 8U)) color = blend(color,
                    RgbwColor(235U, 95U, 215U), q8Falloff(130U, 105U, distanceQ8));
                setSection(LedSection::Center, i, scaled(color, grid));
            }
            break;
        }
        case OtherAnimation::Jellyfish: {
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                const uint32_t bellQ8 = pingPongPixelPositionQ8(
                    now + sectionIndex * 5U * (105U + sectionIndex * 17U),
                    static_cast<uint16_t>(105U + sectionIndex * 17U), count);
                fillSection(section,
                    decorativeHsv(LedCategory::Other, 176U, 200U, 8U));
                for (uint16_t i = 0; i < count; ++i) {
                    const int32_t trailQ8 = static_cast<int32_t>(bellQ8) -
                        static_cast<int32_t>(i << 8U);
                    if (trailQ8 < -256 || trailQ8 > (5 << 8)) continue;
                    const int16_t trail = static_cast<int16_t>(trailQ8 / 256);
                    const uint8_t value = trailQ8 <= 0
                        ? static_cast<uint8_t>(195 + trailQ8 * 65 / 256)
                        : static_cast<uint8_t>(150 - trailQ8 * 24 / 256);
                    const uint8_t hue = static_cast<uint8_t>(
                        177 + sectionIndex * 13 + trailQ8 * 3 / 256);
                    setSection(section, i,
                        decorativeHsv(LedCategory::Other, hue, 200U, value));
                }
            }
            break;
        }
        case OtherAnimation::Snow: {
            constexpr uint32_t GlobeMs = 12000U;
            const uint32_t phase = now % GlobeMs;
            const uint8_t settled = phase > 9000U
                ? static_cast<uint8_t>((phase - 9000U) * 255U / 3000U) : 0U;
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                fillSection(section,
                    decorativeHsv(LedCategory::Other, 157U, 105U, 10U));
                for (uint8_t flake = 0; flake < 5U; ++flake) {
                    const uint16_t route = count + 5U;
                    const uint32_t routeQ8 = static_cast<uint32_t>(route) << 8U;
                    const uint32_t positionQ8 = static_cast<uint32_t>(
                        (((static_cast<uint64_t>(phase) << 8U) / (118U + flake * 19U) +
                          (static_cast<uint32_t>(hash8(sectionIndex * 91U + flake * 67U)) << 8U)) %
                         routeQ8));
                    if (positionQ8 < (static_cast<uint32_t>(count) << 8U)) {
                        addSectionSubpixel(section, positionQ8,
                            RgbwColor(150U, 195U, 255U));
                    }
                }
                if (settled) {
                    const uint8_t depth = static_cast<uint8_t>(1U + settled * min<uint16_t>(4U, count) / 255U);
                    for (uint8_t i = 0; i < depth; ++i) {
                        setSection(section, count - 1U - i,
                            RgbwColor(105U, 145U, 190U));
                    }
                }
            }
            break;
        }
        case OtherAnimation::Sunset: {
            const uint8_t sunPhase = wave8At(now, 180U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                const uint32_t sunQ8 = static_cast<uint32_t>(sunPhase) *
                    max<uint16_t>(1U, count - 1U) * 256U / 255U;
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t position = static_cast<uint8_t>(
                        i * 255U / max<uint16_t>(1U, count - 1U));
                    const RgbwColor low = decorativeHsv(LedCategory::Other, 6U, 245U, 140U);
                    const RgbwColor high = decorativeHsv(LedCategory::Other, 210U, 210U, 42U);
                    RgbwColor sky = blend(low, high, position);
                    const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                    const uint32_t distanceQ8 = pixelQ8 > sunQ8
                        ? pixelQ8 - sunQ8 : sunQ8 - pixelQ8;
                    if (distanceQ8 <= (2U << 8U)) sky = blend(sky,
                        decorativeHsv(LedCategory::Other, 28U, 215U, 235U),
                        q8Falloff(195U, 60U, distanceQ8));
                    setSection(section, i, sky);
                }
            }
            break;
        }
        case OtherAnimation::Volcano: {
            const uint32_t eruption = now % 4700U;
            fillSection(LedSection::Left,
                decorativeHsv(LedCategory::Other, 2U, 245U, 18U));
            fillSection(LedSection::Right,
                decorativeHsv(LedCategory::Other, 2U, 245U, 18U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t middle = (hw::CenterCount - 1U) / 2U;
                const uint16_t distance = i > middle ? i - middle : middle - i;
                const uint8_t pulse = wave8At(now, 47U, i * 19U);
                const uint8_t value = static_cast<uint8_t>(max<int>(18,
                    185 - static_cast<int>(distance) * 18 + pulse / 7));
                setSection(LedSection::Center, i,
                    decorativeHsv(LedCategory::Other,
                        static_cast<uint8_t>(2U + pulse / 16U), 255U, value));
            }
            if (eruption < 1350U) {
                const uint32_t travelQ8 = eruption * hw::LeftCount * 256U / 1350U;
                for (uint8_t side = 0; side < 2U; ++side) {
                    const LedSection section = side == 0U ? LedSection::Left : LedSection::Right;
                    for (uint8_t spark = 0; spark < 3U; ++spark) {
                        const uint32_t sparkOffsetQ8 = static_cast<uint32_t>(spark * 2U) << 8U;
                        if (travelQ8 < sparkOffsetQ8) continue;
                        const uint32_t positionQ8 = travelQ8 - sparkOffsetQ8;
                        addSectionSubpixel(section, positionQ8,
                            decorativeHsv(LedCategory::Other,
                                static_cast<uint8_t>(12U + spark * 7U), 255U,
                                static_cast<uint8_t>(235U - spark * 55U)));
                    }
                }
            }
            break;
        }
        case OtherAnimation::Techno: {
            const uint8_t step = static_cast<uint8_t>((now / 115U) % 16U);
            const bool downbeat = step == 0U || step == 8U;
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const bool gate = ((i * 3U + step + sectionIndex * 5U) % 8U) < 2U;
                    const uint8_t hue = static_cast<uint8_t>(
                        133U + ((i + sectionIndex) & 1U) * 88U);
                    const uint8_t value = downbeat ? 205U : gate ? 145U : 6U;
                    setSection(section, i,
                        decorativeHsv(LedCategory::Other, hue, 250U, value));
                }
            }
            break;
        }
        case OtherAnimation::DragonBlood: {
            const uint8_t heartbeat = wave8At(now, 39U);
            const uint32_t fissureAQ8 = loopingPixelPositionQ8(now, 86U, hw::OuterCount);
            const uint32_t fissureBQ8 =
                ((static_cast<uint32_t>(hw::OuterCount - 1U) << 8U) -
                 loopingPixelPositionQ8(now, 131U, hw::OuterCount) +
                 (static_cast<uint32_t>(hw::OuterCount) << 8U)) %
                (static_cast<uint32_t>(hw::OuterCount) << 8U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t distanceAQ8 = circularDistanceQ8(
                    fissureAQ8, path, hw::OuterCount);
                const uint32_t distanceBQ8 = circularDistanceQ8(
                    fissureBQ8, path, hw::OuterCount);
                const uint8_t vein = wave8At(now, 57U, path * 31U);
                uint8_t value = static_cast<uint8_t>(42U + heartbeat / 4U + vein / 7U);
                const uint32_t fissureDistanceQ8 = min(distanceAQ8, distanceBQ8);
                if (fissureDistanceQ8 <= (1U << 8U)) {
                    value = static_cast<uint8_t>(3U +
                        min<uint32_t>(15U, fissureDistanceQ8 * 15U / 256U));
                }
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other,
                        static_cast<uint8_t>(vein * 6U / 255U), 255U, value));
            }
            break;
        }
        case OtherAnimation::Aurora: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t curtain = wave8At(now, 83U, path * 9U);
                const uint8_t edge = wave8At(now, 127U, - path * 6U + 103U);
                const uint8_t hue = static_cast<uint8_t>(86U + curtain * 62U / 255U);
                const uint8_t value = static_cast<uint8_t>(20U +
                    static_cast<uint16_t>(curtain) * (100U + edge / 4U) / 255U);
                RgbwColor color = decorativeHsv(LedCategory::Other, hue, 220U, value);
                if (edge > 224U) {
                    color = blend(color,
                        decorativeHsv(LedCategory::Other, 190U, 220U, 155U),
                        static_cast<uint8_t>((edge - 224U) * 5U));
                }
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case OtherAnimation::Cyberpunk: {
            const uint32_t cycle = now % 1800U;
            const uint8_t leftGate = cycle < 480U
                ? static_cast<uint8_t>(255U - cycle * 190U / 480U) : 45U;
            const uint8_t rightGate = cycle >= 900U && cycle < 1380U
                ? static_cast<uint8_t>(255U - (cycle - 900U) * 190U / 480U) : 45U;
            fillSection(LedSection::Left,
                decorativeHsv(LedCategory::Other, 132U, 250U, leftGate));
            fillSection(LedSection::Right,
                decorativeHsv(LedCategory::Other, 224U, 250U, rightGate));
            const uint32_t dataQ8 = loopingPixelPositionQ8(now, 52U, hw::CenterCount);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t grid = ((i + now / 133U) % 4U == 0U) ? 74U : 13U;
                const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                const uint32_t distanceQ8 = pixelQ8 > dataQ8
                    ? pixelQ8 - dataQ8 : dataQ8 - pixelQ8;
                RgbwColor color = decorativeHsv(LedCategory::Other,
                    (i & 1U) ? 132U : 224U, 245U, grid);
                if (distanceQ8 <= (2U << 8U)) color = decorativeHsv(LedCategory::Other,
                    distanceQ8 < 128U ? 31U : 177U, 225U,
                    q8Falloff(225U, 67U, distanceQ8));
                setSection(LedSection::Center, i, color);
            }
            break;
        }
        case OtherAnimation::Nebula: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t cloudA = wave8At(now, 68U, path * 12U);
                const uint8_t cloudB = wave8At(now, 117U, - path * 7U + 43U);
                const uint8_t cloudC = wave8At(now, 181U, path * 4U + 139U);
                const uint8_t density = static_cast<uint8_t>(
                    (static_cast<uint16_t>(cloudA) + cloudB + cloudC) / 3U);
                const RgbwColor violet = decorativeHsv(LedCategory::Other, 196U, 255U, density);
                const RgbwColor magenta = decorativeHsv(LedCategory::Other, 229U, 255U, density);
                RgbwColor color = blend(violet, magenta, cloudB);
                const uint8_t star = hash8(path * 151U + (now / 780U) * 37U);
                if (star > 248U) color = blend(color, RgbwColor(175U, 180U, 225U), 145U);
                setOuterVisualPathPixel(path,
                    scaled(color, static_cast<uint8_t>(40U + density * 135U / 255U)));
            }
            break;
        }
        case OtherAnimation::Submarine: {
            const uint32_t sonarQ8 = loopingPixelPositionQ8(now, 92U, hw::CenterCount);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                const uint32_t distanceQ8 = pixelQ8 > sonarQ8
                    ? pixelQ8 - sonarQ8 : sonarQ8 - pixelQ8;
                const uint8_t value = distanceQ8 <= (4U << 8U)
                    ? q8Falloff(190U, 38U, distanceQ8) : 13U;
                setSection(LedSection::Center, i,
                    decorativeHsv(LedCategory::Other, 103U, 230U, value));
            }
            constexpr LedSection sides[2] = {LedSection::Left, LedSection::Right};
            for (uint8_t sideIndex = 0; sideIndex < 2U; ++sideIndex) {
                const LedSection section = sides[sideIndex];
                const uint16_t count = sectionCount(section);
                fillSection(section,
                    decorativeHsv(LedCategory::Other, 153U, 235U, 12U));
                for (uint8_t bubble = 0; bubble < 4U; ++bubble) {
                    const uint16_t route = count + 5U;
                    const uint32_t rawQ8 = static_cast<uint32_t>(
                        (((static_cast<uint64_t>(now) << 8U) / (145U + bubble * 23U) +
                          (static_cast<uint32_t>(bubble * 4U + sideIndex * 7U) << 8U)) %
                         (static_cast<uint32_t>(route) << 8U)));
                    if (rawQ8 > (static_cast<uint32_t>(count - 1U) << 8U)) continue;
                    const uint32_t positionQ8 = sideIndex == 0U
                        ? (static_cast<uint32_t>(count - 1U) << 8U) - rawQ8
                        : rawQ8;
                    addSectionSubpixel(section, positionQ8,
                        decorativeHsv(LedCategory::Other, 149U, 85U,
                            static_cast<uint8_t>(120U + bubble * 21U)));
                }
            }
            break;
        }
        case OtherAnimation::Pride: {
            constexpr uint8_t PrideHues[6] = {0U, 14U, 31U, 91U, 151U, 211U};
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t wave = wave8At(now, 96U, path * 8U);
                const uint8_t stripe = static_cast<uint8_t>(
                    ((path * 6U / hw::OuterCount) + (wave > 215U ? 1U : 0U)) % 6U);
                const uint8_t value = static_cast<uint8_t>(145U + wave / 7U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, PrideHues[stripe], 255U, value));
            }
            break;
        }
        case OtherAnimation::Plasma: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t fieldA = wave8At(now, 23U, path * 17U);
                const uint8_t fieldB = wave8At(now, 37U, - path * 11U + 79U);
                const uint8_t difference = static_cast<uint8_t>(
                    abs(static_cast<int16_t>(fieldA) - static_cast<int16_t>(fieldB)));
                const uint8_t hue = static_cast<uint8_t>(183U + difference * 78U / 255U);
                const uint8_t value = static_cast<uint8_t>(18U + difference * 210U / 255U);
                RgbwColor color = decorativeHsv(LedCategory::Other, hue, 255U, value);
                if (difference > 238U) color = blend(color, RgbwColor(155U, 175U, 255U), 95U);
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case OtherAnimation::BouncingBalls: {
            constexpr uint8_t BallCount = 5U;
            constexpr uint16_t Periods[BallCount] = {3600U, 4100U, 4700U, 5300U, 6100U};
            constexpr uint16_t Offsets[BallCount] = {0U, 700U, 1400U, 2300U, 3200U};
            constexpr uint8_t Hues[BallCount] = {0U, 48U, 96U, 151U, 207U};
            const uint16_t span = hw::OuterCount - 1U;
            for (uint8_t ball = 0; ball < BallCount; ++ball) {
                const uint16_t phase = static_cast<uint16_t>((now + Offsets[ball]) % Periods[ball]);
                const uint16_t half = Periods[ball] / 2U;
                const bool forward = phase < half;
                const uint16_t local = forward ? phase : phase - half;
                const uint16_t u = static_cast<uint16_t>(
                    static_cast<uint32_t>(local) * 255U / half);
                const uint16_t eased = static_cast<uint16_t>(
                    static_cast<uint32_t>(u) * u * (765U - 2U * u) / 65025U);
                const uint32_t easedQ8 = static_cast<uint32_t>(eased) * span * 256U / 255U;
                const uint32_t positionQ8 = forward
                    ? easedQ8 : (static_cast<uint32_t>(span) << 8U) - easedQ8;
                for (uint8_t trail = 0; trail < 5U; ++trail) {
                    const uint32_t trailQ8 = static_cast<uint32_t>(trail) << 8U;
                    if (forward && positionQ8 < trailQ8) continue;
                    const uint32_t trailPositionQ8 = forward
                        ? positionQ8 - trailQ8 : positionQ8 + trailQ8;
                    addOuterVisualPathSubpixel(trailPositionQ8,
                        decorativeHsv(LedCategory::Other, Hues[ball], 255U,
                            static_cast<uint8_t>(220U - trail * 39U)), false);
                }
            }
            break;
        }
        case OtherAnimation::CopCar: {
            const uint32_t phase = now % 1200U;
            const bool firstBurst = phase < 260U && (phase % 130U) < 72U;
            const bool secondBurst = phase >= 600U && phase < 860U && (phase % 130U) < 72U;
            fillSection(LedSection::Left,
                RgbwColor(firstBurst ? 0U : 0U, firstBurst ? 18U : 0U, firstBurst ? 235U : 10U));
            fillSection(LedSection::Right,
                RgbwColor(secondBurst ? 235U : 10U, 0U, 0U));
            const uint32_t sweepQ8 = loopingPixelPositionQ8(now, 47U, hw::CenterCount);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                const uint32_t distanceQ8 = pixelQ8 > sweepQ8
                    ? pixelQ8 - sweepQ8 : sweepQ8 - pixelQ8;
                const bool blueHalf = i < hw::CenterCount / 2U;
                const uint8_t value = distanceQ8 <= (2U << 8U)
                    ? q8Falloff(180U, 55U, distanceQ8) : 6U;
                setSection(LedSection::Center, i,
                    blueHalf ? RgbwColor(0U, 12U, value) : RgbwColor(value, 0U, 0U));
            }
            break;
        }
        case OtherAnimation::StrobeParty: {
            const uint32_t cycle = now % 760U;
            const uint8_t pulse = cycle < 85U
                ? static_cast<uint8_t>(220U - cycle * 150U / 85U)
                : cycle >= 180U && cycle < 245U
                    ? static_cast<uint8_t>(175U - (cycle - 180U) * 115U / 65U)
                    : 8U;
            const uint8_t baseHue = static_cast<uint8_t>((now / 760U) * 37U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                fillSection(section,
                    decorativeHsv(LedCategory::Other,
                        static_cast<uint8_t>(baseHue + sectionIndex * 73U), 255U,
                        sectionIndex == (now / 760U) % 3U ? pulse : static_cast<uint8_t>(pulse / 3U)));
            }
            break;
        }
        case OtherAnimation::Sunrise: {
            constexpr uint32_t CycleMs = 36000U;
            const uint32_t phase = now % CycleMs;
            const uint8_t rise = phase < 24000U
                ? static_cast<uint8_t>(phase * 255U / 24000U)
                : static_cast<uint8_t>((CycleMs - phase) * 255U / 12000U);
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            const RgbwColor night = decorativeHsv(LedCategory::Other, 174U, 235U, 12U);
            const RgbwColor dawn = decorativeHsv(LedCategory::Other,
                static_cast<uint8_t>(2U + rise * 30U / 255U), 235U,
                static_cast<uint8_t>(75U + rise * 125U / 255U));
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint8_t reach = static_cast<uint8_t>(max<int>(0,
                    static_cast<int>(rise) - static_cast<int>(distance) * 10));
                RgbwColor color = blend(night, dawn, reach);
                if (distance <= 2U && rise > 150U) {
                    color = blend(color, RgbwColor(235U, 190U, 80U),
                        static_cast<uint8_t>((rise - 150U) * (3U - distance) * 255U / (105U * 3U)));
                }
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case OtherAnimation::OceanDepth: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t current = wave8At(now, 121U, path * 6U);
                RgbwColor color = decorativeHsv(LedCategory::Other,
                    static_cast<uint8_t>(153U + current / 18U), 245U,
                    static_cast<uint8_t>(8U + current / 13U));
                for (uint8_t creature = 0; creature < 3U; ++creature) {
                    const uint32_t positionQ8 = loopingPixelPositionQ8(
                        now, static_cast<uint16_t>(173U + creature * 47U),
                        hw::OuterCount, static_cast<uint16_t>(creature * 14U));
                    const uint32_t distanceQ8 = circularDistanceQ8(
                        positionQ8, path, hw::OuterCount);
                    if (distanceQ8 <= (3U << 8U)) {
                        const RgbwColor glow = decorativeHsv(LedCategory::Other,
                            static_cast<uint8_t>(118U + creature * 25U), 165U,
                            q8Falloff(170U, 41U, distanceQ8));
                        color = blend(color, glow,
                            q8Falloff(205U, 48U, distanceQ8));
                    }
                }
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case OtherAnimation::Radiation: {
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            const uint32_t radiusQ8 = static_cast<uint32_t>(
                ((static_cast<uint64_t>(now) << 8U) / 52U) %
                (static_cast<uint32_t>(center + 9U) << 8U));
            const uint8_t warningPulse = static_cast<uint8_t>(25U + wave8At(now, 74U) / 8U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                const uint32_t deltaQ8 = distanceQ8 > radiusQ8
                    ? distanceQ8 - radiusQ8 : radiusQ8 - distanceQ8;
                const uint8_t value = deltaQ8 <= (2U << 8U)
                    ? q8Falloff(220U, 72U, deltaQ8) : warningPulse;
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, 65U, 250U, value));
            }
            break;
        }
        case OtherAnimation::Pastel: {
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t wave = wave8At(now, 118U,
                        sectionIndex * 71U + i * 9U);
                    const uint8_t hue = static_cast<uint8_t>(
                        sectionIndex * 77U + wave / 4U);
                    const uint8_t value = static_cast<uint8_t>(105U + wave / 5U);
                    setSection(section, i,
                        decorativeHsv(LedCategory::Other, hue, 120U, value));
                }
            }
            break;
        }
        case OtherAnimation::Electric: {
            const uint32_t strike = now / 720U;
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 27U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t branch = hash8(strike * 149U + path * 101U);
                const uint32_t distanceQ8 = circularDistanceQ8(headQ8, path, hw::OuterCount);
                uint8_t value = 3U;
                if (distanceQ8 <= (5U << 8U)) value = q8Falloff(220U, 38U, distanceQ8);
                if (branch > 246U) value = max<uint8_t>(value, 145U);
                const RgbwColor blueArc = decorativeHsv(LedCategory::Other, 167U, 245U, value);
                setOuterVisualPathPixel(path,
                    value > 205U ? blend(blueArc, RgbwColor(125U, 160U, 255U), 90U) : blueArc);
            }
            break;
        }
        case OtherAnimation::RainbowPulse: {
            const uint8_t pulse = static_cast<uint8_t>(48U + wave8At(now, 55U) * 157U / 255U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t local = wave8At(now, 74U, i * 6U);
                    setSection(section, i,
                        decorativeSpectrumAt(
                            LedCategory::Other, now, 92U,
                            i * 255U / max<uint16_t>(1U, count - 1U), 255U,
                            static_cast<uint8_t>(static_cast<uint16_t>(pulse) *
                                (190U + local / 4U) / 255U)));
                }
            }
            break;
        }
        case OtherAnimation::Carnival: {
            constexpr uint8_t Hues[3] = {0U, 34U, 157U};
            const uint8_t rotation = static_cast<uint8_t>((now / 1100U) % 3U);
            const uint8_t chase = static_cast<uint8_t>(now / 92U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                const uint8_t hue = Hues[(sectionIndex + rotation) % 3U];
                for (uint16_t i = 0; i < count; ++i) {
                    const bool bulb = ((i + chase) % 5U) < 2U;
                    setSection(section, i,
                        decorativeHsv(LedCategory::Other, hue, 255U,
                            bulb ? 205U : 45U));
                }
            }
            break;
        }
        case OtherAnimation::NeonSign: {
            const uint32_t cycle = now % 6800U;
            constexpr uint8_t Hues[3] = {0U, 96U, 211U};
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint32_t local = (cycle + sectionIndex * 1450U) % 6800U;
                uint8_t value = 0U;
                if (local < 650U) {
                    value = ((local / 90U) & 1U) ? 205U : 18U;
                } else if (local < 4300U) {
                    value = static_cast<uint8_t>(172U + wave8(local / 47U) / 9U);
                } else if (local < 4800U) {
                    value = ((local / 120U) & 1U) ? 115U : 8U;
                }
                fillSection(section,
                    decorativeHsv(LedCategory::Other, Hues[sectionIndex], 255U, value));
            }
            break;
        }
        case OtherAnimation::MotionDetect: {
            const uint32_t age = context.preview
                ? now % 6500U : context.lastTouchAgeMs;
            const uint8_t strength = age < 2200U
                ? static_cast<uint8_t>(255U - age * 235U / 2200U) : 12U;
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            const uint32_t radiusQ8 = age < 2200U
                ? age * (center + 4U) * 256U / 2200U : 0U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                const uint32_t deltaQ8 = distanceQ8 > radiusQ8
                    ? distanceQ8 - radiusQ8 : radiusQ8 - distanceQ8;
                const uint8_t value = age < 2200U && deltaQ8 <= (3U << 8U)
                    ? static_cast<uint8_t>(min<uint16_t>(230U,
                        strength + ((3U << 8U) - deltaQ8) * 32U / 256U)) : 5U;
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, 142U, 175U, value));
            }
            break;
        }
        case OtherAnimation::RetroTv: {
            const uint32_t frame = now / 83U;
            const uint32_t scanlineQ8 = loopingPixelPositionQ8(now, 41U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t noise = hash8(frame * 157U + path * 103U);
                const uint8_t next = hash8(frame * 83U + path * 197U + 41U);
                uint8_t value = static_cast<uint8_t>(28U + noise * 92U / 255U);
                const uint32_t distanceQ8 = circularDistanceQ8(
                    scanlineQ8, path, hw::OuterCount);
                if (distanceQ8 <= (1U << 8U)) value = static_cast<uint8_t>(
                    min<uint16_t>(195U, value + q8Falloff(75U, 55U, distanceQ8)));
                setOuterVisualPathPixel(path,
                    RgbwColor(value,
                        static_cast<uint8_t>(value * (110U + next / 3U) / 195U),
                        static_cast<uint8_t>(value * (85U + noise / 4U) / 195U)));
            }
            break;
        }
        case OtherAnimation::Crystal: {
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                const uint16_t middle = (count - 1U) / 2U;
                for (uint16_t i = 0; i < count; ++i) {
                    const uint16_t folded = i > middle ? count - 1U - i : i;
                    const uint8_t facet = static_cast<uint8_t>((folded * 53U + sectionIndex * 31U) & 0xFFU);
                    const uint8_t glint = wave8At(now, 127U, facet);
                    const uint8_t value = glint > 205U
                        ? static_cast<uint8_t>(95U + (glint - 205U) * 3U) : 38U;
                    const RgbwColor ice = decorativeHsv(LedCategory::Other,
                        static_cast<uint8_t>(158U + facet / 8U), 180U, value);
                    setSection(section, i, glint > 240U
                        ? blend(ice, RgbwColor(170U, 210U, 255U), 105U) : ice);
                }
            }
            break;
        }
        case OtherAnimation::FireAndIce: {
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t flame = wave8At(now, 43U, i * 23U);
                const uint8_t frost = wave8At(now, 71U, - i * 17U + 93U);
                setSection(LedSection::Left, i,
                    decorativeHsv(LedCategory::Other,
                        static_cast<uint8_t>(3U + flame / 13U), 255U,
                        static_cast<uint8_t>(72U + flame / 2U)));
                setSection(LedSection::Right, i,
                    decorativeHsv(LedCategory::Other,
                        static_cast<uint8_t>(145U + frost / 12U), 185U,
                        static_cast<uint8_t>(62U + frost / 2U)));
            }
            const uint8_t collision = wave8At(now, 51U);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t amount = static_cast<uint8_t>(
                    i * 255U / max<uint16_t>(1U, hw::CenterCount - 1U));
                const RgbwColor fire = decorativeHsv(LedCategory::Other, 10U, 255U, 155U);
                const RgbwColor ice = decorativeHsv(LedCategory::Other, 157U, 195U, 145U);
                RgbwColor color = blend(fire, ice, amount);
                const uint16_t midpoint = hw::CenterCount / 2U;
                const uint16_t distance = i > midpoint ? i - midpoint : midpoint - i;
                if (distance <= 2U) color = blend(color, RgbwColor(180U, 185U, 205U),
                    static_cast<uint8_t>((3U - distance) * collision / 3U));
                setSection(LedSection::Center, i, color);
            }
            break;
        }
        case OtherAnimation::LaserGrid: {
            const uint32_t leftBeamQ8 = loopingPixelPositionQ8(now, 53U, hw::CenterCount);
            const uint32_t rightBeamQ8 =
                ((static_cast<uint32_t>(hw::CenterCount - 1U) << 8U) -
                 loopingPixelPositionQ8(now, 79U, hw::CenterCount) +
                 (static_cast<uint32_t>(hw::CenterCount) << 8U)) %
                (static_cast<uint32_t>(hw::CenterCount) << 8U);
            fillSection(LedSection::Left,
                decorativeHsv(LedCategory::Other, 0U, 255U, 24U));
            fillSection(LedSection::Right,
                decorativeHsv(LedCategory::Other, 96U, 255U, 24U));
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                const uint32_t dlQ8 = pixelQ8 > leftBeamQ8
                    ? pixelQ8 - leftBeamQ8 : leftBeamQ8 - pixelQ8;
                const uint32_t drQ8 = pixelQ8 > rightBeamQ8
                    ? pixelQ8 - rightBeamQ8 : rightBeamQ8 - pixelQ8;
                const uint8_t red = dlQ8 <= (2U << 8U)
                    ? q8Falloff(225U, 73U, dlQ8) : 0U;
                const uint8_t green = drQ8 <= (2U << 8U)
                    ? q8Falloff(225U, 73U, drQ8) : 0U;
                const bool crossing = dlQ8 <= (1U << 8U) && drQ8 <= (1U << 8U);
                setSection(LedSection::Center, i, crossing
                    ? RgbwColor(225U, 190U, 70U) : RgbwColor(red, green, 0U));
            }
            break;
        }
        case OtherAnimation::GalaxySpin: {
            const uint16_t core = (hw::OuterCount - 1U) / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > core ? path - core : core - path;
                const uint8_t armA = wave8At(now, 47U, distance * 31U);
                const uint8_t armB = wave8At(now, 47U, - distance * 27U + 128U);
                const uint8_t arm = max<uint8_t>(armA, armB);
                const uint8_t falloff = static_cast<uint8_t>(max<int>(35,
                    255 - static_cast<int>(distance) * 9));
                const uint8_t value = static_cast<uint8_t>(
                    static_cast<uint16_t>(arm) * falloff * 170U / 65025U + 8U);
                RgbwColor color = decorativeHsv(LedCategory::Other,
                    static_cast<uint8_t>(182U + arm / 7U), 220U, value);
                if (distance <= 1U) color = RgbwColor(185U, 160U, 220U);
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case OtherAnimation::CometTwins: {
            const uint32_t firstQ8 = loopingPixelPositionQ8(now, 61U, hw::OuterCount);
            const uint32_t cycleQ8 = static_cast<uint32_t>(hw::OuterCount) << 8U;
            const uint32_t secondQ8 =
                (cycleQ8 - 256U - firstQ8 + cycleQ8) % cycleQ8;
            for (uint8_t comet = 0; comet < 2U; ++comet) {
                const uint32_t headQ8 = comet == 0U ? firstQ8 : secondQ8;
                const int8_t direction = comet == 0U ? 1 : -1;
                const uint8_t hue = comet == 0U ? 132U : 224U;
                for (uint8_t tail = 0; tail < 8U; ++tail) {
                    const uint32_t tailQ8 = static_cast<uint32_t>(tail) << 8U;
                    const uint32_t positionQ8 = direction > 0
                        ? (headQ8 + cycleQ8 - tailQ8) % cycleQ8
                        : (headQ8 + tailQ8) % cycleQ8;
                    addOuterVisualPathSubpixel(positionQ8,
                        decorativeHsv(LedCategory::Other, hue, 255U,
                            static_cast<uint8_t>(225U - tail * 27U)), true);
                }
            }
            break;
        }
        case OtherAnimation::DeepSeaPulse: {
            const uint32_t maximumQ8 = static_cast<uint32_t>(hw::OuterCount / 2U) << 8U;
            const uint32_t edgeDistanceQ8 = min<uint32_t>(
                static_cast<uint32_t>(((static_cast<uint64_t>(now) << 8U) / 82U) %
                    (static_cast<uint32_t>(hw::OuterCount / 2U + 8U) << 8U)),
                maximumQ8);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t nearestEdge = min<uint16_t>(path, hw::OuterCount - 1U - path);
                const uint32_t nearestEdgeQ8 = static_cast<uint32_t>(nearestEdge) << 8U;
                const uint32_t deltaQ8 = nearestEdgeQ8 > edgeDistanceQ8
                    ? nearestEdgeQ8 - edgeDistanceQ8 : edgeDistanceQ8 - nearestEdgeQ8;
                const uint8_t pressure = wave8At(now, 113U, path * 5U);
                const uint8_t value = deltaQ8 <= (3U << 8U)
                    ? q8Falloff(170U, 42U, deltaQ8)
                    : static_cast<uint8_t>(8U + pressure / 16U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, 158U, 245U, value));
            }
            break;
        }
        case OtherAnimation::SolarWind: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t stream = wave8At(now, 2U, path * 23U);
                const uint8_t turbulence = wave8At(now, 71U, path * 13U);
                const uint8_t wind = stream > 118U
                    ? static_cast<uint8_t>((stream - 118U) * 180U / 137U) : 0U;
                const uint8_t value = static_cast<uint8_t>(
                    10U + turbulence / 13U + wind);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other,
                        static_cast<uint8_t>(24U + turbulence / 18U), 235U, value));
            }
            break;
        }
        case OtherAnimation::PixelCircus: {
            const uint8_t act = static_cast<uint8_t>((now / 1800U) % 3U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t hue = static_cast<uint8_t>(
                        sectionIndex * 83U + i * 29U + now / 97U);
                    uint8_t value = 10U;
                    if (sectionIndex == act) {
                        value = ((i + now / 105U) % 4U) == 0U ? 210U : 42U;
                    } else if (((i * 2U + now / 143U + sectionIndex) % 7U) < 2U) {
                        value = 115U;
                    }
                    setSection(section, i,
                        decorativeHsv(LedCategory::Other, hue, 245U, value));
                }
            }
            break;
        }
        case OtherAnimation::MintBreeze: {
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t breeze = wave8At(now, 137U,
                        i * 9U + sectionIndex * 47U);
                    const uint8_t hue = static_cast<uint8_t>(106U + breeze / 18U);
                    const uint8_t value = static_cast<uint8_t>(34U + breeze * 78U / 255U);
                    setSection(section, i,
                        decorativeHsv(LedCategory::Other, hue, 140U, value));
                }
            }
            break;
        }
        case OtherAnimation::RubyScan: {
            const uint32_t headQ8 = pingPongPixelPositionQ8(now, 39U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t pixelQ8 = static_cast<uint32_t>(path) << 8U;
                const uint32_t distanceQ8 = pixelQ8 > headQ8
                    ? pixelQ8 - headQ8 : headQ8 - pixelQ8;
                const uint8_t facet = hash8(path * 89U + 17U);
                uint8_t value = facet > 224U ? 30U : 7U;
                if (distanceQ8 <= (7U << 8U)) value = q8Falloff(220U, 28U, distanceQ8);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other,
                        static_cast<uint8_t>(facet / 64U), 255U, value));
            }
            break;
        }
        case OtherAnimation::ArcadeChase: {
            constexpr uint8_t Hues[4] = {0U, 42U, 96U, 165U};
            const uint16_t shift = static_cast<uint16_t>(now / 71U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t cell = static_cast<uint8_t>((path + shift) % 12U);
                if (cell >= 8U) continue;
                const uint8_t pellet = cell / 2U;
                const uint8_t value = (cell & 1U) ? 105U : 220U;
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, Hues[pellet], 245U, value));
            }
            break;
        }
        case OtherAnimation::Stardust: {
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t background = hash8(path * 97U) > 225U ? 18U : 3U;
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, 189U, 180U, background));
            }
            for (uint8_t dust = 0; dust < 7U; ++dust) {
                const uint32_t routeQ8 = static_cast<uint32_t>(center + 7U) << 8U;
                const uint32_t travelQ8 = static_cast<uint32_t>(
                    (((static_cast<uint64_t>(now) << 8U) / (73U + dust * 11U) +
                      (static_cast<uint32_t>(hash8(dust * 83U)) << 8U)) % routeQ8));
                if (travelQ8 > (static_cast<uint32_t>(center) << 8U)) continue;
                const int16_t direction = (dust & 1U) ? 1 : -1;
                for (uint8_t tail = 0; tail < 4U; ++tail) {
                    const uint32_t tailQ8 = min<uint32_t>(
                        travelQ8, static_cast<uint32_t>(tail) << 8U);
                    const int32_t positionQ8 = static_cast<int32_t>(center << 8U) +
                        direction * static_cast<int32_t>(travelQ8 - tailQ8);
                    if (positionQ8 < 0 || positionQ8 >=
                        static_cast<int32_t>(hw::OuterCount << 8U)) continue;
                    addOuterVisualPathSubpixel(static_cast<uint32_t>(positionQ8),
                        decorativeHsv(LedCategory::Other,
                            static_cast<uint8_t>(28U + dust * 21U), 180U,
                            static_cast<uint8_t>(190U - tail * 43U)), false);
                }
            }
            break;
        }
        case OtherAnimation::IceCave: {
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                const uint16_t middle = (count - 1U) / 2U;
                for (uint16_t i = 0; i < count; ++i) {
                    const uint16_t edge = min<uint16_t>(i, count - 1U - i);
                    const uint8_t crystal = hash8(i * 131U + sectionIndex * 67U);
                    const uint8_t glint = wave8At(now,
                        static_cast<uint16_t>(143U + crystal % 37U), crystal);
                    const uint8_t value = static_cast<uint8_t>(max<int>(20,
                        135 - static_cast<int>(edge) * 18 + (glint > 228U ? 70 : 0)));
                    const uint8_t hue = static_cast<uint8_t>(151U +
                        (i > middle ? 12U : 0U) + crystal / 32U);
                    setSection(section, i,
                        decorativeHsv(LedCategory::Other, hue, 115U, value));
                }
            }
            break;
        }
        case OtherAnimation::FireworkTrail: {
            constexpr uint32_t CycleMs = 5200U;
            const uint32_t phase = now % CycleMs;
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            if (phase < 2300U) {
                const uint32_t headQ8 = phase * center * 256U / 2300U;
                for (uint8_t tail = 0; tail < 8U; ++tail) {
                    const uint32_t tailQ8 = static_cast<uint32_t>(tail) << 8U;
                    if (headQ8 < tailQ8) continue;
                    addOuterVisualPathSubpixel(headQ8 - tailQ8,
                        decorativeHsv(LedCategory::Other, 24U, 225U,
                            static_cast<uint8_t>(225U - tail * 27U)), false);
                }
            } else if (phase < 4000U) {
                const uint32_t radiusQ8 = (phase - 2300U) * center * 256U / 1700U;
                const uint8_t hue = static_cast<uint8_t>((now / CycleMs) * 47U);
                for (int8_t direction = -1; direction <= 1; direction += 2) {
                    const int32_t headQ8 = static_cast<int32_t>(center << 8U) +
                        direction * static_cast<int32_t>(radiusQ8);
                    for (uint8_t tail = 0; tail < 5U; ++tail) {
                        const int32_t positionQ8 = headQ8 -
                            direction * static_cast<int32_t>(tail << 8U);
                        if (positionQ8 < 0 || positionQ8 >=
                            static_cast<int32_t>(hw::OuterCount << 8U)) continue;
                        addOuterVisualPathSubpixel(static_cast<uint32_t>(positionQ8),
                            decorativeHsv(LedCategory::Other,
                                static_cast<uint8_t>(hue + tail * 13U), 245U,
                                static_cast<uint8_t>(220U - tail * 41U)), false);
                    }
                }
            }
            break;
        }
        case OtherAnimation::ChromaRing: {
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 58U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t trailQ8 = trailingDistanceQ8(headQ8, path, hw::OuterCount);
                if (trailQ8 > (17U << 8U)) continue;
                const uint8_t hue = static_cast<uint8_t>(
                    now / 79U + ((trailQ8 * 15U) >> 8U));
                const uint8_t value = q8Falloff(225U, 12U, trailQ8);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, hue, 245U, value));
            }
            break;
        }
        case OtherAnimation::GhostLight: {
            constexpr uint32_t CycleMs = 9000U;
            const uint32_t phase = now % CycleMs;
            if (phase < 6500U) {
                const uint32_t headQ8 = phase * (hw::OuterCount - 1U) * 256U / 6500U;
                const uint8_t envelope = phase < 1200U
                    ? static_cast<uint8_t>(phase * 170U / 1200U)
                    : phase > 5000U
                        ? static_cast<uint8_t>((6500U - phase) * 170U / 1500U) : 170U;
                for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                    const uint32_t pixelQ8 = static_cast<uint32_t>(path) << 8U;
                    const uint32_t distanceQ8 = pixelQ8 > headQ8
                        ? pixelQ8 - headQ8 : headQ8 - pixelQ8;
                    if (distanceQ8 > (7U << 8U)) continue;
                    const uint8_t value = static_cast<uint8_t>(
                        static_cast<uint32_t>(envelope) * ((8U << 8U) - distanceQ8) /
                        (8U << 8U));
                    setOuterVisualPathPixel(path,
                        decorativeHsv(LedCategory::Other, 161U, 70U, value));
                }
            }
            break;
        }
        case OtherAnimation::ToxicWave: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t ooze = wave8At(now, 49U, path * 14U);
                const uint8_t bubbles = wave8At(now, 113U, - path * 23U);
                const RgbwColor acid = decorativeHsv(LedCategory::Other, 71U, 255U,
                    static_cast<uint8_t>(38U + ooze * 145U / 255U));
                const RgbwColor poison = decorativeHsv(LedCategory::Other, 207U, 245U,
                    static_cast<uint8_t>(22U + bubbles * 105U / 255U));
                setOuterVisualPathPixel(path, blend(acid, poison,
                    static_cast<uint8_t>(bubbles * bubbles / 255U)));
            }
            break;
        }
        case OtherAnimation::CopperSpark: {
            const uint32_t epoch = now / 1700U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t ember = wave8At(now, 137U, path * 7U);
                RgbwColor color = decorativeHsv(LedCategory::Other, 20U, 225U,
                    static_cast<uint8_t>(27U + ember / 10U));
                const uint16_t sparkPhase = static_cast<uint16_t>((now +
                    static_cast<uint32_t>(hash8(path * 109U + epoch * 31U)) * 5U) % 1700U);
                if (hash8(path * 73U + epoch * 149U) > 231U && sparkPhase < 360U) {
                    const uint8_t peak = sparkPhase < 120U
                        ? static_cast<uint8_t>(sparkPhase * 255U / 120U)
                        : static_cast<uint8_t>((360U - sparkPhase) * 255U / 240U);
                    color = blend(color,
                        decorativeHsv(LedCategory::Other, 27U, 225U, 225U), peak);
                }
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case OtherAnimation::Blueprint: {
            const uint32_t penQ8 = loopingPixelPositionQ8(now, 67U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const bool major = path % 10U == 0U;
                const bool minor = path % 5U == 0U;
                const uint32_t distanceQ8 = circularDistanceQ8(
                    penQ8, path, hw::OuterCount);
                uint8_t value = major ? 72U : minor ? 38U : 10U;
                if (distanceQ8 <= (2U << 8U)) value = q8Falloff(205U, 62U, distanceQ8);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, 148U, 210U, value));
            }
            break;
        }
        case OtherAnimation::MagmaFlow: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t flowA = wave8At(now, 61U, path * 19U);
                const uint8_t flowB = wave8At(now, 101U, - path * 13U + 91U);
                const uint8_t heat = static_cast<uint8_t>(
                    (static_cast<uint16_t>(flowA) * 2U + flowB) / 3U);
                const uint8_t crack = hash8(path * 97U + (now / 340U) * 17U);
                const uint8_t value = crack > 242U ? 5U
                    : static_cast<uint8_t>(35U + heat * 175U / 255U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other,
                        static_cast<uint8_t>(heat * 29U / 255U), 255U, value));
            }
            break;
        }
        case OtherAnimation::CandyStripe: {
            const RgbwColor cherry = decorativeHsv(LedCategory::Other, 0U, 250U, 220U);
            const RgbwColor cream(225U, 190U, 145U);
            const RgbwColor mint = decorativeHsv(LedCategory::Other, 91U, 235U, 155U);
            const RgbwColor stripeColors[3] = {cherry, cream, mint};
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint32_t stripeQ8 = static_cast<uint32_t>(
                        (((static_cast<uint64_t>(now) << 8U) / 92U +
                          (static_cast<uint32_t>(i * 2U + sectionIndex * 3U) << 8U)) %
                         (15U << 8U)));
                    const uint8_t band = static_cast<uint8_t>(stripeQ8 >> 8U);
                    const uint8_t fraction = static_cast<uint8_t>(stripeQ8 & 0xFFU);
                    const uint8_t currentStripe = band / 5U;
                    const uint8_t nextStripe = static_cast<uint8_t>(((band + 1U) % 15U) / 5U);
                    RgbwColor color = stripeColors[currentStripe];
                    if (currentStripe != nextStripe) {
                        color = blend(color, stripeColors[nextStripe], fraction);
                    }
                    const uint8_t ridge = static_cast<uint8_t>(150U +
                        wave8(static_cast<uint8_t>((stripeQ8 * 17U) >> 8U)) / 4U);
                    setSection(section, i, scaled(color, ridge));
                }
            }
            break;
        }
        case OtherAnimation::QuantumDots: {
            const uint32_t cycle = now / 2200U;
            const uint16_t phase = static_cast<uint16_t>(now % 2200U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t seed = hash8(path * 109U + cycle * 193U);
                const uint16_t local = static_cast<uint16_t>((phase + seed * 7U) % 2200U);
                const uint8_t envelope = local < 420U
                    ? static_cast<uint8_t>(local * 255U / 420U)
                    : local < 1050U
                        ? static_cast<uint8_t>((1050U - local) * 255U / 630U) : 0U;
                const bool occupied = hash8(path * 71U + cycle * 37U) > 174U;
                const uint8_t value = occupied
                    ? static_cast<uint8_t>(8U + static_cast<uint16_t>(envelope) * 205U / 255U)
                    : 3U;
                const uint8_t hue = static_cast<uint8_t>(
                    hash8(path * 131U + cycle * 17U) + now / 211U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, hue, 255U, value));
            }
            const uint16_t tunnel = static_cast<uint16_t>(
                hash8(cycle * 149U + 53U) * hw::OuterCount / 256U);
            setOuterVisualPathPixel(tunnel,
                decorativeHsv(LedCategory::Other, 183U, 255U,
                    static_cast<uint8_t>(95U + wave8(static_cast<uint8_t>(phase * 255U / 2200U)) / 2U)));
            break;
        }
        case OtherAnimation::ShowroomLoop: {
            constexpr uint32_t SceneMs = 3400U;
            const uint32_t cycle = now % (SceneMs * 3U);
            const uint8_t scene = static_cast<uint8_t>(cycle / SceneMs);
            const uint8_t mix = static_cast<uint8_t>((cycle % SceneMs) * 255U / SceneMs);
            auto scenePixel = [&](uint8_t selected, uint16_t path) -> RgbwColor {
                const uint16_t center = (hw::OuterCount - 1U) / 2U;
                const uint16_t distance = path > center ? path - center : center - path;
                switch (selected % 3U) {
                    case 0: {
                        const uint32_t revealQ8 = static_cast<uint32_t>(
                            ((static_cast<uint64_t>(now) << 8U) / 74U) %
                            (static_cast<uint32_t>(center + 8U) << 8U));
                        const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                        const uint32_t deltaQ8 = distanceQ8 > revealQ8
                            ? distanceQ8 - revealQ8 : revealQ8 - distanceQ8;
                        const uint8_t value = deltaQ8 <= (3U << 8U)
                            ? q8Falloff(205U, 54U, deltaQ8) : 13U;
                        return decorativeHsv(LedCategory::Other, 140U, 215U, value);
                    }
                    case 1: {
                        const uint32_t headQ8 = loopingPixelPositionQ8(now, 58U, hw::OuterCount);
                        const uint32_t deltaQ8 = circularDistanceQ8(
                            headQ8, path, hw::OuterCount);
                        const uint8_t value = deltaQ8 <= (6U << 8U)
                            ? q8Falloff(220U, 31U, deltaQ8) : 18U;
                        return decorativeHsv(LedCategory::Other,
                            path < hw::OuterCount / 2U ? 24U : 180U, 255U, value);
                    }
                    default: {
                        const uint8_t sheen = wave8At(now, 97U, path * 5U);
                        const RgbwColor pearl(175U, 170U, 155U);
                        const RgbwColor violet = decorativeHsv(LedCategory::Other, 205U, 210U, 135U);
                        return blend(scaled(violet, static_cast<uint8_t>(68U + sheen / 4U)),
                                     pearl, distance < 5U ? 135U : 30U);
                    }
                }
            };
            const uint8_t eased = wave8(static_cast<uint8_t>(mix / 2U));
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                setOuterVisualPathPixel(path,
                    blend(scenePixel(scene, path), scenePixel(scene + 1U, path), eased));
            }
            break;
        }
        case OtherAnimation::AudioReactive: {
            const uint16_t beatMs = context.audioPlaying ? 460U : 920U;
            const uint16_t beatPhase = static_cast<uint16_t>(now % beatMs);
            const uint8_t attack = beatPhase < 75U
                ? static_cast<uint8_t>(beatPhase * 255U / 75U)
                : static_cast<uint8_t>(max<int>(0,
                    255 - static_cast<int>(beatPhase - 75U) * 255 / (beatMs - 75U)));
            const uint8_t energy = context.audioPlaying
                ? attack : static_cast<uint8_t>(28U + attack / 5U);
            const uint16_t center = (hw::CenterCount - 1U) / 2U;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t distance = i > center ? i - center : center - i;
                const uint8_t band = wave8At(now, 31U, distance * 28U);
                const uint8_t value = static_cast<uint8_t>(12U +
                    static_cast<uint16_t>(band) * (55U + energy * 145U / 255U) / 255U);
                setSection(LedSection::Center, i,
                    decorativeHsv(LedCategory::Other,
                        static_cast<uint8_t>(150U + distance * 10U), 255U, value));
            }
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t threshold = static_cast<uint8_t>(
                    i * 255U / max<uint16_t>(1U, hw::LeftCount - 1U));
                const uint8_t value = energy > threshold
                    ? static_cast<uint8_t>(90U + (energy - threshold) / 2U) : 5U;
                setSection(LedSection::Left, i,
                    decorativeHsv(LedCategory::Other, 224U, 255U, value));
                setSection(LedSection::Right, i,
                    decorativeHsv(LedCategory::Other, 112U, 255U, value));
            }
            break;
        }
        case OtherAnimation::WeatherMood: {
            const uint8_t temperature = temperaturePercent(
                context.chamberTempC, 10.0f, 50.0f, 45U);
            const RgbwColor cold = decorativeHsv(LedCategory::Other, 157U, 205U, 145U);
            const RgbwColor mild = decorativeHsv(LedCategory::Other, 102U, 155U, 165U);
            const RgbwColor warm = decorativeHsv(LedCategory::Other, 18U, 235U, 185U);
            const RgbwColor sky = temperature < 50U
                ? blend(cold, mild, static_cast<uint8_t>(temperature * 255U / 50U))
                : blend(mild, warm, static_cast<uint8_t>((temperature - 50U) * 255U / 50U));
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t cloud = wave8At(now, 183U, path * 8U);
                uint8_t value = static_cast<uint8_t>(48U + cloud * 82U / 255U);
                RgbwColor color = scaled(sky, value);
                if (!context.wifiConnected) {
                    const uint8_t storm = wave8At(now, 43U, - path * 17U);
                    if (storm > 232U) color = blend(color, RgbwColor(135U, 150U, 205U),
                                                    static_cast<uint8_t>((storm - 232U) * 11U));
                }
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case OtherAnimation::ClockAurora: {
            const uint8_t second = context.timeReady
                ? context.secondOfMinute : static_cast<uint8_t>((now / 1000U) % 60U);
            const uint8_t minute = context.timeReady
                ? context.minuteOfHour : static_cast<uint8_t>((now / 60000U) % 60U);
            const uint16_t secondPos = static_cast<uint16_t>(
                second * (hw::OuterCount - 1U) / 59U);
            const uint16_t minutePos = static_cast<uint16_t>(
                minute * (hw::OuterCount - 1U) / 59U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t ribbon = wave8At(now, 127U, path * 10U);
                RgbwColor color = decorativeHsv(LedCategory::Other,
                    static_cast<uint8_t>(88U + ribbon / 4U), 205U,
                    static_cast<uint8_t>(18U + ribbon / 3U));
                const uint16_t secondDistance = path > secondPos ? path - secondPos : secondPos - path;
                const uint16_t minuteDistance = path > minutePos ? path - minutePos : minutePos - path;
                if (minuteDistance <= 1U) {
                    color = blend(color,
                        decorativeHsv(LedCategory::Other, 27U, 185U, 205U),
                        static_cast<uint8_t>(210U - minuteDistance * 75U));
                }
                if (secondDistance == 0U) color = RgbwColor(210U, 205U, 190U);
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case OtherAnimation::FilamentGallery: {
            RgbwColor palette[4];
            constexpr uint8_t fallbackHues[4] = {18U, 105U, 163U, 220U};
            for (uint8_t slot = 0; slot < 4U; ++slot) {
                palette[slot] = (context.filamentColorMask & (1U << slot))
                    ? fromRgb(context.filamentColorsRgb[slot])
                    : decorativeHsv(LedCategory::Other, fallbackHues[slot], 255U, 205U);
                if (palette[slot].r + palette[slot].g + palette[slot].b < 28U) {
                    palette[slot] = decorativeHsv(
                        LedCategory::Other, fallbackHues[slot], 255U, 205U);
                }
            }
            const uint32_t spotlightQ8 = loopingPixelPositionQ8(now, 93U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t slot = min<uint8_t>(3U,
                    static_cast<uint8_t>(path * 4U / hw::OuterCount));
                const uint32_t distanceQ8 = circularDistanceQ8(
                    spotlightQ8, path, hw::OuterCount);
                const uint8_t value = distanceQ8 <= (4U << 8U)
                    ? q8Falloff(215U, 30U, distanceQ8)
                    : slot == (context.activeTool & 3U) ? 115U : 62U;
                setOuterVisualPathPixel(path, scaled(palette[slot], value));
            }
            break;
        }
        case OtherAnimation::Maintenance: {
            const bool telemetryFresh = context.printerTelemetryAgeMs < 15000U;
            const RgbwColor wifi = context.wifiConnected
                ? RgbwColor(0U, 180U, 65U) : RgbwColor(230U, 92U, 0U);
            const RgbwColor printer = context.printerOnline && telemetryFresh
                ? RgbwColor(0U, 180U, 65U) : RgbwColor(230U, 92U, 0U);
            const RgbwColor vent = !context.ventFailsafe
                ? RgbwColor(0U, 180U, 65U) : RgbwColor(230U, 15U, 0U);
            const uint32_t scannerQ8 = loopingPixelPositionQ8(now, 75U, hw::CenterCount);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t value = static_cast<uint8_t>(58U +
                    wave8At(now, 143U, i * 7U) / 4U);
                setSection(LedSection::Left, i, scaled(wifi, value));
                setSection(LedSection::Right, i, scaled(vent, value));
            }
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint32_t pixelQ8 = static_cast<uint32_t>(i) << 8U;
                const uint32_t distanceQ8 = pixelQ8 > scannerQ8
                    ? pixelQ8 - scannerQ8 : scannerQ8 - pixelQ8;
                const uint8_t value = distanceQ8 <= (3U << 8U)
                    ? q8Falloff(205U, 52U, distanceQ8) : 22U;
                setSection(LedSection::Center, i, scaled(printer, value));
            }
            break;
        }
        case OtherAnimation::Calibration: {
            const uint32_t cursorQ8 = loopingPixelPositionQ8(now, 68U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const bool boundary = path == 0U || path == hw::LeftCount ||
                    path == hw::LeftCount + hw::CenterCount || path == hw::OuterCount - 1U;
                const bool major = path % 5U == 0U;
                const bool minor = path % 2U == 0U;
                RgbwColor color = boundary ? RgbwColor(180U, 175U, 160U)
                    : major ? decorativeHsv(LedCategory::Other, 145U, 180U, 120U)
                    : minor ? decorativeHsv(LedCategory::Other, 145U, 205U, 42U)
                    : RgbwColor();
                const uint32_t distanceQ8 = circularDistanceQ8(
                    cursorQ8, path, hw::OuterCount);
                if (distanceQ8 <= (1U << 8U)) {
                    color = decorativeHsv(LedCategory::Other, 18U, 245U,
                        q8Falloff(220U, 80U, distanceQ8));
                }
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case OtherAnimation::HeatmapDemo: {
            const uint8_t bed = temperaturePercent(context.bedTempC, 20.0f, 110.0f, 42U);
            const uint8_t tool = temperaturePercent(context.activeToolTempC, 20.0f, 300.0f, 68U);
            const uint8_t chamber = temperaturePercent(context.chamberTempC, 20.0f, 80.0f, 35U);
            auto renderHeat = [&](LedSection section, uint8_t percent, bool reverse) {
                const uint16_t count = sectionCount(section);
                const RgbwColor heat = temperatureColor(percent);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint16_t logical = reverse ? count - 1U - i : i;
                    const uint8_t coverage = progressCoverage(percent, count, i);
                    setSection(section, logical, scaled(heat,
                        static_cast<uint8_t>(10U + static_cast<uint16_t>(coverage) * 195U / 255U)));
                }
            };
            renderHeat(LedSection::Left, bed, false);
            renderHeat(LedSection::Center, tool, false);
            renderHeat(LedSection::Right, chamber, true);
            break;
        }
        case OtherAnimation::ProductHero: {
            constexpr uint32_t CycleMs = 12000U;
            const uint32_t phase = now % CycleMs;
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                RgbwColor color;
                if (phase < 3200U) {
                    const uint32_t revealQ8 = phase * center * 256U / 3200U;
                    const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                    const uint32_t deltaQ8 = distanceQ8 > revealQ8
                        ? distanceQ8 - revealQ8 : revealQ8 - distanceQ8;
                    const uint8_t value = deltaQ8 <= (4U << 8U)
                        ? q8Falloff(215U, 46U, deltaQ8) : 4U;
                    color = decorativeHsv(LedCategory::Other, 145U, 225U, value);
                } else if (phase < 7600U) {
                    const uint8_t amount = static_cast<uint8_t>(
                        path * 255U / max<uint16_t>(1U, hw::OuterCount - 1U));
                    const RgbwColor cyan = decorativeHsv(LedCategory::Other, 143U, 235U, 165U);
                    const RgbwColor orange = decorativeHsv(LedCategory::Other, 18U, 245U, 190U);
                    const uint8_t sheen = wave8At(now, 74U, - distance * 17U);
                    color = scaled(blend(cyan, orange, amount),
                                   static_cast<uint8_t>(80U + sheen * 100U / 255U));
                } else {
                    const uint8_t settle = wave8At(now, 162U);
                    const RgbwColor warm(195U, 175U, 135U);
                    const RgbwColor cyan = decorativeHsv(LedCategory::Other, 143U, 170U, 130U);
                    color = blend(scaled(cyan, static_cast<uint8_t>(65U + settle / 5U)),
                                  warm, distance < 6U ? 150U : 38U);
                }
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case OtherAnimation::NightLight: {
            const uint8_t breath = wave8At(now, 310U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                const uint16_t middle = (count - 1U) / 2U;
                for (uint16_t i = 0; i < count; ++i) {
                    const uint16_t distance = i > middle ? i - middle : middle - i;
                    const uint8_t value = static_cast<uint8_t>(max<int>(12,
                        47 + breath / 12 - static_cast<int>(distance) * 3));
                    setSection(section, i,
                        decorativeHsv(LedCategory::Other, 17U, 215U, value));
                }
            }
            break;
        }
        case OtherAnimation::FocusMode: {
            const uint8_t breath = wave8At(now, 235U);
            const uint16_t middle = (hw::CenterCount - 1U) / 2U;
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint16_t distance = i > middle ? i - middle : middle - i;
                const uint8_t value = static_cast<uint8_t>(max<int>(20,
                    118 + breath / 9 - static_cast<int>(distance) * 9));
                setSection(LedSection::Center, i,
                    decorativeHsv(LedCategory::Other, 148U, 145U, value));
            }
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t edge = static_cast<uint8_t>(
                    18U + i * 22U / max<uint16_t>(1U, hw::LeftCount - 1U));
                setSection(LedSection::Left, i,
                    decorativeHsv(LedCategory::Other, 151U, 190U, edge));
                setSection(LedSection::Right, i,
                    decorativeHsv(LedCategory::Other, 151U, 190U, edge));
            }
            break;
        }
        case OtherAnimation::PartyLock: {
            constexpr uint32_t CycleMs = 2800U;
            const uint32_t phase = now % CycleMs;
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            const uint32_t gateQ8 = phase < 1500U
                ? phase * center * 256U / 1500U
                : static_cast<uint32_t>(center) << 8U;
            const uint8_t release = phase < 1500U ? 0U
                : phase < 2050U
                    ? static_cast<uint8_t>((phase - 1500U) * 255U / 550U)
                    : static_cast<uint8_t>(max<int>(0,
                        255 - static_cast<int>(phase - 2050U) * 255 / 750));
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t nearestEdge = min<uint16_t>(path, hw::OuterCount - 1U - path);
                const uint32_t nearestEdgeQ8 = static_cast<uint32_t>(nearestEdge) << 8U;
                const uint32_t deltaQ8 = nearestEdgeQ8 > gateQ8
                    ? nearestEdgeQ8 - gateQ8 : gateQ8 - nearestEdgeQ8;
                uint8_t value = deltaQ8 <= (3U << 8U)
                    ? q8Falloff(190U, 45U, deltaQ8) : 7U;
                if (release) value = max<uint8_t>(value,
                    static_cast<uint8_t>(release * (55U + hash8(path * 73U) % 166U) / 255U));
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other,
                        static_cast<uint8_t>(now / 19U + path * 23U), 255U, value));
            }
            break;
        }
        case OtherAnimation::RetroTerminal: {
            const uint16_t cursor = static_cast<uint16_t>((now / 64U) % hw::OuterCount);
            const uint32_t row = now / 920U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t trail = static_cast<uint16_t>(
                    (cursor + hw::OuterCount - path) % hw::OuterCount);
                const bool glyph = hash8(path * 83U + row * 41U) > 220U;
                uint8_t value = glyph ? 48U : 7U;
                if (trail <= 5U) value = static_cast<uint8_t>(220U - trail * 37U);
                setOuterVisualPathPixel(path, RgbwColor(0U, value,
                    static_cast<uint8_t>(value / 11U)));
            }
            break;
        }
        case OtherAnimation::PlasmaCore: {
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            const uint8_t core = wave8At(now, 39U);
            const uint32_t shellQ8 = static_cast<uint32_t>(
                ((static_cast<uint64_t>(now) << 8U) / 57U) %
                (static_cast<uint32_t>(center + 7U) << 8U));
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                const uint32_t shellDistanceQ8 = distanceQ8 > shellQ8
                    ? distanceQ8 - shellQ8 : shellQ8 - distanceQ8;
                const uint8_t field = wave8At(now, 87U, distance * 21U);
                uint8_t value = static_cast<uint8_t>(18U + field / 7U);
                if (distance <= 4U) value = max<uint8_t>(value,
                    static_cast<uint8_t>(215U - distance * 38U + core / 10U));
                if (shellDistanceQ8 <= (2U << 8U)) value = max<uint8_t>(value,
                    q8Falloff(165U, 55U, shellDistanceQ8));
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other,
                        static_cast<uint8_t>(187U + field / 9U), 255U, value));
            }
            break;
        }
        case OtherAnimation::StatusMirror: {
            const bool telemetryFresh = context.printerTelemetryAgeMs < 15000U;
            const bool healthy = context.printerOnline && telemetryFresh && !context.ventFailsafe;
            const RgbwColor status = healthy
                ? RgbwColor(0U, 190U, 92U)
                : context.ventFailsafe ? RgbwColor(230U, 18U, 0U)
                                      : RgbwColor(235U, 105U, 0U);
            const uint8_t progress = min<uint8_t>(context.progress, 100U);
            for (uint16_t i = 0; i < hw::CenterCount; ++i) {
                const uint8_t coverage = progressCoverage(progress, hw::CenterCount, i);
                setSection(LedSection::Center, i,
                    scaled(status, static_cast<uint8_t>(9U + coverage * 196U / 255U)));
            }
            const uint8_t breath = wave8At(now, healthy ? 143U : 61U);
            for (uint16_t i = 0; i < hw::LeftCount; ++i) {
                const uint8_t value = static_cast<uint8_t>(45U + breath / 4U);
                setSection(LedSection::Left, i, scaled(status, value));
                setSection(LedSection::Right, i, scaled(status, value));
            }
            break;
        }
        case OtherAnimation::TimeBreath: {
            const uint8_t second = context.timeReady
                ? context.secondOfMinute : static_cast<uint8_t>((now / 1000U) % 60U);
            const uint8_t minute = context.timeReady
                ? context.minuteOfHour : static_cast<uint8_t>((now / 60000U) % 60U);
            const uint16_t secondMs = now % 1000U;
            const uint16_t withinMinute = static_cast<uint16_t>(second) * 1000U + secondMs;
            const uint8_t breath = wave8(static_cast<uint8_t>(withinMinute * 255UL / 60000UL));
            const uint8_t baseHue = static_cast<uint8_t>(minute * 255U / 60U);
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    const uint8_t local = wave8At(now, 171U,
                        i * 9U + sectionIndex * 37U);
                    const uint8_t value = static_cast<uint8_t>(35U + breath / 3U + local / 8U);
                    setSection(section, i,
                        decorativeHsv(LedCategory::Other,
                            static_cast<uint8_t>(baseHue + sectionIndex * 18U), 165U, value));
                }
            }
            break;
        }
        case OtherAnimation::SectionDemo: {
            const uint32_t markerQ8 = loopingPixelPositionQ8(now, 82U, hw::OuterCount);
            constexpr uint8_t hues[3] = {165U, 89U, 0U};
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = VisualOuterSections[sectionIndex];
                const uint16_t count = sectionCount(section);
                for (uint16_t i = 0; i < count; ++i) {
                    setSection(section, i,
                        decorativeHsv(LedCategory::Other, hues[sectionIndex], 245U, 85U));
                }
            }
            for (uint8_t tail = 0; tail < 4U; ++tail) {
                const uint32_t cycleQ8 = static_cast<uint32_t>(hw::OuterCount) << 8U;
                const uint32_t pathQ8 = (markerQ8 + cycleQ8 -
                    (static_cast<uint32_t>(tail) << 8U)) % cycleQ8;
                addOuterVisualPathSubpixel(pathQ8, RgbwColor(
                    static_cast<uint8_t>(210U - tail * 47U),
                    static_cast<uint8_t>(205U - tail * 47U),
                    static_cast<uint8_t>(190U - tail * 43U)), true);
            }
            break;
        }
        case OtherAnimation::CinemaIdle: {
            const uint32_t projectorQ8 = loopingPixelPositionQ8(now, 104U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t distanceQ8 = circularDistanceQ8(
                    projectorQ8, path, hw::OuterCount);
                const bool frameLine = ((path + now / 280U) % 8U) == 0U;
                const uint8_t base = frameLine ? 8U : 18U;
                uint8_t value = base;
                if (distanceQ8 <= (8U << 8U)) value = max<uint8_t>(
                    value, q8Falloff(180U, 20U, distanceQ8));
                const uint8_t hue = path < hw::LeftCount ||
                    path >= hw::LeftCount + hw::CenterCount ? 250U : 17U;
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, hue, 225U, value));
            }
            break;
        }
        case OtherAnimation::LuxuryAmbient: {
            const RgbwColor gold = decorativeHsv(LedCategory::Other, 25U, 185U, 145U);
            const RgbwColor sapphire = decorativeHsv(LedCategory::Other, 162U, 215U, 115U);
            const RgbwColor pearl(155U, 145U, 125U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t foldA = wave8At(now, 181U, path * 7U);
                const uint8_t foldB = wave8At(now, 263U, - path * 5U + 89U);
                const uint8_t amount = static_cast<uint8_t>(
                    (static_cast<uint16_t>(foldA) + foldB) / 2U);
                RgbwColor color = blend(sapphire, gold, amount);
                const uint8_t sheen = foldA > 232U
                    ? static_cast<uint8_t>((foldA - 232U) * 7U) : 0U;
                color = blend(scaled(color, static_cast<uint8_t>(62U + amount / 4U)),
                              pearl, sheen);
                setOuterVisualPathPixel(path, color);
            }
            break;
        }
        case OtherAnimation::SpectrumScanner: {
            const uint32_t headQ8 = loopingPixelPositionQ8(now, 48U, hw::OuterCount);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint32_t trailQ8 = trailingDistanceQ8(headQ8, path, hw::OuterCount);
                if (trailQ8 > (15U << 8U)) {
                    setOuterVisualPathPixel(path, RgbwColor(2U, 2U, 2U));
                    continue;
                }
                const uint8_t hue = static_cast<uint8_t>(
                    min<uint32_t>(255U, trailQ8 * 255U / (15U << 8U)));
                const uint8_t value = trailQ8 < 128U
                    ? 220U : q8Falloff(190U, 10U, trailQ8);
                const uint8_t saturation = trailQ8 < 128U ? 35U : 250U;
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, hue, saturation, value));
            }
            break;
        }
        case OtherAnimation::CalmDown: {
            constexpr uint32_t CycleMs = 8400U;
            const uint32_t phase = now % CycleMs;
            const uint8_t envelope = phase < 3400U
                ? static_cast<uint8_t>(phase * 255U / 3400U)
                : phase < 6800U
                    ? static_cast<uint8_t>((6800U - phase) * 255U / 3400U) : 0U;
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint8_t spatial = static_cast<uint8_t>(max<int>(70,
                    255 - static_cast<int>(distance) * 7));
                const uint8_t value = static_cast<uint8_t>(18U +
                    static_cast<uint16_t>(envelope) * spatial * 92U / 65025U);
                const uint8_t hue = static_cast<uint8_t>(112U + distance * 2U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, hue, 165U, value));
            }
            break;
        }
        case OtherAnimation::Meditation: {
            constexpr uint32_t CycleMs = 10000U;
            const uint32_t phase = now % CycleMs;
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            const uint32_t radiusQ8 = phase < 4000U
                ? phase * center * 256U / 4000U
                : phase < 8000U
                    ? (8000U - phase) * center * 256U / 4000U : 0U;
            const uint8_t rest = phase < 8000U ? 255U : 0U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                const uint32_t deltaQ8 = distanceQ8 > radiusQ8
                    ? distanceQ8 - radiusQ8 : radiusQ8 - distanceQ8;
                const uint8_t value = !rest ? 2U : deltaQ8 <= (5U << 8U)
                    ? q8Falloff(145U, 24U, deltaQ8) : 6U;
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, 118U, 135U, value));
            }
            break;
        }
        case OtherAnimation::Bioluminescence: {
            const uint32_t epoch = now / 3600U;
            const uint32_t phase = now % 3600U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t current = wave8At(now, 221U, path * 5U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, 157U, 225U,
                        static_cast<uint8_t>(4U + current / 18U)));
            }
            for (uint8_t bloom = 0; bloom < 4U; ++bloom) {
                const uint16_t origin = static_cast<uint16_t>(
                    hash8(epoch * 61U + bloom * 97U) * hw::OuterCount / 256U);
                const uint32_t radiusQ8 =
                    ((phase + bloom * 730U) % 3600U) * 9U * 256U / 3600U;
                const uint8_t fade = static_cast<uint8_t>(
                    220U - min<uint32_t>(180U, radiusQ8 * 20U / 256U));
                for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                    const uint16_t distance = path > origin ? path - origin : origin - path;
                    const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                    const uint32_t deltaQ8 = distanceQ8 > radiusQ8
                        ? distanceQ8 - radiusQ8 : radiusQ8 - distanceQ8;
                    if (deltaQ8 > (2U << 8U)) continue;
                    const uint8_t value = static_cast<uint8_t>(
                        fade * ((3U << 8U) - deltaQ8) / (3U << 8U));
                    setOuterVisualPathPixel(path,
                        decorativeHsv(LedCategory::Other,
                            static_cast<uint8_t>(118U + bloom * 14U), 205U, value));
                }
            }
            break;
        }
        case OtherAnimation::LiquidGlass: {
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t causticA = wave8At(now, 97U, path * 11U);
                const uint8_t causticB = wave8At(now, 151U, - path * 17U + 73U);
                const uint8_t crossing = static_cast<uint8_t>(
                    255U - min<uint16_t>(255U,
                        static_cast<uint16_t>(abs(static_cast<int>(causticA) - causticB)) * 2U));
                const uint8_t value = static_cast<uint8_t>(28U +
                    (static_cast<uint16_t>(causticA) + causticB) / 7U + crossing / 8U);
                const uint8_t saturation = static_cast<uint8_t>(115U - crossing / 4U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other,
                        static_cast<uint8_t>(148U + causticB / 16U), saturation, value));
            }
            break;
        }
        case OtherAnimation::EmberRoom: {
            const uint32_t tick = now / 95U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t coal = wave8At(now, 183U, path * 9U);
                const uint8_t texture = hash8(path * 101U + tick * 23U);
                const uint8_t swell = wave8At(now, 337U, - path * 4U);
                const uint8_t value = static_cast<uint8_t>(28U + coal / 6U + swell / 8U + texture / 18U);
                const uint8_t hue = static_cast<uint8_t>(
                    1U + max<uint8_t>(coal, swell) * 24U / 255U);
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, hue, 255U, value));
            }
            break;
        }
        case OtherAnimation::NeonRain: {
            constexpr LedSection sections[3] = {
                LedSection::Left, LedSection::Center, LedSection::Right,
            };
            for (uint8_t sectionIndex = 0; sectionIndex < 3U; ++sectionIndex) {
                const LedSection section = sections[sectionIndex];
                const uint16_t count = sectionCount(section);
                fillSection(section, decorativeHsv(LedCategory::Other, 175U, 235U, 3U));
                for (uint8_t drop = 0; drop < 4U; ++drop) {
                    const uint16_t route = count + 8U;
                    const uint16_t speed = static_cast<uint16_t>(58U + drop * 13U);
                    const uint32_t headQ8 = static_cast<uint32_t>(
                        (((static_cast<uint64_t>(now) << 8U) / speed) +
                         (static_cast<uint32_t>(hash8(sectionIndex * 79U + drop * 113U)) << 8U)) %
                        (static_cast<uint32_t>(route) << 8U));
                    for (uint8_t tail = 0; tail < 6U; ++tail) {
                        if (headQ8 < (static_cast<uint32_t>(tail) << 8U)) continue;
                        const uint32_t positionQ8 =
                            headQ8 - (static_cast<uint32_t>(tail) << 8U);
                        if (positionQ8 >= (static_cast<uint32_t>(count) << 8U)) continue;
                        addSectionSubpixel(section, positionQ8,
                            decorativeHsv(LedCategory::Other,
                                static_cast<uint8_t>(sectionIndex * 75U + drop * 29U + now / 81U),
                                255U, static_cast<uint8_t>(210U - tail * 34U)));
                    }
                }
            }
            break;
        }
        case OtherAnimation::SolarEclipse: {
            constexpr uint32_t CycleMs = 11000U;
            const uint32_t phase = now % CycleMs;
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            const int32_t moonQ8 = static_cast<int32_t>(
                phase * (hw::OuterCount + 12U) * 256U / CycleMs) - (6 << 8);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t solarDistance = path > center ? path - center : center - path;
                const uint32_t moonDistanceQ8 = static_cast<uint32_t>(abs(
                    static_cast<int32_t>(path << 8U) - moonQ8));
                uint8_t value = static_cast<uint8_t>(max<int>(4,
                    175 - static_cast<int>(solarDistance) * 6));
                if (moonDistanceQ8 <= (3U << 8U)) {
                    value = moonDistanceQ8 > (2U << 8U)
                        ? static_cast<uint8_t>(1U +
                            (moonDistanceQ8 - (2U << 8U)) * 104U / 256U)
                        : 1U;
                } else if (moonDistanceQ8 <= (7U << 8U)) {
                    const uint32_t coronaDistanceQ8 = moonDistanceQ8 > (4U << 8U)
                        ? moonDistanceQ8 - (4U << 8U) : 0U;
                    value = max<uint8_t>(value, q8Falloff(
                        205U, 33U, coronaDistanceQ8));
                }
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, 23U, 245U, value));
            }
            break;
        }
        case OtherAnimation::CrystalPrism: {
            constexpr uint32_t CycleMs = 7200U;
            const uint32_t phase = now % CycleMs;
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            const uint32_t spreadQ8 = phase < 3000U
                ? phase * center * 256U / 3000U
                : phase < 6000U
                    ? (6000U - phase) * center * 256U / 3000U : 0U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint32_t distanceQ8 = static_cast<uint32_t>(distance) << 8U;
                if (phase >= 6000U) {
                    const uint8_t fade = static_cast<uint8_t>((CycleMs - phase) * 120U / 1200U);
                    setOuterVisualPathPixel(path, distance <= 2U
                        ? RgbwColor(fade, fade, fade) : RgbwColor());
                    continue;
                }
                if (distanceQ8 > spreadQ8 + (2U << 8U)) continue;
                const uint8_t hue = static_cast<uint8_t>(
                    distance * 255U / max<uint16_t>(1U, center));
                const uint8_t saturation = spreadQ8 < (3U << 8U) ? 25U : 240U;
                uint8_t value = distanceQ8 <= spreadQ8
                    ? static_cast<uint8_t>(95U + distance * 105U / max<uint16_t>(1U, center))
                    : 35U;
                if (distanceQ8 > spreadQ8) {
                    value = static_cast<uint8_t>(value *
                        (spreadQ8 + (2U << 8U) - distanceQ8) / (2U << 8U));
                }
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, hue, saturation, value));
            }
            break;
        }
        case OtherAnimation::RoyalAurora: {
            const uint8_t ceremony = static_cast<uint8_t>((now / 4200U) % 3U);
            constexpr uint8_t royalHues[3] = {27U, 205U, 116U};
            const uint16_t center = (hw::OuterCount - 1U) / 2U;
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint16_t distance = path > center ? path - center : center - path;
                const uint8_t curtain = wave8At(now, 151U, distance * 13U);
                const uint8_t heraldry = static_cast<uint8_t>((path / 3U + ceremony) % 3U);
                const uint8_t hue = royalHues[heraldry];
                uint8_t value = static_cast<uint8_t>(45U + curtain * 75U / 255U);
                if (distance <= 2U) {
                    value = static_cast<uint8_t>(205U - distance * 45U);
                } else if (((path + now / 130U) % 17U) == 0U) {
                    value = 180U;
                }
                setOuterVisualPathPixel(path,
                    decorativeHsv(LedCategory::Other, hue, 215U, value));
            }
            break;
        }
        case OtherAnimation::DataStream: {
            constexpr uint8_t PacketLength = 10U;
            const uint16_t shift = static_cast<uint16_t>(now / 52U);
            for (uint16_t path = 0; path < hw::OuterCount; ++path) {
                const uint8_t cell = static_cast<uint8_t>((path + shift) % 17U);
                if (cell >= PacketLength) {
                    setOuterVisualPathPixel(path, RgbwColor(0U, 2U, 4U));
                    continue;
                }
                RgbwColor color;
                uint8_t value = 0U;
                if (cell < 2U) {
                    color = decorativeHsv(LedCategory::Other, 142U, 245U, 220U);
                    value = static_cast<uint8_t>(220U - cell * 35U);
                } else if (cell < 8U) {
                    const uint8_t bit = hash8((path / 17U) * 97U + cell * 43U + shift / 17U);
                    color = decorativeHsv(LedCategory::Other, 164U, 235U, 165U);
                    value = bit > 127U ? 165U : 42U;
                } else {
                    color = decorativeHsv(LedCategory::Other, 221U, 235U, 205U);
                    value = static_cast<uint8_t>(205U - (cell - 8U) * 45U);
                }
                setOuterVisualPathPixel(path, scaled(color, value));
            }
            break;
        }
        case OtherAnimation::Count:
        default:
            break;
    }
}

void LedService::applyInsidePolicy(const AppSettings& settings) {
    if (settings.insideColorStyle == InsideColorStyle::White) {
        fillSection(LedSection::Inside, RgbwColor(0, 0, 0, 255));
        return;
    }

    const LedRuntimeState system = captureLedRuntimeState();
    const uint32_t now = millis();
    for (uint16_t i = 0; i < hw::InsideCount; ++i) {
        const uint16_t outerCenter = static_cast<uint16_t>(i * (hw::OuterCount - 1U) / (hw::InsideCount - 1U));
        uint32_t r = 0, g = 0, b = 0, w = 0, total = 0;
        static constexpr int8_t Offsets[5] = {-2, -1, 0, 1, 2};
        static constexpr uint8_t Weights[5] = {1, 2, 4, 2, 1};
        for (uint8_t sample = 0; sample < 5U; ++sample) {
            int16_t path = static_cast<int16_t>(outerCenter) + Offsets[sample];
            if (path < 0) path = 0;
            if (path >= static_cast<int16_t>(hw::OuterCount)) path = hw::OuterCount - 1U;
            RgbwColor color;
            LedSection sourceSection;
            if (path < hw::RightCount) {
                sourceSection = LedSection::Right;
                color = targetFrame_[sectionPhysicalIndex(sourceSection, path)];
            } else if (path < hw::RightCount + hw::CenterCount) {
                sourceSection = LedSection::Center;
                const uint16_t centerFromRight = path - hw::RightCount;
                color = targetFrame_[sectionPhysicalIndex(sourceSection,
                    hw::CenterCount - 1U - centerFromRight)];
            } else {
                sourceSection = LedSection::Left;
                const uint16_t leftFromBottom = path - hw::RightCount - hw::CenterCount;
                color = targetFrame_[sectionPhysicalIndex(sourceSection,
                    hw::LeftCount - 1U - leftFromBottom)];
            }
            // coroNET 1 sampled the already brightness-scaled outer frame and
            // de-gammaed it before building the ambient aura. This engine keeps
            // its target frame linear, so apply the source section brightness
            // here before averaging and let the inside brightness be applied
            // later by applyOutputPolicies().
            color = scaled(color, brightnessPercentToScale(
                effectiveSectionBrightnessPercent(settings, system, sourceSection, now)));
            const uint8_t weight = Weights[sample];
            r += static_cast<uint32_t>(color.r) * weight;
            g += static_cast<uint32_t>(color.g) * weight;
            b += static_cast<uint32_t>(color.b) * weight;
            w += static_cast<uint32_t>(color.w) * weight;
            total += weight;
        }
        setSection(LedSection::Inside, hw::InsideCount - 1U - i,
                   RgbwColor(static_cast<uint8_t>(r / total), static_cast<uint8_t>(g / total),
                             static_cast<uint8_t>(b / total), static_cast<uint8_t>((w / total) * 3U / 5U)));
    }
}

void LedService::applyOutputPolicies(const AppSettings& settings) {
    if (bootActive_) {
        uint16_t brightnessSum = 0;
        for (uint8_t index = 0; index < enumCount(LedSection{}); ++index) {
            brightnessSum += settings.ledBrightness[index];
        }
        const uint8_t average = static_cast<uint8_t>((brightnessSum + 2U) / enumCount(LedSection{}));
        const uint32_t elapsed = bootExperience().timelineMs();
        const uint8_t handoff = bootExperience().full()
            ? (elapsed > FullLedHandoffStartMs
                ? static_cast<uint8_t>(min<uint32_t>(255U,
                    (elapsed - FullLedHandoffStartMs) * 255U /
                    (BootExperience::FullDurationMs - FullLedHandoffStartMs))) : 0U)
            : (elapsed > QuickLedHandoffStartMs
                ? static_cast<uint8_t>(min<uint32_t>(255U,
                    (elapsed - QuickLedHandoffStartMs) * 255U /
                    (BootExperience::QuickDurationMs - QuickLedHandoffStartMs))) : 0U);
        for (uint8_t sectionIndex = 0; sectionIndex < enumCount(LedSection{}); ++sectionIndex) {
            const uint8_t sectionPercent = settings.ledBrightness[sectionIndex];
            const uint8_t percent = static_cast<uint8_t>(
                (static_cast<uint16_t>(average) * (255U - handoff) +
                 static_cast<uint16_t>(sectionPercent) * handoff + 127U) / 255U);
            const uint8_t scaleValue = static_cast<uint8_t>(static_cast<uint16_t>(percent) * 255U / 100U);
            const LedSection section = static_cast<LedSection>(sectionIndex);
            const uint16_t count = sectionCount(section);
            for (uint16_t i = 0; i < count; ++i) {
                const uint16_t physical = sectionPhysicalIndex(section, i);
                targetFrame_[physical] = scaled(targetFrame_[physical], scaleValue);
            }
        }
        return;
    }

    const LedRuntimeState system = captureLedRuntimeState();
    const uint32_t now = millis();
    // coroNET 1 rendered most decorative colours with OUT_MAX=204. Keeping
    // that RGB headroom prevents the diffuser from visually washing bright
    // colours toward white. Explicit W remains uncapped so inside WHITE and
    // neutral illumination retain their full configured range.
    constexpr uint8_t AnimationRgbMax = 204U;
    for (uint8_t sectionIndex = 0; sectionIndex < enumCount(LedSection{}); ++sectionIndex) {
        const LedSection section = static_cast<LedSection>(sectionIndex);
        const uint8_t percent = effectiveSectionBrightnessPercent(
            settings, system, section, now);
        // Percentages describe perceived brightness. The coroNET 1 gamma-2
        // conversion is applied once before smoothing the physical frame.
        const uint8_t whiteScale = brightnessPercentToScale(percent);
        const uint8_t rgbScale = static_cast<uint8_t>(
            (static_cast<uint16_t>(whiteScale) * AnimationRgbMax + 127U) / 255U);
        const uint16_t count = sectionCount(section);
        for (uint16_t i = 0; i < count; ++i) {
            const uint16_t physical = sectionPhysicalIndex(section, i);
            RgbwColor& color = targetFrame_[physical];
            color.r = static_cast<uint8_t>(
                static_cast<uint16_t>(color.r) * rgbScale / 255U);
            color.g = static_cast<uint8_t>(
                static_cast<uint16_t>(color.g) * rgbScale / 255U);
            color.b = static_cast<uint8_t>(
                static_cast<uint16_t>(color.b) * rgbScale / 255U);
            color.w = static_cast<uint8_t>(
                static_cast<uint16_t>(color.w) * whiteScale / 255U);
        }
    }
}

bool LedService::smoothAndEncode(const AppSettings& settings, bool immediate,
                                 uint8_t step) {
    bool dirty = false;
    // The caller supplies the 50 FPS equivalent of coroNET 1's state-specific
    // smoothing. This keeps the old slew rate while retaining OS2's denser
    // frame cadence and sub-pixel animation motion.

    const bool forceInsideWhite = !bootActive_ &&
        settings.insideColorStyle == InsideColorStyle::White;
    const bool forceOutputRefresh = encodedMirror_ != frameMirror_;
    for (uint16_t i = 0; i < hw::LedCount; ++i) {
        // Match the proven coroNET 1 boundary: convert every target to its
        // physical RGBW/gamma representation before channel smoothing.
        // Keep the LCD preview as the uncalibrated visual target. Physical
        // calibration may deliberately send another RGB mix so that the strip
        // and diffuser reproduce that target to the viewer.
        const RgbwColor target = perceptualOutput(
            applyUserColorCalibration(targetFrame_[i], settings));
        targetFrame_[i] = perceptualOutput(targetFrame_[i]);
        const bool insideWhite = forceInsideWhite && i >= hw::InsideStart;
        const uint8_t targetHigh = max(target.r, max(target.g, target.b));
        const uint8_t targetLow = min(target.r, min(target.g, target.b));
        const uint8_t targetChroma = targetHigh - targetLow;
        const uint8_t targetSaturation = targetHigh
            ? static_cast<uint8_t>(static_cast<uint16_t>(targetChroma) * 255U /
                                   targetHigh)
            : 0U;
        const bool saturatedTarget = targetHigh > 16U && targetSaturation >= 120U;
        const uint8_t lowChannelLimit = targetHigh / 3U;

        // Preserve coroNET 1's anti-ghosting rule. A channel which is absent
        // from the next saturated color must fall faster than the normal slew,
        // otherwise adjacent hues briefly mix into a muddy flash. The minimum
        // steps are the old 48/96 values scaled from 30 ms to 20 ms.
        const uint8_t fastRgbStep = static_cast<uint8_t>(min<uint16_t>(
            255U, max<uint16_t>(32U, static_cast<uint16_t>(step) * 4U)));
        const uint8_t fastWhiteStep = static_cast<uint8_t>(min<uint16_t>(
            255U, max<uint16_t>(64U, static_cast<uint16_t>(step) * 6U)));
        const uint8_t redStep = saturatedTarget && target.r < currentFrame_[i].r &&
                target.r <= lowChannelLimit
            ? fastRgbStep : step;
        const uint8_t greenStep = saturatedTarget && target.g < currentFrame_[i].g &&
                target.g <= lowChannelLimit
            ? fastRgbStep : step;
        const uint8_t blueStep = saturatedTarget && target.b < currentFrame_[i].b &&
                target.b <= lowChannelLimit
            ? fastRgbStep : step;
        const uint8_t whiteStep = saturatedTarget && target.w < currentFrame_[i].w
            ? fastWhiteStep : step;
        const RgbwColor next = immediate
            ? RgbwColor(insideWhite ? 0U : target.r,
                        insideWhite ? 0U : target.g,
                        insideWhite ? 0U : target.b,
                        target.w)
            : RgbwColor(insideWhite ? 0U : smoothStepChannel(currentFrame_[i].r, target.r, redStep),
                        insideWhite ? 0U : smoothStepChannel(currentFrame_[i].g, target.g, greenStep),
                        insideWhite ? 0U : smoothStepChannel(currentFrame_[i].b, target.b, blueStep),
                        smoothStepChannel(currentFrame_[i].w, target.w, whiteStep));
        if (memcmp(&next, &currentFrame_[i], sizeof(next)) != 0) {
            currentFrame_[i] = next;
            dirty = true;
        }
    }
    // The render task owns target/current. Only the completed preview is shared.
    portENTER_CRITICAL(&frameMux_);
    memcpy(previewFrame_, targetFrame_, sizeof(RgbwColor) * hw::LedCount);
    portEXIT_CRITICAL(&frameMux_);
    if (!dirty && !forceOutputRefresh) {
        ++skippedShows_;
        return false;
    }
    encodeFrame();
    encodedMirror_ = frameMirror_;
    return true;
}

void LedService::transmitEncodedFrame(int64_t deadlineUs) {
    // Arduino's polling SPI writer emits this 960-byte frame as 15 separate
    // 64-byte hardware transactions. A long Core 1 interrupt between chunks
    // exceeds the SK6812 reset interval and latches a partial frame. Keep the
    // complete 2.4 ms waveform uninterrupted; Core 0 remains available for
    // audio, networking and other time-sensitive work.
    portENTER_CRITICAL(&outputMux_);
    if (deadlineUs) {
        while (esp_timer_get_time() < deadlineUs) {
        }
    }
    const uint32_t transmitStartedUs = static_cast<uint32_t>(esp_timer_get_time());
    if (lastTransmitUs_) {
        const uint32_t transmitIntervalUs = transmitStartedUs - lastTransmitUs_;
        if (!transmitIntervalMinUs_ || transmitIntervalUs < transmitIntervalMinUs_) {
            transmitIntervalMinUs_ = transmitIntervalUs;
        }
        transmitIntervalMaxUs_ = max(transmitIntervalMaxUs_, transmitIntervalUs);
    }
    lastTransmitUs_ = transmitStartedUs;
    spi_->writeBytes(txBuffer_, hw::LedCount * 16U);
    const uint32_t transmitFinishedUs = static_cast<uint32_t>(esp_timer_get_time());
    portEXIT_CRITICAL(&outputMux_);
    delayMicroseconds(100);
    maxTransmitUs_ = max(maxTransmitUs_,
        transmitFinishedUs - transmitStartedUs);
}

void LedService::encodeFrame() {
    size_t output = 0;
    auto append = [&](uint8_t value) {
        const uint8_t high = value >> 4U;
        const uint8_t low = value & 0x0FU;
        txBuffer_[output++] = NibbleLutHi[high];
        txBuffer_[output++] = NibbleLutLo[high];
        txBuffer_[output++] = NibbleLutHi[low];
        txBuffer_[output++] = NibbleLutLo[low];
    };
    for (uint16_t outputIndex = 0; outputIndex < hw::LedCount; ++outputIndex) {
        // currentFrame_ is already the calibrated physical RGBW frame and is
        // shared with the LCD preview. Do not alter chroma at the SPI boundary.
        const RgbwColor color = currentFrame_[outputIndex];
        append(color.g);
        append(color.r);
        append(color.b);
        append(color.w);
    }
}

void LedService::clearTarget() {
    memset(targetFrame_, 0, sizeof(RgbwColor) * hw::LedCount);
}

void LedService::setPhysical(uint16_t index, const RgbwColor& color) {
    if (index < hw::LedCount) targetFrame_[index] = color;
}

void LedService::addPhysical(uint16_t index, const RgbwColor& color) {
    if (index >= hw::LedCount) return;
    RgbwColor& target = targetFrame_[index];
    target.r = max(target.r, color.r);
    target.g = max(target.g, color.g);
    target.b = max(target.b, color.b);
    target.w = max(target.w, color.w);
}

void LedService::setSection(LedSection section, uint16_t logical, const RgbwColor& color) {
    if (logical >= sectionCount(section)) return;
    setPhysical(sectionPhysicalIndex(section, logical), color);
}

void LedService::addSectionSubpixel(LedSection section, uint32_t positionQ8,
                                    const RgbwColor& color, bool wrap) {
    const uint16_t count = sectionCount(section);
    if (!count) return;
    const uint32_t spanQ8 = static_cast<uint32_t>(count) << 8U;
    if (wrap) positionQ8 %= spanQ8;
    else if (positionQ8 >= spanQ8) return;

    const uint16_t first = static_cast<uint16_t>(positionQ8 >> 8U);
    const uint8_t fraction = static_cast<uint8_t>(positionQ8 & 0xFFU);
    addPhysical(sectionPhysicalIndex(section, first),
                scaled(color, static_cast<uint8_t>(255U - fraction)));
    if (!fraction) return;
    const uint16_t second = static_cast<uint16_t>(first + 1U);
    if (second < count) {
        addPhysical(sectionPhysicalIndex(section, second), scaled(color, fraction));
    } else if (wrap) {
        addPhysical(sectionPhysicalIndex(section, 0U), scaled(color, fraction));
    }
}

void LedService::setOuterVisualPathPixel(uint16_t path, const RgbwColor& color) {
    if (path >= hw::OuterCount) return;
    if (path < hw::LeftCount) {
        setSection(LedSection::Left, path, color);
        return;
    }
    path -= hw::LeftCount;
    if (path < hw::CenterCount) {
        setSection(LedSection::Center, path, color);
        return;
    }
    path -= hw::CenterCount;
    setSection(LedSection::Right, hw::RightCount - 1U - path, color);
}

void LedService::addOuterVisualPathSubpixel(uint32_t pathQ8, const RgbwColor& color,
                                            bool wrap) {
    const uint32_t cycleQ8 = static_cast<uint32_t>(hw::OuterCount) << 8U;
    if (wrap) pathQ8 %= cycleQ8;
    else if (pathQ8 >= cycleQ8) return;
    const uint16_t first = static_cast<uint16_t>(pathQ8 >> 8U);
    const uint8_t fraction = static_cast<uint8_t>(pathQ8 & 0xFFU);
    const uint16_t second = static_cast<uint16_t>(first + 1U);

    auto addPathPixel = [&](uint16_t path, const RgbwColor& contribution) {
        if (path < hw::LeftCount) {
            addPhysical(sectionPhysicalIndex(LedSection::Left, path), contribution);
            return;
        }
        path -= hw::LeftCount;
        if (path < hw::CenterCount) {
            addPhysical(sectionPhysicalIndex(LedSection::Center, path), contribution);
            return;
        }
        path -= hw::CenterCount;
        addPhysical(sectionPhysicalIndex(
            LedSection::Right, hw::RightCount - 1U - path), contribution);
    };

    addPathPixel(first, scaled(color, static_cast<uint8_t>(255U - fraction)));
    if (fraction && second < hw::OuterCount) {
        addPathPixel(second, scaled(color, fraction));
    } else if (fraction && wrap) {
        addPathPixel(0U, scaled(color, fraction));
    }
}

void LedService::fillSection(LedSection section, const RgbwColor& color) {
    const uint16_t count = sectionCount(section);
    for (uint16_t i = 0; i < count; ++i) setSection(section, i, color);
}

uint16_t LedService::sectionCount(LedSection section) const {
    switch (section) {
        case LedSection::Right: return hw::RightCount;
        case LedSection::Center: return hw::CenterCount;
        case LedSection::Left: return hw::LeftCount;
        case LedSection::Inside: return hw::InsideCount;
        case LedSection::Count:
        default: return 0;
    }
}

uint16_t LedService::sectionPhysicalIndex(LedSection section, uint16_t logical) const {
    const uint16_t count = sectionCount(section);
    if (!count) return 0;
    if (logical >= count) logical = count - 1U;
    return mappedSectionIndex(section, logical, frameMirror_);
}

RgbwColor LedService::decorativeHsv(LedCategory category, uint8_t hue,
                                    uint8_t saturation, uint8_t value) const {
    const int16_t degrees = frameColorRemixDegrees_[static_cast<uint8_t>(category)];
    const int16_t shift = static_cast<int16_t>(degrees * 256L / 360L);
    return hsv(static_cast<uint8_t>(hue + shift), saturation, value);
}

RgbwColor LedService::decorativeSpectrumAt(LedCategory category, uint32_t now,
                                           uint16_t msPerHue, uint32_t phaseOffset,
                                           uint8_t saturation, uint8_t value) const {
    if (!msPerHue) {
        return decorativeHsv(
            category, vividSpectrumHue(static_cast<uint8_t>(phaseOffset)),
            saturation, value);
    }
    const uint32_t whole = now / msPerHue;
    const uint16_t fraction = static_cast<uint16_t>(now % msPerHue);
    const uint8_t phase = static_cast<uint8_t>(whole + phaseOffset);
    const RgbwColor first = decorativeHsv(
        category, vividSpectrumHue(phase), saturation, value);
    const RgbwColor second = decorativeHsv(
        category, vividSpectrumHue(static_cast<uint8_t>(phase + 1U)),
        saturation, value);
    return blend(first, second, static_cast<uint8_t>(
        (static_cast<uint32_t>(fraction) * 255U + msPerHue / 2U) / msPerHue));
}

}
