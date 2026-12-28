// MyWhisper privileged input helper for Linux X11 and Wayland.
//
// Ordinary Wayland clients cannot freely observe global keys or inject input into
// another application. This helper works below the display server: evdev supplies
// keyboard events, EVIOCGRAB temporarily captures keyboards, and uinput provides a
// virtual keyboard for Shift+Insert. The same implementation also serves X11.
//
// The systemd template runs one root process for a configured, non-root UID. The
// ordinary-user application owns recording, transcription, clipboard contents,
// settings and notifications. This process receives neither audio, transcript text
// nor API credentials; it sends only trigger/cancel events and paste acknowledgements.
// Raw key events are kept in memory for recognition, never forwarded or logged.
//
// Outside recording, evdev observation does not suppress keys in other applications.
// During recording, whole keyboards are grabbed: Escape cancels, configured triggers
// finish recording, and other keys are discarded. Selectively swallowing Escape
// would require forwarding every other key through a virtual keyboard; we deliberately
// avoid that extra input relay and its modifier/repeat/state handling.
//
// Scope: the configured user's active, unlocked graphical session on seat0. Device
// discovery includes only initialized seat0 devices. It does not
// observe synthetic events generated inside a compositor or remote desktop server.
// Keyboard discovery and session checks run once per second, not instantaneously.
//
// Local protocol v1, one ASCII message per SOCK_SEQPACKET packet:
//   Helper -> client: '1' on connection; T = toggle, C = Escape cancellation,
//     E = forced cancellation (session/capture/watchdog), P = paste keys emitted,
//     F = pending paste timed out. P does not prove the target consumed the paste.
//   Client -> helper: S1 <key> <interval_ms> <recording> <extra_key> <modifiers> <enabled>
//     refreshes settings/state and the heartbeat. Keycodes are Linux evdev codes;
//     extra_key=0 disables the additional shortcut. Modifiers use GDK-compatible
//     bits: Shift=1, Ctrl=4, Alt=8, Super=64. enabled=0 pauses trigger recognition
//     while the application captures a shortcut in its settings dialog.
//   Client -> helper: P requests Shift+Insert after the application owns the clipboard.
//
// A single poll loop owns all descriptors and mutable input state. A missed heartbeat
// closes keyboard descriptors after three seconds; normal grab transitions wait for keys
// to be released. Disconnect/session loss closes keyboard descriptors, releasing grabs.
// Process termination also releases evdev grabs and destroys the virtual input device
// when the kernel closes its descriptors. No persistent input remapping is installed.

#include <gio/gio.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <glob.h>
#include <libudev.h>
#include <array>
#include <vector>
#include <string>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// Each evdev device has its own pressed-key bitmap and grab state. Keeping them
// separate matters when modifiers are held on one keyboard and a key on another.
struct Keyboard {
    int fd;
    std::string path;
    bool resync = false; // Ignore an incomplete event stream until SYN_REPORT.
    bool grabbed = false; // Actual kernel grab, which can lag the requested recording state.
    // KEY_MAX is inclusive; round up storage for KEY_MAX + 1 key bits.
    std::array<unsigned char, (KEY_MAX + 8) / 8> keys{};
};
// evdev capability/state ioctls use bitmaps indexed by Linux keycode.
static bool down(const Keyboard& k, int code) { return k.keys[code / 8] & (1 << (code % 8)); }
// Fatal device/socket errors terminate the process; systemd may restart it.
static void die(const char* what) { perror(what); exit(1); }
// Wall-clock corrections must not affect double presses or safety deadlines.
static gint64 now_ms() { return g_get_monotonic_time() / 1000; }

// Follow seat0's current session on every check rather than caching a session ID:
// locking, switching users or switching to a text console must stop input handling.
// D-Bus failures and missing properties fail closed; each call is bounded to 500 ms.
// LockedHint is logind's reported state, so this relies on desktop/logind integration.
static bool active_user(GDBusConnection* bus, guint uid) {
    g_autoptr(GVariant) seat = g_dbus_connection_call_sync(bus, "org.freedesktop.login1",
        "/org/freedesktop/login1/seat/seat0", "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", "org.freedesktop.login1.Seat", "ActiveSession"),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 500, nullptr, nullptr);
    if (!seat) return false;
    // ActiveSession is a variant containing (session ID, object path).
    g_autoptr(GVariant) session = nullptr;
    g_variant_get(seat, "(v)", &session);
    const char *id, *path;
    g_variant_get(session, "(&s&o)", &id, &path);
    if (!*id) return false;
    g_autoptr(GVariant) result = g_dbus_connection_call_sync(bus, "org.freedesktop.login1",
        path, "org.freedesktop.DBus.Properties", "GetAll",
        g_variant_new("(s)", "org.freedesktop.login1.Session"), G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NONE, 500, nullptr, nullptr);
    if (!result) return false;
    g_autoptr(GVariant) properties = g_variant_get_child_value(result, 0);
    guint owner = 0;
    gboolean active = false, locked = true;
    const char *type = "", *user_path;
    g_variant_lookup(properties, "User", "(u&o)", &owner, &user_path);
    g_variant_lookup(properties, "Active", "b", &active);
    g_variant_lookup(properties, "LockedHint", "b", &locked);
    g_variant_lookup(properties, "Type", "&s", &type);
    return owner == uid && active && !locked && (!strcmp(type, "wayland") || !strcmp(type, "x11"));
}

// Rescan periodically for hotplugged devices; existing descriptors stay open.
// Check seat assignment on the open descriptor, including after device reassignment.
static bool on_seat0(udev* devices, int fd) {
    struct stat info{};
    if (fstat(fd, &info) < 0) return false;
    auto* device = udev_device_new_from_devnum(devices, 'c', info.st_rdev);
    if (!device) return false;
    const char* seat = udev_device_get_property_value(device, "ID_SEAT");
    // udev omits ID_SEAT for the default seat. Unknown devices fail closed.
    const char* keyboard = udev_device_get_property_value(device, "ID_INPUT_KEYBOARD");
    bool eligible = udev_device_get_is_initialized(device) > 0 && keyboard && !strcmp(keyboard, "1") && (!seat || !strcmp(seat, "seat0"));
    udev_device_unref(device);
    return eligible;
}

static void scan_keyboards(udev* devices, std::vector<Keyboard>& keyboards) {
    keyboards.erase(std::remove_if(keyboards.begin(), keyboards.end(), [&](const Keyboard& k) {
        if (on_seat0(devices, k.fd)) return false;
        close(k.fd);
        return true;
    }), keyboards.end());
    glob_t paths{};
    glob("/dev/input/event*", 0, nullptr, &paths);
    for (size_t i = 0; i < paths.gl_pathc; ++i) {
        const char* path = paths.gl_pathv[i];
        if (std::any_of(keyboards.begin(), keyboards.end(), [&](const Keyboard& k) { return k.path == path; })) continue;
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        if (!on_seat0(devices, fd)) { close(fd); continue; }
        Keyboard k{fd, path};
        char name[128]{};
        ioctl(fd, EVIOCGNAME(sizeof(name)), name);
        if (!strcmp(name, "MyWhisper paste")) { close(fd); continue; }
        // A device may already have held keys when opened; do not assume all are up.
        ioctl(fd, EVIOCGKEY(k.keys.size()), k.keys.data());
        keyboards.push_back(k);
    }
    globfree(&paths);
}

// Send one uinput event. The caller supplies SYN_REPORT boundaries.
static void emit(int fd, int type, int code, int value) {
    input_event event{};
    event.type = type; event.code = code; event.value = value;
    if (write(fd, &event, sizeof(event)) != sizeof(event)) die("uinput write");
}

int main(int argc, char** argv) {
    // The UID comes from the systemd instance, never from a client packet.
    char* end = nullptr;
    unsigned long parsed = argc == 2 ? strtoul(argv[1], &end, 10) : 0;
    if (!parsed || !end || *end || parsed > G_MAXUINT || geteuid() != 0) {
        fprintf(stderr, "Usage (root): mywhisper-input-helper USER_UID\n"); return 1;
    }
    const guint uid = parsed;
    auto* devices = udev_new();
    if (!devices) die("udev_new");
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, nullptr);
    if (!bus) { fprintf(stderr, "Cannot connect to logind\n"); return 1; }
    // This virtual keyboard can emit only Shift and Insert, not arbitrary text.
    // Clipboard ownership and text encoding remain in the unprivileged application.
    int output = open("/dev/uinput", O_WRONLY | O_CLOEXEC);
    if (output < 0) die("open uinput");
    if (ioctl(output, UI_SET_EVBIT, EV_KEY) < 0 || ioctl(output, UI_SET_KEYBIT, KEY_LEFTSHIFT) < 0 ||
        ioctl(output, UI_SET_KEYBIT, KEY_INSERT) < 0) die("uinput capabilities");
    uinput_setup setup{};
    strcpy(setup.name, "MyWhisper paste"); setup.id.bustype = BUS_VIRTUAL;
    if (ioctl(output, UI_DEV_SETUP, &setup) < 0 || ioctl(output, UI_DEV_CREATE) < 0) die("uinput create");
    // Give the desktop time to discover the new uinput device. This is a grace
    // period, not a compositor acknowledgement that the device is ready.
    const gint64 device_ready = now_ms() + 1000;
    // Packet boundaries avoid stream framing/buffering. All event-loop descriptors
    // are nonblocking; CLOEXEC prevents accidental inheritance by future child code.
    int listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listener < 0) die("socket");
    sockaddr_un address{}; address.sun_family = AF_UNIX;
    snprintf(address.sun_path, sizeof(address.sun_path), "/run/mywhisper-input-%u/control.sock", uid);
    // systemd creates the root-owned runtime directory. Remove a stale socket left
    // by a previous process; umask + chown restrict connecting to the configured UID
    // (and root). SO_PEERCRED below independently checks the connecting process UID.
    unlink(address.sun_path);
    umask(0077);
    if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0 ||
        chown(address.sun_path, uid, -1) < 0 || listen(listener, 1) < 0) die("bind socket");
    std::vector<Keyboard> keyboards;
    int client = -1;
    unsigned trigger = KEY_LEFTCTRL, interval = 500, recording = 0, extra_key = 0, extra_modifiers = 0, enabled = 1;
    // pending_paste and heartbeat hold absolute monotonic deadlines; zero means
    // no queued paste/no heartbeat yet. Only one paste request is pending at a time.
    gint64 last_press = 0, pending_paste = 0, next_scan = 0, heartbeat = 0;
    bool allowed = false;
    bool wait_for_idle = false; // Ignore stale recording heartbeats until the client confirms cancellation.
    for (;;) {
        const gint64 now = now_ms();
        // Do not open physical keyboards without a client and an eligible session.
        // A lock/session change clears pending gestures and paste requests as well
        // as grabs; stale work must not carry into another user's session.
        if (now >= next_scan) {
            allowed = client >= 0 && active_user(bus, uid);
            if (allowed) scan_keyboards(devices, keyboards);
            else {
                if (recording && client >= 0) send(client, "E", 1, MSG_NOSIGNAL);
                recording = 0;
                for (const auto& k : keyboards) close(k.fd);
                if (pending_paste && client >= 0) send(client, "F", 1, MSG_NOSIGNAL);
                keyboards.clear(); last_press = 0; pending_paste = 0;
            }
            next_scan = now + 1000;
        }
        // Indices 0/1 are the listener/client; keyboard i corresponds to i + 2.
        // poll ignores client=-1. Its 25 ms timeout also services safety deadlines.
        std::vector<pollfd> fds{{listener, POLLIN, 0}, {client, POLLIN, 0}};
        for (const auto& k : keyboards) fds.push_back({k.fd, POLLIN, 0});
        if (poll(fds.data(), fds.size(), 25) < 0) { if (errno == EINTR) continue; die("poll"); }
        if (fds[0].revents & POLLIN) {
            int incoming = accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            // Accept only one client. A second connection must not steal keyboard
            // ownership or receive actions intended for the running application.
            ucred credentials{}; socklen_t size = sizeof(credentials);
            if (incoming >= 0 && client < 0 && getsockopt(incoming, SOL_SOCKET, SO_PEERCRED, &credentials, &size) == 0 && credentials.uid == uid) {
                client = incoming; heartbeat = 0; wait_for_idle = false; recording = 0; last_press = 0; next_scan = 0;
                // The client checks this version before starting its UI. MSG_NOSIGNAL
                // makes a disappearing peer a send error rather than process SIGPIPE.
                send(client, "1", 1, MSG_NOSIGNAL);
                fprintf(stderr, "Client connected (protocol 1)\n");
            } else if (incoming >= 0) close(incoming);
        }
        if (fds[1].revents) {
            // Reserve a zero byte for C-string parsing. MSG_TRUNC reports the full
            // packet size, allowing oversized packets to be rejected, not misparsed
            // as valid commands with their suffix silently discarded.
            char message[64]{};
            ssize_t length = recv(client, message, sizeof(message) - 1, MSG_TRUNC);
            if (length <= 0 || length >= static_cast<ssize_t>(sizeof(message))) {
                // The next iteration closes keyboard fds and releases their grabs.
                close(client); client = -1; next_scan = 0; pending_paste = 0; continue;
            }
            // The extra %c rejects trailing non-whitespace fields. Validate all
            // values before changing state; malformed commands do not renew heartbeat.
            // 77 = 1 | 4 | 8 | 64: the four supported GDK modifier bits, no lock bits.
            unsigned key, window, state, shortcut, modifiers, triggers; char extra;
            if (!strcmp(message, "P")) {
                if (allowed) pending_paste = now_ms() + 3000;
                else send(client, "F", 1, MSG_NOSIGNAL);
            }
            else if (sscanf(message, "S1 %u %u %u %u %u %u %c", &key, &window, &state, &shortcut, &modifiers, &triggers, &extra) == 6 &&
                (key == KEY_LEFTSHIFT || key == KEY_LEFTCTRL || key == KEY_LEFTALT) &&
                window >= 100 && window <= 2000 && state <= 1 && shortcut <= KEY_MAX &&
                !(modifiers & ~77u) && triggers <= 1) {
                if (trigger != key || interval != window || enabled != triggers) last_press = 0;
                extra_key = shortcut; extra_modifiers = modifiers; enabled = triggers;
                trigger = key; interval = window; heartbeat = now_ms() + 3000;
                if (!state) wait_for_idle = false;
                recording = allowed && state && !wait_for_idle;
            }
        }
        // Iterate backwards so removing an unplugged device cannot invalidate the
        // remaining keyboard-to-pollfd indices from this iteration's snapshot.
        for (size_t i = keyboards.size(); i-- > 0;) {
            auto& k = keyboards[i];
            if (!fds[i + 2].revents) continue;
            input_event event{};
            ssize_t length;
            while ((length = read(k.fd, &event, sizeof(event))) == sizeof(event)) {
                // evdev overflow means some press/release edges were lost. Discard
                // events through the next SYN_REPORT, reload the kernel bitmap and
                // forget the partial double press rather than guess the missing edges.
                if (event.type == EV_SYN && event.code == SYN_DROPPED) k.resync = true;
                if (k.resync) {
                    if (event.type == EV_SYN && event.code == SYN_REPORT) {
                        ioctl(k.fd, EVIOCGKEY(k.keys.size()), k.keys.data()); k.resync = false;
                    }
                    last_press = 0; continue;
                }
                // value=2 is autorepeat: only a fresh down edge can trigger an action.
                // Still track releases (including while waiting to paste), because
                // capture transitions and modifier safety depend on the current bitmap.
                if (event.type != EV_KEY || event.code > KEY_MAX || event.value == 2) continue;
                const bool was_down = down(k, event.code);
                if (event.value) k.keys[event.code / 8] |= 1 << (event.code % 8);
                else k.keys[event.code / 8] &= ~(1 << (event.code % 8));
                if (!event.value || was_down || pending_paste) continue;
                // Cancellation remains available even while trigger detection is
                // disabled. Requests are asynchronous: the client owns the recording
                // state and sends the resulting state back in its next S1 packet.
                if (event.code == KEY_ESC && recording) send(client, "C", 1, MSG_NOSIGNAL);
                if (!enabled) continue;
                // Merge both sides of each modifier across all keyboards. Compare
                // exactly, so Ctrl+F9 is not also triggered by Ctrl+Shift+F9.
                unsigned modifiers = 0;
                for (const auto& keyboard : keyboards) {
                    if (down(keyboard, KEY_LEFTSHIFT) || down(keyboard, KEY_RIGHTSHIFT)) modifiers |= 1;
                    if (down(keyboard, KEY_LEFTCTRL) || down(keyboard, KEY_RIGHTCTRL)) modifiers |= 4;
                    if (down(keyboard, KEY_LEFTALT) || down(keyboard, KEY_RIGHTALT)) modifiers |= 8;
                    if (down(keyboard, KEY_LEFTMETA) || down(keyboard, KEY_RIGHTMETA)) modifiers |= 64;
                }
                if (extra_key && event.code == extra_key && modifiers == extra_modifiers) send(client, "T", 1, MSG_NOSIGNAL);
                // A completed pair resets the timestamp, preventing a third press
                // from reusing the second press to form an overlapping pair.
                if (event.code == trigger) {
                    const gint64 pressed = now_ms();
                    if (last_press && pressed - last_press <= interval) { send(client, "T", 1, MSG_NOSIGNAL); last_press = 0; }
                    else last_press = pressed;
                }
            }
            // EOF/device errors remove the device; EAGAIN only means fully drained.
            if (length == 0 || (length < 0 && errno != EAGAIN && errno != EINTR)) {
                close(k.fd); keyboards.erase(keyboards.begin() + i); last_press = 0;
            }
        }
        // A live socket alone is insufficient: a hung/SIGSTOPed GUI can leave it
        // open forever. Missing state refreshes request cancellation and ungrabbing.
        // Closing the descriptors releases even a grab waiting for a stuck key.
        if (heartbeat && now_ms() > heartbeat) {
            if (recording) wait_for_idle = true;
            heartbeat = 0;
            for (const auto& k : keyboards) close(k.fd);
            keyboards.clear();
            last_press = 0;
            recording = 0; send(client, "E", 1, MSG_NOSIGNAL);
            fprintf(stderr, "Capture released: client heartbeat expired\n");
        }
        // EVIOCGRAB is per device and all-or-nothing. It prevents other readers,
        // including the desktop, from receiving that keyboard's events. We do not
        // relay ordinary keys while grabbed. Wait for every key on that device to
        // be up before changing ownership, avoiding a press seen by one reader and
        // its matching release swallowed by another. Different devices can switch
        // on different iterations. Failure requests cancellation, not partial recording.
        for (auto& k : keyboards) {
            const bool released = std::all_of(k.keys.begin(), k.keys.end(), [](unsigned char bits) { return bits == 0; });
            if (released && k.grabbed != bool(recording)) {
                if (ioctl(k.fd, EVIOCGRAB, recording ? 1 : 0) == 0) {
                    k.grabbed = recording;
                    fprintf(stderr, "Keyboard capture: %s\n", recording ? "on" : "off");
                } else if (recording) {
                    recording = 0; send(client, "E", 1, MSG_NOSIGNAL);
                    fprintf(stderr, "Keyboard capture failed\n");
                }
            }
        }
        // Wait for physical modifiers to be released before Shift+Insert, otherwise
        // the target could receive a different shortcut. A later P replaces the
        // existing deadline; requests are not accumulated into a paste queue.
        if (pending_paste) {
            bool modifiers = false;
            for (const auto& k : keyboards)
                for (int key : {KEY_LEFTSHIFT, KEY_RIGHTSHIFT, KEY_LEFTCTRL, KEY_RIGHTCTRL, KEY_LEFTALT, KEY_RIGHTALT, KEY_LEFTMETA, KEY_RIGHTMETA}) modifiers |= down(k, key);
            if (now_ms() > pending_paste) { pending_paste = 0; send(client, "F", 1, MSG_NOSIGNAL); }
            // Recheck logind immediately before injection, rather than relying only
            // on the periodic allowed flag. This is still a check, not an atomic
            // session lock: the session could change while the short sequence runs.
            else if (!modifiers && !recording && now_ms() >= device_ready && active_user(bus, uid)) {
                // Each key edge is its own SYN_REPORT frame. The short spacing lets
                // targets observe the chord reliably. There is no Enter: terminal
                // input is pasted, never submitted by the helper.
                for (auto key : {std::pair<int,int>{KEY_LEFTSHIFT, 1}, {KEY_INSERT, 1}, {KEY_INSERT, 0}, {KEY_LEFTSHIFT, 0}}) {
                    emit(output, EV_KEY, key.first, key.second); emit(output, EV_SYN, SYN_REPORT, 0); usleep(12000);
                }
                pending_paste = 0; last_press = 0; send(client, "P", 1, MSG_NOSIGNAL);
            }
        }
    }
}
