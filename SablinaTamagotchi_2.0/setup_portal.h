// ═══════════════════════════════════════════════════════════════════
//  setup_portal.h, first-boot setup page (26 Dec 2026)
//  ─────────────────────────────────────────────────────────────────
//  When Sablina has no WiFi saved (or the owner holds her button while
//  she starts), she opens her own WiFi network "Sablina-Setup". The
//  owner joins it with a phone and a page asks for:
//    - the home or lab WiFi (tested before it is saved)
//    - the Telegram bot token (optional)
//    - an LLM server: endpoint, API key, model (optional)
//  Everything is stored in NVS on the device, never in the firmware.
//  Empty optional fields keep whatever she already has.
//  "Skip" lets her live offline; the page can be opened again later by
//  holding the button while she starts.
// ═══════════════════════════════════════════════════════════════════
#pragma once

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <TFT_eSPI.h>
#include <vector>
#include <esp_random.h>
#include "config.h"

#define SETUP_AP_SSID        "Sablina-Setup"
#define SETUP_BOOT_WINDOW_MS 1000UL     // time at boot to start holding the button
#define SETUP_HOLD_MS        2500UL     // how long the button must stay held
#define SETUP_IDLE_MS        (10UL * 60UL * 1000UL)   // give up after 10 min, boot offline
#define SETUP_JOIN_MS        15000UL    // time allowed to join the owner's WiFi

enum SetupResult { SETUP_NONE = 0, SETUP_SAVED, SETUP_SKIPPED };

static WebServer*  s_setupWeb    = nullptr;
static DNSServer   s_setupDns;
static Preferences* s_setupPrefs = nullptr;
static TFT_eSPI*   s_setupTft    = nullptr;
static SetupResult s_setupResult = SETUP_NONE;
static String      s_setupOptions;   // <option> list of nearby networks
static char        s_setupApPass[9];

static String setupEsc(const String& in) {
  String o; o.reserve(in.length() + 8);
  for (size_t i = 0; i < in.length(); ++i) {
    char c = in[i];
    if (c == '&') o += "&amp;"; else if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;"; else if (c == '\'') o += "&#39;"; else o += c;
  }
  return o;
}

static void setupScreen(const char* status, uint16_t statusColor) {
  if (!s_setupTft) return;
  TFT_eSPI& t = *s_setupTft;
  t.resetViewport();
  t.fillScreen(TFT_BLACK);
  t.setTextDatum(TL_DATUM);
  t.setTextColor(TFT_WHITE, TFT_BLACK);
  t.setTextSize(2);  t.setCursor(8, 6);   t.print("Sablina setup");
  t.setTextSize(1);  t.setCursor(8, 34);  t.print("1. On your phone, join the WiFi:");
  t.setTextSize(2);  t.setTextColor(TFT_CYAN, TFT_BLACK);
  t.setCursor(20, 48);  t.print(SETUP_AP_SSID);
  t.setTextSize(1);  t.setTextColor(TFT_WHITE, TFT_BLACK);
  t.setCursor(20, 70);  t.print("password:");
  t.setTextSize(2);  t.setTextColor(TFT_CYAN, TFT_BLACK);
  t.setCursor(80, 66);  t.print(s_setupApPass);
  t.setTextSize(1);  t.setTextColor(TFT_WHITE, TFT_BLACK);
  t.setCursor(8, 94);   t.print("2. Open this page if it does not pop up:");
  t.setTextSize(2);  t.setTextColor(TFT_CYAN, TFT_BLACK);
  t.setCursor(20, 108); t.print("192.168.4.1");
  t.setTextSize(1);  t.setTextColor(TFT_DARKGREY, TFT_BLACK);
  t.setCursor(8, 136);  t.print("Press the button to skip and stay offline.");
  if (status && status[0]) {
    t.setTextColor(statusColor, TFT_BLACK);
    t.setCursor(8, 154); t.print(status);
  }
}

static void setupScan() {
  s_setupOptions = "";
  int n = WiFi.scanNetworks(false, false);
  std::vector<String> seen;
  for (int i = 0; i < n && seen.size() < 20; ++i) {
    String s = WiFi.SSID(i);
    if (!s.length()) continue;
    bool dup = false;
    for (auto& x : seen) if (x == s) { dup = true; break; }
    if (dup) continue;
    seen.push_back(s);
    String e = setupEsc(s);
    s_setupOptions += "<option value=\"" + e + "\">" + e + " (" + String(WiFi.RSSI(i)) + " dBm)</option>";
  }
  WiFi.scanDelete();
}

static const char SETUP_CSS[] PROGMEM =
  "body{font-family:system-ui,sans-serif;background:#111;color:#eee;margin:0;padding:18px;max-width:520px}"
  "h1{font-size:22px;margin:0 0 4px}p{color:#aaa;font-size:14px;line-height:1.4}"
  "fieldset{border:1px solid #333;border-radius:10px;margin:16px 0;padding:12px 14px}"
  "legend{padding:0 6px;font-weight:600}label{display:block;font-size:13px;color:#bbb;margin:10px 0 4px}"
  "input,select{width:100%;box-sizing:border-box;padding:10px;border-radius:8px;border:1px solid #444;background:#1b1b1b;color:#eee;font-size:15px}"
  "button,.b{display:block;width:100%;padding:12px;margin-top:14px;border:0;border-radius:8px;font-size:16px;font-weight:600;text-align:center;text-decoration:none}"
  "button{background:#3a7bd5;color:#fff}.b{background:#2a2a2a;color:#ccc}.err{color:#ff7a7a}.ok{color:#7adf8a}";

static String setupPage(const String& body) {
  String h = "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
             "<title>Sablina setup</title><style>";
  h += FPSTR(SETUP_CSS);
  h += "</style></head><body>";
  h += body;
  h += "</body></html>";
  return h;
}

static void setupHandleRoot() {
  bool hasTok = s_setupPrefs && s_setupPrefs->getString(NVS_TG_TOKEN, "").length() > 0;
  String b = "<h1>Sablina setup</h1><p>Give her internet and, if you want, a Telegram bot. "
             "Everything stays on the device. Empty optional fields keep what she already has.</p>"
             "<form method=\"POST\" action=\"/save\">"
             "<fieldset><legend>Home or lab WiFi</legend>"
             "<label>Network</label><select name=\"ssid\"><option value=\"\">Choose a network</option>";
  b += s_setupOptions;
  b += "</select><label>Or type its name</label><input name=\"ssid_manual\" maxlength=\"32\" autocomplete=\"off\">"
       "<label>Password</label><input name=\"pass\" type=\"password\" maxlength=\"63\">"
       "</fieldset>"
       "<fieldset><legend>Telegram bot (optional)</legend>"
       "<label>Bot token from @BotFather</label><input name=\"tg\" maxlength=\"120\" autocomplete=\"off\" placeholder=\"";
  b += hasTok ? "already set, leave empty to keep it" : "123456789:AA...";
  b += "\"><p>After saving, send /start to your bot. The first chat that writes to it becomes her owner.</p>"
       "</fieldset>"
       "<fieldset><legend>LLM server (optional)</legend>"
       "<label>Endpoint (OpenAI-compatible)</label><input name=\"ep\" maxlength=\"120\" placeholder=\"http://192.168.1.10:11434/v1/chat/completions\">"
       "<label>API key</label><input name=\"key\" type=\"password\" maxlength=\"120\">"
       "<label>Model</label><input name=\"model\" maxlength=\"46\" placeholder=\"qwen2.5:0.5b\">"
       "</fieldset>"
       "<button type=\"submit\">Save and connect</button></form>"
       "<a class=\"b\" href=\"/rescan\">Scan networks again</a>"
       "<a class=\"b\" href=\"/skip\">Skip, she stays offline</a>";
  s_setupWeb->send(200, "text/html", setupPage(b));
}

static void setupHandleRescan() {
  setupScan();
  s_setupWeb->sendHeader("Location", "/", true);
  s_setupWeb->send(302, "text/plain", "");
}

static void setupHandleSkip() {
  if (s_setupPrefs) s_setupPrefs->putUChar(NVS_SETUP_SKIP, 1);
  s_setupWeb->send(200, "text/html", setupPage(
    "<h1>OK</h1><p>She stays offline. To open this page again, hold her button for 3 seconds while she starts.</p>"));
  s_setupResult = SETUP_SKIPPED;
}

static void setupHandleSave() {
  String ssid = s_setupWeb->arg("ssid_manual"); ssid.trim();
  if (!ssid.length()) { ssid = s_setupWeb->arg("ssid"); ssid.trim(); }
  String pass  = s_setupWeb->arg("pass");
  String tg    = s_setupWeb->arg("tg");    tg.trim();
  String ep    = s_setupWeb->arg("ep");    ep.trim();
  String key   = s_setupWeb->arg("key");   key.trim();
  String model = s_setupWeb->arg("model"); model.trim();

  if (!ssid.length()) {
    s_setupWeb->send(200, "text/html", setupPage("<h1 class=\"err\">Choose a network</h1><p>Pick her WiFi from the list or type its name.</p><a class=\"b\" href=\"/\">Back</a>"));
    return;
  }

  setupScreen("Joining your WiFi...", TFT_YELLOW);
  WiFi.begin(ssid.c_str(), pass.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < SETUP_JOIN_MS) {
    s_setupDns.processNextRequest();
    delay(200);
  }
  if (WiFi.status() != WL_CONNECTED) {
    WiFi.disconnect(false, false);
    setupScreen("Could not join that WiFi. Try again.", TFT_RED);
    s_setupWeb->send(200, "text/html", setupPage(
      "<h1 class=\"err\">Could not join " + setupEsc(ssid) + "</h1><p>Check the name and the password. Nothing was saved.</p><a class=\"b\" href=\"/\">Back</a>"));
    return;
  }

  Preferences& p = *s_setupPrefs;
  p.putString(NVS_WIFI_SSID, ssid);
  p.putString(NVS_WIFI_PASS, pass);
  p.putUChar(NVS_SETUP_SKIP, 0);
  if (tg.length() && tg != p.getString(NVS_TG_TOKEN, "")) {
    p.putString(NVS_TG_TOKEN, tg);
    p.remove(NVS_TG_CHAT_ID);   // a new bot gets a new owner: the first chat that writes to it
    p.remove(NVS_TG_OFFSET);
  }
  // One LLM server for both her thoughts and her Telegram chat.
  if (ep.length())    { p.putString(NVS_LLM_ENDPOINT, ep);  p.putString(NVS_TG_OWU_EP, ep); }
  if (key.length())   { p.putString(NVS_LLM_KEY, key);      p.putString(NVS_TG_OWU_KEY, key); }
  if (model.length()) { p.putString(NVS_LLM_MODEL, model);  p.putString(NVS_TG_OWU_MODEL, model); }

  s_setupWeb->send(200, "text/html", setupPage(
    "<h1 class=\"ok\">Saved</h1><p>She joined " + setupEsc(ssid) + " and is restarting now. "
    "If you added a Telegram bot, send /start to it in a minute.</p>"));
  s_setupResult = SETUP_SAVED;
}

static void setupHandleAny() {   // captive portal: every unknown URL goes to the form
  s_setupWeb->sendHeader("Location", "http://192.168.4.1/", true);
  s_setupWeb->send(302, "text/plain", "");
}

// Gives the owner SETUP_BOOT_WINDOW_MS to start holding the button, then
// asks for SETUP_HOLD_MS of continuous hold. Returns true if setup was asked for.
static bool setupButtonHeldAtBoot(TFT_eSPI& t, int pin) {
  t.resetViewport();
  t.setTextSize(1); t.setTextColor(TFT_DARKGREY, TFT_BLACK); t.setTextDatum(TL_DATUM);
  t.setCursor(8, 160); t.print("Hold the button to open setup");
  uint32_t t0 = millis();
  bool down = false;
  while (millis() - t0 < SETUP_BOOT_WINDOW_MS) {
    if (digitalRead(pin) == LOW) { down = true; break; }
    delay(10);
  }
  if (!down) { t.fillRect(0, 156, 320, 16, TFT_BLACK); return false; }
  uint32_t h0 = millis();
  while (digitalRead(pin) == LOW) {
    uint32_t held = millis() - h0;
    t.setCursor(8, 160); t.setTextColor(TFT_YELLOW, TFT_BLACK);
    unsigned long left = held >= SETUP_HOLD_MS ? 0UL : (unsigned long)(SETUP_HOLD_MS - held);
    t.printf("Keep holding... %lu   ", left / 1000UL + 1UL);
    if (held >= SETUP_HOLD_MS) { t.fillRect(0, 156, 320, 16, TFT_BLACK); return true; }
    delay(30);
  }
  t.fillRect(0, 156, 320, 16, TFT_BLACK);
  return false;
}

// Blocks until saved (then restarts the device), skipped, or idle for SETUP_IDLE_MS.
// Returns normally on skip/timeout so she can boot offline.
static void runSetupPortal(TFT_eSPI& t, Preferences& prefs, int pin) {
  s_setupTft = &t; s_setupPrefs = &prefs; s_setupResult = SETUP_NONE;
  snprintf(s_setupApPass, sizeof(s_setupApPass), "%08lu", (unsigned long)(esp_random() % 100000000UL));

  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleep(false);
  setupScan();
  WiFi.softAP(SETUP_AP_SSID, s_setupApPass);
  delay(100);
  s_setupDns.setErrorReplyCode(DNSReplyCode::NoError);
  s_setupDns.start(53, "*", WiFi.softAPIP());

  s_setupWeb = new WebServer(80);
  s_setupWeb->on("/", HTTP_GET, setupHandleRoot);
  s_setupWeb->on("/save", HTTP_POST, setupHandleSave);
  s_setupWeb->on("/rescan", HTTP_GET, setupHandleRescan);
  s_setupWeb->on("/skip", HTTP_GET, setupHandleSkip);
  s_setupWeb->onNotFound(setupHandleAny);
  s_setupWeb->begin();
  setupScreen("", TFT_WHITE);

  while (digitalRead(pin) == LOW) delay(10);   // let go of the hold that opened setup
  uint32_t lastActivity = millis();
  bool btnWasDown = false;
  while (s_setupResult == SETUP_NONE) {
    s_setupDns.processNextRequest();
    s_setupWeb->handleClient();
    if (WiFi.softAPgetStationNum() > 0) lastActivity = millis();
    bool down = digitalRead(pin) == LOW;
    if (btnWasDown && !down) {   // a press and release on the device = skip
      prefs.putUChar(NVS_SETUP_SKIP, 1);
      s_setupResult = SETUP_SKIPPED;
    }
    btnWasDown = down;
    if (millis() - lastActivity > SETUP_IDLE_MS) break;   // nobody came: boot offline, ask again next time
    delay(2);
  }

  if (s_setupResult == SETUP_SAVED) {
    setupScreen("Saved. Restarting...", TFT_GREEN);
    uint32_t t1 = millis();
    while (millis() - t1 < 1500) { s_setupWeb->handleClient(); delay(5); }   // let the phone get the page
    ESP.restart();
  }

  s_setupWeb->stop(); delete s_setupWeb; s_setupWeb = nullptr;
  s_setupDns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  t.resetViewport();
  t.fillScreen(TFT_BLACK);
}
