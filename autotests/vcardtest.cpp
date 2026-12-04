// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "testutil.h"
#include "vcard.h"

#include <KContacts/VCardConverter>

#include <QTest>

using namespace ContactStore;

class VCardTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void fields()
    {
        const QByteArray in =
            "BEGIN:VCARD\nVERSION:3.0\nN:Doe;Jane;;;\nFN:Jane Doe\nUID:u-1\n"
            "TEL;TYPE=HOME:030 111\nTEL;TYPE=CELL,PREF:0171 222\n"
            "EMAIL;TYPE=WORK:jane@example.org\nEMAIL;TYPE=PREF:JD@Example.org\n"
            "X-CUSTOM;FOO=bar:kept\nEND:VCARD\n";
        const auto c = VCard::parse(in);
        QVERIFY(c);
        QCOMPARE(c->uid, QStringLiteral("u-1"));
        QCOMPARE(c->displayName, QStringLiteral("Jane Doe"));
        QCOMPARE(c->sortKey, QStringLiteral("jane doe"));
        QCOMPARE(c->phones.size(), 2);
        QCOMPARE(c->phones.at(0).raw, QStringLiteral("030 111"));
        QCOMPARE(c->primaryPhone(), QStringLiteral("0171 222"));
        QCOMPARE(c->emails.size(), 2);
        QCOMPARE(c->primaryEmail(), QStringLiteral("JD@Example.org"));
        QCOMPARE(VCard::foldEmail(c->primaryEmail()), QStringLiteral("jd@example.org"));
        // Text kept as given (line ends normalised), unknown properties included.
        QVERIFY(c->vcard.contains("X-CUSTOM;FOO=bar:kept\r\n"));
        QVERIFY(c->vcard.startsWith("BEGIN:VCARD\r\nVERSION:3.0\r\n"));
        QVERIFY(c->photo.isEmpty());
    }

    void nameFallbacks()
    {
        QCOMPARE(VCard::parse("BEGIN:VCARD\r\nVERSION:3.0\r\nN:Doe;John;;;\r\nEND:VCARD\r\n")->displayName, QStringLiteral("John Doe"));
        QCOMPARE(VCard::parse("BEGIN:VCARD\r\nVERSION:3.0\r\nORG:ACME\r\nEND:VCARD\r\n")->displayName, QStringLiteral("ACME"));
        QCOMPARE(VCard::parse("BEGIN:VCARD\r\nVERSION:3.0\r\nTEL:0301234\r\nEND:VCARD\r\n")->displayName, QStringLiteral("0301234"));
    }

    void sortKey()
    {
        auto key = [](const QByteArray &lines) {
            return VCard::parse("BEGIN:VCARD\r\nVERSION:3.0\r\n" + lines + "END:VCARD\r\n")->sortKey;
        };
        // Given name first, without the honorific prefix and suffix.
        QCOMPARE(key("N:Huber;Anna;Maria;Professor;MSc\r\nFN:Professor Anna Maria Huber MSc\r\n"), QStringLiteral("anna maria huber"));
        QCOMPARE(key("N:Huber;;;;\r\nFN:Dr. Huber\r\n"), QStringLiteral("huber"));
        // Only a formatted name: split as an editor would.
        QCOMPARE(key("FN:Dr. Hans Müller\r\n"), QStringLiteral("hans müller"));
        // No name: the display name.
        QCOMPARE(key("ORG:Bäckerei Sonne\r\n"), QStringLiteral("bäckerei sonne"));
        QCOMPARE(key("N:;;;;\r\nORG:Werkstatt\r\n"), QStringLiteral("werkstatt"));
    }

    void invalid()
    {
        QVERIFY(!VCard::parse(""));
        QVERIFY(!VCard::parse("hello"));
        QVERIFY(!VCard::parse("BEGIN:VCARD\r\nVERSION:3.0\r\nUID:only\r\nEND:VCARD\r\n"));
    }

    void uidGenerated()
    {
        const auto c = VCard::parse(TestUtil::card(QStringLiteral("A")));
        QVERIFY(c);
        QVERIFY(!c->uid.isEmpty());
        QVERIFY(c->vcard.contains("\r\nUID:" + c->uid.toUtf8() + "\r\n"));
        const auto again = VCard::parse(c->vcard);
        QCOMPARE(again->uid, c->uid);
    }

    void withUid()
    {
        const QByteArray out = VCard::withUid(TestUtil::card(QStringLiteral("A"), {}, {}, QStringLiteral("old")), QStringLiteral("new"));
        QVERIFY(!out.contains("UID:old"));
        QCOMPARE(out.count("UID:"), 1);
        QCOMPARE(VCard::parse(out)->uid, QStringLiteral("new"));
    }

    void photo_data()
    {
        QTest::addColumn<QByteArray>("version");
        QTest::newRow("2.1") << QByteArray("2.1");
        QTest::newRow("3.0") << QByteArray("3.0");
        QTest::newRow("4.0") << QByteArray("4.0");
    }
    void photo()
    {
        QFETCH(QByteArray, version);
        const QByteArray jpeg = TestUtil::jpeg(40, 30);
        KContacts::Addressee a;
        a.setFormattedName(QStringLiteral("Photo Person"));
        a.setUid(QStringLiteral("p-1"));
        KContacts::Picture picture;
        picture.setRawData(jpeg, QStringLiteral("jpeg"));
        a.setPhoto(picture);
        KContacts::VCardConverter converter;
        QByteArray in;
        if (version == "2.1") {
            // KContacts writes vCard 2.1 photos unencoded, so build this one by hand.
            in = "BEGIN:VCARD\r\nVERSION:2.1\r\nFN:Photo Person\r\nUID:p-1\r\nPHOTO;ENCODING=BASE64;TYPE=JPEG:\r\n";
            const QByteArray b64 = jpeg.toBase64();
            for (int i = 0; i < b64.size(); i += 72) {
                in += "  " + b64.mid(i, 72) + "\r\n";
            }
            in += "\r\nEND:VCARD\r\n";
        } else {
            in = converter.exportVCard(a, version == "4.0" ? KContacts::VCardConverter::v4_0 : KContacts::VCardConverter::v3_0);
        }
        QVERIFY(in.contains("PHOTO"));

        const auto c = VCard::parse(in);
        QVERIFY(c);
        QCOMPARE(c->photo, jpeg);
        QCOMPARE(c->photoMime, QStringLiteral("image/jpeg"));
        QVERIFY(!c->vcard.contains("PHOTO"));
        QVERIFY(c->vcard.size() < 400);

        // Export: the photo goes back in, and any vCard reader gets the bytes.
        const QByteArray out = VCard::withPhoto(c->vcard, c->photo, c->photoMime);
        const KContacts::Addressee back = converter.parseVCard(out);
        QCOMPARE(back.formattedName(), QStringLiteral("Photo Person"));
        QCOMPARE(back.uid(), QStringLiteral("p-1"));
        QCOMPARE(back.photo().rawData(), jpeg);
        const auto reparsed = VCard::parse(out);
        QCOMPARE(reparsed->photo, jpeg);
        for (const QByteArray &line : out.split('\n')) {
            QVERIFY2(line.size() <= 76, line.constData());
        }
    }

    void photoUriKept()
    {
        const QByteArray in = "BEGIN:VCARD\r\nVERSION:3.0\r\nFN:U\r\nPHOTO;VALUE=uri:https://example.org/u.jpg\r\nEND:VCARD\r\n";
        const auto c = VCard::parse(in);
        QVERIFY(c);
        QVERIFY(c->photo.isEmpty());
        QVERIFY(c->vcard.contains("PHOTO;VALUE=uri:https://example.org/u.jpg"));
    }

    void split()
    {
        const QByteArray two = TestUtil::card(QStringLiteral("One")) + "\r\n" + TestUtil::card(QStringLiteral("Two"));
        const QList<QByteArray> cards = VCard::split(two);
        QCOMPARE(cards.size(), 2);
        QCOMPARE(VCard::parse(cards.at(1))->displayName, QStringLiteral("Two"));
        QCOMPARE(VCard::split("junk").size(), 0);
    }

    void quotedPrintable()
    {
        const QByteArray in =
            "BEGIN:VCARD\r\nVERSION:2.1\r\nN;CHARSET=UTF-8;ENCODING=QUOTED-PRINTABLE:M=C3=BCller;J=\r\nan;;;\r\n"
            "TEL;CELL:0171 1\r\nEND:VCARD\r\n";
        const auto c = VCard::parse(in);
        QVERIFY(c);
        QCOMPARE(c->displayName, QStringLiteral("Jan Müller"));
        // The soft break stays part of the N property.
        QVERIFY(c->vcard.contains("J=\r\nan;;;\r\n"));
        QCOMPARE(VCard::parse(c->vcard)->displayName, QStringLiteral("Jan Müller"));
    }
};

QTEST_GUILESS_MAIN(VCardTest)
#include "vcardtest.moc"
