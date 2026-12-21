#include "ota_update.h"

#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <ESP8266HTTPClient.h>
#include <Updater.h>
#include <LittleFS.h>
#include <MD5Builder.h>
#include <bearssl/bearssl_hash.h>   // br_sha256_* (ThingsBoard's default checksum)
#include <stdarg.h>

#include "cumulative_energy.h"   // saveCumulativeEnergy() before reboot
#include "cloud_mqtt.h"          // cloudPublish / cloudAccessToken / cloudIsConnected / cloudLogf
#include "stm_ota.h"             // stmOtaFlashFromFile / stmOtaApply / stmOtaInProgress
#include "meter_state.h"         // meterDataValid / meterLastUpdate
#include "prefs_store.h"         // installed main module version
#include "debug_log.h"
#include "stm_version.h"         // main module version from its event frames
#include "wifi_portal.h"         // portalPauseForOta / portalResumeAfterOta
#include "ws_events.h"           // wsPauseForOta / wsResumeAfterOta

// HTTPS receive buffer. iot.eviqtech.com accepts the TLS "max fragment length"
// extension (tested down to 512), and BearSSL requests it automatically when the
// buffer is smaller than a full 16 KB record. 1 KB instead of 4 KB saves ~3 KB RAM.
#define OTA_TLS_RX_BUF  1024
#define OTA_TLS_TX_BUF  512

#ifndef THINGSBOARD_SERVER_URL
#define THINGSBOARD_SERVER_URL "https://iot.eviqtech.com"
#endif

// Cloud OTA only accepts a package whose ThingsBoard "Title" is exactly this
// (case-insensitive). Set in platformio.ini.
//   WiFi module: FIRMWARE package titled OTA_FW_TITLE
//   Main module: SOFTWARE package titled OTA_STM_TITLE
#ifndef OTA_FW_TITLE
#define OTA_FW_TITLE "AIPC_ESP"
#endif
#ifndef OTA_STM_TITLE
#define OTA_STM_TITLE "AIPC_STM"
#endif

// Main module image downloaded from the cloud. Its own file, so it never clashes with
// an image being uploaded from the web page (/stm32fw.bin).
#define STM_CLOUD_PATH  "/stm32cloud.bin"
#define STM_MAX_IMAGE   (512UL * 1024UL)   // larger than any STM32 app this board takes

// ThingsBoard topics
static const char *TB_ATTR_TOPIC     = "v1/devices/me/attributes";
static const char *TB_TELE_TOPIC     = "v1/devices/me/telemetry";
static const char *TB_ATTR_REQ_TOPIC = "v1/devices/me/attributes/request/";
static const char *TB_RPC_RESP_TOPIC = "v1/devices/me/rpc/response/";

// Globals - WiFi module
FirmwareInfo targetFirmware;
volatile OTAState otaState = OTA_IDLE;
volatile uint8_t otaProgress = 0;
char otaErrorMessage[128] = {0};

// Globals - main module
FirmwareInfo targetStmFirmware;
volatile StmCloudState stmCloudState = STMC_IDLE;
volatile uint8_t stmCloudProgress = 0;
char stmCloudError[96] = {0};
static char stmInstalledVersion[32] = {0};   // last version installed from the cloud
static Preferences stmPrefs;
static const char *STM_NS = "stmfw";

// After a cloud install: wait for the main module to report its version (its restart
// event frame), then compare it with the package. See serviceStmOtaVerify().
#define STM_VERIFY_TIMEOUT_MS 30000UL
static bool     stmVerifyPending = false;
static uint32_t stmVerifyStart = 0;
static uint32_t stmVerifySeq = 0;        // stmVersionSeq() before the install
static uint32_t stmVerifyPrevRaw = 0;    // version reported before the install
static bool     stmVerifyPrevKnown = false;

static uint32_t otaRequestId = 9000;

static const char *otaStateStr(OTAState state) {
    switch (state) {
        case OTA_DOWNLOADING: return "DOWNLOADING";
        case OTA_UPDATING:    return "UPDATING";
        case OTA_UPDATED:     return "UPDATED";
        case OTA_FAILED:      return "FAILED";
        default:              return "IDLE";
    }
}

static const char *stmStateStr(StmCloudState s) {
    switch (s) {
        case STMC_DOWNLOADING: return "DOWNLOADING";
        case STMC_FLASHING:    return "FLASHING";
        case STMC_APPLYING:    return "APPLYING";
        case STMC_UPDATED:     return "UPDATED";
        case STMC_FAILED:      return "FAILED";
        default:               return "IDLE";
    }
}

static bool espOtaBusy() { return otaState == OTA_DOWNLOADING || otaState == OTA_UPDATING; }
static bool stmOtaBusy() {
    return stmOtaInProgress || stmCloudState == STMC_DOWNLOADING ||
           stmCloudState == STMC_FLASHING || stmCloudState == STMC_APPLYING;
}

static String urlEncode(const String &str) {
    String encoded = "";
    for (unsigned int i = 0; i < str.length(); i++) {
        char c = str.charAt(i);
        if (isAlphaNumeric(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            encoded += c;
        } else {
            char buf[4];
            snprintf(buf, sizeof(buf), "%%%02X", (uint8_t)c);
            encoded += buf;
        }
    }
    return encoded;
}

void initOTA() {
    otaState = OTA_IDLE;
    otaProgress = 0;
    memset(&targetFirmware, 0, sizeof(FirmwareInfo));
    targetFirmware.available = false;
    otaErrorMessage[0] = '\0';

    stmCloudState = STMC_IDLE;
    stmCloudProgress = 0;
    memset(&targetStmFirmware, 0, sizeof(FirmwareInfo));
    stmCloudError[0] = '\0';
    stmPrefs.begin(STM_NS, true);
    String v = stmPrefs.getString("ver", "");
    stmPrefs.end();
    strncpy(stmInstalledVersion, v.c_str(), sizeof(stmInstalledVersion) - 1);
    LittleFS.remove(STM_CLOUD_PATH);   // left over from an update cut off by a restart
}

void confirmFirmwareValid() {
    // No A/B rollback on the ESP8266; nothing to confirm. Kept for API parity.
}

bool isOTAUpdateAvailable() {
    if (targetFirmware.version[0] == '\0') return false;
    // Guard 1: only firmware made for this product.
    if (strcasecmp(targetFirmware.title, OTA_FW_TITLE) != 0) return false;

    const char *vStr = targetFirmware.version;
    while (*vStr && !isdigit(*vStr)) vStr++;

    int tMajor = 0, tMinor = 0, tPatch = 0;
    sscanf(vStr, "%d.%d.%d", &tMajor, &tMinor, &tPatch);

    if (tMajor > FIRMWARE_MAJOR) return true;
    if (tMajor == FIRMWARE_MAJOR && tMinor > FIRMWARE_MINOR) return true;
    if (tMajor == FIRMWARE_MAJOR && tMinor == FIRMWARE_MINOR && tPatch > FIRMWARE_PATCH) return true;

    return false;
}

// Main module: the assigned package must be NEWER than the version the main module
// reports in its event frames (same rule as the WiFi module). Older STM firmware does
// not report one: then "available" means it is not the one last installed from the cloud.
static bool isStmUpdateAvailable() {
    if (targetStmFirmware.version[0] == '\0') return false;
    if (strcasecmp(targetStmFirmware.title, OTA_STM_TITLE) != 0) return false;
    if (stmVersionKnown()) {
        uint32_t t;
        if (!parseFwVersion(targetStmFirmware.version, t)) return false;   // no a.b.c, or a part > 99
        return t > stmVersionRaw();
    }
    return strcmp(targetStmFirmware.version, stmInstalledVersion) != 0;
}

// Version the main module runs, for the cloud: its own report, else the last cloud install.
static String stmCurrentVersion() {
    return stmVersionKnown() ? stmVersionString() : String(stmInstalledVersion);
}

void otaOnStmVersionChanged() {
    targetStmFirmware.available = isStmUpdateAvailable();
    publishOTAAttributes();
}

// Both processors' update state, as client attributes (read by the cloud widget) and
// telemetry. Kept small: the MQTT buffer is 1024 bytes.
void publishOTAAttributes() {
    if (!cloudIsConnected()) return;

    JsonDocument jsonDoc;
    char jsonBuffer[640];

    jsonDoc["current_fw_title"] = OTA_FW_TITLE;
    jsonDoc["current_fw_version"] = String(FIRMWARE_MAJOR) + "." + String(FIRMWARE_MINOR) + "." + String(FIRMWARE_PATCH);
    jsonDoc["fw_update_available"] = targetFirmware.available;
    jsonDoc["target_fw_version"] = targetFirmware.available ? targetFirmware.version : "";
    jsonDoc["fw_state"] = otaStateStr(otaState);
    jsonDoc["fw_progress"] = (int)otaProgress;
    jsonDoc["fw_error"] = otaErrorMessage;

    jsonDoc["current_sw_title"] = OTA_STM_TITLE;
    jsonDoc["current_sw_version"] = stmCurrentVersion();
    jsonDoc["sw_update_available"] = targetStmFirmware.available;
    jsonDoc["target_sw_version"] = targetStmFirmware.available ? targetStmFirmware.version : "";
    jsonDoc["sw_state"] = stmStateStr(stmCloudState);
    jsonDoc["sw_progress"] = (int)stmCloudProgress;
    jsonDoc["sw_error"] = stmCloudError;

    size_t len = serializeJson(jsonDoc, jsonBuffer);
    if (len > 0 && len < sizeof(jsonBuffer)) {
        cloudPublish(TB_ATTR_TOPIC, jsonBuffer);
        cloudPublish(TB_TELE_TOPIC, jsonBuffer);
    }
}

static void publishOTAProgress() {
    if (!cloudIsConnected()) return;

    JsonDocument jsonDoc;
    char jsonBuffer[128];

    jsonDoc["fw_state"] = otaStateStr(otaState);
    jsonDoc["fw_progress"] = (int)otaProgress;

    if (serializeJson(jsonDoc, jsonBuffer) > 0) {
        cloudPublish(TB_ATTR_TOPIC, jsonBuffer);
        cloudPublish(TB_TELE_TOPIC, jsonBuffer);
    }
}

static void publishStmProgress() {
    if (!cloudIsConnected()) return;

    JsonDocument jsonDoc;
    char jsonBuffer[128];

    jsonDoc["sw_state"] = stmStateStr(stmCloudState);
    jsonDoc["sw_progress"] = (int)stmCloudProgress;

    if (serializeJson(jsonDoc, jsonBuffer) > 0) {
        cloudPublish(TB_ATTR_TOPIC, jsonBuffer);
        cloudPublish(TB_TELE_TOPIC, jsonBuffer);
    }
}

// Read "<p>_title", "<p>_version", ... (p = "fw" or "sw") into fi. Returns true if a
// title or version was present.
static bool parsePackageKeys(JsonObject obj, const char *p, FirmwareInfo &fi) {
    char k[32];
    bool has = false;

    snprintf(k, sizeof(k), "%s_title", p);
    if (obj[k].is<const char *>()) {
        strncpy(fi.title, obj[k].as<const char *>(), sizeof(fi.title) - 1);
        fi.title[sizeof(fi.title) - 1] = '\0';
        has = true;
    }
    snprintf(k, sizeof(k), "%s_version", p);
    if (obj[k].is<const char *>()) {
        strncpy(fi.version, obj[k].as<const char *>(), sizeof(fi.version) - 1);
        fi.version[sizeof(fi.version) - 1] = '\0';
        has = true;
    }
    snprintf(k, sizeof(k), "%s_size", p);
    if (obj[k].is<uint32_t>()) fi.size = obj[k].as<uint32_t>();
    snprintf(k, sizeof(k), "%s_checksum", p);
    if (obj[k].is<const char *>()) {
        strncpy(fi.checksum, obj[k].as<const char *>(), sizeof(fi.checksum) - 1);
        fi.checksum[sizeof(fi.checksum) - 1] = '\0';
    }
    snprintf(k, sizeof(k), "%s_checksum_algorithm", p);
    if (obj[k].is<const char *>()) {
        strncpy(fi.checksumAlg, obj[k].as<const char *>(), sizeof(fi.checksumAlg) - 1);
        fi.checksumAlg[sizeof(fi.checksumAlg) - 1] = '\0';
    }
    return has;
}

bool changed = false;
static void parsePackages(JsonObject obj) {

    // WiFi module: FIRMWARE package
    if (parsePackageKeys(obj, "fw", targetFirmware)) {
        changed = true;
        targetFirmware.available = isOTAUpdateAvailable();
        if (strcasecmp(targetFirmware.title, OTA_FW_TITLE) != 0) {
            cloudLogf("[OTA] ignored firmware '%s' v%s: not for the WiFi module (expects '%s')",
                      targetFirmware.title, targetFirmware.version, OTA_FW_TITLE);
        } else {
            cloudLogf("[OTA] WiFi module firmware assigned: %s v%s available=%d",
                      targetFirmware.title, targetFirmware.version, targetFirmware.available);
        }
    }

    // Main module: SOFTWARE package
    if (parsePackageKeys(obj, "sw", targetStmFirmware)) {
        changed = true;
        targetStmFirmware.available = isStmUpdateAvailable();
        if (strcasecmp(targetStmFirmware.title, OTA_STM_TITLE) != 0) {
            cloudLogf("[OTA] ignored software '%s' v%s: not for the main module (expects '%s')",
                      targetStmFirmware.title, targetStmFirmware.version, OTA_STM_TITLE);
        } else {
            cloudLogf("[OTA] main module firmware assigned: %s v%s available=%d",
                      targetStmFirmware.title, targetStmFirmware.version, targetStmFirmware.available);
        }
    }

    // Guard 2: no automatic install. Each update starts only on its own RPC.
    if (changed) publishOTAAttributes();
}

void processOTASharedAttributes(JsonDocument &doc) {
    JsonObject root = doc.as<JsonObject>();
    parsePackages(root);
    if (doc["shared"].is<JsonObject>()) parsePackages(doc["shared"].as<JsonObject>());
}

void requestOTASharedAttributes() {
    if (!cloudIsConnected()) return;

    String requestPayload = "{\"sharedKeys\":\"fw_title,fw_version,fw_size,fw_checksum,fw_checksum_algorithm,"
                            "sw_title,sw_version,sw_size,sw_checksum,sw_checksum_algorithm\"}";
    String topic = String(TB_ATTR_REQ_TOPIC) + String(otaRequestId++);
    cloudPublish(topic.c_str(), requestPayload.c_str());
}

static void rpcReply(const String &requestId, bool ok, const char *msg) {
    String topic = String(TB_RPC_RESP_TOPIC) + requestId;
    JsonDocument d;
    d["success"] = ok;
    d["message"] = msg;
    String out;
    serializeJson(d, out);
    cloudPublish(topic.c_str(), out.c_str());
}

// ============================================================================
// WiFi module (ESP8266)
// ============================================================================
void handleStartOTARpc(const String &requestId) {
    if (!targetFirmware.available) { rpcReply(requestId, false, "No WiFi module update available"); return; }
    if (WiFi.status() != WL_CONNECTED) { rpcReply(requestId, false, "WiFi not connected"); return; }
    if (espOtaBusy()) { rpcReply(requestId, false, "WiFi module update already in progress"); return; }
    if (stmOtaBusy()) { rpcReply(requestId, false, "Main module update in progress - try after it finishes"); return; }

    rpcReply(requestId, true, "WiFi module update starting");

    otaState = OTA_DOWNLOADING;
    otaProgress = 0;
    otaErrorMessage[0] = '\0';
    publishOTAAttributes();
}

// ----------------------------------------------------------------------------
// RAM for the HTTPS download (~20 KB: TLS stack + state + buffers, plus 4 KB for
// writing the ESP flash). Normally only ~9 KB is free while the web pages, the
// WebSocket clients and the cloud log queue are in use, so those are released
// for the download and started again afterwards. MQTT stays connected so the
// widget still sees the progress.
// ----------------------------------------------------------------------------
static bool otaServicesPaused = false;

static void otaFreeRam(const char *which) {
    if (otaServicesPaused) return;
    uint32_t before = ESP.getFreeHeap();
    cloudFlushForOta();
    wsPauseForOta();
    portalPauseForOta();
    otaServicesPaused = true;
    // Let lwIP finish closing the sockets so their memory is really returned.
    for (uint8_t i = 0; i < 20; i++) { yield(); delay(10); }
    cloudLogf("[OTA] %s: free RAM %u -> %u bytes (web pages paused for the download)",
              which, before, ESP.getFreeHeap());
}

static void otaRestoreServices() {
    if (!otaServicesPaused) return;
    otaServicesPaused = false;
    portalResumeAfterOta();
    wsResumeAfterOta();
}

static bool runEspOtaDownload();

bool performOTAUpdate() {
    otaFreeRam("WiFi module update");
    bool ok = runEspOtaDownload();   // success reboots and does not return
    otaRestoreServices();
    return ok;
}

static bool runEspOtaDownload() {
    String baseUrl = String(THINGSBOARD_SERVER_URL) + "/api/v1/" + String(cloudAccessToken()) + "/firmware";
    baseUrl += "?title=" + urlEncode(String(targetFirmware.title));
    baseUrl += "&version=" + urlEncode(String(targetFirmware.version));

    // TLS: the firmware payload is integrity-checked by MD5 (Update.setMD5) below,
    // so we skip chain validation here to keep the BearSSL handshake within the
    // ESP8266's limited RAM while the web server / MQTT are also running.
    WiFiClientSecure secure;
    secure.setInsecure();
    secure.setBufferSizes(OTA_TLS_RX_BUF, OTA_TLS_TX_BUF);

    HTTPClient http;
    http.setTimeout(60000);

    if (!http.begin(secure, baseUrl)) {
        otaState = OTA_FAILED;
        snprintf(otaErrorMessage, sizeof(otaErrorMessage), "Failed to begin HTTP connection");
        cloudLogf("[OTA] %s", otaErrorMessage);
        publishOTAAttributes();
        return false;
    }

    uint32_t heapBefore = ESP.getFreeHeap();
    int httpCode = http.GET();
    if (httpCode != 200) {
        otaState = OTA_FAILED;
        if (httpCode < 0) {
            // Negative = no HTTP answer at all (connect / TLS handshake / read failed).
            // Report the TLS reason and free RAM so the cause is visible from the cloud.
            char sslErr[48];
            int sslCode = secure.getLastSSLError(sslErr, sizeof(sslErr));
            snprintf(otaErrorMessage, sizeof(otaErrorMessage), "HTTP error: %d (%s) ssl=%d %s heap=%u",
                     httpCode, http.errorToString(httpCode).c_str(), sslCode, sslErr, heapBefore);
        } else {
            snprintf(otaErrorMessage, sizeof(otaErrorMessage), "HTTP error: %d", httpCode);
        }
        cloudLogf("[OTA] %s", otaErrorMessage);
        publishOTAAttributes();
        http.end();
        return false;
    }

    int contentLength = http.getSize();
    if (contentLength <= 0 && targetFirmware.size > 0) {
        contentLength = targetFirmware.size;
    }

    uint32_t maxSketch = ESP.getFreeSketchSpace();
    if (contentLength > 0 && (uint32_t)contentLength > maxSketch) {
        otaState = OTA_FAILED;
        snprintf(otaErrorMessage, sizeof(otaErrorMessage),
                 "Firmware too large: %d bytes (max %u)", contentLength, maxSketch);
        cloudLogf("[OTA] %s", otaErrorMessage);
        publishOTAAttributes();
        http.end();
        return false;
    }

    if (strlen(targetFirmware.checksum) > 0 && strcmp(targetFirmware.checksumAlg, "MD5") == 0) {
        Update.setMD5(targetFirmware.checksum);
    }

    uint32_t updateSize = contentLength > 0 ? (uint32_t)contentLength : maxSketch;
    if (!Update.begin(updateSize)) {
        otaState = OTA_FAILED;
        Update.printError(Serial);
        snprintf(otaErrorMessage, sizeof(otaErrorMessage), "Update.begin failed");
        cloudLogf("[OTA] %s", otaErrorMessage);
        publishOTAAttributes();
        http.end();
        return false;
    }

    otaState = OTA_UPDATING;
    otaProgress = 0;
    publishOTAAttributes();
    publishOTAProgress();

    WiFiClient *stream = http.getStreamPtr();
    uint8_t buffer[512];
    int totalWritten = 0;
    uint8_t lastReportedProgress = 0;

    while (http.connected() && (contentLength <= 0 || totalWritten < contentLength)) {
        size_t avail = stream->available();
        // Wait for the full image header before the first write (checked below).
        if (totalWritten == 0 && avail > 0 && avail < 16) { yield(); delay(1); continue; }
        if (avail > 0) {
            int bytesRead = stream->readBytes(buffer, avail > sizeof(buffer) ? sizeof(buffer) : avail);
            // Guard 3: before anything is written to flash, make sure this is an ESP8266
            // image. ESP8266 and ESP32 images both start with 0xE9, but in an ESP8266
            // image bytes 8..11 are the first segment's load address (eboot, in IRAM
            // 0x4010xxxx); in an ESP32 image they are the extended header (0xEE ...).
            // A main module (STM32) image starts with its stack pointer (0x2000xxxx)
            // and is rejected here too.
            if (totalWritten == 0 && bytesRead >= 16) {
                uint32_t loadAddr = (uint32_t)buffer[8] | ((uint32_t)buffer[9] << 8) |
                                    ((uint32_t)buffer[10] << 16) | ((uint32_t)buffer[11] << 24);
                if (buffer[0] != 0xE9 || loadAddr < 0x40100000UL || loadAddr > 0x4010FFFFUL) {
                    otaState = OTA_FAILED;
                    snprintf(otaErrorMessage, sizeof(otaErrorMessage),
                             "Rejected: not a WiFi module (ESP8266) image (hdr %02X, addr %08lX)",
                             buffer[0], (unsigned long)loadAddr);
                    cloudLogf("[OTA] %s", otaErrorMessage);
                    Update.end();   // nothing written yet; drops the update
                    http.end();
                    publishOTAAttributes();
                    return false;
                }
            }
            if (bytesRead > 0) {
                if (Update.write(buffer, bytesRead) != (size_t)bytesRead) {
                    otaState = OTA_FAILED;
                    Update.printError(Serial);
                    snprintf(otaErrorMessage, sizeof(otaErrorMessage), "Update.write failed at %d bytes", totalWritten);
                    cloudLogf("[OTA] %s", otaErrorMessage);
                    Update.end();
                    http.end();
                    publishOTAAttributes();
                    return false;
                }
                totalWritten += bytesRead;

                if (contentLength > 0) {
                    otaProgress = (uint8_t)(totalWritten * 100 / contentLength);
                }
                if (otaProgress >= lastReportedProgress + 5) {
                    lastReportedProgress = otaProgress;
                    publishOTAProgress();
                }
            }
        }
        yield();   // feed the soft WDT + let WiFi run
        delay(1);
    }

    http.end();

    if (Update.end(true)) {
        otaState = OTA_UPDATED;
        otaProgress = 100;
        publishOTAAttributes();
        publishOTAProgress();
        cloudLogf("[OTA] WiFi module update to v%s OK (%d bytes) -> rebooting", targetFirmware.version, totalWritten);
        saveCumulativeEnergy();   // don't lose up to an hour of energy on a planned reboot
        delay(1000);
        ESP.restart();
        return true;  // not reached
    }

    otaState = OTA_FAILED;
    Update.printError(Serial);
    snprintf(otaErrorMessage, sizeof(otaErrorMessage), "Update.end failed - checksum mismatch or incomplete");
    cloudLogf("[OTA] %s", otaErrorMessage);
    publishOTAAttributes();
    return false;
}

// ============================================================================
// Main module (STM32)
// ============================================================================
void handleStartStmOTARpc(const String &requestId) {
    // Re-check against the version the main module reports right now.
    if (targetStmFirmware.version[0]) targetStmFirmware.available = isStmUpdateAvailable();
    if (!targetStmFirmware.available) {
        char msg[120];
        uint32_t t;
        bool parsed = targetStmFirmware.version[0] && parseFwVersion(targetStmFirmware.version, t);
        String cur = stmVersionString();
        if (targetStmFirmware.version[0] && !parsed) {
            snprintf(msg, sizeof(msg), "Version '%s' is not like 1.2.3 (each part after the first 0-99)",
                     targetStmFirmware.version);
        } else if (parsed && stmVersionKnown() && t == stmVersionRaw()) {
            snprintf(msg, sizeof(msg), "Main module already runs v%s - same version, nothing to update",
                     cur.c_str());
            debugLog(DBG_OTA, DBG_OTA_STM_SAME, (int32_t)t);
        } else if (parsed && stmVersionKnown() && t < stmVersionRaw()) {
            snprintf(msg, sizeof(msg), "v%s is older than the main module's v%s - assign a newer version",
                     targetStmFirmware.version, cur.c_str());
        } else {
            snprintf(msg, sizeof(msg), "No main module update available");
        }
        rpcReply(requestId, false, msg);
        return;
    }
    if (WiFi.status() != WL_CONNECTED) { rpcReply(requestId, false, "WiFi not connected"); return; }
    if (stmOtaBusy()) { rpcReply(requestId, false, "Main module update already in progress"); return; }
    if (espOtaBusy()) { rpcReply(requestId, false, "WiFi module update in progress - try after it finishes"); return; }
    if (!meterDataValid || millis() - meterLastUpdate > 5000UL) {
        rpcReply(requestId, false, "Main module is not responding - check it is powered and connected");
        return;
    }

    rpcReply(requestId, true, "Main module update starting");

    stmCloudState = STMC_DOWNLOADING;   // performStmOTAUpdate() runs from loop()
    stmCloudProgress = 0;
    stmCloudError[0] = '\0';
    publishOTAAttributes();
}

static bool stmFail(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(stmCloudError, sizeof(stmCloudError), fmt, ap);
    va_end(ap);
    LittleFS.remove(STM_CLOUD_PATH);
    stmCloudState = STMC_FAILED;
    cloudLogf("[OTA] main module update failed: %s", stmCloudError);
    debugLog(DBG_OTA, DBG_OTA_STM_CLOUD, 0);
    publishOTAAttributes();
    return false;
}

static void toHex(const uint8_t *b, size_t n, char *out) {
    static const char H[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[2 * i] = H[b[i] >> 4]; out[2 * i + 1] = H[b[i] & 15]; }
    out[2 * n] = '\0';
}

static bool runStmOta();

bool performStmOTAUpdate() {
    otaFreeRam("main module update");
    bool ok = runStmOta();
    otaRestoreServices();   // no-op if the download already restored them
    return ok;
}

static bool runStmOta() {
    debugLog(DBG_OTA, DBG_OTA_STM_CLOUD_START, 1);
    cloudLogf("[OTA] main module update to %s v%s: downloading", targetStmFirmware.title, targetStmFirmware.version);

    // ---- 1. Download into LittleFS ------------------------------------------
    String url = String(THINGSBOARD_SERVER_URL) + "/api/v1/" + String(cloudAccessToken()) + "/software";
    url += "?title=" + urlEncode(String(targetStmFirmware.title));
    url += "&version=" + urlEncode(String(targetStmFirmware.version));

    WiFiClientSecure secure;
    secure.setInsecure();               // integrity: checksum below + CRC to the STM
    secure.setBufferSizes(OTA_TLS_RX_BUF, OTA_TLS_TX_BUF);
    HTTPClient http;
    http.setTimeout(60000);

    if (!http.begin(secure, url)) return stmFail("could not open the download");
    uint32_t heapBefore = ESP.getFreeHeap();
    int code = http.GET();
    if (code < 0) {
        char sslErr[40];
        int sslCode = secure.getLastSSLError(sslErr, sizeof(sslErr));
        http.end();
        return stmFail("download error %d ssl=%d %s heap=%u", code, sslCode, sslErr, heapBefore);
    }
    if (code != 200) { http.end(); return stmFail("download HTTP error %d", code); }

    int len = http.getSize();
    if (len <= 0 && targetStmFirmware.size > 0) len = (int)targetStmFirmware.size;
    if (len <= 0) { http.end(); return stmFail("download size unknown"); }
    if ((uint32_t)len > STM_MAX_IMAGE) { http.end(); return stmFail("image too large (%d bytes)", len); }

    FSInfo fsi;
    LittleFS.info(fsi);
    if (fsi.totalBytes - fsi.usedBytes < (size_t)len + 16384U) {
        http.end();
        return stmFail("not enough storage for the image (%d bytes)", len);
    }

    File f = LittleFS.open(STM_CLOUD_PATH, "w");
    if (!f) { http.end(); return stmFail("cannot create the image file"); }

    bool useMd5 = strcasecmp(targetStmFirmware.checksumAlg, "MD5") == 0 && targetStmFirmware.checksum[0];
    bool useSha = strcasecmp(targetStmFirmware.checksumAlg, "SHA256") == 0 && targetStmFirmware.checksum[0];
    MD5Builder md5;
    br_sha256_context sha;
    if (useMd5) md5.begin();
    if (useSha) br_sha256_init(&sha);

    WiFiClient *stream = http.getStreamPtr();
    static uint8_t buf[512];
    int got = 0;
    uint8_t lastPct = 0;
    unsigned long lastData = millis();
    bool headerOk = false;

    while (got < len) {
        size_t avail = stream->available();
        if (avail == 0) {
            if (!http.connected() || millis() - lastData > 20000UL) break;
            delay(1);
            continue;
        }
        // Read the first 8 bytes together so the vector table can be checked.
        if (got == 0 && avail < 8) { delay(1); continue; }
        int n = stream->readBytes(buf, avail > sizeof(buf) ? sizeof(buf) : avail);
        if (n <= 0) continue;
        lastData = millis();

        // Guard 3: before storing anything, make sure this is a main module (STM32)
        // image: Cortex-M vector table = {stack pointer in SRAM, reset handler in the
        // app flash}. A WiFi module (ESP8266) image starts with 0xE9 and fails here.
        if (got == 0) {
            uint32_t sp = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
            uint32_t pc = (uint32_t)buf[4] | ((uint32_t)buf[5] << 8) | ((uint32_t)buf[6] << 16) | ((uint32_t)buf[7] << 24);
            headerOk = sp >= 0x20000000UL && sp <= 0x20020000UL &&
                       pc >= STM_APP_BASE && pc < STM_APP_BASE + (uint32_t)len && (pc & 1U);
            if (!headerOk) {
                f.close();
                http.end();
                return stmFail("rejected: not a main module (STM32) image (sp=%08lX pc=%08lX)",
                               (unsigned long)sp, (unsigned long)pc);
            }
        }

        if (f.write(buf, n) != (size_t)n) { f.close(); http.end(); return stmFail("storage write failed"); }
        if (useMd5) md5.add(buf, n);
        if (useSha) br_sha256_update(&sha, buf, n);
        got += n;

        stmCloudProgress = (uint8_t)((uint32_t)got * 100UL / (uint32_t)len);
        if (stmCloudProgress >= lastPct + 10) { lastPct = stmCloudProgress; publishStmProgress(); }
        yield();
    }
    f.close();
    http.end();
    // HTTPS is closed: the web pages can come back while the image goes over the UART.
    otaRestoreServices();

    if (got != len) return stmFail("download incomplete (%d of %d bytes)", got, len);

    if (useMd5) {
        md5.calculate();
        if (!md5.toString().equalsIgnoreCase(targetStmFirmware.checksum)) return stmFail("MD5 checksum mismatch");
    } else if (useSha) {
        uint8_t h[32];
        char hex[65];
        br_sha256_out(&sha, h);
        toHex(h, sizeof(h), hex);
        if (strcasecmp(hex, targetStmFirmware.checksum) != 0) return stmFail("SHA256 checksum mismatch");
    } else if (targetStmFirmware.checksum[0]) {
        cloudLogf("[OTA] main module image: checksum algorithm '%s' not checked (CRC to the main module still is)",
                  targetStmFirmware.checksumAlg);
    }

    // ---- 2. Stage 1: send to the main module (its bank 2, CRC-checked) -----
    stmCloudState = STMC_FLASHING;
    stmCloudProgress = 0;
    publishStmProgress();
    cloudLogf("[OTA] main module image downloaded (%d bytes), sending to the main module", got);

    StmOtaResult r = stmOtaFlashFromFile(STM_CLOUD_PATH);
    LittleFS.remove(STM_CLOUD_PATH);
    if (r != STM_OTA_OK) return stmFail("transfer: %s", stmOtaResultName(r));

    // ---- 3. Stage 2: main module installs it and restarts ------------------
    stmCloudState = STMC_APPLYING;
    stmCloudProgress = 100;
    publishStmProgress();

    stmVerifyPrevRaw   = stmVersionRaw();
    stmVerifyPrevKnown = stmVersionKnown();
    stmVerifySeq       = stmVersionSeq();   // before apply: its restart frame may come in during it
    r = stmOtaApply();
    if (r != STM_OTA_OK) return stmFail("install: %s", stmOtaResultName(r));

    // ---- 4. Verify: the main module reports its version in the event frame it sends
    // when it starts. serviceStmOtaVerify() (loop) compares it with the package. The
    // state stays APPLYING until then, so no other update can start meanwhile.
    stmVerifyPending = true;
    stmVerifyStart = millis();
    cloudLogf("[OTA] main module restarted, waiting for it to report its version");
    return true;
}

// Record a successful install (installed version kept for STM firmware that does not
// report its own version) and tell the cloud.
static void stmInstalled(const char *note) {
    strncpy(stmInstalledVersion, targetStmFirmware.version, sizeof(stmInstalledVersion) - 1);
    stmPrefs.begin(STM_NS, false);
    stmPrefs.putString("ver", stmInstalledVersion);
    stmPrefs.end();

    stmCloudState = STMC_UPDATED;
    stmCloudError[0] = '\0';
    targetStmFirmware.available = isStmUpdateAvailable();
    cloudLogf("[OTA] main module updated to v%s%s", targetStmFirmware.version, note);
    debugLog(DBG_OTA, DBG_OTA_STM_CLOUD, 1);
    publishOTAAttributes();
}

void serviceStmOtaVerify() {
    if (!stmVerifyPending) return;

    if (stmVersionSeq() != stmVerifySeq) {   // a frame with a version came in after the restart
        stmVerifyPending = false;
        uint32_t now = stmVersionRaw(), want = 0;
        bool parsed = parseFwVersion(targetStmFirmware.version, want);
        String nowStr = stmVersionString();
        debugLog(DBG_OTA, DBG_OTA_STM_CHECK, (int32_t)now);
        if (parsed && now == want) {
            stmInstalled(" (main module confirms it)");
        } else if (stmVerifyPrevKnown && now == stmVerifyPrevRaw) {
            // sw_error is 96 chars: keep these short.
            stmFail("main module still reports v%s (same as before), package is v%s",
                    nowStr.c_str(), targetStmFirmware.version);
        } else {
            stmFail("main module reports v%s, package is v%s", nowStr.c_str(), targetStmFirmware.version);
        }
        return;
    }

    // STM firmware older than the version report sends no version: accept the restart.
    if (millis() - stmVerifyStart > STM_VERIFY_TIMEOUT_MS) {
        stmVerifyPending = false;
        stmInstalled(" - the main module did not report a version (older STM firmware?)");
    }
}
