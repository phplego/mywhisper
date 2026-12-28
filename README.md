![MyWhisper icon](icons/icon_idle.svg) 
![MyWhisper icon](icons/icon_recording_3.svg)
![MyWhisper icon](icons/icon_transcribing_2.svg)



# mywhisper-gtk

Minimalist Whisper for voice input in different Linux applications, including terminal apps.

Transcription is powered by the `gpt-transcribe` model. When a custom prompt is selected,
the completed transcript is processed by `gpt-5-nano` in a separate request using the same API key.
Only the processed text is inserted. Without a prompt, the transcript is used directly.
If processing fails, no text is inserted; the error is logged.

Linux X11 and Wayland input uses a small system helper (systemd/logind, local seat0).
The application runs as your ordinary user. No GNOME extension or logout is required.

## Build and install

```bash
sudo apt update
sudo apt install -y build-essential libudev-dev libgtk-3-dev libayatana-appindicator3-dev libsoup-3.0-dev libjson-glib-dev alsa-utils opus-tools wl-clipboard
make build
sudo ./install.sh
./mywhisper-gtk
```

Set `OpenAI API Key` in Settings from the tray menu.
The helper is required: if it is missing or incompatible, startup fails with an error.
If the helper disconnects, recording is cancelled and the application exits.

The installer copies only the helper to `/usr/local/libexec/mywhisper-input-helper`
and its systemd unit to `/etc/systemd/system/mywhisper-input@.service`, then enables
and starts the instance for your UID. Pass a UID explicitly when running from a root shell.
It does not copy the application or change Launch at login.
Run the installer again after updating the helper; restart the application afterward.

Keep the application and its `icons` directory together. You can still build and run
from this folder. `make start` runs in the background; `make restart` restarts the current
build without rebuilding. Only one application instance can run in a session.
Launch at login continues to save the current executable path in the XDG autostart file;
after moving the application, turn it off and on to update that path.

```bash
sudo ./uninstall.sh
```

Uninstalling stops and disables your helper instance. Shared helper files are retained
if another instance is enabled or running. Application files, settings, API key and the
Launch at login entry are left untouched; disable that checkbox before removing the app.

Existing AppImage releases use the previous X11 implementation. The separate AppImage
builder has not yet been updated for this helper-based version.

## Recording status

A persistent notification replaces the screen border. It uses the same red recording
and yellow recognition artwork as the tray, without animation in the notification.
Finish and Cancel buttons are available during recording. The notification is updated
in place and removed when the operation ends. Notification appearance depends on the desktop.
In GNOME, the critical banner delays other notification banners until it is dismissed.

During recording, all physical keyboard input is captured: Escape cancels, and the
configured trigger finishes recording. The helper releases capture on disconnect,
session lock or a missed heartbeat. It receives no transcript text or API key.
Only keyboards assigned to seat0 are supported. Remote desktop shortcuts may use synthetic
input that the helper cannot see. The socket trusts the configured Unix UID: another process
running as that user can connect when the socket is free, configure triggers, request keyboard
capture or emit Shift+Insert. Install only a helper binary and unit you trust.

## Screenshots

<img width="276" height="296" alt="MyWhisper tray menu" src="screenshots/readme-menu.png" />

<img width="642" height="523" alt="MyWhisper settings" src="screenshots/readme-settings.png" />


## Hotkeys

| Hotkey | Action |
|---|---|
| Double `Ctrl` / `Shift` / `Alt` | Start/stop voice input; key and interval are configurable in settings |
| `Esc` (during voice input) | Cancel |
| Additional trigger | Configurable key or modifier combination |

Double presses use the left Ctrl, Shift or Alt key. Outside recording, triggers are
observed rather than reserved: the focused application also receives those key presses.
This differs from the previous X11-only reservation of the additional trigger.
