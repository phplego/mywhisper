#include "app_state.h"
#include "audio_pipeline.h"
#include "input_client.h"
#include "notification_ui.h"
#include "tray_ui.h"
#include "version.h"
#include <glib-unix.h>
#include <signal.h>
#include <cstdio>
#include <mutex>

static constexpr const char* kRunStateNames[] = {"Idle", "Recording", "Transcribing"};
static bool kExitFailed = false;
static std::mutex kLogMutex; // Serializes messages from GTK and worker threads.

// Prefixes one log message with local time and flushes it immediately.
static void write_timestamped_log(FILE* stream, const gchar* message) {
    GDateTime* now = g_date_time_new_now_local();
    gchar* timestamp = now ? g_date_time_format(now, "%Y-%m-%d %H:%M:%S.%f") : nullptr;
    {
        const std::lock_guard<std::mutex> lock(kLogMutex);
        std::fprintf(stream, "[%s] %s", timestamp ? timestamp : "unknown time", message ? message : "");
        std::fflush(stream);
    }
    g_free(timestamp);
    if (now) g_date_time_unref(now);
}

// Routes GLib's stdout and stderr helpers through the timestamped logger.
static void install_log_handlers() {
    g_set_print_handler(+[](const gchar* message) { write_timestamped_log(stdout, message); });
    g_set_printerr_handler(+[](const gchar* message) { write_timestamped_log(stderr, message); });
}

// Handles options that must complete before GTK application registration.
static bool handle_cli_args(int argc, char** argv) {
    if (argc == 2 && g_strcmp0(argv[1], "--version") == 0) {
        g_print("mywhisper-gtk v%s\n", kAppVersion);
        return true;
    }
    return false;
}

// Applies a run-state transition to the input helper and notification.
static void set_status(AppState* app, RunState next_status, const char* reason) {
    if (!app || app->status == next_status) return;
    const char* from = kRunStateNames[static_cast<int>(app->status)];
    const char* to = kRunStateNames[static_cast<int>(next_status)];
    if (reason && *reason) g_print("status: %s -> %s (%s)\n", from, to, reason);
    else g_print("status: %s -> %s\n", from, to);
    app->status = next_status;
    input_helper_update(app);
    notification_ui_update();
}

// Refreshes prompt-dependent tray controls after settings change.
static void on_prompts_changed(AppState* app) {
    tray_ui_rebuild_menu(app);
    tray_ui_update_prompt_label(app);
}

// Toggles recording in response to the global hotkey or tray command.
static void on_toggle_recording(AppState* app) {
    audio_pipeline_toggle_recording(app);
}

// Presents the singleton settings window from the tray menu.
static void on_open_settings(AppState* app) {
    GApplication* gapp = g_application_get_default();
    if (!gapp || !GTK_IS_APPLICATION(gapp)) return;
    app_settings_show_window(GTK_APPLICATION(gapp), app, gtk_get_current_event_time());
}

// Prevent new work as soon as quit is requested.
static void on_quit(AppState* app) {
    app->shutting_down = true;
    GApplication* gapp = g_application_get_default();
    if (gapp) g_application_quit(gapp);
}

// Releases UI, input, audio, and timer resources owned by the application state.
static void on_app_shutdown(GApplication*, gpointer user_data) {
    auto* app = static_cast<AppState*>(user_data);
    if (!app) return;
    kExitFailed = app->exit_failed;
    app->shutting_down = true;
    audio_pipeline_cancel_processes(app);
    if (app->ui.menu) {
        gtk_widget_destroy(app->ui.menu);
        app->ui.menu = nullptr;
    }
    if (app->ui.indicator) {
        g_object_unref(app->ui.indicator);
        app->ui.indicator = nullptr;
    }
    notification_ui_shutdown();
    input_helper_shutdown();
    audio_pipeline_shutdown(app);
    while (g_main_context_pending(nullptr)) {
        g_main_context_iteration(nullptr, FALSE);
    }
    g_mutex_clear(&app->audio.audio_mutex);
    while (g_source_remove_by_user_data(app)) {}
    delete app;
}

// Initializes the primary application instance exactly once after registration.
static void on_startup(GApplication* application, gpointer user_data) {
    *static_cast<bool*>(user_data) = true; // Distinguishes this process from later remote invocations.
    g_application_hold(application);
    g_signal_connect(
        application,
        "shutdown",
        G_CALLBACK(+[](GApplication* app, gpointer) { g_application_release(app); }),
        nullptr
    );
    g_print("mywhisper-gtk v%s\n", kAppVersion);
    if (!input_helper_init()) {
        kExitFailed = true;
        g_application_quit(application);
        return;
    }
    auto* app = new AppState();
    g_mutex_init(&app->audio.audio_mutex);
    GtkSettings* gtk_settings = gtk_settings_get_default();
    if (gtk_settings) g_object_set(gtk_settings, "gtk-menu-images", TRUE, nullptr);
    app->ui.idle_icon_path = settings_store_find_icon_path("icons/icon_idle.svg");
    app->ui.recording_icon_paths = {
        settings_store_find_icon_path("icons/icon_recording_1.svg"),
        settings_store_find_icon_path("icons/icon_recording_2.svg"),
        settings_store_find_icon_path("icons/icon_recording_3.svg")
    };
    app->ui.transcribing_icon_paths = {
        settings_store_find_icon_path("icons/icon_transcribing_1.svg"),
        settings_store_find_icon_path("icons/icon_transcribing_2.svg"),
        settings_store_find_icon_path("icons/icon_transcribing_3.svg")
    };
    settings_store_set_prompt_change_hook(on_prompts_changed);
    settings_store_load_persisted_state(app);
    audio_pipeline_set_status_handler(set_status);
    tray_ui_set_handlers({on_toggle_recording, on_open_settings, on_quit});
    app->ui.indicator = app_indicator_new(
        "mywhisper-gtk-indicator",
        app->ui.idle_icon_path.c_str(),
        APP_INDICATOR_CATEGORY_APPLICATION_STATUS
    );
    if (!app->ui.indicator) g_error("Failed to create AppIndicator.");
    app_indicator_set_status(app->ui.indicator, APP_INDICATOR_STATUS_ACTIVE);
    app_indicator_set_title(app->ui.indicator, "MicRec");
    tray_ui_rebuild_menu(app);
    notification_ui_init(app);
    g_timeout_add(
        100,
        +[](gpointer user_data) -> gboolean {
            tray_ui_update_prompt_label(static_cast<AppState*>(user_data));
            return G_SOURCE_REMOVE;
        },
        app
    );
    g_signal_connect(application, "shutdown", G_CALLBACK(on_app_shutdown), app);
    for (int signal : {SIGTERM, SIGINT})
        g_unix_signal_add(signal, +[](gpointer data) -> gboolean {
            on_quit(static_cast<AppState*>(data));
            return G_SOURCE_REMOVE;
        }, app);
    g_timeout_add(220, tray_ui_tick, app);
    g_timeout_add(100, input_helper_poll, app);
}

// Accepts activation requests; all persistent setup belongs to startup.
static void on_activate(GApplication*, gpointer) {}

// Handles local CLI options and runs the unique GTK application instance.
int main(int argc, char** argv) {
    if (handle_cli_args(argc, argv)) return 0;
    install_log_handlers();
    GtkApplication* app = gtk_application_new("dev.mywhisper.trayrec", G_APPLICATION_DEFAULT_FLAGS);
    bool is_primary = false;
    g_signal_connect(app, "startup", G_CALLBACK(on_startup), &is_primary);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), nullptr);
    const int status = g_application_run(G_APPLICATION(app), argc, argv);
    if (!is_primary && argc == 1) {
        g_print("mywhisper-gtk is already running. Exiting...\n");
    }
    g_object_unref(app);
    return kExitFailed ? 1 : status;
}
