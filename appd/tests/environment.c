/* environment.c: what trusted and confined applications find in their environment */
#include "../process.c"

gboolean appd_trusted_app(App *app) { return !strcmp(app->id, "com.openwave.settings"); }
const char *appd_engine_bundle(App *app) { (void)app; return NULL; }
int main(void)
{
    Manager manager = {.runtime = "/run/user/1000", .home = "/Data/Users/ocean", .user = "ocean", .uid = 1000};
    App app = {.id = "com.openwave.settings", .bundle = "/System/Applications/com.openwave.settings"};
    Instance instance = {.runtime = "/run/user/1000", .data = "/Data/Users/ocean/.DataLocation/Applications/com.openwave.settings"};
    g_setenv("LD_PRELOAD", "/untrusted.so", TRUE);
    char **env = environment(&manager, &app, &instance);
    g_assert_cmpstr(g_environ_getenv(env, "WAYLAND_DISPLAY"), ==, "/run/user/1000/wayland-0");
    g_assert_cmpstr(g_environ_getenv(env, "DBUS_SESSION_BUS_ADDRESS"), ==, "unix:path=/run/user/1000/bus");
    g_assert_null(g_environ_getenv(env, "LD_PRELOAD"));
    g_strfreev(env);
    manager.runtime = "/run/qa-session";
    env = environment(&manager, &app, &instance);
    g_assert_cmpstr(g_environ_getenv(env, "WAYLAND_DISPLAY"), ==, "/run/qa-session/wayland-0");
    g_assert_cmpstr(g_environ_getenv(env, "XDG_SESSION_TYPE"), ==, "wayland");
    g_assert_cmpstr(g_environ_getenv(env, "GDK_BACKEND"), ==, "wayland");
    g_assert_cmpstr(g_environ_getenv(env, "SDL_VIDEODRIVER"), ==, "wayland");
    g_strfreev(env);
    g_setenv("OPENWAVE_WAYLAND_SOCKET", "wayland-7", TRUE);
    env = environment(&manager, &app, &instance);
    g_assert_cmpstr(g_environ_getenv(env, "WAYLAND_DISPLAY"), ==, "/run/qa-session/wayland-7");
    g_strfreev(env);
    g_setenv("OPENWAVE_WAYLAND_SOCKET", "../escape", TRUE);
    env = environment(&manager, &app, &instance);
    g_assert_cmpstr(g_environ_getenv(env, "WAYLAND_DISPLAY"), ==, "/run/qa-session/wayland-0");
    g_strfreev(env);
    g_unsetenv("OPENWAVE_WAYLAND_SOCKET");
    app.id = "org.openwave.qa.fixture";
    instance.runtime = "/run/openwave/apps/fixture";
    instance.data = "/Data/Users/ocean/.DataLocation/Applications/org.openwave.qa.fixture";
    env = environment(&manager, &app, &instance);
    g_assert_cmpstr(g_environ_getenv(env, "WAYLAND_DISPLAY"), ==, "/run/openwave/wayland-0");
    g_assert_cmpstr(g_environ_getenv(env, "DBUS_SESSION_BUS_ADDRESS"), ==, "unix:path=/run/openwave/session-bus");
    g_assert_cmpstr(g_environ_getenv(env, "HOME"), ==, instance.data);
    g_assert_cmpstr(g_environ_getenv(env, "XDG_RUNTIME_DIR"), ==, instance.runtime);
    g_assert_null(g_environ_getenv(env, "LD_PRELOAD"));
    g_strfreev(env);
    return 0;
}
