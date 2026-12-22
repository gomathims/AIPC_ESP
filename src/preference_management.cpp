#include "preference_management.h"

#include "prefs_store.h"   // LittleFS-backed Preferences shim (ESP8266 has no NVS)

// All device settings live in a single namespace ("/nvs_dev.json" on LittleFS).
static Preferences prefs;
static const char *PREF_NS = "dev";

char ssidBuffer[33] = {0};
char wifiPassBuffer[65] = {0};
char deviceName[21] = DEV_DEFAULT_NAME;
char devicePin[9] = DEV_DEFAULT_PIN;
char apPassword[65] = {0};

bool isWiFiSet = false;
bool isAPPassSet = false;
volatile bool isWifiChanged = false;

IPAddress staStaticIP(0, 0, 0, 0);
IPAddress staGateway(0, 0, 0, 0);
IPAddress staSubnet(0, 0, 0, 0);
IPAddress staDns1(0, 0, 0, 0);
IPAddress staDns2(0, 0, 0, 0);

static IPAddress ipFromPref(const String &s) {
    IPAddress ip(0, 0, 0, 0);
    if (s.length() == 0 || !ip.fromString(s)) return IPAddress(0, 0, 0, 0);
    return ip;
}

bool isStaticIPSet() {
    return uint32_t(staStaticIP) != 0 && uint32_t(staGateway) != 0;
}

void initPreferences() {
    prefs.begin(PREF_NS, /*readOnly=*/true);

    staStaticIP = ipFromPref(prefs.getString("sip", ""));
    staGateway  = ipFromPref(prefs.getString("sgw", ""));
    staSubnet   = ipFromPref(prefs.getString("ssn", ""));
    staDns1     = ipFromPref(prefs.getString("sd1", ""));
    staDns2     = ipFromPref(prefs.getString("sd2", ""));

    String ssid = prefs.getString("ssid", "");
    String pass = prefs.getString("pass", "");
    String name = prefs.getString("name", DEV_DEFAULT_NAME);
    String pin = prefs.getString("pin", DEV_DEFAULT_PIN);
    String appw = prefs.getString("appw", "");

    strncpy(ssidBuffer, ssid.c_str(), sizeof(ssidBuffer) - 1);
    ssidBuffer[sizeof(ssidBuffer) - 1] = '\0';
    strncpy(wifiPassBuffer, pass.c_str(), sizeof(wifiPassBuffer) - 1);
    wifiPassBuffer[sizeof(wifiPassBuffer) - 1] = '\0';

    if (name.length() >= 4) {
        strncpy(deviceName, name.c_str(), sizeof(deviceName) - 1);
        deviceName[sizeof(deviceName) - 1] = '\0';
    }
    if (pin.length() == 4) {
        strncpy(devicePin, pin.c_str(), sizeof(devicePin) - 1);
        devicePin[sizeof(devicePin) - 1] = '\0';
    }
    strncpy(apPassword, appw.c_str(), sizeof(apPassword) - 1);
    apPassword[sizeof(apPassword) - 1] = '\0';

    isWiFiSet = (strlen(ssidBuffer) > 0);
    isAPPassSet = (strlen(apPassword) >= 8);

    prefs.end();
}

void saveWifiCreds(const char *ssid, const char *pass) {
    if (ssid == nullptr) ssid = "";
    if (pass == nullptr) pass = "";

    strncpy(ssidBuffer, ssid, sizeof(ssidBuffer) - 1);
    ssidBuffer[sizeof(ssidBuffer) - 1] = '\0';
    strncpy(wifiPassBuffer, pass, sizeof(wifiPassBuffer) - 1);
    wifiPassBuffer[sizeof(wifiPassBuffer) - 1] = '\0';

    prefs.begin(PREF_NS, /*readOnly=*/false);
    prefs.putString("ssid", ssidBuffer);
    prefs.putString("pass", wifiPassBuffer);
    prefs.end();

    isWiFiSet = (strlen(ssidBuffer) > 0);
    isWifiChanged = true;
}

void clearWifiCreds() {
    ssidBuffer[0] = '\0';
    wifiPassBuffer[0] = '\0';

    prefs.begin(PREF_NS, /*readOnly=*/false);
    prefs.remove("ssid");
    prefs.remove("pass");
    // A fixed IP belongs to the network being forgotten: back to DHCP.
    prefs.remove("sip");
    prefs.remove("sgw");
    prefs.remove("ssn");
    prefs.remove("sd1");
    prefs.remove("sd2");
    prefs.end();
    staStaticIP = staGateway = staSubnet = staDns1 = staDns2 = IPAddress(0, 0, 0, 0);

    isWiFiSet = false;
    isWifiChanged = true;
}

// "" -> ok (left 0.0.0.0); otherwise must be a dotted IPv4 address.
static bool parseOptionalIP(const char *s, IPAddress &out) {
    out = IPAddress(0, 0, 0, 0);
    if (s == nullptr || *s == '\0') return true;
    return out.fromString(s);
}

// A valid mask is a run of 1-bits followed by 0-bits (e.g. 255.255.255.0).
static bool isValidMask(IPAddress m) {
    uint32_t v = ((uint32_t)m[0] << 24) | ((uint32_t)m[1] << 16) | ((uint32_t)m[2] << 8) | m[3];
    if (v == 0) return false;
    uint32_t inv = ~v;
    return (inv & (inv + 1)) == 0;
}

const char *saveStaticIP(const char *ip, const char *gw, const char *mask,
                         const char *dns1, const char *dns2) {
    IPAddress nIp, nGw, nMask, nD1, nD2;
    if (!parseOptionalIP(ip, nIp) || !parseOptionalIP(gw, nGw) || !parseOptionalIP(mask, nMask) ||
        !parseOptionalIP(dns1, nD1) || !parseOptionalIP(dns2, nD2)) {
        return "Invalid IPv4 address format";
    }

    if (uint32_t(nIp) == 0) {
        // Empty preferred IP = automatic (DHCP). Clear everything.
        nGw = nMask = nD1 = nD2 = IPAddress(0, 0, 0, 0);
    } else {
        if (uint32_t(nGw) == 0) return "Gateway IP is required with a fixed IP";
        if (uint32_t(nMask) == 0) nMask = IPAddress(255, 255, 255, 0);
        if (!isValidMask(nMask)) return "Invalid subnet mask";
        if (uint32_t(nIp) == uint32_t(nGw)) return "Device IP and gateway IP must be different";
        if ((uint32_t(nIp) & uint32_t(nMask)) != (uint32_t(nGw) & uint32_t(nMask))) {
            return "Device IP and gateway must be in the same network (check the subnet mask)";
        }
        // The device's own hotspot is 192.168.4.1/24; a fixed IP there would clash with it.
        if (nIp[0] == 192 && nIp[1] == 168 && nIp[2] == 4) {
            return "192.168.4.x is used by the device hotspot, choose another IP";
        }
        uint32_t host = uint32_t(nIp) & ~uint32_t(nMask);
        if (host == 0 || host == (~uint32_t(nMask))) {
            return "This IP is the network or broadcast address, choose another IP";
        }
    }

    staStaticIP = nIp;
    staGateway = nGw;
    staSubnet = nMask;
    staDns1 = nD1;
    staDns2 = nD2;

    prefs.begin(PREF_NS, /*readOnly=*/false);
    if (uint32_t(nIp) == 0) {
        prefs.remove("sip");
        prefs.remove("sgw");
        prefs.remove("ssn");
        prefs.remove("sd1");
        prefs.remove("sd2");
    } else {
        prefs.putString("sip", nIp.toString());
        prefs.putString("sgw", nGw.toString());
        prefs.putString("ssn", nMask.toString());
        if (uint32_t(nD1)) prefs.putString("sd1", nD1.toString()); else prefs.remove("sd1");
        if (uint32_t(nD2)) prefs.putString("sd2", nD2.toString()); else prefs.remove("sd2");
    }
    prefs.end();
    return nullptr;
}

bool saveDeviceName(const char *name) {
    if (name == nullptr) return false;
    size_t len = strlen(name);
    if (len < 4 || len > 20) return false;

    strncpy(deviceName, name, sizeof(deviceName) - 1);
    deviceName[sizeof(deviceName) - 1] = '\0';

    prefs.begin(PREF_NS, /*readOnly=*/false);
    prefs.putString("name", deviceName);
    prefs.end();
    return true;
}

bool saveDevicePin(const char *pin) {
    if (pin == nullptr || strlen(pin) != 4) return false;
    for (int i = 0; i < 4; i++) {
        if (pin[i] < '0' || pin[i] > '9') return false;
    }
    strncpy(devicePin, pin, sizeof(devicePin) - 1);
    devicePin[sizeof(devicePin) - 1] = '\0';

    prefs.begin(PREF_NS, /*readOnly=*/false);
    prefs.putString("pin", devicePin);
    prefs.end();
    return true;
}

bool verifyDevicePin(const char *pin) {
    if (pin == nullptr) return false;
    return strncmp(pin, devicePin, sizeof(devicePin)) == 0 && strlen(pin) == strlen(devicePin);
}

bool saveAPPassword(const char *pass) {
    if (pass == nullptr) pass = "";
    size_t len = strlen(pass);
    if (len > 0 && len < 8) return false;   // WPA2 minimum
    if (len > 63) return false;

    strncpy(apPassword, pass, sizeof(apPassword) - 1);
    apPassword[sizeof(apPassword) - 1] = '\0';
    isAPPassSet = (len >= 8);

    prefs.begin(PREF_NS, /*readOnly=*/false);
    prefs.putString("appw", apPassword);
    prefs.end();
    return true;
}
