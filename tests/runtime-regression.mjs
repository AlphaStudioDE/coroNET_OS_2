// Runs production C++ functions against deterministic hardware/RTOS substitutes.
// Run: node tests/runtime-regression.mjs
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { spawnSync } from 'node:child_process';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const read = name => fs.readFileSync(path.join(root, name), 'utf8').replaceAll('\r\n', '\n');
const stripIncludes = text => text.replace(/^#(?:include|pragma).*\n/gm, '');
function method(file, signature) {
  const source = read(file);
  const start = source.indexOf(signature);
  const end = source.indexOf('\n}\n', start);
  if (start < 0 || end < 0) throw new Error(`Method missing: ${signature}`);
  return source.slice(start, end + 2);
}
const settings = stripIncludes(read('src/settings/SettingsService.h').split('class SettingsService')[0]) + '\n}\n';
const settingsHelpers = read('src/settings/SettingsService.cpp').split('namespace coronet {')[1]
  .split('static SettingsService gSettingsService;')[0];
const state = stripIncludes(read('src/core/SystemState.h').split('SystemState& state();')[0]) + '\n}\n';
const pandaHeader = stripIncludes(read('src/panda/PandaBreathService.h')).replace('private:', 'public:');
const pandaMethods = [
  'bool chamberDataFresh(',
  'void PandaBreathService::configureFromSettings()',
  'void PandaBreathService::service()',
  'void PandaBreathService::updateWorkflow(uint32_t now)',
  'void PandaBreathService::setPhase(',
  'void PandaBreathService::requestOff()',
  'void PandaBreathService::requestControlledHeat(',
  'void PandaBreathService::requestDry(',
  'void PandaBreathService::sendDesired(',
  'bool PandaBreathService::sendSettings(',
  'bool PandaBreathService::sendOff(',
  'bool PandaBreathService::canStart(',
  'bool PandaBreathService::sendHeat(',
  'bool PandaBreathService::sendDry(',
  'bool PandaBreathService::controlTemperature(',
  'void PandaBreathService::finishOneShotMode(',
  'PandaBreathService::DryProfile PandaBreathService::dryProfile()',
  'uint8_t PandaBreathService::temperingTarget(',
  'void PandaBreathService::normalizeHost(',
].map(signature => method('src/panda/PandaBreathService.cpp', signature)).join('\n\n');
const realtime = method('src/printer/PrinterService.cpp', 'void PrinterService::applyRealtimeStatus(');
const pollResult = read('src/printer/PrinterService.h').match(/struct PollResult \{[\s\S]+?\n    \};/)[0];
const ventHeader = stripIncludes(read('src/vent/VentService.h')).replace('private:', 'public:');
const ventMethods = ['uint8_t clampPercent(', 'bool printingLike(', 'void VentService::applyNow(',
  'void VentService::computeTargets(', 'uint8_t VentService::applyOutputs(',
  'uint16_t VentService::servoPulseForPercent(', 'uint8_t VentService::smoothStep(']
  .map(signature => method('src/vent/VentService.cpp', signature)).join('\n\n');
const printerLoop = method('src/printer/PrinterService.cpp', 'void PrinterService::loop()');
const ageStart = printerLoop.indexOf('    const uint32_t measurementNow');
const ageEnd = printerLoop.indexOf('\n    const bool setupDone', ageStart);
if (ageStart < 0 || ageEnd < 0) throw Error('Measurement expiry missing');
const source = String.raw`
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>
#include <ArduinoJson.h>
using std::min;
using std::max;
using std::isnan;
using std::isfinite;
uint32_t fakeNow = 3600000U;
uint32_t millis() { return fakeNow; }
template<class T> T constrain(T v, T lo, T hi) { return std::clamp(v, lo, hi); }
size_t strlcpy(char* dst, const char* src, size_t size) {
  const size_t n = strlen(src);
  if (size) { const size_t count = std::min(n, size - 1); memcpy(dst, src, count); dst[count] = 0; }
  return n;
}
using WStype_t = int;
using TaskHandle_t = void*;
class Stream {
public:
  int first = 0xe9;
  uint32_t delayMs = 0, opened = fakeNow;
  int peek() const { return fakeNow - opened >= delayMs ? first : -1; }
};
std::function<void()> socketHook, delayHook;
int socketLoops = 0, disconnects = 0, desiredSends = 0, connects = 0;
struct WebSocketsClient {
  std::vector<std::string> log;
  size_t fail = 0;
  std::function<void()> duringSend;
  void loop() { ++socketLoops; if (socketHook) socketHook(); }
  bool sendTXT(const std::string& msg) {
    ++desiredSends;
    log.push_back(msg);
    if (duringSend) duringSend();
    return log.size() != fail;
  }
  bool sent(const char* item) const {
    return std::any_of(log.begin(), log.end(), [&](const std::string& s) { return s.find(item) != s.npos; });
  }
};
constexpr int WL_CONNECTED = 1;
struct { int status() { return WL_CONNECTED; } } WiFi;
${stripIncludes(read('src/core/ProductTypes.h'))}
${settings}
${state}
${stripIncludes(read('src/led/LedAnimations.h'))}
${stripIncludes(read('src/led/LedAnimations.cpp'))}
namespace coronet {
struct String : std::string {
  using std::string::string;
  void toCharArray(char* dst, size_t size) const { strlcpy(dst, c_str(), size); }
  void trim() {
    const auto first = find_first_not_of(" \t\r\n");
    if (first == npos) { clear(); return; }
    const auto last = find_last_not_of(" \t\r\n");
    erase(last + 1);
    erase(0, first);
  }
  void toLowerCase() {
    for (char& c : *this) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
};
struct Preferences {
  static inline PandaBreathMode mode;
  static inline uint16_t schema;
  static inline bool enabled, customCalibration;
  bool begin(const char*, bool) { return true; }
  void end() {}
  String getString(const char*, const char* fallback) { return fallback; }
  bool getBool(const char* key, bool fallback) {
    if (!strcmp(key, "diyHeatHi")) return true;
    return !strcmp(key, "pandaEn") ? enabled : fallback;
  }
  uint8_t getUChar(const char* key, uint8_t fallback) {
    return !strcmp(key, "pandaMode") ? static_cast<uint8_t>(mode) : fallback;
  }
  uint16_t getUShort(const char* key, uint16_t fallback) {
    return !strcmp(key, "schema") ? schema : fallback;
  }
  size_t getBytesLength(const char* key) { return !strncmp(key, "ledCal", 6) ? 8 : 0; }
  void getBytes(const char* key, void* dst, size_t size) {
    memset(dst, !strcmp(key, "ledCalHue") ? (customCalibration ? 17 : 0) : 100, size);
  }
};
${settingsHelpers}
struct SettingsService {
  AppSettings settings_;
  bool loaded_ = false, saved = false;
  void load();
  void resetToDefaults() { settings_ = AppSettings{}; }
  void ensureApiToken() {}
  void saveNow() { saved = true; }
};
${method('src/settings/SettingsService.cpp', 'void SettingsService::load()')}
${method('src/printer/PrinterService.cpp', 'PrinterState normalizePrinterState(')}
SystemState currentState;
SystemState stateSnapshot() { return currentState; }
template<class F> void updateState(F f) { f(currentState); }
struct FakeSettings {
  AppSettings value;
  uint32_t rev = 1;
  AppSettings settings() const { return value; }
  AppSettings snapshot(uint32_t* revision = nullptr) const { if (revision) *revision = rev; return value; }
  uint32_t revision() const { return rev; }
  bool replaceIfRevision(const AppSettings& next, uint32_t expected) {
    if (rev != expected) return false;
    value = next;
    ++rev;
    return true;
  }
  template<class F> void update(F f) { f(value); ++rev; }
  void flush() {}
} fakeSettings;
FakeSettings& settingsService() { return fakeSettings; }
}
${pandaHeader}
using mcpwm_timer_handle_t = void*;
using mcpwm_oper_handle_t = void*;
using mcpwm_cmpr_handle_t = void*;
using mcpwm_gen_handle_t = void*;
${ventHeader}
${stripIncludes(read('src/boot/BootExperience.h')).replace('private:', 'public:')}
${stripIncludes(read('src/core/QuietService.h'))}
${stripIncludes(read('src/update/OtaService.h')).replace('private:', 'public:')}
namespace coronet {
namespace hw { constexpr int ServoPulseMinUs = 500, ServoPulseMaxUs = 2500, DiyChamberHeaterPin = 46; }
constexpr int LOW = 0, HIGH = 1;
int heaterSignal = LOW, pwmCalls = 0;
bool pwmFailure = false;
void digitalWrite(int, int signal) { heaterSignal = signal; }
int mcpwm_comparator_set_compare_value(void*, uint16_t) { ++pwmCalls; return pwmFailure ? -1 : 0; }
constexpr uint32_t kCommandRefreshMs = 15000;
constexpr uint32_t kTemperatureStaleMs = 10000;
constexpr uint32_t kWorkflowIntervalMs = 500;
constexpr float kHeatOnMarginC = 0.6f;
constexpr float kHeatOffMarginC = 0.2f;
constexpr float kPreheatReadyMarginC = 0.5f;
void PandaBreathService::disconnect() { ++disconnects; socketConfigured_ = false; connected_ = false; }
void PandaBreathService::connectIfNeeded() { ++connects; socketConfigured_ = true; }
void PandaBreathService::performDiscovery() {}
${pandaMethods}

constexpr uint32_t kChamberFilterResetGapMs = 30000;
constexpr uint32_t kChamberFilterTimeConstantMs = 6000;
struct PrinterService {
  float workerChamberFilteredC_ = NAN;
  uint32_t workerChamberFilterMs_ = 0;
  float filterChamberTemperature(float);
  void resetChamberFilter();
};
${method('src/printer/PrinterService.cpp', 'void PrinterService::resetChamberFilter(')}
${method('src/printer/PrinterService.cpp', 'float PrinterService::filterChamberTemperature(')}
${method('src/printer/PrinterService.cpp','uint8_t clampProgress(')}
${method('src/printer/PrinterService.cpp','uint8_t toolIndexFromObject(')}
${method('src/printer/PrinterService.cpp','bool parseFilamentColor(')}
struct DeltaPrinter : PrinterService {
  ${pollResult}
  char workerChamberObject_[32] = "temperature_sensor chamber";
  PollResult workerSnapshot_;
  uint32_t workerStateSequence_ = 0;
  bool workerSnapshotValid_ = false, realtimeSubscribed_ = true;
  bool webSocketFullSubscriptionRequested_ = true, realtimeFullTelemetry_ = false;
  float workerToolTemperatures_[4] = {NAN, NAN, NAN, NAN};
  char workerToolMaterials_[4][25] = {};
  uint32_t lastAppliedStateSequence_ = 0;
  uint8_t consecutiveFailures_ = 0;
  void applyResult(const PollResult&);
  void setOffline(const char*, int) { currentState.printerTelemetryValid = false; }
  void publishRealtimeSnapshot() {}
  void apply(JsonVariantConst status);
};
${realtime.replace('PrinterService::applyRealtimeStatus', 'DeltaPrinter::apply')}
void expireMeasurement() {
${printerLoop.slice(ageStart,ageEnd)}
}

struct DisplayService {
  bool wizardActive_ = false;
  uint32_t observedPrinterEventSequence_ = 0;
  bool screenSaverActive_ = true;
  uint32_t screenSaverActivityMark_ = 100;
  bool screenSaverClock_ = true;
  int wakeCalls = 0;
  void updateScreenSaver(uint32_t now);
  void leaveScreenSaver(bool) { ++wakeCalls; screenSaverActive_ = false; }
  void enterScreenSaver() { screenSaverActive_ = true; }
};
${method('src/display/DisplayService.cpp', 'void DisplayService::updateScreenSaver(')}

struct FakeFile {
  std::vector<uint8_t> bytes;
  uint32_t pos = 0;
  unsigned reads = 0;
  bool failSeek = false, stalledSeek = false;
  explicit operator bool() const { return !bytes.empty(); }
  bool isDirectory() const { return false; }
  bool available() const { return pos < bytes.size(); }
  uint32_t position() const { return pos; }
  size_t size() const { return bytes.size(); }
  size_t read(uint8_t* dst, size_t wanted) {
    if (++reads > 20) throw std::runtime_error("Repeated WAV chunk reads");
    const size_t n = std::min(wanted, bytes.size() - pos);
    memcpy(dst, bytes.data() + pos, n); pos += n; return n;
  }
  bool seek(uint32_t target) { if (failSeek || target > bytes.size()) return false; if (!stalledSeek) pos = target; return true; }
  void close() { bytes.clear(); }
};
struct FakeSD { FakeFile input; FakeFile open(const char*, int) { return input; } void end() {} } SD_MMC;
constexpr int FILE_READ = 0;
constexpr uint8_t kGuardSilenceBuffers = 2;
struct FakeSerial { template<class... T> void printf(const char*, T...) {} void println(const char*) {} } Serial;
constexpr uint8_t kFailuresBeforeOffline = 3;
${method('src/printer/PrinterService.cpp','bool isNewerSequence(')}
${method('src/printer/PrinterService.cpp','const char* printerStateName(')}
${method('src/printer/PrinterService.cpp','void PrinterService::applyResult(').replace('PrinterService::','DeltaPrinter::')}
${method('src/core/QuietService.cpp','void QuietService::begin(')}
${method('src/core/QuietService.cpp','void QuietService::loop(')}
struct TouchAudio {
  uint32_t observedTouchCount_ = 0, playbackStartedMs_ = 0;
  bool bootAudioActive_ = false;
  unsigned stops = 0;
  void stop() { ++stops; }
  void processPrinterSoundEvents() {}
  void loop();
};
${method('src/audio/AudioService.cpp','void AudioService::loop()').replace('AudioService::','TouchAudio::')}
${method('src/audio/AudioService.cpp', 'uint16_t readLe16(')}
${method('src/audio/AudioService.cpp', 'uint32_t readLe32(')}
struct AudioService {
  FakeFile wavFile_;
  struct {
    uint32_t dataOffset = 0, dataSize = 0, dataRemaining = 0, sampleRate = 0;
    uint32_t outputFrames = 0, outputFramesTotal = 0;
    uint16_t channels = 0, bitsPerSample = 0;
  } wav_;
  bool openWav(const char*, uint32_t);
  unsigned checks = 0, cancelAfter = 1000, clockChanges = 0;
  bool requestIsCurrent(uint32_t seq) { return seq == 1 && ++checks < cancelAfter; }
  void closeWav() { wavFile_.close(); wav_ = {}; }
  bool reconfigureClock(uint32_t) { ++clockChanges; return true; }
  void primeSilence(uint8_t) {}
};
${method('src/audio/AudioService.cpp', 'bool AudioService::openWav(')}

using esp_err_t = int;
constexpr esp_err_t ESP_OK = 0, ESP_FAIL = -1;
struct i2s_std_clk_config_t { uint32_t rate; };
i2s_std_clk_config_t I2S_STD_CLK_DEFAULT_CONFIG(uint32_t rate) { return {rate}; }
bool fakeI2sEnabled = true;
esp_err_t i2s_channel_disable(void*) { fakeI2sEnabled = false; return ESP_OK; }
esp_err_t i2s_channel_reconfig_std_clock(void*, const i2s_std_clk_config_t*) { return ESP_OK; }
esp_err_t i2s_channel_enable(void*) { fakeI2sEnabled = true; return ESP_OK; }
esp_err_t i2s_del_channel(void*) { return ESP_OK; }
struct ClockAudioService {
  bool driverReady_ = true;
  void* txChannel_ = this;
  uint32_t sampleRate_ = 48000;
  uint8_t dmaBufferCount_ = 24;
  bool preloadOk = false;
  void settleToSilence() {}
  bool preloadSilence(uint8_t) { return preloadOk; }
  bool reconfigureClock(uint32_t sampleRate);
};
${method('src/audio/AudioService.cpp', 'bool AudioService::reconfigureClock(').replace('AudioService::reconfigureClock', 'ClockAudioService::reconfigureClock')}

// Keep the production worker loop; replace only RTOS, file and I2S endpoints.
constexpr bool pdTRUE = true;
constexpr uint32_t portMAX_DELAY = UINT32_MAX;
uint32_t pdMS_TO_TICKS(uint32_t n) { return n; }
void vTaskDelay(uint32_t ticks) { fakeNow += ticks; if (delayHook) delayHook(); }
void vTaskPrioritySet(void*, int) {}
void vTaskDelete(void*) { throw std::runtime_error("Task deleted"); }
const char* scenarioStem(SoundScenario) { return "test"; }
const char* pathLeaf(const char* p) { return p; }
struct WorkerAudioService;
WorkerAudioService* workerUnderTest = nullptr;
uint32_t ulTaskNotifyTake(bool, uint32_t);
struct WorkerAudioService {
  enum class RequestType { Stop, Tone, Wav, Scenario, RescanStorage };
  static constexpr int TaskPriority = 18, BootTaskPriority = 22, BalancedDmaBufferCount = 24, Coronet1DmaBufferCount = 48;
  enum class AudioDmaProfile { Balanced, Coronet1 };
  AudioDmaProfile profile_ = AudioDmaProfile::Balanced;
  bool driverReady_ = true;
  void* txChannel_ = this;
  bool taskInitOk_ = false, taskInitDone_ = false, playing_ = false, bootAudioActive_ = false;
  void* task_ = nullptr;
  uint32_t playbackStartedMs_ = 0, phase_ = 0, outputFrames_ = 0, writeFailures_ = 0, completedFiles_ = 0;
  struct { uint32_t outputFrames = 0, outputFramesTotal = 0; } wav_;
  uint32_t sequence = 0, notifications = 0, newTrackStarts = 0;
  void taskLoop();
  bool installDriver(int) { return true; }
  void uninstallDriver() { txChannel_ = nullptr; }
  uint32_t requestSequenceSnapshot() { return sequence; }
  void snapshotRequest(uint32_t& seq, RequestType& type, char* p, uint8_t& volume,
      bool& repeat, SoundScenario& scenario, bool& boot, uint32_t& duration) {
    seq = sequence; type = RequestType::Wav; strlcpy(p, seq == 1 ? "/old.wav" : "/new.wav", 65);
    volume = 75; repeat = false; scenario = SoundScenario::Start; boot = false; duration = 0;
  }
  void closeWav() { wav_ = {}; }
  void primeSilence() {}
  void markRequestCompleted(uint32_t) {}
  void setStorageReady(bool) {}
  bool mountStorage() { return true; }
  bool storageReadySnapshot() { return true; }
  bool resolveScenarioPathOnStorage(SoundScenario, char*) { return true; }
  bool requestIsCurrent(uint32_t seq) { return seq == sequence; }
  bool writeToneBuffer(uint32_t) { return true; }
  bool fadeToneToSilence() { return true; }
  bool fadeWavToSilence(uint8_t) { return true; }
  void finishPlayback(bool, bool) { closeWav(); }
  bool openWav(const char* p, uint32_t) {
    if (strcmp(p, "/new.wav") == 0 && ++newTrackStarts == 2)
      throw std::runtime_error("Unexpected repeated track");
    wav_.outputFramesTotal = 1; wav_.outputFrames = 0; return true;
  }
  bool writeWavBuffer(uint8_t) {
    ++wav_.outputFrames;
    if (sequence == 1) { sequence = 2; ++notifications; }
    return true;
  }
};
uint32_t ulTaskNotifyTake(bool, uint32_t timeout) {
  auto& worker = *workerUnderTest;
  if (!worker.sequence && timeout) { worker.sequence = 1; return 1; }
  if (!worker.notifications) {
    if (timeout) throw std::runtime_error("Worker correctly idle");
    return 0;
  }
  const uint32_t count = worker.notifications; worker.notifications = 0; return count;
}
${method('src/audio/AudioService.cpp', 'void AudioService::taskLoop()').replace('AudioService::taskLoop', 'WorkerAudioService::taskLoop')}

PandaBreathService* activePanda = nullptr;
PandaBreathService& pandaBreathService() { return *activePanda; }
struct { void cancelPreview() {} } fakeLed;
auto& ledService() { return fakeLed; }
VentService fakeVent;
VentService& ventService() { return fakeVent; }
enum class AudioDmaProfile { Balanced };
struct {
  unsigned releases = 0;
  bool mounted = true;
  bool release() { ++releases; currentState.audioReady = false; return true; }
  bool mountStorage() const { return mounted; }
  void useDmaProfile(AudioDmaProfile) { currentState.audioReady = true; }
  bool bootAudioActive() const { return true; }
  uint32_t playbackStartedMs() const { return 0; }
} fakeAudio;
auto& audioService() { return fakeAudio; }
constexpr uint32_t AudioStartGraceMs = 1200;
${method('src/boot/BootExperience.cpp','void BootExperience::loop()')}
${method('src/boot/BootExperience.cpp','void BootExperience::complete()')}
constexpr int MALLOC_CAP_DMA = 1, MALLOC_CAP_INTERNAL = 2, MALLOC_CAP_8BIT = 4;
unsigned heap_caps_get_free_size(int) { return 100000; }
unsigned heap_caps_get_largest_free_block(int) { return 80000; }
using BaseType_t = int;
constexpr int pdPASS = 1, kTaskStackBytes = 8192;
bool taskAllocationOk = false;
int xTaskCreatePinnedToCore(void(*)(void*), const char*, int, void*, int, void*, int) {
  return taskAllocationOk ? pdPASS : 0;
}
void OtaService::taskEntry(void*) {}
void OtaService::setState(OtaState state, const char*, uint8_t) { currentState.otaState = state; }
${read('src/update/OtaService.cpp').match(/constexpr uint32_t kMinimumImageBytes = .*?;/)[0]}
struct File : Stream {
  size_t bytes = kMinimumImageBytes;
  explicit operator bool() const { return bytes != 0; }
  size_t size() const { return bytes; }
  void close() {}
};
struct RecoveryCard {
  File image;
  bool archived = false;
  File open(const char* path, int) { assert(!strcmp(path,"/firmware.bin")); return image; }
  void remove(const char* path) { assert(!strcmp(path,"/firmware.applied")); }
  bool rename(const char* from, const char* to) {
    assert(!strcmp(from,"/firmware.bin") && !strcmp(to,"/firmware.applied"));
    archived = true;
    return true;
  }
} recoveryCard;
struct FakeUpdate {
  bool accept = true, fullWrite = true, verify = true;
  bool running = false, began = false, ended = false, aborted = false;
  bool begin(size_t size) {
    assert(currentState.maintenanceMode && size == recoveryCard.image.size());
    began = true;
    running = accept;
    return accept;
  }
  void onProgress(void (*callback)(size_t,size_t)) { callback(1,2); }
  size_t writeStream(File& image) { assert(running); return image.size() - (fullWrite ? 0 : 1); }
  bool end() { ended = true; running = !verify; return verify; }
  bool isRunning() const { return running; }
  bool isFinished() const { return ended && verify; }
  void abort() { aborted = true; running = false; }
  const char* errorString() const { return "test error"; }
} Update;
${method('src/update/OtaService.cpp','bool OtaService::startRequest(')}
${read('src/update/OtaService.cpp').match(/struct SemanticVersion \{[\s\S]+?\n\};/)[0]}
${method('src/update/OtaService.cpp','bool parseVersion(')}
${method('src/update/OtaService.cpp','int comparePrerelease(')}
${method('src/update/OtaService.cpp','int compareVersions(')}
${method('src/update/OtaService.cpp', 'bool OtaService::enterMaintenance()')}
${method('src/update/OtaService.cpp', 'void OtaService::leaveMaintenance()')}
${method('src/update/OtaService.cpp', 'bool OtaService::validateImageHeader(')}
${method('src/update/OtaService.cpp', 'bool OtaService::installFromSd()').replaceAll('SD_MMC','recoveryCard')}
${ventMethods}
}

int main() {
  using coronet::normalizePrinterState;
  using coronet::PrinterState;
  assert(normalizePrinterState("cancelled") == PrinterState::Idle);
  assert(normalizePrinterState("canceled") == PrinterState::Idle);
  assert(normalizePrinterState("  CANCELLED  ") == PrinterState::Idle);
  assert(normalizePrinterState("error") == PrinterState::Error);
  assert(normalizePrinterState("timeout") == PrinterState::Error);
  assert(normalizePrinterState("printing") == PrinterState::Printing);
  assert(normalizePrinterState("paused") == PrinterState::Paused);
  assert(normalizePrinterState("complete") == PrinterState::Complete);
  assert(normalizePrinterState(nullptr) == PrinterState::Unknown);
  assert(normalizePrinterState("unrecognized") == PrinterState::Unknown);
  std::cout << "PASS: cancelled jobs are Idle, faults remain Error and next print is Printing\n";
  using namespace coronet;
  int passed = 1;
  for (auto mode : {PandaBreathMode::Off, PandaBreathMode::Automatic, PandaBreathMode::ForcedOn,
                    PandaBreathMode::PreheatHold, PandaBreathMode::Tempering, PandaBreathMode::FilamentDrying}) {
    for (uint16_t schema : {8,9}) for (bool enabled : {false,true}) for (bool custom : {false,true}) {
      Preferences::schema = schema;
      Preferences::mode = mode;
      Preferences::enabled = enabled;
      Preferences::customCalibration = custom;
      SettingsService startup;
      startup.load();
      const auto& cfg = startup.settings_;
      const bool timed = mode == PandaBreathMode::PreheatHold || mode == PandaBreathMode::Tempering ||
                         mode == PandaBreathMode::FilamentDrying;
      assert(startup.loaded_ && startup.saved == (schema == 8) && cfg.schemaVersion == 9);
      assert(!cfg.diyHeaterOutputHigh && cfg.pandaEnabled == enabled);
      assert(cfg.pandaMode == (timed && enabled ? PandaBreathMode::Off : mode));
      for (int i = 0; i < 8; ++i) {
        const bool migrateDefaults = schema == 8 && !custom;
        assert(cfg.ledCalibrationHue[i] == (migrateDefaults ? DefaultLedCalibrationHue[i] : custom ? 17 : 0));
        assert(cfg.ledCalibrationSaturation[i] == (migrateDefaults ? 115 : 100));
      }
    }
  }
  std::cout << "PASS: reboot cancels manual and timed heat while preserving persistent modes and custom calibration\n";
  ++passed;
  // Finish a normal preheat first, then enable manual tempering at 1h uptime.
  PandaBreathService panda;
  fakeSettings.value.pandaEnabled = true;
  fakeSettings.value.pandaMode = PandaBreathMode::PreheatHold;
  panda.configureFromSettings();
  panda.connected_ = true;
  panda.finishOneShotMode(PandaWorkflowPhase::Complete, "Preheat hold complete");
  panda.sendDesired();
  assert(!fakeSettings.value.pandaEnabled);
  panda.connected_ = false;
  panda.configureFromSettings();
  fakeSettings.value.pandaMode = PandaBreathMode::Tempering;
  fakeSettings.value.pandaEnabled = true;
  panda.configureFromSettings();
  currentState.printerConnected = currentState.printerTelemetryValid = true;
  currentState.lastPrinterUpdateMs = fakeNow;
  currentState.lastChamberUpdateMs = fakeNow;
  currentState.printerState = PrinterState::Idle;
  currentState.chamberTempC = 40.0f;
  panda.updateWorkflow(fakeNow);
  const bool cancelled = !fakeSettings.value.pandaEnabled &&
      currentState.pandaPhase == PandaWorkflowPhase::Complete;
  assert(!cancelled && fakeSettings.value.pandaEnabled);
  assert(panda.temperingInitialized_ && panda.phaseStartedMs_ == fakeNow);
  assert(currentState.pandaPhase == PandaWorkflowPhase::Tempering);
  std::cout << "PASS: manual tempering starts a fresh timer after Complete\n";
  ++passed;
  const uint32_t timerStart = fakeNow;
  fakeNow += 11000;
  panda.updateWorkflow(fakeNow);
  assert(!panda.desiredOn_ && currentState.pandaPhase == PandaWorkflowPhase::Fault);
  currentState.lastPrinterUpdateMs = fakeNow;
  panda.updateWorkflow(fakeNow);
  assert(panda.phaseStartedMs_ == timerStart && currentState.pandaPhase == PandaWorkflowPhase::Tempering);
  currentState.lastChamberUpdateMs = fakeNow - kChamberMeasurementStaleMs - 1;
  panda.updateWorkflow(fakeNow);
  assert(!panda.desiredOn_ && currentState.pandaPhase == PandaWorkflowPhase::Fault);
  std::cout << "PASS: telemetry interruptions cannot restart the ramp or reuse expired chamber data\n";
  ++passed;

  for (auto finalState : {PrinterState::Idle, PrinterState::Complete}) {
    PandaBreathService control;
    fakeSettings.value.pandaEnabled = true;
    fakeSettings.value.pandaMode = PandaBreathMode::Automatic;
    fakeSettings.value.pandaTemperingAfterPrint = true;
    control.configureFromSettings();
    currentState.lastChamberUpdateMs = fakeNow;
    currentState.printerState = PrinterState::Printing;
    control.updateWorkflow(fakeNow);
    currentState.printerState = finalState;
    control.updateWorkflow(fakeNow);
    control.connected_ = true;
    control.sendDesired();
    assert((currentState.pandaPhase == PandaWorkflowPhase::Tempering) == (finalState == PrinterState::Complete));
    if (finalState == PrinterState::Idle) assert(!control.desiredOn_ && !fakeSettings.value.pandaEnabled);
  }
  std::cout << "PASS: only a completed print starts automatic tempering, never cancellation\n";
  ++passed;

  currentState.printerState = PrinterState::Idle;
  for (bool dry : {false,true}) {
    for (size_t fail = 1; fail <= (dry ? 6U : 3U); ++fail) {
      PandaBreathService control;
      fakeSettings.value.pandaMode = dry ? PandaBreathMode::FilamentDrying : PandaBreathMode::ForcedOn;
      fakeSettings.value.pandaTargetTempC = 50;
      control.configureFromSettings();
      control.connected_ = true;
      control.updateWorkflow(fakeNow);
      control.socket_.fail = fail;
      control.sendDesired();
      assert(!control.socket_.sent(R"("work_on":true)") && control.socket_.sent(R"("work_on":false)"));
      assert(control.commandFailed_ && control.socket_.log.size() == fail + 2);
      control.sendDesired();
      assert(control.socket_.log.size() == fail + 2);
      control.socket_.log.clear();
      control.socket_.fail = 0;
      control.socket_.duringSend = [] { ++fakeSettings.rev; };
      control.sendDesired(true);
      assert(!control.socket_.sent(R"("work_on":true)"));
    }
  }
  std::cout << "PASS: incomplete or superseded Panda commands stop, back off and never switch on\n";
  ++passed;

  PandaBreathService interrupted;
  fakeSettings.value.pandaMode = PandaBreathMode::ForcedOn;
  interrupted.configureFromSettings();
  interrupted.connected_ = true;
  interrupted.updateWorkflow(fakeNow);
  interrupted.socket_.duringSend = [] { currentState.printerConnected = false; };
  interrupted.sendDesired();
  assert(interrupted.socket_.sent(R"("target_temp":50)") && interrupted.socket_.sent(R"("work_on":false)"));
  assert(!interrupted.socket_.sent(R"("work_on":true)"));
  currentState.printerConnected = true;
  std::cout << "PASS: loss of telemetry during Panda setup prevents heat activation\n";
  ++passed;

  PandaBreathService dryer;
  fakeSettings.value.pandaMode = PandaBreathMode::FilamentDrying;
  fakeNow = UINT32_MAX - 1000;
  fakeSettings.value.pandaDryHours = 2;
  dryer.configureFromSettings();
  dryer.connected_ = true;
  dryer.updateWorkflow(fakeNow);
  dryer.sendDesired();
  assert(dryer.socket_.sent(R"("custom_timer":2)") && dryer.socket_.sent(R"("work_on":true)"));
  dryer.socket_.log.clear();
  fakeNow += 3600000U;
  ++fakeSettings.rev;
  dryer.configureFromSettings();
  dryer.updateWorkflow(fakeNow);
  dryer.sendDesired();
  assert(dryer.socket_.log.empty());
  dryer.commandDirty_ = true;
  dryer.sendDesired();
  assert(dryer.socket_.sent(R"("custom_timer":1)"));
  fakeNow += 3600000U;
  dryer.updateWorkflow(fakeNow);
  dryer.sendDesired();
  assert(!fakeSettings.value.pandaEnabled && !dryer.desiredOn_ && dryer.socket_.sent(R"("work_on":false)"));
  std::cout << "PASS: finite drying survives millis wrap, unrelated edits and reconnects\n";
  ++passed;

  PandaBreathService pending;
  fakeSettings.value.pandaEnabled = true;
  strlcpy(fakeSettings.value.pandaHost,"test-panda",sizeof(fakeSettings.value.pandaHost));
  pending.configureFromSettings();
  pending.connected_ = true;
  pending.service();
  assert(pending.socket_.sent(R"("work_on":true)"));
  pending.socket_.log.clear();
  pending.connected_ = false;
  fakeNow += 7200000U;
  pending.service();
  assert(fakeSettings.value.pandaEnabled && pending.oneShotComplete_ && !pending.desiredOn_);
  pending.connected_ = true;
  pending.socket_.fail = 2;
  pending.service();
  assert(fakeSettings.value.pandaEnabled && pending.commandFailed_ && pending.socket_.log.size() == 2);
  pending.socket_.fail = 0;
  fakeNow += kWorkflowIntervalMs;
  pending.service();
  assert(!fakeSettings.value.pandaEnabled && pending.socket_.log.size() == 4);
  assert(!pending.socket_.sent(R"("work_on":true)") && pending.socket_.sent(R"("work_on":false)"));
  pending.socket_.log.clear();
  fakeSettings.update([](AppSettings& current) { current.pandaEnabled = true; });
  pending.service();
  assert(!pending.oneShotComplete_ && pending.dryingStartedMs_ == fakeNow);
  assert(pending.socket_.sent(R"("work_on":true)"));
  fakeNow += 7200000U;
  pending.socket_.duringSend = [] {
    fakeSettings.update([](AppSettings& current) { current.pandaMode = PandaBreathMode::Automatic; });
  };
  pending.service();
  assert(fakeSettings.value.pandaEnabled && fakeSettings.value.pandaMode == PandaBreathMode::Automatic);
  pending.socket_.duringSend = nullptr;
  pending.service();
  assert(!pending.oneShotComplete_ && !pending.desiredOn_);
  std::cout << "PASS: offline cycle end and partial STOP reconnect only to finish switching off\n";
  ++passed;

  VentService vent;
  vent.fanReady_ = vent.servoReady_ = vent.diyHeaterReady_ = vent.diyHeaterArmed_ = true;
  fakeSettings.value.fanMinPercent = 0;
  fakeSettings.value.fanMaxPercent = 100;
  fakeSettings.value.servoClosedUs = 1000;
  fakeSettings.value.servoOpenUs = 2000;
  assert(vent.applyOutputs(99,99) == 99);
  pwmFailure = true;
  assert(vent.applyOutputs(100,100) == 99 && vent.confirmedFlapPercent_ == 99);
  pwmFailure = false;
  assert(vent.applyOutputs(100,100) == 100 && vent.lastServoPulseUs_ == 2000);
  assert(vent.confirmedFlapPercent_ == 100 && vent.lastFanTicks_ == 400);
  const int pwmBefore = pwmCalls;
  fakeSettings.value.diyHeaterOutputHigh = true;
  vent.applyOutputs(100,100);
  assert(pwmBefore == pwmCalls && heaterSignal == HIGH);
  currentState.maintenanceMode = true;
  vent.applyOutputs(100,100);
  assert(heaterSignal == LOW);
  fakeSettings.value.diyHeaterOutputHigh = false;
  std::cout << "PASS: last PWM step, retry after failed write, no redundant writes and maintenance LOW\n";
  ++passed;

  // A reconnect baseline may report Error without creating a new event.
  currentState = SystemState{};
  currentState.printerTelemetryValid = true;
  currentState.printerState = PrinterState::Error;
  currentState.lastTouchMs = 200; // User has already released the wake touch.
  DisplayService display;
  display.updateScreenSaver(fakeNow);
  const bool trapped = display.screenSaverActive_ && display.wakeCalls == 0;
  assert(!trapped && display.wakeCalls == 1);
  std::cout << "PASS: Error cannot trap a wake touch\n";
  ++passed;
  currentState.printerState = PrinterState::Idle;
  display.screenSaverActive_ = true;
  display.screenSaverActivityMark_ = currentState.lastTouchMs;
  fakeSettings.value.screenSaverMode = ScreenSaverMode::Disabled;
  display.updateScreenSaver(fakeNow);
  assert(!display.screenSaverActive_);
  fakeSettings.value.screenSaverMode = ScreenSaverMode::Clock;
  currentState.lastTouchMs = fakeNow;
  display.updateScreenSaver(fakeNow-1);
  assert(!display.screenSaverActive_);
  std::cout << "PASS: remote disable wakes the saver; concurrent touch cannot cause false inactivity\n";
  ++passed;

  currentState.audioPlaying = true;
  TouchAudio touchAudio;
  touchAudio.playbackStartedMs_ = UINT32_MAX-40;
  currentState.lastTouchMs = 50;
  touchAudio.loop();
  assert(touchAudio.stops == 0);
  ++currentState.touchCount;
  touchAudio.loop(); touchAudio.loop();
  assert(touchAudio.stops == 1);
  BootExperience boot;
  boot.mode_ = BootExperienceMode::Full;
  boot.active_ = boot.systemReady_ = boot.performanceStarted_ = true;
  boot.performanceStartMs_ = fakeNow - BootExperience::FullDurationMs;
  boot.loop();
  assert(!boot.active() && fakeAudio.bootAudioActive());
  std::cout << "PASS: only a physical press silences audio, long boot WAV cannot block startup\n";
  ++passed;

  QuietService quiet;
  fakeSettings.value.quietTarget = QuietTarget::SoundAndLeds;
  fakeSettings.value.quietDurationMinutes = 1;
  fakeNow = UINT32_MAX - 100;
  quiet.begin();
  fakeNow += 59999; quiet.loop(); assert(currentState.quietActive);
  fakeNow += 1; quiet.loop(); assert(!currentState.quietActive);
  fakeSettings.value.quietDurationMinutes = 0;
  fakeSettings.value.quietTarget = QuietTarget::SoundAndLeds;
  quiet.loop(); fakeNow += 86400000; quiet.loop(); assert(currentState.quietActive);
  fakeNow = 3600000;
  std::cout << "PASS: timed and unlimited quiet mode across millis wrap\n";
  ++passed;

  // The chunk length overflows uint32_t: offset 20 + 0xfffffff8 returns to 12.
  SD_MMC.input.bytes = {'R','I','F','F',12,0,0,0,'W','A','V','E','J','U','N','K',248,255,255,255};
  AudioService audio;
  bool looped = false;
  bool accepted = false;
  try { accepted = audio.openWav("/corrupt.wav", 1); }
  catch (const std::runtime_error&) { looped = audio.wavFile_.position() == 12; }
  assert(!looped && !accepted);
  std::cout << "PASS: overflowing WAV chunk rejected without looping\n";
  ++passed;

  auto makeWav = [](uint16_t bits, uint16_t channels, uint32_t rate) {
    std::vector<uint8_t> b{'R','I','F','F',0,0,0,0,'W','A','V','E'};
    auto word = [&](uint32_t n, int width) { for(int i=0;i<width;++i) b.push_back((n >> (8*i)) & 255); };
    auto tag = [&](const char* s) { b.insert(b.end(),s,s+4); };
    tag("JUNK"); word(1,4); b.push_back(42); b.push_back(0);
    tag("fmt "); word(16,4); word(1,2); word(channels,2); word(rate,4);
    word(rate*channels*bits/8,4); word(channels*bits/8,2); word(bits,2);
    tag("data"); word(48,4); b.insert(b.end(),48,0);
    uint32_t length = b.size()-8;
    for(int i=0;i<4;++i) b[4+i] = (length >> (8*i)) & 255;
    return b;
  };
  for (uint16_t bits : {8,16}) for (uint16_t channels : {1,2}) for (uint32_t rate : {8000,22050,44100,48000}) {
    SD_MMC.input = {}; SD_MMC.input.bytes = makeWav(bits,channels,rate);
    AudioService valid;
    assert(valid.openWav("/valid.wav",1));
    assert(valid.wav_.channels == channels && valid.wav_.bitsPerSample == bits);
    assert(valid.wav_.sampleRate == rate && valid.wav_.dataRemaining == 48);
  }
  std::cout << "PASS: 16 WAV format combinations and odd unknown-chunk padding\n";
  ++passed;
  for (int failure=0;failure<5;++failure) {
    SD_MMC.input = {}; SD_MMC.input.bytes = makeWav(16,2,22050);
    if (failure==0) SD_MMC.input.bytes.pop_back();
    if (failure==1) SD_MMC.input.failSeek = true;
    if (failure==2) SD_MMC.input.stalledSeek = true;
    AudioService bad;
    if (failure==3) bad.cancelAfter = 3;
    assert(!bad.openWav("/invalid-or-cancelled.wav",failure==4 ? 2 : 1));
    assert(bad.clockChanges == 0);
  }
  std::cout << "PASS: truncation, failed/stalled seeks and before/during-parse cancellation\n";
  ++passed;

  WorkerAudioService worker;
  workerUnderTest = &worker;
  try { worker.taskLoop(); } catch (const std::runtime_error&) {}
  assert(worker.newTrackStarts == 1);
  std::cout << "PASS: replacement WAV starts once despite pending wake notification\n";
  ++passed;

  PrinterService printer;
  printer.filterChamberTemperature(28.0f);
  fakeNow += 3600000U;
  const float invalidResult = printer.filterChamberTemperature(NAN);
  currentState.printerConnected = currentState.printerTelemetryValid = true;
  currentState.lastPrinterUpdateMs = fakeNow;
  currentState.chamberTempC = invalidResult;
  float controlTemperature = NAN;
  const bool staleAccepted = invalidResult == 28.0f && panda.controlTemperature(fakeNow, controlTemperature);
  assert(!staleAccepted && isnan(invalidResult));
  assert(!panda.controlTemperature(fakeNow, controlTemperature));
  assert(printer.filterChamberTemperature(35.0f) == 35.0f);
  std::cout << "PASS: invalid chamber measurement fails closed and fresh reading resets filter\n";
  ++passed;

  DeltaPrinter delta;
  delta.workerSnapshot_.chamberTempC = 25;
  delta.workerSnapshot_.chamberSampleMs = 123;
  JsonDocument packet;
  deserializeJson(packet, R"({"temperature_sensor chamber":{"target":40}})");
  delta.apply(packet.as<JsonVariantConst>());
  assert(delta.workerSnapshot_.chamberTempC == 25 && delta.workerSnapshot_.chamberSampleMs == 123);
  deserializeJson(packet, R"({"temperature_sensor chamber":{"temperature":null}})");
  delta.apply(packet.as<JsonVariantConst>());
  assert(isnan(delta.workerSnapshot_.chamberTempC));
  deserializeJson(packet, R"({"temperature_sensor chamber":{"temperature":30}})");
  delta.apply(packet.as<JsonVariantConst>());
  assert(delta.workerSnapshot_.chamberTempC == 30 && delta.workerSnapshot_.chamberSampleMs == fakeNow);
  std::cout << "PASS: actual WS chamber handling distinguishes omitted/null/fresh readings\n";
  ++passed;
  deserializeJson(packet, R"({"print_stats":{"state":"error"}})");
  delta.apply(packet.as<JsonVariantConst>());
  assert(delta.workerSnapshotValid_ && delta.workerSnapshot_.printerState == uint8_t(PrinterState::Error));
  deserializeJson(packet, R"({"print_stats":{"state":"printing","filename":"next.gcode"}})");
  delta.apply(packet.as<JsonVariantConst>());
  assert(delta.workerSnapshot_.printerState == uint8_t(PrinterState::Printing));
  assert(delta.workerSnapshot_.stateSequence == 2 && !strcmp(delta.workerSnapshot_.filename,"next.gcode"));
  std::cout << "PASS: WS Error -> Printing and filename without waiting for HTTP\n";
  ++passed;
  deserializeJson(packet, R"({"extruder":{"temperature":230},"heater_bed":{"temperature":60},"print_task_config":{"filament_color_rgba":["#FF0000FF","#ABCDEF"],"filament_type":["PLA","ABS"]}})");
  delta.apply(packet.as<JsonVariantConst>());
  assert(delta.workerSnapshot_.filamentColorMask == 3 && delta.workerSnapshot_.filamentColorRgb == 0xFF0000);
  deserializeJson(packet, R"({"toolhead":{"extruder":"extruder1"}})");
  delta.apply(packet.as<JsonVariantConst>());
  assert(delta.workerSnapshot_.filamentColorRgb == 0xABCDEF && !strcmp(delta.workerSnapshot_.material,"ABS"));
  assert(delta.workerSnapshot_.bedTempC == 60 && delta.workerSnapshot_.toolTemperaturesC[0] == 230);
  deserializeJson(packet, R"({"extruder":{"temperature":null},"heater_bed":null,"print_task_config":{"filament_color_rgba":["#FF0000"],"filament_type":[]}})");
  delta.apply(packet.as<JsonVariantConst>());
  assert(delta.workerSnapshot_.filamentColorMask == 1 && delta.workerSnapshot_.filamentColorRgb == 0xFFFFFF);
  assert(!strcmp(delta.workerSnapshot_.material,"-") && isnan(delta.workerSnapshot_.bedTempC));
  assert(isnan(delta.workerSnapshot_.toolTemperaturesC[0]));
  std::cout << "PASS: WS tool change, replaced spool lists and explicit null temperatures\n";
  ++passed;
  currentState = SystemState{};
  auto result = delta.workerSnapshot_;
  result.ok = true;
  result.sampleMs = fakeNow - 12000;
  delta.applyResult(result);
  assert(currentState.lastPrinterUpdateMs == result.sampleMs);
  result.ok = false;
  delta.applyResult(result);
  assert(currentState.printerTelemetryValid && currentState.lastPrinterUpdateMs == result.sampleMs);
  result.disconnected = true;
  delta.applyResult(result);
  assert(!currentState.printerTelemetryValid);
  std::cout << "PASS: delayed samples retain acquisition time and disconnect invalidates immediately\n";
  ++passed;
  currentState.chamberTempC = 30; currentState.lastChamberUpdateMs = fakeNow;
  fakeNow += 64000; expireMeasurement(); assert(currentState.chamberTempC == 30);
  fakeNow += 1001; expireMeasurement(); assert(isnan(currentState.chamberTempC));
  currentState.chamberTempC = 30; currentState.lastChamberUpdateMs = UINT32_MAX-100;
  fakeNow = 100; expireMeasurement(); assert(currentState.chamberTempC == 30);
  fakeNow = 3600000;
  std::cout << "PASS: chamber sample age expires independently and survives millis wrap\n";
  ++passed;

  ClockAudioService clockAudio;
  const bool firstFailed = !clockAudio.reconfigureClock(24000);
  const bool secondAccepted = clockAudio.reconfigureClock(24000);
  assert(firstFailed && !secondAccepted && !clockAudio.driverReady_ && !fakeI2sEnabled);
  assert(clockAudio.sampleRate_ == 48000 && clockAudio.txChannel_ == nullptr);
  clockAudio.driverReady_ = true; clockAudio.txChannel_ = &clockAudio; clockAudio.preloadOk = true;
  assert(clockAudio.reconfigureClock(24000) && clockAudio.sampleRate_ == 24000 && fakeI2sEnabled);
  std::cout << "PASS: failed I2S transition does not commit rate; rebuild can recover\n";
  ++passed;
  currentState = SystemState{};
  fakeSettings.value.pandaEnabled = true;
  strlcpy(fakeSettings.value.pandaHost,"test-panda",sizeof(fakeSettings.value.pandaHost));
  panda.configureFromSettings();
  panda.resourcesReleased_.store(false);
  currentState.maintenanceMode = true;
  const int beforeLoops = socketLoops, beforeSends = desiredSends;
  panda.service();
  assert(panda.realtimeResourcesReleased() && socketLoops == beforeLoops && desiredSends == beforeSends);
  currentState.maintenanceMode = false;
  panda.resourcesReleased_.store(false);
  socketHook = [&] { assert(!panda.realtimeResourcesReleased()); currentState.maintenanceMode = true; };
  panda.service();
  assert(panda.realtimeResourcesReleased() && !panda.socketConfigured_ && desiredSends == beforeSends);
  socketHook = nullptr;
  std::cout << "PASS: Panda suspension before/during socket I/O prevents subsequent commands\n";
  ++passed;

  activePanda = &panda;
  panda.resourcesReleased_.store(false);
  currentState = SystemState{};
  OtaService ota;
  assert(compareVersions("v1.0.0","1.0.0") == 0 && compareVersions("1.0.0","1.0.0-audit") == 1);
  assert(compareVersions("0.9.9","1.0.0") == -1 && compareVersions("invalid","1.0.0") == INT8_MIN);
  assert(!ota.startRequest(OtaService::Request::Check));
  taskAllocationOk = true;
  assert(ota.startRequest(OtaService::Request::Check));
  assert(!ota.startRequest(OtaService::Request::Install));
  ota.pendingRequest_ = OtaService::Request::None;
  ota.appPendingValidation_ = true;
  assert(!ota.startRequest(OtaService::Request::SdRecovery));
  ota.appPendingValidation_ = false;
  std::cout << "PASS: OTA versions, allocation retry, concurrent request and pending-validation guards\n";
  ++passed;
  uint32_t startWait = fakeNow;
  assert(!ota.enterMaintenance());
  assert(currentState.otaState == OtaState::Failed && !currentState.maintenanceMode && fakeAudio.releases == 0);
  assert(fakeNow - startWait == 8000);
  panda.resourcesReleased_.store(false);
  delayHook = [&] { panda.service(); };
  assert(ota.enterMaintenance());
  assert(currentState.maintenanceMode && fakeAudio.releases == 1 && panda.realtimeResourcesReleased());
  delayHook = nullptr;
  std::cout << "PASS: OTA refuses missing Panda ack and proceeds only after worker quiescence\n";
  ++passed;
  for (int failure = 0; failure <= 7; ++failure) {
    currentState = SystemState{};
    currentState.audioReady = true;
    recoveryCard = RecoveryCard{};
    Update = FakeUpdate{};
    fakeAudio.mounted = failure != 0;
    if (failure == 1) recoveryCard.image.bytes = 0;
    if (failure == 2) recoveryCard.image.bytes = kMinimumImageBytes - 1;
    if (failure == 3) recoveryCard.image.first = 0;
    if (failure == 4) Update.accept = false;
    if (failure == 5) Update.fullWrite = false;
    if (failure == 6) Update.verify = false;
    const bool success = failure == 7;
    assert(ota.installFromSd() == success);
    assert(!Update.running && Update.began == (failure >= 4) && Update.ended == (failure >= 6));
    assert(Update.aborted == (failure == 5 || failure == 6));
    assert(recoveryCard.archived == success && currentState.maintenanceMode == success);
    assert(success || (currentState.audioReady && currentState.otaState == OtaState::Failed));
  }
  std::cout << "PASS: SD recovery rejects missing or partial images, restores audio and permits retry\n";
  ++passed;
  Stream delayed;
  delayed.delayMs = 200;
  assert(ota.validateImageHeader(delayed, kMinimumImageBytes));
  assert(delayed.peek() == 0xe9);
  delayed.opened = fakeNow;
  delayed.delayMs = 60000;
  assert(!ota.validateImageHeader(delayed, kMinimumImageBytes) && fakeNow - delayed.opened <= 10000);
  std::cout << "PASS: delayed image header is accepted without consuming it; empty stream times out\n";
  ++passed;
  assert(compareVersions("v1.0.0", "1.0.1-test.1") < 0);
  assert(compareVersions("1.0.1", "1.0.1-test.1") > 0);
  assert(compareVersions("1.0.1-test.10", "1.0.1-test.2") > 0);
  assert(compareVersions("1.0.1-test.2", "1.0.1-test.10") < 0);
  assert(compareVersions("1.0.1-test", "1.0.1-test.1") < 0);
  assert(compareVersions("1.0.1-test.9", "1.0.1-test.alpha") < 0);
  assert(compareVersions("1.0.1-beta", "1.0.1-alpha") > 0);
  assert(compareVersions("1.0.1-test.1+build", "1.0.1-test.1") == 0);
  std::cout << "PASS: test builds sort between the previous and upcoming releases and use numeric order\n";
  ++passed;
  std::cout << "Host structure sizes: AppSettings=" << sizeof(AppSettings) << ", SystemState=" << sizeof(SystemState) << '\n';
  return passed == 31 ? 0 : 1;
}
`;
const output = path.join(root, '.pio/host-tests');
fs.mkdirSync(output, { recursive: true });
const cpp = path.join(output, 'runtime-regression.cpp');
const exe = path.join(output, process.platform === 'win32' ? 'runtime-regression.exe' : 'runtime-regression');
fs.writeFileSync(cpp, source);
const build = spawnSync(process.env.CXX || 'g++', ['-std=c++17', '-O0', '-Wall', '-Wextra', '-I', path.join(root,'.pio/libdeps/coronet_os2/ArduinoJson/src'), cpp, '-o', exe], { encoding: 'utf8' });
if (build.stdout) process.stdout.write(build.stdout);
if (build.stderr) process.stderr.write(build.stderr);
if (build.error) throw build.error;
if (build.status !== 0) process.exit(build.status || 1);
const run = spawnSync(exe, [], { encoding: 'utf8', timeout: 10000 });
if (run.stdout) process.stdout.write(run.stdout);
if (run.stderr) process.stderr.write(run.stderr);
if (run.error) throw run.error;
process.exit(run.status || 0);
