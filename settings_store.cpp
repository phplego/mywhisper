#include "app_state.h"

#include <algorithm>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <utility>

static void (*kStorePromptChangeHook)(AppState*) = nullptr;

// Resolves the running ELF path through procfs.
static std::string settings_store_get_executable_path() {
    GError* error = nullptr;
    gchar* path = g_file_read_link("/proc/self/exe", &error);
    std::string out = path ? std::string(path) : "";
    g_free(path);
    g_clear_error(&error);
    return out;
}

// Resolves a sibling resource and verifies it with the requested file test.
static std::string settings_store_get_path_near_exe(const char* file_name, GFileTest test) {
    const std::string exe_path = settings_store_get_executable_path();
    if (exe_path.empty() || !file_name || *file_name == '\0') return "";
    gchar* exe_dir = g_path_get_dirname(exe_path.c_str());
    gchar* abs_path = exe_dir ? g_build_filename(exe_dir, file_name, nullptr) : nullptr;
    std::string out = (abs_path && g_file_test(abs_path, test)) ? std::string(abs_path) : "";
    g_free(abs_path);
    g_free(exe_dir);
    return out;
}

// Returns the outer AppImage path when present, otherwise the executable path.
static std::string settings_store_get_launch_path() {
    const char* app_image = g_getenv("APPIMAGE");
    if (app_image && g_file_test(app_image, G_FILE_TEST_IS_EXECUTABLE)) return app_image;
    return settings_store_get_executable_path();
}

// Resolves an icon shipped beside the executable.
std::string settings_store_find_icon_path(const char* file_name) {
    return settings_store_get_path_near_exe(file_name, G_FILE_TEST_EXISTS);
}

// Builds a path below the current user's configuration directory.
static std::string settings_store_get_home_config_path(const char* dir_name, const char* file_name) {
    if (!dir_name || !file_name) return "";
    const char* config = g_get_user_config_dir();
    if (!config || *config == '\0') return "";
    gchar* path = g_build_filename(config, dir_name, file_name, nullptr);
    std::string out = path ? std::string(path) : "";
    g_free(path);
    return out;
}

// Returns the XDG autostart desktop-entry path.
static std::string settings_store_get_autostart_desktop_path() {
    return settings_store_get_home_config_path("autostart", "mywhisper.desktop");
}

// Returns the custom-prompt key-file path.
static std::string settings_store_get_custom_prompts_store_path() {
    return settings_store_get_home_config_path("mywhisper", "custom_prompts.ini");
}

// Returns the general application-settings key-file path.
static std::string settings_store_get_settings_store_path() {
    return settings_store_get_home_config_path("mywhisper", "settings.ini");
}

// Removes leading and trailing ASCII whitespace from a value.
std::string settings_store_trim_text(std::string value) {
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), [](unsigned char c) { return !g_ascii_isspace(c); }));
    value.erase(std::find_if(value.rbegin(), value.rend(), [](unsigned char c) { return !g_ascii_isspace(c); }).base(), value.end());
    return value;
}

// Restricts trigger modifiers to the supported Ctrl, Shift, and Alt values.
static std::string settings_store_normalize_trigger_modifier(const char* modifier) {
    if (g_strcmp0(modifier, "shift") == 0 || g_strcmp0(modifier, "alt") == 0) return modifier;
    return "ctrl";
}

// Clamps the double-press window to the range supported by the UI.
static int settings_store_normalize_trigger_window_ms(int window_ms) {
    return std::max(100, std::min(window_ms, 2000));
}

// Reports whether the autostart desktop entry currently exists.
bool settings_store_is_autostart_enabled() {
    const std::string path = settings_store_get_autostart_desktop_path();
    return !path.empty() && g_file_test(path.c_str(), G_FILE_TEST_EXISTS);
}

// Removes the autostart desktop entry, treating absence as success.
bool settings_store_disable_autostart() {
    const std::string path = settings_store_get_autostart_desktop_path();
    return !path.empty() && (unlink(path.c_str()) == 0 || errno == ENOENT);
}

// Writes an XDG autostart entry that launches the binary or outer AppImage.
bool settings_store_enable_autostart() {
    const std::string path = settings_store_get_autostart_desktop_path();
    if (path.empty()) return false;
    gchar* dir = g_path_get_dirname(path.c_str());
    if (!dir) return false;
    const bool dir_ok = g_mkdir_with_parents(dir, 0700) == 0;
    g_free(dir);
    if (!dir_ok) return false;
    const std::string app_path = settings_store_get_launch_path();
    if (app_path.empty()) return false;
    const std::string content =
        "[Desktop Entry]\nType=Application\nName=mywhisper\nExec=\"" + app_path + "\"" +
        "\nX-GNOME-Autostart-enabled=true\nX-GNOME-Autostart-Delay=10\nTerminal=false\n";
    GError* write_error = nullptr;
    const gboolean ok = g_file_set_contents(path.c_str(), content.c_str(), -1, &write_error);
    if (!ok) g_clear_error(&write_error);
    return ok == TRUE;
}

// Serializes general settings to their GLib key file.
static bool settings_store_save_app_settings(AppState* app, SettingsState settings) {
    const std::string path = settings_store_get_settings_store_path();
    if (path.empty()) return false;
    g_autofree char* dir = g_path_get_dirname(path.c_str());
    if (g_mkdir_with_parents(dir, 0700) != 0) return false;
    g_autoptr(GKeyFile) key_file = g_key_file_new();
    g_key_file_set_string(key_file, "settings", "openai_api_key", settings.openai_api_key.c_str());
    g_key_file_set_string(key_file, "settings", "trigger_modifier", settings.trigger_modifier.c_str());
    g_key_file_set_integer(key_file, "settings", "trigger_press_window_ms", settings.trigger_press_window_ms);
    g_key_file_set_integer(key_file, "settings", "additional_trigger_code", settings.additional_trigger_code);
    g_key_file_set_integer(key_file, "settings", "additional_trigger_modifiers", settings.additional_trigger_modifiers);
    g_key_file_set_string(key_file, "settings", "additional_trigger_label", settings.additional_trigger_label.c_str());
    gsize size = 0;
    g_autofree char* data = g_key_file_to_data(key_file, &size, nullptr);
    if (!data || !g_file_set_contents_full(path.c_str(), data, size, G_FILE_SET_CONTENTS_CONSISTENT, 0600, nullptr))
        return false;
    app->settings = std::move(settings);
    return true;
}

// Loads and normalizes general settings from their GLib key file.
static void settings_store_load_app_settings(AppState* app) {
    if (!app) return;
    app->settings.openai_api_key.clear();
    app->settings.trigger_modifier = "ctrl";
    app->settings.trigger_press_window_ms = 500;
    const std::string path = settings_store_get_settings_store_path();
    if (path.empty() || !g_file_test(path.c_str(), G_FILE_TEST_EXISTS)) return;
    // Restrict settings created by older releases without following a symlink.
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    struct stat info{};
    bool private_file = fd >= 0 && fstat(fd, &info) == 0 && S_ISREG(info.st_mode) &&
        ((info.st_mode & 0777) == 0600 || fchmod(fd, 0600) == 0);
    g_autoptr(GMappedFile) file = private_file ? g_mapped_file_new_from_fd(fd, FALSE, nullptr) : nullptr;
    if (fd >= 0) close(fd);
    if (!file) { g_printerr("Cannot securely read settings file\n"); return; }
    GKeyFile* key_file = g_key_file_new();
    g_autoptr(GBytes) contents = g_mapped_file_get_bytes(file);
    if (!g_key_file_load_from_bytes(key_file, contents, G_KEY_FILE_NONE, nullptr)) {
        g_key_file_free(key_file);
        return;
    }
    GError* key_error = nullptr;
    gchar* key_raw = g_key_file_get_string(key_file, "settings", "openai_api_key", &key_error);
    if (!key_error && key_raw) app->settings.openai_api_key = settings_store_trim_text(key_raw);
    g_clear_error(&key_error);
    g_free(key_raw);
    GError* modifier_error = nullptr;
    gchar* modifier_raw = g_key_file_get_string(key_file, "settings", "trigger_modifier", &modifier_error);
    if (!modifier_error && modifier_raw) app->settings.trigger_modifier = settings_store_normalize_trigger_modifier(modifier_raw);
    g_clear_error(&modifier_error);
    g_free(modifier_raw);
    GError* window_error = nullptr;
    const gint window_ms = g_key_file_get_integer(key_file, "settings", "trigger_press_window_ms", &window_error);
    if (!window_error) app->settings.trigger_press_window_ms = settings_store_normalize_trigger_window_ms(window_ms);
    g_clear_error(&window_error);
    int code = g_key_file_get_integer(key_file, "settings", "additional_trigger_code", nullptr);
    app->settings.additional_trigger_code = code >= 8 && code <= 255 ? code : 0;
    app->settings.additional_trigger_modifiers = g_key_file_get_integer(key_file, "settings", "additional_trigger_modifiers", nullptr)
        & (GDK_SHIFT_MASK | GDK_CONTROL_MASK | GDK_MOD1_MASK | GDK_MOD4_MASK);
    gchar* label = g_key_file_get_string(key_file, "settings", "additional_trigger_label", nullptr);
    app->settings.additional_trigger_label = label ? label : "";
    g_free(label);
    g_key_file_free(key_file);
}

// Serializes all custom prompts and their active selection.
static void settings_store_save_custom_prompts(const AppState* app) {
    if (!app) return;
    const std::string path = settings_store_get_custom_prompts_store_path();
    if (path.empty()) return;
    gchar* dir = g_path_get_dirname(path.c_str());
    if (!dir) return;
    const int mk_ok = g_mkdir_with_parents(dir, 0700);
    g_free(dir);
    if (mk_ok != 0) return;
    GKeyFile* key_file = g_key_file_new();
    g_key_file_set_integer(key_file, "prompts", "count", static_cast<gint>(app->settings.custom_prompts.size()));
    g_key_file_set_integer(key_file, "prompts", "active_index", app->settings.active_prompt_index);
    for (size_t i = 0; i < app->settings.custom_prompts.size(); ++i) {
        gchar* title_key = g_strdup_printf("title_%zu", i);
        gchar* text_key = g_strdup_printf("text_%zu", i);
        g_key_file_set_string(key_file, "prompts", title_key, app->settings.custom_prompts[i].title.c_str());
        g_key_file_set_string(key_file, "prompts", text_key, app->settings.custom_prompts[i].text.c_str());
        g_free(title_key);
        g_free(text_key);
    }
    gsize data_size = 0;
    GError* serialize_error = nullptr;
    gchar* data = g_key_file_to_data(key_file, &data_size, &serialize_error);
    if (!data) {
        g_clear_error(&serialize_error);
        g_key_file_free(key_file);
        return;
    }
    GError* write_error = nullptr;
    const gboolean write_ok = g_file_set_contents(path.c_str(), data, data_size, &write_error);
    if (!write_ok) g_clear_error(&write_error);
    g_free(data);
    g_key_file_free(key_file);
}

// Restores custom prompts while skipping invalid stored entries.
static void settings_store_load_custom_prompts(AppState* app) {
    if (!app) return;
    app->settings.custom_prompts.clear();
    app->settings.active_prompt_index = -1;
    const std::string path = settings_store_get_custom_prompts_store_path();
    if (path.empty() || !g_file_test(path.c_str(), G_FILE_TEST_EXISTS)) return;
    GError* load_error = nullptr;
    GKeyFile* key_file = g_key_file_new();
    const gboolean ok = g_key_file_load_from_file(key_file, path.c_str(), G_KEY_FILE_NONE, &load_error);
    if (!ok) {
        g_clear_error(&load_error);
        g_key_file_free(key_file);
        return;
    }
    GError* count_error = nullptr;
    const gint count = g_key_file_get_integer(key_file, "prompts", "count", &count_error);
    if (count_error) {
        g_clear_error(&count_error);
    } else if (count > 0) {
        for (gint i = 0; i < count; ++i) {
            gchar* title_key = g_strdup_printf("title_%d", i);
            gchar* text_key = g_strdup_printf("text_%d", i);
            GError* title_error = nullptr;
            GError* text_error = nullptr;
            gchar* title_raw = g_key_file_get_string(key_file, "prompts", title_key, &title_error);
            gchar* text_raw = g_key_file_get_string(key_file, "prompts", text_key, &text_error);
            if (!title_error && !text_error && title_raw && text_raw) {
                const std::string title = settings_store_trim_text(title_raw);
                const std::string text = settings_store_trim_text(text_raw);
                if (!title.empty() && !text.empty()) app->settings.custom_prompts.push_back({title, text});
            }
            g_clear_error(&title_error);
            g_clear_error(&text_error);
            g_free(title_raw);
            g_free(text_raw);
            g_free(title_key);
            g_free(text_key);
        }
    }
    GError* active_error = nullptr;
    const gint active = g_key_file_get_integer(key_file, "prompts", "active_index", &active_error);
    if (active_error) {
        g_clear_error(&active_error);
    } else {
        app->settings.active_prompt_index = active;
    }
    if (app->settings.active_prompt_index < 0 || static_cast<size_t>(app->settings.active_prompt_index) >= app->settings.custom_prompts.size()) {
        app->settings.active_prompt_index = -1;
    }
    g_key_file_free(key_file);
}

// Loads every persisted settings domain into one application state.
void settings_store_load_persisted_state(AppState* app) {
    settings_store_load_app_settings(app);
    settings_store_load_custom_prompts(app);
}

// Installs the callback notified after prompt persistence changes.
void settings_store_set_prompt_change_hook(void (*hook)(AppState*)) {
    kStorePromptChangeHook = hook;
}

// Persists prompts and refreshes dependent UI through the installed hook.
static void settings_store_notify_prompts_changed(AppState* app) {
    settings_store_save_custom_prompts(app);
    if (kStorePromptChangeHook) kStorePromptChangeHook(app);
}

// Trims and validates the two required fields of a custom prompt.
static bool settings_store_parse_custom_prompt(const char* title, const char* text, std::string* clean_title, std::string* clean_text) {
    if (!title || !text || !clean_title || !clean_text) return false;
    *clean_title = settings_store_trim_text(title);
    *clean_text = settings_store_trim_text(text);
    return !clean_title->empty() && !clean_text->empty();
}

// Returns the current number of custom prompts.
size_t settings_store_get_custom_prompt_count(const AppState* app) {
    return app ? app->settings.custom_prompts.size() : 0;
}

// Returns one prompt title without transferring string ownership.
const char* settings_store_get_custom_prompt_title(const AppState* app, size_t index) {
    return (!app || index >= app->settings.custom_prompts.size()) ? nullptr : app->settings.custom_prompts[index].title.c_str();
}

// Returns one prompt body without transferring string ownership.
const char* settings_store_get_custom_prompt_text(const AppState* app, size_t index) {
    return (!app || index >= app->settings.custom_prompts.size()) ? nullptr : app->settings.custom_prompts[index].text.c_str();
}

// Selects a prompt index and persists the changed selection.
bool settings_store_set_active_prompt(AppState* app, int index) {
    if (!app || index < -1 || (index >= 0 && static_cast<size_t>(index) >= app->settings.custom_prompts.size())) return false;
    if (index == app->settings.active_prompt_index) return true;
    app->settings.active_prompt_index = index;
    settings_store_notify_prompts_changed(app);
    return true;
}

// Validates, appends, and persists a new custom prompt.
bool settings_store_add_custom_prompt(AppState* app, const char* title, const char* text) {
    if (!app) return false;
    std::string clean_title;
    std::string clean_text;
    if (!settings_store_parse_custom_prompt(title, text, &clean_title, &clean_text)) return false;
    app->settings.custom_prompts.push_back({clean_title, clean_text});
    settings_store_notify_prompts_changed(app);
    return true;
}

// Validates, replaces, and persists an existing custom prompt.
bool settings_store_update_custom_prompt(AppState* app, size_t index, const char* title, const char* text) {
    if (!app || index >= app->settings.custom_prompts.size()) return false;
    std::string clean_title;
    std::string clean_text;
    if (!settings_store_parse_custom_prompt(title, text, &clean_title, &clean_text)) return false;
    app->settings.custom_prompts[index].title = clean_title;
    app->settings.custom_prompts[index].text = clean_text;
    settings_store_notify_prompts_changed(app);
    return true;
}

// Removes a prompt and keeps the active index consistent.
bool settings_store_remove_custom_prompt(AppState* app, size_t index) {
    if (!app || index >= app->settings.custom_prompts.size()) return false;
    app->settings.custom_prompts.erase(app->settings.custom_prompts.begin() + static_cast<std::vector<CustomPrompt>::difference_type>(index));
    if (app->settings.custom_prompts.empty() || app->settings.active_prompt_index == static_cast<int>(index)) {
        app->settings.active_prompt_index = -1;
    } else if (app->settings.active_prompt_index > static_cast<int>(index)) {
        app->settings.active_prompt_index -= 1;
    }
    settings_store_notify_prompts_changed(app);
    return true;
}

// Returns the in-memory OpenAI API key.
const char* settings_store_get_openai_api_key(const AppState* app) {
    return app ? app->settings.openai_api_key.c_str() : nullptr;
}

// Normalizes and persists a changed OpenAI API key.
bool settings_store_set_openai_api_key(AppState* app, const char* api_key) {
    if (!app || !api_key) return false;
    const std::string clean_key = settings_store_trim_text(api_key);
    if (clean_key == app->settings.openai_api_key) return true;
    auto settings = app->settings;
    settings.openai_api_key = clean_key;
    return settings_store_save_app_settings(app, std::move(settings));
}

// Returns the configured trigger modifier or its default.
const char* settings_store_get_trigger_modifier(const AppState* app) {
    return app ? app->settings.trigger_modifier.c_str() : "ctrl";
}

// Normalizes and persists a changed trigger modifier.
bool settings_store_set_trigger_modifier(AppState* app, const char* modifier) {
    if (!app) return false;
    const std::string clean = settings_store_normalize_trigger_modifier(modifier);
    if (clean == app->settings.trigger_modifier) return true;
    auto settings = app->settings;
    settings.trigger_modifier = clean;
    return settings_store_save_app_settings(app, std::move(settings));
}

// Saves an optional physical key independently of the double-modifier trigger.
void settings_store_set_additional_trigger(AppState* app, int code, const char* label, unsigned modifiers) {
    auto settings = app->settings;
    settings.additional_trigger_code = code >= 8 && code <= 255 ? code : 0;
    settings.additional_trigger_label = label ? label : "";
    settings.additional_trigger_modifiers = code ? modifiers & (GDK_SHIFT_MASK | GDK_CONTROL_MASK | GDK_MOD1_MASK | GDK_MOD4_MASK) : 0;
    if (!settings_store_save_app_settings(app, std::move(settings))) g_printerr("Failed to save additional trigger\n");
}

// Returns the configured double-press window or its default.
int settings_store_get_trigger_press_window_ms(const AppState* app) {
    return app ? app->settings.trigger_press_window_ms : 500;
}

// Clamps and persists a changed double-press window.
bool settings_store_set_trigger_press_window_ms(AppState* app, int window_ms) {
    if (!app) return false;
    const int clean = settings_store_normalize_trigger_window_ms(window_ms);
    if (clean == app->settings.trigger_press_window_ms) return true;
    auto settings = app->settings;
    settings.trigger_press_window_ms = clean;
    return settings_store_save_app_settings(app, std::move(settings));
}
