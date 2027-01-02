#include "appd.h"
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <cstdlib>
#include <cstdio>
extern "C" Instance *appd_instance(Manager *, App *) { return nullptr; }
extern "C" void appd_emit(Manager *, const char *, GVariant *) {}
extern "C" const char *appd_activity(Instance *) { return ""; }
extern "C" void appd_services_event(Manager *, const char *, App *, Instance *) {}
extern "C" void appd_defaults_refresh(Manager *) {}
static void check(bool okay, const char *message)
{ if (!okay) { std::fprintf(stderr, "%s\n", message); std::exit(1); } }
int main()
{
    Manager manager{};
    appd_registry_scan(&manager);
    check(g_hash_table_size(manager.apps) == 5, "only the five valid applications with a desktop entry may be discovered");
    auto *quiet = static_cast<App *>(g_hash_table_lookup(manager.apps, "org.example.quiet"));
    check(quiet && quiet->windowless, "a system application may run without a window");
    auto *news = static_cast<App *>(g_hash_table_lookup(manager.apps, "org.example.news"));
    check(news && news->background_refresh && !quiet->background_refresh, "only an application that asks for it refreshes in the background");
    check(!g_hash_table_contains(manager.apps, "org.example.badnews"), "backgroundRefresh is true or false");
    check(!g_hash_table_contains(manager.apps, "org.example.hidden"), "an installed package must not run without a window");
    check(!static_cast<App *>(g_hash_table_lookup(manager.apps, "org.example.user"))->windowless, "applications have windows by default");
    check(g_hash_table_contains(manager.apps,"org.example.system"), "System application root must be scanned");
    check(g_hash_table_contains(manager.apps,"org.example.user"), "user application root must be scanned");
    auto *duplicate = static_cast<App *>(g_hash_table_lookup(manager.apps, "org.example.duplicate"));
    check(duplicate && !g_strcmp0(duplicate->bundle, "/System/Applications/org.example.duplicate"), "the system application wins over an installed one with its ID");
    check(!g_hash_table_contains(manager.apps,"org.example.noentry"), "an application needs a desktop entry");
    check(!g_hash_table_contains(manager.apps,"com.openwave.shell"), "compositor must not be advertised");
    QFile shell("/System/Applications/com.openwave.shell/manifest.json");
    check(shell.open(QIODevice::ReadOnly), "read shell fixture");
    auto object=QJsonDocument::fromJson(shell.readAll()).object(); shell.close(); object.remove("role");
    check(shell.open(QIODevice::WriteOnly|QIODevice::Truncate), "update shell fixture");
    shell.write(QJsonDocument(object).toJson()); shell.close();
    check(!appd_read_bundle("/System/Applications/com.openwave.shell"), "omitting the role must not expose the compositor");
    g_hash_table_unref(manager.apps);
    std::puts("PASS production manifest validation and discovery: both roots, desktop entries, invalid manifests, duplicate ID, compositor role omitted, windowless system apps only");
}
