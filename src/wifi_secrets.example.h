// Optional build-time Wi-Fi default.
//
// Normally you do not need this file: without a configured network the device opens
// the access point "PS5-Remote-XXXX" and you enter your Wi-Fi at http://192.168.4.1/.
// If you prefer, copy this file to wifi_secrets.h (ignored by git) and fill it in.
// It is only used when no network has been saved on the device yet.
#pragma once

#define WIFI_SSID     "your-ssid"
#define WIFI_PASSWORD "your-password"
