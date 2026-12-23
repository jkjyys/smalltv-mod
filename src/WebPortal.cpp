#include "WebPortal.h"
#include "Platform.h"
#include <ArduinoJson.h>
#include <LittleFS.h>
#include "webui.h"
#include "Net.h"
#include "Gfx.h"
#include "OtaUpdate.h"
#include "CrashTrace.h"
#include "StockClient.h"
#include "UsageClient.h"
#include "WeatherClient.h"
#include "NotifyMode.h"
#include "Clock.h"
#include "WgClient.h"

// Defined in main.cpp — re-init every mode + force a repaint after a config change.
extern void appInvalidate();
extern const char* appResetReason();   // last reset reason (diagnostics)
extern void appApplyBrightness();   // main.cpp: re-resolve effective brightness now
extern uint32_t appStackMin();        // main.cpp: lowest free stack seen in any loop section
extern void appStackJson(JsonObject o);   // main.cpp: that low-water mark per section

static WebServerClass server(80);
static Settings*        S = nullptr;
static bool             g_reboot = false;
static uint32_t         g_rebootAt = 0;
static bool             g_selfUpdate = false;   // GitHub self-update requested
static bool             g_selfUpdateAuto = false;   // ...by the automatic checker, not the button
static bool             g_autoFirstAfterBoot = false; // ...and it's this boot's first check
static String           g_updateMsg;            // last self-update status/error
static uint32_t         g_lastAutoCheckMs = 0;   // millis() of the last periodic check
static bool             g_autoCheckedOnce = false;
// Wait a bit after boot before the first periodic check so it doesn't compete
// with the initial WiFi/data fetch for heap and airtime.
static const uint32_t   AUTO_UPDATE_FIRST_DELAY_MS = 5UL * 60UL * 1000UL;
// A due check waits this long for enough free heap before it goes ahead anyway
// (and so moves to a reboot, see webPortalLoop): the heap hovers around the
// check's floor, so a moment that fits usually comes by itself.
static const uint32_t   AUTO_UPDATE_HEAP_WAIT_MS = 10UL * 60UL * 1000UL;

static void scheduleReboot(uint32_t inMs) {
  g_reboot = true;
  g_rebootAt = millis() + inMs;
}

// ---- optional web UI password ---------------------------------------------
// Off by default. When on, every handler below starts with this line and every
// page and endpoint needs the credentials. Digest, not basic, so the password
// is never sent over a plain-HTTP LAN. Two deliberate exceptions:
//   - the captive-portal probes, which a phone fires before anyone can type a
//     password and which only ever redirect,
//   - /api/usage, the daemon's push endpoint, which has no way to carry
//     credentials and only writes the numbers on the screen.
// Returns true when the request may proceed; on false it has already answered.
static bool requireAuth() {
  if (!S->auth.enabled || !S->auth.pass.length()) return true;
  if (server.authenticate(S->auth.user.c_str(), S->auth.pass.c_str())) return true;
  server.requestAuthentication(HTTPAuthMethod::DIGEST_AUTH, AUTH_REALM,
                               "Authentication required");
  return false;
}

// ---------------------------------------------------------------------------
static void sendJson(JsonDocument& doc, int code = 200) {
  String out;
  serializeJson(doc, out);
  server.send(code, "application/json", out);
}

static void handleRoot() {
  if (!requireAuth()) return;
  server.sendHeader("Cache-Control", "no-cache");
  server.send_P(200, "text/html", WEBUI_HTML);
}

static void handleGetConfig() {
  if (!requireAuth()) return;
  JsonDocument doc;
  JsonObject root = doc.to<JsonObject>();
  settingsToJson(*S, root, /*includeSecrets=*/false);
  // Which features are compiled in (so a lean build hides the tabs it dropped).
  JsonObject feat = root["features"].to<JsonObject>();
  feat["ticker"] = (bool)WITH_TICKER;
  feat["usage"]  = (bool)WITH_USAGE;
  feat["radar"]  = (bool)WITH_RADAR;
  feat["weather"] = (bool)WITH_WEATHER;
  feat["clock"]   = (bool)WITH_CLOCK;
  // WireGuard is a per-chip decision rather than a per-feature one: it is
  // compiled only where the image has room for it (the ESP32-C2 build).
#if defined(SMALLTV_WIREGUARD)
  feat["wireguard"] = true;
#else
  feat["wireguard"] = false;
#endif
  // Which chip this build runs on (the UI warns about per-chip limitations).
#if defined(SMALLTV_ESP32C2)
  root["chip"] = "esp32c2";
#elif defined(SMALLTV_ESP32)
  root["chip"] = "esp32";
#else
  root["chip"] = "esp8266";
#endif
  sendJson(doc);
}

static void handleStatus() {
  if (!requireAuth()) return;
  JsonDocument doc;
  JsonObject o = doc.to<JsonObject>();
  o["fw"] = FW_NAME;
  o["version"] = FW_VERSION;
  o["repo"] = REPO_URL;
  if (g_updateMsg.length()) o["updateMsg"] = g_updateMsg;
  o["mode"] = (netMode() == NET_AP) ? "ap" : "sta";
  o["connected"] = netConnected();
  o["ssid"] = netSSID();
  o["ip"] = netIP();
  o["rssi"] = netRSSI();
  {   // WiFi link diagnostics (see Net.h): drops since boot, last reason, forced reconnects
    JsonObject lk = o["link"].to<JsonObject>();
    lk["disc"]   = netDisconnects();
    lk["reason"] = netLastDisconnectReason();
    uint32_t since = netMsSinceDisconnect();
    if (since != 0xFFFFFFFFUL) lk["sinceDisc"] = since / 1000;
    lk["forced"] = netForcedReconnects();
  }
  o["heap"] = ESP.getFreeHeap();
  o["maxblk"] = platformMaxFreeBlock();     // largest contiguous block (TLS handshake needs one)
  o["contstk"] = appStackMin();             // primary stack headroom (ESP8266), all-time low
  appStackJson(o["stk"].to<JsonObject>());  // ...and per loop section (main.cpp)
  crashTraceJson(o["crashes"].to<JsonArray>());   // last few crashes' details (CrashTrace.h)
  o["uptime"] = millis() / 1000;
  o["reset"] = appResetReason();
  o["synced"] = clockSynced();
  { String ts = clockTimeStr(); if (ts.length()) o["time"] = ts; }
  o["tz"]        = S->clock.tz;
  o["night"]     = clockNightActive();   // dimming now
  o["nightHeld"] = clockNightHeld();      // in the window but waiting for a fresh NTP sync
  o["clockFresh"] = clockTrusted();       // last NTP sync within the trust window
  wgStatusJson(o["wg"].to<JsonObject>()); // tunnel state (compiledIn=false where it isn't built)

#if WITH_TICKER
  JsonArray arr = o["tickers"].to<JsonArray>();
  for (uint8_t i = 0; i < stocksCount(); i++) {
    const StockData& d = stockAt(i);
    JsonObject t = arr.add<JsonObject>();
    t["symbol"] = d.symbol;
    t["valid"] = d.valid;
    t["error"] = d.error;
    if (d.error) t["retryIn"] = stockRetryInSec(i);   // seconds to the next attempt
    t["dbgLastHttpCode"] = d.dbgLastHttpCode;   // shown even on error — this IS the diagnostic for a fetch error
    if (d.valid) {
      t["price"] = d.price;
      if (d.extHours) t["extHours"] = d.extLabel;
      float chg, pct;
      bool onRange = false;
      if (stockDisplayChange(d, S->ticker, chg, pct, &onRange)) {
        t["changePct"] = pct;                       // as displayed on the device
        t["basis"] = onRange ? "range" : "day";     // which basis that was
      }
    }
  }
#endif

#if WITH_WEATHER
  {
    const WeatherNow& w = weatherCurrent();
    JsonObject wo = o["weather"].to<JsonObject>();
    wo["valid"] = w.valid;
    wo["error"] = w.error;
    wo["lastCode"] = w.lastCode;   // diagnostic: HTTP status, or a negative
                                   // code (-1000 heap gate, -900 http.begin
                                   // failed, -800 parsed-but-bad-JSON, other
                                   // negatives are HTTPClient's own error codes)
    if (w.lastCode == -800) { const String& pe = weatherLastParseErr(); if (pe.length()) wo["parseErr"] = pe; }
    if (w.valid) { wo["temp"] = w.temp; wo["hi"] = w.hi; wo["lo"] = w.lo; wo["humidity"] = w.humidity; }
  }
#endif
  sendJson(doc);
}

// Fingerprint of everything network-identity related: the WiFi list and the
// hostname. Changing any of it needs a reboot, because the connection and the
// mDNS registration are established once at boot.
static String netFingerprint(const Settings& s) {
  String f((int)s.wifiCount);
  for (uint8_t i = 0; i < s.wifiCount; i++) {
    f += '\n';
    f += s.wifi[i].ssid;
    f += '\x01';
    f += s.wifi[i].pass;
  }
  f += '\n';
  f += s.hostname;
  return f;
}

// Everything the tunnel is built from. A change here tears it down and brings
// it back up with the new settings; an unchanged save leaves a working tunnel
// alone.
static String wgFingerprint(const Settings& s) {
  String f(s.wg.enabled ? '1' : '0');
  f += s.wg.privateKey;    f += '\x01';
  f += s.wg.peerPublicKey; f += '\x01';
  f += s.wg.endpointHost;  f += '\x01';
  f += String(s.wg.endpointPort); f += '\x01';
  f += s.wg.address;       f += '\x01';
  f += s.wg.allowedIps;    f += '\x01';
  f += String(s.wg.keepalive);
  return f;
}

static void handlePostConfig() {
  if (!requireAuth()) return;
  if (!server.hasArg("plain")) { server.send(400, "text/plain", "no body"); return; }

  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain"))) {
    server.send(400, "text/plain", "bad json");
    return;
  }

  String oldNet = netFingerprint(*S);
  String oldWg = wgFingerprint(*S);

  settingsApplyJson(*S, doc.as<JsonObjectConst>());
  saveSettings(*S);

  // Live apply (no reboot needed for these)
  clockReapply(*S);         // re-arm SNTP iff the timezone changed
  appApplyBrightness();     // apply effective brightness (respects night/auto/manual)
  gfxApplyColors(*S);       // rotation, panel colour order/inversion, channel gain
  appInvalidate();          // re-init every mode + repaint (covers mode/URL/symbol changes)

  // Rebuild the tunnel when its settings changed. A save that changes nothing
  // still rebuilds while the tunnel is held after repeated crashes: that
  // re-save is the deliberate "I fixed it, try again".
  bool wgChanged = (wgFingerprint(*S) != oldWg) || wgHeld();
  bool wifiChanged = netFingerprint(*S) != oldNet;

  JsonDocument res;
  res["ok"] = true;
  res["reboot"] = wifiChanged;
  sendJson(res);

  // After the response, not before: a browser reaching the device *through* the
  // tunnel would otherwise lose the answer to the very save that rebuilt it.
  if (wgChanged) wgReapply(*S);

  if (wifiChanged) scheduleReboot(800);
}

static void handleScan() {
  if (!requireAuth()) return;
  int n = WiFi.scanNetworks();
  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  for (int i = 0; i < n && i < 25; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["ssid"] = WiFi.SSID(i);
    o["rssi"] = WiFi.RSSI(i);
    o["enc"] = !platformScanIsOpen(i);
  }
  WiFi.scanDelete();
  sendJson(doc);
}

static void handleReboot() {
  if (!requireAuth()) return;
  server.send(200, "application/json", "{\"ok\":true}");
  scheduleReboot(400);
}

static void handleFactory() {
  if (!requireAuth()) return;
  factoryReset(*S);
  saveSettings(*S);
  server.send(200, "application/json", "{\"ok\":true}");
  scheduleReboot(400);
}

// Full settings backup: stream the persisted config.json verbatim. It includes
// the WiFi passwords — same trust domain as typing them into this page.
static void handleExport() {
  if (!requireAuth()) return;
  File f = LittleFS.open("/config.json", "r");
  if (!f) { server.send(404, "text/plain", "no config saved yet"); return; }
  server.sendHeader("Content-Disposition", "attachment; filename=smalltv-config.json");
  server.streamFile(f, "application/json");
  f.close();
}

// Restore a backup: apply everything, persist, reboot (WiFi/hostname may change).
static void handleImport() {
  if (!requireAuth()) return;
  if (!server.hasArg("plain")) { server.send(400, "text/plain", "no body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain"))) {
    server.send(400, "text/plain", "bad json");
    return;
  }
  settingsApplyJson(*S, doc.as<JsonObjectConst>());
  saveSettings(*S);
  server.send(200, "application/json", "{\"ok\":true,\"reboot\":true}");
  scheduleReboot(800);
}

static void handleRefresh() {
  if (!requireAuth()) return;
#if WITH_TICKER
  stocksForceRefresh();
#endif
  server.send(200, "application/json", "{\"ok\":true}");
}

// Check the newest GitHub release against the running version.
static void handleCheckUpdate() {
  if (!requireAuth()) return;
  OtaLatest r = otaCheckLatest(*S);
  JsonDocument doc;
  JsonObject o = doc.to<JsonObject>();
  o["current"] = FW_VERSION;
  o["ok"] = r.ok;
  o["latest"] = r.tag;
  o["newer"] = r.newer;
  if (!r.ok) o["error"] = r.error;
#if defined(SMALLTV_ESP8266)
  if (r.lowHeap) o["bootCheck"] = true;   // "Update now" can still do it, at boot
#endif
  sendJson(doc);
}

// Trigger the self-update. The actual (blocking) download runs from the loop so
// this response returns first; on success the device reboots into the new image.
static void handleSelfUpdate() {
  if (!requireAuth()) return;
  g_selfUpdate = true;
  g_selfUpdateAuto = false;   // the button is never subject to the automatic loop guard
  g_updateMsg = "starting...";
  server.send(200, "application/json", "{\"ok\":true}");
}

// Push endpoint: the daemon POSTs the usage payload here when the device can't
// reach it (Wi-Fi client isolation). Body is the {s,sr,w,wr,st,ok} contract.
static void handleUsagePush() {
  if (!server.hasArg("plain")) { server.send(400, "text/plain", "no body"); return; }
#if WITH_USAGE
  bool ok = usageApply(server.arg("plain"));
#else
  bool ok = false;
#endif
  server.send(ok ? 200 : 400, "application/json",
              ok ? "{\"ok\":true}" : "{\"ok\":false}");
}

// Attention overlay: {"state":"done"|"waiting","ttl":<seconds>,"label":"<text>"}.
// Never persisted. Behind the password like the rest of the API: unlike the
// daemon's usage push, whatever fires these is a script of your own and can
// send credentials, and taking over the whole screen is not something to leave
// open on a device you deliberately locked.
static void handleNotify() {
  if (!requireAuth()) return;
  if (!server.hasArg("plain")) { server.send(400, "text/plain", "no body"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain"))) {
    server.send(400, "text/plain", "bad json");
    return;
  }
  const char* state = doc["state"] | "";
  const char* label = doc["label"] | "";
  uint32_t    ttl   = doc["ttl"] | (uint32_t)NOTIFY_TTL_DEFAULT_SEC;
  bool ok = g_notifyMode.request(state, ttl, label);
  server.send(ok ? 200 : 400, "application/json",
              ok ? "{\"ok\":true}" : "{\"ok\":false}");
}

// ---- OTA ------------------------------------------------------------------
static void handleUpdateDone() {
  if (!requireAuth()) return;
  bool ok = !Update.hasError();
  server.sendHeader("Connection", "close");
  server.send(ok ? 200 : 500, "text/plain", ok ? "OK" : platformUpdateError().c_str());
  if (ok) scheduleReboot(1200);
}

// The upload callback runs while the body streams in, ahead of
// handleUpdateDone, so the password has to be checked here too: guarding only
// the final handler would let an unauthenticated POST write a whole image to
// flash and merely lose the 200 at the end.
static void handleUpdateUpload() {
  HTTPUpload& up = server.upload();
  if (S->auth.enabled && S->auth.pass.length() &&
      !server.authenticate(S->auth.user.c_str(), S->auth.pass.c_str())) {
    if (up.status != UPLOAD_FILE_START) Update.end();
    return;
  }
  if (up.status == UPLOAD_FILE_START) {
#if defined(SMALLTV_ESP8266)
    WiFiUDP::stopAll();   // free UDP sockets so the OTA has max contiguous flash/heap
#endif
    uint32_t maxSpace = (ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000;
    if (!Update.begin(maxSpace)) Update.printError(Serial);
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (Update.write(up.buf, up.currentSize) != up.currentSize) Update.printError(Serial);
  } else if (up.status == UPLOAD_FILE_END) {
    if (!Update.end(true)) Update.printError(Serial);
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.end();
  }
  yield();
}

// ---- captive portal -------------------------------------------------------
static void handleNotFound() {
  if (netMode() == NET_AP) {
    // Redirect everything to the config page so the captive portal pops.
    server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString(), true);
    server.send(302, "text/plain", "");
  } else {
    server.send(404, "text/plain", "Not found");
  }
}

// ---------------------------------------------------------------------------
void webPortalBegin(Settings& settings) {
  S = &settings;

  // If the last boot ran a queued GitHub update and failed, surface why
  // (success reboots into the new image before we ever get here).
  g_updateMsg = otaTakeBootResult();

  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/config", HTTP_GET, handleGetConfig);
  server.on("/api/config", HTTP_POST, handlePostConfig);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/scan", HTTP_GET, handleScan);
  server.on("/api/reboot", HTTP_POST, handleReboot);
  server.on("/api/factory", HTTP_POST, handleFactory);
  server.on("/api/refresh", HTTP_POST, handleRefresh);
  server.on("/api/export", HTTP_GET, handleExport);
  server.on("/api/import", HTTP_POST, handleImport);
  server.on("/api/checkupdate", HTTP_GET, handleCheckUpdate);
  server.on("/api/selfupdate", HTTP_POST, handleSelfUpdate);
  server.on("/api/usage", HTTP_POST, handleUsagePush);   // daemon pushes usage here
  server.on("/api/notify", HTTP_POST, handleNotify);     // full-screen attention overlay
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);

  // Common captive-portal probe endpoints
  server.on("/generate_204", handleNotFound);
  server.on("/gen_204", handleNotFound);
  server.on("/hotspot-detect.html", handleNotFound);
  server.on("/connecttest.txt", handleNotFound);
  server.onNotFound(handleNotFound);

  server.begin();
}

void webPortalLoop() {
  server.handleClient();

  // Periodic auto-update: arms the same flag the "Update now" button sets, so
  // it reuses that exact check-then-install flow below (and its ESP8266
  // boot-queue / ESP32 in-place split) with no separate code path of its own.
  if (S->autoUpdateEnabled && !g_selfUpdate) {
    const uint32_t nowMs = millis();
    const bool     first = !g_autoCheckedOnce;
    const uint32_t since = first ? nowMs : nowMs - g_lastAutoCheckMs;
    const uint32_t due   = first ? AUTO_UPDATE_FIRST_DELAY_MS
                                 : (uint32_t)S->autoUpdateHours * 3600UL * 1000UL;
    if (since >= due && (otaCheckHeapReady() || since - due >= AUTO_UPDATE_HEAP_WAIT_MS)) {
      g_autoCheckedOnce = true;
      g_lastAutoCheckMs = nowMs;
      g_selfUpdate = true;
      g_selfUpdateAuto = true;
      g_autoFirstAfterBoot = first;
    }
  }

  // Run the GitHub self-update outside the request handler so the browser gets its
  // response first.
  if (g_selfUpdate) {
    g_selfUpdate = false;
    const bool isAuto = g_selfUpdateAuto;
    g_selfUpdateAuto = false;
#if defined(SMALLTV_ESP8266)
    // RAM-tight chip: verify there is something to install, then queue the
    // download for the next boot (otaBootUpdate in setup(), ~45 KB free) and
    // reboot. A failure there lands back in g_updateMsg via otaTakeBootResult.
    OtaLatest r = otaCheckLatest(*S);
    if (r.lowHeap && isAuto && g_autoFirstAfterBoot) {
      // Never reboot for heap from this slot: it fires minutes into every boot,
      // so a device that stays low would reboot every few minutes, forever. The
      // regular every-N-hours check below may, at most once per interval. Keep
      // whatever the boot-time attempt reported.
      if (!g_updateMsg.length()) g_updateMsg = "check failed: " + r.error;
    }
    else if (r.lowHeap) {
      // Not enough heap to ask GitHub while everything is running. The boot-time
      // updater asks again itself, with ~45 KB free, and installs only if the
      // release is newer, so hand it the whole job.
      if (otaRequestBootUpdate("check")) {
        g_updateMsg = "updating...";
        scheduleReboot(400);
      } else {
        g_updateMsg = F("could not queue update (storage error)");
      }
    }
    else if (!r.ok)    g_updateMsg = "check failed: " + r.error;
    else if (!r.newer) g_updateMsg = "already up to date (" FW_VERSION ")";
    else if (isAuto && g_autoFirstAfterBoot && !otaAutoAttemptAllowed(r.tag)) {
      // Loop guard (see OtaUpdate.h): this release already failed to install
      // OTA_AUTO_MAX_TRIES times from this same first-check-after-boot slot.
      // Don't reboot into it again; keep the last attempt's reason visible.
      String note = "automatic install of " + r.tag + " paused after " +
                    String(OTA_AUTO_MAX_TRIES) + " failed tries (Update now retries it)";
      if (g_updateMsg.length()) g_updateMsg += " | ";
      g_updateMsg += note;
    }
    else {
      if (isAuto) otaNoteAutoAttempt(r.tag);   // counted before the reboot, so a crash counts too
      if (otaRequestBootUpdate(r.tag.c_str())) {
        g_updateMsg = "updating...";
        scheduleReboot(400);
      } else {
        g_updateMsg = F("could not queue update (storage error)");
      }
    }
#else
    (void)isAuto;
    // ESP32 targets: mbedTLS has the RAM to download in place; blocks while it
    // runs and reboots into the new image on success.
    String err = otaUpdateFromGitHub(*S);
    g_updateMsg = err.length() ? err : "updating...";
#endif
  }
}

bool webPortalRebootDue() {
  return g_reboot && (int32_t)(millis() - g_rebootAt) >= 0;
}