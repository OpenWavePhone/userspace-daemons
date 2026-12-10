#include "PermissionService.h"
#include <QCoreApplication>
#include <csignal>
#include <filesystem>
#include <system_error>
#include <unistd.h>
#include <glib-unix.h>

namespace {
// Persistent data of a native system service lives on the userdata image.
constexpr const char *StateDirectory = "/Data/System/Services/com.openwave.permissiond";
// Where earlier releases kept it. Only ever read; never removed or rewritten.
constexpr const char *LegacyDirectory = "/var/lib/openwave/permissions";

// Copies the policy file of an earlier release once. A policy store that
// already exists in the new location always wins, so the step can be repeated
// after every start or upgrade without overwriting newer decisions.
void migrateLegacyState()
{
    namespace fs = std::filesystem;
    std::error_code error;
    const fs::path legacy = fs::path(LegacyDirectory) / "policies.json";
    const fs::path current = fs::path(StateDirectory) / "policies.json";
    if (!fs::is_regular_file(legacy, error) || fs::exists(current, error)) return;
    const fs::path temporary = fs::path(StateDirectory) / ".policies.json.migrating";
    fs::copy_file(legacy, temporary, fs::copy_options::overwrite_existing, error);
    if (error) { g_printerr("permissiond: cannot copy the earlier policy store: %s\n", error.message().c_str()); return; }
    fs::permissions(temporary, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, error);
    fs::rename(temporary, current, error);
    if (error) { fs::remove(temporary, error); g_printerr("permissiond: cannot install the migrated policy store\n"); return; }
    g_print("permissiond: migrated the earlier policy store\n");
}
}
int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    if (argc != 1 || geteuid()) return 2;
    std::error_code directoryError;
    std::filesystem::create_directories(StateDirectory, directoryError);
    migrateLegacyState();
    PermissionService service(StateDirectory);
    GError *error = nullptr;
    if (!service.start(&error)) {
        g_printerr("permissiond: %s\n", error ? error->message : "initialization failed"); g_clear_error(&error); return 1;
    }
    GMainLoop *loop = g_main_loop_new(nullptr, FALSE);
    g_unix_signal_add(SIGTERM, [](gpointer data) -> gboolean { g_main_loop_quit(static_cast<GMainLoop *>(data)); return G_SOURCE_REMOVE; }, loop);
    g_unix_signal_add(SIGINT, [](gpointer data) -> gboolean { g_main_loop_quit(static_cast<GMainLoop *>(data)); return G_SOURCE_REMOVE; }, loop);
    g_print("permissiond: ready\n"); g_main_loop_run(loop); g_main_loop_unref(loop); return 0;
}
