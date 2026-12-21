#ifndef OTA_UPDATE_H
#define OTA_UPDATE_H

#include <Arduino.h>
#include <ArduinoJson.h>

// Cloud (ThingsBoard) over-the-air updates for BOTH processors, kept fully separate:
//
//   WiFi module (ESP8266)  = ThingsBoard OTA package type FIRMWARE, title OTA_FW_TITLE
//                            -> fw_* shared attributes, "startOTA" RPC, /firmware download,
//                               flashed into the ESP itself (Updater) and rebooted.
//   Main module (STM32)    = ThingsBoard OTA package type SOFTWARE, title OTA_STM_TITLE
//                            -> sw_* shared attributes, "startStmOTA" RPC, /software
//                               download into LittleFS, then sent to the STM over the UART
//                               (stm_ota.cpp: stage 1 transfer + CRC, stage 2 apply).
//
// Nothing installs by itself: each update starts only from its own button in the cloud
// widget (its RPC). A package goes ONLY to the processor of its own type, and only if:
//   1. its title matches that processor (a wrong title is ignored and logged);
//   2. the downloaded image is really for that processor (ESP: ESP8266 image header;
//      STM: Cortex-M vector table at STM_APP_BASE) - checked before anything is written;
//   3. its checksum (MD5 / SHA256 from ThingsBoard) matches.
// Only one update (ESP or STM, cloud or web) can run at a time.
//
// NOTE: the ESP8266 has no A/B rollback. A bad image fails the checks / Update.end()
// and is not applied.

enum OTAState : uint8_t {
    OTA_IDLE = 0,
    OTA_DOWNLOADING = 1,
    OTA_UPDATING = 2,
    OTA_UPDATED = 3,
    OTA_FAILED = 4
};

// Main module (STM) cloud update steps, reported as sw_state.
enum StmCloudState : uint8_t {
    STMC_IDLE = 0,
    STMC_DOWNLOADING,   // cloud -> LittleFS
    STMC_FLASHING,      // LittleFS -> STM bank 2 (stage 1)
    STMC_APPLYING,      // STM installs it and restarts (stage 2)
    STMC_UPDATED,
    STMC_FAILED
};

struct FirmwareInfo {
    char title[64];
    char version[32];
    uint32_t size;
    char checksum[65];      // MD5=32 hex, SHA256=64 hex
    char checksumAlg[16];   // "MD5", "SHA256", etc.
    bool available;         // newer than the running version (STM: as reported in its event
                            // frame; older STM firmware without it: differs from the last cloud install)
};

// WiFi module (ESP)
extern FirmwareInfo targetFirmware;
extern volatile OTAState otaState;
extern volatile uint8_t otaProgress;    // 0-100
extern char otaErrorMessage[128];

// Main module (STM)
extern FirmwareInfo targetStmFirmware;
extern volatile StmCloudState stmCloudState;
extern volatile uint8_t stmCloudProgress;   // 0-100 within the current step
extern char stmCloudError[96];

void processOTASharedAttributes(JsonDocument &doc);
void handleStartOTARpc(const String &requestId);      // "startOTA"    -> WiFi module
void handleStartStmOTARpc(const String &requestId);   // "startStmOTA" -> main module
bool performOTAUpdate();      // ESP: run from loop() while otaState == OTA_DOWNLOADING
bool performStmOTAUpdate();   // STM: run from loop() while stmCloudState == STMC_DOWNLOADING
bool isOTAUpdateAvailable();
void otaOnStmVersionChanged();   // stm_version.cpp: main module reported a (new) version
void serviceStmOtaVerify();      // loop(): after a cloud install, check the version it reports
void publishOTAAttributes();
void requestOTASharedAttributes();
void initOTA();
void confirmFirmwareValid();   // no-op on ESP8266 (no rollback); kept for API parity

#endif // OTA_UPDATE_H
