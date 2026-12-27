#pragma once
#include "moi_plugin.h"
#include "moi_service.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#if __has_include("bt_ble.h")
#include "bt_ble.h"
#endif
#if __has_include("bt_discovery.h")
#include "bt_discovery.h"
#endif

typedef enum { BT_CLASSIC, BT_DISCOVERY, BT_BLE } BtMode;
// Report provider support separately from transient radio and access state.
enum { BT_PAIRED_RFCOMM = 1, BT_DISCOVERY_CAP = 2, BT_GATT_CAP = 4,
       BT_SETTINGS = 8, BT_PAIR = 16 };
static void bt_capabilities(Sint64 token, BtMode mode, bool pairing, bool settings) {
    unsigned char flags = mode == BT_DISCOVERY ? BT_DISCOVERY_CAP :
        mode == BT_BLE ? BT_GATT_CAP :
        BT_PAIRED_RFCOMM | (pairing ? BT_PAIR : 0) | (settings ? BT_SETTINGS : 0);
    moi_service_reply(token, true, &flags, 1);
}
static void bt_error(Sint64 token, const char *reason) {
    moi_service_reply(token, false, reason, (int)strlen(reason));
}
static bool bt_text(Sint64 token, const char *text) {
    return moi_service_reply(token, true, text, (int)strlen(text));
}

static bool bt_hex(const unsigned char *p, int n) {
    for (int i = 0; i < n; i++) {
        bool dash = n == 17 ? i % 3 == 2 : i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? p[i] != (n == 17 ? ':' : '-') : !isxdigit(p[i])) return false;
    }
    return true;
}
static int bt_number(const void *p, int n) {
    const unsigned char *s = (const unsigned char *)p;
    if (n < 1 || n > 5) return -1;
    int x = 0;
    for (int i = 0; i < n; i++) {
        if (!isdigit(s[i])) return -1;
        x = x * 10 + (s[i] - '0');
    }
    return x;
}

// Validate even when an app bypasses the Scheme helpers with a raw command.
static bool bt_valid(BtMode mode, const char *name, const void *buf, int n) {
    const unsigned char *p = (const unsigned char *)buf;
    if (!strcmp(name, "capabilities") || !strcmp(name, "status") || !strcmp(name, "disconnect")) return n == 0;
#ifdef BT_INQUIRY_SECONDS
    if (mode == BT_DISCOVERY) return !strcmp(name, "scan") && n == 0;
#endif
#ifdef BT_GATT_HEADER
    if (mode == BT_BLE) {
        if (!strcmp(name, "scan")) return bt_number(p, n) >= 100 && bt_number(p, n) <= 30000;
        if (!strcmp(name, "connect")) {
#ifdef __APPLE__
            return n == 36 && bt_hex(p, 36);
#else
            return n == 17 && bt_hex(p, 17);
#endif
        }
        if (n < 72 || !bt_hex(p, 36) || !bt_hex(p+36, 36)) return false;
        if (!strcmp(name, "read")) return n == 72;
        if (!strcmp(name, "write")) return n > 72 && n <= 72 + BT_GATT_LIMIT;
        return !strcmp(name, "subscribe") && n == 73 && p[72] <= 1;
    }
#endif
    if (mode != BT_CLASSIC) return false;
    if (!strcmp(name, "paired") || !strcmp(name, "settings")) return n == 0;
    if (!strcmp(name, "pair")) return n == 17 && bt_hex(p, 17);
    if (!strcmp(name, "connect")) return n == 54 && bt_hex(p, 17) && p[17] == '\n' && bt_hex(p+18, 36);
    if (!strcmp(name, "read")) return bt_number(p, n) > 0 && bt_number(p, n) <= 65536;
    return !strcmp(name, "write") && n > 0 && n <= 65536;
}
