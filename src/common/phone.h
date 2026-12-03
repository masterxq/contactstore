// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QString>

namespace ContactStore
{

/*
 * Phone number normalisation with libphonenumber. Numbers without a country
 * code are read in the home region (ISO 3166-1 alpha-2, e.g. "DE").
 */
class PhoneNumbers
{
public:
    // Number of trailing digits compared when a number has no E.164 form or
    // the E.164 forms differ (same as Android's phone_lookup).
    static constexpr int MinMatchDigits = 7;

    explicit PhoneNumbers(const QString &region);

    QString region() const
    {
        return m_region;
    }

    // E.164 form ("+4930123456"), empty if the number cannot be parsed or is
    // not a possible number (short codes, garbage).
    QString e164(const QString &raw) const;

    // libphonenumber's match of two numbers, at least the national
    // significant number of the shorter one must agree.
    bool matches(const QString &a, const QString &b) const;

    // The last MinMatchDigits digits (letters mapped to keypad digits).
    static QString minMatch(const QString &raw);

    // Region of the system locale, "ZZ" if there is none.
    static QString systemRegion();

private:
    QString m_region;
};

}
