#pragma once
#include <QString>

// The digits of a phone number, without spaces, signs, an extension, and the zeros before the area or the country
QString numberDigits(const QString &number);
// Two numbers that may be the same have the same key. It is for looking them up.
QString numberKey(const QString &digits);
// 0 for two different numbers, or how many digits say that they are the same. One of them may lack the country or the area.
int numbersAgree(const QString &digits, const QString &other);
