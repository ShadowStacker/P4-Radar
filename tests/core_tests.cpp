// Host unit tests for the platform-independent core (geo, viewport gestures,
// ADS-B parsing, traffic store, traces, sound synthesis). Built by sim/CMakeLists.txt.

#include <chrono>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <thread>
#include <map>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <zlib.h>

#include "core/geo_shapes.h"
#include "data/geo_world.h"
#include "data/airports.h"
#include "core/adsb.h"
#include "core/inflate.h"
#include "data/aircraft_icons.h"
#include "core/backup.h"
#include "core/job_queue.h"
#include "core/logbook.h"
#include "core/replay.h"
#include "adsb_reference.h"
#include "core/clock.h"
#include "cJSON.h"
#include "core/daylog.h"
#include "core/deflate.h"
#include "core/dirty_tiles.h"
#include "core/fwcheck.h"
#include "core/lookup_cache.h"
#include "core/sun.h"
#include "core/watch.h"
#include "core/web.h"
#include "core/failover.h"
#include "core/filter.h"
#include "core/geo.h"
#include "core/inflate.h"
#include "core/jpeg.h"
#include "core/png.h"
#include "core/release_notes.h"
#include "core/rotation.h"
#include "core/route.h"
#include "core/settings_text.h"
#include "core/sound_synth.h"
#include "core/tiles.h"
#include "core/trace.h"
#include "core/update.h"
#include "core/aircraft_types.h"
#include "core/geocode.h"
#include "core/sprite_raster.h"
#include "core/hidden.h"
#include "core/wav.h"
#include "core/net_watch.h"
#include "core/mem_history.h"
#include "core/mqtt.h"
#include "core/traffic.h"
#include "core/viewport.h"
#include "data/jpeg_fixtures.h"

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                        \
  do {                                                                     \
    ++g_checks;                                                            \
    if (!(cond)) {                                                         \
      ++g_failures;                                                        \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
    }                                                                      \
  } while (0)

#define CHECK_NEAR(a, b, tol)                                                              \
  do {                                                                                     \
    ++g_checks;                                                                            \
    const double _a = (a), _b = (b);                                                       \
    if (std::fabs(_a - _b) > (tol)) {                                                      \
      ++g_failures;                                                                        \
      std::printf("FAIL %s:%d: %s = %.6f, expected %.6f +- %g\n", __FILE__, __LINE__, #a, \
                  _a, _b, static_cast<double>(tol));                                       \
    }                                                                                      \
  } while (0)

void testGeo() {
  const core::LatLon eham{52.3086, 4.7639}, kjfk{40.6398, -73.7789};
  CHECK_NEAR(core::distanceKm(eham, kjfk), 5850, 25);
  CHECK_NEAR(core::bearingDeg({0, 0}, {1, 0}), 0, 1e-6);
  CHECK_NEAR(core::bearingDeg({0, 0}, {0, 1}), 90, 1e-6);
  const core::LatLon d = core::destination(eham, 123.0, 42.0);
  CHECK_NEAR(core::distanceKm(eham, d), 42.0, 1e-6);
  CHECK_NEAR(core::bearingDeg(eham, d), 123.0, 0.01);
  CHECK_NEAR(core::wrapLon(190), -170, 1e-9);
  CHECK_NEAR(core::wrapLon(-181), 179, 1e-9);
  // Destination across the antimeridian stays wrapped.
  const core::LatLon e = core::destination({0, 179.9}, 90, 50);
  CHECK(e.lon < -179.0);
}

void testZoomButtons() {
  core::Viewport vp;
  vp.setScreen(800, 800);
  vp.setCenter({44.25, -121.15});
  vp.setRadiusKm(40);
  // Two quick taps add up (the second starts from where the first is going).
  vp.zoomStep(1.25, 1000);
  vp.update(1050);
  vp.zoomStep(1.25, 1050);
  CHECK_NEAR(vp.targetRadiusKm(), 40 / 1.5625, 1e-6);
  for (uint32_t t = 1060; t <= 1400; t += 16) vp.update(t);
  CHECK_NEAR(vp.radiusKm(), 40 / 1.5625, 1e-6);
  CHECK(!vp.animating());
  CHECK_NEAR(vp.center().lat, 44.25, 1e-9);
  // Holding: 1 octave/s, eased in over 300 ms, for 1.3 s -> 1.15 octaves in.
  vp.setRadiusKm(40);
  vp.setZoomRate(1.0, 2000);
  for (uint32_t t = 2016; t <= 3300; t += 16) vp.update(t);
  CHECK_NEAR(vp.radiusKm(), 40 / std::exp2(1.15), 0.4);
  vp.setZoomRate(0, 3300);
  CHECK(!vp.update(3316));
  // Steps and holding stop at the zoom limits.
  for (int i = 0; i < 40; ++i) vp.zoomStep(1.25, 4000);
  CHECK_NEAR(vp.targetRadiusKm(), core::Viewport::kMinRadiusKm, 1e-9);
  vp.setZoomRate(-3.0, 5000);
  for (uint32_t t = 5016; t <= 12000; t += 16) vp.update(t);
  CHECK_NEAR(vp.radiusKm(), core::Viewport::kMaxRadiusKm, 1e-6);
}

void testViewport() {
  core::Viewport vp;
  vp.setScreen(800, 800);
  vp.setCenter({52.0, 5.0});
  vp.setRadiusKm(40);
  CHECK_NEAR(vp.radiusKm(), 40, 1e-9);

  // Center projects to screen center; north is up.
  core::PointF c = vp.project({52.0, 5.0});
  CHECK_NEAR(c.x, 400, 1e-3);
  CHECK_NEAR(c.y, 400, 1e-3);
  core::PointF n = vp.project(core::destination({52.0, 5.0}, 0, 10));
  CHECK_NEAR(n.x, 400, 0.5);
  CHECK_NEAR(n.y, 400 - 10 / vp.kmPerPx(), 0.5);

  // Round trip.
  const core::LatLon g = vp.unproject(123, 654);
  const core::PointF back = vp.project(g);
  CHECK_NEAR(back.x, 123, 1e-3);
  CHECK_NEAR(back.y, 654, 1e-3);

  // Zoom keeps the anchor point fixed.
  const core::LatLon anchor = vp.unproject(600, 250);
  vp.zoomAt(2.0, 600, 250);
  CHECK_NEAR(vp.radiusKm(), 20, 1e-6);
  const core::PointF a2 = vp.project(anchor);
  CHECK_NEAR(a2.x, 600, 0.01);
  CHECK_NEAR(a2.y, 250, 0.01);

  // Dragging right moves the map right: the center moves west.
  const double lon_before = vp.center().lon;
  vp.dragBegin({400, 400}, 0);
  vp.dragUpdate({500, 400}, 16);
  vp.dragEnd(200);  // paused before lift -> no fling
  CHECK(vp.center().lon < lon_before);
  CHECK(!vp.animating());

  // Pinch: fingers spread 2x around a moving midpoint. The map point under the
  // starting midpoint must end up under the final midpoint, at 2x scale.
  vp.setCenter({52.0, 5.0});
  vp.setRadiusKm(40);
  const core::LatLon under = vp.unproject(300, 500);
  vp.pinchBegin({250, 500}, {350, 500});
  vp.pinchUpdate({240, 520}, {360, 520});  // intermediate
  vp.pinchUpdate({250, 560}, {450, 560});  // mid (350,560), distance 200
  vp.pinchEnd();
  CHECK_NEAR(vp.radiusKm(), 20, 1e-6);
  const core::PointF u = vp.project(under);
  CHECK_NEAR(u.x, 350, 0.05);
  CHECK_NEAR(u.y, 560, 0.05);

  // Zoom is clamped.
  vp.zoomAt(1e6, 400, 400);
  CHECK_NEAR(vp.radiusKm(), core::Viewport::kMinRadiusKm, 1e-9);
  vp.zoomAt(1e-6, 400, 400);
  CHECK_NEAR(vp.radiusKm(), core::Viewport::kMaxRadiusKm, 1e-9);

  // flyTo reaches its target exactly.
  vp.flyTo({48.0, 2.0}, 30, 1000, 500);
  CHECK(vp.update(1200));
  vp.update(1600);
  CHECK(!vp.animating());
  CHECK_NEAR(vp.center().lat, 48.0, 1e-9);
  CHECK_NEAR(vp.center().lon, 2.0, 1e-9);
  CHECK_NEAR(vp.radiusKm(), 30, 1e-6);

  // A fast flick keeps gliding, then stops.
  vp.dragBegin({400, 400}, 0);
  for (int i = 1; i <= 5; ++i) vp.dragUpdate({400.0f + i * 20, 400}, i * 10);
  vp.dragEnd(55);
  CHECK(vp.animating());
  uint32_t t = 55;
  while (vp.update(t += 16) && t < 10000) {
  }
  CHECK(t < 10000);

  // A flick, then a menu for 20 s: the map stays put afterwards.
  auto flick = [&vp] {
    vp.setCenter({48.0, 2.0});
    vp.setRadiusKm(30);
    vp.dragBegin({400, 400}, 0);
    for (int i = 1; i <= 5; ++i) vp.dragUpdate({400.0f + i * 20, 400}, i * 10);
    vp.dragEnd(55);
    vp.update(71);
  };
  flick();
  const core::LatLon left_at = vp.center();
  vp.pause();
  CHECK(!vp.update(20071));
  CHECK_NEAR(core::distanceKm(left_at, vp.center()), 0, 1e-9);
  // A stall without a pause moves it one longer step, not 20 s worth.
  flick();
  vp.update(20071);
  CHECK(core::distanceKm(left_at, vp.center()) < 60);
  vp.stopAnimation();
  // The same for a held zoom button; a fly-to still arrives.
  vp.setRadiusKm(30);
  vp.setZoomRate(1.0, 1000);
  vp.update(21000);
  CHECK(vp.radiusKm() > 24);
  vp.pause();
  CHECK(!vp.animating());
  vp.flyTo({48.0, 2.0}, 30, 1000, 500);
  vp.pause();
  vp.update(21000);
  CHECK_NEAR(vp.radiusKm(), 30, 1e-6);

  CHECK_NEAR(core::niceRingStep(40, 4), 10, 1e-9);
  CHECK_NEAR(core::niceRingStep(25, 4), 5, 1e-9);
  CHECK_NEAR(core::niceRingStep(13, 4), 2.5, 1e-9);
  CHECK_NEAR(core::niceRingStep(2, 4), 0.5, 1e-9);
  CHECK_NEAR(core::niceRingStep(250, 4), 50, 1e-9);
}

const char* kSampleJson = R"({
  "ac": [
    {"hex":"484506","flight":"KLM1234 ","r":"PH-BXA","t":"B738","alt_baro":3500,"gs":180.5,
     "track":182.3,"true_heading":180.0,"baro_rate":-768,"squawk":"4521","category":"A3",
     "lat":52.40,"lon":4.80,"seen_pos":2.5},
    {"hex":"3c6444","flight":"DLH4AB  ","t":"A20N","alt_baro":"ground","gs":12,"track":90,
     "lat":52.31,"lon":4.76},
    {"hex":"a1b2c3","flight":"N123AB","alt_geom":12000,"lat":52.5,"lon":5.0,"squawk":"7700"},
    {"hex":"deadbe","flight":"NOPOS"},
    {"hex":"aaaaaa","alt_baro":45000,"lat":52.6,"lon":5.1,"emergency":"general"}
  ],
  "msg":"No error","now":1700000000000,"total":5
})";

void testAdsbParse() {
  std::vector<core::Aircraft> out;
  core::adsb::ParseOptions opt;
  CHECK(core::adsb::parse(kSampleJson, std::strlen(kSampleJson), opt, &out));
  CHECK(out.size() == 3);  // ground and position-less aircraft skipped
  if (out.size() == 3) {
    const core::Aircraft& a = out[0];
    CHECK(std::strcmp(a.callsign, "KLM1234") == 0);  // trailing space trimmed
    CHECK(std::strcmp(a.reg, "PH-BXA") == 0);
    CHECK(std::strcmp(a.type, "B738") == 0);
    CHECK(a.alt_valid && a.alt_ft == 3500);
    CHECK_NEAR(a.track_deg, 182.3, 1e-4);
    CHECK_NEAR(a.heading_deg, 180.0, 1e-4);
    CHECK(a.vrate_fpm == -768);
    CHECK_NEAR(a.seen_pos_s, 2.5, 1e-6);
    CHECK(!a.emergency);
    CHECK(out[1].alt_ft == 12000 && out[1].emergency);  // alt_geom fallback, 7700
    CHECK(out[2].emergency);                           // emergency field
  }

  opt.include_ground = true;
  CHECK(core::adsb::parse(kSampleJson, std::strlen(kSampleJson), opt, &out));
  CHECK(out.size() == 4);
  bool found_ground = false;
  for (const auto& a : out) found_ground |= a.on_ground;
  CHECK(found_ground);

  opt.include_ground = false;
  opt.max_alt_ft = 10000;
  CHECK(core::adsb::parse(kSampleJson, std::strlen(kSampleJson), opt, &out));
  CHECK(out.size() == 1);

  // Military flag (readsb dbFlags bit 0) and the military-only filter.
  const char* mil = R"({"ac":[
    {"hex":"ae1234","flight":"RCH123","t":"C17","dbFlags":1,"alt_baro":24000,"lat":52.1,"lon":5.1},
    {"hex":"ae5678","flight":"DUKE01","t":"H60","dbFlags":3,"alt_baro":1500,"lat":52.2,"lon":5.2},
    {"hex":"484506","flight":"KLM1","t":"B738","dbFlags":2,"alt_baro":9000,"lat":52.3,"lon":5.3},
    {"hex":"484507","flight":"KLM2","t":"B738","alt_baro":9000,"lat":52.4,"lon":5.4}
  ]})";
  core::adsb::ParseOptions mopt;
  CHECK(core::adsb::parse(mil, std::strlen(mil), mopt, &out));
  CHECK(out.size() == 4);
  if (out.size() == 4) CHECK(out[0].military && out[1].military && !out[2].military && !out[3].military);
  mopt.military_only = true;
  CHECK(core::adsb::parse(mil, std::strlen(mil), mopt, &out));
  CHECK(out.size() == 2);
  for (const auto& a : out) CHECK(a.military);

  const char* empty = R"({"ac":null,"msg":"No error"})";
  CHECK(core::adsb::parse(empty, std::strlen(empty), {}, &out));
  CHECK(out.empty());
  const char* broken = R"({"ac":[{"hex":"x")";
  CHECK(!core::adsb::parse(broken, std::strlen(broken), {}, &out));

  CHECK(core::adsb::buildUrl(core::DataSource::AdsbFi, 52.1, 4.2, 18.52) ==
        "https://opendata.adsb.fi/api/v3/lat/52.10000/lon/4.20000/dist/10.0");
  CHECK(core::adsb::buildUrl(core::DataSource::AirplanesLive, 52.1, 4.2, 1000) ==
        "https://api.airplanes.live/v2/point/52.10000/4.20000/250");
  CHECK(core::adsb::buildUrl(core::DataSource::AdsbLol, -33.9, 151.2, 50) ==
        "https://api.adsb.lol/v2/lat/-33.90000/lon/151.20000/dist/27");
}

void testBackup() {
  core::Settings st;
  std::snprintf(st.wifi_ssid, sizeof(st.wifi_ssid), "Home");
  std::snprintf(st.wifi_pass, sizeof(st.wifi_pass), "secret pass");
  std::snprintf(st.wifi_saved[0].ssid, sizeof(st.wifi_saved[0].ssid), "Cabin");
  st.home_lat = 47.25;
  core::Favorite f;
  std::snprintf(f.hex, sizeof(f.hex), "a1b2c3");
  std::snprintf(f.label, sizeof(f.label), "N123AB");
  core::backup::Parts parts;
  parts.settings = core::settings_text::serialize(st);
  parts.favorites = core::settings_text::serializeFavorites({f}, {"N999ZZ"});
  parts.silenced = core::settings_text::serializeFavorites({});
  const std::string text = core::backup::make("v1.23.0, 2026-11-01 10:00", parts);
  CHECK(text.compare(0, 20, "# Plane Radar backup") == 0);

  core::backup::Parts back;
  CHECK(core::backup::split(text, &back));
  CHECK(back.has_settings && back.has_favorites && back.has_silenced);
  core::Settings st2;
  CHECK(core::settings_text::parse(back.settings, &st2) > 50);
  CHECK(std::strcmp(st2.wifi_pass, "secret pass") == 0 && std::strcmp(st2.wifi_saved[0].ssid, "Cabin") == 0);
  CHECK(st2.home_lat == 47.25);
  std::vector<core::Favorite> favs;
  std::vector<std::string> tails;
  core::settings_text::parseFavorites(back.favorites, &favs, &tails);
  CHECK(favs.size() == 1 && std::strcmp(favs[0].hex, "a1b2c3") == 0 && tails.size() == 1 && tails[0] == "N999ZZ");
  favs.clear();
  core::settings_text::parseFavorites(back.silenced, &favs, &tails);
  CHECK(favs.empty());

  // Windows line ends, a section from a newer version, and files that aren't backups.
  std::string crlf;
  for (char c : text) {
    if (c == '\n') crlf += '\r';
    crlf += c;
  }
  crlf += "[[places]]\r\nhome = 1\r\n";
  CHECK(core::backup::split(crlf, &back) && back.has_settings);
  CHECK(back.silenced.find("home = 1") == std::string::npos);
  CHECK(!core::backup::split(parts.settings, &back));
  CHECK(!core::backup::split("", &back));
  CHECK(!core::backup::split("# Plane Radar backup\nnothing", &back));
  CHECK(text.size() < 32 * 1024);  // fits a phone page request read in one go
  std::printf("  backup file: %zu bytes\n", text.size());
}

void testReplay() {
  namespace rp = core::replay;
  std::vector<core::Aircraft> in;
  for (int i = 0; i < 120; ++i) {
    core::Aircraft a;
    std::snprintf(a.hex, sizeof(a.hex), i == 3 ? "~%05x" : "%06x", 0xa00000 + i);
    std::snprintf(a.callsign, sizeof(a.callsign), "KLM%04d", i);
    std::snprintf(a.type, sizeof(a.type), "B738");
    a.lat = 44.25 + i * 0.001234;
    a.lon = -121.15 - i * 0.002;
    a.alt_ft = 1000 + i * 250;
    a.alt_valid = i != 5;
    a.on_ground = i == 7;
    a.emergency = i == 9;
    a.military = i == 11;
    a.track_deg = i * 3.01f;
    a.heading_deg = 359.99f;
    a.gs_kt = 412.3f;
    a.vrate_fpm = -1984;
    in.push_back(a);
  }
  const std::string frame = rp::encodeFrame(1761955200, in);
  CHECK(frame.size() < in.size() * 38);  // compressed
  rp::FrameHeader h;
  CHECK(rp::readHeader(reinterpret_cast<const uint8_t*>(frame.data()), &h) && h.time_s == 1761955200 &&
        h.packed + rp::kHeaderBytes == frame.size());
  std::vector<core::Aircraft> out;
  CHECK(rp::decodeFrame(h, reinterpret_cast<const uint8_t*>(frame.data()) + rp::kHeaderBytes, &out));
  CHECK(out.size() == in.size());
  bool same = out.size() == in.size();
  for (size_t i = 0; same && i < in.size(); ++i) {
    const core::Aircraft &a = in[i], &b = out[i];
    same = std::strcmp(a.hex, b.hex) == 0 && std::strcmp(a.callsign, b.callsign) == 0 && std::strcmp(a.type, b.type) == 0 &&
           std::fabs(a.lat - b.lat) < 1e-6 && std::fabs(a.lon - b.lon) < 1e-6 && a.alt_ft == b.alt_ft &&
           a.alt_valid == b.alt_valid && a.on_ground == b.on_ground && a.emergency == b.emergency &&
           a.military == b.military && std::fabs(a.track_deg - b.track_deg) < 0.01f && std::fabs(b.heading_deg - 359.99f) < 0.01f &&
           std::fabs(b.gs_kt - 412.3f) < 0.06f && b.vrate_fpm == -1984;
  }
  CHECK(same);
  CHECK(!rp::readHeader(reinterpret_cast<const uint8_t*>("garbage garbage!"), &h));
  CHECK(rp::fileName(20261101) == "replay/2026-11-01.rpl" && rp::dateOfFile("2026-11-01.rpl") == 20261101 &&
        rp::dateOfFile("2026-11-01.txt") == 0 && rp::dateOfFile("notes.rpl") == 0);
  CHECK(rp::addDays(20261101, -6) == 20261026 && rp::addDays(20261231, 1) == 20270101 && rp::addDays(20240301, -1) == 20240229);
  const std::string empty = rp::encodeFrame(5, {});
  CHECK(rp::readHeader(reinterpret_cast<const uint8_t*>(empty.data()), &h) &&
        rp::decodeFrame(h, reinterpret_cast<const uint8_t*>(empty.data()) + rp::kHeaderBytes, &out) && out.empty());
}

void testLogbook() {
  namespace lb = core::logbook;
  CHECK(lb::parseHex("a1B2c3") == 0xa1b2c3 && lb::parseHex("~a1b2c") == 0 && lb::parseHex("abc") == 0);
  CHECK(lb::addDays(20261101, 2) == 20261103 && lb::addDays(20261231, 1) == 20270101 &&
        lb::addDays(20240301, -1) == 20240229 && lb::addDays(20261101, -365) == 20251101);

  auto ac = [](const char* hex, const char* cs, const char* type) {
    core::Aircraft a;
    std::snprintf(a.hex, sizeof(a.hex), "%s", hex);
    std::snprintf(a.callsign, sizeof(a.callsign), "%s", cs);
    std::snprintf(a.type, sizeof(a.type), "%s", type);
    return a;
  };
  lb::Book book;
  const int64_t t0 = 1761955200;  // 2025-11-01 00:00 UTC
  std::string csv;
  auto firsts = book.observe({ac("a1b2c3", "KLM12", "B738"), ac("~00001", "TISB", "")}, t0, 20261101, 900, &csv);
  CHECK(firsts.size() == 1 && firsts[0].hex == 0xa1b2c3 && book.aircraft() == 1 && book.visits() == 1);
  CHECK(csv == "2026-11-01,09:00,a1b2c3,KLM12,,B738,first,1761955200\n");
  CHECK(book.learning(20261101) && book.learning(20261102) && !book.learning(20261103));
  // Still around a minute later: same visit. Back after an hour: a new one.
  csv.clear();
  firsts = book.observe({ac("a1b2c3", "KLM12", "B738")}, t0 + 60, 20261101, 901, &csv);
  CHECK(firsts.empty() && csv.empty() && book.visits() == 1);
  firsts = book.observe({ac("a1b2c3", "KLM34", "B738"), ac("3c6444", "DLH4", "A20N")}, t0 + 3700, 20261101, 1001, &csv);
  CHECK(firsts.size() == 1 && book.visits() == 3 && book.aircraft() == 2);
  CHECK(csv.find(",again,") != std::string::npos && csv.find("3c6444,DLH4,,A20N,first") != std::string::npos);
  const lb::Entry* e = book.find(0xa1b2c3);
  CHECK(e && e->visits == 2 && std::strcmp(e->label, "KLM34") == 0 && e->first_date == 20261101);
  // Many aircraft: the index stays right across merges.
  for (int i = 0; i < 1000; ++i) {
    char hex[8];
    std::snprintf(hex, sizeof(hex), "%06x", 0x100000 + i * 7);
    book.observe({ac(hex, "X", "C172")}, t0 + 4000 + i, 20261102, 1200, nullptr);
  }
  CHECK(book.aircraft() == 1002 && book.find(0x100000 + 999 * 7) != nullptr && book.find(0x100001) == nullptr);
  CHECK(book.frequent(1).size() == 1 && book.frequent(1)[0].hex == 0xa1b2c3);
  CHECK(book.newest(2).size() == 2 && book.newest(2)[0].hex == 0x100000 + 999 * 7);

  // Rebuilt from the file: the same totals.
  std::string file = std::string(lb::csvHeader()) + csv;
  lb::Book again;
  size_t start = 0;
  while (start < file.size()) {
    size_t end = file.find('\n', start);
    if (end == std::string::npos) end = file.size();
    again.loadLine(file.substr(start, end - start));
    start = end + 1;
  }
  again.loadLine("garbage line");
  again.loaded();
  CHECK(again.aircraft() == 2 && again.visits() == 2 && again.startDate() == 20261101);
  const lb::Entry* r = again.find(0xa1b2c3);
  CHECK(r && r->visits == 1 && std::strcmp(r->label, "KLM34") == 0);  // the first line came before this csv
  // A big book, lines out of order: the same result as adding them one by one would give.
  {
    struct Ref {
      uint32_t first_date = 0, visits = 0;
      int64_t first_s = INT64_MAX, last_s = INT64_MIN;
      std::string label, type;
    };
    std::map<uint32_t, Ref> ref;
    lb::Book big;
    uint32_t seed = 12345;
    auto rnd = [&seed]() { seed = seed * 1103515245u + 12345u; return (seed >> 8) & 0xffff; };
    int min_date = 99999999;
    for (int i = 0; i < 20000; ++i) {
      const uint32_t hex = 0x400000 + rnd() % 700;
      const int day = 1 + static_cast<int>(rnd() % 28);
      const int date = 20260100 + day;
      const int64_t t = 1767225600LL + day * 86400LL + rnd() % 80000;
      const std::string label = "L" + std::to_string(rnd() % 50);
      const std::string type = (rnd() % 4) ? "B738" : "";
      char line[160];
      std::snprintf(line, sizeof(line), "2026-01-%02d,12:00,%06x,%s,,%s,1,%lld", day, static_cast<unsigned>(hex),
                    label.c_str(), type.c_str(), static_cast<long long>(t));
      big.loadLine(line, std::strlen(line));
      Ref& r = ref[hex];
      ++r.visits;
      if (t < r.first_s) { r.first_s = t; }
      if (r.first_date == 0 || static_cast<uint32_t>(date) < r.first_date) r.first_date = static_cast<uint32_t>(date);
      if (t >= r.last_s) { r.last_s = t; r.label = label; if (!type.empty()) r.type = type; }
      else if (r.type.empty() && !type.empty()) {}
      min_date = std::min(min_date, date);
    }
    big.loaded();
    bool same = big.aircraft() == ref.size() && big.visits() == 20000 && big.startDate() == min_date;
    for (const auto& kv : ref) {
      const lb::Entry* e = big.find(kv.first);
      same = same && e && e->visits == kv.second.visits && e->first_s == kv.second.first_s &&
             e->last_s == kv.second.last_s && e->first_date == kv.second.first_date && kv.second.label == e->label;
    }
    CHECK(same);
    // Speed: 100,000 lines.
    lb::Book timed;
    const auto t0c = std::chrono::steady_clock::now();
    for (int i = 0; i < 100000; ++i) {
      char line[160];
      const int n = std::snprintf(line, sizeof(line), "2026-01-05,12:00,%06x,N%d,,C172,1,%d", 0x200000 + i % 30000, i,
                                  1767600000 + i);
      timed.loadLine(line, static_cast<size_t>(n));
    }
    timed.loaded();
    const long ms = static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0c).count());
    std::printf("  logbook load, 100000 lines: %ld ms\n", ms);
    CHECK(timed.aircraft() == 30000 && timed.visits() == 100000);
  }
  // Seen again soon after a restart: not a new visit.
  csv.clear();
  again.observe({ac("3c6444", "DLH4", "A20N")}, t0 + 3800, 20261101, 1003, &csv);
  CHECK(csv.empty());
}

void testPlaces() {
  core::Settings st;
  std::vector<std::string> problems;
  CHECK(core::settings_text::parse("place1 = Cabin, 44.123456, -121.5, 30 km\nplace2 = Work,45,-122\nplace3 = bad, 95, 0\n",
                                   &st, &problems) == 2);
  CHECK(problems.size() == 1);
  CHECK(std::strcmp(st.places[0].name, "Cabin") == 0 && std::fabs(st.places[0].lat - 44.123456) < 1e-9 &&
        st.places[0].lon == -121.5 && st.places[0].radius_km == 30.0f);
  CHECK(std::strcmp(st.places[1].name, "Work") == 0 && st.places[1].radius_km == 25.0f);
  CHECK(st.places[2].name[0] == '\0');
  const std::string text = core::settings_text::serialize(st);
  CHECK(text.find("place1 = Cabin, 44.12346, -121.50000, 30\n") != std::string::npos);
  CHECK(text.find("place3 = \n") != std::string::npos);
  core::Settings back;
  core::settings_text::parse(text, &back, nullptr);
  CHECK(std::strcmp(back.places[0].name, "Cabin") == 0 && back.places[1].radius_km == 25.0f && back.places[3].name[0] == '\0');
  CHECK(core::settings_text::parse("place1 = off\n", &back, nullptr) == 1 && back.places[0].name[0] == '\0');
  // Bookmarks 5-8 live in places_more; the same keys continue.
  CHECK(core::settings_text::parse("place5 = Lake, 43.5, -121.0, 12\nplace8 = Ridge, 44, -120\n", &back, nullptr) == 2);
  CHECK(std::strcmp(back.places_more[0].name, "Lake") == 0 && back.places_more[0].radius_km == 12.0f);
  CHECK(std::strcmp(core::bookmark(back, 7).name, "Ridge") == 0 && &core::bookmark(back, 7) == &back.places_more[3]);
  CHECK(&core::bookmark(back, 2) == &back.places[2]);
  const std::string text8 = core::settings_text::serialize(back);
  CHECK(text8.find("place5 = Lake, 43.50000, -121.00000, 12\n") != std::string::npos);
  CHECK(text8.find("# Bookmarks:") != std::string::npos);
  CHECK(core::settings_text::toJson(st).find("\"type\":\"place\"") != std::string::npos);
  core::Settings sw;
  CHECK(sw.sweep_rpm == 4);
  CHECK(core::settings_text::parse("sweep_rpm = 1\n", &sw, nullptr) == 1 && sw.sweep_rpm == 1);
  CHECK(core::settings_text::parse("sweep_rpm = 0\n", &sw, nullptr) == 1 && sw.sweep_rpm == 1);  // clamped
}

std::string makeWav(int format, int channels, int rate, int bits, const std::vector<double>& mono_samples) {
  std::string data;
  for (double v : mono_samples) {
    for (int c = 0; c < channels; ++c) {
      if (format == 3) {
        float f = static_cast<float>(v);
        data.append(reinterpret_cast<const char*>(&f), 4);
      } else if (bits == 8) {
        data.push_back(static_cast<char>(static_cast<int>(std::lround(v * 127)) + 128));
      } else {
        const int64_t x = std::llround(v * ((1LL << (bits - 1)) - 1));
        for (int b = 0; b < bits / 8; ++b) data.push_back(static_cast<char>((x >> (8 * b)) & 0xFF));
      }
    }
  }
  auto le = [](uint32_t v, int n) {
    std::string s;
    for (int i = 0; i < n; ++i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
    return s;
  };
  std::string fmt = le(format, 2) + le(channels, 2) + le(rate, 4) + le(rate * channels * bits / 8, 4) +
                    le(channels * bits / 8, 2) + le(bits, 2);
  std::string out = "RIFF" + le(4 + 8 + 16 + 8 + 8 + data.size(), 4) + "WAVE";
  out += "LIST" + le(4, 4) + "INFO";  // a chunk to skip
  out += "fmt " + le(16, 4) + fmt + "data" + le(data.size(), 4) + data;
  return out;
}

void testWav() {
  namespace wav = core::wav;
  std::vector<double> ramp;
  for (int i = 0; i < 1000; ++i) ramp.push_back(std::sin(i * 0.05) * 0.5);
  std::vector<int16_t> out;
  std::string err;
  for (int bits : {8, 16, 24, 32}) {
    for (int ch : {1, 2}) {
      const std::string w = makeWav(1, ch, 22050, bits, ramp);
      CHECK(wav::decode(reinterpret_cast<const uint8_t*>(w.data()), w.size(), 22050, 10, &out, &err));
      CHECK(out.size() == 1000);
      if (out.size() == 1000) CHECK(std::abs(out[100] - std::lround(std::sin(5.0) * 0.5 * 32767)) < (bits == 8 ? 300 : 3));
    }
  }
  std::string w = makeWav(3, 2, 44100, 32, ramp);
  CHECK(wav::decode(reinterpret_cast<const uint8_t*>(w.data()), w.size(), 22050, 10, &out, &err) && out.size() == 500);
  CHECK(std::abs(out[50] - std::lround(std::sin(5.0) * 0.5 * 32767)) < 3);  // every other one
  // Cut to the longest allowed.
  CHECK(wav::decode(reinterpret_cast<const uint8_t*>(w.data()), w.size(), 22050, 0.01, &out, &err) && out.size() == 220);
  // Broken files.
  CHECK(!wav::decode(reinterpret_cast<const uint8_t*>("RIFF"), 4, 22050, 10, &out, &err));
  std::string adpcm = makeWav(2, 1, 22050, 16, ramp);
  CHECK(!wav::decode(reinterpret_cast<const uint8_t*>(adpcm.data()), adpcm.size(), 22050, 10, &out, &err) &&
        err.find("unsupported") != std::string::npos);
  std::string cut = makeWav(1, 1, 22050, 16, ramp).substr(0, 600);
  CHECK(wav::decode(reinterpret_cast<const uint8_t*>(cut.data()), cut.size(), 22050, 10, &out, &err) && !out.empty() &&
        out.size() < 300);
  for (size_t n = 0; n < 80; ++n) wav::decode(reinterpret_cast<const uint8_t*>(w.data()), n, 22050, 10, &out, &err);
  CHECK(std::string(wav::fileName(core::Sound::FirstTime)) == "first_time.wav");
  CHECK(std::string(wav::fileName(core::Sound::NewAircraft)) == "aircraft_detected.wav");
  CHECK(std::string(wav::fileName(core::Sound::Alert)) == "proximity.wav");
  for (int i = 0; i < static_cast<int>(core::Sound::kCount); ++i) CHECK(wav::fileName(static_cast<core::Sound>(i)) != nullptr);
}

void testAircraftIcons() {
  using core::aircraft::Icon;
  using core::aircraft::iconFor;
  // Checked by mask name, so the table can grow without touching this.
  auto icon = [](const char* type, const char* cat) {
    return std::string(core::aircraft::iconName(core::aircraft::iconFor(type, cat)));
  };
  // The busiest types have their own icons in the same style as their family.
  CHECK(icon("A320", "A3") == "x_a320" && icon("A20N", "A3") == "x_a320" && icon("a21n", "") == "x_a321");
  CHECK(icon("B738", "A3") == "x_b738" && icon("B38M", "A3") == "x_b738" && icon("B37M", "A3") == "x_b737" &&
        icon("B739", "A3") == "x_b739");
  CHECK(icon("B789", "A5") == "x_b789" && icon("B78X", nullptr) == "x_b78x" && icon("A359", "A5") == "x_a359");
  CHECK(icon("B744", "A5") == "x_b744" && icon("A388", "A5") == "x_a388" && icon("B748", "A5") == "x_b748");
  CHECK(icon("C17", "A5") == "x_c17" && icon("C130", "A3") == "x_c130" && icon("A400", "A5") == "x_a400");
  CHECK(icon("CRJ9", "A3") == "x_crj9" && icon("E145", "A2") == "x_e145" && icon("F100", "A3") == "x_f100");
  // Ground stations and vehicles in the feed use the ground icon.
  CHECK(iconFor("TWR", "") == Icon::Ground && iconFor("GND", "C2") == Icon::Ground);
  // Propeller aircraft get propeller icons: BE99 a twin turboprop, PC-12 a single.
  CHECK(icon("BE99", "A2") == "g_twin_turboprop" && icon("PC12", "A1") == "x_pc12" && icon("C172", "A1") == "x_c172");
  CHECK(icon("BE20", "A1") == "x_be20" && icon("B350", "A2") == "x_b350" && icon("DHC6", "A2") == "x_dhc6");
  CHECK(icon("SLG2", "A1") == "x_sling" && icon("EPIC", "A2") == "x_tbm9" && icon("M700", "A1") == "x_pa46");
  // Warbirds, experimentals, military, helicopters.
  CHECK(icon("P51", "A1") == "x_p51" && icon("SPIT", "A1") == "x_spit" && icon("B17", "A3") == "x_b17");
  CHECK(icon("LGEZ", "A1") == "x_lgez" && icon("ST75", "A1") == "x_stearman" && icon("PTS2", "A1") == "x_pitts");
  CHECK(icon("F35", "A6") == "x_f35" && icon("EUFI", "A6") == "x_eufi" && icon("K35R", "A5") == "x_kc135");
  CHECK(icon("E3TF", "A5") == "g_awacs" && icon("B52", "A5") == "g_b52" && icon("MQ9", "B6") == "x_mq9");
  CHECK(icon("R44", "A7") == "x_r44" && icon("H47", "A7") == "x_h47" && icon("KA52", "A7") == "x_ka52" && icon("H60", "A7") == "x_h60");
  // Balloons, airships, gliders, gyroplanes, drones, powered parachutes, fan favourites.
  CHECK(icon("BALL", "B2") == "x_balloon" && icon("SHIP", "B2") == "x_blimp" && icon("", "B2") == "x_balloon");
  CHECK(icon("GLID", "B1") == "x_glider" && icon("", "B1") == "x_glider" && icon("GLIM", "B1") == "x_motorglider" &&
        icon("AS21", "B1") == "x_glider2" && icon("L13M", "B1") == "x_blanik");
  CHECK(icon("GYRO", "A1") == "x_gyro" && icon("CLON", "A1") == "x_gyro_cabin" && icon("DRON", "B6") == "x_quad" &&
        icon("PARA", "B4") == "x_ppc");
  CHECK(icon("TRIM", "A2") == "x_trimotor" && icon("X59", "A6") == "x_x59" && icon("DR1", "A1") == "x_dr1" &&
        icon("ERCO", "A1") == "x_erco" && icon("V10", "A2") == "x_ov10" && icon("TU95", "A5") == "x_tu95");
  // Codes the table used to miss: the Kodiak's K100, the ICON A5, the SeaRey, light sport aircraft.
  CHECK(icon("K100", "A1") == "x_kodi" && icon("A5", "A1") == "x_icona5" && icon("SREY", "A1") == "x_icona5" &&
        icon("FDCT", "A1") == "x_rv12" && icon("PA11", "A1") == "x_j3" && icon("AC11", "A1") == "x_pa24");
  // The Pipistrel Alpha Trainer is a high-wing two-seater, not a hang glider ("ultralight" icon).
  CHECK(icon("PIAT", "A1") == "x_piat" && icon("PIVE", "A1") == "x_piat" && icon("ULAC", "B4") == "b4");
  // Types without an icon of their own get their ICAO class's: a light twin, a turboprop, a helicopter...
  CHECK(icon("AP32", "A1") == "g_single_high" && icon("GA7", "A1") == "g_twin_piston" &&
        icon("RLU1", "") == "g_single_high" && icon("EMER", "C1") == "c0" && icon("UHEL", "") == "a7");
  CHECK(icon("Y20", "A5") == "x_y20" && icon("L29", "A6") == "x_l29" && icon("ACAM", "A1") == "x_aircam" &&
        icon("PETR", "A1") == "x_petrel" && icon("C408", "A2") == "x_c408" && icon("FFLO", "B6") == "x_quad");
  // Unknown types: the emitter category, then the generic icon.
  CHECK(iconFor("ZZZZ", "A1") == Icon::Light && iconFor("", "A5") == Icon::Heavy && iconFor(nullptr, "A7") == Icon::Rotor);
  CHECK(iconFor("", "B1") == Icon::Glider && iconFor("", "B6") == Icon::Drone && iconFor("", "C1") == Icon::Ground);
  CHECK(iconFor("", "") == Icon::Generic && iconFor(nullptr, nullptr) == Icon::Generic && iconFor("TOOLONGTYPE", "") == Icon::Generic);
  CHECK(static_cast<int>(Icon::kCount) > 300);
  // Every icon has a mask and a sensible size; heavier ones are bigger.
  for (int i = 0; i < static_cast<int>(Icon::kCount); ++i) {
    const Icon ic = static_cast<Icon>(i);
    bool found = false;
    for (int m = 0; m < data::kIconMaskCount; ++m) found |= std::strcmp(data::kIconMasks[m].name, core::aircraft::iconName(ic)) == 0;
    CHECK(found);
    CHECK(core::aircraft::baseSize(ic) >= 16 && core::aircraft::baseSize(ic) <= 60);
  }
  auto size = [](const char* type) { return core::aircraft::baseSize(core::aircraft::iconFor(type, "")); };
  CHECK(size("R22") < size("C172") && size("C172") < size("C56X") && size("C56X") < size("A320") &&
        size("A320") < size("B77W") && size("B77W") <= size("A388"));
  // Each mask unpacks to size x size bytes.
  for (int m = 0; m < data::kIconMaskCount; ++m) {
    std::string px;
    CHECK(core::inflateRaw(data::kIconMasks[m].data, data::kIconMasks[m].len, &px, 1 << 20) &&
          px.size() == static_cast<size_t>(data::kIconMasks[m].size) * data::kIconMasks[m].size);
  }
}

void testSpriteRaster() {
  // A 32 px mask with a block near the top ("the nose").
  const int n = 32;
  std::vector<uint8_t> src(n * n, 0);
  for (int y = 2; y < 8; ++y)
    for (int x = 13; x < 19; ++x) src[y * n + x] = 255;
  const int d = 16;
  std::vector<uint8_t> dst(d * d);
  auto centroid = [&](float* cx, float* cy) {
    double sx = 0, sy = 0, w = 0;
    for (int y = 0; y < d; ++y)
      for (int x = 0; x < d; ++x) {
        sx += dst[y * d + x] * (x + 0.5);
        sy += dst[y * d + x] * (y + 0.5);
        w += dst[y * d + x];
      }
    *cx = static_cast<float>(sx / w);
    *cy = static_cast<float>(sy / w);
    return w;
  };
  float cx, cy;
  core::sprite::rotateMask(src.data(), n, dst.data(), d, d, 0);
  const double w0 = centroid(&cx, &cy);
  CHECK(std::fabs(cx - 8) < 0.3f && cy < 4);  // up
  core::sprite::rotateMask(src.data(), n, dst.data(), d, d, 90);
  centroid(&cx, &cy);
  CHECK(cx > 12 && std::fabs(cy - 8) < 0.3f);  // east: right
  core::sprite::rotateMask(src.data(), n, dst.data(), d, d, 180);
  const double w180 = centroid(&cx, &cy);
  CHECK(std::fabs(cx - 8) < 0.3f && cy > 12);  // down
  core::sprite::rotateMask(src.data(), n, dst.data(), d, d, 270);
  centroid(&cx, &cy);
  CHECK(cx < 4 && std::fabs(cy - 8) < 0.3f);  // west: left
  CHECK(std::fabs(w0 - w180) / w0 < 0.05 && std::fabs(w0 - 255.0 * 36 / 4) / w0 < 0.1);  // scaled area kept
  // A row stride wider than the image is respected.
  std::vector<uint8_t> wide(d * 20, 7);
  core::sprite::rotateMask(src.data(), n, wide.data(), d, 20, 0);
  CHECK(wide[16] == 7 && wide[19] == 7 && wide[20 + 16] == 7);
}

void testHidden() {
  namespace h = core::hidden;
  CHECK(h::keyOf("a1b2c3") != 0 && h::keyOf("A1B2C3") == h::keyOf("a1b2c3"));
  CHECK(h::keyOf("000000") != 0);
  CHECK(h::keyOf("~a1b2c3") != 0 && h::keyOf("~a1b2c3") != h::keyOf("a1b2c3"));
  CHECK(h::keyOf("") == 0 && h::keyOf("xyz") == 0 && h::keyOf("a1b2c") == 0 && h::keyOf("a1b2c3d") == 0);
  h::List list;
  core::Aircraft a;
  std::snprintf(a.hex, sizeof(a.hex), "A1B2C3");
  std::snprintf(a.callsign, sizeof(a.callsign), "N123AB  ");
  std::snprintf(a.type, sizeof(a.type), "C172");
  CHECK(list.add(a) && !list.add(a) && list.size() == 1);
  CHECK(list.contains("a1b2c3") && std::strcmp(list.entries()[0].label, "N123AB") == 0);
  core::Aircraft b;
  std::snprintf(b.hex, sizeof(b.hex), "~0000ff");
  std::snprintf(b.reg, sizeof(b.reg), "TISB-1");
  CHECK(list.add(b) && list.size() == 2);
  core::Aircraft bad;
  CHECK(!list.add(bad));  // no hex code
  // No limit.
  for (int i = 0; i < 5000; ++i) {
    core::Aircraft x;
    std::snprintf(x.hex, sizeof(x.hex), "%06x", 0x100000 + i);
    list.add(x);
  }
  CHECK(list.size() == 5002 && list.contains("101387") && !list.contains("200000"));
  CHECK(std::is_sorted(list.entries().begin(), list.entries().end(),
                       [](const h::Entry& x, const h::Entry& y) { return x.key < y.key; }));
  // Filtering a feed.
  std::vector<core::Aircraft> feed(3);
  std::snprintf(feed[0].hex, sizeof(feed[0].hex), "a1b2c3");
  std::snprintf(feed[1].hex, sizeof(feed[1].hex), "abcdef");
  std::snprintf(feed[2].hex, sizeof(feed[2].hex), "~0000ff");
  list.filter(&feed);
  CHECK(feed.size() == 1 && std::strcmp(feed[0].hex, "abcdef") == 0);
  // The file, both ways.
  h::List small;
  small.add(a);
  small.add(b);
  const std::string text = small.serialize();
  CHECK(text.find("a1b2c3 N123AB C172\n") != std::string::npos && text.find("~0000ff TISB-1\n") != std::string::npos);
  h::List back;
  back.parse(text + "\n  bad line\nabcdef  # just a hex\n123456 - B738\nzzzzzz X\n");
  CHECK(back.size() == 4 && back.contains("a1b2c3") && back.contains("~0000ff") && back.contains("abcdef") &&
        back.contains("123456"));
  CHECK(std::strcmp(back.entries()[0].type, "B738") == 0 || std::strcmp(back.entries()[1].type, "B738") == 0);
  CHECK(back.remove(h::keyOf("abcdef")) && !back.remove(h::keyOf("abcdef")) && back.size() == 3);
}

void testGeocode() {
  namespace g = core::geocode;
  CHECK(g::urlEncode("Bend, OR") == "Bend%2C%20OR");
  CHECK(g::urlEncode("S\xC3\xA3o Paulo") == "S%C3%A3o%20Paulo");  // UTF-8 kept byte by byte
  CHECK(g::searchUrl("  Oregon ") ==
        "https://nominatim.openstreetmap.org/search?format=jsonv2&accept-language=en&limit=6&q=Oregon");
  const char* json = R"([
    {"place_id":1,"lat":"44.0581728","lon":"-121.3153096","category":"boundary","type":"administrative",
     "addresstype":"city","name":"Bend","display_name":"Bend, Deschutes County, Oregon, United States",
     "boundingbox":["43.9907","44.1215","-121.3907","-121.2482"]},
    {"place_id":2,"lat":"43.9792797","lon":"-120.737257","addresstype":"state","name":"Oregon",
     "display_name":"Oregon, United States","boundingbox":["41.9917941","46.2991083","-124.7035","-116.4632"]},
    {"place_id":3,"lat":"39.7837304","lon":"-100.445882","addresstype":"country","name":"United States",
     "display_name":"United States","boundingbox":["-14.7608","71.5399","-180.0","180.0"]},
    {"place_id":4,"lat":"bad","lon":"1"},
    {"place_id":5,"lat":"10","lon":"20","type":"peak","display_name":"Nameless Peak, Somewhere"}
  ])";
  std::vector<g::Result> r;
  CHECK(g::parse(json, std::strlen(json), &r));
  CHECK(r.size() == 4);  // the one without a usable position is skipped
  if (r.size() == 4) {
    CHECK(r[0].name == "Bend" && r[0].detail == "Deschutes County, Oregon, United States" && r[0].kind == "city");
    CHECK(std::fabs(r[0].lat - 44.0581728) < 1e-9 && std::fabs(r[0].lon + 121.3153096) < 1e-9);
    CHECK(r[0].radius_km > 6 && r[0].radius_km < 12);    // ~14.6 km across
    CHECK(r[1].kind == "state" && r[1].radius_km > 300 && r[1].radius_km < 460);
    CHECK(r[2].detail.empty() && r[2].radius_km == core::Viewport::kMaxRadiusKm);  // as far out as the radar goes
    CHECK(r[3].name == "Nameless Peak" && r[3].detail == "Somewhere" && r[3].kind == "peak" && r[3].radius_km == 25);
  }
  CHECK(g::parse("[]", 2, &r) && r.empty());
  CHECK(!g::parse("{\"error\":\"x\"}", 13, &r));
  CHECK(!g::parse("<html>", 6, &r));
  CHECK(g::radiusForBox(44.0, 44.0, -121.0, -121.0) == 5.0);  // a point: the closest zoom it gets
}

void testNetWatch() {
  using A = core::NetWatch::Action;
  core::NetWatch w;
  CHECK(w.poll(0, true) == A::None);
  // Two failures aren't an outage, however long ago the first was.
  w.failed(1000);
  w.failed(70000);
  CHECK(!w.failing());
  CHECK(w.poll(400000, true) == A::None);
  w.failed(71000);
  CHECK(w.failing());
  CHECK(w.poll(50000, true) == A::None);   // under a minute
  CHECK(w.poll(61000, true) == A::Reconnect);
  CHECK(w.poll(62000, true) == A::None);   // once
  CHECK(w.poll(181000, true) == A::Reconnect);  // again two minutes later
  CHECK(w.poll(300500, false) == A::None);  // restart not allowed (and no reconnect due yet)
  CHECK(w.poll(302000, true) == A::Restart);
  CHECK(w.poll(303000, true) != A::Restart);  // restart only once
  // Any HTTP answer clears it.
  w.ok();
  CHECK(!w.failing());
  CHECK(w.poll(900000, true) == A::None);
  // Wi-Fi that never connected since the start is the Wi-Fi driver's job.
  for (int i = 0; i < 5; ++i) w.failed(1000000 + i);
  w.offline(1000010, false);
  CHECK(!w.failing());
  CHECK(w.poll(2000000, true) == A::None);
  // Wi-Fi that worked and can't get back: restart after 5 minutes, no rejoin
  // step (the driver is already retrying).
  w.offline(3000000, true);
  CHECK(w.failing());
  CHECK(w.poll(3000000 + 61000, true) == A::None);
  w.offline(3000000 + 200000, true);  // still out: the outage keeps its start
  CHECK(w.poll(3000000 + 299000, true) == A::None);
  CHECK(w.poll(3000000 + 300000, true) == A::Restart);
  w.ok();
  // Failing requests, then Wi-Fi dropping: one outage, timed from the first failure.
  for (int i = 0; i < 3; ++i) w.failed(4000000 + i);
  CHECK(w.poll(4000000 + 61000, true) == A::Reconnect);
  w.offline(4000000 + 62000, true);
  CHECK(w.poll(4000000 + 300000, true) == A::Restart);
  w.ok();
  // millis() wrapping around doesn't matter.
  for (int i = 0; i < 3; ++i) w.failed(0xFFFFF000u);
  CHECK(w.poll(0xFFFFF000u + 61000u, true) == A::Reconnect);
}

void testJobQueue() {
  core::JobQueue q(1000);
  std::vector<int> ran;
  CHECK(q.push([&] { ran.push_back(1); }, 600, false));
  CHECK(q.push([&] { ran.push_back(2); }, 300, true));
  CHECK(!q.push([&] { ran.push_back(3); }, 200, true));  // a cache write over the cap: refused
  CHECK(q.push([&] { ran.push_back(4); }, 500, false));  // a must-write goes in anyway
  CHECK(q.pending() == 3 && q.bytes() == 1400 && q.dropped() == 1);
  CHECK(q.waitForJob(0));
  while (q.runOne()) {}
  CHECK((ran == std::vector<int>{1, 2, 4}) && q.pending() == 0 && q.bytes() == 0 && !q.busy());
  CHECK(!q.waitForJob(1));
  // Another thread hands over work; it runs in order on the consumer.
  std::atomic<int> sum{0};
  std::thread producer([&] {
    for (int i = 1; i <= 100; ++i) q.push([&sum, i] { sum += i; }, 10, false);
  });
  int done = 0;
  while (done < 100) {
    if (q.runOne()) ++done;
    else q.waitForJob(10);
  }
  producer.join();
  CHECK(sum == 5050);
}

bool sameAircraft(const std::vector<core::Aircraft>& a, const std::vector<core::Aircraft>& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    const core::Aircraft& x = a[i];
    const core::Aircraft& y = b[i];
    if (std::strcmp(x.hex, y.hex) || std::strcmp(x.callsign, y.callsign) || std::strcmp(x.reg, y.reg) ||
        std::strcmp(x.type, y.type) || std::strcmp(x.squawk, y.squawk) || std::strcmp(x.category, y.category) ||
        x.lat != y.lat || x.lon != y.lon || x.track_deg != y.track_deg || x.heading_deg != y.heading_deg ||
        x.gs_kt != y.gs_kt || x.alt_ft != y.alt_ft || x.vrate_fpm != y.vrate_fpm || x.seen_pos_s != y.seen_pos_s ||
        x.alt_valid != y.alt_valid || x.on_ground != y.on_ground || x.emergency != y.emergency ||
        x.military != y.military) {
      return false;
    }
  }
  return true;
}

/** The streaming parser against the old cJSON one, on generated feed responses and broken ones. */
void testAdsbStreaming() {
  {
    // Nested far deeper than any feed: refused, without running out of stack.
    core::adsb::ParseOptions opt;
    std::vector<core::Aircraft> got;
    const std::string deep = "{\"ac\":" + std::string(100000, '[') + std::string(100000, ']') + "}";
    CHECK(!core::adsb::parse(deep.data(), deep.size(), opt, &got));
    const std::string ok = R"({"ac":[{"hex":"abc123","lat":44.1,"lon":-121.2,"alt_baro":5000,"x":[[[1]]]}]})";
    CHECK(core::adsb::parse(ok.data(), ok.size(), opt, &got) && got.size() == 1);
  }
  uint32_t seed = 12345;
  auto rnd = [&seed](uint32_t n) {
    seed = seed * 1664525u + 1013904223u;
    return (seed >> 8) % n;
  };
  auto numStr = [&]() -> std::string {
    static const char* const forms[] = {"%d", "%.1f", "%.6f", "%.3e", "-%d", "%dE2", "-%.2f"};
    char b[48];
    const char* f = forms[rnd(7)];
    if (std::strchr(f, 'd') && !std::strchr(f, 'f') && !std::strchr(f, 'e')) {
      std::snprintf(b, sizeof(b), f, static_cast<int>(rnd(50000)));
    } else {
      std::snprintf(b, sizeof(b), f, rnd(1000000) / 1000.0);
    }
    return b;
  };
  auto strStr = [&]() -> std::string {
    static const char* const parts[] = {"KLM", "12", " ", "\\\"", "\\\\", "\\/", "\\n", "\\u00e9", "\\ud83d\\ude00",
                                        "N", "ground", "7700", "none", "A3", "\\u0041", "PH-BXA", "general", "\\t"};
    std::string s = "\"";
    const int n = static_cast<int>(rnd(5));
    for (int i = 0; i < n; ++i) s += parts[rnd(18)];
    return s + "\"";
  };
  static const char* const keys[] = {"lat", "lon", "alt_baro", "alt_geom", "true_heading", "mag_heading", "track",
                                     "gs", "tas", "ias", "baro_rate", "geom_rate", "seen_pos", "hex", "flight", "r",
                                     "t", "squawk", "category", "emergency", "dbFlags", "nav_modes", "mlat", "rssi"};
  auto valueStr = [&](const char* key) -> std::string {
    switch (rnd(12)) {
      case 0: return "null";
      case 1: return rnd(2) ? "true" : "false";
      case 2: return "[1, \"x\", {\"a\": [null]}]";
      case 3: return "{\"k\": \"v\", \"n\": -1.5e3}";
      case 4: case 5: return strStr();
      default: break;
    }
    if (!std::strcmp(key, "hex") || !std::strcmp(key, "flight") || !std::strcmp(key, "squawk")) return strStr();
    if (!std::strcmp(key, "alt_baro") && rnd(4) == 0) return "\"ground\"";
    return numStr();
  };
  auto aircraftObj = [&]() -> std::string {
    std::string s = "{";
    const int n = static_cast<int>(rnd(18));
    for (int i = 0; i < n; ++i) {
      const char* k = keys[rnd(24)];
      if (i) s += rnd(3) ? "," : " ,\n ";
      s += "\"" + std::string(k) + "\":" + (rnd(4) ? "" : " ") + valueStr(k);
    }
    if (rnd(3)) s += std::string(n ? "," : "") + "\"lat\":" + numStr() + ",\"lon\":" + numStr() + ",\"hex\":\"" +
                     std::to_string(rnd(999999)) + "\"";
    return s + "}";
  };
  auto document = [&]() -> std::string {
    std::string s = rnd(10) == 0 ? "\xEF\xBB\xBF" : "";
    s += " {";
    if (rnd(3) == 0) s += "\"now\":1700000000000,";
    if (rnd(8) == 0) s += "\"aircraft\":[" + aircraftObj() + "],";
    s += rnd(5) == 0 ? "\"aircraft\":[" : "\"ac\":[";
    const int n = static_cast<int>(rnd(8));
    for (int i = 0; i < n; ++i) {
      if (i) s += ",";
      s += rnd(15) == 0 ? valueStr("x") : aircraftObj();
    }
    s += "]";
    if (rnd(6) == 0) s += ",\"ac\":[" + aircraftObj() + "]";
    if (rnd(4) == 0) s += ",\"msg\":\"No error\",\"total\":" + numStr();
    s += "}";
    if (rnd(6) == 0) s += rnd(2) ? "\n" : " trailing";
    return s;
  };

  core::adsb::ParseOptions opts[3];
  opts[1].include_ground = true;
  opts[2].military_only = true;
  opts[2].max_alt_ft = 20000;
  std::vector<core::Aircraft> got, want;
  int mismatches = 0, docs_with_aircraft = 0, broken_checked = 0;
  for (int i = 0; i < 3000; ++i) {
    std::string doc = document();
    const core::adsb::ParseOptions& opt = opts[i % 3];
    const bool w = adsb_reference::parse(doc.data(), doc.size(), opt, &want);
    const bool g = core::adsb::parse(doc.data(), doc.size(), opt, &got);
    if (w != g || !sameAircraft(got, want)) {
      if (++mismatches <= 3) std::printf("  adsb mismatch (%d vs %d): %s\n", g, w, doc.c_str());
    }
    if (!want.empty()) ++docs_with_aircraft;
    // Broken versions: cut short, or one byte changed.
    for (int k = 0; k < 3; ++k) {
      std::string bad = doc;
      if (k == 0) bad.resize(rnd(static_cast<uint32_t>(doc.size())));
      else bad[rnd(static_cast<uint32_t>(doc.size()))] = "{}[]\",:x0\\ "[rnd(11)];
      const bool bw = adsb_reference::parse(bad.data(), bad.size(), opt, &want);
      const bool bg = core::adsb::parse(bad.data(), bad.size(), opt, &got);
      if (bw != bg || !sameAircraft(got, want)) {
        if (++mismatches <= 3) std::printf("  adsb mismatch on broken (%d vs %d): %s\n", bg, bw, bad.c_str());
      }
      ++broken_checked;
    }
  }
  CHECK(mismatches == 0);
  CHECK(docs_with_aircraft > 500);
  CHECK(broken_checked == 9000);

  // Hand-picked cases.
  const char* const cases[] = {
      "", "{", "{}", "[]", "null", "{\"ac\":null}", "{\"ac\":{}}", "{\"ac\":[]}", "{\"ac\":[1,2,\"x\",null]}",
      "{\"ac\":[{\"lat\":1,\"lon\":2,\"hex\":\"a\",\"lat\":5}]}",                       // first key wins
      "{\"ac\":\"none\",\"aircraft\":[{\"lat\":1,\"lon\":2,\"hex\":\"b\"}]}",            // falls back
      "{\"ac\":[{\"lat\":1,\"lon\":2,\"hex\":\"\\ud800\"}]}",                            // lone surrogate
      "{\"ac\":[{\"lat\":1,\"lon\":2,\"hex\":\"\\udc00\"}]}",
      "{\"ac\":[{\"lat\":1,\"lon\":2,\"hex\":\"\\x\"}]}",                                // bad escape
      "{\"ac\":[{\"lat\":-,\"lon\":2,\"hex\":\"c\"}]}",
      "{\"ac\":[{\"lat\":1.5.5,\"lon\":2,\"hex\":\"c\"}]}",
      "{\"ac\":[{\"lat\":1e5,\"lon\":+2,\"hex\":\"c\"}]}",
      "{\"ac\":[{\"lat\":1,\"lon\":2,\"hex\":\"d\",\"alt_baro\":\"ground\"}]}",
      "{\"ac\":[{\"lat\":1,\"lon\":2,\"hex\":\"e\",\"flight\":\"ABCDEFGHIJKLMNOP   \"}]}",
      "{\"ac\":[{\"lat\":1,\"lon\":2,\"hex\":\"f\"}]}garbage",
      "{\"ac\":[{\"lat\":1,\"lon\":2,\"hex\":\"g\"},]}",
      "{\"ac\":[{\"lat\":1,\"lon\":2,\"hex\":\"g\"}]",
      "  \t\r\n{\"ac\" : [ { \"lat\" : 1 , \"lon\" : 2 , \"hex\" : \"h\" } ] }  ",
      "{\"ac\":[{\"lat\":nul,\"lon\":2,\"hex\":\"g\"}]}",
      "{\"ac\":[{\"lat\":true,\"lon\":2,\"hex\":\"g\"}]}",
      "{\"ac\":[{\"lat\":1.e5,\"lon\":-.5,\"hex\":\"n\",\"gs\":00012,\"track\":1E-3}]}",
      "{\"ac\":[{\"lat\":1e+,\"lon\":2,\"hex\":\"n\"}]}",
      "{\"ac\":[{\"lat\":-0,\"lon\":123456789012345678,\"hex\":\"n\",\"gs\":0.1234567890123456789}]}",
      "{\"ac\":[{\"lat\":1,\"lon\":2,\"hex\":\"n\",\"track\":-}]}",
      "{\"ac\":[{\"lat\":1,\"lon\":2,\"hex\":\"n\",\"track\":--1}]}",
      "{\"ac\":[{\"lat\\u0000x\":1,\"lon\":2,\"hex\":\"n\\u0000m\"}]}",
  };
  for (const char* c : cases) {
    const bool w = adsb_reference::parse(c, std::strlen(c), {}, &want);
    const bool g = core::adsb::parse(c, std::strlen(c), {}, &got);
    if (w != g || !sameAircraft(got, want)) std::printf("  adsb case differs (%d vs %d): %s\n", g, w, c);
    CHECK(w == g && sameAircraft(got, want));
  }
  {
    // A number longer than 63 characters: older cJSON versions refuse it,
    // newer ones read it, so it's checked on its own instead of against
    // the reference. The streaming reader reads it.
    const char* c =
        "{\"ac\":[{\"lat\":0.000000000000000000000000000000000000000000000000000000000000000000000001,\"lon\":2,\"hex\":\"c\"}]}";
    CHECK(core::adsb::parse(c, std::strlen(c), {}, &got) && got.size() == 1 && std::fabs(got[0].lat) < 1e-9);
  }

  // Speed: a busy response (400 aircraft).
  std::string big = "{\"now\":1700000000000,\"ac\":[";
  for (int i = 0; i < 400; ++i) {
    char b[1400];
    std::snprintf(b, sizeof(b),
                  "%s{\"hex\":\"%06x\",\"type\":\"adsb_icao\",\"flight\":\"KLM%04d \",\"r\":\"PH-B%02d\",\"t\":\"B738\","
                  "\"desc\":\"BOEING 737-800\",\"alt_baro\":%d,\"alt_geom\":%d,\"gs\":%.1f,\"ias\":250,\"tas\":300,"
                  "\"mach\":0.5,\"track\":%.2f,\"track_rate\":0.03,\"roll\":-0.2,\"mag_heading\":%.2f,"
                  "\"true_heading\":%.2f,\"baro_rate\":-64,\"geom_rate\":-32,\"squawk\":\"%04d\",\"emergency\":\"none\","
                  "\"category\":\"A3\",\"nav_qnh\":1013.6,\"nav_altitude_mcp\":36000,\"nav_heading\":180.0,"
                  "\"lat\":%.6f,\"lon\":%.6f,\"nic\":8,\"rc\":186,\"seen_pos\":0.4,\"version\":2,\"nic_baro\":1,"
                  "\"nac_p\":9,\"nac_v\":1,\"sil\":3,\"sil_type\":\"perhour\",\"gva\":2,\"sda\":2,\"alert\":0,\"spi\":0,"
                  "\"mlat\":[],\"tisb\":[],\"messages\":12345,\"seen\":0.1,\"rssi\":-21.5,\"dst\":12.3,\"dir\":45.6}",
                  i ? "," : "", 0x400000 + i, i, i % 100, 1000 + i * 90, 1100 + i * 90, 200 + i * 0.5, i * 0.9,
                  i * 0.9, i * 0.9, 1000 + i, 52 + i * 0.001, 4 + i * 0.001);
    big += b;
  }
  big += "],\"msg\":\"No error\",\"total\":400}";
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < 50; ++i) adsb_reference::parse(big.data(), big.size(), {}, &want);
  const auto t1 = std::chrono::steady_clock::now();
  for (int i = 0; i < 50; ++i) core::adsb::parse(big.data(), big.size(), {}, &got);
  const auto t2 = std::chrono::steady_clock::now();
  CHECK(got.size() == 400 && sameAircraft(got, want));
  const double old_us = std::chrono::duration<double, std::micro>(t1 - t0).count() / 50;
  const double new_us = std::chrono::duration<double, std::micro>(t2 - t1).count() / 50;
  std::printf("  adsb parse, 400 aircraft (%zu KB): cJSON %.0f us, streaming %.0f us\n", big.size() / 1024, old_us,
              new_us);
}

core::Aircraft mk(const char* hex, double lat, double lon, int alt = 3000) {
  core::Aircraft a;
  std::snprintf(a.hex, sizeof(a.hex), "%s", hex);
  a.lat = lat;
  a.lon = lon;
  a.alt_ft = alt;
  a.alt_valid = true;
  a.gs_kt = 200;
  a.track_deg = 0;
  return a;
}

void testRadarTracks() {
  auto mk2 = [](const char* hex, double lat, double lon, int alt, float age_s = 0, float gs = 0) {
    core::Aircraft a;
    std::snprintf(a.hex, sizeof(a.hex), "%s", hex);
    a.lat = lat;
    a.lon = lon;
    a.alt_ft = alt;
    a.alt_valid = true;
    a.seen_pos_s = age_s;
    a.gs_kt = gs;
    a.track_deg = 0;  // north
    return a;
  };
  // A TIS-B copy 50 m from the real aircraft at the same height: dropped.
  // One 1,500 ft below it: a different aircraft, kept. One far away: kept.
  std::vector<core::Aircraft> v = {mk2("ac9cb1", 33.60, -84.40, 1200), mk2("~27205c", 33.6004, -84.4002, 1200),
                                   mk2("~272000", 33.6004, -84.4002, 2700), mk2("~272111", 34.2, -84.4, 1200)};
  CHECK(core::adsb::dropRadarDuplicates(&v) == 1 && v.size() == 3 && std::strcmp(v[1].hex, "~272000") == 0);
  // A radar position 40 s old, 6 km behind an aircraft flying north at 300 kt: the same one once moved on.
  std::vector<core::Aircraft> w = {mk2("a18195", 40.054, -74.0, 2800, 0, 300), mk2("~272052", 40.0, -74.0, 2800, 40, 300)};
  CHECK(core::adsb::dropRadarDuplicates(&w) == 1 && w.size() == 1);
  // Nothing to compare against: kept.
  std::vector<core::Aircraft> only = {mk2("~272052", 40.0, -74.0, 2800)};
  CHECK(core::adsb::dropRadarDuplicates(&only) == 0 && only.size() == 1);
  // A radar-only track is called that, not "~27205c".
  CHECK(std::string(core::displayName(only[0])) == "Radar track" && core::isRadarTrack(only[0]));
  std::snprintf(only[0].callsign, sizeof(only[0].callsign), "N911ZR");
  CHECK(std::string(core::displayName(only[0])) == "N911ZR");
  CHECK(std::string(core::displayName(v[0])) == "ac9cb1");
}

void testMemHistory() {
  core::MemHistory m;
  CHECK(m.count() == 0);
  m.sample(1000, 500, 9000);
  m.sample(2000, 400, 9500);
  CHECK(m.count() == 1 && m.at(0).ram_min == 400 && m.at(0).psram_min == 9000);
  // Next half hour: the first slot is closed, a new one runs.
  m.sample(1000 + core::MemHistory::kSlotMs, 450, 8000);
  CHECK(m.count() == 2 && m.at(0).ram_min == 400 && m.at(1).ram_min == 450 && m.at(1).psram_min == 8000);
  // A day and more later: kSlots slots, oldest first, the newest last.
  for (int i = 2; i < 100; ++i) m.sample(1000 + i * core::MemHistory::kSlotMs, 1000 + i, 5000);
  CHECK(m.count() == core::MemHistory::kSlots && m.at(core::MemHistory::kSlots - 1).ram_min == 1099 &&
        m.at(0).ram_min == 1099 - (core::MemHistory::kSlots - 1));
  CHECK(m.at(-1).ram_min == 0 && m.at(core::MemHistory::kSlots).ram_min == 0);
}

void testTraffic() {
  core::TrafficStore store;
  core::AlertZone zone{{52.0, 5.0}, 3.0, 5000};

  auto ev = store.update({mk("aaa", 52.5, 5.0), mk("bbb", 52.6, 5.0)}, 1000, zone);
  CHECK(ev.new_aircraft == 0);  // first fetch never chimes
  std::vector<core::Track> snap;
  CHECK(store.snapshot(snap) == 1);
  CHECK(snap.size() == 2);

  ev = store.update({mk("aaa", 52.51, 5.0), mk("bbb", 52.6, 5.0), mk("ccc", 52.0, 5.01)}, 6000, zone);
  CHECK(ev.new_aircraft == 1);
  CHECK(ev.new_close_approaches == 1);  // ccc is ~0.7 km from home at 3000 ft
  ev = store.update({mk("ccc", 52.0, 5.011)}, 11000, zone);
  CHECK(ev.new_close_approaches == 0);  // still inside: alert only once
  ev = store.update({mk("ccc", 52.0, 5.011, 9000)}, 12000, zone);
  ev = store.update({mk("ccc", 52.0, 5.011, 3000)}, 13000, zone);
  CHECK(ev.new_close_approaches == 1);  // left (climbed above) and came back

  store.snapshot(snap);
  const core::Track* aaa = nullptr;
  for (const auto& t : snap) {
    if (std::strcmp(t.ac.hex, "aaa") == 0) aaa = &t;
  }
  CHECK(aaa != nullptr && aaa->trail_count == 2);  // moved ~1.1 km -> two trail points

  // The icon follows the type, also when the feed learns it later.
  {
    core::TrafficStore icons;
    core::Aircraft a = mk("abc", 52.5, 5.0);
    a.type[0] = '\0';
    std::snprintf(a.category, sizeof(a.category), "A7");
    icons.update({a}, 1000, zone);
    icons.snapshot(snap);
    CHECK(snap[0].icon == core::aircraft::Icon::Rotor);
    std::snprintf(a.type, sizeof(a.type), "A109");
    icons.update({a}, 2000, zone);
    icons.snapshot(snap);
    CHECK(snap[0].icon == core::aircraft::Icon::X_A109);
    store.snapshot(snap);
  }

  // Aircraft missing from fetches are dropped after the timeout.
  store.update({mk("ccc", 52.0, 5.011)}, 6000 + core::TrafficStore::kDropAfterMs + 1, zone);
  store.snapshot(snap);
  CHECK(snap.size() == 1);

  // A full store: more aircraft than fit keeps the ones nearest the area asked for,
  // and newcomers take the place of aircraft no longer reported (not refused).
  {
    core::TrafficStore full;
    const core::LatLon focus{52.0, 5.0};
    std::vector<core::Aircraft> many;
    std::vector<std::string> hexes;
    for (size_t i = 0; i < core::TrafficStore::kMaxTracks + 50; ++i) {
      char hex[8];
      std::snprintf(hex, sizeof(hex), "f%05x", static_cast<unsigned>(i));
      many.push_back(mk(hex, 52.0 + i * 0.01, 5.0));  // farther and farther north
    }
    full.update(many, 1000, {}, {}, &focus);
    full.snapshot(snap);
    CHECK(snap.size() == core::TrafficStore::kMaxTracks);
    bool farthest_out = true, nearest_in = false;
    for (const auto& t : snap) {
      if (std::strcmp(t.ac.hex, "f001c1") == 0) farthest_out = false;  // the very last one
      if (std::strcmp(t.ac.hex, "f00000") == 0) nearest_in = true;
    }
    CHECK(farthest_out && nearest_in);
    // Next fetch: 10 of the old ones gone, 10 new close ones arrive.
    std::vector<core::Aircraft> next(many.begin() + 10, many.begin() + core::TrafficStore::kMaxTracks);
    for (int i = 0; i < 10; ++i) {
      char hex[8];
      std::snprintf(hex, sizeof(hex), "e%05x", static_cast<unsigned>(i));
      next.push_back(mk(hex, 52.001, 5.0 + i * 0.001));
    }
    full.update(next, 6000, {}, {}, &focus);
    full.snapshot(snap);
    int newcomers = 0;
    for (const auto& t : snap) newcomers += t.ac.hex[0] == 'e';
    CHECK(snap.size() == core::TrafficStore::kMaxTracks && newcomers == 10);
  }

  // Trail ring buffer keeps the newest kTrailLen points in order.
  core::TrafficStore s2;
  for (int i = 0; i < core::kTrailLen + 10; ++i) {
    s2.update({mk("ddd", 50.0 + i * 0.01, 5.0)}, 1000 + i * 1000, {});
  }
  s2.snapshot(snap);
  CHECK(snap.size() == 1 && snap[0].trail_count == core::kTrailLen);
  CHECK_NEAR(snap[0].trailAt(0).lat, 50.0 + 10 * 0.01, 1e-4);
  CHECK_NEAR(snap[0].trailAt(core::kTrailLen - 1).lat, 50.0 + (core::kTrailLen + 9) * 0.01, 1e-4);

  // Dead reckoning: 360 kt north for 10 s = 1 nm.
  core::Track t;
  t.ac = mk("eee", 50.0, 5.0);
  t.ac.gs_kt = 360;
  t.fix_ms = 1000;
  const core::LatLon p = core::positionAt(t, 11000);
  CHECK_NEAR(core::distanceKm({50.0, 5.0}, p), core::kKmPerNm, 1e-3);
  CHECK(p.lat > 50.0);
  // seen_pos shifts the fix time back.
  core::TrafficStore s3;
  core::Aircraft old = mk("fff", 50.0, 5.0);
  old.seen_pos_s = 4.0f;
  s3.update({old}, 20000, {});
  s3.snapshot(snap);
  CHECK(snap[0].fix_ms == 16000);
}

void testFavorites() {
  std::vector<core::Favorite> favs(1);
  std::snprintf(favs[0].hex, sizeof(favs[0].hex), "fff111");
  core::FavoriteWatch watch;
  watch.favorites = &favs;
  watch.center = {52.0, 5.0};
  watch.near_radius_km = 10.0;

  core::TrafficStore store;
  core::Aircraft fav = mk("fff111", 52.5, 5.0);  // ~55 km from center
  std::snprintf(fav.callsign, sizeof(fav.callsign), "RCH471");

  // Detected even on the very first fetch; not yet nearby.
  auto ev = store.update({fav, mk("aaa000", 52.6, 5.0)}, 1000, {}, watch);
  CHECK(ev.favorites_seen.size() == 1 && ev.favorites_seen[0] == "RCH471");
  CHECK(ev.favorites_near.empty());

  // Still in range: no repeat "detected".
  ev = store.update({fav}, 6000, {}, watch);
  CHECK(ev.favorites_seen.empty());

  // Enters the nearby radius once.
  fav.lat = 52.05;  // ~5.6 km
  ev = store.update({fav}, 11000, {}, watch);
  CHECK(ev.favorites_near.size() == 1);
  ev = store.update({fav}, 16000, {}, watch);
  CHECK(ev.favorites_near.empty());

  // Leaves and comes back: alerts again.
  fav.lat = 52.3;
  store.update({fav}, 21000, {}, watch);
  fav.lat = 52.02;
  ev = store.update({fav}, 26000, {}, watch);
  CHECK(ev.favorites_near.size() == 1);

  // Drops out of the feed, reappears later: "detected" again.
  store.update({mk("aaa000", 52.6, 5.0)}, 26000 + core::TrafficStore::kDropAfterMs + 1, {}, watch);
  ev = store.update({fav}, 26000 + core::TrafficStore::kDropAfterMs + 5000, {}, watch);
  CHECK(ev.favorites_seen.size() == 1);

  // Non-favorites never trigger favorite events.
  core::TrafficStore other;
  ev = other.update({mk("bbb222", 52.01, 5.0)}, 1000, {}, watch);
  CHECK(ev.favorites_seen.empty() && ev.favorites_near.empty());
  CHECK(core::containsHex(favs, "fff111") && !core::containsHex(favs, "fff112"));
}

void testFilters() {
  CHECK(core::categoryOf("A7") == core::kCatRotor);
  CHECK(core::categoryOf("A5") == core::kCatHeavy && core::categoryOf("A4") == core::kCatHeavy);
  CHECK(core::categoryOf("B4") == core::kCatLight && core::categoryOf("B1") == core::kCatOther);
  CHECK(core::categoryOf("") == core::kCatUnknown && core::categoryOf("A0") == core::kCatUnknown);

  CHECK(core::typeMatches("B738", ""));
  CHECK(core::typeMatches("B738", "b738"));
  CHECK(core::typeMatches("A321", "B738, A32*"));
  CHECK(core::typeMatches("C17", "B738,C17"));
  CHECK(!core::typeMatches("A332", "B738, A32*"));
  CHECK(!core::typeMatches("B7", "B738"));

  core::Settings st;  // defaults: everything airborne shown
  core::Aircraft heli = mk("h", 52, 5, 1500);
  std::snprintf(heli.category, sizeof(heli.category), "A7");
  std::snprintf(heli.type, sizeof(heli.type), "EC35");
  heli.gs_kt = 110;
  core::Aircraft jet = mk("j", 52, 5, 36000);
  std::snprintf(jet.category, sizeof(jet.category), "A3");
  std::snprintf(jet.type, sizeof(jet.type), "A320");
  jet.gs_kt = 460;
  CHECK(core::passesFilters(heli, st) && core::passesFilters(jet, st));
  CHECK(!core::filtersActive(st));

  st.category_mask = core::kCatRotor;  // helicopters only
  CHECK(core::passesFilters(heli, st) && !core::passesFilters(jet, st));
  CHECK(core::filtersActive(st));
  st.category_mask = 0xFF;

  st.min_speed_kt = 200;
  CHECK(!core::passesFilters(heli, st) && core::passesFilters(jet, st));
  st.min_speed_kt = 0;
  st.max_speed_kt = 300;
  CHECK(core::passesFilters(heli, st) && !core::passesFilters(jet, st));
  st.max_speed_kt = core::kSpeedNoLimit;

  st.max_alt_ft = 10000;
  CHECK(core::passesFilters(heli, st) && !core::passesFilters(jet, st));
  st.max_alt_ft = 60000;
  st.min_alt_ft = 5000;
  CHECK(!core::passesFilters(heli, st) && core::passesFilters(jet, st));
  st.min_alt_ft = 0;

  std::snprintf(st.type_filter, sizeof(st.type_filter), "A32*");
  CHECK(!core::passesFilters(heli, st) && core::passesFilters(jet, st));
  st.type_filter[0] = '\0';

  core::Aircraft ground = jet;
  ground.on_ground = true;
  CHECK(!core::passesFilters(ground, st));
  st.show_ground = true;
  CHECK(core::passesFilters(ground, st));
}

void testSounds() {
  for (int i = 0; i < static_cast<int>(core::Sound::kCount); ++i) {
    const auto pcm = core::synthesize(static_cast<core::Sound>(i), 22050);
    CHECK(pcm.size() > 200);
    int peak = 0;
    for (int16_t v : pcm) peak = std::max(peak, std::abs(static_cast<int>(v)));
    CHECK(peak > 3000 && peak <= 32767 * 95 / 100 + 1);
    CHECK(std::abs(pcm.back()) < 200);  // fades out: no click at the end
  }
}

std::string zlibCompress(const std::string& in, int window_bits, int level) {
  z_stream zs{};
  deflateInit2(&zs, level, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY);
  std::string out(deflateBound(&zs, in.size()) + 32, '\0');
  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
  zs.avail_in = static_cast<uInt>(in.size());
  zs.next_out = reinterpret_cast<Bytef*>(&out[0]);
  zs.avail_out = static_cast<uInt>(out.size());
  deflate(&zs, Z_FINISH);
  out.resize(zs.total_out);
  deflateEnd(&zs);
  return out;
}

void testInflate() {
  // Text-like data (dynamic Huffman blocks), random bytes (stored blocks)
  // and a short string (fixed Huffman).
  std::string text;
  for (int i = 0; i < 4000; ++i) text += "[" + std::to_string(i * 7) + ",52.1234,4.5678,\"ground\",null],";
  std::string noise;
  uint32_t x = 12345;
  for (int i = 0; i < 70000; ++i) {
    x = x * 1103515245u + 12345u;
    noise.push_back(static_cast<char>(x >> 24));
  }
  for (const std::string* in : {&text, &noise}) {
    for (int level : {0, 1, 6, 9}) {
      const std::string gz = zlibCompress(*in, 15 + 16, level);
      CHECK(core::isGzip(gz.data(), gz.size()));
      std::string out;
      CHECK(core::gunzip(gz.data(), gz.size(), &out, 1 << 24));
      CHECK(out == *in);
    }
  }
  const std::string small = "hello hello hello";
  const std::string raw = zlibCompress(small, -15, 9);
  std::string out;
  CHECK(core::inflateRaw(raw.data(), raw.size(), &out, 1000) && out == small);

  // Skewed data has codes longer than the lookup table's; blocks of every
  // kind in one stream; whatever follows the stream is left alone.
  std::string skewed;
  for (int s = 0; s < 18; ++s) skewed.append(size_t{1} << (17 - s), static_cast<char>('A' + s));
  for (size_t i = skewed.size() - 1; i > 0; --i) {
    x = x * 1103515245u + 12345u;
    std::swap(skewed[i], skewed[(x >> 8) % (i + 1)]);
  }
  for (const std::string& in : {skewed, text + noise + text + small, std::string(100000, 'z'), std::string()}) {
    for (int level : {1, 6, 9}) {
      const std::string packed = zlibCompress(in, -15, level) + "tail";
      out.clear();
      CHECK(core::inflateRaw(packed.data(), packed.size(), &out, 1 << 24) && out == in);
    }
  }
  for (size_t n = 0; n < raw.size(); ++n) {  // cut short anywhere: refused
    out.clear();
    CHECK(!core::inflateRaw(raw.data(), n, &out, 1000));
  }

  // Output limit and corrupt input fail cleanly.
  const std::string gz = zlibCompress(text, 15 + 16, 6);
  CHECK(!core::gunzip(gz.data(), gz.size(), &out, 1000));
  std::string bad = gz;
  for (size_t i = 20; i < bad.size(); i += 7) bad[i] = static_cast<char>(bad[i] ^ 0x5A);
  core::gunzip(bad.data(), bad.size(), &out, 1 << 24);  // must not crash; result irrelevant
  CHECK(!core::gunzip(gz.data(), 10, &out, 1 << 24));
  CHECK(!core::isGzip("{}", 2));
}

void testTrace() {
  // Earlier leg (must be dropped), then a new leg from the ground up, with a
  // coverage gap, an aircraft-details object and a point without position.
  const char* json =
      "{\"icao\":\"4ca7b5\",\"r\":\"EI-ABC\",\"t\":\"B738\",\"dbFlags\":0,\"desc\":\"BOEING 737-800\","
      "\"timestamp\": 1700000000.5, \"trace\": ["
      "[0,50.0,4.0,30000,450,90,0,0,null,\"adsb_icao\",30100,0,null,null],"
      "[60,50.0,4.2,30000,450,90,0,0,null,\"adsb_icao\",30100,0,null,null],"
      "[5000,52.3,4.76,\"ground\",12,180,2,null,{\"type\":\"adsb_icao\",\"flight\":\"RYR12  \",\"nav_qnh\":1013.2},\"adsb_icao\",null,null,null,null],"
      "[5060,52.32,4.76,1200,160,10.5,1,1800,null,\"adsb_icao\",1250,1900,170,-2.5],"
      "[5070,null,null,1300,160,10.5,0,1800,null,null,null,null,null,null],"
      "[8000,53.0,5.0,24000,430,45,5,-64,null,\"mlat\",24100,0,300,0.0],"
      "[8030,53.05,5.05,24500,430,45,0,0,null,\"mlat\",null,null,null,null]"
      "]}";
  core::trace::Trace t;
  CHECK(core::trace::parse(json, std::strlen(json), &t));
  CHECK_NEAR(t.timestamp, 1700000000.5, 1e-3);
  CHECK(t.points.size() == 4);
  if (t.points.size() == 4) {
    CHECK((t.points[0].flags & core::trace::kGround) && t.points[0].alt_ft == 0);
    CHECK_NEAR(t.points[0].lat, 52.3, 1e-5);
    CHECK(t.points[1].alt_ft == 1200);
    CHECK(t.points[2].flags & core::trace::kGapBefore);  // ~49 min of silence
    CHECK(!(t.points[3].flags & core::trace::kGapBefore));
    CHECK_NEAR(t.durationS(), 3030, 0.1);
  }

  // Thinning keeps the newest point and stays under the cap.
  std::string big = "{\"timestamp\":0,\"trace\":[";
  for (int i = 0; i < 5000; ++i) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%s[%d,%.5f,4.0,%d,300,0,0,0,null]", i ? "," : "", i * 5, 50.0 + i * 0.001,
                  10000);
    big += buf;
  }
  big += "]}";
  CHECK(core::trace::parse(big.data(), big.size(), &t));
  CHECK(t.points.size() <= core::trace::kMaxPoints && t.points.size() > core::trace::kMaxPoints / 2);
  CHECK_NEAR(t.points.back().lat, 50.0 + 4999 * 0.001, 1e-4);

  CHECK(!core::trace::parse("{\"trace\":[]}", 12, &t));
  CHECK(!core::trace::parse("{\"timestamp\":1}", 15, &t));
  CHECK(!core::trace::parse("<html>", 6, &t));
  CHECK(!core::trace::parse(json, std::strlen(json) / 2, &t));  // truncated

  const auto hosts = core::trace::hostsFor(core::DataSource::AdsbLol);
  CHECK(hosts.size() == 3 && hosts[0] == "adsb.lol");
  CHECK(core::trace::buildUrl("globe.adsb.fi", "4ca7b5") ==
        "https://globe.adsb.fi/data/traces/b5/trace_full_4ca7b5.json");
}

void testRoute() {
  // Combined aircraft + flightroute response (shape from adsbdb's README).
  const char* json =
      "{\"response\":{\"aircraft\":{\"type\":\"737-8AS\",\"icao_type\":\"B738\",\"manufacturer\":\"Boeing\","
      "\"mode_s\":\"4CA7B5\",\"registration\":\"EI-DAC\",\"registered_owner_country_iso_name\":\"IE\","
      "\"registered_owner\":\"Ryanair\",\"url_photo\":null},"
      "\"flightroute\":{\"callsign\":\"RYR12AB\",\"callsign_icao\":\"RYR12AB\",\"callsign_iata\":\"FR12AB\","
      "\"airline\":{\"name\":\"Ryanair\",\"icao\":\"RYR\",\"iata\":\"FR\",\"country\":\"Ireland\"},"
      "\"origin\":{\"country_iso_name\":\"IE\",\"elevation\":242,\"iata_code\":\"DUB\",\"icao_code\":\"EIDW\","
      "\"latitude\":53.4,\"longitude\":-6.27,\"municipality\":\"Dublin\",\"name\":\"Dublin Airport\"},"
      "\"destination\":{\"iata_code\":null,\"icao_code\":\"GCRR\",\"municipality\":\"\","
      "\"name\":\"Lanzarote Airport\"}}}}";
  core::route::Info in;
  CHECK(core::route::parse(json, std::strlen(json), &in));
  CHECK(std::strcmp(in.airline, "Ryanair") == 0);
  CHECK(std::strcmp(in.model, "Boeing 737-8AS") == 0);
  CHECK(in.has_route);
  CHECK(std::strcmp(in.origin.code, "DUB") == 0 && std::strcmp(in.origin.city, "Dublin") == 0);
  CHECK(std::strcmp(in.destination.code, "GCRR") == 0);                 // no IATA -> ICAO
  CHECK(std::strcmp(in.destination.city, "Lanzarote Airport") == 0);    // no municipality -> name

  core::route::Info only_ac;
  const char* ac = "{\"response\":{\"aircraft\":{\"type\":\"Cessna 172S\",\"manufacturer\":\"Cessna\","
                   "\"registered_owner\":\"Flying Club\"}}}";
  CHECK(core::route::parse(ac, std::strlen(ac), &only_ac));
  CHECK(std::strcmp(only_ac.model, "Cessna 172S") == 0);  // type already starts with the maker
  CHECK(!only_ac.has_route && std::strcmp(only_ac.owner, "Flying Club") == 0);

  const char* airline = "{\"response\":[{\"name\":\"KLM Royal Dutch Airlines\",\"icao\":\"KLM\"}]}";
  core::route::Info al;
  CHECK(core::route::parse(airline, std::strlen(airline), &al) && std::strcmp(al.airline, "KLM Royal Dutch Airlines") == 0);
  core::route::Info none;
  CHECK(!core::route::parse("{\"response\":\"unknown aircraft\"}", 32, &none));
  CHECK(!core::route::parse("not json", 8, &none));

  CHECK(core::route::airlinePrefix("RYR12AB") == "RYR");
  CHECK(core::route::airlinePrefix("N123AB").empty());
  CHECK(core::route::airlinePrefix("PHABC").empty());
  CHECK(core::route::aircraftUrl("4ca7b5", "RYR12AB ") == "https://api.adsbdb.com/v0/aircraft/4CA7B5?callsign=RYR12AB");
  CHECK(core::route::aircraftUrl("~1234ab", "") == "https://api.adsbdb.com/v0/aircraft/1234AB");
  // Tail-number lookups keep the dash and read back the ICAO address.
  CHECK(core::route::lookupUrl(" ei-dac") == "https://api.adsbdb.com/v0/aircraft/EI-DAC");
  CHECK(std::strcmp(in.mode_s, "4ca7b5") == 0);  // lowercased
  CHECK(std::strcmp(in.registration, "EI-DAC") == 0 && std::strcmp(in.icao_type, "B738") == 0);
}

void testClock() {
  // Time zones with daylight saving. 2026-07-01 12:00 UTC and 2026-01-15 12:00 UTC.
  const int64_t summer = 1782907200, winter = 1768478400;
  int pacific = -1, cet = -1, india = -1;
  for (int i = 0; i < core::timeZoneCount(); ++i) {
    const std::string n = core::timeZone(i).name;
    if (n.rfind("Pacific", 0) == 0) pacific = i;
    if (n.rfind("Central Europe", 0) == 0) cet = i;
    if (n.rfind("India", 0) == 0) india = i;
  }
  CHECK(pacific == 1 && cet > 0 && india > 0);
  core::applyTimeZone(pacific);
  CHECK(core::localTime(summer).tm_hour == 5);   // PDT, UTC-7
  CHECK(core::localTime(winter).tm_hour == 4);   // PST, UTC-8
  core::applyTimeZone(cet);
  CHECK(core::localTime(summer).tm_hour == 14);  // CEST
  CHECK(core::localTime(winter).tm_hour == 13);  // CET
  core::applyTimeZone(india);
  const std::tm ist = core::localTime(winter);
  CHECK(ist.tm_hour == 17 && ist.tm_min == 30);
  core::applyTimeZone(999);  // out of range -> UTC
  CHECK(core::localTime(winter).tm_hour == 12);
  // Every zone's rule parses (a bad rule silently falls back to UTC in newlib/glibc).
  for (int i = 1; i < core::timeZoneCount(); ++i) {
    core::applyTimeZone(i);
    const std::tm a = core::localTime(summer), b = core::localTime(winter);
    CHECK(a.tm_hour != 12 || a.tm_min != 0 || b.tm_hour != 12 || b.tm_min != 0);
  }

  core::Alarm al;
  al.enabled = true;
  al.hour = 7;
  al.minute = 30;
  al.days = 0x3E;  // Mon-Fri
  std::tm t{};
  t.tm_hour = 7;
  t.tm_min = 30;
  t.tm_wday = 2;  // Tuesday
  CHECK(core::alarmMatches(al, t));
  t.tm_wday = 6;  // Saturday
  CHECK(!core::alarmMatches(al, t));
  al.days = 0;    // once: any day
  CHECK(core::alarmMatches(al, t));
  t.tm_min = 31;
  CHECK(!core::alarmMatches(al, t));
  al.enabled = false;
  t.tm_min = 30;
  CHECK(!core::alarmMatches(al, t));

  std::tm c{};
  c.tm_hour = 15;
  c.tm_min = 30;
  c.tm_sec = 15;
  const core::HandAngles h = core::handAngles(c, 500, false);
  CHECK_NEAR(h.hour, 105.0, 0.2);   // 3:30 -> between 3 and 4
  CHECK_NEAR(h.minute, 181.5, 0.01);
  CHECK_NEAR(h.second, 90.0, 0.01);
  CHECK_NEAR(core::handAngles(c, 500, true).second, 93.0, 0.01);

  char buf[40];
  core::formatDays(0x3E, buf, sizeof(buf));
  CHECK(std::strcmp(buf, "Mon-Fri") == 0);
  core::formatDays(0x7F, buf, sizeof(buf));
  CHECK(std::strcmp(buf, "Every day") == 0);
  core::formatDays(0x41, buf, sizeof(buf));
  CHECK(std::strcmp(buf, "Weekends") == 0);
  core::formatDays(0x2A, buf, sizeof(buf));  // Mon Wed Fri
  CHECK(std::strcmp(buf, "Mon Wed Fri") == 0);
  core::formatDays(0, buf, sizeof(buf));
  CHECK(std::strcmp(buf, "Once") == 0);
  core::formatTime(0, 5, false, buf, sizeof(buf));
  CHECK(std::strcmp(buf, "12:05 AM") == 0);
  core::formatTime(12, 0, false, buf, sizeof(buf));
  CHECK(std::strcmp(buf, "12:00 PM") == 0);
  core::formatTime(19, 45, true, buf, sizeof(buf));
  CHECK(std::strcmp(buf, "19:45") == 0);
}

// Minimal PNG writer for the decoder tests: raw packed rows, a chosen filter
// per row (applied here), zlib via compress2, CRCs via zlib's crc32.
std::string pngChunk(const char* type, const std::string& data) {
  std::string out;
  const uint32_t n = static_cast<uint32_t>(data.size());
  for (int i = 3; i >= 0; --i) out.push_back(static_cast<char>(n >> (i * 8)));
  std::string td = std::string(type, 4) + data;
  out += td;
  const uLong crc = crc32(0, reinterpret_cast<const Bytef*>(td.data()), static_cast<uInt>(td.size()));
  for (int i = 3; i >= 0; --i) out.push_back(static_cast<char>(crc >> (i * 8)));
  return out;
}

int paethRef(int a, int b, int c) {
  const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
  return (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
}

std::string makePng(int w, int h, int color, int depth, const std::vector<std::string>& rows, int bpp,
                    const std::string& plte = "", const std::string& trns = "") {
  std::string raw;
  std::string prev(rows[0].size(), '\0');
  for (int y = 0; y < h; ++y) {
    const int f = y % 5;  // every filter type
    const std::string& r = rows[y];
    std::string fr(r.size(), '\0');
    for (size_t i = 0; i < r.size(); ++i) {
      const int x = static_cast<uint8_t>(r[i]);
      const int a = i >= static_cast<size_t>(bpp) ? static_cast<uint8_t>(r[i - bpp]) : 0;
      const int b = static_cast<uint8_t>(prev[i]);
      const int c = i >= static_cast<size_t>(bpp) ? static_cast<uint8_t>(prev[i - bpp]) : 0;
      int v = x;
      if (f == 1) v = x - a;
      if (f == 2) v = x - b;
      if (f == 3) v = x - ((a + b) >> 1);
      if (f == 4) v = x - paethRef(a, b, c);
      fr[i] = static_cast<char>(v & 0xFF);
    }
    raw.push_back(static_cast<char>(f));
    raw += fr;
    prev = r;
  }
  std::string z(compressBound(raw.size()), '\0');
  uLongf zn = z.size();
  compress2(reinterpret_cast<Bytef*>(&z[0]), &zn, reinterpret_cast<const Bytef*>(raw.data()), raw.size(), 6);
  z.resize(zn);
  std::string ihdr;
  for (uint32_t v : {static_cast<uint32_t>(w), static_cast<uint32_t>(h)}) {
    for (int i = 3; i >= 0; --i) ihdr.push_back(static_cast<char>(v >> (i * 8)));
  }
  ihdr += std::string{static_cast<char>(depth), static_cast<char>(color), 0, 0, 0};
  std::string png = "\x89PNG\r\n\x1a\n";
  png += pngChunk("IHDR", ihdr);
  if (!plte.empty()) png += pngChunk("PLTE", plte);
  if (!trns.empty()) png += pngChunk("tRNS", trns);
  // Split the data over two IDAT chunks, as encoders may.
  png += pngChunk("IDAT", z.substr(0, z.size() / 2));
  png += pngChunk("IDAT", z.substr(z.size() / 2));
  png += pngChunk("IEND", "");
  return png;
}

void testPng() {
  const int w = 13, h = 11;  // odd sizes exercise partial bytes
  auto pix = [](int x, int y, int ch) { return static_cast<uint8_t>((x * 37 + y * 91 + ch * 53) & 0xFF); };
  core::png::Image img;

  // RGBA
  std::vector<std::string> rows;
  for (int y = 0; y < h; ++y) {
    std::string r;
    for (int x = 0; x < w; ++x) {
      for (int c = 0; c < 4; ++c) r.push_back(static_cast<char>(pix(x, y, c)));
    }
    rows.push_back(r);
  }
  std::string png = makePng(w, h, 6, 8, rows, 4);
  CHECK(core::png::decode(reinterpret_cast<const uint8_t*>(png.data()), png.size(), &img));
  int bad = 0;
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      for (int c = 0; c < 4; ++c) bad += img.rgba[(y * w + x) * 4 + c] != pix(x, y, c);
    }
  }
  CHECK(img.width == w && img.height == h && bad == 0);

  // RGB
  rows.clear();
  for (int y = 0; y < h; ++y) {
    std::string r;
    for (int x = 0; x < w; ++x) {
      for (int c = 0; c < 3; ++c) r.push_back(static_cast<char>(pix(x, y, c)));
    }
    rows.push_back(r);
  }
  png = makePng(w, h, 2, 8, rows, 3);
  CHECK(core::png::decode(reinterpret_cast<const uint8_t*>(png.data()), png.size(), &img));
  bad = 0;
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      for (int c = 0; c < 3; ++c) bad += img.rgba[(y * w + x) * 4 + c] != pix(x, y, c);
      bad += img.rgba[(y * w + x) * 4 + 3] != 255;
    }
  }
  CHECK(bad == 0);

  // Gray and gray+alpha
  for (int color : {0, 4}) {
    rows.clear();
    for (int y = 0; y < h; ++y) {
      std::string r;
      for (int x = 0; x < w; ++x) {
        r.push_back(static_cast<char>(pix(x, y, 0)));
        if (color == 4) r.push_back(static_cast<char>(pix(x, y, 1)));
      }
      rows.push_back(r);
    }
    png = makePng(w, h, color, 8, rows, color == 4 ? 2 : 1);
    CHECK(core::png::decode(reinterpret_cast<const uint8_t*>(png.data()), png.size(), &img));
    bad = 0;
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        const uint8_t* o = &img.rgba[(y * w + x) * 4];
        bad += o[0] != pix(x, y, 0) || o[2] != pix(x, y, 0) || o[3] != (color == 4 ? pix(x, y, 1) : 255);
      }
    }
    CHECK(bad == 0);
  }

  // Palette at 8, 4, 2 and 1 bits, with transparency for entry 0.
  for (int depth : {8, 4, 2, 1}) {
    const int colors = 1 << (depth > 4 ? 5 : depth);
    std::string plte;
    for (int i = 0; i < colors; ++i) {
      plte.push_back(static_cast<char>(i * 7));
      plte.push_back(static_cast<char>(255 - i * 5));
      plte.push_back(static_cast<char>(i * 3 + 1));
    }
    auto idx = [&](int x, int y) { return (x * 3 + y * 5) % colors; };
    rows.clear();
    for (int y = 0; y < h; ++y) {
      std::string r((w * depth + 7) / 8, '\0');
      for (int x = 0; x < w; ++x) {
        const int per = 8 / depth;
        const int shift = (per - 1 - x % per) * depth;
        r[x / per] = static_cast<char>(static_cast<uint8_t>(r[x / per]) | (idx(x, y) << shift));
      }
      rows.push_back(r);
    }
    png = makePng(w, h, 3, depth, rows, 1, plte, std::string(1, '\x40'));
    CHECK(core::png::decode(reinterpret_cast<const uint8_t*>(png.data()), png.size(), &img));
    bad = 0;
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        const uint8_t* o = &img.rgba[(y * w + x) * 4];
        const int i = idx(x, y);
        bad += o[0] != static_cast<uint8_t>(i * 7) || o[1] != static_cast<uint8_t>(255 - i * 5) ||
               o[3] != (i == 0 ? 0x40 : 255);
      }
    }
    CHECK(bad == 0);
  }

  // Rejections: truncated data, not a PNG, too large.
  CHECK(!core::png::decode(reinterpret_cast<const uint8_t*>(png.data()), png.size() / 2, &img));
  CHECK(!core::png::decode(reinterpret_cast<const uint8_t*>("GIF89a....."), 11, &img));
  CHECK(!core::png::decode(reinterpret_cast<const uint8_t*>(png.data()), png.size(), &img, 100));
}

void testJpeg() {
  core::png::Image img;
  CHECK(core::jpeg::isJpeg(kJpegBaseline, sizeof(kJpegBaseline)));
  CHECK(core::jpeg::decode(kJpegBaseline, sizeof(kJpegBaseline), &img));
  CHECK(img.width == 32 && img.height == 24);
  int worst = 0;
  for (int y = 0; y < 24 && img.width == 32; ++y) {
    for (int x = 0; x < 32; ++x) {
      const uint8_t* o = &img.rgba[(y * 32 + x) * 4];
      const int want[3] = {x * 8, y * 10, ((x / 8 + y / 8) % 2) ? 128 : 40};
      for (int c = 0; c < 3; ++c) worst = std::max(worst, std::abs(o[c] - want[c]));
      worst = std::max(worst, 255 - o[3] == 0 ? 0 : 999);
    }
  }
  CHECK(worst <= 24);  // lossy, and sharp checker edges ring a little
  CHECK(!core::jpeg::decode(kJpegProgressive, sizeof(kJpegProgressive), &img));  // unsupported: fails cleanly
  CHECK(!core::jpeg::decode(kJpegBaseline, sizeof(kJpegBaseline) / 3, &img));    // truncated
  CHECK(!core::jpeg::decode(kJpegBaseline, sizeof(kJpegBaseline), &img, 100));   // too large
}

void testTiles() {
  using namespace core::tiles;
  // Redmond, OR at zoom 10: tile 167/371 (values from the standard slippy-map formula).
  CHECK(tileX(-121.15, 10) == 167);
  CHECK(tileY(44.254, 10) == 371);
  CHECK_NEAR(tileLon(167, 10), -121.289, 0.01);
  CHECK(tileLat(371, 10) >= 44.254 && tileLat(372, 10) <= 44.254);
  CHECK_NEAR(tileLat(0, 1), 85.0511, 1e-3);
  CHECK_NEAR(tileLat(1, 1), 0.0, 1e-9);

  // ~1 screen px per tile px: at 45 deg, zoom 10 tiles have ~108 m pixels.
  CHECK(zoomFor(Variant::DarkLabels, 0.108, 45.0) == 10);
  CHECK(zoomFor(Variant::DarkLabels, 0.216, 45.0) == 9);
  CHECK(zoomFor(Variant::Topo, 0.0001, 45.0) == 17);   // capped
  CHECK(zoomFor(Variant::DarkLabels, 500.0, 45.0) == 1);

  const uint64_t k = key(Variant::Topo, 12, 669, 1485);
  Variant v;
  int z;
  uint32_t x, y;
  unpack(k, &v, &z, &x, &y);
  CHECK(v == Variant::Topo && z == 12 && x == 669 && y == 1485);
  unpack(parentKey(k, 2), &v, &z, &x, &y);
  CHECK(z == 10 && x == 167 && y == 371);
  CHECK(key(Variant::DarkLabels, 12, 669, 1485) != k);

  CHECK(url(Variant::DarkLabels, 3, 1, 2) == "https://a.basemaps.cartocdn.com/dark_all/3/1/2.png");
  CHECK(url(Variant::DarkNoLabels, 3, 1, 2, 1) == "https://a.basemaps.cartocdn.com/rastertiles/dark_nolabels/3/1/2.png");
  CHECK(url(Variant::Topo, 5, 6, 7) == "https://a.tile.opentopomap.org/5/6/7.png");
  CHECK(sdPath("/sdcard", Variant::Topo, 5, 6, 7) == "/sdcard/tiles/topo/5/6/7.png");
  CHECK(variantFor(Style::DarkStreets, false, true) == Variant::DarkNoLabels);
  CHECK(variantFor(Style::DarkStreets, true, false) == Variant::OsmStandard);  // no CARTO key
  CHECK(variantFor(Style::Off, true, true) == Variant::None);
  CHECK(variantFor(Style::FaaSectional, true, false) == Variant::FaaSectional);
  CHECK(url(Variant::FaaSectional, 9, 82, 183) ==
        "https://tiles.arcgis.com/tiles/ssFJjBXIUyZDrSYZ/arcgis/rest/services/VFR_Sectional/MapServer/tile/9/183/82");
  CHECK(zoomFor(Variant::FaaSectional, 2.0, 45.0) == 8);     // wide view: coarsest zoom it has
  CHECK(zoomFor(Variant::FaaSectional, 0.001, 45.0) == 12);  // close: enlarged
  CHECK(keepColors(Variant::FaaSectional) && !keepColors(Variant::Topo));
  CHECK(keepColors(Variant::Satellite) && keepColors(Variant::StreetMap));
  CHECK(variantFor(Style::Satellite, true, false) == Variant::Satellite);
  CHECK(variantFor(Style::StreetMap, true, true) == Variant::StreetMap);
  CHECK(url(Variant::Satellite, 15, 5355, 11734) ==
        "https://server.arcgisonline.com/ArcGIS/rest/services/World_Imagery/MapServer/tile/15/11734/5355");
  CHECK(url(Variant::StreetMap, 15, 5355, 11734) == "https://tile.openstreetmap.org/15/5355/11734.png");
  CHECK(std::string(dirName(Variant::StreetMap)) == dirName(Variant::OsmStandard));  // same tiles, saved once
  CHECK(key(Variant::StreetMap, 19, 1, 2) != key(Variant::OsmStandard, 19, 1, 2));
  CHECK(url(Variant::DarkLabels, 3, 1, 2, 0, "abc123") ==
        "https://a.basemaps.cartocdn.com/dark_all/3/1/2.png?key=abc123");
  CHECK(url(Variant::OsmStandard, 3, 1, 2) == "https://tile.openstreetmap.org/3/1/2.png");
  CHECK(isLight(Variant::OsmStandard) && !isLight(Variant::DarkLabels));
  // Keyed CARTO tiles don't share folders with the watermarked ones saved before.
  CHECK(sdPath("/sdcard", Variant::DarkLabels, 1, 0, 0) == "/sdcard/tiles/cdark/1/0/0.png");
}

void testMapRecolor() {
  // Pixels: black, white, mid gray, transparent white.
  const uint8_t rgba[] = {0, 0, 0, 255, 255, 255, 255, 255, 128, 128, 128, 255, 255, 255, 255, 0};
  uint16_t out[4];
  core::tiles::recolor(rgba, 4, false, true, 0, 255, 0, 100, out);
  CHECK(out[0] == 0);              // dark map: black stays black
  CHECK(out[1] == (63 << 5));      // white -> full tint (green)
  CHECK((out[2] >> 11) == 0 && ((out[2] >> 5) & 63) > 20 && ((out[2] >> 5) & 63) < 63);
  CHECK(out[3] == 0);              // transparent -> black
  core::tiles::recolor(rgba, 4, true, true, 0, 255, 0, 100, out);  // light map: inverted
  CHECK(out[0] == (63 << 5) && out[1] == 0);
  core::tiles::recolor(rgba, 4, false, false, 0, 255, 0, 50, out);
  CHECK(out[1] == ((127 >> 3) << 11 | (127 >> 2) << 5 | (127 >> 3)));  // original colors at half brightness
}

void testRotation() {
  const int W = 720, H = 720;
  for (int q = 0; q < 4; ++q) {
    for (int i = 0; i < 50; ++i) {
      const int ux = (i * 37) % W, uy = (i * 91) % H;
      int px, py, bx, by;
      core::uiToPanel(ux, uy, q, W, H, &px, &py);
      CHECK(px >= 0 && px < W && py >= 0 && py < H);
      core::panelToUi(px, py, q, W, H, &bx, &by);
      CHECK(bx == ux && by == uy);
    }
  }
  // 90 deg clockwise: the UI's top-left corner sits at the panel's top-right.
  int px, py;
  core::uiToPanel(0, 0, 1, W, H, &px, &py);
  CHECK(px == W - 1 && py == 0);
  core::uiToPanel(0, 0, 2, W, H, &px, &py);
  CHECK(px == W - 1 && py == H - 1);
  core::uiToPanel(0, 0, 3, W, H, &px, &py);
  CHECK(px == 0 && py == H - 1);

  // Pixels of a stripe land where uiToPanel() puts their coordinates, so the
  // picture and touch always agree. Odd sizes and a padded source stride.
  const int sx = 13, sy = 41, sw = 37, sh = 9, stride = 40;
  std::vector<uint16_t> src(stride * sh), dst(sw * sh);
  for (int y = 0; y < sh; ++y) {
    for (int x = 0; x < sw; ++x) src[y * stride + x] = static_cast<uint16_t>(y * 1000 + x);
  }
  for (int q = 0; q < 4; ++q) {
    core::rotatePixels(src.data(), sw, sh, stride, dst.data(), q);
    const core::Rect r = core::uiRectToPanel({sx, sy, sx + sw - 1, sy + sh - 1}, q, W, H);
    const int dw = r.x2 - r.x1 + 1;
    CHECK(dw == ((q & 1) ? sh : sw) && r.y2 - r.y1 + 1 == ((q & 1) ? sw : sh));
    int bad = 0;
    for (int y = 0; y < sh; ++y) {
      for (int x = 0; x < sw; ++x) {
        int ppx, ppy;
        core::uiToPanel(sx + x, sy + y, q, W, H, &ppx, &ppy);
        if (dst[(ppy - r.y1) * dw + (ppx - r.x1)] != src[y * stride + x]) ++bad;
      }
    }
    CHECK(bad == 0);
  }
}

}  // namespace

void testSettingsText() {
  namespace st = core::settings_text;
  // Round trip: a changed Settings written and read back into defaults matches.
  core::Settings a;
  std::snprintf(a.wifi_ssid, sizeof(a.wifi_ssid), "My Net #2");
  std::snprintf(a.wifi_pass, sizeof(a.wifi_pass), " p=ss \"word\" ");
  a.home_lat = 47.4502;
  a.home_lon = -122.3088;
  a.home_set = true;
  a.units = core::Units::Nm;
  a.theme = core::Theme::Custom;
  a.rotation = 3;
  a.source = core::DataSource::AdsbLol;
  a.category_mask = core::kCatAirliner | core::kCatHeavy;
  a.alarms[0] = {true, 6, 45, 0x3E};
  a.alarms[2] = {true, 22, 5, 0x22};  // Mon, Fri
  a.map_style = 3;
  a.time_zone = 13;
  std::snprintf(a.carto_key, sizeof(a.carto_key), "abc123");
  std::snprintf(a.type_filter, sizeof(a.type_filter), "B738, A32*");
  std::snprintf(a.wifi_saved[0].ssid, sizeof(a.wifi_saved[0].ssid), "Cabin");
  std::snprintf(a.wifi_saved[0].pass, sizeof(a.wifi_saved[0].pass), "pines123");
  std::snprintf(a.wifi_saved[2].ssid, sizeof(a.wifi_saved[2].ssid), "Phone hotspot");
  const std::string text = st::serialize(a);
  core::Settings b;
  std::vector<std::string> problems;
  const int n = st::parse(text, &b, &problems);
  CHECK(problems.empty());
  for (const std::string& p : problems) std::printf("  %s\n", p.c_str());
  CHECK(n > 80);
  CHECK(std::strcmp(b.wifi_ssid, a.wifi_ssid) == 0);
  CHECK(std::strcmp(b.wifi_pass, a.wifi_pass) == 0);
  CHECK_NEAR(b.home_lat, 47.4502, 1e-9);
  CHECK_NEAR(b.home_lon, -122.3088, 1e-9);
  CHECK(b.home_set && b.units == core::Units::Nm && b.theme == core::Theme::Custom);
  CHECK(b.rotation == 3 && b.source == core::DataSource::AdsbLol && b.map_style == 3 && b.time_zone == 13);
  CHECK(b.category_mask == (core::kCatAirliner | core::kCatHeavy));
  CHECK(b.alarms[0].enabled && b.alarms[0].hour == 6 && b.alarms[0].minute == 45 && b.alarms[0].days == 0x3E);
  CHECK(b.alarms[2].days == 0x22 && !b.alarms[1].enabled);
  CHECK(std::strcmp(b.carto_key, "abc123") == 0 && std::strcmp(b.type_filter, "B738, A32*") == 0);
  CHECK(std::strcmp(b.wifi_saved[0].ssid, "Cabin") == 0 && std::strcmp(b.wifi_saved[0].pass, "pines123") == 0);
  CHECK(std::strcmp(b.wifi_saved[2].ssid, "Phone hotspot") == 0 && b.wifi_saved[1].ssid[0] == '\0');
  CHECK(text.find("wifi2_ssid = \"Cabin\"") != std::string::npos && text.find("wifi5_pass = \"\"") != std::string::npos);
  CHECK(st::serialize(b) == text);  // stable
  CHECK(text.find("rotation = 270") != std::string::npos);
  CHECK(text.find("alarm3 = on 22:05 mon,fri") != std::string::npos);
  CHECK(text.find("categories = airliner, heavy") != std::string::npos);

  // Hand-edited file: partial, odd spacing, CRLF, comments, clamping, problems.
  core::Settings c;
  c.brightness = 33;
  problems.clear();
  const int m = st::parse(
      "# hi\r\n[Display]\r\n  UNITS=KM \r\nsweep_rpm = 500\r\nrotation = 90\r\nshow_rings = false\r\n"
      "source = airplaneslive\nalarm1 = on 7:30 mon-wed\nalarm2 = on 25:00\nbogus = 1\nwifi_ssid = Home\n"
      "max_alt_ft = 1000\nmin_alt_ft = 5000\ncategories = all\njunk line\n",
      &c, &problems);
  CHECK(m == 10);
  CHECK(problems.size() == 3);  // alarm2, bogus, junk line
  CHECK(c.units == core::Units::Km && c.sweep_rpm == 60 && c.rotation == 1 && !c.show_rings);
  CHECK(c.source == core::DataSource::AirplanesLive && c.brightness == 33);
  CHECK(c.alarms[0].enabled && c.alarms[0].hour == 7 && c.alarms[0].minute == 30 && c.alarms[0].days == 0x0E);
  CHECK(!c.alarms[1].enabled);
  CHECK(std::strcmp(c.wifi_ssid, "Home") == 0);
  CHECK(c.min_alt_ft == 1000 && c.max_alt_ft == 5000);  // swapped into order
  CHECK(c.category_mask == 0xFF);
  // Too-long strings keep the old value.
  core::Settings d;
  st::parse("wifi_ssid = 0123456789012345678901234567890123456789\n", &d, nullptr);
  CHECK(d.wifi_ssid[0] == '\0');

  // Favorites file.
  std::vector<core::Favorite> favs;
  std::vector<std::string> lookups;
  st::parseFavorites(
      "# comment\nA1B2C3 N123AB b738\n\n  ad4f21   # just hex\nn456cd\nA1B2C3 dup\nC-GABC   # Canadian\nN456CD\n",
      &favs, &lookups);
  CHECK(favs.size() == 2);
  CHECK(std::strcmp(favs[0].hex, "a1b2c3") == 0 && std::strcmp(favs[0].label, "N123AB") == 0 &&
        std::strcmp(favs[0].type, "B738") == 0);
  CHECK(std::strcmp(favs[1].hex, "ad4f21") == 0 && std::strcmp(favs[1].label, "AD4F21") == 0);
  CHECK(lookups.size() == 2 && lookups[0] == "N456CD" && lookups[1] == "C-GABC");
  std::vector<core::Favorite> favs2;
  st::parseFavorites(st::serializeFavorites(favs), &favs2, &lookups);
  CHECK(favs2.size() == 2 && lookups.empty());
  CHECK(std::strcmp(favs2[0].type, "B738") == 0 && std::strcmp(favs2[1].hex, "ad4f21") == 0);
  CHECK(st::isIcaoHex("abcdef") && !st::isIcaoHex("abcdeg") && !st::isIcaoHex("abcde") && !st::isIcaoHex("abcdef0"));
}

void testUpdate() {
  namespace up = core::update;
  int v[3];
  CHECK(up::parseVersion("v1.12.1", v) && v[0] == 1 && v[1] == 12 && v[2] == 1);
  CHECK(up::parseVersion("2.0.10", v) && v[2] == 10);
  CHECK(up::parseVersion("1.2.3-beta", v));
  CHECK(!up::parseVersion("1.2", v) && !up::parseVersion("abc", v) && !up::parseVersion("1.2.3x", v));
  CHECK(up::compareVersions("v1.12.1", "1.12.1") == 0);
  CHECK(up::compareVersions("1.9.0", "v1.12.0") < 0);  // numeric, not text
  CHECK(up::compareVersions("v2.0.0", "1.99.99") > 0);
  CHECK(up::compareVersions("junk", "1.0.0") < 0);
  CHECK(up::assetName("4in-720x720-chip-v1", "v1.13.0") == "plane-radar-4in-720x720-chip-v1-v1.13.0-ota.bin");

  const std::string json = R"({"tag_name":"v1.13.0","name":"v1.13.0","assets":[
    {"name":"plane-radar-4in-720x720-chip-v1-v1.13.0.bin","size":6092304,
     "browser_download_url":"https://github.com/x/releases/download/v1.13.0/usb.bin"},
    {"name":"plane-radar-4in-720x720-chip-v3-v1.13.0-ota.bin","size":5999000,
     "browser_download_url":"https://github.com/x/releases/download/v1.13.0/v3-ota.bin"},
    {"name":"plane-radar-4in-720x720-chip-v1-v1.13.0-ota.bin","size":5990000,
     "browser_download_url":"https://github.com/x/releases/download/v1.13.0/v1-ota.bin"}]})";
  up::Release r;
  CHECK(up::parseLatestRelease(json.data(), json.size(), "4in-720x720-chip-v1", &r));
  CHECK(r.tag == "v1.13.0" && r.asset_url == "https://github.com/x/releases/download/v1.13.0/v1-ota.bin" &&
        r.asset_size == 5990000);
  // A release without an update image for this board (e.g. one from before updates over Wi-Fi).
  CHECK(up::parseLatestRelease(json.data(), json.size(), "3.4in-800x800-chip-v1", &r));
  CHECK(r.tag == "v1.13.0" && r.asset_url.empty());
  CHECK(!up::parseLatestRelease("{\"message\":\"rate limited\"}", 26, "x", &r));
  CHECK(!up::parseLatestRelease("not json", 8, "x", &r));
}

void testNightWindow() {
  CHECK(core::inTimeWindow(23 * 60, 22 * 60, 7 * 60));
  CHECK(core::inTimeWindow(3 * 60, 22 * 60, 7 * 60));
  CHECK(!core::inTimeWindow(7 * 60, 22 * 60, 7 * 60));  // the end is excluded
  CHECK(core::inTimeWindow(22 * 60, 22 * 60, 7 * 60));
  CHECK(!core::inTimeWindow(12 * 60, 22 * 60, 7 * 60));
  CHECK(core::inTimeWindow(13 * 60, 12 * 60, 14 * 60) && !core::inTimeWindow(15 * 60, 12 * 60, 14 * 60));
  CHECK(!core::inTimeWindow(5, 600, 600));
  // settings.txt writes and reads the times as HH:MM.
  core::Settings s;
  s.night_dim = true;
  s.night_from_min = 23 * 60 + 30;
  const std::string text = core::settings_text::serialize(s);
  CHECK(text.find("night_from_min = 23:30") != std::string::npos);
  core::Settings t;
  std::vector<std::string> problems;
  core::settings_text::parse("night_from_min = 21:15\nnight_to_min = 6:05\nnight_to_min = 25:00\n", &t, &problems);
  CHECK(t.night_from_min == 21 * 60 + 15 && t.night_to_min == 6 * 60 + 5 && problems.size() == 1);
}

void testMqtt() {
  namespace mq = core::mqtt;
  CHECK(mq::cleanPrefix("") == "plane_radar" && mq::cleanPrefix(" /home/radar/ ") == "home/radar" &&
        mq::cleanPrefix("a+b#c") == "abc" && mq::stateTopic("x") == "x/state" && mq::statusTopic("x") == "x/status");
  mq::State st;
  st.count = 12;
  st.emergencies = 1;
  st.source = "adsb.fi";
  st.units = "mi";
  st.nearest.valid = true;
  st.nearest.name = "N911ZR";
  st.nearest.hex = "ac9cb1";
  st.nearest.type = "EC35";
  st.nearest.distance = 2.4;
  st.nearest.alt_ft = 1200;
  st.nearest.alt_valid = true;
  const std::string js = mq::stateJson(st);
  cJSON* root = cJSON_Parse(js.c_str());
  CHECK(root != nullptr);
  if (root) {
    const cJSON* n = cJSON_GetObjectItem(root, "nearest");
    CHECK(cJSON_GetObjectItem(root, "count")->valueint == 12 && cJSON_IsTrue(cJSON_GetObjectItem(root, "emergency")) &&
          n && std::string(cJSON_GetObjectItem(n, "name")->valuestring) == "N911ZR" &&
          cJSON_GetObjectItem(n, "distance")->valuedouble == 2.4 && cJSON_GetObjectItem(n, "altitude_ft")->valueint == 1200);
    cJSON_Delete(root);
  }
  mq::State none;
  root = cJSON_Parse(mq::stateJson(none).c_str());
  CHECK(root && cJSON_IsNull(cJSON_GetObjectItem(root, "nearest")) && cJSON_IsFalse(cJSON_GetObjectItem(root, "emergency")));
  cJSON_Delete(root);
  root = cJSON_Parse(mq::eventJson("watchlist", "RCH123", "C17", "military, 12 mi").c_str());
  CHECK(root && std::string(cJSON_GetObjectItem(root, "event_type")->valuestring) == "watchlist");
  cJSON_Delete(root);
  // Discovery: six entities on one device, all valid JSON, retained, under homeassistant/.
  const auto msgs = mq::discovery("plane_radar", "plane_radar_5150f0", "1.46.0", "mi");
  bool all_ok = msgs.size() == 6;
  for (const auto& m : msgs) {
    cJSON* c = cJSON_Parse(m.payload.c_str());
    all_ok = all_ok && c && m.retain && m.topic.rfind("homeassistant/", 0) == 0 &&
             m.topic.find("/plane_radar_5150f0/") != std::string::npos &&
             cJSON_GetObjectItem(c, "unique_id") && cJSON_GetObjectItem(c, "device") &&
             std::string(cJSON_GetObjectItem(c, "availability_topic")->valuestring) == "plane_radar/status";
    cJSON_Delete(c);
  }
  CHECK(all_ok && msgs[0].topic == "homeassistant/sensor/plane_radar_5150f0/count/config");
  CHECK(msgs[5].topic == "homeassistant/event/plane_radar_5150f0/alert/config" &&
        msgs[2].payload.find("\"unit_of_measurement\":\"mi\"") != std::string::npos);
  // settings.txt has the MQTT keys; the phone page's JSON never shows the password.
  core::Settings s;
  std::vector<std::string> problems;
  core::settings_text::parse("mqtt_enabled = on\nmqtt_host = 192.168.1.20\nmqtt_port = 1884\nmqtt_pass = secret\n", &s,
                             &problems);
  CHECK(s.mqtt_enabled && std::strcmp(s.mqtt_host, "192.168.1.20") == 0 && s.mqtt_port == 1884 && problems.empty());
  CHECK(core::settings_text::toJson(s).find("secret") == std::string::npos);
}

void testLocalReceiver() {
  using core::DataSource;
  using C = core::SourceFailover::Change;
  namespace ad = core::adsb;
  // Where aircraft.json is looked for.
  auto urls = ad::localUrls("192.168.1.50");
  CHECK(urls.size() == 5 && urls[0] == "http://192.168.1.50/tar1090/data/aircraft.json" &&
        urls[1] == "http://192.168.1.50/data/aircraft.json" &&
        urls[2] == "http://192.168.1.50/skyaware/data/aircraft.json");
  urls = ad::localUrls(" pi.local:8080/ ");
  CHECK(urls.size() == 5 && urls[1] == "http://pi.local:8080/data/aircraft.json");
  urls = ad::localUrls("http://pi.local/tar1090/");
  CHECK(urls.size() == 2 && urls[0] == "http://pi.local/tar1090/data/aircraft.json");
  urls = ad::localUrls("https://feeder.example/run/readsb/aircraft.json");
  CHECK(urls.size() == 1 && urls[0] == "https://feeder.example/run/readsb/aircraft.json");
  CHECK(ad::localUrls("").empty() && ad::localUrls("   ").empty() && ad::localUrls("http:///x").empty());
  CHECK(std::string(ad::sourceName(DataSource::Local)) == "your receiver");
  // A receiver hears 300 km around; only the area shown is kept.
  std::vector<core::Aircraft> v(3);
  std::snprintf(v[0].hex, sizeof(v[0].hex), "a00001");
  v[0].lat = 34.0; v[0].lon = -118.0;
  std::snprintf(v[1].hex, sizeof(v[1].hex), "a00002");
  v[1].lat = 34.5; v[1].lon = -118.0;  // ~55 km north
  std::snprintf(v[2].hex, sizeof(v[2].hex), "a00003");
  v[2].lat = 36.0; v[2].lon = -118.0;  // ~220 km north
  ad::keepWithin(&v, {34.0, -118.0}, 100);
  CHECK(v.size() == 2 && std::strcmp(v[1].hex, "a00002") == 0);
  // Failover: the receiver off for three updates -> the online feeds, and back after two minutes.
  core::SourceFailover f;
  f.setPreferred(DataSource::Local, true);
  uint32_t t = 1000;
  for (int i = 0; i < 2; ++i) { f.next(t); CHECK(f.report(false, t) == C::None); }
  f.next(t);
  CHECK(f.report(false, t) == C::Switched && f.active() == DataSource::AdsbFi);
  CHECK(f.next(t + 1000) == DataSource::AdsbFi);
  f.report(true, t + 1000);
  t += core::SourceFailover::kRetryLocalMs;
  CHECK(f.next(t) == DataSource::Local && f.report(true, t) == C::BackToPreferred);
  // Without the fallback it stays on the receiver however long it's off.
  core::SourceFailover g;
  g.setPreferred(DataSource::Local, false);
  for (int i = 0; i < 20; ++i) { CHECK(g.next(t) == DataSource::Local); g.report(false, t); }
  CHECK(g.active() == DataSource::Local);
  // settings.txt knows the new fields.
  core::Settings st;
  std::vector<std::string> problems;
  core::settings_text::parse("source = local\nlocal_url = 192.168.1.50:8080\nlocal_fallback = off\n", &st, &problems);
  CHECK(st.source == DataSource::Local && std::strcmp(st.local_url, "192.168.1.50:8080") == 0 && !st.local_fallback &&
        problems.empty());
}

void testFailover() {
  using core::DataSource;
  using C = core::SourceFailover::Change;
  core::SourceFailover f;
  f.setPreferred(DataSource::AdsbFi);
  uint32_t t = 1000;
  CHECK(f.next(t) == DataSource::AdsbFi);
  CHECK(f.report(false, t) == C::None);
  f.next(t);
  CHECK(f.report(false, t) == C::None);
  f.next(t);
  CHECK(f.report(false, t) == C::Switched);  // third failure in a row
  CHECK(f.active() == DataSource::AirplanesLive);
  CHECK(f.next(t + 5000) == DataSource::AirplanesLive);
  CHECK(f.report(true, t + 5000) == C::None);
  // Ten minutes later the preferred source gets one try; it's still down.
  t += core::SourceFailover::kRetryPreferredMs;
  CHECK(f.next(t) == DataSource::AdsbFi);
  CHECK(f.report(false, t) == C::None);
  CHECK(f.next(t + 5000) == DataSource::AirplanesLive);
  f.report(true, t + 5000);
  // Another ten minutes: it's back.
  t += core::SourceFailover::kRetryPreferredMs;
  CHECK(f.next(t) == DataSource::AdsbFi);
  CHECK(f.report(true, t) == C::BackToPreferred);
  CHECK(f.active() == DataSource::AdsbFi && f.next(t + 5000) == DataSource::AdsbFi);
  // No internet at all: one round of notices, then quiet rotation.
  int notices = 0;
  for (int i = 0; i < 30; ++i) {
    f.next(t);
    notices += f.report(false, t) == C::Switched;
  }
  CHECK(notices == 2);
  // Picking another source in settings uses it right away.
  f.setPreferred(DataSource::AdsbLol);
  CHECK(f.next(t) == DataSource::AdsbLol);
}

bool testIsFavorite(const char* hex) { return std::strcmp(hex, "a1b2c3") == 0; }

void testDayLog() {
  namespace dl = core::daylog;
  const core::LatLon home{44.2541, -121.15};
  auto ac = [&](const char* hex, const char* cs, double dlat, int alt, float kt) {
    core::Aircraft a;
    std::snprintf(a.hex, sizeof(a.hex), "%s", hex);
    std::snprintf(a.callsign, sizeof(a.callsign), "%s", cs);
    std::snprintf(a.type, sizeof(a.type), "B738");
    a.lat = home.lat + dlat;
    a.lon = home.lon;
    a.alt_ft = alt;
    a.alt_valid = true;
    a.gs_kt = kt;
    return a;
  };
  dl::Day day;
  std::vector<core::Aircraft> fetch = {ac("a1b2c3", "FAV1", 0.10, 9000, 300), ac("abc001", "UAL1", 0.02, 3500, 210),
                                       ac("abc002", "DAL2", 0.30, 41000, 480), ac("abc003", "FAR1", 2.0, 30000, 600)};
  fetch[1].military = true;
  core::Aircraft ground = ac("abc004", "TUG", 0.0, 0, 5);
  ground.on_ground = true;
  fetch.push_back(ground);
  CHECK(dl::observe(&day, fetch, home, 40, 20261029, 9 * 60 + 5, testIsFavorite));  // a new day
  CHECK(day.count() == 3);                         // the far one and the one on the ground don't count
  CHECK(day.military.size() == 1 && day.favorites.size() == 1 && day.favorites[0] == "FAV1");
  CHECK(std::strcmp(day.closest.label, "UAL1") == 0 && day.closest.value < 3 && day.closest.alt_ft == 3500);
  CHECK(std::strcmp(day.highest.label, "DAL2") == 0 && day.highest.value == 41000);
  CHECK(std::strcmp(day.fastest.label, "DAL2") == 0);  // the 600 kt one is out of range
  CHECK(day.peak == 3 && day.peak_minute == 9 * 60 + 5);
  // The same aircraft later: no double counting.
  CHECK(!dl::observe(&day, fetch, home, 40, 20261029, 10 * 60, testIsFavorite));
  CHECK(day.count() == 3 && day.favorites.size() == 1);

  // Saved and read back.
  const std::string text = dl::serialize(day);
  CHECK(text.find("date = 2026-10-29") != std::string::npos && text.find("aircraft = 3") != std::string::npos);
  CHECK(text.find("closest = UAL1 B738 2.") != std::string::npos);
  dl::Day back;
  CHECK(dl::parse(text, &back));
  CHECK(back.date == 20261029 && back.seen == day.seen && back.military == day.military && back.peak == 3);
  CHECK(std::strcmp(back.closest.label, "UAL1") == 0 && back.closest.minute == 9 * 60 + 5 && back.highest.alt_ft == 41000);
  CHECK(back.favorites.size() == 1 && back.favorites[0] == "FAV1");
  CHECK(dl::serialize(back) == text);
  CHECK(dl::fileName(20261029) == "2026-10-29.txt");
  CHECK(dl::summary(back, "1.4 mi") == "Oct 29: 3 aircraft, closest UAL1 1.4 mi");

  // Hourly counts: different aircraft each hour (9:05 and 10:00 above).
  CHECK(day.hourly[9] == 3 && day.hourly[10] == 3 && day.hourly[11] == 0 && dl::busiestHour(day) == 9);
  CHECK(back.hourly[9] == 3 && back.hourly[10] == 3);
  CHECK(text.find("hourly = 0 0 0 0 0 0 0 0 0 3 3 0") != std::string::npos);
  CHECK(dl::csvLine(back).compare(0, 30, "2026-10-29,3,3,09:05,1,0,0,0,0") == 0);
  const std::string csv_line = dl::csvLine(back);
  CHECK(std::count(csv_line.begin(), csv_line.end(), ',') ==
        std::count(dl::csvHeader(), dl::csvHeader() + std::strlen(dl::csvHeader()), ','));
  // After a restart within the hour, the saved count isn't lowered.
  dl::Day resumed = back;
  dl::observe(&resumed, {fetch[0]}, home, 40, 20261029, 10 * 60 + 30, nullptr);
  CHECK(resumed.hourly[10] == 3);
  dl::Day old_file;  // a file from before v1.24.0: no hourly line
  CHECK(dl::parse("date = 2026-10-01\naircraft = 1\nseen = a1b2c3\n", &old_file) && dl::busiestHour(old_file) == -1);

  // Midnight: a fresh day.
  CHECK(dl::observe(&day, fetch, home, 40, 20261030, 1, nullptr));
  CHECK(day.date == 20261030 && day.count() == 3 && day.favorites.empty());
}

void testSun() {
  namespace sun = core::sun;
  CHECK(sun::daysFromCivil(1970, 1, 1) == 0);
  CHECK(sun::daysFromCivil(2026, 10, 29) == 20755);
  // London, midsummer 2024: sunrise 04:43, sunset 21:21 BST (UTC+1).
  sun::Times t = sun::times(2024, 6, 21, 51.5074, -0.1278);
  CHECK(t.kind == sun::Times::Kind::Normal);
  const int64_t day = sun::daysFromCivil(2024, 6, 21) * 86400;
  CHECK_NEAR((t.rise_s - day) / 60.0, 3 * 60 + 43, 3);
  CHECK_NEAR((t.set_s - day) / 60.0, 20 * 60 + 21, 3);
  // Redmond, Oregon, 2026-10-29: sunrise 7:38 AM, sunset 6:00 PM PDT (UTC-7).
  t = sun::times(2026, 10, 29, 44.2541, -121.15);
  const int64_t d2 = sun::daysFromCivil(2026, 10, 29) * 86400;
  CHECK_NEAR((t.rise_s - d2) / 60.0, 14 * 60 + 38, 4);
  CHECK_NEAR((t.set_s - d2) / 60.0, 25 * 60, 4);  // after midnight UTC
  // Tromso: polar night in December, midnight sun in June.
  CHECK(sun::times(2026, 12, 21, 69.65, 18.96).kind == sun::Times::Kind::AlwaysDown);
  CHECK(sun::times(2026, 6, 21, 69.65, 18.96).kind == sun::Times::Kind::AlwaysUp);
}

void testDeflate() {
  std::string data;
  uint32_t seed = 7;
  for (int i = 0; i < 200000; ++i) {
    seed = seed * 1103515245u + 12345u;
    if (i % 5000 < 3000) data.push_back(static_cast<char>(i % 3 == 0 ? 20 : 10));  // runs, like a screen
    else data.push_back(static_cast<char>(seed >> 24));                            // noise
  }
  const auto* p = reinterpret_cast<const uint8_t*>(data.data());
  const std::string raw = core::deflateRaw(p, data.size());
  std::string back;
  CHECK(core::inflateRaw(raw.data(), raw.size(), &back, 1 << 20));
  CHECK(back == data);
  CHECK(raw.size() < data.size() / 2);
  const std::string z = core::zlibCompress(p, data.size());
  std::vector<uint8_t> out(data.size());
  uLongf n = out.size();
  CHECK(uncompress(out.data(), &n, reinterpret_cast<const Bytef*>(z.data()), z.size()) == Z_OK);
  CHECK(n == data.size() && std::memcmp(out.data(), data.data(), n) == 0);
  CHECK(core::crc32(0, "123456789", 9) == 0xCBF43926u);
  CHECK(core::adler32(1, reinterpret_cast<const uint8_t*>("Wikipedia"), 9) == 0x11E60398u);
  // Sizes around those where the search tables grow.
  for (size_t len : {255, 256, 257, 4095, 4097, 32767, 32768, 32769, 66000}) {
    const std::string r = core::deflateRaw(p, len);
    std::string b;
    CHECK(core::inflateRaw(r.data(), r.size(), &b, 1 << 20) && b == data.substr(0, len));
  }
  // Edge cases: empty and tiny inputs.
  for (const std::string& s : {std::string(), std::string("a"), std::string("abcabcabcabc")}) {
    const std::string r = core::deflateRaw(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    std::string b;
    CHECK(core::inflateRaw(r.data(), r.size(), &b, 1000) && b == s);
  }
}

void testPngEncode() {
  const int w = 61, h = 47;
  std::vector<uint8_t> bgr(static_cast<size_t>(w) * 3 * h + 5 * h);
  const int stride = w * 3 + 5;
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      uint8_t* q = &bgr[static_cast<size_t>(y) * stride + x * 3];
      q[0] = static_cast<uint8_t>(x * 4);        // blue
      q[1] = static_cast<uint8_t>(y * 5);        // green
      q[2] = static_cast<uint8_t>((x ^ y) * 3);  // red
    }
  }
  const std::string png = core::png::encodeRgb(bgr.data(), w, h, stride, true);
  core::png::Image img;
  CHECK(core::png::decode(reinterpret_cast<const uint8_t*>(png.data()), png.size(), &img));
  CHECK(img.width == w && img.height == h);
  bool same = img.width == w;
  for (int y = 0; same && y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const uint8_t* q = &img.rgba[(static_cast<size_t>(y) * w + x) * 4];
      if (q[0] != static_cast<uint8_t>((x ^ y) * 3) || q[1] != static_cast<uint8_t>(y * 5) ||
          q[2] != static_cast<uint8_t>(x * 4) || q[3] != 255) same = false;
    }
  }
  CHECK(same);
}

std::string fakeImage(const char* project, const char* version, const char* board) {
  std::string img(4096, '\0');
  img[0] = static_cast<char>(0xE9);
  const uint32_t magic = 0xABCD5432;
  std::memcpy(&img[32], &magic, 4);
  std::memcpy(&img[48], version, std::strlen(version));
  std::memcpy(&img[80], project, std::strlen(project));
  std::string m = core::kBoardMarker;  // the checker's own copy: no board after it
  std::memcpy(&img[1000], m.c_str(), m.size() + 1);
  if (board) {
    m += board;
    std::memcpy(&img[2040], m.c_str(), m.size() + 1);  // straddles the 2048-byte pieces below
  }
  return img;
}

std::string checkImage(const std::string& img, const char* board) {
  core::FirmwareCheck c("plane_radar_p4", board);
  for (size_t i = 0; i < img.size(); i += 2048) {
    c.feed(reinterpret_cast<const uint8_t*>(img.data()) + i, std::min<size_t>(2048, img.size() - i));
  }
  return c.finalProblem();
}

void testFirmwareCheck() {
  const std::string good = fakeImage("plane_radar_p4", "1.18.0", "4in-720x720-chip-v1");
  CHECK(checkImage(good, "4in-720x720-chip-v1").empty());
  CHECK(checkImage(good, "3.4in-800x800-chip-v1").find("for the 4in-720x720-chip-v1 board") != std::string::npos);
  CHECK(checkImage(fakeImage("plane_radar_p4", "1.17.1", nullptr), "4in-720x720-chip-v1").empty());  // older: can't tell
  CHECK(checkImage(fakeImage("other_app", "1.0", nullptr), "x").find("isn't Plane Radar") != std::string::npos);
  std::string merged(4096, static_cast<char>(0xFF));
  CHECK(checkImage(merged, "x").find("-ota.bin") != std::string::npos);
  CHECK(checkImage("tiny", "x").find("too small") != std::string::npos);
  core::FirmwareCheck c("plane_radar_p4", "b");
  c.feed(reinterpret_cast<const uint8_t*>(good.data()), 200);
  CHECK(c.headerProblem().empty() && c.version() == "1.18.0");
}

void testLookupCache() {
  namespace r = core::route;
  CHECK(r::airframePath("A1B2C3") == "lookups/aircraft/a1/a1b2c3.txt");
  CHECK(r::airframePath("~a1b2c3").empty());
  CHECK(r::routePath("ryr12ab") == "lookups/routes/RYR/RYR12AB.txt");
  CHECK(r::routePath("N1").empty() == false && r::routePath("").empty() && r::routePath("A B").empty());
  r::Info in;
  std::snprintf(in.registration, sizeof(in.registration), "EI-DAC");
  std::snprintf(in.model, sizeof(in.model), "Boeing 737-8AS");
  std::snprintf(in.icao_type, sizeof(in.icao_type), "B738");
  std::snprintf(in.mode_s, sizeof(in.mode_s), "4ca7b5");
  std::snprintf(in.airline, sizeof(in.airline), "Ryanair");
  in.has_route = true;
  std::snprintf(in.origin.code, sizeof(in.origin.code), "DUB");
  std::snprintf(in.origin.city, sizeof(in.origin.city), "Dublin");
  std::snprintf(in.destination.code, sizeof(in.destination.code), "ACE");
  std::snprintf(in.destination.city, sizeof(in.destination.city), "Lanzarote");
  r::Info back;
  int date = 0;
  bool empty = true;
  CHECK(r::parseCached(r::serializeAirframe(in, 20261029), &back, &date, &empty) && date == 20261029 && !empty);
  CHECK(r::parseCached(r::serializeRoute(in, 20261029), &back, &date, &empty) && !empty);
  CHECK(std::strcmp(back.model, "Boeing 737-8AS") == 0 && std::strcmp(back.airline, "Ryanair") == 0 && back.has_route &&
        std::strcmp(back.destination.city, "Lanzarote") == 0 && std::strcmp(back.mode_s, "4ca7b5") == 0);
  r::Info none;
  CHECK(r::parseCached(r::serializeRoute(r::Info{}, 20261029), &none, &date, &empty) && empty && !none.has_route);
  CHECK(!r::parseCached("garbage", &none, &date, &empty));
  CHECK(r::routeFresh(20261001, 20261029, false) && !r::routeFresh(20260901, 20261029, false));
  CHECK(r::routeFresh(20261027, 20261029, true) && !r::routeFresh(20261020, 20261029, true));
  CHECK(r::airframeFresh(20260601, 20261029, false) && !r::airframeFresh(20250101, 20261029, false));
}

void testWeb() {
  namespace w = core::web;
  CHECK(w::urlDecode("a%20b+c%2Fd%zz") == "a b c/d%zz");
  auto f = w::parseForm("text=night_dim%20%3D%20on&x=&y");
  CHECK(f["text"] == "night_dim = on" && f.count("x") && f["x"].empty() && f.count("y"));
  CHECK(w::cookie("a=1; radar=abc123; b=2", "radar") == "abc123" && w::cookie("radarx=1", "radar").empty());
  CHECK(w::jsonEscape("a\"b\\c\n\x01") == "a\\\"b\\\\c\\n\\u0001");
  CHECK(std::strstr(w::kPage, "/api/settings") != nullptr);
}

void testWatch() {
  core::Settings s;
  core::Aircraft a = mk("ae1234", 44.3, -121.1, 9000);
  std::snprintf(a.callsign, sizeof(a.callsign), "RCH471");
  std::snprintf(a.type, sizeof(a.type), "C17");
  a.military = true;
  CHECK(core::watchReason(a, s).empty() && !core::watchActive(s));
  s.watch_military = true;
  CHECK(core::watchActive(s) && core::watchReason(a, s) == "military");
  std::snprintf(s.watch_types, sizeof(s.watch_types), "A388, c1*");
  CHECK(core::watchReason(a, s) == "C17");
  std::snprintf(s.watch_callsigns, sizeof(s.watch_callsigns), "rch*");
  CHECK(core::watchReason(a, s) == "RCH471");
  s.watch_enabled = false;
  CHECK(core::watchReason(a, s).empty());
  s = core::Settings{};
  s.watch_rotor = true;
  core::Aircraft heli = mk("a00001", 44.3, -121.1, 900);
  std::snprintf(heli.category, sizeof(heli.category), "A7");
  CHECK(core::watchReason(heli, s) == "helicopter");
  heli.on_ground = true;
  CHECK(core::watchReason(heli, s).empty());

  // In the traffic store: announced once, inside the radius.
  core::TrafficStore store;
  core::FavoriteWatch fw;
  fw.center = {44.25, -121.15};
  fw.watch_radius_km = 20;
  s = core::Settings{};
  s.watch_military = true;
  fw.watch = [&s](const core::Aircraft& x) { return core::watchReason(x, s); };
  core::Aircraft far = a;
  far.lat = 45.5;  // ~140 km north
  auto ev = store.update({far}, 1000, {}, fw);
  CHECK(ev.watch_hits.empty());
  ev = store.update({a}, 6000, {}, fw);
  CHECK(ev.watch_hits.size() == 1 && ev.watch_hits[0].name == "RCH471" && ev.watch_hits[0].reason == "military" &&
        ev.watch_hits[0].km < 20);
  ev = store.update({a}, 11000, {}, fw);
  CHECK(ev.watch_hits.empty());

  // Silenced aircraft: no new-aircraft, proximity or watchlist events; emergencies still count.
  core::TrafficStore quiet_store;
  std::vector<core::Favorite> quiet(1);
  std::snprintf(quiet[0].hex, sizeof(quiet[0].hex), "%s", a.hex);
  fw.silenced = &quiet;
  const core::AlertZone zone{fw.center, 30.0, 20000};
  quiet_store.update({mk("000001", 44.0, -121.0)}, 1000, zone, fw);  // first fetch
  ev = quiet_store.update({mk("000001", 44.0, -121.0), a}, 6000, zone, fw);
  CHECK(ev.new_aircraft == 0 && ev.new_close_approaches == 0 && ev.watch_hits.empty());
  core::Aircraft sos = a;
  sos.emergency = true;
  ev = quiet_store.update({sos}, 11000, zone, fw);
  CHECK(ev.new_emergencies == 1);
  fw.silenced = nullptr;
  core::Aircraft other = a;
  std::snprintf(other.hex, sizeof(other.hex), "ae9999");
  ev = quiet_store.update({other}, 16000, zone, fw);
  CHECK(ev.new_aircraft == 1 && ev.new_close_approaches == 1 && ev.watch_hits.size() == 1);
}

void testSettingsJson() {
  core::Settings s;
  std::snprintf(s.wifi_pass, sizeof(s.wifi_pass), "secret-pass");
  const std::string j = core::settings_text::toJson(s);
  CHECK(j.find("secret-pass") == std::string::npos);
  cJSON* root = cJSON_Parse(j.c_str());
  CHECK(root != nullptr);
  int fields = 0;
  bool zone = false, watch = false;
  const cJSON* secs = cJSON_GetObjectItem(root, "sections");
  for (const cJSON* sec = secs ? secs->child : nullptr; sec; sec = sec->next) {
    for (const cJSON* f = cJSON_GetObjectItem(sec, "fields")->child; f; f = f->next) {
      ++fields;
      const char* key = cJSON_GetObjectItem(f, "key")->valuestring;
      if (std::strcmp(key, "time_zone") == 0) zone = cJSON_GetArraySize(cJSON_GetObjectItem(f, "options")) > 10;
      if (std::strcmp(key, "watch_types") == 0) watch = true;
    }
  }
  CHECK(fields > 90 && zone && watch);
  cJSON_Delete(root);
}

void testDirtyTiles() {
  core::DirtyTiles d(720, 720, 12);  // 60 px tiles
  CHECK(d.empty() && d.rects(24).empty());
  d.add({10, 10, 20, 20});
  d.add({70, 15, 90, 25});  // the next tile on the same row: one run
  std::vector<core::Box> r = d.rects(24);
  CHECK(r.size() == 1 && r[0].x1 == 0 && r[0].y1 == 0 && r[0].x2 == 119 && r[0].y2 == 59);
  d.add({0, 60, 119, 100});  // same columns in the row below: merged
  r = d.rects(24);
  CHECK(r.size() == 1 && r[0].y2 == 119);
  d.add({-50, 700, 2000, 900});  // clipped to the screen: the whole bottom row
  r = d.rects(24);
  CHECK(r.size() == 2 && r[1].x1 == 0 && r[1].x2 == 719 && r[1].y1 == 660 && r[1].y2 == 719);

  // Many scattered boxes: too many rectangles, so each row becomes one span.
  core::DirtyTiles s(720, 720, 12);
  for (int row = 0; row < 12; ++row) {
    const int off = row % 3;  // rows differ, so they don't merge
    for (int c = 0; c < 12; c += 3) s.add({(c + off) * 60 + 5, row * 60 + 5, (c + off) * 60 + 10, row * 60 + 10});
  }
  CHECK(s.rects(1000).size() == 48);
  r = s.rects(24);
  CHECK(r.size() == 24);
  bool all_covered = true;
  for (int row = 0; row < 12; ++row) {
    const int off = row % 3;
    for (int c = 0; c < 12; c += 3) {
      bool hit = false;
      for (const core::Box& b : r) hit |= b.x1 <= (c + off) * 60 + 5 && b.x2 >= (c + off) * 60 + 10 && b.y1 <= row * 60 + 5 && b.y2 >= row * 60 + 10;
      all_covered &= hit;
    }
  }
  CHECK(all_covered);
  CHECK(s.rects(1).size() == 1);

  // A sweep wedge from the center: north-east quarter (0 to 90 deg).
  core::DirtyTiles w(720, 720, 12);
  w.addSector(360, 360, 0, 90, 0);
  CHECK(w.markedTiles() > 30 && w.markedTiles() < 50);  // about a quarter of 144
  auto covers = [](const std::vector<core::Box>& rs, int x, int y) {
    for (const core::Box& b : rs) {
      if (x >= b.x1 && x <= b.x2 && y >= b.y1 && y <= b.y2) return true;
    }
    return false;
  };
  const std::vector<core::Box> wr = w.rects(1000);
  CHECK(covers(wr, 690, 30) && covers(wr, 400, 20) && covers(wr, 700, 340) && !covers(wr, 30, 690) &&
        !covers(wr, 30, 30) && !covers(wr, 690, 690));
  // Wrapping past north: 330 to 30 deg covers the top middle, not the bottom.
  core::DirtyTiles n(720, 720, 12);
  n.addSector(360, 360, 330, 60, 0);
  bool top = false, bottom = false;
  for (const core::Box& b : n.rects(1000)) {
    if (b.y1 == 0 && b.x1 <= 360 && b.x2 >= 360) top = true;
    if (b.y2 == 719 && b.x1 <= 360 && b.x2 >= 360) bottom = true;
  }
  CHECK(top && !bottom);
  // A diagonal line marks the tiles along it, not its whole bounding box.
  core::DirtyTiles diag(720, 720, 12);
  diag.addSegment(0, 0, 719, 719, 3);
  CHECK(diag.markedTiles() >= 12 && diag.markedTiles() <= 36);
  const std::vector<core::Box> dr = diag.rects(1000);
  CHECK(covers(dr, 360, 360) && !covers(dr, 700, 20) && !covers(dr, 20, 700));
  core::DirtyTiles all(720, 720, 12);
  all.addSector(360, 360, 10, 400, 0);
  CHECK(all.markedTiles() == 144);
}

void testReleaseNotes() {
  namespace rn = core::release_notes;
  const std::string md =
      "# Changelog\n\nIntro text.\n\n"
      "## [v1.21.0] - 2026-11-01\n\n### Added\n"
      "- **What's new screen** after an update (About \xE2\x86\x92 What's new). It shows the\n"
      "  notes once. More text here.\n"
      "- Plain bullet with `code` and a [link](https://x.y) (and a. dot) that ends. Second.\n\n"
      "## [v1.20.0] - 2026-10-31\n\n### Changed\n- **Faster drawing.** Only what changed is redrawn. Details.\n\n"
      "## [v1.19.0] - 2026-10-31\n\n- **Silenced aircraft**, the opposite of favorites: a mute button.\n"
      "- **Snappier:**\n  - Map tiles wait while you touch.\n  - Less memory.\n";
  const std::vector<rn::Section> all = rn::parse(md);
  CHECK(all.size() == 3 && all[0].version == "v1.21.0" && all[0].date == "2026-11-01" && all[0].items.size() == 2);
  if (all.size() == 3 && all[0].items.size() == 2) {
    CHECK(all[0].items[0] == "What's new screen: after an update (About > What's new).");
    CHECK(all[0].items[1] == "Plain bullet with code and a link (and a. dot) that ends.");
    CHECK(all[1].items.size() == 1 && all[1].items[0] == "Faster drawing. Only what changed is redrawn.");
    CHECK(all[2].items[0] == "Silenced aircraft:, the opposite of favorites: a mute button." ||
          all[2].items[0] == "Silenced aircraft: the opposite of favorites: a mute button.");
  }
  auto versions = [](const std::vector<rn::Section>& v) {
    std::string s;
    for (const auto& x : v) s += x.version + " ";
    return s;
  };
  CHECK(versions(rn::newSince(all, "1.21.0", "1.19.0", 5)) == "v1.21.0 v1.20.0 ");
  CHECK(versions(rn::newSince(all, "1.21.0", "", 5)) == "v1.21.0 ");
  CHECK(versions(rn::newSince(all, "1.20.0", "1.18.0", 5)) == "v1.20.0 v1.19.0 ");
  CHECK(versions(rn::newSince(all, "1.21.0", "1.18.0", 2)) == "v1.21.0 v1.20.0 ");
  CHECK(all.size() == 3 && all[2].items.size() == 4 && all[2].items[1] == "Snappier:" &&
        all[2].items[2] == "Map tiles wait while you touch.");
  CHECK(rn::plain("a \xE2\x80\x93 b\xE2\x80\xA6 90\xC2\xB0 \xF0\x9F\x98\x80!") == "a - b... 90\xC2\xB0 !");
}

void testHalfTurn() {
  for (int w : {1, 2, 3, 7, 64, 720}) {
    for (int h : {1, 2, 5, 13}) {
      std::vector<uint16_t> px(static_cast<size_t>(w) * h + 1);
      for (size_t i = 0; i < px.size(); ++i) px[i] = static_cast<uint16_t>(i * 2654435761u >> 7);
      std::vector<uint16_t> want(static_cast<size_t>(w) * h);
      core::rotatePixels(px.data(), w, h, w, want.data(), 2);
      std::vector<uint16_t> aligned(px.begin(), px.end() - 1);
      core::rotateHalfTurnInPlace(aligned.data(), aligned.size());
      CHECK(aligned == want);
      // Not 4-byte aligned: the pixel-by-pixel path.
      std::vector<uint16_t> odd(px.size());
      std::copy(px.begin(), px.end() - 1, odd.begin() + 1);
      core::rotateHalfTurnInPlace(odd.data() + 1, want.size());
      CHECK(std::equal(want.begin(), want.end(), odd.begin() + 1));
    }
  }
}

// The packed airport table (scripts/build_airports.py): codes, positions,
// compressed names and runway ends stored relative to their airport.
void testAirportData() {
  CHECK(data::kAirportCount == 48105);
  for (size_t i = 1; i < data::kAirportCount; ++i) CHECK(data::kAirports[i - 1].lat_e7 <= data::kAirports[i].lat_e7);
  for (size_t i = 1; i < data::kRunwayCount; ++i) CHECK(data::kRunways[i - 1].airport_idx <= data::kRunways[i].airport_idx);
  auto find = [](const char* ident) -> size_t {
    for (size_t i = 0; i < data::kAirportCount; ++i) {
      if (std::strcmp(data::kAirports[i].ident, ident) == 0) return i;
    }
    return data::kAirportCount;
  };
  struct Want {
    const char* ident;
    const char* iata;
    const char* name;
    int32_t lat_e7, lon_e7;
    int cls;
  };
  for (const Want& w : {Want{"KLAX", "LAX", "Los Angeles International Airpor", 339425010, -1184079970, 0},
                        Want{"KRDM", "RDM", "Roberts Field", 442541010, -1211500020, 1},
                        Want{"S39", "PRZ", "Prineville Airport", 442869987, -1209039993, 2},
                        Want{"EGLL", "LHR", "London Heathrow Airport", 514707480, -4599090, 0}}) {
    const size_t i = find(w.ident);
    CHECK(i < data::kAirportCount);
    if (i >= data::kAirportCount) continue;
    const data::Airport& a = data::kAirports[i];
    CHECK(std::strcmp(data::iataCode(a).s, w.iata) == 0);
    CHECK(data::airportName(i) == w.name);
    CHECK(a.lat_e7 == w.lat_e7 && a.lon_e7 == w.lon_e7 && a.cls == w.cls);
    // Its runways start and end within a few km of it.
    int n = 0;
    for (size_t r = 0; r < data::kRunwayCount; ++r) {
      if (data::kRunways[r].airport_idx != i) continue;
      ++n;
      for (bool high : {false, true}) {
        CHECK(std::abs(data::runwayLatE7(data::kRunways[r], high) - a.lat_e7) < 500000);
        CHECK(std::abs(data::runwayLonE7(data::kRunways[r], high) - a.lon_e7) < 700000);
      }
    }
    CHECK(n >= 1);
  }
  // Every name unpacks (first and last of every block, and the very last one).
  for (size_t i = 0; i < data::kAirportCount; i += data::kNameBlockSize - 1) CHECK(!data::airportName(i).empty());
  CHECK(!data::airportName(data::kAirportCount - 1).empty());
  CHECK(data::airportName(data::kAirportCount).empty());
  // An airport without an IATA code reads as "".
  size_t no_iata = 0;
  for (size_t i = 0; i < data::kAirportCount && no_iata == 0; ++i) {
    if (data::kAirports[i].iata[0] == '\0') no_iata = i;
  }
  CHECK(data::iataCode(data::kAirports[no_iata]).s[0] == '\0');
}

// The map overlay's cells (scripts/build_geo.py, core/geo_shapes).
void testGeoShapes() {
  using namespace core::geo;
  CHECK(cellOf(34.05, -118.25) == 24 * kCols + 12);  // Los Angeles
  CHECK(cellOf(-90, -180) == 0);
  CHECK(cellOf(90, 180) == (kRows - 1) * kCols);  // clamped / wrapped
  CHECK(cellOf(10, 181) == cellOf(10, -179));
  {
    const std::vector<int> c = cellsCovering(31, 36, -121, -116);  // 2 rows x 2 cols
    CHECK(c.size() == 4);
    const std::vector<int> wrap = cellsCovering(0, 4, 178, 182);  // across the date line
    CHECK(wrap.size() == 2 && wrap[0] == 18 * kCols + 71 && wrap[1] == 18 * kCols);
    CHECK(cellsCovering(-1, 1, -200, 200).size() == 2u * kCols);
  }
  // A hand-made cell: one coastline from the cell's corner, one Class C ring.
  {
    std::string b = "PRG5";
    auto varint = [&](uint64_t v) {
      while (v >= 0x80) { b.push_back(static_cast<char>((v & 0x7F) | 0x80)); v >>= 7; }
      b.push_back(static_cast<char>(v));
    };
    auto zz = [&](int64_t v) { varint(static_cast<uint64_t>((v << 1) ^ (v >> 63))); };
    b.push_back(2);  // coast
    varint(2);
    zz(100); zz(200);   // corner + (0.001, 0.002) deg
    zz(-50); zz(0);
    b.push_back(3);  // airspace
    b.push_back(1);  // class C
    varint(0); varint(48);
    varint(3);
    zz(1000); zz(1000); zz(10); zz(0); zz(0); zz(10);
    const int cell = cellOf(34.05, -118.25);  // south-west corner: 30 N, 120 W
    Shapes s;
    CHECK(parse(cell, reinterpret_cast<const uint8_t*>(b.data()), b.size(), &s));
    CHECK(s.lines.size() == 2);
    if (s.lines.size() == 2) {
      CHECK(s.lines[0].kind == Kind::Coast && s.lines[0].count == 2);
      CHECK(s.pts[0] == 300000000 + 20000 && s.pts[1] == -1200000000 + 10000);
      CHECK(s.pts[3] == -1200000000 + 5000);
      CHECK(s.lines[1].kind == Kind::Airspace && s.lines[1].cls == AirspaceClass::C);
      CHECK(s.lines[1].floor_100ft == 0 && s.lines[1].ceil_100ft == 48 && s.lines[1].count == 3);
      CHECK(s.lines[1].lat_min == 300000000 + 100000 && s.lines[1].lat_max == 300000000 + 101000);
    }
    // Damaged: cut short, or the wrong magic.
    for (size_t n = 4; n < b.size(); ++n) {
      Shapes t;
      const bool ok = parse(cell, reinterpret_cast<const uint8_t*>(b.data()), n, &t);
      // Valid cuts: the magic alone (an empty cell), or right after the first line.
      CHECK(!ok || (n == 4 && t.lines.empty()) || (n == 12 && t.lines.size() == 1));
    }
    std::string bad = b;
    bad[3] = '9';
    Shapes t;
    CHECK(!parse(cell, reinterpret_cast<const uint8_t*>(bad.data()), bad.size(), &t) && t.lines.empty());
  }
  // The real data: Los Angeles has a detailed file with coast and LAX's Class B,
  // and a coarse built-in version with the coast (and no airspace).
  {
    const int cell = cellOf(33.94, -118.40);
    CHECK((data::kGeoDetailCells[cell >> 3] >> (cell & 7)) & 1);
    CHECK(!((data::kGeoDetailCells[cellOf(-50, -130) >> 3] >> (cellOf(-50, -130) & 7)) & 1));  // empty ocean
    FILE* f = std::fopen((std::string(SIM_REPO_ROOT) + "/geo/v1/" + std::to_string(cell) + ".bin").c_str(), "rb");
    CHECK(f != nullptr);
    std::string file;
    if (f) {
      char buf[4096];
      size_t n;
      while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) file.append(buf, n);
      std::fclose(f);
    }
    Shapes d;
    CHECK(decode(cell, reinterpret_cast<const uint8_t*>(file.data()), file.size(), &d));
    int coast = 0, class_b = 0;
    bool lax = false;
    for (const Line& ln : d.lines) {
      coast += ln.kind == Kind::Coast;
      if (ln.kind == Kind::Airspace && ln.cls == AirspaceClass::B) {
        ++class_b;
        // LAX's Class B surface area surrounds the airport (33.94 N, 118.41 W).
        lax |= ln.floor_100ft == 0 && ln.lat_min < 339400000 && ln.lat_max > 339400000 &&
               ln.lon_min < -1184100000 && ln.lon_max > -1184100000;
      }
    }
    CHECK(coast > 0 && class_b > 5 && lax);
    Shapes w;
    const uint32_t a = data::kGeoWorldOffset[cell], z = data::kGeoWorldOffset[cell + 1];
    CHECK(z > a && decode(cell, data::kGeoWorld + a, z - a, &w));
    int w_coast = 0, w_air = 0;
    for (const Line& ln : w.lines) {
      w_coast += ln.kind == Kind::Coast;
      w_air += ln.kind == Kind::Airspace;
    }
    CHECK(w_coast > 0 && w_air == 0);
    CHECK(w.pts.size() < d.pts.size());
  }
}

int main() {
  testGeo();
  testViewport();
  testZoomButtons();
  testAdsbParse();
  testBackup();
  testJobQueue();
  testNetWatch();
  testGeocode();
  testHidden();
  testAircraftIcons();
  testSpriteRaster();
  testWav();
  testLogbook();
  testPlaces();
  testReplay();
  testAdsbStreaming();
  testRadarTracks();
  testMemHistory();
  testTraffic();
  testFavorites();
  testFilters();
  testInflate();
  testTrace();
  testRotation();
  testPng();
  testTiles();
  testJpeg();
  testMapRecolor();
  testClock();
  testRoute();
  testSettingsText();
  testUpdate();
  testMqtt();
  testLocalReceiver();
  testFailover();
  testNightWindow();
  testDayLog();
  testSounds();
  testSun();
  testDeflate();
  testPngEncode();
  testFirmwareCheck();
  testLookupCache();
  testWeb();
  testWatch();
  testSettingsJson();
  testDirtyTiles();
  testReleaseNotes();
  testHalfTurn();
  testAirportData();
  testGeoShapes();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
