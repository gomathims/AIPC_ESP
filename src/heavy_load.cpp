#include "heavy_load.h"

#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266mDNS.h>

#include "protection.h"   // heavyLoad settings (capacity, SuperSmart load, IP, PIN)
#include "meter_state.h"  // live power: powL1..powL4, meterDataValid
#include "cloud_mqtt.h"   // cloudLogf (service log)

// ---- Timings -----------------------------------------------------------------
#define HL_CHECK_MS      1000UL    // look at the power once a second
#define HL_BLOCK_MS      5000UL    // must stay over the limit 5 s before BLOCK (ignore motor-start spikes)
#define HL_ALLOW_MS     10000UL    // must stay under (limit - 5 %) 10 s before ALLOW again
#define HL_REPEAT_MS    60000UL    // re-send the current state every minute
#define HL_RETRY_MS     10000UL    // after a failed send, try again in 10 s
#define HL_HTTP_TIMEOUT  1500      // ms; SuperSmart is on the same router, so it answers fast

// ---- State -------------------------------------------------------------------
static bool allow = true;           // current decision
static bool needSend = true;        // decision changed / settings saved -> send now
static bool waiting = false;        // the "change" condition is true, timer running
static unsigned long waitSince = 0; // when it became true
static unsigned long lastCheck = 0;
static unsigned long lastSend = 0;
static bool everSent = false;
static int lastCode = 0;            // last HTTP result (200 = SuperSmart accepted)
static float lastTotalW = 0;

// ---- Scan: list the EVIQtech devices on the same router -----------------------
// Runs ONLY when the user presses "Scan" on the Protection page (never in the
// background). EVIQtech devices (SuperSmart, AIPC, ...) announce the mDNS service
// "_eviqtech._tcp" under their device name, so one question finds them all.
String heavyLoadScanJson() {
    JsonDocument doc;
    JsonArray list = doc["devices"].to<JsonArray>();
    if (WiFi.status() == WL_CONNECTED) {
        uint32_t n = MDNS.queryService("eviqtech", "tcp", 1500);   // collect answers for 1.5 s
        IPAddress self = WiFi.localIP();
        for (uint32_t i = 0; i < n; i++) {
            IPAddress ip = MDNS.answerIP(i);
            if (uint32_t(ip) == 0 || ip == self) continue;           // skip this AIPC itself
            String name = MDNS.answerHostname(i);                    // e.g. "pump.local"
            int dot = name.indexOf('.');
            if (dot > 0) name.remove(dot);                           // show just "pump"
            JsonObject d = list.add<JsonObject>();
            d["name"] = name;
            d["ip"] = ip.toString();
        }
        MDNS.removeQuery();                                          // free the answer memory
    }
    String out;
    serializeJson(doc, out);
    return out;
}

// Send the decision to SuperSmart. Returns the HTTP code (<= 0 = no connection).
static int sendToSuperSmart(float totalW) {
    WiFiClient client;
    HTTPClient http;
    http.setTimeout(HL_HTTP_TIMEOUT);

    String url = "http://" + IPAddress(heavyLoad.ssIP).toString() + "/api/loadPermit";
    if (!http.begin(client, url)) return -1;
    http.addHeader("Content-Type", "application/json");

    char body[112];
    snprintf(body, sizeof(body),
             "{\"pin\":\"%s\",\"allow\":%s,\"totalW\":%d,\"capW\":%u,\"ssW\":%u}",
             heavyLoad.ssPin, allow ? "true" : "false", (int)totalW,
             heavyLoad.capW, heavyLoad.ssW);

    int code = http.POST((uint8_t *)body, strlen(body));
    http.end();
    return code;
}

static bool releasePending = false;   // toggle turned OFF: tell SuperSmart "allow" once

void heavyLoadSettingsChanged() {
    if (!heavyLoad.enabled && everSent) releasePending = true;
    allow = true;        // start fresh; the next check decides again
    waiting = false;
    needSend = true;
    lastCheck = 0;
}

void serviceHeavyLoad() {
    if (!heavyLoad.enabled || heavyLoad.ssIP == 0) {
        // Feature switched off: release SuperSmart so it is not left blocked.
        if (releasePending && heavyLoad.ssIP && WiFi.status() == WL_CONNECTED) {
            allow = true;
            lastCode = sendToSuperSmart(lastTotalW);
            releasePending = false;
            everSent = false;
        }
        return;
    }
    releasePending = false;

    unsigned long now = millis();
    if (now - lastCheck < HL_CHECK_MS) return;
    lastCheck = now;

    // Without fresh readings or a router connection we can't decide or send.
    if (!meterDataValid || WiFi.status() != WL_CONNECTED) return;

    // 1) Total power AIPC is supplying right now: three phases + inverter channel.
    //    (In a mains failure L1..L3 read ~0 and the inverter carries the load.)
    float totalW = powL1 + powL2 + powL3 + powL4;
    lastTotalW = totalW;
    float needW = totalW + heavyLoad.ssW;   // what it would be if SuperSmart switched ON

    // 2) Should the decision change? Two thresholds (hysteresis), so a reading
    //    sitting right at the limit doesn't flip ALLOW/BLOCK every second.
    bool wantChange = allow ? (needW > heavyLoad.capW)
                            : (needW < (heavyLoad.capW * 0.95f));

    // 3) The change must last a few seconds before we act on it.
    if (!wantChange) {
        waiting = false;
    } else if (!waiting) {
        waiting = true;
        waitSince = now;
    } else if (now - waitSince >= (allow ? HL_BLOCK_MS : HL_ALLOW_MS)) {
        allow = !allow;
        waiting = false;
        needSend = true;
        cloudLogf("[HeavyLoad] %s: total %d W + SuperSmart %u W vs capacity %u W",
                  allow ? "ALLOW" : "BLOCK", (int)totalW, heavyLoad.ssW, heavyLoad.capW);
    }

    // 4) Send when it changed, again every minute, or retry sooner after a failure.
    bool failed = everSent && lastCode != 200;
    if (needSend || now - lastSend >= (failed ? HL_RETRY_MS : HL_REPEAT_MS)) {
        lastCode = sendToSuperSmart(totalW);
        lastSend = millis();
        everSent = true;
        needSend = false;
        if (lastCode != 200) cloudLogf("[HeavyLoad] SuperSmart did not accept (code %d)", lastCode);
    }
}

void heavyLoadStatusJson(JsonObject h) {
    h["allow"] = allow;
    h["totalW"] = (int)lastTotalW;
    h["link"] = !everSent ? "—" : (lastCode == 200 ? "ok" : "fail");
    h["code"] = lastCode;
    h["sentAgo"] = everSent ? (long)((millis() - lastSend) / 1000) : -1;   // seconds
}
