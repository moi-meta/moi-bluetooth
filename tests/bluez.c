// GTestDBus supplies a fresh bus. No access to the host BlueZ daemon or radio.
// Emulate BlueZ on the private bus, including a real Unix FD for Profile1.
#include <stdio.h>
#include <gio/gio.h>
#include <sys/socket.h>
#include <unistd.h>
#include "moi_service.h"
extern const MoiDesktopService moi_service_moi_bluetooth;
extern const MoiDesktopService moi_service_moi_bluetooth_ble;
#define ADDR "00:12:34:56:78:9A"
#define SID "0000180f-0000-1000-8000-00805f9b34fb"
#define CID "00002a19-0000-1000-8000-00805f9b34fb"
#define AD "/org/bluez/hci0"
#define DEV AD "/dev_00_12_34_56_78_9A"
#define SVC DEV "/service001"
#define CH SVC "/char001"

typedef struct { Sint64 id; bool ok; unsigned char data[1024]; int n; } Reply;
static GAsyncQueue *replies;
static int peer = -1;
static char *profile;
static int writes, subscriptions;
static gint pair_calls, pair_cancelled;
#define NEW_ADDR "00:12:34:56:78:AA"
bool moi_service_reply(Sint64 id, bool ok, const void *b, int n) {
    Reply *r = g_new0(Reply,1);
    g_assert_cmpint(n,<,sizeof r->data);
    r->id = id;
    r->ok = ok;
    r->n = n;
    if (n) memcpy(r->data,b,n);
    g_async_queue_push(replies,r);
    return true;
}
bool moi_service_emit(Sint64 mount, const char *kind, const char *data) {
    if (!strcmp(kind,"value")) moi_service_reply(-1,true,data,strlen(data));
    return true;
}
static GVariant *parse(const char *text) {
    GError *e = NULL;
    GVariant *v = g_variant_parse(NULL,text,NULL,NULL,&e);
    g_assert_no_error(e);
    return v;
}
static GDBusMessage *respond(GDBusConnection *bus,GDBusMessage *m,gboolean incoming,gpointer unused) {
    if (!incoming || g_dbus_message_get_message_type(m) != G_DBUS_MESSAGE_TYPE_METHOD_CALL) return m;
    const char *method = g_dbus_message_get_member(m);
    GDBusMessage *reply = g_dbus_message_new_method_reply(m);
    if (!strcmp(method,"GetManagedObjects")) {
        g_autoptr(GVariant) tree = parse("(@a{oa{sa{sv}}} {"
            "'" AD "':{'org.bluez.Adapter1':{'Powered':<true>}},"
            "'" DEV "':{'org.bluez.Device1':{'Adapter':<objectpath '" AD "'>,'Paired':<true>,"
            "'Connected':<true>,'ServicesResolved':<true>,'RSSI':<int16 -62>,"
            "'Address':<'" ADDR "'>,'Alias':<'Echo'>}},"
            "'" AD "/dev_00_12_34_56_78_AA':{'org.bluez.Device1':{'Adapter':<objectpath '" AD "'>,'Paired':<false>,"
            "'Address':<'" NEW_ADDR "'>}},"
            "'" SVC "':{'org.bluez.GattService1':{'Device':<objectpath '" DEV "'>,'UUID':<'" SID "'>}},"
            "'" CH "':{'org.bluez.GattCharacteristic1':{'Service':<objectpath '" SVC "'>,'UUID':<'" CID "'>,"
            "'Flags':<['read','write','notify']>}}},)");
        g_dbus_message_set_body(reply,tree);
    } else if (!strcmp(method,"Pair")) {
        int attempt = g_atomic_int_add(&pair_calls,1);
        g_assert_cmpstr(g_dbus_message_get_path(m),==,AD "/dev_00_12_34_56_78_AA");
        if (attempt < 2) {
            g_object_unref(reply);
            reply = g_dbus_message_new_method_error_literal(m,
                attempt == 0 ? "org.bluez.Error.AuthenticationRejected" : "org.bluez.Error.NotAuthorized",
                "Simulated refusal");
        } else if (attempt == 2) {
            g_object_unref(reply);
            g_object_unref(m);
            return NULL;
        }
    } else if (!strcmp(method,"CancelPairing")) {
        g_atomic_int_inc(&pair_cancelled);
    } else if (!strcmp(method,"RegisterProfile")) {
        g_variant_get_child(g_dbus_message_get_body(m),0,"o",&profile);
    } else if (!strcmp(method,"ConnectProfile")) {
        int fds[2];
        g_assert_cmpint(socketpair(AF_UNIX,SOCK_STREAM,0,fds),==,0);
        peer = fds[1];
        GUnixFDList *list = g_unix_fd_list_new_from_array(fds,1);
        GDBusMessage *request = g_dbus_message_new_method_call(g_dbus_message_get_sender(m),
            profile,"org.bluez.Profile1","NewConnection");
        g_dbus_message_set_unix_fd_list(request,list);
        g_dbus_message_set_body(request,g_variant_new("(oha{sv})",DEV,0,NULL));
        g_dbus_connection_send_message(bus,request,0,NULL,NULL);
        g_object_unref(request);
        g_object_unref(list);
    } else if (!strcmp(method,"ReadValue")) {
        g_autoptr(GVariant) value = parse("([byte 0, 128, 255],)");
        g_dbus_message_set_body(reply,value);
    } else if (!strcmp(method,"WriteValue")) {
        g_autoptr(GVariant) value = g_variant_get_child_value(g_dbus_message_get_body(m),0);
        gsize n;
        const void *bytes = g_variant_get_fixed_array(value,&n,1);
        g_assert_cmpmem(bytes,n,"\x00\x80\xff",3);
        writes++;
    } else if (!strcmp(method,"StartNotify")) subscriptions++;
    else if (!strcmp(method,"StopNotify")) subscriptions--;
    g_dbus_connection_send_message(bus,reply,0,NULL,NULL);
    g_object_unref(reply);
    g_object_unref(m);
    return NULL;
}
static void expect(Sint64 id, bool ok, const char *bytes, int n) {
    Reply *r = g_async_queue_timeout_pop(replies,5*G_TIME_SPAN_SECOND);
    g_assert_nonnull(r);
    g_assert_cmpint(r->id,==,id);
    g_assert_cmpint(r->ok,==,ok);
    if (n == -1) n = strlen(bytes);
    g_assert_cmpmem(r->data,r->n,bytes,n);
    g_free(r);
}
int main(void) {
    // Start our own bus even if the caller has a desktop session.
    g_unsetenv("WAYLAND_DISPLAY");
    g_unsetenv("DISPLAY");
    GTestDBus *test = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(test);
    g_setenv("DBUS_SYSTEM_BUS_ADDRESS",g_test_dbus_get_bus_address(test),TRUE);
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION,NULL,NULL);
    g_assert_nonnull(bus);
    GVariant *owner = g_dbus_connection_call_sync(bus,"org.freedesktop.DBus","/org/freedesktop/DBus",
        "org.freedesktop.DBus","RequestName",g_variant_new("(su)","org.bluez",0),NULL,0,5000,NULL,NULL);
    g_assert_nonnull(owner);
    g_variant_unref(owner);
    guint filter = g_dbus_connection_add_filter(bus,respond,NULL,NULL);
    replies = g_async_queue_new();
    const MoiDesktopService *api = &moi_service_moi_bluetooth;
    void *s = api->open(1);
    api->command(s,20,"capabilities",NULL,0,5000);
    expect(20,true,"\021",1);
    api->command(s,21,"pair",ADDR,17,5000);
    expect(21,true,"",0);
    g_assert_cmpint(g_atomic_int_get(&pair_calls),==,0);
    api->command(s,22,"pair",NEW_ADDR,17,5000);
    expect(22,false,"rejected",-1);
    api->command(s,23,"pair",NEW_ADDR,17,5000);
    expect(23,false,"permission-denied",-1);
    api->command(s,24,"pair",NEW_ADDR,17,5000);
    while (g_atomic_int_get(&pair_calls) < 3) g_usleep(1000);
    api->command(s,25,"pair",NEW_ADDR,17,5000);
    expect(25,false,"busy",-1);
    api->cancel(s,24);
    expect(24,false,"disconnected",-1);
    api->command(s,26,"status",NULL,0,5000);
    expect(26,true,"ready",-1);
    g_assert_cmpint(g_atomic_int_get(&pair_cancelled),==,1);
    api->command(s,27,"pair",NEW_ADDR,17,5000);
    expect(27,true,"",0);
    api->command(s,28,"settings",NULL,0,5000);
    expect(28,false,"unsupported",-1);
    api->command(s,1,"paired",NULL,0,5000);
    expect(1,true,"[[\"" ADDR "\",\"Echo\",true]]",-1);
    api->command(s,2,"connect",ADDR "\n" SID,54,5000);
    expect(2,true,"",0);
    api->command(s,3,"read","3",1,5000);
    api->command(s,4,"write","\0\x80\xff",3,5000);
    expect(4,true,"",0);
    char echo[3];
    g_assert_cmpint(read(peer,echo,3),==,3);
    g_assert_cmpint(write(peer,echo,3),==,3);
    expect(3,true,"\0\x80\xff",3);
    api->command(s,5,"read","3",1,5000);
    api->active(s,false);
    expect(5,false,"paused",-1);
    api->active(s,true);
    api->close(s);
    close(peer);
    g_free(profile);
    api = &moi_service_moi_bluetooth_ble;
    s = api->open(2);
    api->command(s,6,"scan","100",3,5100);
    expect(6,true,"[[\"" ADDR "\",\"Echo\",true,-62]]",-1);
    api->command(s,7,"connect",ADDR,17,5000);
    expect(7,true,"[[\"" SID "\",[[\"" CID "\",26]]]]",-1);
    api->command(s,8,"read",SID CID,72,5000);
    api->command(s,9,"write",SID CID "\x00\x80\xff",75,5000);
    api->command(s,10,"subscribe",SID CID "\1",73,5000);
    expect(8,true,"\0\x80\xff",3);
    expect(9,true,"",0);
    expect(10,true,"",0);
    g_assert_cmpint(writes,==,1);
    g_assert_cmpint(subscriptions,==,1);
    g_autoptr(GVariant) event = parse("('org.bluez.GattCharacteristic1',{'Value':<[byte 0,128,255]>},@as [])");
    g_dbus_connection_emit_signal(bus,NULL,CH,"org.freedesktop.DBus.Properties","PropertiesChanged",event,NULL);
    expect(-1,true,"[\"" SID "\",\"" CID "\",[0,128,255]]",-1);
    api->command(s,11,"subscribe",SID CID "\0",73,5000);
    expect(11,true,"",0);
    g_assert_cmpint(subscriptions,==,0);
    api->close(s);
    g_dbus_connection_remove_filter(bus,filter);
    g_object_unref(bus);
    g_async_queue_unref(replies);
    g_test_dbus_down(test);
    g_object_unref(test);
    puts("PASS private BlueZ profile FD, duplex stream, pause, scan, GATT and subscriptions");
}
