#include "bt_protocol.h"
#include <gio/gio.h>
#include <glib-unix.h>
#include <sys/socket.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>

#define BLUEZ "org.bluez"
#define DEVICE BLUEZ ".Device1"
#define ADAPTER BLUEZ ".Adapter1"
#define SERVICE BLUEZ ".GattService1"
#define CHARACT BLUEZ ".GattCharacteristic1"
#define PROFILE BLUEZ ".Profile1"
#define MANAGER BLUEZ ".ProfileManager1"
#define OBJECT(p) g_dbus_proxy_get_object_path(p)

typedef struct {
    Sint64 id;
    char *name;
    unsigned char *data;
    int size, timeout;
    GCancellable *cancel;
} Job;
typedef struct {
    Sint64 mount;
    BtMode mode;
    GMutex mutex;
    GQueue queue;
    Job *running, *read;
    bool paused, quit, reset;
    GThread *worker;
    GMainContext *context;
    GDBusConnection *bus;
    GDBusObjectManager *objects;
    GDBusProxy *adapter, *peer;
    guint registration;
    char profile[96];
    bool registered, connected, owns_link;
    int fd;
#ifdef BT_GATT_HEADER
    GHashTable *subscriptions;
#endif
} Radio;

static void free_job(Job *j) {
    g_object_unref(j->cancel);
    g_free(j->name);
    g_free(j->data);
    g_free(j);
}
static gboolean cancelled(Job *j) { return g_cancellable_is_cancelled(j->cancel); }
static GDBusProxy *proxy(GDBusObject *o, const char *type) {
    return (GDBusProxy *)g_dbus_object_get_interface(o,type);
}
static char *property(GDBusProxy *o, const char *key) {
    g_autoptr(GVariant) value = g_dbus_proxy_get_cached_property(o,key);
    return value ? g_variant_dup_string(value,NULL) : g_strdup("");
}
static bool flag(GDBusProxy *o, const char *key) {
    g_autoptr(GVariant) value = g_dbus_proxy_get_cached_property(o,key);
    return value && g_variant_get_boolean(value);
}
static GList *objects(Radio *r) { return g_dbus_object_manager_get_objects(r->objects); }
static void quote(GString *s, const char *value) {
    g_string_append_c(s,'"');
    for (const unsigned char *p = (const unsigned char *)value; *p; ++p) {
        if (*p == '"' || *p == '\\') g_string_append_c(s,'\\');
        g_string_append_c(s,*p < 32 ? ' ' : *p);
    }
    g_string_append_c(s,'"');
}
static GDBusProxy *find_device(Radio *r, const char *address, GString *rows, gboolean scanning) {
    GList *all = objects(r);
    GDBusProxy *match = NULL;
    int count = 0;
    for (GList *p = all; p && count < 128; p = p->next) {
        g_autoptr(GDBusProxy) device = proxy(p->data,DEVICE);
        if (!device) continue;
        g_autofree char *adapter = property(device,"Adapter");
        if (strcmp(adapter,OBJECT(r->adapter))) continue;
        g_autofree char *id = property(device,"Address");
        if (address) {
            if (!g_ascii_strcasecmp(address,id)) { match = g_object_ref(device); break; }
            continue;
        }
        bool paired = flag(device,"Paired");
        g_autoptr(GVariant) signal = g_dbus_proxy_get_cached_property(device,"RSSI");
        if (scanning ? !signal : !paired) continue;
        if (!scanning) {
            // BlueZ also exposes LE-only bonds. A Classic peer has a
            // Class of Device or a public address with Classic UUIDs.
            g_autoptr(GVariant) type = g_dbus_proxy_get_cached_property(device,"Class");
            g_autofree char *address_type = property(device,"AddressType");
            if (!type && !strcmp(address_type,"random")) continue;
        }
        g_autofree char *name = property(device,"Alias");
        g_string_append(rows,count++ ? ",[" : "[");
        quote(rows,id);
        g_string_append_c(rows,',');
        quote(rows,name);
        g_string_append(rows,paired ? ",true" : ",false");
        if (r->mode == BT_BLE) g_string_append_printf(rows,",%d",g_variant_get_int16(signal));
        g_string_append_c(rows,']');
    }
    g_list_free_full(all,g_object_unref);
    return match;
}

// The system daemon may deliver Profile1.NewConnection before replying to
// ConnectProfile. Keep dispatching the private context during D-Bus calls.
static void answered(GObject *source, GAsyncResult *result, gpointer result_ptr) {
    *(GAsyncResult **)result_ptr = g_object_ref(result);
}
static GVariant *call_checked(Radio *r, Job *j, const char *path, const char *type, const char *method, GVariant *args, GError **error) {
    GAsyncResult *res = NULL;
    g_dbus_connection_call(r->bus,BLUEZ,path,type,method,args,NULL,G_DBUS_CALL_FLAGS_NONE,
        j ? j->timeout : 1000,j ? j->cancel : NULL,answered,&res);
    while (!res) g_main_context_iteration(r->context,TRUE);
    GVariant *reply = g_dbus_connection_call_finish(r->bus,res,error);
    g_object_unref(res);
    return reply;
}
static GVariant *call(Radio *r, Job *j, const char *path, const char *type, const char *method, GVariant *args) {
    return call_checked(r,j,path,type,method,args,NULL);
}
static bool invoke(Radio *r, Job *j, const char *path, const char *type, const char *method, GVariant *args) {
    g_autoptr(GVariant) result = call(r,j,path,type,method,args);
    return result != NULL;
}
static void pump(Radio *r) {
    while (g_main_context_iteration(r->context,FALSE)) {}
}
static void lost(Radio *r) {
    if (r->connected) moi_service_emit(r->mount,"disconnected","link");
    r->connected = false;
    if (r->fd >= 0) { close(r->fd); r->fd = -1; }
}
static void profile_call(GDBusConnection *bus, const char *sender, const char *path,
                         const char *type, const char *name, GVariant *params,
                         GDBusMethodInvocation *request, gpointer user) {
    Radio *r = user;
    g_autofree char *owner = g_dbus_object_manager_client_get_name_owner(G_DBUS_OBJECT_MANAGER_CLIENT(r->objects));
    if (g_strcmp0(owner,sender)) goto reject;
    if (!strcmp(name,"NewConnection")) {
        const char *device;
        gint32 handle;
        g_variant_get_child(params,0,"&o",&device);
        g_variant_get_child(params,1,"h",&handle);
        if (!r->peer || strcmp(device,OBJECT(r->peer)) || r->fd >= 0) goto reject;
        GUnixFDList *fds = g_dbus_message_get_unix_fd_list(g_dbus_method_invocation_get_message(request));
        if (!fds || handle < 0 || handle >= g_unix_fd_list_get_length(fds)) goto reject;
        r->fd = g_unix_fd_list_get(fds,handle,NULL);
        if (r->fd < 0) goto reject;
    } else lost(r);
    g_dbus_method_invocation_return_value(request,NULL);
    return;
reject:
    g_dbus_method_invocation_return_dbus_error(request,BLUEZ ".Error.Rejected","Unexpected device");
}
static const GDBusInterfaceVTable profile_api = {.method_call = profile_call};
static const char profile_xml[] =
    "<node><interface name='org.bluez.Profile1'><method name='Release'/>"
    "<method name='NewConnection'><arg type='o'/><arg type='h'/><arg type='a{sv}'/></method>"
    "<method name='RequestDisconnection'><arg type='o'/></method></interface></node>";

static bool serial_connect(Radio *r, Job *j) {
    g_autoptr(GDBusNodeInfo) node = g_dbus_node_info_new_for_xml(profile_xml,NULL);
    snprintf(r->profile,sizeof r->profile,"/org/moi/bluetooth/p%lld",(long long)r->mount);
    r->registration = g_dbus_connection_register_object(r->bus,r->profile,node->interfaces[0],
                                                        &profile_api,r,NULL,NULL);
    if (!r->registration) return false;
    const char *uuid = (const char *)j->data+18;
    GVariantBuilder opts;
    g_variant_builder_init(&opts,G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&opts,"{sv}","Role",g_variant_new_string("client"));
    g_variant_builder_add(&opts,"{sv}","RequireAuthentication",g_variant_new_boolean(TRUE));
    r->registered = invoke(r,j,"/org/bluez",MANAGER,"RegisterProfile",
                           g_variant_new("(osa{sv})",r->profile,uuid,&opts));
    if (!r->registered || !invoke(r,j,OBJECT(r->peer),DEVICE,"ConnectProfile",g_variant_new("(s)",uuid))) return false;
    while (r->fd < 0 && !cancelled(j)) { pump(r); g_usleep(5000); }
    return r->fd >= 0 && !cancelled(j);
}
static void flush_read(Radio *r) {
    g_mutex_lock(&r->mutex);
    Job *j = r->read;
    if (!j) { g_mutex_unlock(&r->mutex); return; }
    unsigned char bytes[65536];
    ssize_t n = r->fd < 0 ? 0 : recv(r->fd,bytes,atoi((char *)j->data),MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) { g_mutex_unlock(&r->mutex); return; }
    r->read = NULL;
    g_mutex_unlock(&r->mutex);
    if (n <= 0) { lost(r); bt_error(j->id,"disconnected"); }
    else moi_service_reply(j->id,true,bytes,(int)n);
    free_job(j);
}

#ifdef BT_GATT_HEADER
static int properties(GDBusProxy *c) {
    static const char *names[] = {"broadcast","read","write-without-response","write","notify",
                                  "indicate","authenticated-signed-writes","extended-properties"};
    g_autoptr(GVariant) flags = g_dbus_proxy_get_cached_property(c,"Flags");
    GVariantIter it;
    const char *s;
    int mask = 0;
    if (flags) {
        g_variant_iter_init(&it,flags);
        while (g_variant_iter_next(&it,"&s",&s))
            for (int i = 0; i < 8; ++i) if (!strcmp(s,names[i])) mask |= 1 << i;
    }
    return mask;
}
static GDBusProxy *inventory(Radio *r, GString *json, const char *key) {
    GList *all = objects(r);
    GDBusProxy *match = NULL;
    int found = 0;
    for (GList *i = all; i; i = i->next) {
        g_autoptr(GDBusProxy) service = proxy(i->data,SERVICE);
        if (!service) continue;
        g_autofree char *device = property(service,"Device");
        if (strcmp(device,OBJECT(r->peer))) continue;
        g_autofree char *sid = property(service,"UUID");
        if (strlen(sid) != 36 || !bt_hex((unsigned char *)sid,36)) continue;
        if (json) g_string_append_printf(json,"%s[\"%s\",[",json->len > 1 ? "," : "",sid);
        int n = 0;
        for (GList *k = all; k; k = k->next) {
            g_autoptr(GDBusProxy) c = proxy(k->data,CHARACT);
            if (!c) continue;
            g_autofree char *parent = property(c,"Service");
            if (strcmp(parent,OBJECT(service))) continue;
            g_autofree char *cid = property(c,"UUID");
            if (strlen(cid) != 36 || !bt_hex((unsigned char *)cid,36)) continue;
            if (json) g_string_append_printf(json,"%s[\"%s\",%d]",n++ ? "," : "",cid,properties(c));
            if (key && !g_ascii_strncasecmp(key,sid,36) && !g_ascii_strncasecmp(key+36,cid,36)) {
                if (!found++) match = g_object_ref(c);
            }
        }
        if (json) g_string_append(json,"]]");
    }
    g_list_free_full(all,g_object_unref);
    if (found > 1) g_clear_object(&match);
    return match;
}
static void changed(GDBusObjectManagerClient *manager,GDBusObjectProxy *obj,GDBusProxy *proxy,
                    GVariant *attrs, const gchar **removed, gpointer user) {
    Radio *r = user;
    if (!r->connected || strcmp(g_dbus_proxy_get_interface_name(proxy),CHARACT)) return;
    char *pair = g_hash_table_lookup(r->subscriptions,OBJECT(proxy));
    if (!pair) return;
    g_autoptr(GVariant) value = g_variant_lookup_value(attrs,"Value",G_VARIANT_TYPE("ay"));
    if (value) {
        gsize n;
        const void *bytes = g_variant_get_fixed_array(value,&n,1);
        bt_value(r->mount,pair,pair+36,bytes,n);
    }
}
static void gatt(Radio *r, Job *j) {
    const char *key = (char *)j->data;
    g_autoptr(GDBusProxy) c = inventory(r,NULL,key);
    if (!c) return bt_error(j->id,"missing-characteristic");
    int flags = properties(c);
    const char *error = bt_access(flags,j->name,j->size-72);
    if (error) return bt_error(j->id,error);
    if (!strcmp(j->name,"read")) {
        g_autoptr(GVariant) reply = call(r,j,OBJECT(c),CHARACT,"ReadValue",g_variant_new("(a{sv})",NULL));
        if (!reply) return bt_error(j->id,"read-failed");
        g_autoptr(GVariant) bytes = g_variant_get_child_value(reply,0);
        gsize n;
        const void *b = g_variant_get_fixed_array(bytes,&n,1);
        moi_service_reply(j->id,true,b,(int)n);
        return;
    }
    if (!strcmp(j->name,"write")) {
        GVariantBuilder opts;
        g_variant_builder_init(&opts,G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&opts,"{sv}","type",g_variant_new_string(flags & 8 ? "request" : "command"));
        GVariant *bytes = g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE,j->data+72,j->size-72,1);
        if (!invoke(r,j,OBJECT(c),CHARACT,"WriteValue",g_variant_new("(@aya{sv})",bytes,&opts)))
            return bt_error(j->id,"write-failed");
    } else {
        bool on = j->data[72];
        const char *path = OBJECT(c);
        if (on != g_hash_table_contains(r->subscriptions,path)) {
            if (!invoke(r,j,path,CHARACT,on ? "StartNotify" : "StopNotify",NULL))
                return bt_error(j->id,"subscribe-failed");
            if (on) g_hash_table_insert(r->subscriptions,g_strdup(path),g_ascii_strdown(key,72));
            else g_hash_table_remove(r->subscriptions,path);
        }
    }
    bt_text(j->id,"");
}
#endif
// Keep independent D-Bus connections per mount. Discovery filters, profile
// registrations and notifications belong to the client that requested them.
static void detach(Radio *r) {
    r->connected = false;
    lost(r);
    flush_read(r);
#ifdef BT_GATT_HEADER
    GList *keys = g_hash_table_get_keys(r->subscriptions);
    for (GList *p = keys; p; p = p->next) invoke(r,NULL,p->data,CHARACT,"StopNotify",NULL);
    g_list_free(keys);
    g_hash_table_remove_all(r->subscriptions);
    if (r->peer && r->owns_link) invoke(r,NULL,OBJECT(r->peer),DEVICE,"Disconnect",NULL);
    r->owns_link = false;
#endif
    if (r->registered) invoke(r,NULL,"/org/bluez",MANAGER,"UnregisterProfile",g_variant_new("(o)",r->profile));
    if (r->registration) g_dbus_connection_unregister_object(r->bus,r->registration);
    r->registered = false;
    r->registration = 0;
    g_clear_object(&r->peer);
}
static const char *state(Radio *r, Job *j) {
    if (!r->objects) {
        g_autofree char *address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SYSTEM,j->cancel,NULL);
        if (!address) return "unsupported";
        r->bus = g_dbus_connection_new_for_address_sync(address,G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
            G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,NULL,j->cancel,NULL);
        if (!r->bus) return "unsupported";
        r->objects = g_dbus_object_manager_client_new_sync(r->bus,G_DBUS_OBJECT_MANAGER_CLIENT_FLAGS_DO_NOT_AUTO_START,
            BLUEZ,"/",NULL,NULL,NULL,j->cancel,NULL);
        if (!r->objects) { g_clear_object(&r->bus); return "unsupported"; }
#ifdef BT_GATT_HEADER
        g_signal_connect(r->objects,"interface-proxy-properties-changed",G_CALLBACK(changed),r);
#endif
    }
    GList *all = objects(r);
    g_clear_object(&r->adapter);
    for (GList *p = all; p; p = p->next) {
        g_autoptr(GDBusProxy) a = proxy(p->data,ADAPTER);
        if (a && (!r->adapter || flag(a,"Powered"))) g_set_object(&r->adapter,a);
    }
    g_list_free_full(all,g_object_unref);
    return !r->adapter ? "unsupported" : flag(r->adapter,"Powered") ? "ready" : "disabled";
}
// Resolve a fixed desktop utility without evaluating a shell command.
static char *settings_program(const char **arg) {
    *arg = NULL;
    if (!g_getenv("DISPLAY") && !g_getenv("WAYLAND_DISPLAY")) return NULL;
    char *program = g_find_program_in_path("blueman-manager");
    if (program) return program;
    program = g_find_program_in_path("gnome-control-center");
    if (program) { *arg = "bluetooth"; return program; }
    program = g_find_program_in_path("systemsettings");
    if (program) *arg = "kcm_bluetooth";
    return program;
}

static void pair_device(Radio *r, Job *j) {
    if (r->connected) return bt_error(j->id,"busy");
    g_autoptr(GDBusProxy) device = find_device(r,(char *)j->data,NULL,FALSE);
    if (!device) return bt_error(j->id,"unavailable");
    if (flag(device,"Paired")) { bt_text(j->id,""); return; }
    if (cancelled(j)) return;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) result = call_checked(r,j,OBJECT(device),DEVICE,"Pair",NULL,&error);
    if (cancelled(j) || g_error_matches(error,G_IO_ERROR,G_IO_ERROR_TIMED_OUT)) {
        // BlueZ uses its default agent. Only interrupt a request we started.
        if (!result) invoke(r,NULL,OBJECT(device),DEVICE,"CancelPairing",NULL);
        if (!cancelled(j)) bt_error(j->id,"timeout");
        return;
    }
    g_autofree char *code = error ? g_dbus_error_get_remote_error(error) : NULL;
    if (result || !g_strcmp0(code,"org.bluez.Error.AlreadyExists")) bt_text(j->id,"");
    else if (!g_strcmp0(code,"org.bluez.Error.AuthenticationRejected")) bt_error(j->id,"rejected");
    else if (!g_strcmp0(code,"org.bluez.Error.AuthenticationCanceled")) bt_error(j->id,"cancelled");
    else if (!g_strcmp0(code,"org.bluez.Error.AuthenticationTimeout")) bt_error(j->id,"timeout");
    else if (!g_strcmp0(code,"org.bluez.Error.InProgress")) bt_error(j->id,"busy");
    else if (!g_strcmp0(code,"org.bluez.Error.NotAuthorized") ||
             !g_strcmp0(code,"org.freedesktop.DBus.Error.AccessDenied")) bt_error(j->id,"permission-denied");
    else bt_error(j->id,"pair-failed");
}

static void execute(Radio *r, Job *j) {
    if (!strcmp(j->name,"settings") || !strcmp(j->name,"capabilities")) {
        const char *arg;
        g_autofree char *program = settings_program(&arg);
        if (!strcmp(j->name,"capabilities")) return bt_capabilities(j->id,r->mode,true,program != NULL);
        if (!program) return bt_error(j->id,"unsupported");
        char *argv[] = {program,(char *)arg,NULL};
        if (!cancelled(j) && g_spawn_async(NULL,argv,NULL,0,NULL,NULL,NULL,NULL)) bt_text(j->id,"");
        else bt_error(j->id,"unavailable");
        return;
    }
    if (!strcmp(j->name,"disconnect")) { detach(r); bt_text(j->id,""); return; }
    const char *status = state(r,j);
    if (!strcmp(j->name,"status")) { bt_text(j->id,status); return; }
    if (strcmp(status,"ready")) return bt_error(j->id,status);
    if (!strcmp(j->name,"pair")) return pair_device(r,j);
    if (!strcmp(j->name,"scan") || !strcmp(j->name,"paired")) {
        bool scan = !strcmp(j->name,"scan");
#if defined(BT_GATT_HEADER) || defined(BT_INQUIRY_SECONDS)
        if (scan) {
            if (r->peer) return bt_error(j->id,"busy");
            GVariantBuilder opts;
            g_variant_builder_init(&opts,G_VARIANT_TYPE_VARDICT);
            g_variant_builder_add(&opts,"{sv}","Transport",g_variant_new_string(r->mode == BT_BLE ? "le" : "bredr"));
            if (!invoke(r,j,OBJECT(r->adapter),ADAPTER,"SetDiscoveryFilter",g_variant_new("(a{sv})",&opts)) ||
                !invoke(r,j,OBJECT(r->adapter),ADAPTER,"StartDiscovery",NULL)) return bt_error(j->id,"scan-failed");
            int ms = r->mode == BT_BLE ? atoi((char *)j->data) : 12000;
            gint64 end = g_get_monotonic_time() + ms*1000;
            while (!cancelled(j) && g_get_monotonic_time() < end) { pump(r); g_usleep(10000); }
        }
#endif
        GString *rows = g_string_new("[");
        find_device(r,NULL,rows,scan);
        g_string_append_c(rows,']');
#if defined(BT_GATT_HEADER) || defined(BT_INQUIRY_SECONDS)
        if (scan) invoke(r,NULL,OBJECT(r->adapter),ADAPTER,"StopDiscovery",NULL);
#endif
        bt_text(j->id,rows->str);
        g_string_free(rows,TRUE);
        return;
    }
    if (!strcmp(j->name,"connect")) {
        if (r->connected) return bt_error(j->id,"busy");
        if (r->peer) detach(r);
        j->data[17] = 0;
        r->peer = find_device(r,(char *)j->data,NULL,FALSE);
        if (!r->peer) return bt_error(j->id,r->mode == BT_CLASSIC ? "not-paired" : "unavailable");
        if (r->mode == BT_CLASSIC) {
            if (!flag(r->peer,"Paired")) { detach(r); return bt_error(j->id,"not-paired"); }
            if (!serial_connect(r,j)) { detach(r); return bt_error(j->id,"connect-failed"); }
            r->connected = true;
            if (!bt_text(j->id,"")) detach(r);
        }
#ifdef BT_GATT_HEADER
        else {
            if (!flag(r->peer,"Connected")) {
                if (!invoke(r,j,OBJECT(r->peer),DEVICE,"Connect",NULL)) {
                    detach(r);
                    return bt_error(j->id,"connect-failed");
                }
                r->owns_link = true;
            }
            while (!cancelled(j) && !flag(r->peer,"ServicesResolved")) {
                pump(r);
                if (!flag(r->peer,"Connected")) break;
                g_usleep(10000);
            }
            if (cancelled(j) || !flag(r->peer,"ServicesResolved")) {
                detach(r);
                return bt_error(j->id,"discovery-failed");
            }
            GString *json = g_string_new("[");
            inventory(r,json,NULL);
            g_string_append_c(json,']');
            r->connected = true;
            if (!bt_text(j->id,json->str)) detach(r);
            g_string_free(json,TRUE);
        }
#endif
        return;
    }
    if (!r->connected) return bt_error(j->id,"disconnected");
#ifdef BT_GATT_HEADER
    if (r->mode == BT_BLE) return gatt(r,j);
#endif
    for (int sent = 0; sent < j->size && !cancelled(j);) {
        ssize_t n = send(r->fd,j->data+sent,j->size-sent,MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) sent += (int)n;
        else if (n < 0 && (errno == EAGAIN || errno == EINTR)) { pump(r); flush_read(r); g_usleep(5000); }
        else { lost(r); return bt_error(j->id,"io-error"); }
    }
    bt_text(j->id,"");
}

static gpointer worker(gpointer data) {
    Radio *r = data;
    g_main_context_push_thread_default(r->context);
    for (;;) {
        g_mutex_lock(&r->mutex);
        bool quit = r->quit, reset = r->reset;
        r->reset = false;
        Job *j = r->running = g_queue_pop_head(&r->queue);
        bool reading = r->read != NULL;
        g_mutex_unlock(&r->mutex);
        if (quit) break;
        if (reset) detach(r);
        pump(r);
        if (r->connected && (!flag(r->peer,"Connected") || g_dbus_connection_is_closed(r->bus))) lost(r);
        if (reading) flush_read(r);
        if (j) {
            if (!cancelled(j)) execute(r,j);
            g_mutex_lock(&r->mutex);
            r->running = NULL;
            g_mutex_unlock(&r->mutex);
            free_job(j);
        } else if (reading) {
            struct pollfd fd = {r->fd,POLLIN,0};
            poll(&fd,1,10);
        } else {
            // An interrupt may have been consumed by pump() after taking
            // the queue snapshot. Recheck before sleeping.
            g_mutex_lock(&r->mutex);
            bool idle = !r->quit && !r->reset && !r->read && !r->queue.length;
            g_mutex_unlock(&r->mutex);
            if (idle) g_main_context_iteration(r->context,TRUE);
        }
    }
    detach(r);
    g_clear_object(&r->adapter);
    g_clear_object(&r->objects);
    if (r->bus) g_dbus_connection_close_sync(r->bus,NULL,NULL);
    g_clear_object(&r->bus);
    // GDBus retires proxy signal subscriptions via this thread's context.
    // Drain their destroy notifications before the context goes away.
    pump(r);
    g_main_context_pop_thread_default(r->context);
    return NULL;
}
static void *start(Sint64 id, BtMode mode) {
    Radio *r = g_new0(Radio,1);
    r->mount = id;
    r->mode = mode;
    r->fd = -1;
    g_mutex_init(&r->mutex);
    r->context = g_main_context_new();
#ifdef BT_GATT_HEADER
    r->subscriptions = g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
#endif
    r->worker = g_thread_new("moi-bluez",worker,r);
    moi_service_emit(id,"ready","linux");
    return r;
}
static void interrupt(Radio *r, const char *reason) {
    if (r->running) {
        bt_error(r->running->id,reason);
        g_cancellable_cancel(r->running->cancel);
    }
    if (r->read) { bt_error(r->read->id,reason); free_job(r->read); r->read = NULL; }
    while (!g_queue_is_empty(&r->queue)) {
        Job *j = g_queue_pop_head(&r->queue);
        bt_error(j->id,reason);
        free_job(j);
    }
    r->reset = true;
    g_main_context_wakeup(r->context);
}
static void active(void *data, bool enabled) {
    Radio *r = data;
    g_mutex_lock(&r->mutex);
    r->paused = !enabled;
    if (!enabled) interrupt(r,"paused");
    g_mutex_unlock(&r->mutex);
}
static void stop(void *data) {
    Radio *r = data;
    g_mutex_lock(&r->mutex);
    r->quit = true;
    interrupt(r,"closed");
    g_mutex_unlock(&r->mutex);
    g_thread_join(r->worker);
    g_main_context_unref(r->context);
    g_mutex_clear(&r->mutex);
#ifdef BT_GATT_HEADER
    g_hash_table_unref(r->subscriptions);
#endif
    g_free(r);
}
static void cancel(void *data, Sint64 id) {
    Radio *r = data;
    g_mutex_lock(&r->mutex);
    if ((r->running && r->running->id == id) || (r->read && r->read->id == id))
        interrupt(r,"disconnected");
    else for (GList *p = r->queue.head; p; p = p->next) {
        Job *j = p->data;
        if (j->id == id) { g_queue_delete_link(&r->queue,p); free_job(j); break; }
    }
    g_mutex_unlock(&r->mutex);
}
static void command(void *data, Sint64 id, const char *name, const void *buf, int n, int timeout) {
    Radio *r = data;
    if (!bt_valid(r->mode,name,buf,n)) return bt_error(id,"invalid");
    bool read = r->mode == BT_CLASSIC && !strcmp(name,"read");
    g_mutex_lock(&r->mutex);
    if (!strcmp(name,"disconnect")) {
        interrupt(r,"disconnected");
        bt_text(id,"");
    } else if (r->paused) {
        if (!strcmp(name,"status")) bt_text(id,"paused"); else bt_error(id,"paused");
    } else if (!strcmp(name,"pair") &&
               ((r->running && !strcmp(r->running->name,"pair") && !cancelled(r->running)) ||
                !g_queue_is_empty(&r->queue))) {
        bt_error(id,"busy");
    } else if (read ? r->read != NULL :
               r->queue.length + (r->running != NULL) >= (r->mode == BT_CLASSIC ? 5 : 8)) {
        bt_error(id,"busy");
    } else {
        Job *j = g_new0(Job,1);
        j->name = g_strdup(name);
        j->data = g_malloc0(n+1);
        if (n) memcpy(j->data,buf,n);
        j->size = n;
        j->timeout = timeout;
        j->id = id;
        j->cancel = g_cancellable_new();
        if (read) r->read = j; else g_queue_push_tail(&r->queue,j);
        g_main_context_wakeup(r->context);
    }
    g_mutex_unlock(&r->mutex);
}

const MoiPluginV2 moi_moi_bluetooth_plugin = {0};
#define PROVIDER(symbol,mode) \
    static void *symbol##_open(Sint64 id) { return start(id,mode); } \
    const MoiDesktopService symbol = {symbol##_open,NULL,command,cancel,active,stop}
PROVIDER(moi_service_moi_bluetooth,BT_CLASSIC);
#ifdef BT_INQUIRY_SECONDS
PROVIDER(moi_service_moi_bluetooth_discovery,BT_DISCOVERY);
#endif
#ifdef BT_GATT_HEADER
PROVIDER(moi_service_moi_bluetooth_ble,BT_BLE);
#endif
