#pragma once

/**
 * Hardware/OS abstraction. The UI and core only talk to the device through
 * these functions, so the exact same UI code also builds in the desktop
 * simulator (sim/), where they are faked.
 *
 * Unless noted, functions are safe to call from the LVGL task.
 */

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "core/favorites.h"
#include "core/settings.h"
#include "core/sound_synth.h"

namespace plat {

uint32_t millis();
/** Microsecond counter for profiling (wraps). */
uint64_t micros();

// --- Settings persistence ----------------------------------------------------
/** Loads settings; leaves defaults in place for anything not stored. */
void settingsLoad(core::Settings* s);
void settingsSave(const core::Settings& s);
/** Erases all stored settings including Wi-Fi. */
void settingsErase();
/** Saved aircraft, stored separately from settings. */
void favoritesLoad(std::vector<core::Favorite>* out);
void favoritesSave(const std::vector<core::Favorite>& favs);
/** Silenced aircraft (no sounds for them), stored like the favorites. */
void silencedLoad(std::vector<core::Favorite>* out);
void silencedSave(const std::vector<core::Favorite>& list);

// --- Wi-Fi -------------------------------------------------------------------
enum class WifiState : uint8_t { Idle, Connecting, Connected, Failed };

struct WifiStatus {
  WifiState state = WifiState::Idle;
  char ssid[33] = "";
  char ip[16] = "";
  int rssi = 0;
  /** Short human-readable reason after a failure ("Wrong password", ...). */
  char reason[32] = "";
};

struct WifiNetwork {
  std::string ssid;
  int rssi = 0;
  bool secure = true;
};

WifiStatus wifiStatus();
/** Connects (and keeps reconnecting) to the network. Empty ssid disconnects. */
void wifiConnect(const char* ssid, const char* pass);
/** Drops and rejoins the current network (in the background; returns at once). */
void wifiReconnect();
void wifiScanStart();
/** True once the last scan finished; fills `out` sorted by signal strength. */
bool wifiScanResults(std::vector<WifiNetwork>* out);

/**
 * The radar's own Wi-Fi network, next to the normal connection, for phones
 * that can't reach it through the router. WPA2 with `pass` (8+ characters);
 * on the normal network's channel. The radar is hotspotIp() on it.
 */
bool hotspotStart(const char* ssid, const char* pass);
void hotspotStop();
bool hotspotOn();
/** Phones joined to it right now. */
int hotspotClients();
const char* hotspotIp();

// --- HTTP ----------------------------------------------------------------------
/**
 * Blocking HTTPS GET; returns the HTTP status (or <0 on transport error) and
 * appends the body to `body` as received (a gzip-encoded body stays
 * compressed). `headers` is an optional nullptr-terminated list of
 * name/value pairs. Must NOT be called from the LVGL task.
 */
int httpGet(const char* url, std::string* body, int timeout_ms, const char* const* headers = nullptr);

/**
 * Like httpGet(), but keeps the connection open for the next call to the
 * same host (map tiles: one TLS handshake instead of one per tile). Only
 * call from one task.
 */
int httpGetKeepAlive(const char* url, std::string* body, int timeout_ms);
/** Closes the connections httpGetKeepAlive() keeps open (same task only). */
void httpDropKept();

// --- SD card (call from the network task only) ---------------------------------
struct SdInfo {
  bool mounted = false;
  uint64_t total_bytes = 0;
  uint64_t free_bytes = 0;
  char error[48] = "";  // why mounting failed ("No card", "Not FAT formatted", ...)
};
/** Mounts the card (no-op if mounted); fills `info` either way. */
bool sdMount(SdInfo* info);
void sdUnmount();
/** Current state and free space. */
SdInfo sdInfo();
/** Directory the card is mounted at ("/sdcard"). */
const char* sdRoot();

// --- Time ----------------------------------------------------------------------
/** Wall-clock time in ms since 1970 (UTC). Meaningless until timeValid(). */
int64_t unixTimeMs();
/** True once the clock was set from the internet (SNTP). */
bool timeValid();

// --- Display -----------------------------------------------------------------
void setBrightness(int percent);
/** Raw touch points currently down (screen px), for multi-finger gestures. */
struct TouchPoint {
  int16_t x;
  int16_t y;
};
int touchPoints(TouchPoint* out, int max);

// --- Audio -------------------------------------------------------------------
/** Queues a sound; never blocks. Ignored when audio is unavailable. */
void playSound(core::Sound s);
/** The rate sounds are played at (Hz). */
int soundSampleRate();
/** Replaces a sound (mono 16-bit at soundSampleRate()); an empty clip brings back the built-in one. */
void setSoundClip(core::Sound s, std::vector<int16_t> pcm);
void setVolume(int percent);

// --- Tasks / system ------------------------------------------------------------
void startTask(const char* name, std::function<void()> fn, size_t stack_bytes, int priority);
void sleepMs(uint32_t ms);
void restart();
/**
 * Restarts because the internet stopped answering (this also resets the
 * Wi-Fi chip). netRestarts() counts these restarts in a row, across them;
 * netRestartsClear() once the internet answers again.
 */
void restartForNetwork();
int netRestarts();
void netRestartsClear();
const char* firmwareVersion();
/** Board variant of this build, as in the release file names: "4in-720x720-chip-v1". */
const char* firmwareVariant();
/**
 * Downloads an update image (app only) from `url` into the idle app slot and
 * makes it the one that boots next. Calls progress(done, total) along the way
 * (total 0 if unknown). Doesn't restart. False with a reason in `error`; the
 * running firmware is never touched.
 */
bool installFirmware(const char* url, const std::function<void(size_t done, size_t total)>& progress,
                     std::string* error);
/**
 * The running firmware works. After an update over Wi-Fi the new version
 * starts on probation: if it resets before confirming, the board goes back
 * to the previous one.
 */
void confirmFirmware();
/**
 * Large, long-lived buffers (images, canvases): PSRAM on the device, 64-byte
 * aligned. Internal RAM is reserved for the RTOS, Wi-Fi and display DMA.
 */
void* allocLarge(size_t bytes);
void freeLarge(void* p);
/** allocLarge() calls refused so far (PSRAM full: an icon or tile was skipped). */
uint32_t largeAllocsRefused();

/**
 * Firmware from a file (uploaded from the phone page), written into the idle
 * app slot as it arrives. End with commit = true to check the image and boot
 * it next (without restarting), or false to throw it away. Any task.
 */
bool firmwareWriteBegin(std::string* error);
bool firmwareWrite(const void* data, size_t len, std::string* error);
bool firmwareWriteEnd(bool commit, std::string* error);

/** Hardware random number (for the phone page PIN). */
uint32_t random32();

// --- Web server (the settings page for phones) -----------------------------------
struct WebRequest {
  std::string method;  // "GET", "POST"
  std::string path;    // "/api/status", without the query
  std::string query;   // "pin=1234"
  std::string cookie;  // the Cookie header
  std::string body;    // bodies up to kWebMaxBody, read in full
  size_t content_length = 0;
  /** Larger bodies (firmware): reads the next piece; bytes read, 0 at the end, < 0 on error. */
  std::function<int(char* buf, size_t len)> read;
};
constexpr size_t kWebMaxBody = 32 * 1024;

struct WebResponse {
  int status = 200;
  std::string type = "application/json";
  std::string body;
  std::string set_cookie;  // value of a Set-Cookie header ("" = none)
};

using WebHandler = std::function<WebResponse(WebRequest& req)>;
/**
 * The page's port. Not 80: the Wi-Fi co-processor (ESP32-C6, ESP-Hosted) can
 * run its own network stack ("network split"), and then it keeps incoming
 * connections for itself unless their port is in the main processor's range,
 * 49152-61439, where this one is. (8080 in the simulator.)
 */
extern const int kWebPort;
/**
 * Serves HTTP on the local network on kWebPort. Handlers run in the
 * server's own task, one request at a time.
 */
bool webServerStart(WebHandler handler);
/** Stops serving. A request in progress may take a few seconds to end: that happens in the background. */
void webServerStop();
/** True until a stopped server is really gone (it can't start again before). */
bool webServerStopping();

/** What the web server has seen, for the radar's own phone page screen (problems without a serial cable). */
struct WebStats {
  bool running = false;
  uint32_t requests = 0;      // requests from other devices
  char last_client[16] = "";  // their address
  uint32_t last_ms = 0;       // when (plat::millis())
  char error[48] = "";        // why it didn't start
};
WebStats webStats();

/** Free heap / PSRAM in bytes for the About page. */
size_t freeInternalHeap();
size_t freePsram();

/** Memory and CPU use, for the serial log and the on-screen stats. */
struct Health {
  int cpu[2] = {-1, -1};  // % busy per core since the previous sample in the same slot; -1 = unknown
  size_t ram_free = 0, ram_min = 0;  // internal RAM: free, lowest ever
  size_t psram_free = 0;
  std::string top;        // busiest tasks, e.g. "adsb 31%, lvgl 22%"
};
/** An MQTT broker to send to (Home Assistant). */
struct MqttConfig {
  std::string host;  // address, without mqtt://
  uint16_t port = 1883;
  std::string user, pass;
  std::string will_topic;  // gets "offline" (retained) if the radar drops off
};
/** Connects (or reconnects with a new config) in the background; an empty host stops. */
void mqttStart(const MqttConfig& cfg);
bool mqttConnected();
/** Times connected so far: after each (re)connect, retained messages are sent again. */
uint32_t mqttConnects();
/** Queues a message (QoS 0; never blocks the caller). Dropped while not connected. */
void mqttPublish(const std::string& topic, const std::string& payload, bool retain);
/** A name unique to this board, from its MAC address: "plane_radar_a1b2c3". */
std::string deviceId();

/** A task's stack: its size and the most it has used since it started (bytes). */
struct StackUse {
  const char* name;
  uint32_t size;
  uint32_t peak;
};
/** The radar's own tasks that are running now (cheap: reads each one's stack high-water mark). */
std::vector<StackUse> stackUse();

/** Takes a sample. `slot` (0 or 1) keeps separate CPU baselines for separate users. */
Health sampleHealth(int slot);

/** Why and how often the board has started (kept in flash). */
struct BootInfo {
  const char* reset_reason = "";   // why it last restarted, in words
  bool unexpected = false;         // that was a crash, watchdog or power dip
  uint32_t boots = 0;              // starts counted since the last factory reset
  uint32_t unexpected_resets = 0;  // of which crashes, watchdogs or power dips
  char rolled_back_from[32] = "";  // version left after three quick restarts ("" = none)
};
BootInfo bootInfo();
/**
 * The firmware has run 20 s: the quick-restart count starts over. Three
 * restarts within 20 s of starting (power switched off and on, or a crash
 * loop) go back to the previously installed version.
 */
void bootStable();

}  // namespace plat
