#include "notification_ui.h"
#include "audio_pipeline.h"

static AppState* state = nullptr;
static GDBusConnection* bus = nullptr;
static guint notification_id = 0, subscription = 0, refresh_source = 0;
static bool pending = false;
static RunState submitted = RunState::Idle;
static const char* service = "org.freedesktop.Notifications";
static const char* object_path = "/org/freedesktop/Notifications";

static void close_notification(GDBusConnection* connection, guint id) {
    if (id) g_dbus_connection_call(connection, service, object_path, service, "CloseNotification",
        g_variant_new("(u)", id), nullptr, G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr, nullptr);
}

// Coalesce intermediate Idle -> Transcribing transitions into one notification update.
static gboolean refresh(gpointer) {
    refresh_source = 0;
    if (!state || pending) return G_SOURCE_REMOVE;
    submitted = state->status;
    if (submitted == RunState::Idle) {
        close_notification(bus, notification_id);
        notification_id = 0;
        return G_SOURCE_REMOVE;
    }
    const bool recording = submitted == RunState::Recording;
    const auto& image = recording ? state->ui.recording_icon_paths[2] : state->ui.transcribing_icon_paths[1];
    GVariantBuilder hints, actions;
    g_variant_builder_init(&hints, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&hints, "{sv}", "image-path", g_variant_new_string(image.c_str()));
    g_variant_builder_add(&hints, "{sv}", "resident", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&hints, "{sv}", "transient", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&hints, "{sv}", "suppress-sound", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(2));
    g_variant_builder_init(&actions, G_VARIANT_TYPE("as"));
    if (recording)
        for (const char* action : {"finish", "Finish", "cancel", "Cancel"})
            g_variant_builder_add(&actions, "s", action);
    pending = true;
    g_dbus_connection_call(bus, service, object_path, service, "Notify",
        g_variant_new("(susssasa{sv}i)", "MyWhisper", notification_id, image.c_str(),
            recording ? "Recording..." : "Recognizing...",
            recording ? "Speak, then press your trigger again to finish." : "Converting speech to text...",
            &actions, &hints, 0), G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr,
        +[](GObject* source, GAsyncResult* result, gpointer) {
            g_autoptr(GError) error = nullptr;
            g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
            pending = false;
            if (reply) {
                guint id;
                g_variant_get(reply, "(u)", &id);
                if (!state) { close_notification(G_DBUS_CONNECTION(source), id); return; }
                notification_id = id;
            } else g_printerr("notification failed: %s\n", error->message);
            if (state && state->status != submitted) notification_ui_update();
        }, nullptr);
    return G_SOURCE_REMOVE;
}

void notification_ui_update() {
    if (state && bus && !refresh_source) refresh_source = g_idle_add(refresh, nullptr);
}

void notification_ui_init(AppState* app) {
    state = app;
    bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (!bus) { g_printerr("Notifications unavailable: no session bus\n"); return; }
    subscription = g_dbus_connection_signal_subscribe(bus, service, service, nullptr, object_path, nullptr,
        G_DBUS_SIGNAL_FLAGS_NONE, +[](GDBusConnection*, const gchar*, const gchar*, const gchar*,
            const gchar* signal, GVariant* args, gpointer) {
            if (!state) return;
            guint id;
            if (g_str_equal(signal, "NotificationClosed")) {
                guint reason;
                g_variant_get(args, "(uu)", &id, &reason);
                if (id == notification_id) notification_id = 0;
            } else if (g_str_equal(signal, "ActionInvoked")) {
                const char* action;
                g_variant_get(args, "(u&s)", &id, &action);
                if (id != notification_id || state->status != RunState::Recording) return;
                if (g_str_equal(action, "finish")) audio_pipeline_stop_recording(state, false);
                else if (g_str_equal(action, "cancel")) audio_pipeline_stop_recording(state, true);
            }
        }, nullptr, nullptr);
}

void notification_ui_shutdown() {
    state = nullptr;
    if (refresh_source) { g_source_remove(refresh_source); refresh_source = 0; }
    if (!bus) return;
    // Finish an in-flight Notify so quitting cannot leave an orphaned critical banner.
    while (pending) g_main_context_iteration(nullptr, TRUE);
    close_notification(bus, notification_id);
    notification_id = 0;
    g_dbus_connection_flush_sync(bus, nullptr, nullptr);
    g_dbus_connection_signal_unsubscribe(bus, subscription);
    g_clear_object(&bus);
}
