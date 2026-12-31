// Sports ticker for the Adafruit MatrixPortal S3. The drawing, settings, feeds and web API come from ../../core, the same code the
// emulator runs. This file is the hardware side: WiFi, storage, the web server, buttons, music, and updates.
#include "../../core/fetch.h"
#include "net.h"
#include "panel.h"
#include "setup_page.h"
#include "web_page.h"
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <FS.h>
#include <LittleFS.h>
#include <Network.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <dirent.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_ota_ops.h>
#include <esp_sntp.h>
#include <mbedtls/platform.h>
#include <sys/stat.h>
#include <unistd.h>

__attribute__((used)) static const char updateMark[] = UPDATE_MARK " " VERSION;
#ifndef NO_BOOTLOADER_UNDO
extern "C" bool verifyRollbackLater() { return true; }   // an update is only kept once it has run well for a while (see healthy())
#endif

static Ticker *appMade = nullptr;
#define app (*appMade)
static std::mutex mu;          // guards app
static std::mutex download;    // one download at a time: a secure connection needs a lot of memory
static Panel panel; static Preferences prefs; static DNSServer dns; static WiFiUDP udp;
static uint32_t ms() { return millis() | 1; }
static void say(const std::string &t) { Serial.println(t.c_str()); }
static Fetcher<Web> *fetcher = nullptr;

static const char *DISK = "/disk";
static std::string file(const std::string &n) { return std::string(DISK) + "/" + n; }
static std::string clipFile(const std::string &id) { return file("clips/" + id + ".lmc"); }

enum Phase { STARTING, SETUP, RUNNING }; static volatile Phase phase = STARTING;
static volatile uint32_t saveAt = 0, restartAt = 0, ipUntil = 0; static volatile int updating = -1;   // updating: percent, or -1
static std::string apName, apPass, joinState = "", joinSsid, joinPass; static volatile bool joinNow = false; static bool fixedFailed = false; static uint32_t healthySince = 0;

// ---- storage --------------------------------------------------------------
struct DiskClips : ClipStore {
  FILE *f = nullptr;
  bool open(const std::string &id) override { shut(); f = fopen(clipFile(id).c_str(), "rb"); return f; }
  size_t read(uint8_t *to, size_t n) override { return f ? fread(to, 1, n, f) : 0; }
  void shut() { if (f) fclose(f); f = nullptr; }
} clipDisk;

static void applyZone() { for (auto &z : ZONES) if (app.set.zone == z.id) { setenv("TZ", z.posix, 1); tzset(); } }
static void loadSettings() {
  for (const char *n : {"settings.json", "settings.new"}) {   // a copy that was cut off by a power loss is skipped
    FILE *f = fopen(file(n).c_str(), "rb"); if (!f) continue;
    std::string s; char b[512]; size_t k; while ((k = fread(b, 1, sizeof b, f)) > 0) s.append(b, k);
    fclose(f); JsonDocument d; if (!deserializeJson(d, s) && d.is<JsonObject>()) { app.set.load(d.as<JsonObjectConst>()); return; }
  }
  app.set.brightness = 40;   // gentle on a first power supply
}
static void saveSettings() {   // call with mu held
  JsonDocument d; app.set.toJson(d.to<JsonObject>(), true); std::string s; serializeJson(d, s); saveAt = 0;
  FILE *f = fopen(file("settings.new").c_str(), "wb"); if (!f) { say("Settings could not be saved"); return; }
  bool ok = fwrite(s.data(), 1, s.size(), f) == s.size(); ok = !fclose(f) && ok; if (ok) rename(file("settings.new").c_str(), file("settings.json").c_str()); else say("Settings could not be saved");
}
static void restartSoon(uint32_t wait = 1200) { restartAt = (millis() + wait) | 1; }
static void loadClips() {
  app.player.store = &clipDisk; mkdir(file("clips").c_str(), 0777); unlink(file("upload").c_str()); DIR *d = opendir(file("clips").c_str()); if (!d) return;
  while (dirent *e = readdir(d)) {
    std::string n = e->d_name; if (n.size() < 5 || n.substr(n.size() - 4) != ".lmc") continue;
    ClipInfo c; uint8_t h[CLIP_HEADER]; struct stat st; FILE *f = fopen(file("clips/" + n).c_str(), "rb"); if (!f) continue;
    if (fread(h, 1, sizeof h, f) == sizeof h && clipHeader(h, sizeof h, c) && !stat(file("clips/" + n).c_str(), &st)) { c.id = n.substr(0, n.size() - 4); c.bytes = size_t(st.st_size); app.clips.push_back(c); }
    fclose(f);
  }
  closedir(d); std::sort(app.clips.begin(), app.clips.end(), [](const ClipInfo &a, const ClipInfo &b) { return a.id < b.id; });
}
static void dropClip(const std::string &id) {   // with mu held
  for (size_t i = 0; i < app.clips.size(); i++) if (app.clips[i].id == id) { if (app.player.id == id) { app.player.ok = false; clipDisk.shut(); } unlink(clipFile(id).c_str()); app.clips.erase(app.clips.begin() + long(i)); return; }
}

// ---- web server -----------------------------------------------------------
static esp_err_t reply(httpd_req_t *r, const char *status, const char *type, const char *body, size_t n) {
  char wants[16] = ""; httpd_req_get_hdr_value_str(r, "Connection", wants, sizeof wants); bool shut = !strcasecmp(wants, "close");   // Now Playing Recorder reads until the connection closes, and this server doesn't close it by itself
  httpd_resp_set_status(r, status); httpd_resp_set_type(r, type); httpd_resp_set_hdr(r, "Cache-Control", "no-store"); if (shut) httpd_resp_set_hdr(r, "Connection", "close");
  esp_err_t e = httpd_resp_send(r, body, ssize_t(n)); if (shut && e == ESP_OK) httpd_sess_trigger_close(r->handle, httpd_req_to_sockfd(r)); return e;
}
static esp_err_t json(httpd_req_t *r, const std::string &s) { return reply(r, "200 OK", "application/json", s.data(), s.size()); }
static esp_err_t bad(httpd_req_t *r, const char *status, const std::string &why) {
  char skip[512]; while (httpd_req_recv(r, skip, sizeof skip) > 0) {}   // take in the rest of an upload, or the browser may never see the reason
  std::string s = "{\"error\":\"" + why + "\"}"; return reply(r, status, "application/json", s.data(), s.size());
}
static std::string address() { return WiFi.localIP().toString().c_str(); }
static std::string stateJson() {   // with mu held
  JsonDocument d; fillState(d, app, "Ticker", ms(), time(nullptr));
  JsonObject n = d["net"].to<JsonObject>(); n["ip"] = address(); n["port"] = 80; n["lan"] = true; n["emulator"] = false; n["ssid"] = WiFi.SSID().c_str(); n["rssi"] = WiFi.RSSI(); n["fixedFailed"] = fixedFailed;
  JsonObject b = d["board"].to<JsonObject>(); b["version"] = VERSION; b["slot"] = esp_ota_get_running_partition()->label; b["uptime"] = millis() / 1000; b["memory"] = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024; b["lowest"] = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024; b["largest"] = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024; b["external"] = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024; b["shades"] = 1 << panel.depth; b["restarting"] = restartAt != 0;
  std::string s; serializeJson(d, s); return s;
}
static bool has(httpd_req_t *r, const char *type) { char t[64] = ""; httpd_req_get_hdr_value_str(r, "Content-Type", t, sizeof t); return !strncmp(t, type, strlen(type)); }
// Reads the body in pieces. False if the sender went away.
template <class F> static bool receive(httpd_req_t *r, F each) {
  std::unique_ptr<char[]> b(new char[4096]); size_t left = r->content_len; int stalls = 0;
  while (left) { int n = httpd_req_recv(r, b.get(), std::min<size_t>(left, 4096)); if (n == HTTPD_SOCK_ERR_TIMEOUT && ++stalls < 4) continue; if (n <= 0) return false; stalls = 0; if (!each(reinterpret_cast<uint8_t *>(b.get()), size_t(n))) return false; left -= size_t(n); }
  return true;
}

static esp_err_t teams(httpd_req_t *r, int lg) {
  if (lg < 0) return bad(r, "404 Not Found", "Unknown league");
  std::string s = "["; bool ok; { std::lock_guard<std::mutex> one(download); Web c(fetcher->espn + LEAGUES[lg].path + "/teams?limit=1000", true);
    ok = readTeams(c, [&](const char *id, const char *name) { JsonDocument o; o["id"] = id; o["name"] = name; std::string t; serializeJson(o, t); if (s.size() > 1) s += ","; s += t; }); ok = c.close() && ok; }
  return ok ? json(r, s + "]") : bad(r, "502 Bad Gateway", "Could not load teams from ESPN");
}
static esp_err_t setupGet(httpd_req_t *r, const std::string &path) {
  if (path == "/scan") {
    int n = WiFi.scanNetworks(); JsonDocument d; JsonArray a = d.to<JsonArray>(); std::vector<std::string> seen;
    for (int i = 0; i < n; i++) { std::string s = WiFi.SSID(i).c_str(); if (s.empty() || std::find(seen.begin(), seen.end(), s) != seen.end()) continue; seen.push_back(s); a.add(s); }
    WiFi.scanDelete(); std::string s; serializeJson(d, s); return json(r, s);
  }
  if (path == "/wifi") { JsonDocument d; std::lock_guard<std::mutex> l(mu); d["state"] = joinState; d["ip"] = address(); d["name"] = app.set.net.name; std::string s; serializeJson(d, s); return json(r, s); }
  if (path == "/") return reply(r, "200 OK", "text/html; charset=utf-8", SETUP_PAGE, sizeof SETUP_PAGE - 1);
  httpd_resp_set_hdr(r, "Location", "http://192.168.4.1/"); return reply(r, "302 Found", "text/plain", "", 0);   // phones check a known page, and open this one instead
}
static esp_err_t onGet(httpd_req_t *r) {
  std::string path = r->uri; if (phase == SETUP) return setupGet(r, path.substr(0, path.find('?')));
  if (path == "/" || path == "/index.html") { httpd_resp_set_hdr(r, "Content-Encoding", "gzip"); return reply(r, "200 OK", "text/html; charset=utf-8", reinterpret_cast<const char *>(WEB_PAGE), sizeof WEB_PAGE); }
  if (path == "/api/frame") { std::string s; { std::lock_guard<std::mutex> l(mu); s = frameData(app); } return reply(r, "200 OK", "application/octet-stream", s.data(), s.size()); }
  if (path == "/api/state") { std::string s; { std::lock_guard<std::mutex> l(mu); s = stateJson(); } return json(r, s); }
  if (path.rfind("/api/teams?league=", 0) == 0) return teams(r, leagueIndex(path.substr(18)));
  return bad(r, "404 Not Found", "Not found");
}

static esp_err_t takeClip(httpd_req_t *r) {
  if (r->content_len > CLIP_SPACE) return bad(r, "413 Content Too Large", "Too large");
  bool full; { std::lock_guard<std::mutex> l(mu); size_t used = r->content_len; for (auto &c : app.clips) used += c.bytes; full = used > CLIP_SPACE; }
  if (full) return bad(r, "400 Bad Request", "Not enough room. Delete a clip, or make this one shorter");
  std::string tmp = file("upload"); FILE *f = fopen(tmp.c_str(), "wb"); if (!f) return bad(r, "500 Internal Server Error", "Could not save the clip");
  ClipCheck k; bool wrote = true, all = receive(r, [&](const uint8_t *d, size_t n) { k.add(d, n); wrote = fwrite(d, 1, n, f) == n; return wrote && !k.bad; }); wrote = !fclose(f) && wrote;
  const char *err = !wrote ? "Could not save the clip" : k.bad ? "That clip file is damaged" : !all ? "The upload was cut off" : !k.done() ? "That clip file is damaged" : nullptr;
  std::lock_guard<std::mutex> l(mu); for (auto &o : app.clips) if (!err && o.id == k.info.id) err = "That clip is already here";
  if (!err && rename(tmp.c_str(), clipFile(k.info.id).c_str())) err = "Could not save the clip";
  if (err) { unlink(tmp.c_str()); return bad(r, "400 Bad Request", err); }
  app.clips.push_back(k.info); return json(r, stateJson());
}

// Installs new firmware into the unused half of the program storage, then restarts into it.
static esp_err_t takeUpdate(httpd_req_t *r) {
  const esp_partition_t *to = esp_ota_get_next_update_partition(nullptr), *from = esp_ota_get_running_partition(); size_t total = r->content_len, got = 0, mark = 0; esp_ota_handle_t h = 0;
  if (!to || total < 200000 || total > to->size) return bad(r, "400 Bad Request", "That is not a ticker update file");
  const char *err = nullptr; bool found = false; const size_t M = sizeof UPDATE_MARK - 1; updating = 0; std::lock_guard<std::mutex> quiet(download);
  bool all = receive(r, [&](const uint8_t *d, size_t n) {
    if (!got) {
      if (n >= 4 && !memcmp(d, "UF2\n", 4)) { err = "That is the USB install file. Choose the one ending in update.bin"; return false; }
      if (d[0] != 0xE9) { err = "That is not a ticker update file"; return false; }
      if (esp_ota_begin(to, OTA_WITH_SEQUENTIAL_WRITES, &h) != ESP_OK) { err = "The update could not start"; return false; }
    }
    for (size_t i = 0; i < n && !found; i++) { mark = d[i] == uint8_t(UPDATE_MARK[mark]) ? mark + 1 : d[i] == uint8_t(UPDATE_MARK[0]); found = mark == M; }
    if (esp_ota_write(h, d, n) != ESP_OK) { err = "The update could not be saved"; return false; }
    got += n; updating = int(got * 100 / total); return true;
  });
  if (!err && !all) err = "The upload was cut off";
  if (!err && !found) err = "That firmware is for something else";
  if (err) { if (h) esp_ota_abort(h); }
  else if (esp_ota_end(h) != ESP_OK) err = "That update file is damaged";
  else if (prefs.putUInt("prev", from->address), prefs.putUInt("tries", 0), esp_ota_set_boot_partition(to) != ESP_OK) err = "The update could not be switched on";
  if (err) { prefs.remove("prev"); updating = -1; return bad(r, "400 Bad Request", err); }
  say("Update installed"); { std::lock_guard<std::mutex> l(mu); if (saveAt) saveSettings(); } restartSoon(); return json(r, "{\"restarting\":true}");
}

static esp_err_t onPost(httpd_req_t *r) {
  std::string path = r->uri; bool raw = has(r, "application/octet-stream");
  if (phase == RUNNING && raw && path == "/api/clips") return takeClip(r);
  if (phase == RUNNING && raw && path == "/api/update") return takeUpdate(r);
  if (r->content_len > 16384) return bad(r, "413 Content Too Large", "Too large");
  bool art = raw && path.rfind("/api/art?id=", 0) == 0;
  if (!art && !has(r, "application/json")) return bad(r, "415 Unsupported Media Type", "Send application/json");   // also stops other websites from posting here
  std::string body; if (!receive(r, [&](const uint8_t *d, size_t n) { body.append(reinterpret_cast<const char *>(d), n); return true; })) return ESP_FAIL;
  if (art) { std::lock_guard<std::mutex> l(mu); return app.music.artwork(path.substr(12), body) ? json(r, "{}") : bad(r, "400 Bad Request", "Expected 64x64 RGB for the current track"); }
  JsonDocument d; if (deserializeJson(d, body) || !d.is<JsonObject>()) return bad(r, "400 Bad Request", "Invalid JSON");
  if (phase == SETUP) {
    if (path != "/wifi") return bad(r, "404 Not Found", "Not found");
    std::string s = d["ssid"] | "", p = d["pass"] | ""; if (s.empty() || s.size() > 32 || p.size() > 63) return bad(r, "400 Bad Request", "Choose a network");
    { std::lock_guard<std::mutex> l(mu); joinSsid = s; joinPass = p; joinState = "trying"; } joinNow = true; return json(r, "{}");
  }
  std::lock_guard<std::mutex> l(mu);
  if (path == "/api/nowplaying") return json(r, app.music.track(d.as<JsonObjectConst>(), ms()) ? "{\"wantArt\":true}" : "{\"wantArt\":false}");
  if (path == "/api/settings") {
    Settings was = app.set; const char *why = applySettings(app, d.as<JsonObjectConst>(), ms()); if (why) return bad(r, "400 Bad Request", why);
    applyZone(); saveAt = (millis() + 3000) | 1;   // wait for a slider to settle: storage wears out
    const NetSettings &a = was.net, &b = app.set.net; bool net = a.name != b.name || a.dhcp != b.dhcp || (!b.dhcp && (a.ip != b.ip || a.mask != b.mask || a.gateway != b.gateway || a.dns != b.dns));
    bool wiring = !(was.hw == app.set.hw) || (was.panel != app.set.panel && !(Panel::pair(was.panel) && Panel::pair(app.set.panel)));
    if (net || wiring) { saveSettings(); restartSoon(); }
    return json(r, stateJson());
  }
  if (path == "/api/action") {
    std::string a = d["do"] | ""; if (applyAction(app, a, ms())) {} else if (a == "deleteClip") dropClip(d["id"] | ""); else if (a == "restart") { if (saveAt) saveSettings(); restartSoon(); } else if (a == "forgetWifi") { prefs.remove("ssid"); prefs.remove("pass"); if (saveAt) saveSettings(); restartSoon(); }
    return json(r, stateJson());
  }
  return bad(r, "404 Not Found", "Not found");
}
static void startServer() {
  httpd_handle_t h = nullptr; httpd_config_t c = HTTPD_DEFAULT_CONFIG(); c.stack_size = 14000; c.uri_match_fn = httpd_uri_match_wildcard; c.lru_purge_enable = true; c.max_open_sockets = 8; c.recv_wait_timeout = 8; c.send_wait_timeout = 8; c.core_id = 0;
  if (httpd_start(&h, &c) != ESP_OK) { say("The web server could not start"); return; }
  httpd_uri_t g = {}; g.uri = "/*"; g.method = HTTP_GET; g.handler = onGet; httpd_register_uri_handler(h, &g); g.method = HTTP_POST; g.handler = onPost; httpd_register_uri_handler(h, &g);
}

// ---- network --------------------------------------------------------------
#ifdef EMULATED
void emulatedNetwork(); bool emulatedUp();
#endif
static bool online() {
#ifdef EMULATED
  return emulatedUp();
#else
  return WiFi.status() == WL_CONNECTED;
#endif
}
static bool join(const std::string &ssid, const std::string &pass, uint32_t wait) {
  WiFi.begin(ssid.c_str(), pass.empty() ? nullptr : pass.c_str()); uint32_t t = millis(); while (millis() - t < wait) { if (WiFi.status() == WL_CONNECTED) return true; delay(100); } return false;
}
static void runSetup() {   // the ticker's own network, with a password shown on the panel. Ends in a restart
  uint8_t m[6]; WiFi.macAddress(m); char n[20]; snprintf(n, sizeof n, "Ticker-%02X%02X", m[4], m[5]); char p[12]; snprintf(p, sizeof p, "%08lu", (unsigned long)(esp_random() % 100000000));
  { std::lock_guard<std::mutex> l(mu); apName = n; apPass = p; } say(std::string("Setup: join WiFi network ") + n + ", password " + p + ", then open http://192.168.4.1");
  WiFi.mode(WIFI_AP_STA); WiFi.softAP(n, p); delay(200); dns.start(53, "*", WiFi.softAPIP()); phase = SETUP; startServer(); std::string ssid = prefs.getString("ssid", "").c_str(); uint32_t retry = millis();
  for (;;) {
    delay(50); dns.processNextRequest();
    if (joinNow) {
      joinNow = false; std::string s, w; { std::lock_guard<std::mutex> l(mu); s = joinSsid; w = joinPass; } bool ok = join(s, w, 20000); { std::lock_guard<std::mutex> l(mu); joinState = ok ? "ok" : "failed"; }
      if (ok) { prefs.putString("ssid", s.c_str()); prefs.putString("pass", w.c_str()); uint32_t t = millis(); while (millis() - t < 15000) { dns.processNextRequest(); delay(20); } ESP.restart(); }
      WiFi.disconnect(); retry = millis();
    }
    if (!ssid.empty() && millis() - retry > 60000) {   // the saved network may be back, for example after a power cut
      if (!WiFi.softAPgetStationNum() && join(ssid, prefs.getString("pass", "").c_str(), 12000)) ESP.restart(); else WiFi.disconnect();
      retry = millis();
    }
  }
}
static void networkTask(void *) {
#ifdef EMULATED
  emulatedNetwork(); while (!online()) delay(100);
#else
  WiFi.persistent(false); WiFi.setAutoReconnect(true); NetSettings n; { std::lock_guard<std::mutex> l(mu); n = app.set.net; } WiFi.setHostname(n.name.c_str());
  std::string ssid = prefs.getString("ssid", "").c_str(), pass = prefs.getString("pass", "").c_str(); if (ssid.empty()) runSetup();
  WiFi.mode(WIFI_STA); WiFi.setSleep(false); auto ip = [](const std::string &s) { IPAddress a; a.fromString(s.c_str()); return a; };
  if (!n.dhcp) WiFi.config(ip(n.ip), ip(n.gateway), ip(n.mask), ip(n.dns.empty() ? n.gateway : n.dns));
  if (!join(ssid, pass, 120000)) runSetup();
  if (!n.dhcp) {   // a fixed address that gets nowhere would make the ticker unreachable, so go back to an automatic one
    IPAddress a; bool ok = false; for (int i = 0; i < 4 && !ok; i++) { ok = WiFi.hostByName("pool.ntp.org", a) == 1; if (!ok) delay(2000); }
    if (!ok) { say("The fixed IP address did not work. Using DHCP"); fixedFailed = true; WiFi.disconnect(); WiFi.config(IPAddress(), IPAddress(), IPAddress()); if (!join(ssid, pass, 60000)) runSetup(); }
  }
  if (MDNS.begin(n.name.c_str())) MDNS.addService("http", "tcp", 80);
  say("Connected: http://" + n.name + ".local or http://" + address());
#endif
  { std::lock_guard<std::mutex> l(mu); applyZone(); } esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL); esp_sntp_setservername(0, "pool.ntp.org"); esp_sntp_init();
#ifdef CRASH_TEST
  say("Crashing on purpose"); abort();
#endif
  startServer(); udp.begin(80); ipUntil = millis() + 8000; phase = RUNNING; healthySince = millis();
  while (time(nullptr) < 1700000000) delay(200);   // secure connections and game times both need the right date
  for (;;) {
    bool did = false; if (online() && updating < 0 && !restartAt) { std::lock_guard<std::mutex> one(download); did = fetcher->step(); }
    delay(did ? 20 : 200);
  }
}

// ---- panel, buttons, upkeep -----------------------------------------------
static void notice() {   // messages that replace the picture; with mu held
  Canvas &c = app.c; c.clear(); const RGB W{255, 255, 255}, A{255, 176, 0}, G{120, 120, 120}; int H = c.H, y = H == 32 ? 1 : H / 2 - 28, gap = H == 32 ? 6 : 9;
  auto line = [&](const std::string &s, RGB k) { app.centre3(y, s, k); y += gap; };
  if (updating >= 0) { y = H / 2 - 9; line("UPDATING", A); line("KEEP POWER ON", G); c.rect(4, y, c.W - 8, 3, {45, 45, 45}); c.rect(4, y, (c.W - 8) * updating / 100, 3, {40, 220, 90}); return; }
  if (phase == SETUP) {
    if (joinState == "ok") { y = H / 2 - 9; line("CONNECTED", {40, 220, 90}); line(address(), W); return; }
    if (H != 32) line("1 JOIN WIFI", G); line(apName, W); line("PASSWORD", G); line(apPass, W); if (H != 32) y += 4;
    line(H == 32 ? "THEN OPEN" : "2 OPEN", G); line("192.168.4.1", W); return;
  }
  if (phase == STARTING) { y = H / 2 - 7; line("CONNECTING", A); line("TO WIFI", A); return; }
  y = H / 2 - 9; line(app.set.net.name, W); line(address(), A);
}
static void music() { uint8_t b[256]; for (int i = 0; i < 8; i++) { int n = udp.parsePacket(); if (n <= 0) return; n = udp.read(b, sizeof b); if (n > 0) { std::lock_guard<std::mutex> l(mu); app.music.parsePacket(b, size_t(n), ms()); } } }
// Optional buttons on the housing, each between its pin and GND. The board's own Up and Down do the same as Next and Previous.
static const uint8_t PREVIOUS = TX, HOLD = RX, NEXT = A4;   // A1 to A3 are left for a line-in audio board
struct Button {   // counts a press when it's let go
  uint32_t since = 0; bool used = false;   // used: this press already did something
  bool pressed(bool down, uint32_t t) { if (down) { if (!since) since = t; return false; } bool hit = since && t - since > 30 && !used; since = 0; used = false; return hit; }
  bool longer(uint32_t t, uint32_t than) const { return since && !used && t - since > than; }
};
static void buttons() {   // Next: hold down for the address, and during setup it changes the panel size. Next and Previous together: forget WiFi
  static Button next, prev, hold; static uint32_t both = 0; uint32_t t = ms(); auto low = [](uint8_t p) { return !digitalRead(p); };
  bool n = low(PIN_BUTTON_UP) || low(NEXT), p = low(PIN_BUTTON_DOWN) || low(PREVIOUS);
  if (n && p) { if (!both) both = t; next.used = prev.used = true; if (t - both > (low(PIN_BUTTON_UP) && low(PIN_BUTTON_DOWN) ? 5000 : 10000)) { prefs.remove("ssid"); prefs.remove("pass"); ESP.restart(); } } else both = 0;   // longer on the housing, where curious hands reach
  bool goNext = next.pressed(n, t), goBack = prev.pressed(p, t), flip = hold.pressed(low(HOLD), t);
  if (phase == RUNNING && next.longer(t, 1500)) { ipUntil = millis() + 6000; next.used = true; }
  if (!goNext && !goBack && !flip) return;
  std::lock_guard<std::mutex> l(mu);
  if (phase == RUNNING) { if (goNext) app.step(1, t); if (goBack) app.step(-1, t); if (flip) app.hold(!app.held, t); }
  else if (phase == SETUP && goNext) { static const char *sizes[] = {"64x32", "64x64", "128x64", "64x128"}; int k = 0; while (k < 3 && app.set.panel != sizes[k]) k++; app.set.panel = sizes[(k + 1) % 4]; saveSettings(); restartSoon(300); }
}
static void healthy() {   // keep an update once it has been online for 30 seconds, or running for 5 minutes with no WiFi
  static bool done = false; if (done || updating >= 0) return; bool good = phase == RUNNING && online() && healthySince && millis() - healthySince > 30000; if (!good && millis() < 300000) return;
  done = true; esp_ota_mark_app_valid_cancel_rollback(); if (prefs.isKey("prev")) { prefs.remove("prev"); prefs.remove("tries"); say("Update kept"); }
}
static void checkUpdate() {   // an update that keeps crashing before healthy() is undone
  uint32_t prev = prefs.getUInt("prev", 0); const esp_partition_t *now = esp_ota_get_running_partition(); if (!prev) return; if (now->address == prev) { prefs.remove("prev"); return; }
  uint32_t tries = prefs.getUInt("tries", 0) + 1; prefs.putUInt("tries", tries); if (tries <= 3) return;
  const esp_partition_t *old = esp_partition_find_first(ESP_PARTITION_TYPE_APP, now->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0 ? ESP_PARTITION_SUBTYPE_APP_OTA_1 : ESP_PARTITION_SUBTYPE_APP_OTA_0, nullptr); prefs.remove("prev"); prefs.remove("tries");
  if (old && esp_ota_set_boot_partition(old) == ESP_OK) { say("The update did not work. Going back"); ESP.restart(); }
}

// Secure connections need two 17 KB buffers. Those go in the large external memory, leaving the fast memory for the panel and WiFi.
[[maybe_unused]] static void *tlsAlloc(size_t n, size_t size) { size_t want = n * size; if (want >= 1024) if (void *p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) return p; return heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }

SET_LOOP_TASK_STACK_SIZE(12 * 1024);
#ifndef EXTERNAL_FROM
#define EXTERNAL_FROM 256   // blocks this big or bigger go in external memory
#endif
void setup() {
  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
  Serial.setTxTimeoutMs(0);   // never wait for a computer that isn't listening
#endif
  say(std::string("Sports ticker ") + (updateMark + sizeof UPDATE_MARK));
  heap_caps_malloc_extmem_enable(EXTERNAL_FROM);
#ifndef EMULATED   // its encryption unit can only reach internal memory
  mbedtls_platform_set_calloc_free(tlsAlloc, heap_caps_free);
#endif
  for (uint8_t p : {uint8_t(PIN_BUTTON_UP), uint8_t(PIN_BUTTON_DOWN), PREVIOUS, HOLD, NEXT}) pinMode(p, INPUT_PULLUP); prefs.begin("ticker"); checkUpdate();
  if (!LittleFS.begin(true, DISK, 8, "ffat")) say("Storage is not available, so settings and clips won't be kept");
  appMade = new Ticker; app.lazy = true; app.dims = false; loadSettings(); applyZone(); loadClips();
  fetcher = new Fetcher<Web>(app, mu, ms, say);
#ifdef TEST_TLS
  fetcher->useTestServer("https://10.0.2.2:9443/");
#elif defined(EMULATED)
  fetcher->useTestServer("http://10.0.2.2:9001/");
#endif
  panel.begin(app.set.panel, app.set.hw); say(panel.ok ? "Panel " + app.set.panel + ", " + std::to_string(1 << panel.depth) + " shades per color" : std::string("The panel could not start"));
  app.render(ms(), time(nullptr)); xTaskCreatePinnedToCore(networkTask, "network", 16384, nullptr, 1, nullptr, 0);
}
void loop() {
  static uint32_t next = 0;
#ifndef EMULATED
  buttons();
#endif
  if (phase == RUNNING) music();
  if (int32_t(millis() - next) >= 0) {
    next = millis() + 25; static std::vector<RGB> copy; int W, H, light; Hardware hw;
    { std::lock_guard<std::mutex> l(mu); int64_t now = time(nullptr); struct tm t; Ticker::localTime(now, t); bool plain = phase == RUNNING && updating < 0 && int32_t(millis() - ipUntil) >= 0 && now > 1700000000;
      if (plain) app.render(ms(), now); else if (phase == RUNNING && updating < 0 && int32_t(millis() - ipUntil) >= 0) { app.c.clear(); app.centre3(app.c.H / 2 - 3, "GETTING TIME", {255, 176, 0}); } else notice();
      W = app.c.W; H = app.c.H; copy.assign(app.c.px, app.c.px + W * H); hw = app.set.hw; light = app.light(); if (saveAt && int32_t(millis() - saveAt) >= 0) saveSettings(); }
    panel.show(copy.data(), W, H, hw, light);
  }
  healthy(); if (restartAt && int32_t(millis() - restartAt) >= 0) { say("Restarting"); { std::lock_guard<std::mutex> l(mu); if (saveAt) saveSettings(); clipDisk.shut(); } delay(50); ESP.restart(); }
  delay(1);
}
