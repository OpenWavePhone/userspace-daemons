#include "PermissionExtensions.h"
#include "PolicyStore.h"
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <sys/stat.h>

#ifndef OPENWAVE_PERMISSION_EXTENSION_DIR
#define OPENWAVE_PERMISSION_EXTENSION_DIR "/etc/openwave/permissions.d"
#endif

static bool trusted(const QByteArray &path, uid_t owner, mode_t type)
{
    struct stat info;
    return !lstat(path.constData(), &info) && (info.st_mode & S_IFMT) == type && info.st_uid == owner && !(info.st_mode & 022);
}

QList<PermissionExtension> PermissionExtensions::load(const QString &directory, uid_t owner, QStringList *problems)
{
    static const QRegularExpression service(QRegularExpression::anchoredPattern("[a-z0-9][A-Za-z0-9.-]{0,63}"));
    static const QRegularExpression pidfile(QRegularExpression::anchoredPattern("/run/openwave/[a-z0-9][a-z0-9.-]{0,63}\\.pid"));
    QList<PermissionExtension> result;
    auto reject = [&](const QString &name, const QString &why) { if (problems) problems->append(name + ": " + why); };
    if (!QFileInfo::exists(directory)) return result;
    if (!trusted(directory.toUtf8(), owner, S_IFDIR)) { reject(directory, "directory is not owned by the trust owner or is writable by others"); return result; }
    const auto names = QDir(directory).entryList({"*.json"}, QDir::Files | QDir::NoSymLinks | QDir::System, QDir::Name);
    QStringList seen = PermissionRegistry::builtInIds();
    for (const auto &name : names) {
        const QString path = directory + '/' + name;
        QFile file(path);
        struct stat info;
        if (!trusted(path.toUtf8(), owner, S_IFREG) || stat(path.toUtf8().constData(), &info) || info.st_size > 8192
            || !file.open(QIODevice::ReadOnly)) { reject(name, "file is not trusted"); continue; }
        QJsonParseError error;
        const auto document = QJsonDocument::fromJson(file.readAll(), &error);
        if (error.error != QJsonParseError::NoError || !document.isObject()) { reject(name, "not a JSON object"); continue; }
        const auto object = document.object();
        PermissionExtension extension;
        extension.definition = {object.value("id").toString(), object.value("label").toString(),
                                object.value("description").toString(), object.value("permanent").toBool(false)};
        extension.supported = object.value("supported").toBool(false);
        if (!PolicyStore::validPermission(extension.definition.id) || seen.contains(extension.definition.id)
            || extension.definition.label.trimmed().isEmpty() || extension.definition.label.size() > 128
            || extension.definition.description.size() > 512) { reject(name, "invalid or duplicate permission"); continue; }
        bool valid = true;
        for (const auto &entry : object.value("queriers").toArray()) {
            const auto querier = entry.toObject();
            PermissionQuerier value{querier.value("service").toString(), querier.value("pidfile").toString(), querier.value("scope").toString() == "user"};
            const auto scope = querier.value("scope").toString("system");
            if (!service.match(value.service).hasMatch() || !pidfile.match(value.pidfile).hasMatch() || (scope != "system" && scope != "user")) { valid = false; break; }
            extension.queriers.append(value);
        }
        if (!valid) { reject(name, "invalid querier"); continue; }
        seen.append(extension.definition.id);
        result.append(extension);
    }
    return result;
}

const QList<PermissionExtension> &PermissionExtensions::installed()
{
    static const QList<PermissionExtension> extensions = load(OPENWAVE_PERMISSION_EXTENSION_DIR, 0);
    return extensions;
}

QStringList PermissionExtensions::supported()
{
    QStringList result;
    for (const auto &extension : installed()) if (extension.supported) result.append(extension.definition.id);
    return result;
}

QList<PermissionQuerier> PermissionExtensions::queriers(const QString &permission)
{
    for (const auto &extension : installed()) if (extension.definition.id == permission) return extension.queriers;
    return {};
}
