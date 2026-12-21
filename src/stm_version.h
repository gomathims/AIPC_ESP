#ifndef STM_VERSION_H
#define STM_VERSION_H

#include <Arduino.h>

// Main module (STM32) firmware version.
//
// The STM puts it in EVERY event frame (STM main.c, EVENT_PAYLOAD_LEN = 8 + 4):
//   [0]=0xEE [1]=0xAE [2]=LEN(12) [3..6]=time u32 LE [7..10]=eventFlag u32 LE
//   [11..14]=version u32 LE = major*10000 + minor*100 + patch   [15]=checksum
// e.g. 1.0.0 -> 10000, 1.2.3 -> 10203. So minor and patch can only be 0..99.
// The STM sends an event frame at every start (restart bit 31), so the version is
// known shortly after the STM boots and is re-confirmed right after an update.
// Older STM firmware sends LEN 8 (no version): then the version stays unknown.

void     stmVersionReported(uint32_t raw);   // called by the event-frame parser
bool     stmVersionKnown();                  // a version was received since the ESP started
uint32_t stmVersionRaw();                    // packed value, 0 if unknown
uint32_t stmVersionSeq();                    // +1 for every event frame that carried a version
String   stmVersionString();                 // "1.0.1", "" if unknown

// "1.0.1", "v1.0.1", "firmware_v1.16.4.241_2026-09-17.bin" -> packed (first a.b.c found).
// false if there is no a.b.c, or minor / patch > 99 (cannot be packed like the STM does).
bool     parseFwVersion(const char *s, uint32_t &raw);
String   fwVersionString(uint32_t raw);      // 10203 -> "1.2.3"

// One checked event frame from the STM: payload = bytes [3 .. 3+len-1], len 8 or 12.
// Defined in main.cpp (event log, cloud, version). Also used by stm_ota.cpp, which
// reads the UART itself while the STM restarts after an update.
void     stmEventFramePayload(const uint8_t *payload, uint8_t len);

#endif // STM_VERSION_H
