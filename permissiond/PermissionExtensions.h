#pragma once
#include "PermissionRegistry.h"
#include <QList>
#include <QStringList>
#include <sys/types.h>

// A package that adds a protected capability ships one JSON file in the package-managed
// permission extension directory (root-owned, not writable by anyone else):
//
//   { "id": "hardware.devices", "label": "...", "description": "...",
//     "supported": true, "permanent": false,
//     "queriers": [ { "service": "com.openwave.half", "pidfile": "/run/openwave/half.pid", "scope": "system" } ] }
//
// "supported" makes the permission grantable (otherwise it stays restricted). "queriers" are the
// supervised services that may ask whether a subject holds it, in the same way the portal does.
struct PermissionQuerier { QString service, pidfile; bool session = false; };
struct PermissionExtension {
    PermissionDefinition definition;
    bool supported = false;
    QList<PermissionQuerier> queriers;
};

class PermissionExtensions {
public:
    static const QList<PermissionExtension> &installed();
    static QStringList supported();
    static QList<PermissionQuerier> queriers(const QString &permission);
    static QList<PermissionExtension> load(const QString &directory, uid_t owner, QStringList *problems = nullptr);
};
