#include "input_client.h"
#include "audio_pipeline.h"
#include <gdk/gdkwayland.h>
#include <linux/input-event-codes.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <poll.h>
#include <cstring>

static int helper_fd = -1;
static bool ready = false, shutting_down = false;
static gint64 heartbeat = 0;
static std::string sent_state;
static guint paste_timer = 0;
static gint64 paste_deadline = 0;
struct CopyJob { GSubprocess* process; std::string text; guint timeout = 0; bool primary = false; };
static CopyJob* copy_job = nullptr;

bool input_helper_paste_busy() {
    return copy_job || paste_timer || g_get_monotonic_time() < paste_deadline;
}

static void disconnect_helper() {
    if (helper_fd >= 0) close(helper_fd);
    helper_fd = -1;
    ready = false;
    sent_state.clear();
}

void input_helper_shutdown() {
    shutting_down = true;
    disconnect_helper();
    if (paste_timer) { g_source_remove(paste_timer); paste_timer = 0; }
    if (copy_job) g_subprocess_force_exit(copy_job->process);
}

void input_helper_update(AppState* app) {
    if (!ready || app->shutting_down) return;
    const char* modifier = settings_store_get_trigger_modifier(app);
    const int key = !strcmp(modifier, "shift") ? KEY_LEFTSHIFT : !strcmp(modifier, "alt") ? KEY_LEFTALT : KEY_LEFTCTRL;
    // GTK's Linux hardware keycodes use the XKB evdev offset on both backends.
    const int extra = app->settings.additional_trigger_code ? app->settings.additional_trigger_code - 8 : 0;
    const std::string state = "S1 " + std::to_string(key) + " " +
        std::to_string(settings_store_get_trigger_press_window_ms(app)) + " " +
        (app->status == RunState::Recording ? "1 " : "0 ") + std::to_string(extra) + " " +
        std::to_string(app->settings.additional_trigger_modifiers) + " " + (app->capturing_trigger ? "0" : "1");
    if (state == sent_state && g_get_monotonic_time() < heartbeat) return;
    if (send(helper_fd, state.data(), state.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(state.size())) {
        disconnect_helper(); return;
    }
    sent_state = state;
    heartbeat = g_get_monotonic_time() + G_TIME_SPAN_SECOND;
}

bool input_helper_init() {
    if (GDK_IS_WAYLAND_DISPLAY(gdk_display_get_default())) {
        g_autofree char* copier = g_find_program_in_path("wl-copy");
        if (!copier) {
            g_printerr("Install wl-clipboard before running MyWhisper on Wayland.\n");
            return false;
        }
    }
    helper_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    sockaddr_un address{}; address.sun_family = AF_UNIX;
    snprintf(address.sun_path, sizeof(address.sun_path), "/run/mywhisper-input-%u/control.sock", getuid());
    char version = 0;
    pollfd fd{helper_fd, POLLIN, 0};
    ready = helper_fd >= 0 && connect(helper_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
        poll(&fd, 1, 2000) > 0 && recv(helper_fd, &version, 1, 0) == 1 && version == '1';
    if (ready) { g_print("input helper connected (protocol 1)\n"); return true; }
    disconnect_helper();
    g_printerr("Input helper is unavailable or incompatible. Run sudo ./install.sh from this build.\n");
    GtkWidget* dialog = gtk_message_dialog_new(nullptr, GTK_DIALOG_MODAL, GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE,
        "Input helper is unavailable or incompatible.");
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog),
        "Run sudo ./install.sh from this build, then start MyWhisper again.");
    gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
    return false;
}

gboolean input_helper_poll(gpointer data) {
    auto* app = static_cast<AppState*>(data);
    if (app->shutting_down) return G_SOURCE_REMOVE;
    char event;
    ssize_t count;
    while ((count = recv(helper_fd, &event, 1, 0)) == 1) {
        if (event == 'T' && !app->capturing_trigger) audio_pipeline_toggle_recording(app);
        else if ((event == 'C' || event == 'E') && app->status == RunState::Recording) audio_pipeline_stop_recording(app, true);
        else if (event == 'P' || event == 'F') {
            paste_deadline = 0;
            g_print("autopaste: %s\n", event == 'P' ? "keys sent" : "timed out; paste manually");
        }
    }
    if (count == 0 || (count < 0 && errno != EAGAIN && errno != EINTR)) {
        g_printerr("Input helper disconnected; exiting.\n");
        disconnect_helper();
        if (app->status == RunState::Recording) audio_pipeline_stop_recording(app, true);
        app->exit_failed = true;
        g_application_quit(g_application_get_default());
        return G_SOURCE_REMOVE;
    }
    input_helper_update(app);
    return G_SOURCE_CONTINUE;
}

static gboolean paste(gpointer) {
    paste_timer = 0;
    const bool sent = ready && send(helper_fd, "P", 1, MSG_NOSIGNAL) == 1;
    if (sent) paste_deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    g_print("clipboard: %s\n", sent ? "ready; paste requested" : "paste request failed");
    return G_SOURCE_REMOVE;
}

static void schedule_paste() {
    // Give the clipboard and keyboard focus time to settle before Shift+Insert.
    if (paste_timer) g_source_remove(paste_timer);
    paste_timer = g_timeout_add(160, paste, nullptr);
}

static void start_copy(CopyJob* job) {
    g_autoptr(GError) error = nullptr;
    job->process = g_subprocess_new(static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDIN_PIPE |
        G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE), &error,
        "wl-copy", "--type", "text/plain;charset=utf-8", job->primary ? "--primary" : nullptr, nullptr);
    if (!job->process) {
        g_printerr("clipboard start failed: %s\n", error->message);
        copy_job = nullptr; delete job; return;
    }
    job->timeout = g_timeout_add_seconds(3, +[](gpointer data) -> gboolean {
        auto* job = static_cast<CopyJob*>(data);
        job->timeout = 0;
        g_subprocess_force_exit(job->process);
        return G_SOURCE_REMOVE;
    }, job);
    g_subprocess_communicate_utf8_async(job->process, job->text.c_str(), nullptr,
        +[](GObject* source, GAsyncResult* result, gpointer data) {
            auto* job = static_cast<CopyJob*>(data);
            g_autoptr(GError) error = nullptr;
            const bool copied = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, nullptr, nullptr, &error) &&
                g_subprocess_get_successful(job->process);
            if (job->timeout) g_source_remove(job->timeout);
            job->timeout = 0;
            g_object_unref(job->process);
            if (copied && !job->primary && !shutting_down) { job->primary = true; start_copy(job); return; }
            if (copied && !shutting_down) schedule_paste();
            else if (!shutting_down) g_printerr("%s\n", job->primary ? "Text copied; paste manually from clipboard" : "Clipboard failed or timed out");
            copy_job = nullptr;
            delete job;
        }, job);
}

// Clipboard ownership remains in the user's session; the helper only presses keys.
void input_helper_copy_and_paste(const std::string& text) {
    if (shutting_down) return;
    if (GDK_IS_WAYLAND_DISPLAY(gdk_display_get_default())) {
        copy_job = new CopyJob{nullptr, text};
        start_copy(copy_job);
    } else {
        for (GdkAtom selection : {GDK_SELECTION_CLIPBOARD, GDK_SELECTION_PRIMARY}) {
            GtkClipboard* clipboard = gtk_clipboard_get(selection);
            gtk_clipboard_set_text(clipboard, text.c_str(), -1);
            gtk_clipboard_store(clipboard);
        }
        schedule_paste();
    }
}
