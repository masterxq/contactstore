// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "phone.h"

#include <QTest>

using namespace ContactStore;

class PhoneTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void e164_data()
    {
        QTest::addColumn<QString>("region");
        QTest::addColumn<QString>("raw");
        QTest::addColumn<QString>("e164");
        QTest::newRow("national") << "DE" << "030 1234567" << "+49301234567";
        QTest::newRow("mobile spaced") << "DE" << "0171 / 123 45 67" << "+491711234567";
        QTest::newRow("international") << "DE" << "+33 1 23 45 67 89" << "+33123456789";
        QTest::newRow("00 prefix") << "DE" << "0033 1 23 45 67 89" << "+33123456789";
        QTest::newRow("other region") << "FR" << "01 23 45 67 89" << "+33123456789";
        QTest::newRow("no region, intl") << "" << "+49 30 1234567" << "+49301234567";
        QTest::newRow("no region, national") << "" << "030 1234567" << "";
        QTest::newRow("garbage") << "DE" << "hello" << "";
    }
    void e164()
    {
        QFETCH(QString, region);
        QFETCH(QString, raw);
        QFETCH(QString, e164);
        QCOMPARE(PhoneNumbers(region).e164(raw), e164);
    }

    void minMatch()
    {
        QCOMPARE(PhoneNumbers::minMatch(QStringLiteral("+49 (30) 123-4567")), QStringLiteral("1234567"));
        QCOMPARE(PhoneNumbers::minMatch(QStringLiteral("112")), QStringLiteral("112"));
        QCOMPARE(PhoneNumbers::minMatch(QStringLiteral("1-800-FLOWERS")), QStringLiteral("3569377"));
        QCOMPARE(PhoneNumbers::minMatch(QString()), QString());
    }

    void matches()
    {
        const PhoneNumbers de(QStringLiteral("DE"));
        QVERIFY(de.matches(QStringLiteral("030 1234567"), QStringLiteral("+49 30 1234567")));
        QVERIFY(de.matches(QStringLiteral("1234567"), QStringLiteral("+49 30 1234567")));
        QVERIFY(!de.matches(QStringLiteral("+33 30 1234567"), QStringLiteral("+49 30 1234567")));
        QVERIFY(!de.matches(QStringLiteral("030 7654321"), QStringLiteral("030 1234567")));
    }
};

QTEST_GUILESS_MAIN(PhoneTest)
#include "phonetest.moc"
