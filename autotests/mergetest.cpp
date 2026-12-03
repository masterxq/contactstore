// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "testutil.h"
#include "vcard.h"

#include <QTest>

using namespace ContactStore;

namespace
{
QByteArray card(const QList<QByteArray> &lines)
{
    QByteArray v = "BEGIN:VCARD\r\nVERSION:3.0\r\nUID:u1\r\n";
    for (const QByteArray &l : lines) {
        v += l + "\r\n";
    }
    return v + "END:VCARD\r\n";
}

QList<QByteArray> linesOf(const QByteArray &vcard, const QByteArray &name)
{
    QList<QByteArray> out;
    const QList<QByteArray> lines = vcard.split('\n');
    for (QByteArray l : lines) {
        l = l.trimmed();
        if (l.startsWith(name + ':') || l.startsWith(name + ';')) {
            out.append(l);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}
}

class MergeTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void singleProperties()
    {
        const QByteArray base = card({"FN:Anna", "N:Anna;;;;", "NOTE:old", "ORG:A"});
        // FN changed here, NOTE on the server, ORG on both sides differently.
        const QByteArray local = card({"FN:Anna Local", "N:Anna;;;;", "NOTE:old", "ORG:Local Inc"});
        const QByteArray server = card({"FN:Anna", "N:Anna;;;;", "NOTE:new", "ORG:Server Ltd", "REV:20261204T000000Z"});
        const VCard::MergeResult m = VCard::merge(base, local, server);
        QCOMPARE(linesOf(m.vcard, "FN"), QList<QByteArray>{"FN:Anna Local"});
        QCOMPARE(linesOf(m.vcard, "NOTE"), QList<QByteArray>{"NOTE:new"});
        QCOMPARE(linesOf(m.vcard, "ORG"), QList<QByteArray>{"ORG:Server Ltd"});
        QCOMPARE(linesOf(m.vcard, "REV"), QList<QByteArray>{});
        QCOMPARE(linesOf(m.vcard, "UID"), QList<QByteArray>{"UID:u1"});
        QCOMPARE(m.conflicts, QStringList{QStringLiteral("ORG: Local Inc")});
        QVERIFY(!m.sameAsServer);
        QVERIFY(m.vcard.startsWith("BEGIN:VCARD\r\nVERSION:3.0\r\n"));
        QVERIFY(m.vcard.endsWith("END:VCARD\r\n"));
    }

    void sets()
    {
        const QByteArray base = card({"FN:B", "TEL;TYPE=CELL:111", "TEL:222", "EMAIL:b@x.org"});
        // Here: 222 removed, 333 added. Server: 111 kept, 444 added, mail removed.
        const QByteArray local = card({"FN:B", "TEL;TYPE=CELL:111", "TEL:333", "EMAIL:b@x.org"});
        const QByteArray server = card({"FN:B", "TEL;TYPE=CELL:111", "TEL:222", "TEL:444"});
        const VCard::MergeResult m = VCard::merge(base, local, server);
        QCOMPARE(linesOf(m.vcard, "TEL"), (QList<QByteArray>{"TEL:333", "TEL:444", "TEL;TYPE=CELL:111"}));
        QCOMPARE(linesOf(m.vcard, "EMAIL"), QList<QByteArray>{});
        QVERIFY(m.conflicts.isEmpty());
        QVERIFY(!m.sameAsServer);
    }

    void parameterOrderDoesNotMatter()
    {
        const QByteArray base = card({"FN:C", "TEL;TYPE=CELL;TYPE=PREF:111"});
        const QByteArray local = card({"FN:C", "TEL;TYPE=CELL;TYPE=PREF:111"});
        const QByteArray server = card({"FN:C", "tel;type=pref;type=cell:111"});
        const VCard::MergeResult m = VCard::merge(base, local, server);
        QCOMPARE(linesOf(m.vcard.toUpper(), "TEL").size(), 1);
        QVERIFY(m.sameAsServer);
    }

    void unknownBase()
    {
        // Without a base both sides count as changed: sets join, single
        // values go to the server.
        const QByteArray local = card({"FN:D Local", "TEL:1"});
        const QByteArray server = card({"FN:D Server", "TEL:2"});
        const VCard::MergeResult m = VCard::merge(QByteArray(), local, server);
        QCOMPARE(linesOf(m.vcard, "FN"), QList<QByteArray>{"FN:D Server"});
        QCOMPARE(linesOf(m.vcard, "TEL"), (QList<QByteArray>{"TEL:1", "TEL:2"}));
        QCOMPARE(m.conflicts, QStringList{QStringLiteral("FN: D Local")});
    }

    void photosCompareByContent()
    {
        const QByteArray photo = TestUtil::jpeg(8, 8);
        const QByteArray base = TestUtil::withPhoto3(card({"FN:E"}), photo);
        // The same picture in vCard 4.0 form, and a NOTE added here.
        const QByteArray server = card({"FN:E", "PHOTO:data:image/jpeg;base64," + photo.toBase64()});
        const QByteArray local = TestUtil::withPhoto3(card({"FN:E", "NOTE:n"}), photo);
        const VCard::MergeResult m = VCard::merge(base, local, server);
        QVERIFY(m.conflicts.isEmpty());
        QCOMPARE(linesOf(m.vcard, "PHOTO").size(), 1);
        QVERIFY(linesOf(m.vcard, "PHOTO").at(0).startsWith("PHOTO:data:"));
        QCOMPARE(linesOf(m.vcard, "NOTE"), QList<QByteArray>{"NOTE:n"});

        // A new picture here against an unchanged one on the server.
        const QByteArray other = TestUtil::jpeg(8, 8, Qt::blue);
        const QByteArray local2 = TestUtil::withPhoto3(card({"FN:E"}), other);
        const VCard::MergeResult m2 = VCard::merge(base, local2, server);
        QVERIFY(m2.conflicts.isEmpty());
        QVERIFY(m2.vcard.contains(other.toBase64().left(40)));
    }

    void identicalChanges()
    {
        const QByteArray base = card({"FN:F", "TEL:1"});
        const QByteArray both = card({"FN:F2", "TEL:1", "TEL:2"});
        const VCard::MergeResult m = VCard::merge(base, both, both);
        QVERIFY(m.conflicts.isEmpty());
        QVERIFY(m.sameAsServer);
    }
};

QTEST_GUILESS_MAIN(MergeTest)
#include "mergetest.moc"
