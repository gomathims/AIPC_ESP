#include "cloud_mqtt.h"

#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <ESP8266HTTPClient.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include <stdarg.h>

#include "prefs_store.h"             // LittleFS-backed Preferences shim
#include "debug_log.h"
#include "preference_management.h"   // deviceName
#include "meter_state.h"
#include "cumulative_energy.h"
#include "wifi_portal.h"             // portalWiFiConnected()
#include "letsencrypt_ca.h"          // LETSENCRYPT_ISRG_ROOT_X1
#include "ota_update.h"              // processOTASharedAttributes / handleStartOTARpc
#include "time_util.h"               // GMT_OFFSET_SEC / TS_VALID_MIN

// ---- Cloud endpoints (overridable via build_flags in platformio.ini) ----
#ifndef THINGSBOARD_SERVER_URL
#define THINGSBOARD_SERVER_URL "https://iot.eviqtech.com"
#endif
#ifndef THINGSBOARD_REGISTER_URI
#define THINGSBOARD_REGISTER_URI "/api/device/registerDevice"
#endif
#ifndef THINGSBOARD_MQTT
#define THINGSBOARD_MQTT "iot.eviqtech.com"
#endif
#ifndef CLOUD_DEVICE_TYPE
#define CLOUD_DEVICE_TYPE "SuperSmart"
#endif

#define MQTT_PORT 1883
#define TELEMETRY_TOPIC "v1/devices/me/telemetry"
#define ATTRIBUTES_TOPIC "v1/devices/me/attributes"
#define TELEMETRY_INTERVAL_MS 10000UL
#define MQTT_BACKOFF_MIN 1000UL
#define MQTT_BACKOFF_MAX 60000UL

// ---- Cloud log streaming (ThingsBoard "log" telemetry key) -----------------
#define LOG_QUEUE_MAX     16
#define LOG_MSG_MAX       200
#define LOG_FLUSH_MIN_MS  200UL
#define LOG_TS_VALID_MIN  1700000000UL

#if defined(FIRMWARE_MAJOR) && defined(FIRMWARE_MINOR) && defined(FIRMWARE_PATCH)
#define CL_FW_VER (String(FIRMWARE_MAJOR) + "." + String(FIRMWARE_MINOR) + "." + String(FIRMWARE_PATCH))
#else
#define CL_FW_VER String("1.0.0")
#endif

static Preferences cloudPrefs;
static const char *CL_NS = "cloud";

static char cloudEmail[121] = {0};
static char cloudToken[64] = {0};
static bool cloudEnabled = false;

static volatile bool registerPending = false;
static String pendingEmail = "";
static String cloudStatusMsg = "Not connected to cloud.";

static WiFiClient mqttNet;
static PubSubClient mqttClient(mqttNet);

static unsigned long lastTelemetry = 0;
static unsigned long mqttNextRetry = 0;
static unsigned long mqttBackoff = MQTT_BACKOFF_MIN;

// Cloud log ring buffer (single producer: the loop() task).
static String logQueue[LOG_QUEUE_MAX];
static uint8_t logHead = 0;
static uint8_t logCount = 0;
static uint32_t logDropped = 0;
static unsigned long lastLogFlush = 0;
static uint64_t lastLogTs = 0;
#define RTC_SETTLE_MS 15000UL   // after the time is sent to the RTC: don't judge it yet

// ---- Low-level access + inbound MQTT for the OTA module --------------------
bool cloudIsConnected()        { return mqttClient.connected(); }
const char *cloudAccessToken() { return cloudToken; }
bool cloudPublish(const char *topic, const char *payload) {
    return mqttClient.connected() && mqttClient.publish(topic, payload);
}

static void onMqttMessage(char *topic, byte *payload, unsigned int len) {
    JsonDocument doc;
    if (deserializeJson(doc, payload, len)) return;

    String t(topic);
    if (t == ATTRIBUTES_TOPIC || t.startsWith("v1/devices/me/attributes/response/")) {
        processOTASharedAttributes(doc);
    } else if (t.startsWith("v1/devices/me/rpc/request/")) {
        const char *method = doc["method"] | "";
        String reqId = t.substring(strlen("v1/devices/me/rpc/request/"));
        if (strcmp(method, "startOTA") == 0) {             // WiFi module (ESP) firmware
            handleStartOTARpc(reqId);
        } else if (strcmp(method, "startStmOTA") == 0) {   // main module (STM) firmware
            handleStartStmOTARpc(reqId);
        } else if (strcmp(method, "getOtaStatus") == 0) {  // widget asks for a fresh status
            publishOTAAttributes();
            cloudPublish(("v1/devices/me/rpc/response/" + reqId).c_str(), "{\"success\":true}");
        }
    }
}

// ----------------------------------------------------------------------------
static void saveCloud() {
    cloudPrefs.begin(CL_NS, false);
    cloudPrefs.putString("email", cloudEmail);
    cloudPrefs.putString("token", cloudToken);
    cloudPrefs.putBool("enabled", cloudEnabled);
    cloudPrefs.end();
}

void initCloud() {
    cloudPrefs.begin(CL_NS, true);
    String e = cloudPrefs.getString("email", "");
    String t = cloudPrefs.getString("token", "");
    cloudEnabled = cloudPrefs.getBool("enabled", false);
    cloudPrefs.end();

    strncpy(cloudEmail, e.c_str(), sizeof(cloudEmail) - 1);
    cloudEmail[sizeof(cloudEmail) - 1] = '\0';
    strncpy(cloudToken, t.c_str(), sizeof(cloudToken) - 1);
    cloudToken[sizeof(cloudToken) - 1] = '\0';

    mqttClient.setServer(THINGSBOARD_MQTT, MQTT_PORT);
    mqttClient.setSocketTimeout(3);
    mqttClient.setKeepAlive(30);
    mqttClient.setBufferSize(1024);
    mqttClient.setCallback(onMqttMessage);

    if (cloudEnabled && strlen(cloudToken) > 0) {
        cloudStatusMsg = "Cloud configured. Connecting when online…";
    }
    cloudLogf("[BOOT] firmware %s starting (cloud %s)",
              CL_FW_VER.c_str(), cloudEnabled ? "enabled" : "not configured");
}

// Blocking HTTPS registration. Runs from serviceCloud() (loop context).
static bool registerDevice(const String &email) {
    if (!portalWiFiConnected()) {
        cloudStatusMsg = "Please connect the device to WiFi first.";
        return false;
    }
    // The registration response is not security-critical (it returns a device
    // token over a POST); to fit the BearSSL handshake in RAM alongside the web
    // server we skip chain validation. Switch to setTrustAnchors() if RAM allows.
    WiFiClientSecure secure;
    secure.setInsecure();
    secure.setBufferSizes(4096, 512);

    HTTPClient http;
    String url = String(THINGSBOARD_SERVER_URL) + THINGSBOARD_REGISTER_URI;
    if (!http.begin(secure, url)) {
        cloudStatusMsg = "There is a problem communicating with Server, Please try after sometime.";
        return false;
    }
    http.setTimeout(8000);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Mac_id", WiFi.macAddress());

    JsonDocument body;
    body["email"] = email;
    body["deviceName"] = deviceName;
    body["deviceType"] = CLOUD_DEVICE_TYPE;
    String payload;
    serializeJson(body, payload);

    int code = http.POST(payload);
    String resp = http.getString();
    http.end();
    cloudLogf("[CLOUD] device registration -> HTTP %d", code);
    debugLog(DBG_CLOUD_REGISTER, 0, code);

    String mac = WiFi.macAddress();
    if (code == 200 || code == 201 || code == 202) {
        JsonDocument doc;
        if (!deserializeJson(doc, resp) && doc["accessToken"].is<const char *>()) {
            strncpy(cloudToken, doc["accessToken"].as<const char *>(), sizeof(cloudToken) - 1);
            cloudToken[sizeof(cloudToken) - 1] = '\0';
            strncpy(cloudEmail, email.c_str(), sizeof(cloudEmail) - 1);
            cloudEmail[sizeof(cloudEmail) - 1] = '\0';
            cloudEnabled = true;
            saveCloud();
            mqttBackoff = MQTT_BACKOFF_MIN;
            mqttNextRetry = 0;
            if (code == 200) {
                cloudStatusMsg = "Cloud is connected. You will be getting an email, click on the link to "
                                 "activate your account.";
            } else if (code == 201) {
                cloudStatusMsg = "Cloud is connected to your existing account, You will be able to see the new "
                                 "device in your dashboard.";
            } else {
                cloudStatusMsg = "Cloud is reconnected to your existing account, Your device will sync data with cloud.";
            }
            return true;
        }
        cloudStatusMsg = "Error communicating with the server, please try again later";
        return false;
    } else if (code == 420) {
        cloudStatusMsg = "Device already registered with another email, Please contact EVIQtech support, with your device MAC address: " + mac;
    } else if (code == 400) {
        cloudStatusMsg = "Device is not registered with the server, Please contact EVIQtech support, with your device MAC address: " + mac;
    } else if (code == 409) {
        cloudStatusMsg = "Not able to register with this email, Please try with another email, if the problem persists, please contact EVIQtech support, with your device MAC address: " + mac;
    } else {
        cloudStatusMsg = "There is a problem communicating with Server, Please try after sometime, if the problem persists, please contact EVIQtech support, with your device MAC address: " + mac;
    }
    return false;
}

static void publishAttributes() {
    JsonDocument doc;
    doc["deviceName"] = deviceName;
    doc["deviceType"] = CLOUD_DEVICE_TYPE;
    doc["firmwareVersion"] = CL_FW_VER;
    String out;
    serializeJson(doc, out);
    mqttClient.publish(ATTRIBUTES_TOPIC, out.c_str());
}

// ---- Time-series timestamps ------------------------------------------------
// The ThingsBoard ts comes from the main module (STM) RTC. Internet (NTP) time is NOT
// used as a timestamp, only to validate the RTC, and only while WiFi is connected:
//   - RTC failed (time not set, or off by > RTC_MISMATCH_SEC): no ts is sent, so
//     ThingsBoard stamps the data with its own arrival time.
//   - Internet time failed (no NTP sync NTP_WAIT_MS after WiFi connected): the RTC
//     can't be verified; its time is still used.
// Each change of state is written to the device log ("[RTC] ...").
#define RTC_MISMATCH_SEC   60L
#define RTC_STALE_MS       30000UL   // no metering frame for this long: RTC time unknown
#define RTC_CHECK_MS       5000UL
#define NTP_WAIT_MS        120000UL  // WiFi up this long with no NTP sync = internet time failed

enum TimeState : uint8_t { TIME_UNKNOWN, TIME_OK, TIME_RTC_FAIL, TIME_NET_FAIL };
static TimeState timeState = TIME_UNKNOWN;
static unsigned long wifiUpSince = 0;       // 0 = WiFi not connected
static unsigned long lastRtcCheck = 0;

// Main module RTC "now" as UTC ms, or 0 if unknown. curTime (from the metering frame)
// is IST wall-clock encoded as an epoch, so subtract the IST offset; add the time
// since that frame arrived.
static uint64_t stmUtcMsNow() {
    if (!meterDataValid || curTime < (time_t)TS_VALID_MIN) return 0;
    unsigned long age = millis() - meterLastUpdate;
    if (age > RTC_STALE_MS) return 0;
    return (uint64_t)(curTime - GMT_OFFSET_SEC) * 1000ULL + age;
}

static void fmtIst(time_t utc, char *buf, size_t n) {
    time_t local = utc + GMT_OFFSET_SEC;
    struct tm t;
    gmtime_r(&local, &t);
    strftime(buf, n, "%Y-%m-%d %H:%M:%S", &t);
}

// Validate the RTC against internet time. Runs only while WiFi is connected; with
// WiFi down nothing is checked and the last state is kept. Logs on each change.
static void checkRtcTime() {
    if (!portalWiFiConnected()) { wifiUpSince = 0; return; }
    if (wifiUpSince == 0) wifiUpSince = millis() | 1UL;

    // No (fresh) metering frame: the main module isn't talking; nothing to validate.
    if (!meterDataValid || millis() - meterLastUpdate > RTC_STALE_MS) return;

    TimeState prev = timeState;
    char rtc[20], net[20];

    if (curTime < (time_t)TS_VALID_MIN) {
        // RTC lost its time (e.g. coin battery flat) - a failure even without internet.
        if (prev == TIME_RTC_FAIL) return;
        timeState = TIME_RTC_FAIL;   // set before logging: the log line uses this state
        cloudLogf("[RTC] RTC FAILED: main module time not set (battery %.2f V) - cloud uses server time",
                  bateryVoltag);
        debugLog(DBG_RTC_UNSET, 0, (int32_t)lroundf(bateryVoltag * 100.0f));
        return;
    }
    fmtIst((time_t)(stmUtcMsNow() / 1000ULL), rtc, sizeof(rtc));

    if (!portalNtpSynced()) {
        if (millis() - wifiUpSince < NTP_WAIT_MS || prev == TIME_NET_FAIL) return;
        timeState = TIME_NET_FAIL;
        cloudLogf("[RTC] INTERNET TIME FAILED: no NTP sync %lus after WiFi connected - RTC %s not verified",
                  (millis() - wifiUpSince) / 1000UL, rtc);
        debugLog(DBG_NET_TIME_FAIL, 0, (int32_t)((millis() - wifiUpSince) / 1000UL));
        return;
    }

    // Time just sent to the RTC: wait for metering frames that carry it.
    if (portalRtcSetAt() != 0 && millis() - portalRtcSetAt() < RTC_SETTLE_MS) return;

    time_t ref = time(nullptr);
    long diff = (long)((int64_t)(stmUtcMsNow() / 1000ULL) - (int64_t)ref);
    fmtIst(ref, net, sizeof(net));
    if (labs(diff) > RTC_MISMATCH_SEC) {
        if (prev == TIME_RTC_FAIL) return;
        timeState = TIME_RTC_FAIL;
        cloudLogf("[RTC] RTC FAILED: RTC %s, internet %s (off by %ld s, battery %.2f V) - cloud uses server time",
                  rtc, net, diff, bateryVoltag);
        debugLog(DBG_RTC_MISMATCH, 0, (int32_t)diff);
        return;
    }
    timeState = TIME_OK;
    if (prev == TIME_RTC_FAIL || prev == TIME_NET_FAIL) {
        cloudLogf("[RTC] time OK again: RTC %s, internet %s (off by %ld s)", rtc, net, diff);
        debugLog(DBG_TIME_OK, 0, (int32_t)diff);
    }
}

// ts for a reading/log sent now: the RTC, or 0 (server time) if the RTC failed.
static uint64_t cloudTsMs() {
    return (timeState == TIME_RTC_FAIL) ? 0 : stmUtcMsNow();
}

static JsonObject openTsValues(JsonDocument &doc) {
    uint64_t ts = cloudTsMs();
    if (ts != 0) {
        if (ts <= lastLogTs) ts = lastLogTs + 1;
        lastLogTs = ts;
        doc["ts"] = ts;
        return doc["values"].to<JsonObject>();
    }
    return doc.to<JsonObject>();
}

// Fill the 3-phase V/I/P/E telemetry snapshot into a values object.
static void fillTelemetry(JsonObject v) {
    v["v1"] = round(voltL1 * 10.0) / 10.0;
    v["v2"] = round(voltL2 * 10.0) / 10.0;
    v["v3"] = round(voltL3 * 10.0) / 10.0;
    v["i1"] = round(curL1 * 100.0) / 100.0;
    v["i2"] = round(curL2 * 100.0) / 100.0;
    v["i3"] = round(curL3 * 100.0) / 100.0;
    v["p1"] = round(powL1 * 10.0) / 10.0;
    v["p2"] = round(powL2 * 10.0) / 10.0;
    v["p3"] = round(powL3 * 10.0) / 10.0;
    v["e1"] = round(eneL1 * 1000.0) / 1000.0;
    v["e2"] = round(eneL2 * 1000.0) / 1000.0;
    v["e3"] = round(eneL3 * 1000.0) / 1000.0;
    // Inverter (4th BL0939 channel)
    v["v4"] = round(voltL4 * 10.0) / 10.0;
    v["i4"] = round(curL4 * 100.0) / 100.0;
    v["p4"] = round(powL4 * 10.0) / 10.0;
    v["e4"] = round(eneL4 * 1000.0) / 1000.0;
    // Cumulative (lifetime) energy, kWh
    v["c1"] = round(cumEnergy[0] * 1000.0) / 1000.0;
    v["c2"] = round(cumEnergy[1] * 1000.0) / 1000.0;
    v["c3"] = round(cumEnergy[2] * 1000.0) / 1000.0;
    v["c4"] = round(cumEnergy[3] * 1000.0) / 1000.0;
    v["batt"] = round(bateryVoltag * 100.0) / 100.0;   // RTC coin battery, volts
}

static void publishTelemetry() {
    JsonDocument doc;
    fillTelemetry(openTsValues(doc));
    String out;
    serializeJson(doc, out);
    mqttClient.publish(TELEMETRY_TOPIC, out.c_str());
}

// Debug log: connect failures once per outage (retries back off up to minutes).
static bool mqttFailLogged = false, mqttWasUp = false;

static void connectMQTT() {
    if (strlen(cloudToken) == 0) return;
    if (mqttClient.connect(deviceName, cloudToken, NULL)) {
        cloudStatusMsg = "Connected to EVIQtech Cloud.";
        publishAttributes();
        mqttClient.subscribe("v1/devices/me/attributes");
        mqttClient.subscribe("v1/devices/me/attributes/response/+");
        mqttClient.subscribe("v1/devices/me/rpc/request/+");
        requestOTASharedAttributes();
        publishOTAAttributes();   // running versions + update state for the cloud widget
        lastTelemetry = 0;
        mqttBackoff = MQTT_BACKOFF_MIN;
        cloudLogf("[CLOUD] MQTT connected to %s as '%s'", THINGSBOARD_MQTT, deviceName);
        debugLog(DBG_CLOUD_CONNECTED);
        mqttFailLogged = false;
        mqttWasUp = true;
    } else {
        cloudStatusMsg = "Connecting to cloud…";
        cloudLogf("[CLOUD] MQTT connect failed (state=%d), retry in %lus",
                  mqttClient.state(), mqttBackoff / 1000UL);
        if (!mqttFailLogged) { mqttFailLogged = true; debugLog(DBG_CLOUD_FAILED, 0, mqttClient.state()); }
        mqttBackoff = min(mqttBackoff * 2, MQTT_BACKOFF_MAX);
    }
    mqttNextRetry = millis() + mqttBackoff;
}

// ---- Outbound telemetry queue ----------------------------------------------
static void enqueuePayload(const String &json) {
    if (logCount == LOG_QUEUE_MAX) {
        logHead = (logHead + 1) % LOG_QUEUE_MAX;
        logCount--;
        logDropped++;
    }
    uint8_t tail = (logHead + logCount) % LOG_QUEUE_MAX;
    logQueue[tail] = json;
    logCount++;
}

void cloudLog(const String &msg) {
    String line = (msg.length() > LOG_MSG_MAX) ? msg.substring(0, LOG_MSG_MAX) : msg;
    JsonDocument doc;
    openTsValues(doc)["log"] = line;
    String out;
    serializeJson(doc, out);
    enqueuePayload(out);
}

void cloudLogf(const char *fmt, ...) {
    char buf[LOG_MSG_MAX + 1];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    cloudLog(String(buf));
}

void cloudPublishStmEvent(uint32_t flag, uint32_t prevFlag, uint32_t stmLocalTs, const char *message) {
    // ThingsBoard ts (UTC ms) = the event's own main module RTC time (IST -> UTC),
    // the same clock as the readings. If the RTC is mismatched with the internet
    // time (checkRtcTime), no ts is sent and ThingsBoard uses its arrival time.
    checkRtcTime();
    uint64_t ts = 0;
    if (timeState != TIME_RTC_FAIL && stmLocalTs >= TS_VALID_MIN) ts = (uint64_t)(stmLocalTs - GMT_OFFSET_SEC) * 1000ULL;
    // Two frames in the same second must not share a ts, or ThingsBoard keeps only one.
    static uint64_t lastEvTs = 0;
    JsonDocument doc;
    JsonObject v;
    if (ts != 0) {
        if (ts <= lastEvTs) ts = lastEvTs + 1;
        lastEvTs = ts;
        doc["ts"] = ts;
        v = doc["values"].to<JsonObject>();
    } else {
        v = doc.to<JsonObject>();   // no clock at all: server time
    }
    v["evFlag"] = flag;
    v["evPrev"] = prevFlag;
    v["evTime"] = stmLocalTs;
    // Readable text + the readings at that moment, for alarm rules, notifications,
    // exports and the raw telemetry table.
    if (message && message[0]) v["eventMessage"] = message;
    fillTelemetry(v);
    String out;
    serializeJson(doc, out);
    enqueuePayload(out);
}

static void flushQueue() {
    if (!mqttClient.connected()) return;
    unsigned long now = millis();
    if (now - lastLogFlush < LOG_FLUSH_MIN_MS) return;

    if (logDropped > 0) {
        JsonDocument doc;
        openTsValues(doc)["log"] = String("[LOG] ") + logDropped + " queued message(s) dropped (queue full)";
        String out;
        serializeJson(doc, out);
        if (mqttClient.publish(TELEMETRY_TOPIC, out.c_str())) { logDropped = 0; lastLogFlush = now; }
        return;
    }
    if (logCount == 0) return;

    if (mqttClient.publish(TELEMETRY_TOPIC, logQueue[logHead].c_str())) {
        logQueue[logHead] = String();
        logHead = (logHead + 1) % LOG_QUEUE_MAX;
        logCount--;
        lastLogFlush = now;
    }
}

void cloudFlushForOta() {
    while (logCount > 0 && mqttClient.connected() &&
           mqttClient.publish(TELEMETRY_TOPIC, logQueue[logHead].c_str())) {
        logQueue[logHead] = String();
        logHead = (logHead + 1) % LOG_QUEUE_MAX;
        logCount--;
        yield();
    }
    // Whatever could not be sent is dropped: RAM for the download matters more.
    for (uint8_t i = 0; i < LOG_QUEUE_MAX; i++) logQueue[i] = String();
    logDropped += logCount;
    logHead = 0;
    logCount = 0;
    if (mqttClient.connected()) mqttClient.loop();   // hand over received data
}

void serviceCloud() {
    if (millis() - lastRtcCheck >= RTC_CHECK_MS) {
        lastRtcCheck = millis();
        checkRtcTime();
    }

    if (!portalWiFiConnected()) return;

    if (registerPending) {
        registerPending = false;
        registerDevice(pendingEmail);
        pendingEmail = "";
        return;
    }

    if (!cloudEnabled) return;

    if (!mqttClient.connected()) {
        if (mqttWasUp) { mqttWasUp = false; debugLog(DBG_CLOUD_LOST); }
        if ((long)(millis() - mqttNextRetry) >= 0) connectMQTT();
        return;
    }

    mqttClient.loop();
    flushQueue();

    // Readings every 10 s. Events are sent immediately (with the readings at that
    // moment) by cloudPublishStmEvent(), independent of this cycle.
    if (millis() - lastTelemetry > TELEMETRY_INTERVAL_MS) {
        lastTelemetry = millis();
        publishTelemetry();
    }
}

void cloudRequestConnect(const String &email) {
    pendingEmail = email;
    registerPending = true;
    cloudStatusMsg = "Registering with cloud…";
}

void cloudDisconnect() {
    cloudEnabled = false;
    cloudToken[0] = '\0';
    saveCloud();
    if (mqttClient.connected()) mqttClient.disconnect();
    mqttWasUp = false;               // user removed it: not a "link lost"
    cloudStatusMsg = "Successfully disconnected from the cloud";
    cloudLog("[CLOUD] disconnected from cloud (user request)");
}

String getCloudStatusJson() {
    JsonDocument doc;
    doc["configured"] = cloudEnabled;
    doc["connected"] = mqttClient.connected();
    doc["email"] = cloudEmail;
    doc["message"] = cloudStatusMsg;
    String out;
    serializeJson(doc, out);
    return out;
}
