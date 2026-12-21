#include "stm_version.h"

#include "cloud_mqtt.h"   // cloudLogf
#include "debug_log.h"
#include "ota_update.h"   // otaOnStmVersionChanged

static uint32_t verRaw = 0;
static uint32_t verSeq = 0;

String fwVersionString(uint32_t raw) {
    char b[16];
    snprintf(b, sizeof(b), "%lu.%lu.%lu", (unsigned long)(raw / 10000UL),
             (unsigned long)((raw / 100UL) % 100UL), (unsigned long)(raw % 100UL));
    return String(b);
}

bool parseFwVersion(const char *s, uint32_t &raw) {
    if (!s) return false;
    for (const char *p = s; *p; p++) {
        if (!isdigit((unsigned char)*p)) continue;
        if (p > s && isdigit((unsigned char)p[-1])) continue;   // start of a number only
        unsigned long a = 0, b = 0, c = 0;
        int n = 0;
        if (sscanf(p, "%lu.%lu.%lu%n", &a, &b, &c, &n) == 3 && n > 0) {
            if (b > 99 || c > 99 || a > 9999) return false;
            raw = (uint32_t)(a * 10000UL + b * 100UL + c);
            return true;
        }
    }
    return false;
}

void stmVersionReported(uint32_t raw) {
    bool changed = (verSeq == 0) || raw != verRaw;
    verRaw = raw;
    verSeq++;
    if (!changed) return;
    String v = fwVersionString(raw);
    cloudLogf("[STM] main module firmware v%s", v.c_str());
    debugLog(DBG_STM_VERSION, 0, (int32_t)raw);
    otaOnStmVersionChanged();   // re-check the assigned cloud package, report it
}

bool     stmVersionKnown()  { return verSeq > 0; }
uint32_t stmVersionRaw()    { return verRaw; }
uint32_t stmVersionSeq()    { return verSeq; }
String   stmVersionString() { return verSeq ? fwVersionString(verRaw) : String(""); }
