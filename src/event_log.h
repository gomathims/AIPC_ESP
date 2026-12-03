#ifndef EVENT_LOG_H
#define EVENT_LOG_H

#include <Arduino.h>

// Flash-backed operation log (LittleFS) for the 3-phase meter.
// Records device events as compact binary records and serves them to the web UI.
//
// For now the only logged event is BOOT / restart (carrying the ESP8266 reset
// reason: power-on, watchdog, exception, external, software). More event types
// (e.g. metering thresholds) can be added later via logEvent().

// Event codes.
enum MeterEvent : uint8_t {
    EV_BOOT = 0,          // device (re)started; aux = reset reason
    // STM32 front-end relay/overload bits. aux: 1 = ON / overload present, 0 = OFF / cleared.
    EV_R_MAIN = 1,        // R phase main relay
    EV_Y_MAIN = 2,        // Y phase main relay
    EV_B_MAIN = 3,        // B phase main relay
    EV_YR_AUX = 4,        // Y-R aux relay
    EV_BR_AUX = 5,        // B-R aux relay
    EV_RY_AUX = 6,        // R-Y aux relay
    EV_BY_AUX = 7,        // B-Y aux relay
    EV_RB_AUX = 8,        // R-B aux relay
    EV_YB_AUX = 9,        // Y-B aux relay
    EV_OVERLOAD_R = 10,   // R phase overload
    EV_OVERLOAD_Y = 11,   // Y phase overload
    EV_OVERLOAD_B = 12,   // B phase overload
    EV_STM_RESTART = 13,  // STM32 front-end restarted; aux unused
    // Added later — new codes appended so records already stored in flash keep their meaning.
    EV_UPS_MAIN = 14,     // UPS main relay
    EV_UPS_AUX = 15,      // UPS aux relay
    EV_OVERLOAD_INV = 16, // Inverter (UPS) overload
    EV_OVERPOWER_INV = 17,// Inverter (UPS) excess power consumption
    // Overload while a line was also feeding another output: the STM drops that aux relay.
    EV_OVERLOAD_RY = 18,  // R line feeding Y output
    EV_OVERLOAD_RB = 19,  // R line feeding B output
    EV_OVERLOAD_YR = 20,  // Y line feeding R output
    EV_OVERLOAD_YB = 21,  // Y line feeding B output
    EV_OVERLOAD_BY = 22,  // B line feeding Y output
    EV_OVERLOAD_BR = 23,  // B line feeding R output
    EV_NO_CHANGEOVER = 24,// healthy lines cannot take the failed line's load
    EV_INV_NO_CAPACITY = 25,// inverter cannot take the load (over its power limit)
    EV_OVERLOAD_CLEARED = 26,// every overload / over-power bit (11-21) back to 0 (STM reset buttons)
};

// STM32 event-flag bit -> event code. Bits 0-8 relays, 9-10 UPS relays,
// 11 R, 12 R-Y, 13 R-B, 14 Y, 15 Y-R, 16 Y-B, 17 B, 18 B-Y, 19 B-R overloads,
// 20 inverter overload, 21 inverter excess power, 22 changeover not possible,
// 23 inverter cannot take the load, 24-30 unused, 31 = one-shot "STM32 restarted" pulse.
#define STM_EV_RESTART_BIT 31

void initEventLog();        // mount LittleFS. Call once in setup().
void serviceEventLog();     // append the deferred boot record once the clock is set. Call from loop().
void logEvent(uint8_t ev, uint8_t aux);                    // append now, timestamped with the local clock.
void logEventAt(uint8_t ev, uint8_t aux, uint32_t ts);      // append with an explicit timestamp (e.g. from the STM32).
String getLogsPageJson(uint32_t page, uint32_t size);  // {"logs":[...],"total","page","size","pages"}; page 0 = newest.
String getLogsJson();       // {"logs":[{ts,ev,rc}, ...]} newest-first, capped.
bool clearEventLog();       // delete the log file.

#endif // EVENT_LOG_H
