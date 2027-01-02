#include "card.h"
#include "number.h"
#include <QContactAddress>
#include <QContactAvatar>
#include <QContactBirthday>
#include <QContactCollectionId>
#include <QContactEmailAddress>
#include <QContactFavorite>
#include <QContactId>
#include <QContactName>
#include <QContactNickname>
#include <QContactNote>
#include <QContactOrganization>
#include <QContactPhoneNumber>
#include <QContactUrl>
#include <QCryptographicHash>
#include <QDate>
#include <QFileInfo>
#include <functional>
#include <memory>

namespace {
constexpr int MostText = 1000, MostNote = 50000, MostEntries = 100;

using Variant = std::unique_ptr<GVariant, decltype([](GVariant *value) { g_variant_unref(value); })>;

[[noreturn]] void refuse(const QString &text) { throw Problem{"InvalidRequest", text}; }

QString placeOf(const QContactDetail &detail)
{
    const QList<int> contexts = detail.contexts();
    return contexts.contains(QContactDetail::ContextWork) ? QStringLiteral("work")
        : contexts.contains(QContactDetail::ContextHome) ? QStringLiteral("home")
        : contexts.contains(QContactDetail::ContextOther) ? QStringLiteral("other") : QString();
}

void setPlace(QContactDetail *detail, const QString &place)
{
    if (place == placeOf(*detail)) return;
    if (place.isEmpty()) detail->removeValue(QContactDetail::FieldContext);
    else if (place == QLatin1String("work")) detail->setContexts(QContactDetail::ContextWork);
    else if (place == QLatin1String("home")) detail->setContexts(QContactDetail::ContextHome);
    else if (place == QLatin1String("other")) detail->setContexts(QContactDetail::ContextOther);
    else refuse(QStringLiteral("There is no place \"%1\"").arg(place));
}

constexpr struct { const char *name; int type; } kinds[] = {
    {"fax", QContactPhoneNumber::SubTypeFax}, {"pager", QContactPhoneNumber::SubTypePager}, {"mobile", QContactPhoneNumber::SubTypeMobile}};

QString kindOf(const QContactPhoneNumber &phone)
{
    for (const auto &kind : kinds)
        if (phone.subTypes().contains(kind.type)) return QLatin1String(kind.name);
    return {};
}

void setKind(QContactPhoneNumber *phone, const QString &name)
{
    if (name == kindOf(*phone)) return;
    if (name.isEmpty()) { phone->setSubTypes({}); return; }
    for (const auto &kind : kinds)
        if (name == QLatin1String(kind.name)) { phone->setSubTypes({kind.type}); return; }
    refuse(QStringLiteral("There is no kind of phone \"%1\"").arg(name));
}

// The fields of a contact that are one text each, in the order of the interface
struct TextField {
    const char *name;
    QContactDetail::DetailType type;
    int field;
};
constexpr TextField texts[] = {
    {"prefix", QContactDetail::TypeName, QContactName::FieldPrefix},
    {"first", QContactDetail::TypeName, QContactName::FieldFirstName},
    {"middle", QContactDetail::TypeName, QContactName::FieldMiddleName},
    {"last", QContactDetail::TypeName, QContactName::FieldLastName},
    {"suffix", QContactDetail::TypeName, QContactName::FieldSuffix},
    {"nickname", QContactDetail::TypeNickname, QContactNickname::FieldNickname},
    {"company", QContactDetail::TypeOrganization, QContactOrganization::FieldName},
    {"department", QContactDetail::TypeOrganization, QContactOrganization::FieldDepartment},
    {"position", QContactDetail::TypeOrganization, QContactOrganization::FieldTitle},
    {"note", QContactDetail::TypeNote, QContactNote::FieldNote},
};

bool isDepartment(const TextField &text)
{
    return text.type == QContactDetail::TypeOrganization && text.field == QContactOrganization::FieldDepartment;
}

QString textOf(const QContact &contact, const TextField &text)
{
    const QContactDetail detail = contact.detail(text.type);
    return isDepartment(text) ? detail.value<QStringList>(text.field).join(QLatin1String(", ")) : detail.value<QString>(text.field);
}

void setText(QContact *contact, const TextField &text, const QString &value)
{
    if (value == textOf(*contact, text)) return;
    QContactDetail detail = contact->detail(text.type);
    if (detail.isEmpty()) {
        // An empty detail has no type of its own yet.
        if (text.type == QContactDetail::TypeName) detail = QContactName();
        else if (text.type == QContactDetail::TypeNickname) detail = QContactNickname();
        else if (text.type == QContactDetail::TypeOrganization) detail = QContactOrganization();
        else detail = QContactNote();
    }
    if (value.isEmpty()) detail.removeValue(text.field);
    else if (isDepartment(text)) detail.setValue(text.field, QStringList(value));
    else detail.setValue(text.field, value);
    if (detail.isEmpty()) contact->removeDetail(&detail);
    else contact->saveDetail(&detail);
}

class Fields {
public:
    Fields() { g_variant_builder_init(&m_builder, G_VARIANT_TYPE("a{sv}")); }
    void add(const char *name, GVariant *value) { g_variant_builder_add(&m_builder, "{sv}", name, value); }
    void text(const char *name, const QString &value)
    {
        if (!value.isEmpty()) add(name, g_variant_new_string(value.toUtf8().constData()));
    }
    void list(const char *name, const char *type, const QList<QStringList> &rows)
    {
        if (rows.isEmpty()) return;
        GVariantBuilder list;
        g_variant_builder_init(&list, G_VARIANT_TYPE(type));
        for (const QStringList &row : rows) {
            if (!qstrcmp(type, "as")) { g_variant_builder_add(&list, "s", row.first().toUtf8().constData()); continue; }
            g_variant_builder_open(&list, g_variant_type_element(G_VARIANT_TYPE(type)));
            for (const QString &cell : row) g_variant_builder_add(&list, "s", cell.toUtf8().constData());
            g_variant_builder_close(&list);
        }
        add(name, g_variant_builder_end(&list));
    }
    GVariant *end() { return g_variant_builder_end(&m_builder); }

private:
    GVariantBuilder m_builder;
};

QList<QStringList> phonesOf(const QContact &contact)
{
    QList<QStringList> rows;
    for (const QContactPhoneNumber &phone : contact.details<QContactPhoneNumber>())
        rows.append({placeOf(phone), kindOf(phone), phone.number()});
    return rows;
}

QList<QStringList> emailsOf(const QContact &contact)
{
    QList<QStringList> rows;
    for (const QContactEmailAddress &email : contact.details<QContactEmailAddress>()) rows.append({placeOf(email), email.emailAddress()});
    return rows;
}

void addStart(Fields *fields, const QContact &contact)
{
    fields->text("id", QString::fromLatin1(contact.id().localId()));
    fields->text("name", cardName(contact));
    fields->text("book", QString::fromLatin1(contact.collectionId().localId()));
    fields->text("photo", cardPhoto(contact));
    fields->add("favorite", g_variant_new_boolean(contact.detail<QContactFavorite>().isFavorite()));
}

QString checked(const char *text, int most = MostText)
{
    const QString value = QString::fromUtf8(text).trimmed();
    if (value.size() > most) refuse(QStringLiteral("A text is too long"));
    return value;
}

// The fields above this one belong to the database.
bool isOwnField(int field) { return field <= QContactDetail::FieldContext; }

// Puts these rows in the place of all details of one kind. A row that was there before keeps what the interface doesn't know.
// The cells before firstOwn only describe the others.
template<typename Detail>
void setRows(QContact *contact, GVariant *value, int firstOwn, const std::function<void(Detail *, const QStringList &)> &fill)
{
    if (g_variant_n_children(value) > MostEntries) refuse(QStringLiteral("There are too many entries"));
    QList<Detail> places = contact->details<Detail>(), before = places, after;
    for (gsize i = 0; i < g_variant_n_children(value); ++i) {
        const Variant row(g_variant_get_child_value(value, i));
        QStringList cells;
        for (gsize k = 0; k < g_variant_n_children(row.get()); ++k) {
            const Variant cell(g_variant_get_child_value(row.get(), k));
            cells.append(checked(g_variant_get_string(cell.get(), nullptr)));
        }
        if (cells.mid(firstOwn).join(QString()).isEmpty()) continue;
        Detail detail;
        fill(&detail, cells);
        // The first field is the number, the address or the street.
        const auto found = std::find_if(before.begin(), before.end(), [&](const Detail &old) { return old.value(0) == detail.value(0); });
        if (found != before.end()) {
            detail = *found;
            before.erase(found);
            fill(&detail, cells);
        }
        after.append(detail);
    }
    // The database lists details in the order in which they were added. So the first row goes where the first one was, and so on.
    for (qsizetype i = 0; i < after.size(); ++i) {
        Detail place = i < places.size() ? places.at(i) : Detail();
        const QMap<int, QVariant> old = place.values(), fresh = after.at(i).values();
        for (auto it = old.cbegin(); it != old.cend(); ++it)
            if (isOwnField(it.key()) && !fresh.contains(it.key())) place.removeValue(it.key());
        for (auto it = fresh.cbegin(); it != fresh.cend(); ++it)
            if (isOwnField(it.key())) place.setValue(it.key(), it.value());
        contact->saveDetail(&place);
    }
    for (qsizetype i = after.size(); i < places.size(); ++i) contact->removeDetail(&places[i]);
}
}

QString cardName(const QContact &contact)
{
    const QContactName name = contact.detail<QContactName>();
    QStringList parts{name.firstName(), name.middleName(), name.lastName()};
    parts.removeAll(QString());
    if (!parts.isEmpty()) return parts.join(u' ');
    for (const QString &other : {contact.detail<QContactNickname>().nickname(), contact.detail<QContactOrganization>().name(),
             contact.detail<QContactPhoneNumber>().number(), contact.detail<QContactEmailAddress>().emailAddress(),
             contact.detail<QContactUrl>().url()})
        if (!other.isEmpty()) return other;
    return {};
}

QString cardPhoto(const QContact &contact)
{
    return QFileInfo(contact.detail<QContactAvatar>().imageUrl().toLocalFile()).fileName();
}

GVariant *cardSummary(const QContact &contact)
{
    Fields fields;
    addStart(&fields, contact);
    for (const TextField &text : texts)
        for (const char *wanted : {"first", "last", "nickname", "company"})
            if (!qstrcmp(text.name, wanted)) fields.text(text.name, textOf(contact, text));
    QList<QStringList> numbers, addresses;
    for (const QStringList &phone : phonesOf(contact)) numbers.append({phone.last()});
    for (const QStringList &email : emailsOf(contact)) addresses.append({email.last()});
    fields.list("numbers", "as", numbers);
    fields.list("addresses", "as", addresses);
    return fields.end();
}

GVariant *cardWhole(const QContact &contact)
{
    Fields fields;
    addStart(&fields, contact);
    for (const TextField &text : texts) fields.text(text.name, textOf(contact, text));
    fields.text("birthday", contact.detail<QContactBirthday>().date().toString(Qt::ISODate));
    fields.list("phones", "a(sss)", phonesOf(contact));
    fields.list("emails", "a(ss)", emailsOf(contact));
    QList<QStringList> websites, addresses;
    for (const QContactUrl &url : contact.details<QContactUrl>()) websites.append({placeOf(url), url.url()});
    for (const QContactAddress &address : contact.details<QContactAddress>())
        addresses.append({placeOf(address), address.street(), address.postcode(), address.locality(), address.region(), address.country()});
    fields.list("websites", "a(ss)", websites);
    fields.list("addresses", "a(ssssss)", addresses);
    return fields.end();
}

void cardApply(GVariant *fields, QContact *contact)
{
    for (gsize i = 0; i < g_variant_n_children(fields); ++i) {
        const Variant entry(g_variant_get_child_value(fields, i)), key(g_variant_get_child_value(entry.get(), 0)),
            box(g_variant_get_child_value(entry.get(), 1)), inside(g_variant_get_variant(box.get()));
        const char *name = g_variant_get_string(key.get(), nullptr);
        GVariant *value = inside.get();
        const auto is = [&](const char *type) { return g_variant_is_of_type(value, G_VARIANT_TYPE(type)); };
        const auto named = [&](const char *other) { return !qstrcmp(name, other); };
        const auto wrong = [&] { refuse(QStringLiteral("\"%1\" has the wrong type").arg(QString::fromUtf8(name))); };
        if (named("id")) { if (!is("s")) wrong(); continue; }
        if (const auto text = std::find_if(std::begin(texts), std::end(texts), [&](const TextField &field) { return named(field.name); });
            text != std::end(texts)) {
            if (!is("s")) wrong();
            setText(contact, *text, checked(g_variant_get_string(value, nullptr), text->type == QContactDetail::TypeNote ? MostNote : MostText));
        } else if (named("birthday")) {
            if (!is("s")) wrong();
            const QString day = checked(g_variant_get_string(value, nullptr));
            const QDate date = QDate::fromString(day, Qt::ISODate);
            QContactBirthday birthday = contact->detail<QContactBirthday>();
            if (day.isEmpty()) contact->removeDetail(&birthday);
            else if (!date.isValid()) refuse(QStringLiteral("The birthday isn't a date such as 1999-12-31"));
            else if (birthday.date() != date) { birthday.setDate(date); contact->saveDetail(&birthday); }
        } else if (named("favorite")) {
            if (!is("b")) wrong();
            QContactFavorite favorite = contact->detail<QContactFavorite>();
            if (favorite.isFavorite() == bool(g_variant_get_boolean(value))) continue;
            favorite.setFavorite(g_variant_get_boolean(value));
            contact->saveDetail(&favorite);
        } else if (named("phones")) {
            if (!is("a(sss)")) wrong();
            setRows<QContactPhoneNumber>(contact, value, 2, [](QContactPhoneNumber *phone, const QStringList &cells) {
                phone->setNumber(cells.at(2));
                setPlace(phone, cells.at(0));
                setKind(phone, cells.at(1));
            });
        } else if (named("emails")) {
            if (!is("a(ss)")) wrong();
            setRows<QContactEmailAddress>(contact, value, 1, [](QContactEmailAddress *email, const QStringList &cells) {
                email->setEmailAddress(cells.at(1));
                setPlace(email, cells.at(0));
            });
        } else if (named("websites")) {
            if (!is("a(ss)")) wrong();
            setRows<QContactUrl>(contact, value, 1, [](QContactUrl *url, const QStringList &cells) {
                url->setUrl(cells.at(1));
                setPlace(url, cells.at(0));
            });
        } else if (named("addresses")) {
            if (!is("a(ssssss)")) wrong();
            setRows<QContactAddress>(contact, value, 1, [](QContactAddress *address, const QStringList &cells) {
                address->setStreet(cells.at(1));
                address->setPostcode(cells.at(2));
                address->setLocality(cells.at(3));
                address->setRegion(cells.at(4));
                address->setCountry(cells.at(5));
                setPlace(address, cells.at(0));
            });
        } else {
            refuse(QStringLiteral("There is no field \"%1\"").arg(QString::fromUtf8(name)));
        }
    }
    if (cardName(*contact).isEmpty()) refuse(QStringLiteral("A contact needs a name, a number or an address"));
}

QByteArray cardLikeness(const QContact &contact)
{
    QStringList parts;
    for (const QStringList &phone : phonesOf(contact)) parts.append(u'p' + numberDigits(phone.last()));
    for (const QStringList &email : emailsOf(contact)) parts.append(u'e' + email.last().toLower());
    parts.sort();
    parts.prepend(cardName(contact).toCaseFolded());
    return QCryptographicHash::hash(parts.join(QChar(0)).toUtf8(), QCryptographicHash::Sha256);
}
