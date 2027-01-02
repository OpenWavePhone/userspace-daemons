#include "store.h"
#include "number.h"
#include <QContactAvatar>
#include <QContactCollection>
#include <QContactCollectionFilter>
#include <QContactDisplayLabel>
#include <QContactFetchHint>
#include <QContactGuid>
#include <QContactName>
#include <QContactOrganization>
#include <QContactPhoneNumber>
#include <QDir>
#include <QFile>
#include <QSaveFile>
#include <QUrl>
#include <QUuid>
#include <QVersitContactExporter>
#include <QVersitContactImporter>
#include <QVersitReader>
#include <QVersitWriter>
#include <QBuffer>
#include <qtcontacts-extensions_manager_impl.h>
#include <unistd.h>

QTVERSIT_USE_NAMESPACE

namespace {
constexpr int MostCards = 20000;
constexpr qsizetype MostPhoto = 4 * 1024 * 1024;

[[noreturn]] void missing() { throw Problem{"NoContact", QStringLiteral("There is no such contact")}; }

bool isPicture(const QByteArray &bytes) { return bytes.startsWith("\xff\xd8\xff") || bytes.startsWith("\x89PNG\r\n\x1a\n"); }

// The names of photos are random, and nothing else is ever opened.
bool isPhotoName(const QString &name) { return name.size() == 36 && !QUuid::fromString(name).isNull(); }

QContactFetchHint alone()
{
    QContactFetchHint hint;
    hint.setOptimizationHints(QContactFetchHint::NoRelationships | QContactFetchHint::NoActionPreferences);
    return hint;
}
}

// Photos that come and go with vCards. A card can only bring a photo that is inside it, never the name of a file.
class Store::Photos : public QVersitResourceHandler {
public:
    explicit Photos(const QString &folder) : m_folder(folder + QStringLiteral("/photos/")) {}

    QString add(const QByteArray &picture) const
    {
        const QString name = QUuid::createUuid().toString(QUuid::WithoutBraces);
        QSaveFile file(m_folder + name);
        if (!file.open(QIODevice::WriteOnly) || file.write(picture) != picture.size() || !file.commit())
            throw Problem{"Failed", QStringLiteral("The photo can't be saved: %1").arg(file.errorString())};
        return name;
    }
    void drop(const QString &name) const { if (isPhotoName(name)) QFile::remove(m_folder + name); }
    QString path(const QString &name) const { return isPhotoName(name) ? m_folder + name : QString(); }
    void put(QContact *contact, const QString &name) const
    {
        for (QContactAvatar old : contact->details<QContactAvatar>()) contact->removeDetail(&old);
        if (name.isEmpty()) return;
        QContactAvatar avatar;
        avatar.setImageUrl(QUrl::fromLocalFile(m_folder + name));
        contact->saveDetail(&avatar);
    }

    bool saveResource(const QByteArray &contents, const QVersitProperty &, QString *location) override
    {
        if (!isPicture(contents) || contents.size() > MostPhoto) return false;
        *location = QUrl::fromLocalFile(m_folder + add(contents)).toString();
        m_added.append(QUrl(*location).fileName());
        return true;
    }
    bool loadResource(const QString &location, QByteArray *contents, QString *type) override
    {
        QFile file(path(QFileInfo(location).fileName()));
        if (!file.open(QIODevice::ReadOnly)) return false;
        *contents = file.readAll();
        *type = contents->startsWith("\x89PNG") ? QStringLiteral("image/png") : QStringLiteral("image/jpeg");
        return isPicture(*contents);
    }
    // The names of the photos that cards have brought
    QStringList takeAdded() { return std::exchange(m_added, {}); }

private:
    QString m_folder;
    QStringList m_added;
};

Store::Store(const QString &folder) : m_folder(folder)
{
    QDir().mkpath(folder + QStringLiteral("/photos"));
    m_manager = std::make_unique<QContactManager>(QStringLiteral("org.nemomobile.contacts.sqlite"),
        QMap<QString, QString>{{QStringLiteral("nonprivileged"), QStringLiteral("true")}});
    if (m_manager->managerName() != QLatin1String("org.nemomobile.contacts.sqlite") || m_manager->error() != QContactManager::NoError)
        throw Problem{"Failed", QStringLiteral("The database can't be opened")};
    // Contacts and photos that are left over, because the service was stopped in between
    forget();
    QStringList used;
    for (const QContact &contact : all()) used.append(cardPhoto(contact));
    for (const QString &name : QDir(folder + QStringLiteral("/photos")).entryList(QDir::Files | QDir::Hidden))
        if (!used.contains(name)) QFile::remove(folder + QStringLiteral("/photos/") + name);
}

Store::~Store() { changed(); }

void Store::changed()
{
    if (m_list) g_variant_unref(std::exchange(m_list, nullptr));
    m_owners.clear();
}

QContactId Store::idOf(const QString &id) const
{
    // The engine reads the number at the end of it.
    const QString number = id.startsWith(QLatin1String("sql-")) ? id.mid(4) : QString();
    bool okay;
    if (number.toUInt(&okay) == 0 || !okay) missing();
    return QContactId(m_manager->managerUri(), id.toLatin1());
}

QContact Store::find(const QString &id)
{
    const QContact contact = m_manager->contact(idOf(id), alone());
    if (m_manager->error() != QContactManager::NoError || contact.id().isNull()) missing();
    return contact;
}

QList<QContact> Store::all()
{
    const QList<QContact> contacts = m_manager->contacts(QContactFilter(), {}, alone());
    if (m_manager->error() != QContactManager::NoError && m_manager->error() != QContactManager::DoesNotExistError)
        throw Problem{"Failed", QStringLiteral("The contacts can't be read (%1)").arg(m_manager->error())};
    return contacts;
}

void Store::read()
{
    if (m_list) return;
    GVariantBuilder list;
    g_variant_builder_init(&list, G_VARIANT_TYPE("aa{sv}"));
    for (const QContact &contact : all()) {
        // The phone's owner is a contact too, which has nothing in it.
        const QString name = cardName(contact);
        if (name.isEmpty()) continue;
        g_variant_builder_add_value(&list, cardSummary(contact));
        for (const QContactPhoneNumber &phone : contact.details<QContactPhoneNumber>()) {
            const QString digits = numberDigits(phone.number());
            m_owners.insert(numberKey(digits), {digits, QString::fromLatin1(contact.id().localId()), name, cardPhoto(contact)});
        }
    }
    m_list = g_variant_ref_sink(g_variant_builder_end(&list));
}

GVariant *Store::list()
{
    read();
    return m_list;
}

GVariant *Store::match(const QStringList &numbers)
{
    read();
    GVariantBuilder found;
    g_variant_builder_init(&found, G_VARIANT_TYPE("a(sss)"));
    for (const QString &number : numbers) {
        const QString digits = numberDigits(number);
        Owner best;
        int agreement = 0;
        for (auto it = m_owners.constFind(numberKey(digits)); it != m_owners.cend() && it.key() == numberKey(digits); ++it) {
            const int now = numbersAgree(digits, it->digits);
            // Of two contacts with the same number, it is always the same one.
            if (now > agreement || (now && now == agreement && it->id < best.id)) { agreement = now; best = *it; }
        }
        g_variant_builder_add(&found, "(sss)", best.id.toUtf8().constData(), best.name.toUtf8().constData(), best.photo.toUtf8().constData());
    }
    return g_variant_builder_end(&found);
}

GVariant *Store::books()
{
    GVariantBuilder list;
    g_variant_builder_init(&list, G_VARIANT_TYPE("a(ss)"));
    const QContactCollectionId own = m_manager->defaultCollectionId();
    for (const QContactCollection &book : m_manager->collections()) {
        const QString name = book.id() == own ? QString() : book.metaData(QContactCollection::KeyName).toString();
        g_variant_builder_add(&list, "(ss)", book.id().localId().constData(), name.toUtf8().constData());
    }
    return g_variant_builder_end(&list);
}

// The engine only marks what is deleted or replaced, because an address book on the network would have to hear of it. Nobody has to
// hear of changes in the phone's own book, so they are erased there.
void Store::forget(const QList<QContactId> &ids)
{
    auto *engine = QtContactsSqliteExtensions::contactManagerEngine(*m_manager);
    QContactManager::Error error = QContactManager::NotSupportedError;
    if (!engine || !(ids.isEmpty() ? engine->clearChangeFlags(m_manager->defaultCollectionId(), &error) : engine->clearChangeFlags(ids, &error)))
        qWarning("contactsd: deleted data can't be erased now (%d)", error);
}

void Store::write(QContact *contact)
{
    changed();
    const bool fresh = contact->id().isNull();
    if (m_manager->saveContact(contact)) {
        if (!fresh && contact->collectionId() == m_manager->defaultCollectionId()) forget({contact->id()});
        return;
    }
    if (m_manager->error() == QContactManager::DoesNotExistError) missing();
    throw Problem{"Failed", QStringLiteral("The contact can't be saved (%1)").arg(m_manager->error())};
}

QString Store::save(GVariant *fields)
{
    const char *id = "";
    g_variant_lookup(fields, "id", "&s", &id);
    QContact contact = *id ? find(QString::fromUtf8(id)) : QContact();
    cardApply(fields, &contact);
    write(&contact);
    return QString::fromLatin1(contact.id().localId());
}

void Store::remove(const QStringList &ids)
{
    const Photos photos(m_folder);
    // The engine removes contacts of one book at a time.
    QHash<QContactCollectionId, QList<QContactId>> books;
    QStringList names;
    for (const QString &id : ids) {
        const QContact contact = find(id);
        QList<QContactId> &list = books[contact.collectionId()];
        if (!list.contains(contact.id())) list.append(contact.id());
        names.append(cardPhoto(contact));
    }
    changed();
    for (auto book = books.cbegin(); book != books.cend(); ++book) {
        if (!m_manager->removeContacts(*book))
            throw Problem{"Failed", QStringLiteral("The contacts can't be deleted (%1)").arg(m_manager->error())};
        if (book.key() == m_manager->defaultCollectionId()) forget(*book);
    }
    for (const QString &name : std::as_const(names)) photos.drop(name);
}

QByteArray Store::photo(const QString &id)
{
    const QString path = Photos(m_folder).path(cardPhoto(find(id)));
    QFile file(path);
    const QByteArray picture = !path.isEmpty() && file.open(QIODevice::ReadOnly) ? file.read(MostPhoto) : QByteArray();
    if (picture.isEmpty()) throw Problem{"NoPhoto", QStringLiteral("This contact has no photo")};
    return picture;
}

void Store::setPhoto(const QString &id, const QByteArray &picture)
{
    if (!isPicture(picture)) throw Problem{"InvalidRequest", QStringLiteral("The photo isn't a JPEG or PNG picture")};
    if (picture.size() > MostPhoto) throw Problem{"InvalidRequest", QStringLiteral("The photo is too large")};
    const Photos photos(m_folder);
    QContact contact = find(id);
    const QString before = cardPhoto(contact), name = photos.add(picture);
    photos.put(&contact, name);
    try { write(&contact); } catch (...) { photos.drop(name); throw; }
    photos.drop(before);
}

void Store::removePhoto(const QString &id)
{
    const Photos photos(m_folder);
    QContact contact = find(id);
    const QString before = cardPhoto(contact);
    if (before.isEmpty()) return;
    photos.put(&contact, {});
    write(&contact);
    photos.drop(before);
}

void Store::addCards(const QByteArray &cards, guint *added, guint *known)
{
    QVersitReader reader(cards);
    if (!reader.startReading() || !reader.waitForFinished() || reader.results().isEmpty())
        throw Problem{"InvalidRequest", QStringLiteral("There are no contacts in this file")};
    if (reader.results().size() > MostCards) throw Problem{"InvalidRequest", QStringLiteral("There are too many contacts in this file")};
    Photos photos(m_folder);
    QVersitContactImporter importer;
    importer.setResourceHandler(&photos);
    importer.importDocuments(reader.results());
    QStringList unused = photos.takeAdded();
    const auto cleanUp = [&] { for (const QString &name : std::as_const(unused)) photos.drop(name); };

    QSet<QByteArray> there;
    for (const QContact &contact : all()) there.insert(cardLikeness(contact));
    QList<QContact> fresh;
    *known = 0;
    for (QContact contact : importer.contacts()) {
        const QString photo = cardPhoto(contact), label = contact.detail<QContactDisplayLabel>().label().trimmed();
        photos.put(&contact, unused.contains(photo) ? photo : QString());
        // Two contacts with one identity would be the same contact.
        for (QContactGuid identity : contact.details<QContactGuid>()) contact.removeDetail(&identity);
        QContactName name = contact.detail<QContactName>();
        if (name.firstName().isEmpty() && name.middleName().isEmpty() && name.lastName().isEmpty() && !label.isEmpty()
            && label != contact.detail<QContactOrganization>().name()) {
            name.setFirstName(label);
            contact.saveDetail(&name);
        }
        if (cardName(contact).isEmpty()) continue;
        const QByteArray likeness = cardLikeness(contact);
        if (there.contains(likeness)) { ++*known; continue; }
        there.insert(likeness);
        contact.setId(QContactId());
        fresh.append(contact);
    }
    changed();
    if (!fresh.isEmpty() && !m_manager->saveContacts(&fresh)) {
        cleanUp();
        throw Problem{"Failed", QStringLiteral("The contacts can't be saved (%1)").arg(m_manager->error())};
    }
    for (const QContact &contact : std::as_const(fresh)) unused.removeAll(cardPhoto(contact));
    cleanUp();
    *added = guint(fresh.size());
}

QByteArray Store::cards(const QStringList &ids)
{
    QList<QContact> contacts;
    if (ids.isEmpty()) contacts = all();
    for (const QString &id : ids) contacts.append(find(id));
    contacts.removeIf([](const QContact &contact) { return cardName(contact).isEmpty(); });
    for (QContact &contact : contacts) {
        // Every vCard has to have a name.
        QContactDisplayLabel label = contact.detail<QContactDisplayLabel>();
        label.setLabel(cardName(contact));
        contact.saveDetail(&label);
    }
    Photos photos(m_folder);
    QVersitContactExporter exporter;
    exporter.setResourceHandler(&photos);
    exporter.exportContacts(contacts, QVersitDocument::VCard30Type);
    QBuffer buffer;
    buffer.open(QIODevice::WriteOnly);
    QVersitWriter writer(&buffer);
    if (!contacts.isEmpty() && (!writer.startWriting(exporter.documents()) || !writer.waitForFinished() || writer.error() != QVersitWriter::NoError))
        throw Problem{"Failed", QStringLiteral("The contacts can't be written")};
    return buffer.data();
}
