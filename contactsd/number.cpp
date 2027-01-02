#include "number.h"

namespace {
// Shorter numbers, such as 112, have to be equal.
constexpr int Enough = 7;
}

QString numberDigits(const QString &number)
{
    QString digits;
    for (const QChar letter : number) {
        if (letter.isDigit()) digits += QChar(u'0' + letter.digitValue());
        else if (letter == u'*' || letter == u'#') digits += letter;
        else if (QStringView(u",;pPwWxX").contains(letter) && !digits.isEmpty()) break;
    }
    qsizetype zeros = 0;
    while (zeros < digits.size() && digits.at(zeros) == u'0') ++zeros;
    return digits.size() - zeros >= Enough ? digits.mid(zeros) : digits;
}

QString numberKey(const QString &digits) { return digits.right(Enough); }

int numbersAgree(const QString &digits, const QString &other)
{
    if (digits == other) return digits.isEmpty() ? 0 : int(digits.size()) + 1;
    const QString &shorter = digits.size() < other.size() ? digits : other, &longer = digits.size() < other.size() ? other : digits;
    return shorter.size() >= Enough && longer.endsWith(shorter) ? int(shorter.size()) : 0;
}
