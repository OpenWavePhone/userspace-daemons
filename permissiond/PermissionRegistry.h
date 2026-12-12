#pragma once
#include <QMap>
#include <QString>
#include <QStringList>

struct PermissionDefinition { QString id, label, description; bool permanent = false; };
class PermissionRegistry {
public:
    PermissionRegistry();
    bool add(PermissionDefinition definition);
    PermissionDefinition definition(const QString &id) const;
    static QStringList builtInIds();
private:
    QMap<QString, PermissionDefinition> m_definitions;
};
