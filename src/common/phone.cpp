// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "phone.h"

#include <QLocale>

#include <phonenumbers/phonenumber.pb.h>
#include <phonenumbers/phonenumberutil.h>

using i18n::phonenumbers::PhoneNumber;
using i18n::phonenumbers::PhoneNumberUtil;

namespace ContactStore
{

PhoneNumbers::PhoneNumbers(const QString &region)
    : m_region(region.isEmpty() ? QStringLiteral("ZZ") : region.toUpper())
{
}

QString PhoneNumbers::e164(const QString &raw) const
{
    const PhoneNumberUtil *util = PhoneNumberUtil::GetInstance();
    PhoneNumber number;
    if (util->Parse(raw.toStdString(), m_region.toStdString(), &number) != PhoneNumberUtil::NO_PARSING_ERROR) {
        return QString();
    }
    if (!util->IsPossibleNumber(number)) {
        return QString();
    }
    std::string out;
    util->Format(number, PhoneNumberUtil::E164, &out);
    return QString::fromStdString(out);
}

bool PhoneNumbers::matches(const QString &a, const QString &b) const
{
    const PhoneNumberUtil *util = PhoneNumberUtil::GetInstance();
    PhoneNumber na;
    PhoneNumber nb;
    const std::string region = m_region.toStdString();
    if (util->Parse(a.toStdString(), region, &na) == PhoneNumberUtil::NO_PARSING_ERROR
        && util->Parse(b.toStdString(), region, &nb) == PhoneNumberUtil::NO_PARSING_ERROR) {
        return util->IsNumberMatch(na, nb) != PhoneNumberUtil::NO_MATCH;
    }
    return util->IsNumberMatchWithTwoStrings(a.toStdString(), b.toStdString()) > PhoneNumberUtil::NO_MATCH;
}

QString PhoneNumbers::minMatch(const QString &raw)
{
    std::string number = raw.toStdString();
    // Letters become keypad digits as in vanity numbers.
    PhoneNumberUtil::GetInstance()->ConvertAlphaCharactersInNumber(&number);
    QString digits;
    for (const QChar c : QString::fromStdString(number)) {
        // digitValue() also maps non-ASCII decimal digits.
        const int value = c.digitValue();
        if (value >= 0) {
            digits.append(QChar(u'0' + value));
        }
    }
    return digits.right(MinMatchDigits);
}

QString PhoneNumbers::systemRegion()
{
    const QLocale::Territory territory = QLocale::system().territory();
    if (territory == QLocale::AnyTerritory) {
        return QStringLiteral("ZZ");
    }
    return QLocale::territoryToCode(territory);
}

}
