#pragma once
#include "card.h"
#include <QContactManager>
#include <QMultiHash>
#include <memory>

// The contacts of the phone, in the database of qtcontacts-sqlite, and their photos in files next to it. Every function throws
// a Problem when it can't do its work.
class Store {
public:
    explicit Store(const QString &folder);
    ~Store();

    // aa{sv} and a{sv} for the bus
    GVariant *list();
    GVariant *contact(const QString &id) { return cardWhole(find(id)); }
    QString save(GVariant *fields);
    void remove(const QStringList &ids);
    QByteArray photo(const QString &id);
    void setPhoto(const QString &id, const QByteArray &picture);
    void removePhoto(const QString &id);
    // a(sss)
    GVariant *match(const QStringList &numbers);
    // a(ss)
    GVariant *books();
    void addCards(const QByteArray &cards, guint *added, guint *known);
    QByteArray cards(const QStringList &ids);

private:
    struct Owner { QString digits, id, name, photo; };
    class Photos;

    QContactId idOf(const QString &id) const;
    QContact find(const QString &id);
    QList<QContact> all();
    void write(QContact *contact);
    // Without ids, everything that is deleted
    void forget(const QList<QContactId> &ids = {});
    void read();
    void changed();

    QString m_folder;
    std::unique_ptr<QContactManager> m_manager;
    // What the last list was made from, until something changes
    GVariant *m_list = nullptr;
    QMultiHash<QString, Owner> m_owners;
};
