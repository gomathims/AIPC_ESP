#ifndef HEAVY_LOAD_H
#define HEAVY_LOAD_H

#include <Arduino.h>
#include <IPAddress.h>
#include <ArduinoJson.h>

// Heavy load management via SuperSmart  (AIPC = client, SuperSmart = server)
//
// Rule (checked once a second while the toggle is ON):
//     total power now + SuperSmart load  >  maximum capacity   -> BLOCK
//     total power now + SuperSmart load  <  capacity - 5 %     -> ALLOW
//
// When the decision changes, AIPC sends it to SuperSmart:
//     POST http://<SuperSmart IP>/api/loadPermit
//     {"pin":"1234","allow":false,"totalW":4300,"capW":5000,"ssW":3000}
// and repeats it every minute (and every 10 s after a failed send) so a
// SuperSmart that restarts or misses one message still gets the right state.

// Call from the main loop (via serviceWiFiPortal). Does nothing when disabled.
void serviceHeavyLoad();

// Settings were saved: forget the old state and send the current one now.
void heavyLoadSettingsChanged();

// Adds "allow", "link" and "sentAgo" to the protection JSON for the web page.
void heavyLoadStatusJson(JsonObject h);

// "Scan" button: list the EVIQtech devices (mDNS "_eviqtech._tcp") on the same
// router as {"devices":[{"name":"pump","ip":"192.168.1.60"},...]}. Blocks ~1.5 s,
// so it is called only on request from the web page.
String heavyLoadScanJson();

#endif // HEAVY_LOAD_H
