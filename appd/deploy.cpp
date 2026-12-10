#include <cstdlib>
#include "appd.h"
#include <OpenWave/OpenWaveXml.h>
#include <OpenWave/OpenWaveIdentity.h>
#include <gio/gunixfdlist.h>
#include <glib-unix.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
constexpr auto interface = "org.openwave.AppDeploy1";
constexpr auto helper = "/System/Services/com.openwave.appdeploy/bin/appdeploy-helper";
constexpr auto cli = "/usr/bin/appdeploy";
constexpr gint64 timeoutMs = 60LL * 60 * 1000;
constexpr std::size_t maxLines = 4000, maxLine = 4096;
constexpr int maxFiles = 16;
constexpr guint confirmationTimeoutMs = 180000, unsignedDelayMs = 3000;

struct Verb { const char *name; bool mutating; int minimumOperands; int maximumOperands; };
const Verb verbs[] = {
    {"install-android", true, 1, 1}, {"install-system", true, 1, 1}, {"remove-system", true, 1, 1}, {"install", true, 1, maxFiles}, {"remove", true, 1, 32}, {"reconcile", true, 0, 0},
    {"info", false, 1, 1}, {"list", false, 0, 0}, {"verify", false, 1, 1},
};

struct Job {
    Manager *manager = nullptr;
    GDBusMethodInvocation *call = nullptr;
    std::string sender, client;
    bool purge = false;
    GPid pid = 0;
    int out = -1, in = -1;
    guint reader = 0, watch = 0, timeout = 0, poll = 0;
    std::string pending;
    std::vector<std::string> lines;
    bool exited = false;
    int status = 1;
    bool eof = false;
    bool asking = false;
    std::string promptOwner, promptId;
    std::string progressId, progressTitle, progressMessage, progressDone, progressStatus;
    double progressFraction = -2;
    bool polling = false;
    int promptTimeouts = 0;
    bool plain = false;
    std::string removeId;
    std::string traceId, traceOperation, traceApp;
    gint64 traceStarted = 0;
    int refs = 0;
    bool closed = false;
};
Job *current = nullptr;

void startTrace(Job *job, const std::string &operation, const std::string &app)
{
    char *id = g_uuid_string_random();
    job->traceId = id;
    g_free(id);
    job->traceOperation = operation;
    job->traceApp = app;
    job->traceStarted = g_get_monotonic_time();
    appd_trace(1, "app.package.start", job->traceId.c_str(), app.c_str(), operation.c_str(), "started", 0, 0,
        "Package transaction started");
}

void release(Job *job)
{
    if (--job->refs == 0 && job->closed) delete job;
}

void failure(GDBusMethodInvocation *call, const char *message)
{
    g_warning("appd: appdeploy request rejected: %s", message);
    g_dbus_method_invocation_return_dbus_error(call, "org.openwave.Applications.Error", message);
}

bool validOperand(const std::string &value)
{
    if (value.empty() || value.size() > 512 || value[0] == '-') return false;
    for (unsigned char c : value)
        if (c < 0x21 || c > 0x7e || c == '`' || c == '$' || c == '\\' || c == '"' || c == '\'' || c == ';' || c == '|' || c == '&') return false;
    return true;
}

std::string display(const std::string &value, std::size_t limit)
{
    char *valid = g_utf8_make_valid(value.c_str(), -1);
    std::string out;
    std::size_t characters = 0;
    for (const char *p = valid; *p; p = g_utf8_next_char(p)) {
        const gunichar c = g_utf8_get_char(p);
        if (c < 0x20 || c == 0x7f || (c >= 0x80 && c < 0xa0) || (c >= 0x200b && c <= 0x200f)
            || (c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069) || c == 0xfeff) continue;
        if (characters++ >= limit) { out += "…"; break; }
        char buffer[8];
        out.append(buffer, std::size_t(g_unichar_to_utf8(c, buffer)));
    }
    g_free(valid);
    return out;
}

std::vector<std::string> splitOn(const std::string &line, char separator)
{
    std::vector<std::string> fields;
    std::size_t begin = 0;
    for (;;) {
        const auto end = line.find(separator, begin);
        fields.push_back(line.substr(begin, end == std::string::npos ? end : end - begin));
        if (end == std::string::npos) return fields;
        begin = end + 1;
    }
}

void emitLine(Job *job, const std::string &line);

void note(Job *job, const char *kind, const std::string &text)
{
    emitLine(job, std::string(kind) + "\t" + text);
}

GDBusConnection *sessionBus(Manager *manager)
{
    static GDBusConnection *connection = nullptr;
    if (connection && !g_dbus_connection_is_closed(connection)) return connection;
    if (connection) { g_object_unref(connection); connection = nullptr; }
    char *address = g_strdup_printf("unix:path=%s/bus", manager->runtime);
    GError *error = nullptr;
    connection = g_dbus_connection_new_for_address_sync(address, GDBusConnectionFlags(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT
        | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION), nullptr, nullptr, &error);
    g_free(address);
    if (!connection) { g_warning("appd: no session bus for the confirmation: %s", error ? error->message : "unknown"); g_clear_error(&error); }
    return connection;
}

void answer(Job *job, bool yes, const std::string &why)
{
    if (!job->asking) return;
    job->asking = false;
    if (job->poll) { g_source_remove(job->poll); job->poll = 0; }
    if (!yes && !why.empty()) note(job, "E", why);
    if (job->in >= 0) {
        const char *reply = yes ? "Y\n" : "N\n";
        if (write(job->in, reply, 2) < 0) g_warning("appd: cannot answer the appdeploy helper: %s", strerror(errno));
    }
}

void closePrompt(Job *job, bool finished)
{
    if (job->promptId.empty()) return;
    if (GDBusConnection *bus = sessionBus(job->manager))
        g_dbus_connection_call(bus, job->promptOwner.c_str(), "/org/openwave/Prompt", "org.openwave.Prompt1",
                               finished ? "Acknowledge" : "Cancel", g_variant_new("(s)", job->promptId.c_str()), nullptr,
                               G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr, nullptr);
    job->promptId.clear();
}

gboolean pollPrompt(gpointer data);
void startProgress(Job *job);
void updateProgress(Job *job, double fraction, const std::string &status);

void promptResult(GObject *source, GAsyncResult *result, gpointer data)
{
    auto *job = static_cast<Job *>(data);
    GError *error = nullptr;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    job->polling = false;
    if (job->closed || current != job || !job->asking) {
        if (reply) g_variant_unref(reply);
        g_clear_error(&error);
        release(job);
        return;
    }
    if (!reply) {
        // The prompt service can be busy for a few seconds while it draws the window on a slow
        // machine; one late reply is not a lost prompt, and the next poll asks again.
        if (error && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT) && ++job->promptTimeouts < 8) {
            g_warning("appd: the confirmation prompt did not answer in time (%d of 8)", job->promptTimeouts);
            g_clear_error(&error);
            release(job);
            return;
        }
        g_warning("appd: the confirmation prompt failed: %s", error ? error->message : "unknown");
        g_clear_error(&error);
        job->promptId.clear();
        answer(job, false, "the confirmation prompt was lost");
        release(job);
        return;
    }
    job->promptTimeouts = 0;
    gboolean finished; const char *state, *text;
    g_variant_get(reply, "(b&s&s)", &finished, &state, &text);
    if (finished) {
        const bool accepted = !strcmp(state, "accepted");
        const std::string why = accepted ? "" : !strcmp(state, "cancelled") ? "cancelled by the person"
            : !strcmp(state, "timed_out") ? "nobody answered the confirmation in time" : std::string("the confirmation ended: ") + state;
        closePrompt(job, true);
        answer(job, accepted, why);
        if (accepted) {
            updateProgress(job, -1, job->progressDone == "Removed" ? "Removing…" : "Installing…");
            startProgress(job);
        }
    }
    g_variant_unref(reply);
    release(job);
}

gboolean pollPrompt(gpointer data)
{
    auto *job = static_cast<Job *>(data);
    if (current != job || !job->asking || job->promptId.empty()) { job->poll = 0; return G_SOURCE_REMOVE; }
    GDBusConnection *bus = sessionBus(job->manager);
    if (!bus) { job->poll = 0; answer(job, false, "the OpenWave session is gone"); return G_SOURCE_REMOVE; }
    if (!job->polling) {
        job->polling = true;
        ++job->refs;
        g_dbus_connection_call(bus, job->promptOwner.c_str(), "/org/openwave/Prompt", "org.openwave.Prompt1", "GetResult",
                               g_variant_new("(s)", job->promptId.c_str()), G_VARIANT_TYPE("(bss)"), G_DBUS_CALL_FLAGS_NONE, 2000,
                               nullptr, promptResult, job);
    }
    return G_SOURCE_CONTINUE;
}

void promptStarted(GObject *source, GAsyncResult *result, gpointer data)
{
    auto *job = static_cast<Job *>(data);
    GError *error = nullptr;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (job->closed || current != job || !job->asking) {
        if (reply) {
            const char *id; g_variant_get(reply, "(&s)", &id);
            g_dbus_connection_call(G_DBUS_CONNECTION(source), job->promptOwner.c_str(), "/org/openwave/Prompt", "org.openwave.Prompt1",
                                   "Cancel", g_variant_new("(s)", id), nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr, nullptr);
            g_variant_unref(reply);
        }
        g_clear_error(&error);
        release(job);
        return;
    }
    if (!reply) {
        const std::string detail = error ? error->message : "unknown";
        g_clear_error(&error);
        answer(job, false, "no OpenWave session could be asked to confirm (" + detail + "); an administrator can pass --yes");
        release(job);
        return;
    }
    const char *id; g_variant_get(reply, "(&s)", &id);
    job->promptId = id;
    g_variant_unref(reply);
    job->poll = g_timeout_add(400, pollPrompt, job);
    release(job);
}

void askPerson(Job *job, const std::string &line)
{
    const auto f = splitOn(line, '\t');
    if (f.size() < 10 || job->asking) { if (job->in >= 0) { job->asking = true; answer(job, false, "the helper asked an invalid question"); } return; }
    const std::string action = f[1];
    const bool remove = action == "remove", update = action == "update", firstUse = f[7] == "publisher", untrusted = f[7] == "untrusted" || firstUse;
    const std::string name = display(f[2], 64), version = display(f[3], 40), previous = display(f[4], 40), package = display(f[5], 96);
    job->traceApp = package;
    std::string title = std::string("Are you sure you want to ") + (remove ? "remove " : update ? "update " : "install ") + name + "?";
    job->progressTitle = std::string(remove ? "Removing " : update ? "Updating " : "Installing ") + name;
    job->progressDone = remove ? "Removed" : update ? "Updated" : "Installed";
    job->progressMessage = remove ? "You can keep using OpenWave while it is removed."
        : "You can keep using OpenWave. " + name + " appears in your apps when it is ready.";
    std::string message;
    if (update && !previous.empty()) message += "Version " + previous + " will be replaced by version " + version + ".\n";
    else if (!version.empty()) message += "Version " + version + "\n";
    if (!package.empty() && package != name) message += "Package: " + package + "\n";
    if (f[6] == "system") message += "This is a system package.\n";
    if (remove) message += job->purge ? "Its data will also be deleted.\n" : "Its data is kept.\n";
    else if (!f[9].empty()) {
        std::string permissions;
        std::size_t count = 0;
        for (const auto &item : splitOn(f[9], ',')) { if (count++ >= 12) { permissions += ", …"; break; } permissions += (permissions.empty() ? "" : ", ") + display(item, 48); }
        message += "It asks for: " + permissions + ".\n";
    }
    if (firstUse && !remove)
        message += "\nWarning: this is the " + display(f[8], 160) + ". "
                   "Install it only if you got it from a source you trust; later versions signed with the same key will not ask again.";
    else if (untrusted && !remove)
        message += "\nWarning: this package is not from a trusted publisher (" + display(f[8], 120) + "). "
                   "Install it only if you got it from a source you trust.";
    if (message.size() > 1900) message.resize(1900);

    GDBusConnection *bus = sessionBus(job->manager);
    char *owner = bus ? openwave_session_service_owner(bus, "org.openwave.Prompt", "/run/openwave/promptd.pid", nullptr) : nullptr;
    job->asking = true;
    if (!owner) {
        answer(job, false, "no OpenWave session could be asked to confirm; an administrator can pass --yes");
        return;
    }
    job->promptOwner = owner;
    g_free(owner);
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&options, "{sv}", "title", g_variant_new_string(title.c_str()));
    g_variant_builder_add(&options, "{sv}", "message", g_variant_new_string(message.c_str()));
    g_variant_builder_add(&options, "{sv}", "acceptLabel", g_variant_new_string(remove ? "Remove" : update ? "Update" : "Install"));
    g_variant_builder_add(&options, "{sv}", "cancelLabel", g_variant_new_string("Cancel"));
    g_variant_builder_add(&options, "{sv}", "timeoutMs", g_variant_new_uint32(confirmationTimeoutMs));
    if (untrusted && !remove) g_variant_builder_add(&options, "{sv}", "acceptDelayMs", g_variant_new_uint32(unsignedDelayMs));
    note(job, "P", "ask\t0\t0\tWaiting for you to confirm " + name + " in the OpenWave session");
    ++job->refs;
    g_dbus_connection_call(bus, job->promptOwner.c_str(), "/org/openwave/Prompt", "org.openwave.Prompt1", "Request",
                           g_variant_new("(s@a{sv})", "confirmation", g_variant_builder_end(&options)), G_VARIANT_TYPE("(s)"),
                           G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, promptStarted, job);
}

struct ProgressClose { std::string owner, id; GDBusConnection *bus; };

gboolean closeProgress(gpointer data)
{
    auto *close = static_cast<ProgressClose *>(data);
    g_dbus_connection_call(close->bus, close->owner.c_str(), "/org/openwave/Prompt", "org.openwave.Prompt1", "Cancel",
                           g_variant_new("(s)", close->id.c_str()), nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr, nullptr);
    g_dbus_connection_call(close->bus, close->owner.c_str(), "/org/openwave/Prompt", "org.openwave.Prompt1", "Acknowledge",
                           g_variant_new("(s)", close->id.c_str()), nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr, nullptr);
    g_object_unref(close->bus);
    delete close;
    return G_SOURCE_REMOVE;
}

void sendProgress(GDBusConnection *bus, const std::string &owner, const std::string &id, double fraction, const std::string &status)
{
    g_dbus_connection_call(bus, owner.c_str(), "/org/openwave/Prompt", "org.openwave.Prompt1", "Update",
                           g_variant_new("(sds)", id.c_str(), fraction, status.substr(0, 200).c_str()), nullptr,
                           G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr, nullptr);
}

void updateProgress(Job *job, double fraction, const std::string &status)
{
    if (fraction == job->progressFraction && status == job->progressStatus) return;
    job->progressFraction = fraction; job->progressStatus = status;
    if (job->progressId.empty()) return;
    if (GDBusConnection *bus = sessionBus(job->manager)) sendProgress(bus, job->promptOwner, job->progressId, fraction, status);
}

std::string finalStatus(Job *job, bool ok)
{
    if (ok) return job->progressDone;
    for (const auto &line : job->lines)
        if (line.rfind("E\t", 0) == 0) return display(line.substr(2), 160);
    return "Could not finish";
}

void endProgress(Job *job, bool ok)
{
    if (job->progressId.empty()) return;
    updateProgress(job, ok ? 1.0 : -1.0, finalStatus(job, ok));
    GDBusConnection *bus = sessionBus(job->manager);
    if (bus) g_timeout_add(ok ? 1500 : 4000, closeProgress, new ProgressClose{job->promptOwner, job->progressId, G_DBUS_CONNECTION(g_object_ref(bus))});
    job->progressId.clear();
}

void progressStarted(GObject *source, GAsyncResult *result, gpointer data)
{
    auto *job = static_cast<Job *>(data);
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, nullptr);
    if (reply) {
        const char *id; g_variant_get(reply, "(&s)", &id);
        if (job->closed) {
            const bool ok = job->status == 0;
            sendProgress(G_DBUS_CONNECTION(source), job->promptOwner, id, ok ? 1.0 : -1.0, finalStatus(job, ok));
            g_timeout_add(ok ? 1500 : 4000, closeProgress, new ProgressClose{job->promptOwner, id, G_DBUS_CONNECTION(g_object_ref(source))});
        } else {
            job->progressId = id;
            if (job->progressFraction > -2) sendProgress(G_DBUS_CONNECTION(source), job->promptOwner, id, job->progressFraction, job->progressStatus);
        }
        g_variant_unref(reply);
    }
    release(job);
}

void startProgress(Job *job)
{
    GDBusConnection *bus = sessionBus(job->manager);
    if (!bus || job->promptOwner.empty() || job->progressTitle.empty()) return;
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&options, "{sv}", "title", g_variant_new_string(job->progressTitle.c_str()));
    g_variant_builder_add(&options, "{sv}", "message", g_variant_new_string(job->progressMessage.c_str()));
    g_variant_builder_add(&options, "{sv}", "acceptLabel", g_variant_new_string("Hide"));
    g_variant_builder_add(&options, "{sv}", "timeoutMs", g_variant_new_uint32(1800000));
    ++job->refs;
    g_dbus_connection_call(bus, job->promptOwner.c_str(), "/org/openwave/Prompt", "org.openwave.Prompt1", "Request",
                           g_variant_new("(s@a{sv})", "progress", g_variant_builder_end(&options)), G_VARIANT_TYPE("(s)"),
                           G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, progressStarted, job);
}

void progressLine(Job *job, const std::string &line)
{
    const auto parts = splitOn(line, '\t');
    if (parts.size() < 4) return;
    const std::string &kind = parts[1];
    const double current = strtod(parts[2].c_str(), nullptr), total = strtod(parts[3].c_str(), nullptr);
    const double part = total > 0 && current <= total ? current / total : 0;
    if (kind == "verify") updateProgress(job, 0.15 * part, "Verifying the package…");
    else if (kind == "install") updateProgress(job, 0.15 + 0.85 * part, "Installing files…");
    else if (kind == "remove") updateProgress(job, part, "Removing files…");
}

void finish(Job *job)
{
    if (!job->exited || !job->eof) return;
    if (!job->pending.empty()) { job->lines.push_back(job->pending); job->pending.clear(); }
    if (job->plain) {
        if (job->status == 0) g_dbus_method_invocation_return_value(job->call, nullptr);
        else {
            std::string message = "The application could not be uninstalled.";
            for (const auto &line : job->lines)
                if (line.rfind("E\t", 0) == 0) { message = display(line.substr(2), 200); break; }
            g_dbus_method_invocation_return_dbus_error(job->call, "org.openwave.Applications.Error", message.c_str());
        }
        g_object_unref(job->call);
        if (App *app = static_cast<App *>(g_hash_table_lookup(job->manager->apps, job->removeId.c_str()))) app->removing = FALSE;
    } else {
        GVariantBuilder result;
        g_variant_builder_init(&result, G_VARIANT_TYPE("as"));
        for (const auto &line : job->lines)
            if (line.rfind("P\t", 0) != 0) g_variant_builder_add(&result, "s", line.c_str());
        g_dbus_method_invocation_return_value(job->call, g_variant_new("(i@as)", job->status, g_variant_builder_end(&result)));
        g_object_unref(job->call);
    }
    std::string outcome = job->status == 0 ? "Package transaction finished" : "Package transaction failed";
    for (const auto &line : job->lines)
        if (job->status != 0 && line.rfind("E\t", 0) == 0) { outcome = display(line.substr(2), 200); break; }
    appd_trace(job->status == 0 ? 1 : 4, "app.package.finish", job->traceId.c_str(), job->traceApp.c_str(),
        job->traceOperation.c_str(), job->status == 0 ? "succeeded" : "failed", job->traceStarted, 0, outcome.c_str());
    if (job->reader) g_source_remove(job->reader);
    if (job->timeout) g_source_remove(job->timeout);
    if (job->poll) g_source_remove(job->poll);
    job->asking = false;
    closePrompt(job, false);
    endProgress(job, job->status == 0);
    if (job->out >= 0) close(job->out);
    if (job->in >= 0) close(job->in);
    g_spawn_close_pid(job->pid);
    if (job->status == 0) appd_registry_scan(job->manager);
    if (current == job) current = nullptr;
    job->closed = true;
    if (job->refs == 0) delete job;
}

void emitLine(Job *job, const std::string &line)
{
    if (line.rfind("Q\t", 0) == 0) { askPerson(job, line); return; }
    if (job->lines.size() < maxLines) job->lines.push_back(line.substr(0, maxLine));
    if (line.rfind("P\t", 0) == 0) progressLine(job, line);
    if (line.rfind("P\t", 0) == 0 && !job->client.empty())
        g_dbus_connection_emit_signal(job->manager->bus, job->sender.c_str(), APPD_PATH, interface, "Progress",
                                      g_variant_new("(ss)", job->client.c_str(), line.substr(0, maxLine).c_str()), nullptr);
}

bool drainOutput(Job *job)
{
    char buffer[4096];
    for (;;) {
        const auto count = read(job->out, buffer, sizeof(buffer));
        if (count > 0) {
            job->pending.append(buffer, std::size_t(count));
            std::size_t newline;
            while ((newline = job->pending.find('\n')) != std::string::npos) {
                emitLine(job, job->pending.substr(0, newline));
                job->pending.erase(0, newline + 1);
            }
            if (job->pending.size() > maxLine * 4) job->pending.clear();
            continue;
        }
        if (count < 0 && (errno == EAGAIN || errno == EINTR)) return false;
        return true;
    }
}

gboolean readOutput(int, GIOCondition, gpointer data)
{
    auto *job = static_cast<Job *>(data);
    if (!drainOutput(job)) return G_SOURCE_CONTINUE;
    job->eof = true;
    job->reader = 0;
    finish(job);
    return G_SOURCE_REMOVE;
}

void childExited(Job *job, int status)
{
    job->watch = 0;
    job->exited = true;
    job->status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    if (!job->eof) {
        drainOutput(job);
        job->eof = true;
        if (job->reader) { g_source_remove(job->reader); job->reader = 0; }
    }
    finish(job);
}

gboolean jobTimeout(gpointer data)
{
    auto *job = static_cast<Job *>(data);
    job->timeout = 0;
    g_warning("appd: appdeploy helper timed out");
    if (job->pid > 0 && !job->exited) kill(job->pid, SIGKILL);
    return G_SOURCE_REMOVE;
}

extern "C" void appd_deploy_peer_gone(Manager *, const char *name)
{
    if (!current || current->closed || current->sender != name) return;
    current->asking = true;
    answer(current, false, "");
    closePrompt(current, false);
    if (current->pid > 0 && !current->exited) kill(current->pid, SIGTERM);
}

extern "C" gboolean appd_deploy_child_exited(Manager *, GPid pid, int status)
{
    if (!current || current->pid != pid || current->exited) return FALSE;
    childExited(current, status);
    return TRUE;
}

struct ChildData { int files[maxFiles]; int count; };
void childSetup(gpointer data)
{
    auto *child = static_cast<ChildData *>(data);
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, nullptr);
    int moved[maxFiles];
    for (int i = 0; i < child->count; ++i) moved[i] = fcntl(child->files[i], F_DUPFD, 100 + maxFiles);
    for (int i = 0; i < child->count; ++i) { dup2(moved[i], 3 + i); close(moved[i]); }
    for (int fd = 3 + child->count; fd < 1024; ++fd) close(fd);
    umask(0077);
}

int privateCopy(int source, off_t size)
{
    const int copy = memfd_create("package", MFD_CLOEXEC);
    if (copy < 0) return -1;
    char buffer[65536];
    off_t done = 0;
    while (done < size) {
        const ssize_t got = pread(source, buffer, std::size_t(std::min<off_t>(off_t(sizeof(buffer)), size - done)), done);
        if (got <= 0) { close(copy); return -1; }
        for (ssize_t written = 0; written < got;) {
            const ssize_t put = write(copy, buffer + written, std::size_t(got - written));
            if (put <= 0) { close(copy); return -1; }
            written += put;
        }
        done += got;
    }
    char link[64];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", copy);
    const int readonly = open(link, O_RDONLY | O_CLOEXEC);
    close(copy);
    return readonly;
}

std::string safeName(const std::string &value)
{
    std::string out;
    for (unsigned char c : value) out += (c < 0x21 || c > 0x7e || c == '`' || c == '$' || c == '\\' || c == '"' || c == '\'' || c == ';' || c == '|' || c == '&') ? '_' : char(c);
    if (out.size() > 120) out.resize(120);
    if (out.empty() || out[0] == '-') out.insert(0, "_");
    return out;
}

void run(Manager *m, const char *sender, GVariant *parameters, GDBusMethodInvocation *call)
{
    guint uid = 0, pid = 0;
    if (!appd_credentials(m, sender, &uid, &pid)) { failure(call, "Caller credentials are required"); return; }
    char *path = g_strdup_printf("/proc/%u/exe", pid);
    char *exe = g_file_read_link(path, nullptr); g_free(path);
    const bool command = exe && !strcmp(exe, cli) && appd_verified_file(cli, TRUE, nullptr);
    g_free(exe);
    Instance *opener = command ? nullptr : appd_caller(m, uid, pid);
    const bool files = opener && !strcmp(opener->app->id, "com.openwave.files") && appd_trusted_app(opener->app)
        && appd_validate_bundle(opener->app, nullptr);
    const bool settings = opener && !strcmp(opener->app->id, "com.openwave.settings") && appd_trusted_app(opener->app)
        && appd_validate_bundle(opener->app, nullptr);
    if (!command && !files && !settings) { failure(call, "Only the installed appdeploy command may submit package requests"); return; }
    const char *operation; GVariant *argumentValues, *optionValues, *fileValues;
    g_variant_get(parameters, "(&s@as@a{sv}@ah)", &operation, &argumentValues, &optionValues, &fileValues);
    const Verb *verb = nullptr;
    for (const auto &candidate : verbs) if (!strcmp(candidate.name, operation)) verb = &candidate;
    if (!verb) { failure(call, "Unknown operation"); return; }
    const bool android = !strcmp(operation, "install-android");
    const bool systemInstall = !strcmp(operation, "install-system"), systemRemove = !strcmp(operation, "remove-system");
    if (android && !files) { failure(call, "Android installation requires verified Files and an interactive confirmation"); return; }
    if ((systemInstall && !files && !settings) || (systemRemove && !settings)) {
        failure(call, "Android support can only be installed from Files or Settings and removed from Settings"); return;
    }
    if (settings && ((!systemInstall && !systemRemove) || uid != m->uid)) {
        failure(call, "Settings may only install or remove Android support for the session user"); return;
    }
    if (files && ((!android && !systemInstall && strcmp(operation, "install")) || uid != m->uid)) {
        failure(call, "Files may only ask to install a package for the session user"); return;
    }
    if (!files && !settings && (verb->mutating ? uid != 0 : (uid != 0 && uid != m->uid))) {
        failure(call, verb->mutating ? "Only an administrator may change packages"
                                     : "Only an administrator or the session user may query packages");
        return;
    }
    const bool install = android || systemInstall || !strcmp(operation, "install");
    std::vector<std::string> operands;
    GVariantIter iterator; const char *argument;
    g_variant_iter_init(&iterator, argumentValues);
    while (g_variant_iter_next(&iterator, "&s", &argument)) {
        std::string value = install ? safeName(argument) : std::string(argument);
        if (!install && !validOperand(value)) { failure(call, "An argument is not acceptable"); return; }
        operands.push_back(value);
    }
    if (int(operands.size()) < verb->minimumOperands || int(operands.size()) > verb->maximumOperands) {
        failure(call, "Wrong number of arguments"); return;
    }
    const gsize fileCount = g_variant_n_children(fileValues);
    if (fileCount != (install ? operands.size() : 0)) { failure(call, "The number of package files does not match the request"); return; }
    auto flag = [&](const char *name) { gboolean value = FALSE; g_variant_lookup(optionValues, name, "b", &value); return value != FALSE; };
    const char *clientText = ""; g_variant_lookup(optionValues, "client", "&s", &clientText);
    std::string client = clientText;
    if (client.size() > 64) { failure(call, "Invalid client identifier"); return; }
    const bool system = flag("system"), purge = flag("purge-data"), yes = flag("yes");
    if (!verb->mutating && (system || purge || yes)) { failure(call, "Options do not apply to this operation"); return; }
    if ((files || settings) && (system || purge || yes || flag("plan") || flag("allow-downgrade") || operands.size() != 1)) {
        failure(call, "Files may only ask to install one package, with the person's confirmation"); return;
    }
    if (systemRemove && operands[0] != "org.openwave.androidsupport") { failure(call, "Only Android support can be removed here"); return; }
    if (purge && strcmp(operation, "remove")) { failure(call, "--purge-data applies only to remove"); return; }
    if (current) { failure(call, "Another package transaction is in progress"); return; }

    ChildData child{};
    auto closeFiles = [&]() { for (int i = 0; i < child.count; ++i) close(child.files[i]); child.count = 0; };
    if (install) {
        GDBusMessage *message = g_dbus_method_invocation_get_message(call);
        GUnixFDList *list = g_dbus_message_get_unix_fd_list(message);
        for (gsize i = 0; i < fileCount; ++i) {
            gint32 index = 0;
            g_variant_get_child(fileValues, i, "h", &index);
            GError *error = nullptr;
            const int descriptor = list ? g_unix_fd_list_get(list, index, &error) : -1;
            g_clear_error(&error);
            struct stat st;
            if (descriptor < 0) { closeFiles(); failure(call, "A package file descriptor is missing"); return; }
            child.files[child.count++] = descriptor;
            if (fstat(descriptor, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0
                || st.st_size > (systemInstall || system ? (1536LL << 20) : (1LL << 30))) { closeFiles(); failure(call, "A regular package file is required"); return; }
            const int flags = fcntl(descriptor, F_GETFL);
            if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY) { closeFiles(); failure(call, "A package must be opened read-only"); return; }
            if ((files && !android) || systemInstall) {
                if (!systemInstall && st.st_size > (256LL << 20)) { closeFiles(); failure(call, "This package is too large to install from Files"); return; }
                const int copy = privateCopy(descriptor, st.st_size);
                if (copy < 0) { closeFiles(); failure(call, "The package could not be read"); return; }
                close(descriptor);
                child.files[child.count - 1] = copy;
            }
        }
    }
    const char *selectedHelper = android ? "/Applications/org.openwave.androidsupport/libexec/openwave-waydroid/android-install" : helper;
    if (!appd_verified_file(selectedHelper, TRUE, nullptr)
        || (android && !appd_verified_file("/Applications/org.openwave.androidsupport/libexec/openwave-waydroid/android-apps", TRUE, nullptr))) {
        closeFiles(); failure(call, "The verified package installer is unavailable"); return;
    }
    std::vector<std::string> storage{selectedHelper, install ? "install-file" : systemRemove ? "remove" : operation};
    if (system || systemInstall || systemRemove) storage.push_back("--system");
    if (systemInstall || systemRemove) { storage.push_back("--expect"); storage.push_back("org.openwave.androidsupport"); }
    if (purge) storage.push_back("--purge-data");
    if (flag("plan")) storage.push_back("--plan");
    if (flag("allow-downgrade")) storage.push_back("--allow-downgrade");
    if (yes) storage.push_back("--yes");
    for (const auto &operand : operands) storage.push_back(operand);
    std::vector<char *> argv;
    for (auto &item : storage) argv.push_back(item.data());
    argv.push_back(nullptr);
    char *envp[] = {const_cast<char *>("PATH=/usr/bin:/bin"), const_cast<char *>("LANG=C.UTF-8"), nullptr};
    auto *job = new Job;
    job->manager = m; job->sender = sender; job->client = client; job->purge = purge;
    job->call = static_cast<GDBusMethodInvocation *>(g_object_ref(call));
    GError *error = nullptr;
    int out = -1, in = -1;
    if (!g_spawn_async_with_pipes("/", argv.data(), envp, GSpawnFlags(G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDERR_TO_DEV_NULL),
            childSetup, &child, &job->pid, &in, &out, nullptr, &error)) {
        g_warning("appd: cannot run the appdeploy helper: %s", error ? error->message : "unknown error");
        g_clear_error(&error);
        closeFiles();
        g_object_unref(job->call); delete job;
        failure(call, "The package helper could not be started");
        return;
    }
    closeFiles();
    job->out = out; job->in = in;
    g_unix_set_fd_nonblocking(out, TRUE, nullptr);
    job->reader = g_unix_fd_add(out, GIOCondition(G_IO_IN | G_IO_HUP | G_IO_ERR), readOutput, job);
    job->timeout = g_timeout_add(guint(timeoutMs), jobTimeout, job);
    current = job;
    startTrace(job, operation, "");
    g_message("appd: appdeploy %s started by uid=%u pid=%u%s", operation, uid, pid, yes ? " (confirmation skipped by --yes)" : "");
}

extern "C" void appd_deploy_remove(Manager *m, const char *id, GDBusMethodInvocation *call)
{
    auto fail = [&](const char *message) {
        if (App *app = static_cast<App *>(g_hash_table_lookup(m->apps, id))) app->removing = FALSE;
        g_dbus_method_invocation_return_dbus_error(call, "org.openwave.Applications.Error", message);
    };
    if (!validOperand(id)) { fail("An argument is not acceptable"); return; }
    if (current) { fail("Another package transaction is in progress"); return; }
    std::vector<std::string> storage{helper, "remove", "--yes", "--purge-data", id};
    std::vector<char *> argv;
    for (auto &item : storage) argv.push_back(item.data());
    argv.push_back(nullptr);
    char *envp[] = {const_cast<char *>("PATH=/usr/bin:/bin"), const_cast<char *>("LANG=C.UTF-8"), nullptr};
    auto *job = new Job;
    job->manager = m; job->plain = true; job->removeId = id; job->purge = true;
    job->call = static_cast<GDBusMethodInvocation *>(g_object_ref(call));
    ChildData child{};
    GError *error = nullptr;
    int out = -1, in = -1;
    if (!g_spawn_async_with_pipes("/", argv.data(), envp, GSpawnFlags(G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDERR_TO_DEV_NULL),
            childSetup, &child, &job->pid, &in, &out, nullptr, &error)) {
        g_warning("appd: cannot run the appdeploy helper: %s", error ? error->message : "unknown error");
        g_clear_error(&error);
        g_object_unref(job->call); delete job;
        fail("The package helper could not be started");
        return;
    }
    job->out = out; job->in = in;
    g_unix_set_fd_nonblocking(out, TRUE, nullptr);
    job->reader = g_unix_fd_add(out, GIOCondition(G_IO_IN | G_IO_HUP | G_IO_ERR), readOutput, job);
    job->timeout = g_timeout_add(guint(timeoutMs), jobTimeout, job);
    current = job;
    startTrace(job, "remove", id);
    g_message("appd: appdeploy remove %s started for the session", id);
}

void dispatch(GDBusConnection *, const char *sender, const char *, const char *, const char *member,
              GVariant *parameters, GDBusMethodInvocation *call, void *data)
{
    if (!strcmp(member, "Run")) run(static_cast<Manager *>(data), sender, parameters, call);
    else failure(call, "Unknown method");
}
}

extern "C" gboolean appd_register_deploy(Manager *m, GError **error)
{
    auto *node = openwave_xml_load_dbus_interface(interface, error);
    if (!node) return FALSE;
    static const GDBusInterfaceVTable vtable = {dispatch, nullptr, nullptr, {nullptr}};
    const guint registration = g_dbus_connection_register_object(m->bus, APPD_PATH, node->interfaces[0], &vtable, m, nullptr, error);
    g_dbus_node_info_unref(node);
    return registration != 0;
}
