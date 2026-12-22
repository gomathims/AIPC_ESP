#include "wifi_portal.h"

#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>
#include <ArduinoJson.h>
#include <Updater.h>
#include <time.h>
#include <sys/time.h>
#include <limits.h>
#include <esp8266_peri.h>   // RANDOM_REG32 (hardware RNG)
#include <coredecls.h>      // settimeofday_cb

#include "preference_management.h"
#include <LittleFS.h>

#include "meter_state.h"
#include "stm_ota.h"
#include "stm_version.h"      // main module firmware version (event frame)
#include "cloud_mqtt.h"
#include "event_log.h"
#include "debug_log.h"
#include "protection.h"
#include "time_util.h"
#include "cumulative_energy.h"
#include "ws_events.h"
#include "heavy_load.h"

// web_content.h / web_mappings.h are generated at build time by webgen.py from
// data/. web_mappings.h DEFINES the maps (stringMap / binaryMap), so it must be
// included in exactly ONE translation unit.
#include "web_mappings.h"

// ----------------------------------------------------------------------------
// Configuration
// ----------------------------------------------------------------------------
static const IPAddress AP_IP(192, 168, 4, 1);
static const IPAddress AP_SUBNET(255, 255, 255, 0);

#define STA_CONNECT_TIMEOUT_MS 15000UL
#define STA_POLL_INTERVAL_MS     500UL
#define AP_RETRY_INTERVAL_MS   30000UL
#define WIFI_CHECK_INTERVAL_MS 15000UL
#define NTP_RESYNC_INTERVAL_MS 3600000UL   // re-sync NTP hourly while connected

// ----------------------------------------------------------------------------
// State
// ----------------------------------------------------------------------------
static ESP8266WebServer server(80);

// 'A' = AP fallback, 'C' = connecting to STA, 'W' = connected to STA
static char wiFiMode = 'A';
static bool timeSynced = false;

static unsigned long staConnectStart = 0;
static unsigned long lastStaPoll = 0;
static unsigned long lastServiceTick = 0;
static unsigned long lastNtpSync = 0;

// Main module RTC sync. The time is sent to the STM (main.cpp timeSyncUartSend via
// `timesynced`) ONLY at: user login, the first NTP answer after WiFi connects, and
// hourly after that while connected. SNTP's own background re-syncs don't send it.
static volatile bool ntpSynced = false;         // ESP clock has internet (NTP) time
static volatile bool rtcSendOnNtp = false;      // armed on WiFi connect
static volatile unsigned long rtcSetAt = 0;     // millis() of the last send to the STM
static volatile bool ntpLogPending = false;     // debug-log the first NTP answer (from loop, not the callback)

// reason: DebugRtcReason (login / internet connect / hourly), shown in the debug log
// when main.cpp actually sends the time.
static void requestRtcSync(uint8_t reason) {
    timeSyncReason = reason;
    timesynced = true;
    rtcSetAt = millis();
}

static void onTimeSet(bool fromSntp) {
    if (!fromSntp) return;           // browser-set time is not internet time
    ntpSynced = true;
    if (rtcSendOnNtp) {              // internet just connected: send once
        rtcSendOnNtp = false;
        ntpLogPending = true;
        requestRtcSync(DBG_RTC_INTERNET);
    }
}

bool portalNtpSynced()            { return ntpSynced; }
unsigned long portalRtcSetAt()    { return rtcSetAt; }

// OTA (web upload): reboot is deferred out of the request handler.
static volatile bool otaRebootPending = false;
static unsigned long otaRebootAt = 0;
static bool otaAuthOk = false;

static String apName() { return String(deviceName) + "_AP"; }

// ----------------------------------------------------------------------------
// WebSession / PIN authentication
// ----------------------------------------------------------------------------
#define MAX_SESSIONS 4
#define SESSION_TTL_MS (30UL * 60UL * 1000UL)
#define SESSION_COOKIE "eviqsid"

struct WebSession {
    uint32_t token;
    unsigned long expiry;
    bool active;
};
static WebSession webSessions[MAX_SESSIONS];

static uint32_t randomToken() {
    uint32_t t = RANDOM_REG32;   // ESP8266 hardware RNG
    return t ? t : 1;
}

static uint32_t createSession() {
    unsigned long now = millis();
    int slot = 0;
    unsigned long oldest = ULONG_MAX;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (!webSessions[i].active || now > webSessions[i].expiry) { slot = i; break; }
        if (webSessions[i].expiry < oldest) { oldest = webSessions[i].expiry; slot = i; }
    }
    webSessions[slot].token = randomToken();
    webSessions[slot].expiry = now + SESSION_TTL_MS;
    webSessions[slot].active = true;
    return webSessions[slot].token;
}

static bool tokenValid(uint32_t tok) {
    if (tok == 0) return false;
    unsigned long now = millis();
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (webSessions[i].active && webSessions[i].token == tok && now <= webSessions[i].expiry) {
            webSessions[i].expiry = now + SESSION_TTL_MS;
            return true;
        }
    }
    return false;
}

static void invalidateToken(uint32_t tok) {
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (webSessions[i].token == tok) webSessions[i].active = false;
    }
}

static uint32_t parseCookieToken(const String &c) {
    int i = c.indexOf(SESSION_COOKIE "=");
    if (i < 0) return 0;
    i += strlen(SESSION_COOKIE) + 1;
    int e = c.indexOf(';', i);
    String v = (e < 0) ? c.substring(i) : c.substring(i, e);
    v.trim();
    return (uint32_t)strtoul(v.c_str(), nullptr, 10);
}

static uint32_t cookieToken() {
    if (!server.hasHeader("Cookie")) return 0;
    return parseCookieToken(server.header("Cookie"));
}

static bool isAuthed() { return tokenValid(cookieToken()); }

bool portalSessionValid(uint32_t sid) {
    return tokenValid(sid);
}

static bool requireAuth() {
    if (!isAuthed()) {
        server.send(401, "text/plain", "Unauthorized");
        return false;
    }
    return true;
}

// Parse the JSON body of the current request. Returns false (and sends 400) on error.
static bool readJsonBody(JsonDocument &doc) {
    String body = server.arg("plain");
    if (deserializeJson(doc, body)) {
        server.send(400, "text/plain", "Invalid JSON");
        return false;
    }
    return true;
}

// ----------------------------------------------------------------------------
// Time (system clock + NTP)
// ----------------------------------------------------------------------------
static void setRtcFromEpoch(uint32_t localEpoch) {
    if (localEpoch < TS_VALID_MIN) return;
    // Clock is read as local time (TZ=GMT_OFFSET). Store UTC = localWall - offset so
    // localtime() yields the browser's wall-clock even before NTP syncs.
    struct timeval tv;
    tv.tv_sec = (time_t)localEpoch - GMT_OFFSET_SEC;
    tv.tv_usec = 0;
    settimeofday(&tv, nullptr);   // sent to the STM by onLogin's requestRtcSync()
}

static void startNtpSync() {
    configTime(GMT_OFFSET_SEC, DST_OFFSET_SEC, "pool.ntp.org", "time.nist.gov", "time.google.com");
    // The main module RTC is not sent the time here, at the request: see onTimeSet()
    // (first answer after connect) and the hourly send in serviceWiFiPortal().
}

static String getDeviceTimeString() {
    struct tm t;
    if (!localTimeNow(&t)) return String("");
    char buf[24];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &t);
    return String(buf);
}

// STM32 RTC time from the metering frame. The STM RTC holds IST wall-clock (it adds
// +19800 s when set) and mktime()s it as UTC, so curTime is already a "local epoch":
// format it with gmtime_r(), NOT localtime_r(), or the +5:30 offset is applied twice.
static String getStmTimeString() {
    time_t e = curTime;
    if (e < (time_t)TS_VALID_MIN) return String("");   // no valid frame / STM clock unset
    struct tm t;
    gmtime_r(&e, &t);
    char buf[28];
    strftime(buf, sizeof(buf), "%Y-%m-%d / %H:%M:%S", &t);   // e.g. 2026-11-16 / 14:05:09
    return String(buf);
}

// ----------------------------------------------------------------------------
// Static file serving (from PROGMEM maps in web_mappings.h)
// ----------------------------------------------------------------------------
static String getMimeType(const String &path) {
    if (path.endsWith(".html") || path.endsWith(".htm")) return "text/html";
    if (path.endsWith(".css")) return "text/css";
    if (path.endsWith(".js")) return "application/javascript";
    if (path.endsWith(".png")) return "image/png";
    if (path.endsWith(".svg")) return "image/svg+xml";
    if (path.endsWith(".jpg") || path.endsWith(".jpeg")) return "image/jpeg";
    if (path.endsWith(".ico")) return "image/x-icon";
    return "text/plain";
}

static void handleStaticRequest() {
    String path = server.uri();
    if (path == "/" || path.isEmpty()) path = "/index.html";
    if (path.startsWith("/")) path = path.substring(1);

    // Dashboard + log require login; everything else is public so login can render.
    if ((path == "index.html" || path == "log.html" || path == "debug.html") && !isAuthed()) {
        path = "login.html";
    }

    auto txt = stringMap.find(path);
    if (txt != stringMap.end()) {
        server.send_P(200, getMimeType(path).c_str(), txt->second);
        return;
    }

    auto bin = binaryMap.find(path);
    if (bin != binaryMap.end()) {
        server.sendHeader("Cache-Control", "max-age=31536000, public");
        server.send_P(200, getMimeType(path).c_str(), (const char *)bin->second.data, bin->second.length);
        return;
    }

    server.send(404, "text/html", "<h1>404 Not Found</h1>");
}

// ----------------------------------------------------------------------------
// JSON endpoints
// ----------------------------------------------------------------------------
String portalReadingsJson() {
    JsonDocument doc;
    doc["v1"] = round(voltL1 * 10.0) / 10.0;
    doc["v2"] = round(voltL2 * 10.0) / 10.0;
    doc["v3"] = round(voltL3 * 10.0) / 10.0;
    doc["i1"] = round(curL1 * 100.0) / 100.0;
    doc["i2"] = round(curL2 * 100.0) / 100.0;
    doc["i3"] = round(curL3 * 100.0) / 100.0;
    doc["p1"] = round(powL1 * 10.0) / 10.0;
    doc["p2"] = round(powL2 * 10.0) / 10.0;
    doc["p3"] = round(powL3 * 10.0) / 10.0;
    doc["e1"] = round(eneL1 * 1000.0) / 1000.0;
    doc["e2"] = round(eneL2 * 1000.0) / 1000.0;
    doc["e3"] = round(eneL3 * 1000.0) / 1000.0;
    // Inverter (4th channel)
    doc["v4"] = round(voltL4 * 10.0) / 10.0;
    doc["i4"] = round(curL4 * 100.0) / 100.0;
    doc["p4"] = round(powL4 * 10.0) / 10.0;
    doc["e4"] = round(eneL4 * 1000.0) / 1000.0;
    // Cumulative (lifetime) energy, kWh: L1, L2, L3, Inverter
    doc["c1"] = round(cumEnergy[0] * 1000.0) / 1000.0;
    doc["c2"] = round(cumEnergy[1] * 1000.0) / 1000.0;
    doc["c3"] = round(cumEnergy[2] * 1000.0) / 1000.0;
    doc["c4"] = round(cumEnergy[3] * 1000.0) / 1000.0;
    doc["batt"] = round(bateryVoltag * 10.0) / 10.0;
    doc["cf"] = contactorStatus;   // contactor feedback bits CF1..CF7
    doc["rs"] = (uint16_t)relayStatus;   // relay bits; aux bits pick the output-voltage source
    // doc["valid"] = (bool)meterDataValid;
    doc["time"] = getDeviceTimeString();
    doc["stmTime"] = getStmTimeString();
    doc["timeSynced"] = timeSynced;
    doc["relayStatus"] = relayStatus;
    doc["al"] = stmAlarm;   // overload / over-power alarm bits (meter_state.h)
    doc["stmVer"] = stmVersionString();   // main module firmware, "" until it reports one

    String out;
    serializeJson(doc, out);
    return out;
}

String portalWiFiStatusJson() {
    JsonDocument doc;
    doc["deviceName"] = deviceName;
    doc["wifiConfigured"] = isWiFiSet;
    doc["savedSSID"] = ssidBuffer;

    if (wiFiMode == 'W' && WiFi.status() == WL_CONNECTED) {
        doc["mode"] = "WIFI";
        doc["ssid"] = WiFi.SSID();
        doc["ip"] = WiFi.localIP().toString();
        doc["rssi"] = WiFi.RSSI();
    } else {
        doc["mode"] = "AP";
        doc["ssid"] = apName();
        doc["ip"] = WiFi.softAPIP().toString();
    }
    WiFiMode_t m = WiFi.getMode();
    doc["apActive"] = (m == WIFI_AP || m == WIFI_AP_STA);
    doc["apSSID"] = apName();
    doc["apIP"] = WiFi.softAPIP().toString();
    doc["apSecured"] = (strlen(apPassword) >= 8);
    doc["mac"] = WiFi.macAddress();
    doc["mdns"] = String(deviceName) + ".local";

    // Stored "IP Settings" (empty strings = automatic / DHCP), to refill the form.
    bool st = isStaticIPSet();
    doc["staticIP"] = st;
    doc["prefIP"] = st ? staStaticIP.toString() : "";
    doc["gwIP"]   = st ? staGateway.toString() : "";
    doc["sbMask"] = st ? staSubnet.toString() : "";
    doc["pDNS"]   = (st && uint32_t(staDns1)) ? staDns1.toString() : "";
    doc["sDNS"]   = (st && uint32_t(staDns2)) ? staDns2.toString() : "";

    String out;
    serializeJson(doc, out);
    return out;
}

// ---- POST handlers (sync; body via server.arg("plain")) --------------------
static void onSetWiFi() {
    if (!requireAuth()) return;
    JsonDocument doc; if (!readJsonBody(doc)) return;
    if (!verifyDevicePin(doc["authPin"] | "")) { server.send(403, "text/plain", "Incorrect PIN"); return; }
    const char *ssid = doc["ssid"] | "";
    const char *pass = doc["pass"] | "";
    if (strlen(ssid) == 0 || strlen(ssid) > 32 || strlen(pass) > 64) {
        server.send(400, "text/plain", "SSID required (<=32 chars), password <=64 chars");
        return;
    }
    // Optional fixed IP ("IP Settings"). Only touched when the page sends the
    // fields, so an older client posting just ssid/pass keeps the stored choice.
    // Validated BEFORE the credentials are saved, so a bad IP changes nothing.
    if (!doc["prefIP"].isNull()) {
        const char *err = saveStaticIP(doc["prefIP"] | "", doc["gwIP"] | "", doc["sbMask"] | "",
                                       doc["pDNS"] | "", doc["sDNS"] | "");
        if (err) { server.send(400, "text/plain", err); return; }
    }
    saveWifiCreds(ssid, pass);
    debugLog(DBG_SETTING, DBG_SET_WIFI);
    if (isStaticIPSet()) {
        server.send(200, "text/plain",
                    "WiFi saved. Connecting with fixed IP " + staStaticIP.toString() +
                    " - open http://" + staStaticIP.toString() + " on your network.");
    } else {
        server.send(200, "text/plain", "WiFi saved. Connecting...");
    }
}

static void onSetDeviceName() {
    if (!requireAuth()) return;
    JsonDocument doc; if (!readJsonBody(doc)) return;
    if (!verifyDevicePin(doc["authPin"] | "")) { server.send(403, "text/plain", "Incorrect PIN"); return; }
    if (!saveDeviceName(doc["name"] | "")) {
        server.send(400, "text/plain", "Name must be 4-20 characters");
        return;
    }
    debugLog(DBG_SETTING, DBG_SET_NAME);
    server.send(200, "text/plain", "Name saved. Restart to apply AP/mDNS name.");
}

static void onSetAPPassword() {
    if (!requireAuth()) return;
    JsonDocument doc; if (!readJsonBody(doc)) return;
    if (!verifyDevicePin(doc["authPin"] | "")) { server.send(403, "text/plain", "Incorrect PIN"); return; }
    if (!saveAPPassword(doc["pass"] | "")) {
        server.send(400, "text/plain", "AP password must be >=8 characters (or blank to disable)");
        return;
    }
    debugLog(DBG_SETTING, DBG_SET_AP_PASS);
    server.send(200, "text/plain", "AP password saved. Restart to apply.");
}

static void onSetPin() {
    if (!requireAuth()) return;
    JsonDocument doc; if (!readJsonBody(doc)) return;
    if (!verifyDevicePin(doc["authPin"] | "")) { server.send(403, "text/plain", "Current PIN is incorrect"); return; }
    if (!saveDevicePin(doc["pin"] | "")) { server.send(400, "text/plain", "New PIN must be 4 digits"); return; }
    debugLog(DBG_SETTING, DBG_SET_PIN);
    server.send(200, "text/plain", "PIN updated.");
}

static void onConnectCloud() {
    if (!requireAuth()) return;
    JsonDocument doc; if (!readJsonBody(doc)) return;
    if (!verifyDevicePin(doc["authPin"] | "")) { server.send(403, "text/plain", "Incorrect PIN"); return; }
    const char *email = doc["email"] | "";
    if (strlen(email) < 5 || strchr(email, '@') == nullptr) {
        server.send(400, "text/plain", "Enter a valid email address.");
        return;
    }
    if (!portalWiFiConnected()) {
        server.send(400, "text/plain", "Please connect the device to WiFi first.");
        return;
    }
    cloudRequestConnect(String(email));
    server.send(200, "text/plain", "Registering with cloud… watch the status below.");
}

static void onPauseCloud() {
    if (!requireAuth()) return;
    JsonDocument doc; if (!readJsonBody(doc)) return;
    if (!verifyDevicePin(doc["authPin"] | "")) { server.send(403, "text/plain", "Incorrect PIN"); return; }
    cloudDisconnect();
    debugLog(DBG_CLOUD_REMOVED);
    server.send(200, "text/plain", "Successfully disconnected from the cloud");
}

static void onDisableWiFi() {
    if (!requireAuth()) return;
    JsonDocument doc; if (!readJsonBody(doc)) return;
    if (!verifyDevicePin(doc["authPin"] | "")) { server.send(403, "text/plain", "Incorrect PIN"); return; }
    clearWifiCreds();
    debugLog(DBG_SETTING, DBG_SET_WIFI_OFF);
    server.send(200, "text/plain", "WiFi disconnected. Switched to Access Point mode.");
}

static void onLogout() {
    if (!requireAuth()) return;
    JsonDocument doc; if (!readJsonBody(doc)) return;
    if (!verifyDevicePin(doc["authPin"] | "")) { server.send(403, "text/plain", "Incorrect PIN"); return; }
    invalidateToken(cookieToken());
    debugLog(DBG_LOGOUT);
    server.sendHeader("Set-Cookie", String(SESSION_COOKIE) + "=; Path=/; Max-Age=0");
    server.send(200, "text/plain", "OK");
}

static void onClearLogs() {
    if (!requireAuth()) return;
    JsonDocument doc; if (!readJsonBody(doc)) return;
    if (!verifyDevicePin(doc["authPin"] | "")) { server.send(403, "text/plain", "Incorrect PIN"); return; }
    clearEventLog();
    debugLog(DBG_LOG_CLEARED, 0);
    server.send(200, "text/plain", "Logs cleared.");
}

static void onResetEnergy() {
    if (!requireAuth()) return;
    JsonDocument doc; if (!readJsonBody(doc)) return;
    if (!verifyDevicePin(doc["authPin"] | "")) { server.send(403, "text/plain", "Incorrect PIN"); return; }
    resetCumulativeEnergy();
    debugLog(DBG_ENERGY_RESET);
    wsPushReadingsNow();   // show the zeroed totals on the dashboard straight away
    server.send(200, "text/plain", "Cumulative energy reset to 0.");
}

// User confirmed the load is reduced (changeover / inverter alert): tell the STM.
static void onAckAlert() {
    if (!requireAuth()) return;
    JsonDocument doc; if (!readJsonBody(doc)) return;
    if (!verifyDevicePin(doc["authPin"] | "")) { server.send(403, "text/plain", "Incorrect PIN"); return; }
    if (!meterDataValid || millis() - meterLastUpdate > 5000UL) {
        server.send(503, "text/plain", "No data from the main module. Try again.");
        return;
    }
    if (!(stmAlarm & (3u << 11))) { server.send(409, "text/plain", "The alert is already cleared."); return; }
    userFlags |= USER_FLAG_ACK;
    debugLog(DBG_ACK_ALERT);
    userFlagsSend = true;      // sent from loop()
    server.send(200, "text/plain", "Acknowledgement sent.");
}

// User reduced the load after an overload trip: ask the STM to reset the trip
// (userFlags bit1, sent in the same frame as the changeover acknowledgement).
static void onResetOverload() {
    if (!requireAuth()) return;
    JsonDocument doc; if (!readJsonBody(doc)) return;
    if (!verifyDevicePin(doc["authPin"] | "")) { server.send(403, "text/plain", "Incorrect PIN"); return; }
    if (!meterDataValid || millis() - meterLastUpdate > 5000UL) {
        server.send(503, "text/plain", "No data from the main module. Try again.");
        return;
    }
    if (!(stmAlarm & 0x7FFu)) { server.send(409, "text/plain", "No overload trip to reset."); return; }  // bits 0..10
    userFlags |= USER_FLAG_OVL_RESET;
    debugLog(DBG_OVL_RESET);
    userFlagsSend = true;      // sent from loop()
    server.send(200, "text/plain", "Reset sent.");
}

// Restart the ESP (not the STM). Deferred like the OTA reboot so the reply gets out.
static void onRestart() {
    if (!requireAuth()) return;
    JsonDocument doc; if (!readJsonBody(doc)) return;
    if (!verifyDevicePin(doc["authPin"] | "")) { server.send(403, "text/plain", "Incorrect PIN"); return; }
    server.sendHeader("Connection", "close");
    debugLog(DBG_RESTART_REQ);
    server.send(200, "text/plain", "Restarting…");
    otaRebootPending = true;
    otaRebootAt = millis();
}

static void onSetProtection() {
    if (!requireAuth()) return;
    JsonDocument doc; if (!readJsonBody(doc)) return;
    if (!verifyDevicePin(doc["authPin"] | "")) { server.send(403, "text/plain", "Incorrect PIN"); return; }
    if (!saveProtectionFromJson(doc)) {
        server.send(400, "text/plain", "Invalid limits: High Voltage must be greater than Low Voltage, Overload current > 0, "
                                       "SuperSmart load less than the maximum power capacity (1-20000 W), a SuperSmart chosen with Scan, and its 4-digit PIN.");
        return;
    }
    debugLog(DBG_SETTING, DBG_SET_PROTECTION);
    server.send(200, "text/plain", "Protection settings saved.");
}

static void onLogin() {
    JsonDocument doc;
    String body = server.arg("plain");
    if (deserializeJson(doc, body)) {
        server.send(400, "application/json", "{\"success\":false,\"message\":\"Invalid request\"}");
        return;
    }
    if (!verifyDevicePin(doc["devicePin"] | "")) {
        debugLog(DBG_LOGIN_FAIL);
        server.send(200, "application/json", "{\"success\":false,\"message\":\"Incorrect PIN\"}");
        return;
    }
    // Seed the clock from the browser if it isn't set yet (offline / no NTP).
    struct tm chk;
    if (!localTimeNow(&chk)) {
        setRtcFromEpoch((uint32_t)(doc["localEpoch"] | 0));
    }
    debugLog(DBG_LOGIN_OK);
    requestRtcSync(DBG_RTC_LOGIN);   // RTC sync trigger 1: user login (after a correct PIN)
    uint32_t tok = createSession();
    String cookie = String(SESSION_COOKIE) + "=" + String(tok) + "; Path=/; Max-Age=1800; SameSite=Lax";
    server.sendHeader("Set-Cookie", cookie);
    server.send(200, "application/json", "{\"success\":true}");

}

static void onScanNetworks() {
    if (!requireAuth()) return;
    int n = WiFi.scanComplete();
    if (n == WIFI_SCAN_RUNNING) {
        server.send(200, "application/json", "{\"status\":\"scanning\"}");
        return;
    }
    if (n == WIFI_SCAN_FAILED) {
        WiFi.scanNetworks(true);   // async
        server.send(200, "application/json", "{\"status\":\"scanning\"}");
        return;
    }
    JsonDocument doc;
    doc["status"] = "done";
    JsonArray arr = doc["networks"].to<JsonArray>();
    for (int i = 0; i < n && i < 20; i++) {
        JsonObject o = arr.add<JsonObject>();
        o["ssid"] = WiFi.SSID(i);
        o["rssi"] = WiFi.RSSI(i);
        o["secure"] = (WiFi.encryptionType(i) != ENC_TYPE_NONE);
    }
    String out;
    serializeJson(doc, out);
    WiFi.scanDelete();
    server.send(200, "application/json", out);
}

// ---- OTA firmware upload (multipart, field "firmware") ---------------------
static void handleOtaUpload() {
    HTTPUpload &up = server.upload();
    if (up.status == UPLOAD_FILE_START) {
        bool pinOk = server.hasArg("authPin") && verifyDevicePin(server.arg("authPin").c_str());
        otaAuthOk = isAuthed() && pinOk;
        if (!otaAuthOk) { Serial.println("[OTA] unauthorized upload rejected"); return; }
        debugLog(DBG_OTA, DBG_OTA_WEB_START, (int32_t)up.totalSize);
        uint32_t maxSketch = (ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000;
        if (!Update.begin(maxSketch)) Update.printError(Serial);
    } else if (up.status == UPLOAD_FILE_WRITE) {
        if (!otaAuthOk) return;
        if (Update.write(up.buf, up.currentSize) != up.currentSize) Update.printError(Serial);
    } else if (up.status == UPLOAD_FILE_END) {
        if (!otaAuthOk) return;
        if (Update.end(true)) {
            Serial.printf("[OTA] success: %u bytes\n", up.totalSize);
        } else {
            Update.printError(Serial);
        }
    }
    yield();
}

// ---- STM32 firmware upload (multipart, field "firmware") -------------------
// Staged to LittleFS first, then flashed over the metering UART once the whole
// image has arrived — the AN3155 transfer cannot be interleaved with the HTTP
// upload because it needs exclusive use of the port.
#define STM_FW_PATH "/stm32fw.bin"

static bool stmUploadAuthOk = false;
static bool stmUploadSameVer = false;   // file name has the version the main module runs
static File stmFwFile;

static void handleSTM32Upload() {
    HTTPUpload &up = server.upload();
    if (up.status == UPLOAD_FILE_START) {
        bool pinOk = server.hasArg("authPin") && verifyDevicePin(server.arg("authPin").c_str());
        stmUploadAuthOk = isAuthed() && pinOk;
        stmUploadSameVer = false;
        if (!stmUploadAuthOk) return;
        // A .bin does not say its version, but its name may (e.g. AIPC_STM_v1.0.1.bin).
        // If that is the version the main module already runs, there is nothing to do.
        uint32_t fileVer;
        if (stmVersionKnown() && parseFwVersion(up.filename.c_str(), fileVer) &&
            fileVer == stmVersionRaw()) {
            stmUploadSameVer = true;
            debugLog(DBG_OTA, DBG_OTA_STM_SAME, (int32_t)fileVer);
            return;
        }
        debugLog(DBG_OTA, DBG_OTA_STM_WEB_START, 0);
        if (stmFwFile) stmFwFile.close();   // a previous upload that never reached _END
        LittleFS.remove(STM_FW_PATH);
        stmFwFile = LittleFS.open(STM_FW_PATH, "w");
    } else if (up.status == UPLOAD_FILE_WRITE) {
        if (!stmUploadAuthOk || stmUploadSameVer || !stmFwFile) return;
        stmFwFile.write(up.buf, up.currentSize);
    } else if (up.status == UPLOAD_FILE_END) {
        if (stmFwFile) stmFwFile.close();
    }
    yield();
}

static void onSTM32UploadFinished() {
    if (!stmUploadAuthOk) {
        debugLog(DBG_OTA, DBG_OTA_WEB_PIN, 2);
        server.send(403, "text/plain", "Incorrect PIN or unauthorized");
        return;
    }
    if (stmUploadSameVer) {
        String v = stmVersionString();
        server.send(409, "text/plain", "The main module is already running v" + v +
                    " - this file has the same version. Nothing to update.");
        return;
    }
    // Blocking: handshake, switch to 8E1, erase, stream, GO, restore 8N1.
    StmOtaResult r = stmOtaFlashFromFile(STM_FW_PATH);
    LittleFS.remove(STM_FW_PATH);   // don't leave a stale image in the filesystem
    debugLog(DBG_OTA, DBG_OTA_STM, (int32_t)r);

    server.sendHeader("Connection", "close");
    server.send(r == STM_OTA_OK ? 200 : 500, "text/plain", stmOtaResultName(r));
}

static void onOtaFinished() {
    bool ok = otaAuthOk && !Update.hasError();
    if (!otaAuthOk) {
        debugLog(DBG_OTA, DBG_OTA_WEB_PIN, 1);
        server.send(403, "text/plain", "Incorrect PIN or unauthorized");
        return;
    }
    server.sendHeader("Connection", "close");
    debugLog(DBG_OTA, DBG_OTA_WEB, ok ? 1 : 0);
    server.send(ok ? 200 : 500, "text/plain", ok ? "Update OK" : "Update failed");
    if (ok) { otaRebootPending = true; otaRebootAt = millis(); }
}

static void registerRoutes() {
    // Live readings + WiFi/cloud status are pushed over the WebSocket on port 81
    // (ws_events.cpp). Logs and protection settings stay on these HTTP APIs.
    // deviceName stays: the login page needs it before a session exists.
    server.on("/api/getLogs", HTTP_GET, []() {
        if (!requireAuth()) return;
        // ?page=N[&size=50] -> one page (log.html). No page arg -> newest 150 (home tab).
        if (server.hasArg("page")) {
            uint32_t page = (uint32_t)server.arg("page").toInt();
            uint32_t size = server.hasArg("size") ? (uint32_t)server.arg("size").toInt() : 50;
            server.send(200, "application/json", getLogsPageJson(page, size));
            return;
        }
        server.send(200, "application/json", getLogsJson());
    });
    server.on("/api/getDebugLogs", HTTP_GET, []() {
        if (!requireAuth()) return;
        uint32_t page = server.hasArg("page") ? (uint32_t)server.arg("page").toInt() : 0;
        uint32_t size = server.hasArg("size") ? (uint32_t)server.arg("size").toInt() : 50;
        server.send(200, "application/json", getDebugLogsPageJson(page, size));
    });
    server.on("/api/getProtection", HTTP_GET, []() {
        if (!requireAuth()) return;
        server.send(200, "application/json", getProtectionJson());
    });
    // Heavy load "Scan" button: list EVIQtech devices on the same router (~1.5 s).
    server.on("/api/scanEviqtech", HTTP_GET, []() {
        if (!requireAuth()) return;
        server.send(200, "application/json", heavyLoadScanJson());
    });
    server.on("/api/deviceName", HTTP_GET, []() {
        server.send(200, "text/plain", deviceName);
    });
    server.on("/api/scanNetworks", HTTP_GET, onScanNetworks);
    server.on("/api/clearLogs", HTTP_POST, onClearLogs);
    server.on("/api/setProtection", HTTP_POST, onSetProtection);
    server.on("/api/resetEnergy", HTTP_POST, onResetEnergy);
    server.on("/api/ackAlert", HTTP_POST, onAckAlert);
    server.on("/api/resetOverload", HTTP_POST, onResetOverload);
    server.on("/api/restart", HTTP_POST, onRestart);
    server.on("/api/connectCloud", HTTP_POST, onConnectCloud);
    server.on("/api/pauseCloud", HTTP_POST, onPauseCloud);
    server.on("/api/login", HTTP_POST, onLogin);
    server.on("/api/logout", HTTP_POST, onLogout);
    server.on("/api/disableWiFi", HTTP_POST, onDisableWiFi);
    server.on("/api/setWiFi", HTTP_POST, onSetWiFi);
    server.on("/api/setDeviceName", HTTP_POST, onSetDeviceName);
    server.on("/api/setAPPassword", HTTP_POST, onSetAPPassword);
    server.on("/api/setPin", HTTP_POST, onSetPin);

    server.on("/updateSystem", HTTP_POST, onOtaFinished, handleOtaUpload);
    server.on("/updateSTM32", HTTP_POST, onSTM32UploadFinished, handleSTM32Upload);
    // Stage 2: install what stage 1 staged into the front-end's bank 2.
    server.on("/applySTM32", HTTP_POST, []() {
        if (!requireAuth()) return;
        if (!server.hasArg("authPin") || !verifyDevicePin(server.arg("authPin").c_str())) {
            server.send(403, "text/plain", "Incorrect PIN");
            return;
        }
        StmOtaResult r = stmOtaApply();
        debugLog(DBG_OTA, DBG_OTA_STM_APPLY, (int32_t)r);
        server.sendHeader("Connection", "close");
        server.send(r == STM_OTA_OK ? 200 : 500, "text/plain", stmOtaResultName(r));
    });
    server.on("/api/getSTM32OtaStatus", HTTP_GET, []() {
        if (!requireAuth()) return;
        JsonDocument doc;
        doc["inProgress"] = (bool)stmOtaInProgress;
        doc["progress"] = stmOtaProgress;
        doc["message"] = stmOtaMessage;
        // Main module firmware version and a counter that goes up with every event frame
        // carrying it: the page reads both before an update and watches them after it.
        doc["version"] = stmVersionString();
        doc["versionSeq"] = stmVersionSeq();
        String out;
        serializeJson(doc, out);
        server.send(200, "application/json", out);
    });

    server.onNotFound(handleStaticRequest);
}

// ----------------------------------------------------------------------------
// WiFi lifecycle
// ----------------------------------------------------------------------------
static void startMDNS() {
    MDNS.end();
    if (MDNS.begin(deviceName)) {
        MDNS.addService("http", "tcp", 80);
        MDNS.addService("eviqtech", "tcp", 80);
        String ipStr = (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString()
                                                        : WiFi.softAPIP().toString();
        String txt = "ip=" + ipStr + ",mfr=EVIQTech,id=" + WiFi.macAddress() +
                     ",apip=" + WiFi.softAPIP().toString();
        MDNS.addServiceTxt("eviqtech", "tcp", "meta", txt.c_str());
        // Serial.printf("mDNS started: http://%s.local\n", deviceName);
    } else {
        Serial.println("Error setting up MDNS responder!");
    }
}

static void bringUpAP() {
    WiFi.softAPConfig(AP_IP, AP_IP, AP_SUBNET);
    if (isAPPassSet) {
        WiFi.softAP(apName().c_str(), apPassword);
    } else {
        WiFi.softAP(apName().c_str());
    }
}

static void startAPMode() {
    WiFi.mode(WIFI_AP);
    bringUpAP();
    wiFiMode = 'A';
    startMDNS();
}

// Debug log: one "connecting" and one "failed" row per outage, not one per 30 s retry.
static bool staTryLogged = false, staFailLogged = false;

static void beginSTA() {
    if (!isWiFiSet) return;
    if (!staTryLogged) { staTryLogged = true; debugLog(DBG_WIFI_CONNECTING); }
    cloudLogf("[WiFi] connecting to '%s'...", ssidBuffer);
    WiFi.mode(WIFI_AP_STA);
    bringUpAP();
    if (isStaticIPSet()) {
        // Fixed IP: same defaults as SuperSmart when mask / DNS were left empty.
        IPAddress mask = uint32_t(staSubnet) ? staSubnet : IPAddress(255, 255, 255, 0);
        IPAddress d1 = uint32_t(staDns1) ? staDns1 : IPAddress(8, 8, 8, 8);
        IPAddress d2 = uint32_t(staDns2) ? staDns2 : IPAddress(1, 1, 1, 1);
        WiFi.config(staStaticIP, staGateway, mask, d1, d2);
        cloudLogf("[WiFi] fixed IP %s gw %s", staStaticIP.toString().c_str(), staGateway.toString().c_str());
    } else {
        // All-zero config re-enables DHCP (needed after switching back from a fixed IP).
        WiFi.config(IPAddress(0, 0, 0, 0), IPAddress(0, 0, 0, 0), IPAddress(0, 0, 0, 0));
    }
    WiFi.begin(ssidBuffer, wifiPassBuffer);
    wiFiMode = 'C';
    staConnectStart = millis();
    lastStaPoll = millis();
}

static void onStaConnected() {
    wiFiMode = 'W';
    // Keep the SoftAP up IN PARALLEL with the station link.
    WiFi.mode(WIFI_AP_STA);
    cloudLogf("[WiFi] connected: ip=%s rssi=%d (AP kept on)", WiFi.localIP().toString().c_str(), WiFi.RSSI());
    debugLog(DBG_WIFI_CONNECTED, 0, WiFi.RSSI());
    staTryLogged = false;
    staFailLogged = false;
    startMDNS();
    rtcSendOnNtp = true;   // RTC sync trigger 2: first NTP answer after connecting
    startNtpSync();
    timeSynced = true;
    lastNtpSync = millis();
}

void initWiFiPortal() {
    WiFi.persistent(false);
    settimeofday_cb(onTimeSet);   // tells when internet (NTP) time has really arrived

    server.collectHeaders("Cookie");   // capture the Cookie header for session auth
    registerRoutes();

    startAPMode();
    debugLog(DBG_AP_STARTED, isAPPassSet ? 1 : 0);
    if (isWiFiSet) beginSTA();

    server.begin();
}

// The SoftAP stays up: switching the WiFi mode could drop the station link the
// download is using.
void portalPauseForOta() {
    server.stop();   // closes the listening socket and any open page request
}

void portalResumeAfterOta() {
    server.begin();
}

bool portalWiFiConnected() {
    return wiFiMode == 'W' && WiFi.status() == WL_CONNECTED;
}

void serviceWiFiPortal() {
    server.handleClient();
    MDNS.update();
    serviceHeavyLoad();   // heavy load management via SuperSmart (no-op when off)

    unsigned long now = millis();

    if (otaRebootPending && (now - otaRebootAt > 800)) {
        saveCumulativeEnergy();   // don't lose up to an hour of energy on a planned reboot
        delay(50);
        ESP.restart();
    }

    if (ntpLogPending) {             // set in the SNTP callback; flash is written here
        ntpLogPending = false;
        debugLog(DBG_NTP_OK);
    }

    if (isWifiChanged) {
        isWifiChanged = false;
        staTryLogged = false;        // new network: log its first attempt again
        staFailLogged = false;
        if (isWiFiSet) beginSTA();
        else startAPMode();
        return;
    }

    if (wiFiMode == 'C') {
        if (now - lastStaPoll >= STA_POLL_INTERVAL_MS) {
            lastStaPoll = now;
            if (WiFi.status() == WL_CONNECTED) {
                onStaConnected();
            } else if (now - staConnectStart > STA_CONNECT_TIMEOUT_MS) {
                cloudLog("[WiFi] STA connect timed out -> AP fallback");
                if (!staFailLogged) { staFailLogged = true; debugLog(DBG_WIFI_FAILED, (uint8_t)WiFi.status()); }
                startAPMode();
            }
        }
        return;
    }

    if (now - lastServiceTick < WIFI_CHECK_INTERVAL_MS) return;
    lastServiceTick = now;

    if (wiFiMode == 'W') {
        if (WiFi.status() != WL_CONNECTED) {
            cloudLog("[WiFi] link lost -> reconnecting");
            debugLog(DBG_WIFI_LOST);
            beginSTA();
        } else if (now - lastNtpSync >= NTP_RESYNC_INTERVAL_MS) {
            startNtpSync();
            lastNtpSync = now;
            // RTC sync trigger 3: hourly while connected (the ESP clock is internet time).
            if (ntpSynced) requestRtcSync(DBG_RTC_HOURLY);
        }
    } else if (wiFiMode == 'A') {
        static unsigned long lastApRetry = 0;
        if (isWiFiSet && (now - lastApRetry > AP_RETRY_INTERVAL_MS)) {
            lastApRetry = now;
            beginSTA();
        }
    }
}
