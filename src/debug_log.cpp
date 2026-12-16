#include "debug_log.h"

#include <LittleFS.h>
#include <ArduinoJson.h>
#include <ESP8266WiFi.h>
extern "C" {
#include <user_interface.h>   // struct rst_info (ESP.getResetInfoPtr()->reason)
}

#include "time_util.h"
#include "meter_state.h"
#include "cloud_mqtt.h"

#define DBG_PATH       "/debug.bin"
#define DBG_TMP_PATH   "/debug.tmp"
// Rolling log, not erasable from the web: at DBG_MAX_BYTES (5000 records) the oldest
// DBG_DROP_RECS records are dropped and the new ones keep coming, so it always holds
// the newest 4900..5000 entries. Dropping 100 at a time (not one) means the file is
// rewritten only once per 100 new entries.
#define DBG_MAX_BYTES  50000U
#define DBG_DROP_RECS  100U

// Repeat guard: the same code + a + v again within this time is not stored again
// (e.g. a page retrying a wrong PIN in a loop).
#define DBG_REPEAT_MS  3000UL

// RTC coin battery (CR2032, 3 V nominal). Low below 2.6 V; "OK again" only above
// 2.8 V, so a battery sitting near the limit doesn't log on/off all day. The
// level must hold for BATT_HOLD_MS (and the main module must be sending frames).
#define BATT_LOW_V     2.60f
#define BATT_OK_V      2.80f
#define BATT_HOLD_MS   60000UL

#define DBG_SERVICE_MS 1000UL

struct __attribute__((packed)) DbgRec {
    uint32_t ts;   // local-wall epoch (0 if the clock was not set)
    uint8_t code;  // DebugEvent
    uint8_t a;     // small detail (reason / source / status)
    int32_t v;     // value (RSSI, seconds, centivolts, HTTP code...)
};                 // 10 bytes

uint8_t timeSyncReason = 0;

static bool dbgReady = false;
static uint8_t lastCode = 0, lastA = 0;
static int32_t lastV = 0;
static unsigned long lastAt = 0;

// ----------------------------------------------------------------------------
static void trimDebug() {
    File f = LittleFS.open(DBG_PATH, "r");
    if (!f) return;
    size_t sz = f.size();
    size_t keep = DBG_MAX_BYTES - DBG_DROP_RECS * sizeof(DbgRec);
    keep -= keep % sizeof(DbgRec);
    if (sz <= keep) { f.close(); return; }

    // Start on a record boundary even if the file ever got a partial record.
    size_t from = sz - keep;
    from -= from % sizeof(DbgRec);
    f.seek(from);
    File t = LittleFS.open(DBG_TMP_PATH, "w");
    if (!t) { f.close(); return; }
    uint8_t buf[250];   // multiple of the record size
    while (f.available()) {
        int n = f.read(buf, sizeof(buf));
        if (n <= 0) break;
        t.write(buf, n);
        yield();
    }
    f.close();
    t.close();
    // LittleFS rename replaces the old file in one step: a power cut here leaves either
    // the old or the new log, never none.
    LittleFS.rename(DBG_TMP_PATH, DBG_PATH);
}

void debugLog(uint8_t code, uint8_t a, int32_t v) {
    if (!dbgReady) return;
    unsigned long now = millis();
    if (code == lastCode && a == lastA && v == lastV && lastAt != 0 && now - lastAt < DBG_REPEAT_MS) return;
    lastCode = code; lastA = a; lastV = v; lastAt = now | 1UL;

    DbgRec r;
    r.ts = localWallEpoch();
    r.code = code;
    r.a = a;
    r.v = v;

    File f = LittleFS.open(DBG_PATH, "a");
    if (f && f.size() >= DBG_MAX_BYTES) {
        f.close();
        trimDebug();
        f = LittleFS.open(DBG_PATH, "a");
    }
    if (f) {
        f.write((const uint8_t *)&r, sizeof(r));
        f.close();
    }
}

// ----------------------------------------------------------------------------
void initDebugLog() {
    // LittleFS is mounted by initEventLog(); begin() again is harmless.
    dbgReady = LittleFS.begin();
    if (dbgReady) LittleFS.remove(DBG_TMP_PATH);   // half-written copy from a power cut mid-trim
}

// Boot record: written once the clock is set (so it has a real time), or after
// 30 s without a clock so every restart is still recorded.
static void serviceBoot() {
    static bool done = false;
    static unsigned long first = 0;
    if (done) return;
    if (first == 0) first = millis() | 1UL;
    if (localWallEpoch() != 0 || millis() - first > 30000UL) {
        done = true;
        debugLog(DBG_BOOT, (uint8_t)ESP.getResetInfoPtr()->reason, 0);
    }
}

static void serviceBattery() {
    static bool low = false;
    static unsigned long since = 0;   // when the level first crossed the limit
    if (!meterDataValid || millis() - meterLastUpdate > 5000UL) { since = 0; return; }

    float v = bateryVoltag;
    if (isnan(v) || v < 0.0f || v > 5.0f) { since = 0; return; }   // garbage frame
    bool crossed = low ? (v >= BATT_OK_V) : (v < BATT_LOW_V);
    if (!crossed) { since = 0; return; }
    if (since == 0) { since = millis() | 1UL; return; }
    if (millis() - since < BATT_HOLD_MS) return;

    since = 0;
    low = !low;
    int32_t cv = (int32_t)lroundf(v * 100.0f);
    debugLog(low ? DBG_BATT_LOW : DBG_BATT_OK, 0, cv);
    if (low) cloudLogf("[RTC] RTC battery LOW: %.2f V - replace the coin cell", v);
    else     cloudLogf("[RTC] RTC battery OK again: %.2f V", v);
}

// Clients joining / leaving the access point. Polled (the SDK's station events run
// in system context, where writing to flash is not safe).
static void serviceApClients() {
    static int lastN = 0;
    WiFiMode_t m = WiFi.getMode();
    int n = (m == WIFI_AP || m == WIFI_AP_STA) ? WiFi.softAPgetStationNum() : 0;
    if (n == lastN) return;
    debugLog(n > lastN ? DBG_AP_CLIENT_IN : DBG_AP_CLIENT_OUT, 0, n);
    lastN = n;
}

void serviceDebugLog() {
    static unsigned long last = 0;
    if (!dbgReady || millis() - last < DBG_SERVICE_MS) return;
    last = millis();
    serviceBoot();
    serviceBattery();
    serviceApClients();
}

// ----------------------------------------------------------------------------
// One page, newest first (page 0 = newest). Only that page is read from flash.
String getDebugLogsPageJson(uint32_t page, uint32_t size) {
    if (size == 0) size = 50;
    if (size > 100) size = 100;

    JsonDocument doc;
    JsonArray arr = doc["logs"].to<JsonArray>();
    uint32_t cnt = 0;

    if (dbgReady) {
        File f = LittleFS.open(DBG_PATH, "r");
        if (f) {
            cnt = f.size() / sizeof(DbgRec);
            uint32_t pages = cnt ? (cnt + size - 1) / size : 1;
            if (page >= pages) page = pages - 1;

            uint32_t first = page * size;
            uint32_t last = first + size;
            if (last > cnt) last = cnt;
            if (first < last) {
                uint32_t n = last - first;
                DbgRec recs[100];
                f.seek((cnt - last) * sizeof(DbgRec));
                uint32_t got = 0;
                while (got < n && f.read((uint8_t *)&recs[got], sizeof(DbgRec)) == sizeof(DbgRec)) got++;
                for (int i = (int)got - 1; i >= 0; i--) {
                    JsonObject o = arr.add<JsonObject>();
                    o["ts"] = recs[i].ts;
                    o["c"] = recs[i].code;
                    o["a"] = recs[i].a;
                    o["v"] = recs[i].v;
                }
            }
            f.close();
        }
    }

    doc["total"] = cnt;
    doc["page"] = page;
    doc["size"] = size;
    doc["pages"] = cnt ? (cnt + size - 1) / size : 1;

    String out;
    serializeJson(doc, out);
    return out;
}
