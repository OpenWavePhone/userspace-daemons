#pragma once
#include <QContact>
#include <gio/gio.h>

QTCONTACTS_USE_NAMESPACE

// Something that the application gets as the answer. kind is the end of the error's name on the bus.
struct Problem {
    const char *kind;
    QString text;
};

// The name that a list shows. A contact without a name has the one of its company, or its first number or address.
QString cardName(const QContact &contact);
// A new a{sv} with what a list needs, or with everything
GVariant *cardSummary(const QContact &contact);
GVariant *cardWhole(const QContact &contact);
// Changes the fields that the application has named. Throws a Problem.
void cardApply(GVariant *fields, QContact *contact);
// Equal for contacts with the same name, numbers and addresses
QByteArray cardLikeness(const QContact &contact);

// The file name of the photo, or empty
QString cardPhoto(const QContact &contact);
