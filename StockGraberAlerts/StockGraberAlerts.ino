/*
  StockGraber Alerts -- ESP32-S3 node (Arduino)
  =============================================
  The C++ twin of the Raspberry Pi daemon: sends each market's end-of-day
  report to ntfy once per day after its close, and answers remote commands
  (status / list / <CODE> / add / remove / help) sent from the ntfy app.

  Board  : ESP32S3 Dev Module   (see README: PSRAM must be set to "OPI PSRAM")
  Library: ArduinoJson v7  (Library Manager)

  FIRST RUN -- nothing to edit before compiling. Flash, then join the
  "StockGraber-Setup-XXXX" Wi-Fi from a phone and fill in the page that pops up
  (or browse to http://192.168.4.1). Wi-Fi, ntfy and passphrases are stored in
  flash (NVS) and survive reflashing; change them later at the node's own IP.

  NB: give this node its OWN ntfy topic. Sharing the Pi's topic means duplicate
  reports and two bots answering every command.
*/

#include <WiFi.h>
#include <esp_task_wdt.h>
#include <time.h>

#include <algorithm>
#include <vector>

#include "sg_alerts.h"
#include "sg_calc.h"
#include "sg_commands.h"
#include "sg_config.h"
#include "sg_market.h"
#include "sg_ntfy.h"
#include "sg_webconfig.h"
#include "sg_yahoo.h"

static const char*    SG_VERSION      = "1.2.8";

static const uint32_t WDT_TIMEOUT_S   = 120;      // reboot if a loop wedges
static const uint32_t NTP_RESYNC_MS   = 24UL * 3600UL * 1000UL;
static const uint32_t DUE_CHECK_MS    = 60UL * 1000UL;
static const uint32_t WIFI_RETRY_MS   = 10000;    // between join rounds in AP fallback
static const uint32_t WIFI_RETRY_BUSY_MS = 60000; // ... while someone is on the portal
static const uint32_t BOOT_WINDOW_MS  = 2000;     // time to press BOOT for setup
static const uint32_t NET_STACK_BYTES = 12288;    // TLS + JSON; loop() gets 8 KB

// What the node is doing. Setup blocks inside setup() until a save restarts
// the board; the other two alternate as Wi-Fi comes and goes.
enum class Mode { SetupPortal, ApFallback, Online };

// Startup notice owed by the network task: set by the loop when it goes
// online, cleared once the notice is out.
enum class Announce { None, Boot, Reconnect };

Settings          g_settings;
static volatile Mode     g_mode = Mode::SetupPortal;
static volatile Announce g_announce = Announce::None;
static String     g_since = "10s";     // start from now, not ntfy's cache
static uint32_t   g_lastPoll     = 0;
static uint32_t   g_lastDueCheck = 0;
static uint32_t   g_lastNtpSync  = 0;
static uint32_t   g_lastWifiTry  = 0;
static bool       g_wifiRound    = false;  // a join round is under way (fallback)
static uint32_t   g_lastHealth   = 0;
static const uint32_t HEALTH_LOG_MS = 5UL * 60UL * 1000UL;

static void log(const String& msg) { Serial.println("[sg] " + msg); }

// ---- setup helpers -------------------------------------------------------

// Joining Wi-Fi. Several access points often share one network name, and the
// core joins the first it hears rather than the strongest, and keeps going back
// to it even if the router does not allow this node there. So the node scans,
// then tries each access point from strongest to weakest until one takes it.
struct ApChoice { uint8_t bssid[6]; int32_t channel; int32_t rssi; };
static std::vector<ApChoice> g_aps;              // this round, strongest first
static size_t            g_apNext     = 0;       // next one to try
static bool              g_apTrying   = false;
static uint32_t          g_apSince    = 0;
static volatile bool     g_apRefused  = false;   // set from the Wi-Fi event task
static const uint32_t    AP_TRY_MS    = 12000;   // join + DHCP, per access point

static void onWifiDown(WiFiEvent_t, WiFiEventInfo_t info) {
  uint8_t why = info.wifi_sta_disconnected.reason;
  // Our own disconnect() before the next try; it can arrive after that try
  // has started and must not count as a refusal.
  if (why == WIFI_REASON_ASSOC_LEAVE || why == WIFI_REASON_AUTH_LEAVE) return;
  g_apRefused = true;
  log(String("wifi: disconnected, reason ") + why + " (" +
      WiFi.disconnectReasonName((wifi_err_reason_t)why) + ")");
}

// Blocks for about 3 s.
static void wifiScanAps(const String& ssid) {
  g_aps.clear();
  g_apNext = 0;
  g_apTrying = false;
  WiFi.disconnect();                     // a scan fails while a join is running
  int n = WiFi.scanNetworks();
  for (int i = 0; i < n; i++) {
    if (WiFi.SSID(i) != ssid) continue;
    ApChoice ap;
    memcpy(ap.bssid, WiFi.BSSID(i), sizeof(ap.bssid));
    ap.channel = WiFi.channel(i);
    ap.rssi = WiFi.RSSI(i);
    g_aps.push_back(ap);
  }
  WiFi.scanDelete();
  std::sort(g_aps.begin(), g_aps.end(),
            [](const ApChoice& x, const ApChoice& y) { return x.rssi > y.rssi; });
  log("wifi: " + String((int)g_aps.size()) + " access point(s) for " + ssid +
      " among " + String(n) + " networks in range");
}

// Moves the round along without blocking. False once every access point has
// been tried.
static bool wifiTryNext(const Settings& s) {
  if (g_apTrying && !g_apRefused && millis() - g_apSince < AP_TRY_MS) return true;
  g_apTrying = false;

  // Nothing heard: the name may be hidden, so make one plain attempt.
  bool blind = g_aps.empty() && g_apNext == 0;
  if (!blind && g_apNext >= g_aps.size()) return false;

  WiFi.disconnect();
  if (blind) {
    WiFi.begin(s.wifiSsid.c_str(), s.wifiPassword.c_str());
  } else {
    const ApChoice& ap = g_aps[g_apNext];
    char mac[18];
    snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X", ap.bssid[0],
             ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5]);
    log(String("wifi: trying ") + mac + ", channel " + String(ap.channel) + ", " +
        String(ap.rssi) + " dBm");
    WiFi.begin(s.wifiSsid.c_str(), s.wifiPassword.c_str(), ap.channel, ap.bssid);
  }
  g_apNext++;
  g_apRefused = false;
  g_apSince = millis();
  g_apTrying = true;
  return true;
}

static bool wifiConnect(const Settings& s) {
  if (WiFi.status() == WL_CONNECTED) return true;
  if (!s.wifiSsid.length()) { log("no wifi ssid configured"); return false; }

  log("wifi: connecting to " + s.wifiSsid);
  WiFi.mode(WIFI_STA);
  // Modem sleep (the core's default) lets the radio doze between beacons;
  // on this node that showed up as dropped TCP connections and failed polls.
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(false);          // it would fight the walk below
  // Two rounds: one lost packet shouldn't send a booting node to its portal.
  for (int round = 0; round < 2; round++) {
    wifiScanAps(s.wifiSsid);
    while (WiFi.status() != WL_CONNECTED && wifiTryNext(s)) {
      esp_task_wdt_reset();
      delay(50);
    }
    if (WiFi.status() == WL_CONNECTED) {
      log("wifi: ok " + WiFi.localIP().toString() + " rssi " +
          String(WiFi.RSSI()) + " dBm via " + WiFi.BSSIDstr());
      return true;
    }
  }
  log("wifi: FAILED");
  return false;
}

static bool ntpSync(uint32_t timeoutMs = 20000) {
  // UTC here; each market's local time comes from its own POSIX TZ string.
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  uint32_t start = millis();
  while (time(nullptr) < 1700000000 && millis() - start < timeoutMs) delay(250);
  if (time(nullptr) < 1700000000) { log("ntp: FAILED"); return false; }
  log("ntp: clock synced");
  return true;
}

static const char* resetReasonName() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "power-on";
    case ESP_RST_EXT:       return "external reset";
    case ESP_RST_SW:        return "software restart";
    case ESP_RST_PANIC:     return "crash (panic)";
    case ESP_RST_TASK_WDT:  return "task watchdog";
    case ESP_RST_INT_WDT:   return "interrupt watchdog";
    case ESP_RST_BROWNOUT:  return "brownout (power dip)";
    case ESP_RST_DEEPSLEEP: return "deep sleep wake";
    default:                return "unknown";
  }
}

// Announce startup to ntfy. A reboot is otherwise invisible unless you happen
// to have the serial monitor open, and the reset reason distinguishes a plain
// power cycle from a watchdog trip or a brownout. Also sent when Wi-Fi comes
// back after a fallback, since the IP -- and so the settings URL -- may differ.
static void announceStart(const Settings& s, bool atBoot) {
  if (!s.ntfyTopic.length()) return;
  String body = (atBoot ? "Reset: " + String(resetReasonName())
                        : String("Wi-Fi reconnected")) +
                "\nIP: " + WiFi.localIP().toString() +
                "\nSettings: " + webconfig::settingsUrl() +
                "\nFirmware: v" + SG_VERSION +
                "\nWatchlist: " + String((int)wlAll().size()) + " of " +
                String((int)WL_MAX) + " symbols" +
                "\nHeap: " + String(ESP.getFreeHeap() / 1024) + " KB free" +
                "\nWi-Fi signal: " + String(WiFi.RSSI()) + " dBm";
  if (ESP.getPsramSize())
    body += "\nPSRAM: " + String(ESP.getPsramSize() / 1024) + " KB";
  String err;
  bool ok = ntfyPublish(s,
                        atBoot ? "StockGraber - node started"
                               : "StockGraber - back online",
                        body, 3, NTFY_BOT_TAG, err);
  log(String("startup notice ") + (ok ? "sent" : "FAILED: " + err));
}

// ---- report path ---------------------------------------------------------

// Report parts ntfy did not take, resent until it does. They are kept as
// written, so a resend still shows that day's close and never repeats a part
// that did arrive. Only the network task touches this. It does not survive a
// restart; the "<date>!" mark does, and has the report built again.
struct Unsent { const char* market; String day; NtfyPart part; };
static std::vector<Unsent> g_unsent;
static uint32_t g_unsentLastTry = 0;
static uint32_t g_unsentWaitMs  = 0;
static const uint32_t RESEND_MIN_MS = 60UL * 1000UL;
static const uint32_t RESEND_MAX_MS = 15UL * 60UL * 1000UL;
static const size_t   UNSENT_MAX    = 60;      // ~4 KB each; oldest go first

// Times a report may be cut off by a restart before its day is given up, so
// one that crashes the node can't keep it rebooting for good.
static const int REPORT_MAX_CUTS = 5;

static bool hasUnsent(const char* market, const String& day) {
  for (const Unsent& u : g_unsent)
    if (strcmp(u.market, market) == 0 && u.day == day) return true;
  return false;
}

static void resendUnsent(const Settings& s) {
  if (g_unsent.empty() || millis() - g_unsentLastTry < g_unsentWaitMs) return;
  while (!g_unsent.empty()) {
    if (WiFi.status() != WL_CONNECTED) return;
    esp_task_wdt_reset();
    Unsent u = g_unsent.front();
    g_unsent.erase(g_unsent.begin());
    String err;
    if (!ntfyPublish(s, u.part.title, u.part.body, u.part.priority,
                     u.part.tags, err)) {
      g_unsent.push_back(u);             // to the back: one bad part can't block
      g_unsentWaitMs = min(g_unsentWaitMs * 2, RESEND_MAX_MS);
      g_unsentLastTry = millis();
      log(String("report ") + u.market + " " + u.day + " still unsent: " + err +
          "; next try in " + String(g_unsentWaitMs / 1000) + " s");
      return;
    }
    log(String("report ") + u.market + " " + u.day + " resent");
    if (!hasUnsent(u.market, u.day) && cfgLastSent(u.market) == u.day + "!")
      cfgSetLastSent(u.market, u.day);
  }
}

// True if ntfy took every part; the parts it did not take are queued.
static bool sendMarketReport(const Settings& s, const char* market,
                             const String& day,
                             const std::vector<String>& symbols) {
  // `day` is the trading day the report belongs to: today, or an earlier day
  // it is catching up on.
  String title = String("StockGraber - ") + marketLabel(market) + " close " + day;
  String tags = String("chart_with_upwards_trend,") + NTFY_BOT_TAG;
  String crossTags = String("warning,") + NTFY_BOT_TAG;

  // A large watchlist can outgrow ntfy's 4 KB body; the chunker splits it, and
  // only the part holding a golden/death cross is sent at the higher priority.
  // Fetch everything first (failures get a second pass), then send in order.
  int failedFirst, missing;
  std::vector<Analysis> results =
      analyseAll(symbols, s.proximityPct, failedFirst, missing);
  NtfyChunker out(s, title, 3, tags, 4, crossTags);
  for (const Analysis& a : results) {
    if (a.ok && (a.golden || a.death)) out.markUrgent();
    out.addLine(calcSymbolLine(a));
  }

  String err;
  bool ok = out.finish(err);
  log(String("report ") + market + (ok ? " sent" : " FAILED: " + err) +
      (out.parts() > 1 ? " (" + String(out.parts()) + " parts)" : String("")));
  if (ok) return true;

  for (const NtfyPart& p : out.failed()) {
    if (g_unsent.size() >= UNSENT_MAX) g_unsent.erase(g_unsent.begin());
    g_unsent.push_back({market, day, p});
  }
  g_unsentWaitMs = RESEND_MIN_MS;
  g_unsentLastTry = millis();
  return false;
}

static void checkDue(const Settings& s) {
  if (!s.reportEnabled || !s.ntfyTopic.length()) return;
  std::vector<String> all = wlAll();
  if (all.empty()) return;

  int delay_ = s.reportDelayMin;
  if (delay_ < 15) delay_ = 15;
  if (delay_ > 30) delay_ = 30;

  time_t now = time(nullptr);
  if (now < 1700000000) return;            // clock not set yet (NTP pending)
  for (int i = 0; i < MARKET_COUNT; i++) {
    if (WiFi.status() != WL_CONNECTED) return;   // still owed; next pass
    const char* market = MARKET_ORDER[i];

    std::vector<String> mine;
    for (const String& sym : all)
      if (strcmp(marketOf(sym), market) == 0) mine.push_back(sym);
    if (mine.empty()) continue;
    sortByMarket(mine);                    // A-Z within the market

    // Usually today; a report that missed its day can still catch up (see
    // marketReportDate), titled with the day it belongs to.
    String today = marketReportDate(market, now, delay_);
    if (!today.length()) continue;
    String last = cfgLastSent(market);
    if (last == today || hasUnsent(market, today)) continue;

    // Marks: "<date>" delivered; "<date>!" some of it not yet taken by ntfy
    // (resendUnsent has it, or after a restart it is built again here);
    // "<date>*N" under way for the Nth time. Finding "*N" means a restart cut
    // it off ("*" and "+" are the same from firmware before v1.2.8).
    int cuts = 0;
    if (last == today + "*") cuts = 1;
    else if (last == today + "+") cuts = 2;
    else if (last.startsWith(today + "*")) cuts = last.substring(today.length() + 1).toInt();
    if (cuts >= REPORT_MAX_CUTS) continue;
    if (cuts) log(String("report ") + market + " was cut off by a restart; retrying");
    cfgSetLastSent(market, today + "*" + String(cuts + 1));
    bool ok = sendMarketReport(s, market, today, mine);
    cfgSetLastSent(market, ok ? today : today + "!");
  }
}

// ---- command path --------------------------------------------------------

static void checkCommands(const Settings& s) {
  if (!s.cmdEnabled || !s.ntfyTopic.length()) return;

  std::vector<String> messages;
  if (!ntfyPoll(s, g_since, messages)) return;

  for (const String& text : messages) {
    String title, body;
    if (!cmdHandle(text, s, title, body)) continue;   // ignored
    String err;
    ntfyPublish(s, title, body, 3, NTFY_BOT_TAG, err);

    // A handled command starts with the passphrase; keep it out of the log.
    String shown = text;
    shown.trim();
    if (s.cmdSecret.length()) {
      int sp = shown.indexOf(' ');
      shown = sp < 0 ? String("") : shown.substring(sp + 1);
      shown.trim();
    }
    log("replied to: " + shown.substring(0, 40));
    esp_task_wdt_reset();

    if (cmdRestartPending()) {
      log("factory reset; restarting into setup");
      delay(1000);
      ESP.restart();
    }
  }
}

// ---- modes ---------------------------------------------------------------

// Pressing BOOT (BOOT_PIN, GPIO0 -- defined by the core) just after a reset forces the setup portal on an already-
// provisioned node -- the way back from a forgotten admin password or a moved
// network. It has to be pressed AFTER releasing EN: GPIO0 held low through
// the reset itself puts the ESP32 into its serial bootloader instead.
static bool bootButtonPressed() {
  pinMode(BOOT_PIN, INPUT_PULLUP);
  log("press BOOT now to open the setup portal");
  uint32_t start = millis();
  while (millis() - start < BOOT_WINDOW_MS) {
    if (digitalRead(BOOT_PIN) == LOW) return true;
    delay(20);
  }
  return false;
}

// Portal with no Wi-Fi behind it. Deliberately has no timeout: without
// credentials there is no Wi-Fi, no ntfy and nothing to do, so a page telling
// you how to fix that is the most useful thing the node can be showing.
//
// Deliberately open, too. It is only reached when the node is unprovisioned
// (nothing to protect yet) or someone pressed BOOT, which already implies
// physical access -- and anyone holding the board can reflash it regardless.
static void runSetupPortal() {
  g_mode = Mode::SetupPortal;
  webconfig::beginAP(/*requireAuth=*/false);

  log("=== SETUP MODE ===");
  uint32_t lastNag = 0;
  while (!webconfig::saved()) {
    webconfig::tick();
    if (millis() - lastNag > 5000) {
      lastNag = millis();
      log("setup: join wifi \"" + webconfig::apSsid() + "\" then open " +
          webconfig::settingsUrl());
    }
    delay(5);
  }
  // A save restarts the board, so this is never reached.
}

// NTP and the startup notice are network calls, so they are left to the
// network task; the settings page is up as soon as this returns.
static void goOnline(bool atBoot) {
  webconfig::beginSTA();
  g_announce = atBoot ? Announce::Boot : Announce::Reconnect;
  g_mode = Mode::Online;
  log("running; topic: " + g_settings.ntfyTopic +
      "; settings: " + webconfig::settingsUrl());
}

// Everything that talks to ntfy, Yahoo or NTP runs here. Those calls block for
// seconds at a time (minutes for a big report), and on the loop task that
// froze the settings page with them. Works from a settings snapshot per pass.
static void netTask(void*) {
  esp_task_wdt_add(NULL);
  for (;;) {
    esp_task_wdt_reset();
    if (g_mode == Mode::Online && WiFi.status() == WL_CONNECTED) {
      Settings s = cfgSnapshot();

      if (g_announce != Announce::None) {
        bool atBoot = g_announce == Announce::Boot;
        g_announce = Announce::None;
        if (ntpSync()) g_lastNtpSync = millis();
        announceStart(s, atBoot);
      }
      if (millis() - g_lastPoll >= (uint32_t)s.pollSeconds * 1000UL) {
        g_lastPoll = millis();
        checkCommands(s);
      }
      if (millis() - g_lastDueCheck >= DUE_CHECK_MS) {
        g_lastDueCheck = millis();
        resendUnsent(s);
        checkDue(s);
      }
      alertsTick(s);                     // at most one quote per pass
      if (millis() - g_lastHealth >= HEALTH_LOG_MS) {
        g_lastHealth = millis();
        log("health: rssi " + String(WiFi.RSSI()) + " dBm, ntfy polls " +
            String(g_ntfyPollOk) + " ok / " + String(g_ntfyPollFail) +
            " failed, heap " + String(ESP.getFreeHeap() / 1024) + " KB");
      }
      if (millis() - g_lastNtpSync >= NTP_RESYNC_MS) {
        if (ntpSync()) g_lastNtpSync = millis();
      }
    }
    delay(10);
  }
}

// Wi-Fi is configured but unreachable. Bring the portal up so the settings can
// be fixed, while the station side keeps retrying underneath -- a router coming
// back should not need a reboot.
static void startApFallback() {
  g_mode = Mode::ApFallback;
  g_wifiRound = false;
  g_lastWifiTry = millis();
  webconfig::beginAP(/*requireAuth=*/true);
  log("wifi unreachable; portal at " + webconfig::settingsUrl() +
      " while retrying in background");
}

// ---- arduino entry points ------------------------------------------------

void setup() {
  Serial.begin(115200);
  delay(500);
  log(String("StockGraber Alerts v") + SG_VERSION + " (" + ESP.getChipModel() +
      ") starting");
  log("PSRAM: " + String(ESP.getPsramSize()) + " bytes free " +
      String(ESP.getFreePsram()));
  if (ESP.getPsramSize() == 0)
    log("WARNING: no PSRAM detected -- set Tools > PSRAM to 'OPI PSRAM'");

  cfgLoad(g_settings);
  WiFi.onEvent(onWifiDown, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);

  // Only worth waiting for on a provisioned board; otherwise setup is next anyway.
  bool forced = g_settings.provisioned && bootButtonPressed();
  if (forced) log("BOOT pressed -- forcing setup portal");
  if (!g_settings.provisioned || forced) runSetupPortal();   // never returns

  // Watchdog: a wedged HTTPS call reboots the board rather than hanging.
  // Core 3.x (IDF 5) starts the TWDT itself, so reconfigure rather than init.
  esp_task_wdt_config_t wdtCfg = {
      .timeout_ms     = WDT_TIMEOUT_S * 1000,
      .idle_core_mask = 0,
      .trigger_panic  = true,
  };
  esp_task_wdt_reconfigure(&wdtCfg);
  esp_task_wdt_add(NULL);

  // Same core and priority as loop(); both block in socket waits, not spins.
  xTaskCreatePinnedToCore(netTask, "sg_net", NET_STACK_BYTES, nullptr, 1,
                          nullptr, ARDUINO_RUNNING_CORE);

  if (wifiConnect(g_settings)) goOnline(/*atBoot=*/true);
  else                         startApFallback();
}

void loop() {
  webconfig::tick();                       // the portal answers in every mode
  esp_task_wdt_reset();

  switch (g_mode) {
    case Mode::SetupPortal:
      break;                               // runSetupPortal() never returns

    case Mode::ApFallback:
      // WIFI_AP_STA: the station side is still trying underneath the AP.
      if (WiFi.status() == WL_CONNECTED) {
        log("wifi: back up " + WiFi.localIP().toString() + "; leaving AP mode");
        WiFi.softAPdisconnect(true);
        WiFi.mode(WIFI_STA);
        goOnline(/*atBoot=*/false);
      } else if (g_wifiRound) {
        g_wifiRound = wifiTryNext(g_settings);
        g_lastWifiTry = millis();
      } else if (millis() - g_lastWifiTry >=
                 (WiFi.softAPgetStationNum() ? WIFI_RETRY_BUSY_MS : WIFI_RETRY_MS)) {
        // Scanning takes the portal off its channel for a few seconds, so
        // leave longer gaps while a phone is connected to it.
        wifiScanAps(g_settings.wifiSsid);
        g_wifiRound = true;
      }
      break;

    case Mode::Online:
      // Polls, reports and alerts run in netTask; this only watches Wi-Fi.
      if (WiFi.status() != WL_CONNECTED) {
        log("wifi lost");
        startApFallback();
      }
      break;
  }

  delay(10);                               // yield; the web server needs ticks
}
