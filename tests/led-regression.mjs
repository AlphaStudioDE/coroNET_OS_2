// Compile the actual animation engines and output pipeline, excluding SPI and RTOS setup.
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { spawnSync } from 'node:child_process';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const read = file => fs.readFileSync(path.join(root, 'src', file), 'utf8')
  .replaceAll('\r', '').replace(/^#(?:include|pragma once).*\n/gm, '');
const service = read('led/LedService.cpp');
function part(first, last) {
  const start = service.indexOf(first);
  const end = last ? service.indexOf(last, start) : service.length;
  if (start < 0 || end <= start) throw Error('Missing LED section: ' + first);
  return service.slice(start, end);
}
const source = [
  `#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#define EXT_RAM_BSS_ATTR
#ifdef _WIN32
std::tm* localtime_r(const std::time_t* time, std::tm* result) {
  return localtime_s(result,time) == 0 ? result : nullptr;
}
#endif
using std::min;
using std::max;
using std::isfinite;
using std::isnan;
using String = std::string;
using UBaseType_t = unsigned;
using BaseType_t = int;
using TaskHandle_t = void*;
struct SPIClass {};
constexpr int FSPI = 0, portMUX_INITIALIZER_UNLOCKED = 0;
using portMUX_TYPE = int;
void portENTER_CRITICAL(int*) {}
void portEXIT_CRITICAL(int*) {}
uint32_t nowMs = 0;
uint32_t millis() { return nowMs; }
long random(long hi) { return hi > 0 ? std::rand() % hi : 0; }
long random(long lo, long hi) { return lo + random(hi-lo); }
int constrain(int n, int lo, int hi) { return std::clamp(n, lo, hi); }`,
  read('config/HardwareConfig.h'), read('core/ProductTypes.h'),
  read('settings/SettingsService.h').split('class SettingsService')[0] + '}',
  read('core/SystemState.h').split('SystemState& state();')[0] + '}',
  read('boot/BootExperience.h').replace('private:', 'public:'),
  `namespace coronet {
    AppSettings cfg;
    SystemState runtime;
    SystemState stateSnapshot() { return runtime; }
    struct { AppSettings snapshot() { return cfg; } } store;
    auto& settingsService() { return store; }
    BootExperience boot;
    BootExperience& bootExperience() { return boot; }
    uint32_t BootExperience::timelineMs() const { return nowMs; }
    uint32_t BootExperience::preludeMs() const { return nowMs; }
  }`,
  read('led/LedPreviewFrame.h'), read('led/LedAnimations.h'),
  read('led/LedBrightnessCurve.h'), read('led/LedBrightnessCurve.cpp'),
  read('led/LedAnimations.cpp'), read('led/LegacyLedRenderer.h'), read('led/LegacyLedRenderer.cpp'),
  read('led/LedService.h').replace('private:', 'public:'),
  part('namespace coronet {', 'void LedService::begin('),
  part('void LedService::loop(', 'void LedService::logStatus('),
  part('void LedService::render(', 'void LedService::transmitEncodedFrame('),
  part('void LedService::encodeFrame('),
  String.raw`
using namespace coronet;
template<typename T, size_t N>
struct Buffer {
  uint32_t before = 0x1234abcd;
  T data[N] = {};
  uint32_t after = 0xace0f123;
  void check() { assert(before == 0x1234abcd && after == 0xace0f123); }
};
int main() {
  auto& leds = ledService();
  Buffer<RgbwColor,hw::LedCount> target,current,preview;
  Buffer<uint8_t,hw::LedCount * 16> encoded;
  leds.targetFrame_ = target.data;
  leds.currentFrame_ = current.data;
  leds.previewFrame_ = preview.data;
  leds.txBuffer_ = encoded.data;
  leds.started_ = true;
  cfg.ledEnabled = true;
  unsigned frames = 0;
  auto frame = [&] {
    leds.loop();
    leds.render(nowMs);
    target.check(); current.check(); preview.check(); encoded.check();
    ledpreview::Frame result{};
    assert(leds.copyPreviewFrame(result));
    assert(result.size == 192 && result.outerCount == 42 && result.insideCount == 18);
    ++frames;
  };
  for (auto mode : {BootExperienceMode::Full, BootExperienceMode::Quick}) {
    boot.active_ = boot.performanceStarted_ = true;
    boot.mode_ = mode;
    const uint32_t duration = boot.full() ? BootExperience::FullDurationMs : BootExperience::QuickDurationMs;
    for (nowMs = 0; nowMs <= duration; nowMs += 20) frame();
    boot.active_ = false;
    frame();
  }
  std::puts("PASS: both boot timelines and handoffs at 20 ms intervals");
  for (bool legacy : {false,true}) {
    unsigned animations = 0;
    for (uint8_t c = 0; c < enumCount(LedCategory{}); ++c) {
      auto category = static_cast<LedCategory>(c);
      for (uint8_t index = 0; index < ledAnimationCount(category); ++index) {
        assert(ledAnimationName(category,index)[0]);
        for (bool mirrored : {false,true}) {
          cfg.mirrorLedLayout = mirrored;
          cfg.ledColorRemixDegrees[c] = mirrored ? -180 : 0;
          nowMs = mirrored ? UINT32_MAX-500 : 1000;
          assert(leds.requestPreview(category,index,10000,legacy));
          for (unsigned n = 0; n < 40; ++n) {
            frame();
            assert(leds.previewActive_);
            nowMs += 250;
          }
          leds.loop();
          assert(!leds.previewActive_);
        }
        ++animations;
      }
    }
    assert(animations == 336);
    std::printf("PASS: %u %s animations, normal and mirrored, preview expiry across wrap\n",
                animations, legacy ? "LEGACY" : "NEW");
  }
  for (uint8_t c = 0; c < static_cast<uint8_t>(LedCalibrationColor::Count); ++c) {
    assert(leds.startColorCalibration(static_cast<LedCalibrationColor>(c)));
    frame();
    assert(current.data[0].r || current.data[0].g || current.data[0].b);
    leds.stopColorCalibration();
  }
  nowMs = UINT32_MAX-50;
  assert(leds.startColorCalibration());
  nowMs += 300000;
  frame();
  assert(!leds.colorCalibrationActive_);
  assert(leds.startColorCalibration());
  assert(leds.requestPreview(LedCategory::Idle,0));
  assert(!leds.colorCalibrationActive_);
  std::printf("PASS: 8 calibration references, timeout, preview takeover, buffer guards, %u frames total\n",frames);
}`,
].join('\n');

const out = path.join(root,'.pio/host-tests');
fs.mkdirSync(out,{ recursive:true });
const cpp = path.join(out,'led-regression.cpp');
const exe = path.join(out,process.platform === 'win32' ? 'led-regression.exe' : 'led-regression');
fs.writeFileSync(cpp,source);
function run(cmd,args) {
  const result = spawnSync(cmd,args,{ stdio:'inherit',timeout:120000 });
  if (result.error) throw result.error;
  if (result.status !== 0) process.exit(result.status ?? 1);
}
run(process.env.CXX || 'g++',['-std=c++17','-O0',cpp,'-o',exe]);
run(exe,[]);
