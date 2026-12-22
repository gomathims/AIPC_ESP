#include "protection.h"

#include "prefs_store.h"    // LittleFS-backed Preferences shim
#include "meter_state.h"
#include "heavy_load.h"

static Preferences protPrefs;
static const char *PROT_NS = "prot";

// Defaults (typical 230 V single-phase limits; user-adjustable on the web page).
PhaseProtection prot[PROT_PHASES] = {
    {false, 250.0f, 180.0f, 20.0f, 0.0f},
    {false, 250.0f, 180.0f, 20.0f, 0.0f},
    {false, 250.0f, 180.0f, 20.0f, 0.0f},
    {false, 250.0f, 180.0f, 20.0f, PROT_POWER_DEFAULT},   // UPS / Inverter
};

HeavyLoadMgmt heavyLoad = {false, HL_CAP_DEFAULT, HL_SS_DEFAULT, 0, "", ""};

// forFile = true  -> written to LittleFS (includes the PIN)
// forFile = false -> sent to the web page (PIN hidden, live link status added)
static void putHeavyLoad(JsonDocument &doc, bool forFile) {
    JsonObject h = doc["hl"].to<JsonObject>();
    h["en"] = heavyLoad.enabled;
    h["cap"] = heavyLoad.capW;
    h["ss"] = heavyLoad.ssW;
    h["ip"] = heavyLoad.ssIP ? IPAddress(heavyLoad.ssIP).toString() : "";
    h["name"] = heavyLoad.ssName;
    if (forFile) {
        h["pin"] = heavyLoad.ssPin;
    } else {
        h["pinSet"] = heavyLoad.ssPin[0] != '\0';
        heavyLoadStatusJson(h);   // heavy_load.cpp: allow/block + last send result
    }
}

static bool isPin4(const char *p) {
    if (strlen(p) != 4) return false;
    for (int i = 0; i < 4; i++) if (p[i] < '0' || p[i] > '9') return false;
    return true;
}

static float livePower(int i) {
    switch (i) {
        case 0: return powL1;
        case 1: return powL2;
        case 2: return powL3;
        default: return powL4;
    }
}

static void liveVI(int i, float &v, float &cur) {
    switch (i) {
        case 0: v = voltL1; cur = curL1; break;
        case 1: v = voltL2; cur = curL2; break;
        case 2: v = voltL3; cur = curL3; break;
        default: v = voltL4; cur = curL4; break;   // Inverter
    }
}

static const char *phaseStatus(int i) {
    if (!prot[i].enabled) return "off";
    if (!meterDataValid) return "—";
    float v, cur;
    liveVI(i, v, cur);
    if (v > prot[i].highV) return "HIGH VOLTAGE";
    if (v < prot[i].lowV) return "LOW VOLTAGE";
    if (cur > prot[i].highI) return "OVERLOAD";
    if (i == PROT_UPS_IDX && livePower(i) > prot[i].highP) return "OVER POWER";
    return "OK";
}

void initProtection() {
    protPrefs.begin(PROT_NS, /*readOnly=*/true);
    String cfg = protPrefs.getString("cfg", "");
    protPrefs.end();

    if (cfg.length()) {
        JsonDocument doc;
        if (!deserializeJson(doc, cfg) && doc["phases"].is<JsonArray>()) {
            JsonArray arr = doc["phases"].as<JsonArray>();
            for (int i = 0; i < PROT_PHASES && i < (int)arr.size(); i++) {
                prot[i].enabled = arr[i]["en"] | prot[i].enabled;
                prot[i].highV = arr[i]["hv"] | prot[i].highV;
                prot[i].lowV = arr[i]["lv"] | prot[i].lowV;
                prot[i].highI = arr[i]["hi"] | prot[i].highI;
                if (i == PROT_UPS_IDX) prot[i].highP = arr[i]["hp"] | prot[i].highP;
            }
            JsonObjectConst h = doc["hl"];
            if (h) {
                heavyLoad.enabled = h["en"] | false;
                heavyLoad.capW = h["cap"] | (uint16_t)HL_CAP_DEFAULT;
                heavyLoad.ssW = h["ss"] | (uint16_t)HL_SS_DEFAULT;
                IPAddress ip;
                heavyLoad.ssIP = ip.fromString(h["ip"] | "") ? uint32_t(ip) : 0;
                strlcpy(heavyLoad.ssName, h["name"] | "", sizeof(heavyLoad.ssName));
                strlcpy(heavyLoad.ssPin, h["pin"] | "", sizeof(heavyLoad.ssPin));
            }
        }
    }
}

String getProtectionJson() {
    JsonDocument doc;
    JsonArray arr = doc["phases"].to<JsonArray>();
    for (int i = 0; i < PROT_PHASES; i++) {
        float v, cur;
        liveVI(i, v, cur);
        JsonObject o = arr.add<JsonObject>();
        o["en"] = prot[i].enabled;
        o["hv"] = prot[i].highV;
        o["lv"] = prot[i].lowV;
        o["hi"] = prot[i].highI;
        o["v"] = round(v * 10.0) / 10.0;
        o["i"] = round(cur * 100.0) / 100.0;
        if (i == PROT_UPS_IDX) {
            o["hp"] = prot[i].highP;
            o["p"] = round(livePower(i) * 10.0) / 10.0;
        }
        o["status"] = phaseStatus(i);
    }
    putHeavyLoad(doc, false);
    String out;
    serializeJson(doc, out);
    return out;
}

bool saveProtectionFromJson(JsonDocument &doc) {
    if (!doc["phases"].is<JsonArray>()) return false;
    JsonArray arr = doc["phases"].as<JsonArray>();
    if (arr.size() < PROT_PHASES) return false;

    PhaseProtection tmp[PROT_PHASES];
    for (int i = 0; i < PROT_PHASES; i++) {
        tmp[i].enabled = arr[i]["en"] | false;
        tmp[i].highV = arr[i]["hv"] | 0.0f;
        tmp[i].lowV = arr[i]["lv"] | 0.0f;
        tmp[i].highI = arr[i]["hi"] | 0.0f;
        tmp[i].highP = (i == PROT_UPS_IDX) ? (arr[i]["hp"] | PROT_POWER_DEFAULT) : 0.0f;
        // Only enforce limits on phases the user actually enabled.
        // Ranges must match the web UI: Low 150-250 V, High 200-290 V (>Low), Overload 0.01-50 A,
        // UPS power limit 1-10000 W.
        if (tmp[i].enabled) {
            if (tmp[i].lowV < 150.0f || tmp[i].lowV > 250.0f) return false;
            if (tmp[i].highV < 200.0f || tmp[i].highV > 290.0f) return false;
            if (tmp[i].highV <= tmp[i].lowV) return false;
            if (tmp[i].highI < 0.01f || tmp[i].highI > 50.0f) return false;
            if (i == PROT_UPS_IDX &&
                (tmp[i].highP < PROT_POWER_MIN || tmp[i].highP > PROT_POWER_MAX)) return false;
        }
    }
    // Heavy load management: optional block, so an older client without "hl"
    // keeps the stored values. Watts checked only when enabled; SuperSmart's
    // load must be below the capacity or it could never be allowed to start.
    HeavyLoadMgmt hl = heavyLoad;
    JsonObjectConst h = doc["hl"];
    if (h) {
        hl.enabled = h["en"] | false;
        long cap = h["cap"] | 0L, ss = h["ss"] | 0L;
        if (hl.enabled) {
            if (cap < HL_W_MIN || cap > HL_W_MAX || ss < HL_W_MIN || ss > HL_W_MAX || ss >= cap) return false;
        }
        if (cap >= HL_W_MIN && cap <= HL_W_MAX) hl.capW = (uint16_t)cap;
        if (ss >= HL_W_MIN && ss <= HL_W_MAX) hl.ssW = (uint16_t)ss;

        // SuperSmart chosen from the Scan list: its IP ("" = none) + name for display.
        const char *ipStr = h["ip"] | "";
        IPAddress ip;
        if (*ipStr == '\0') hl.ssIP = 0;
        else if (ip.fromString(ipStr) && uint32_t(ip) != 0) hl.ssIP = uint32_t(ip);
        else return false;
        strlcpy(hl.ssName, h["name"] | "", sizeof(hl.ssName));
        // PIN: empty = keep the saved one (the page never receives it back).
        const char *pin = h["pin"] | "";
        if (*pin) {
            if (!isPin4(pin)) return false;
            strlcpy(hl.ssPin, pin, sizeof(hl.ssPin));
        }
        // To send anything AIPC needs both where (a chosen SuperSmart) and the password (PIN).
        if (hl.enabled && (hl.ssIP == 0 || hl.ssPin[0] == '\0')) return false;
    }

    for (int i = 0; i < PROT_PHASES; i++) prot[i] = tmp[i];
    bool hlChanged = memcmp(&hl, &heavyLoad, sizeof(hl)) != 0;
    heavyLoad = hl;
    if (hlChanged) heavyLoadSettingsChanged();   // send the current state again right away

    JsonDocument save;
    JsonArray sarr = save["phases"].to<JsonArray>();
    for (int i = 0; i < PROT_PHASES; i++) {
        JsonObject o = sarr.add<JsonObject>();
        o["en"] = prot[i].enabled;
        o["hv"] = prot[i].highV;
        o["lv"] = prot[i].lowV;
        o["hi"] = prot[i].highI;
        if (i == PROT_UPS_IDX) o["hp"] = prot[i].highP;
    }
    putHeavyLoad(save, true);
    String s;
    serializeJson(save, s);

    protPrefs.begin(PROT_NS, /*readOnly=*/false);
    protPrefs.putString("cfg", s);
    protPrefs.end();
    protectionDetailsSaved=true;
    return true;
}

bool protectionTripped() {
    for (int i = 0; i < PROT_PHASES; i++) {
        const char *s = phaseStatus(i);
        if (strcmp(s, "OK") != 0 && strcmp(s, "off") != 0 && strcmp(s, "—") != 0) {
            return true;
        }
    }
    return false;
}
