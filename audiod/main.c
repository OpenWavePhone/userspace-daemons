#include "ringtones.h"
#include "sounds.h"

#include <OpenWave/OpenWaveIdentity.h>
#include <OpenWave/OpenWaveXml.h>
#include <gio/gio.h>
#include <pipewire/keys.h>
#include <wp/wp.h>

#define BUS_NAME "org.openwave.Audio"
#define OBJECT_PATH "/org/openwave/Audio"
#define INTERFACE "org.openwave.Audio1"

typedef struct {
    GMainLoop *loop;
    GDBusConnection *bus;
    GDBusNodeInfo *node;
    WpCore *core;
    WpObjectManager *manager;
    WpPlugin *defaults;
    WpPlugin *mixer;
    guint registration;
    guint bus_owner;
    guint pending_plugins;
    gboolean ready;
    sounds *sounds;
    ringtones *ringtones;
    guint ringer;
    gboolean previewing;
} AudioService;

static void emit_changed(AudioService *service)
{
    if (service->bus && service->registration)
        g_dbus_connection_emit_signal(service->bus, NULL, OBJECT_PATH,
                                      INTERFACE, "StateChanged", NULL, NULL);
}

static void on_nodes_changed(WpObjectManager *manager, WpObject *object,
                             AudioService *service)
{
    (void) manager;
    (void) object;
    emit_changed(service);
}

static void on_default_changed(WpPlugin *plugin, AudioService *service)
{
    (void) plugin;
    emit_changed(service);
}

static void on_mixer_changed(WpPlugin *plugin, guint id, AudioService *service)
{
    (void) plugin;
    (void) id;
    emit_changed(service);
}

static guint32 default_sink_id(AudioService *service)
{
    guint32 id = 0;
    if (service->ready && service->defaults)
        g_signal_emit_by_name(service->defaults, "get-default-node",
                              "Audio/Sink", &id);
    return id == G_MAXUINT32 ? 0 : id;
}

static WpNode *find_sink(AudioService *service, guint32 id)
{
    if (!service->ready || !id || !service->manager)
        return NULL;
    WpNode *node = wp_object_manager_lookup(service->manager, WP_TYPE_NODE,
        WP_CONSTRAINT_TYPE_G_PROPERTY, "bound-id", "=u", id, NULL);
    if (!node)
        return NULL;
    const char *media_class = wp_pipewire_object_get_property(
        WP_PIPEWIRE_OBJECT(node), PW_KEY_MEDIA_CLASS);
    if (!media_class || !g_str_has_prefix(media_class, "Audio/Sink")) {
        g_object_unref(node);
        return NULL;
    }
    return node;
}

static const char *node_label(WpNode *node)
{
    const char *label = wp_pipewire_object_get_property(
        WP_PIPEWIRE_OBJECT(node), PW_KEY_NODE_DESCRIPTION);
    if (!label || !*label)
        label = wp_pipewire_object_get_property(WP_PIPEWIRE_OBJECT(node),
                                                PW_KEY_NODE_NICK);
    if (!label || !*label)
        label = wp_pipewire_object_get_property(WP_PIPEWIRE_OBJECT(node),
                                                PW_KEY_NODE_NAME);
    return label ? label : "Audio output";
}

static gboolean is_playing(AudioService *service)
{
    if (!service->ready || !service->manager)
        return FALSE;
    gboolean playing = FALSE;
    WpIterator *iterator = wp_object_manager_new_filtered_iterator(
        service->manager, WP_TYPE_NODE, NULL);
    GValue value = G_VALUE_INIT;
    while (!playing && wp_iterator_next(iterator, &value)) {
        WpNode *node = g_value_get_object(&value);
        const char *media_class = wp_pipewire_object_get_property(
            WP_PIPEWIRE_OBJECT(node), PW_KEY_MEDIA_CLASS);
        const char *name = wp_pipewire_object_get_property(
            WP_PIPEWIRE_OBJECT(node), PW_KEY_NODE_NAME);
        /* A ringtone or a key press is not something the user is listening to. */
        playing = media_class && g_str_equal(media_class, "Stream/Output/Audio")
            && g_strcmp0(name, SOUNDS_NODE_NAME)
            && wp_node_get_state(node, NULL) == WP_NODE_STATE_RUNNING;
        g_value_unset(&value);
    }
    wp_iterator_unref(iterator);
    return playing;
}

static GVariant *state_variant(AudioService *service)
{
    GVariantBuilder state;
    g_variant_builder_init(&state, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&state, "{sv}", "Available",
                          g_variant_new_boolean(service->ready));
    guint32 id = default_sink_id(service);
    g_variant_builder_add(&state, "{sv}", "DefaultSinkId",
                          g_variant_new_uint32(id));
    WpNode *node = find_sink(service, id);
    g_variant_builder_add(&state, "{sv}", "DefaultSink",
                          g_variant_new_string(node ? node_label(node) : ""));
    g_variant_builder_add(&state, "{sv}", "HasOutput",
                          g_variant_new_boolean(node != NULL));
    gdouble volume = 0.0;
    gboolean muted = FALSE;
    if (node && service->mixer) {
        GVariant *value = NULL;
        g_signal_emit_by_name(service->mixer, "get-volume", id, &value);
        if (value) {
            g_variant_lookup(value, "volume", "d", &volume);
            g_variant_lookup(value, "mute", "b", &muted);
            g_variant_unref(value);
        }
    }
    g_variant_builder_add(&state, "{sv}", "Volume",
                          g_variant_new_uint32((guint) (CLAMP(volume, 0.0, 1.0) * 100.0 + 0.5)));
    g_variant_builder_add(&state, "{sv}", "Muted",
                          g_variant_new_boolean(muted));
    g_variant_builder_add(&state, "{sv}", "Playing",
                          g_variant_new_boolean(is_playing(service)));
    g_clear_object(&node);
    return g_variant_new("(a{sv})", &state);
}

static GVariant *devices_variant(AudioService *service)
{
    GVariantBuilder devices;
    g_variant_builder_init(&devices, G_VARIANT_TYPE("aa{sv}"));
    if (service->ready) {
        WpIterator *iterator = wp_object_manager_new_filtered_iterator(
            service->manager, WP_TYPE_NODE, NULL);
        GValue value = G_VALUE_INIT;
        guint32 default_id = default_sink_id(service);
        while (wp_iterator_next(iterator, &value)) {
            WpNode *node = g_value_get_object(&value);
            const char *media_class = wp_pipewire_object_get_property(
                WP_PIPEWIRE_OBJECT(node), PW_KEY_MEDIA_CLASS);
            if (media_class && (g_str_has_prefix(media_class, "Audio/Sink") ||
                                g_str_has_prefix(media_class, "Audio/Source"))) {
                guint32 id = wp_proxy_get_bound_id(WP_PROXY(node));
                GVariantBuilder entry;
                g_variant_builder_init(&entry, G_VARIANT_TYPE_VARDICT);
                g_variant_builder_add(&entry, "{sv}", "Id", g_variant_new_uint32(id));
                g_variant_builder_add(&entry, "{sv}", "Name",
                                      g_variant_new_string(node_label(node)));
                g_variant_builder_add(&entry, "{sv}", "MediaClass",
                                      g_variant_new_string(media_class));
                g_variant_builder_add(&entry, "{sv}", "Default",
                                      g_variant_new_boolean(id == default_id));
                g_variant_builder_add_value(&devices, g_variant_builder_end(&entry));
            }
            g_value_unset(&value);
        }
        wp_iterator_unref(iterator);
    }
    return g_variant_new("(aa{sv})", &devices);
}

static GVariant *caller(GDBusConnection *bus, const char *sender)
{
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus,
        "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "GetConnectionCredentials", g_variant_new("(s)", sender),
        G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
    return reply ? g_variant_get_child_value(reply, 0) : NULL;
}

static gboolean is_shell(GDBusConnection *bus, const char *sender)
{
    g_autoptr(GVariant) fields = caller(bus, sender);
    guint uid, pid;
    if (!fields || !g_variant_lookup(fields, "UnixUserID", "u", &uid))
        return FALSE;
    return uid == 0 || (g_variant_lookup(fields, "ProcessID", "u", &pid) && openwave_current_shell(uid, pid));
}

static gboolean is_settings(GDBusConnection *bus, const char *sender)
{
    g_autoptr(GVariant) fields = caller(bus, sender);
    guint uid;
    const gchar *label = NULL;
    if (!fields || !g_variant_lookup(fields, "UnixUserID", "u", &uid))
        return FALSE;
    return uid == 0 || (g_variant_lookup(fields, "LinuxSecurityLabel", "^&ay", &label)
        && g_str_equal(label, "system_u:system_r:openwave_settings_t:s0"));
}

static void stop_ringing(AudioService *service)
{
    if (service->ringer)
        g_bus_unwatch_name(service->ringer);
    service->ringer = 0;
    service->previewing = FALSE;
    sounds_stop_ringing(service->sounds);
}

static void on_ringer_gone(GDBusConnection *connection, const char *name, gpointer data)
{
    (void) connection;
    (void) name;
    stop_ringing(data);
}

static void return_failure(GDBusMethodInvocation *invocation, const GError *error)
{
    g_dbus_method_invocation_return_dbus_error(invocation,
        g_error_matches(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT)
            || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA) ? BUS_NAME ".InvalidArgument"
        : g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) ? BUS_NAME ".NotFound"
        : BUS_NAME ".OperationFailed", error->message);
}

/* Rings until StopRinging, or plays the ringtone once so that it can be heard in Settings. */
static gboolean ring(AudioService *service, const char *sender, const char *name, gboolean preview, GError **error)
{
    clip *audio = ringtones_load(service->ringtones, name, error);
    if (!audio)
        return FALSE;
    stop_ringing(service);
    if (!sounds_ring(service->sounds, audio, !preview, error))
        return FALSE;
    /* If the caller goes away in the middle of it, nobody is left to stop the ringing. */
    service->ringer = g_bus_watch_name_on_connection(service->bus, sender,
        G_BUS_NAME_WATCHER_FLAGS_NONE, NULL, on_ringer_gone, service, NULL);
    service->previewing = preview;
    return TRUE;
}

static void ringtone_call(AudioService *service, const char *sender, const char *method,
                          GVariant *parameters, GDBusMethodInvocation *invocation)
{
    gboolean reading = g_str_equal(method, "GetRingtones");
    if (!is_settings(service->bus, sender) && !(reading && is_shell(service->bus, sender))) {
        g_dbus_method_invocation_return_dbus_error(invocation,
            "org.freedesktop.DBus.Error.AccessDenied", "Only Settings may change the ringtones");
        return;
    }
    if (reading) {
        g_dbus_method_invocation_return_value(invocation, ringtones_state(service->ringtones));
        return;
    }
    if (g_str_equal(method, "StopPreview")) {
        if (service->previewing)
            stop_ringing(service);
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    g_autoptr(GVariant) first = g_variant_get_child_value(parameters, 0);
    const char *name = g_variant_get_string(first, NULL);
    g_autoptr(GError) error = NULL;
    if (g_str_equal(method, "PreviewRingtone")) {
        if (!service->ready || (service->ringer && !service->previewing)) {
            g_dbus_method_invocation_return_dbus_error(invocation, BUS_NAME ".Unavailable",
                service->ready ? "The phone is ringing" : "Audio service is not ready");
            return;
        }
        if (ring(service, sender, name, TRUE, &error))
            g_dbus_method_invocation_return_value(invocation, NULL);
        else
            return_failure(invocation, error);
        return;
    }
    g_autofree char *added = NULL;
    if (g_str_equal(method, "AddRingtone")) {
        g_autoptr(GVariant) data = g_variant_get_child_value(parameters, 1);
        gsize length;
        const void *wav = g_variant_get_fixed_array(data, &length, 1);
        added = ringtones_add(service->ringtones, name, wav, length, &error);
    } else if (g_str_equal(method, "RemoveRingtone")) {
        ringtones_remove(service->ringtones, name, &error);
    } else {
        ringtones_choose(service->ringtones, name, &error);
    }
    if (error) {
        return_failure(invocation, error);
        return;
    }
    g_dbus_method_invocation_return_value(invocation, added ? g_variant_new("(s)", added) : NULL);
    g_dbus_connection_emit_signal(service->bus, NULL, OBJECT_PATH, INTERFACE, "RingtonesChanged", NULL, NULL);
}

static void sound_call(AudioService *service, const char *sender, const char *method,
                       GVariant *parameters, GDBusMethodInvocation *invocation)
{
    if (!is_shell(service->bus, sender)) {
        g_dbus_method_invocation_return_dbus_error(invocation,
            "org.freedesktop.DBus.Error.AccessDenied", "Only the current shell may play system sounds");
        return;
    }
    if (g_str_equal(method, "StopRinging")) {
        if (!service->previewing)
            stop_ringing(service);
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    if (!service->ready) {
        g_dbus_method_invocation_return_dbus_error(invocation,
            BUS_NAME ".Unavailable", "Audio service is not ready");
        return;
    }
    g_autoptr(GError) error = NULL;
    gboolean success;
    if (g_str_equal(method, "StartRinging")) {
        success = ring(service, sender, NULL, FALSE, &error);
    } else {
        const char *name;
        g_variant_get(parameters, "(&s)", &name);
        /* Ticks on top of music would only be in the way. */
        success = (g_str_equal(name, "ui/volume") && is_playing(service))
            || sounds_play(service->sounds, name, &error);
    }
    if (success)
        g_dbus_method_invocation_return_value(invocation, NULL);
    else
        return_failure(invocation, error);
}

static void method_call(GDBusConnection *connection, const char *sender,
                        const char *object_path, const char *interface_name,
                        const char *method, GVariant *parameters,
                        GDBusMethodInvocation *invocation, gpointer data)
{
    (void) object_path;
    (void) interface_name;
    AudioService *service = data;
    if (g_str_equal(method, "GetState")) {
        g_dbus_method_invocation_return_value(invocation, state_variant(service));
        return;
    }
    if (g_str_equal(method, "ListDevices")) {
        g_dbus_method_invocation_return_value(invocation, devices_variant(service));
        return;
    }
    if (g_str_equal(method, "PlaySound") || g_str_equal(method, "StartRinging")
        || g_str_equal(method, "StopRinging")) {
        sound_call(service, sender, method, parameters, invocation);
        return;
    }
    if (g_str_has_suffix(method, "Ringtone") || g_str_equal(method, "GetRingtones")
        || g_str_equal(method, "StopPreview")) {
        ringtone_call(service, sender, method, parameters, invocation);
        return;
    }
    if (g_str_equal(method, "SetVolume") && !is_shell(connection, sender)) {
        g_dbus_method_invocation_return_dbus_error(invocation,
            "org.freedesktop.DBus.Error.AccessDenied", "Only the current shell may change the system volume");
        return;
    }
    if (!service->ready || !service->defaults || !service->mixer) {
        g_dbus_method_invocation_return_dbus_error(invocation,
            BUS_NAME ".Unavailable", "Audio service is not ready");
        return;
    }

    guint32 id = default_sink_id(service);
    if (g_str_equal(method, "SetDefaultSink"))
        g_variant_get(parameters, "(u)", &id);
    WpNode *node = find_sink(service, id);
    if (!node) {
        g_dbus_method_invocation_return_dbus_error(invocation,
            BUS_NAME ".NoOutput", "No matching audio output is available");
        return;
    }
    gboolean success = FALSE;
    if (g_str_equal(method, "SetDefaultSink")) {
        const char *name = wp_pipewire_object_get_property(
            WP_PIPEWIRE_OBJECT(node), PW_KEY_NODE_NAME);
        if (name)
            g_signal_emit_by_name(service->defaults,
                "set-default-configured-node-name", "Audio/Sink", name, &success);
    } else {
        GVariantBuilder change;
        g_variant_builder_init(&change, G_VARIANT_TYPE_VARDICT);
        if (g_str_equal(method, "SetVolume")) {
            guint volume;
            g_variant_get(parameters, "(u)", &volume);
            if (volume > 100) {
                g_object_unref(node);
                g_dbus_method_invocation_return_dbus_error(invocation,
                    BUS_NAME ".InvalidArgument", "Volume must be between 0 and 100");
                return;
            }
            g_variant_builder_add(&change, "{sv}", "volume",
                                  g_variant_new_double(volume / 100.0));
        } else if (g_str_equal(method, "SetMuted")) {
            gboolean muted;
            g_variant_get(parameters, "(b)", &muted);
            g_variant_builder_add(&change, "{sv}", "mute",
                                  g_variant_new_boolean(muted));
        } else {
            g_object_unref(node);
            g_dbus_method_invocation_return_dbus_error(invocation,
                BUS_NAME ".InvalidArgument", "Unknown audio operation");
            return;
        }
        GVariant *value = g_variant_builder_end(&change);
        g_signal_emit_by_name(service->mixer, "set-volume", id, value, &success);
    }
    g_object_unref(node);
    if (!success) {
        g_dbus_method_invocation_return_dbus_error(invocation,
            BUS_NAME ".OperationFailed", "Audio operation failed");
        return;
    }
    g_dbus_method_invocation_return_value(invocation, NULL);
    emit_changed(service);
}

static const GDBusInterfaceVTable interface_vtable = {
    .method_call = method_call,
};

static void on_manager_installed(WpObjectManager *manager, AudioService *service)
{
    (void) manager;
    service->ready = TRUE;
    emit_changed(service);
}

static void on_plugin_loaded(WpCore *core, GAsyncResult *result, AudioService *service)
{
    GError *error = NULL;
    if (!wp_core_load_component_finish(core, result, &error)) {
        g_warning("Audio API module could not load: %s", error->message);
        g_clear_error(&error);
        g_main_loop_quit(service->loop);
        return;
    }
    if (--service->pending_plugins != 0)
        return;
    service->defaults = wp_plugin_find(core, "default-nodes-api");
    service->mixer = wp_plugin_find(core, "mixer-api");
    if (!service->defaults || !service->mixer) {
        g_warning("Audio API modules are unavailable");
        g_main_loop_quit(service->loop);
        return;
    }
    g_object_set(service->mixer, "scale", 1, NULL);
    g_signal_connect(service->defaults, "changed", G_CALLBACK(on_default_changed), service);
    g_signal_connect(service->mixer, "changed", G_CALLBACK(on_mixer_changed), service);
    wp_core_install_object_manager(service->core, service->manager);
}

static void on_disconnected(WpCore *core, AudioService *service)
{
    (void) core;
    service->ready = FALSE;
    emit_changed(service);
    g_main_loop_quit(service->loop);
}

int main(void)
{
    AudioService service = {0};
    GError *error = NULL;
    wp_init(WP_INIT_ALL);
    service.loop = g_main_loop_new(NULL, FALSE);
    service.node = openwave_xml_load_dbus_interface(INTERFACE, &error);
    if (!service.node) {
        g_printerr("audiod D-Bus interface: %s\n", error->message);
        return 1;
    }
    service.bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    if (!service.bus) {
        g_printerr("audiod system bus: %s\n", error->message);
        return 1;
    }
    service.registration = g_dbus_connection_register_object(service.bus,
        OBJECT_PATH, service.node->interfaces[0], &interface_vtable,
        &service, NULL, &error);
    if (!service.registration) {
        g_printerr("audiod registration: %s\n", error->message);
        return 1;
    }
    service.bus_owner = g_bus_own_name_on_connection(service.bus, BUS_NAME,
        G_BUS_NAME_OWNER_FLAGS_NONE, NULL, NULL, NULL, NULL);
    service.core = wp_core_new(NULL, NULL, NULL);
    service.manager = wp_object_manager_new();
    wp_object_manager_add_interest(service.manager, WP_TYPE_NODE, NULL);
    wp_object_manager_request_object_features(service.manager, WP_TYPE_NODE,
        WP_PIPEWIRE_OBJECT_FEATURES_MINIMAL);
    g_signal_connect(service.manager, "installed", G_CALLBACK(on_manager_installed), &service);
    g_signal_connect(service.manager, "object-added", G_CALLBACK(on_nodes_changed), &service);
    g_signal_connect(service.manager, "object-removed", G_CALLBACK(on_nodes_changed), &service);
    g_signal_connect(service.core, "disconnected", G_CALLBACK(on_disconnected), &service);
    service.pending_plugins = 2;
    wp_core_load_component(service.core, "libwireplumber-module-default-nodes-api",
        "module", NULL, NULL, NULL, (GAsyncReadyCallback) on_plugin_loaded, &service);
    wp_core_load_component(service.core, "libwireplumber-module-mixer-api",
        "module", NULL, NULL, NULL, (GAsyncReadyCallback) on_plugin_loaded, &service);
    if (!wp_core_connect(service.core)) {
        g_printerr("audiod could not connect to PipeWire\n");
        return 1;
    }
    service.ringtones = ringtones_new(SOUNDS_DIRECTORY, ADDED_SOUNDS_DIRECTORY);
    service.sounds = sounds_new(wp_core_get_pw_core(service.core));
    g_main_loop_run(service.loop);
    stop_ringing(&service);
    g_clear_pointer(&service.sounds, sounds_free);
    g_clear_pointer(&service.ringtones, ringtones_free);
    g_bus_unown_name(service.bus_owner);
    g_dbus_connection_unregister_object(service.bus, service.registration);
    g_clear_object(&service.defaults);
    g_clear_object(&service.mixer);
    g_clear_object(&service.manager);
    g_clear_object(&service.core);
    g_clear_object(&service.bus);
    g_dbus_node_info_unref(service.node);
    g_main_loop_unref(service.loop);
    return 1;
}
