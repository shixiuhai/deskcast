// Copy to `secrets.h` for local development defaults. `secrets.h` is in
// .gitignore and must never be committed.
//
// These values are only used as first-boot defaults when NVS has no config.
// Normally WiFi and host address are set through the SoftAP setup portal
// (hold BOOT for 2.5s, or first boot with no config -> AP `DeskCast-XXXX`,
// open http://192.168.4.1 on your phone).
#pragma once
#define WIFI_SSID "your-2.4g-ssid"
#define WIFI_PASS "your-wifi-password"
#define HOST_IP   "192.168.1.100"
#define HOST_PORT 8098
