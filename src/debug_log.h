#ifndef DEBUG_LOG_H
#define DEBUG_LOG_H

#include <Arduino.h>

// Flash-backed DEBUG log (LittleFS "/debug.bin"), shown on debug.html.
// Hidden page for technicians: no link anywhere, open it by typing /debug.html
// (login still needed). It cannot be cleared: when full the oldest entries roll off.
// Separate file, size limit and trimming from the operation log (/events.bin), so
// debug entries can never push out relay / overload events.
//
// Holds what the user / installer needs to trace the WiFi module itself: user
// actions (login, acknowledge, reset...), WiFi station + AP, internet time, main
// module RTC sync and validation, RTC battery, cloud and firmware updates.
//
// Record: 10 bytes = time (local epoch, 0 if the clock was not set) + code + a + v.
// The texts live in debug.html (DBG_MSG); the firmware stores only codes.
// New codes must be APPENDED so records already in flash keep their meaning.

enum DebugEvent : uint8_t {
    DBG_BOOT            = 1,   // WiFi module started; a = reset reason (0..6)

    // User actions (from the web pages, after a correct PIN unless noted)
    DBG_LOGIN_OK        = 10,
    DBG_LOGIN_FAIL      = 11,  // wrong PIN on the login page
    DBG_LOGOUT          = 12,
    DBG_ACK_ALERT       = 13,  // user acknowledged the changeover / inverter alert
    DBG_OVL_RESET       = 14,  // user sent an overload trip reset
    DBG_ENERGY_RESET    = 15,  // cumulative energy reset to 0
    DBG_LOG_CLEARED     = 16,  // operation (event) log cleared by the user (a = 0)
    DBG_SETTING         = 17,  // a = DebugSetting
    DBG_RESTART_REQ     = 18,  // restart requested from the web page

    // WiFi station
    DBG_WIFI_CONNECTING = 20,  // first attempt after boot / change / link loss
    DBG_WIFI_CONNECTED  = 21,  // v = RSSI (dBm)
    DBG_WIFI_FAILED     = 22,  // could not connect; a = WiFi status (1 no SSID, 4 failed, 6 wrong password, 7 disconnected)
    DBG_WIFI_LOST       = 23,  // connected link dropped

    // Access point (SoftAP)
    DBG_AP_STARTED      = 30,  // a = 1 password protected, 0 open
    DBG_AP_CLIENT_IN    = 31,  // a phone / laptop joined the AP; v = clients now
    DBG_AP_CLIENT_OUT   = 32,  // a client left the AP; v = clients now

    // Time
    DBG_NTP_OK          = 40,  // internet time received (first answer after WiFi connected)
    DBG_RTC_SENT        = 41,  // time sent to the main module RTC; a = DebugRtcReason
    DBG_RTC_NOT_SENT    = 42,  // send skipped: the WiFi module clock is not set; a = reason
    DBG_RTC_UNSET       = 43,  // RTC FAILED: main module time not set; v = battery (centivolts)
    DBG_RTC_MISMATCH    = 44,  // RTC FAILED: RTC vs internet off by v seconds (> 60 s)
    DBG_NET_TIME_FAIL   = 45,  // INTERNET TIME FAILED: no NTP v seconds after WiFi connected
    DBG_TIME_OK         = 46,  // RTC matches internet time again; v = difference (s)

    // RTC coin battery (from the main module)
    DBG_BATT_LOW        = 50,  // v = battery (centivolts)
    DBG_BATT_OK         = 51,  // back to normal; v = battery (centivolts)

    // Cloud
    DBG_CLOUD_CONNECTED = 60,
    DBG_CLOUD_FAILED    = 61,  // connect failed (logged once per outage); v = MQTT state
    DBG_CLOUD_LOST      = 62,  // connected link dropped
    DBG_CLOUD_REGISTER  = 63,  // device registration; v = HTTP code
    DBG_CLOUD_REMOVED   = 64,  // user disconnected the device from the cloud

    // Firmware updates
    DBG_OTA             = 70,  // a = DebugOtaSource; v = 1 OK, 0 failed (STM: v = result code)
    DBG_STM_VERSION     = 72,  // main module reported a (new) firmware version; v = packed (10203 = 1.2.3)
};

enum DebugSetting : uint8_t {
    DBG_SET_WIFI = 1, DBG_SET_NAME = 2, DBG_SET_AP_PASS = 3, DBG_SET_PIN = 4,
    DBG_SET_PROTECTION = 5, DBG_SET_WIFI_OFF = 6,
};

enum DebugRtcReason : uint8_t { DBG_RTC_LOGIN = 1, DBG_RTC_INTERNET = 2, DBG_RTC_HOURLY = 3 };

enum DebugOtaSource : uint8_t {
    DBG_OTA_WEB = 1,         // ESP firmware uploaded from the web page
    DBG_OTA_CLOUD_START = 2, // ESP firmware download from the cloud started
    DBG_OTA_CLOUD = 3,       // ESP firmware from the cloud (only failures: success reboots)
    DBG_OTA_STM = 4,         // main module firmware (stage 1, staged)
    DBG_OTA_STM_APPLY = 5,   // main module firmware (stage 2, applied)
    DBG_OTA_STM_CLOUD_START = 6, // main module firmware download from the cloud started
    DBG_OTA_STM_CLOUD = 7,   // main module firmware from the cloud: v = 1 installed, 0 failed
    DBG_OTA_WEB_START = 8,   // WiFi module firmware upload from the local web page started
    DBG_OTA_STM_WEB_START = 9, // main module firmware upload from the local web page started
    DBG_OTA_WEB_PIN = 10,    // local web page update refused: wrong PIN; v = 1 WiFi module, 2 main module
    DBG_OTA_STM_SAME = 11,   // main module update refused: same version already running; v = packed version
    DBG_OTA_STM_CHECK = 12,  // main module after an update: v = packed version it now reports
                             //   (the result text is in the cloud log / web message)
};

// Why the time is being sent to the main module RTC (set before `timesynced = true`).
extern uint8_t timeSyncReason;

void initDebugLog();       // after LittleFS is mounted (initEventLog). Call once in setup().
void serviceDebugLog();    // battery / AP client / boot checks. Call from loop().
void debugLog(uint8_t code, uint8_t a = 0, int32_t v = 0);   // append now (local clock)
String getDebugLogsPageJson(uint32_t page, uint32_t size);  // {"logs":[{ts,c,a,v}],"total","page","size","pages"}

#endif // DEBUG_LOG_H
