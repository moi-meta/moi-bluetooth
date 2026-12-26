#pragma once
// Only staged for the ble feature. The byte layout is shared with Android.
#define BT_GATT_HEADER 72
#define BT_GATT_LIMIT 512
#define BT_GATT_QUEUE 8
static const char *bt_access(int flags, const char *name, int size) {
    if (!strcmp(name, "read")) return flags & 2 ? NULL : "not-readable";
    if (!strcmp(name, "subscribe")) return flags & 48 ? NULL : "not-subscribable";
    if (!(flags & 12)) return "not-writable";
    return !(flags & 8) && size > 20 ? "invalid-size" : NULL;
}
static void bt_value(Sint64 mount, const char *service, const char *characteristic,
                     const unsigned char *bytes, size_t n) {
    if (n > BT_GATT_LIMIT) return;
    char data[2200];
    int p = snprintf(data, sizeof data, "[\"%.36s\",\"%.36s\",[", service, characteristic);
    for (size_t i = 0; i < n; ++i)
        p += snprintf(data + p, sizeof data - p, "%s%u", i ? "," : "", (unsigned)bytes[i]);
    strcpy(data + p, "]]");
    moi_service_emit(mount, "value", data);
}
