#ifndef CLOUD_MQTT_H
#define CLOUD_MQTT_H

#include <Arduino.h>

// EVIQtech cloud (ThingsBoard MQTT) integration for the ESP8266 3-phase meter.
//
// Flow:
//   1. User enters an email in Settings -> POST /api/connectCloud.
//   2. Device registers over HTTPS at iot.eviqtech.com/api/device/registerDevice
//      and receives an "accessToken".
//   3. The token is the MQTT username; the device connects to iot.eviqtech.com:1883
//      and publishes V/I/P/E telemetry to v1/devices/me/telemetry.
//
// All network work happens only while WiFi (station) is connected.

void initCloud();
void serviceCloud();
void cloudRequestConnect(const String &email);
void cloudDisconnect();
String getCloudStatusJson();

// ---- Low-level MQTT access for the OTA module -------------------------------
bool cloudIsConnected();
const char *cloudAccessToken();
bool cloudPublish(const char *topic, const char *payload);
// Cloud OTA: send the queued log lines now and free the queue's RAM. MQTT stays
// connected so the download progress still reaches the widget.
void cloudFlushForOta();

// Mirror a log line to the cloud (buffered until MQTT is up).
void cloudLog(const String &msg);
void cloudLogf(const char *fmt, ...);

// Forward one STM32 event frame to the cloud. Sent as one telemetry point:
//   {"evFlag", "evPrev", "evTime", "eventMessage", v1..c4 (readings at that moment)}
// The dashboard widget decodes the bits the same way the ESP does (STM_BIT_TO_EV in
// main.cpp); eventMessage is the same events as text. Buffered while offline.
//   flag       event flags from this frame
//   prevFlag   flags from the previous frame (changed bits = flag ^ prevFlag)
//   stmLocalTs STM RTC time, IST wall-clock "local epoch" (0 if unset)
//   message    the decoded events, e.g. "R switched ON; Y - R switched OFF" (may be empty)
void cloudPublishStmEvent(uint32_t flag, uint32_t prevFlag, uint32_t stmLocalTs, const char *message);

#endif // CLOUD_MQTT_H
