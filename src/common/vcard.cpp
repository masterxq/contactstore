// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "vcard.h"

#include <KContacts/Addressee>
#include <KContacts/VCardConverter>

#include <QCryptographicHash>
#include <QMimeDatabase>
#include <QSet>
#include <QUuid>

#include <algorithm>

namespace ContactStore
{

namespace
{

// One property: its first physical line and the continuation lines (folded
// lines, quoted-printable soft breaks of vCard 2.1).
struct Property {
    QList<QByteArray> lines;
    QByteArray name; // upper case, without group

    QByteArray head() const // name and parameters
    {
        const QByteArray &first = lines.first();
        const int colon = first.indexOf(':');
        return colon < 0 ? first : first.left(colon);
    }
    QByteArray value() const
    {
        QByteArray v;
        for (int i = 0; i < lines.size(); ++i) {
            const QByteArray &line = lines.at(i);
            if (i == 0) {
                const int colon = line.indexOf(':');
                v += colon < 0 ? QByteArray() : line.mid(colon + 1);
            } else {
                v += (line.startsWith(' ') || line.startsWith('\t')) ? line.mid(1) : line;
            }
        }
        return v;
    }
};

QByteArray propertyName(const QByteArray &line)
{
    int end = 0;
    while (end < line.size() && line.at(end) != ';' && line.at(end) != ':') {
        ++end;
    }
    QByteArray name = line.left(end).trimmed().toUpper();
    const int dot = name.lastIndexOf('.');
    return dot < 0 ? name : name.mid(dot + 1);
}

QList<Property> properties(const QByteArray &data)
{
    QList<Property> props;
    bool quotedPrintable = false;
    const QList<QByteArray> physical = data.split('\n');
    for (QByteArray line : physical) {
        if (line.endsWith('\r')) {
            line.chop(1);
        }
        if (props.isEmpty() && line.startsWith("\xEF\xBB\xBF")) {
            line.remove(0, 3);
        }
        if (line.trimmed().isEmpty()) {
            quotedPrintable = false;
            continue;
        }
        const bool folded = line.startsWith(' ') || line.startsWith('\t');
        const bool softBreak = quotedPrintable && !props.isEmpty() && props.last().lines.last().endsWith('=');
        if (!props.isEmpty() && (folded || softBreak)) {
            props.last().lines.append(line);
            continue;
        }
        Property p;
        p.lines.append(line);
        p.name = propertyName(line);
        quotedPrintable = p.head().toUpper().contains("QUOTED-PRINTABLE");
        props.append(p);
    }
    return props;
}

QByteArray join(const QList<Property> &props)
{
    QByteArray out;
    for (const Property &p : props) {
        for (const QByteArray &line : p.lines) {
            out += line;
            out += "\r\n";
        }
    }
    return out;
}

bool isInlinePhoto(const Property &p)
{
    if (p.name != "PHOTO") {
        return false;
    }
    const QByteArray head = p.head().toUpper();
    if (head.contains("BASE64") || head.contains("ENCODING=B")) {
        return true;
    }
    return p.value().trimmed().toLower().startsWith("data:");
}

// Folds a generated line at 75 octets (ASCII content only).
QList<QByteArray> fold(const QByteArray &line)
{
    QList<QByteArray> out;
    out.append(line.left(75));
    for (qsizetype pos = 75; pos < line.size(); pos += 74) {
        out.append(' ' + line.mid(pos, 74));
    }
    return out;
}

QByteArray versionOf(const QList<Property> &props)
{
    for (const Property &p : props) {
        if (p.name == "VERSION") {
            return p.value().trimmed();
        }
    }
    return QByteArrayLiteral("3.0");
}

qsizetype indexOf(const QList<Property> &props, const char *name)
{
    for (qsizetype i = 0; i < props.size(); ++i) {
        if (props.at(i).name == name) {
            return i;
        }
    }
    return -1;
}

QString displayNameOf(const KContacts::Addressee &a)
{
    QString name = a.formattedName().trimmed();
    if (name.isEmpty()) {
        name = a.assembledName().trimmed();
    }
    if (name.isEmpty()) {
        name = a.nickName().trimmed();
    }
    if (name.isEmpty()) {
        name = a.organization().trimmed();
    }
    if (name.isEmpty()) {
        name = a.preferredEmail();
    }
    if (name.isEmpty() && !a.phoneNumbers().isEmpty()) {
        name = a.phoneNumbers().constFirst().number();
    }
    return name;
}

QString sortKeyOf(const KContacts::Addressee &a, const QString &displayName)
{
    auto join = [](const KContacts::Addressee &n) {
        QStringList parts;
        for (const QString &part : {n.givenName(), n.additionalName(), n.familyName()}) {
            if (!part.trimmed().isEmpty()) {
                parts.append(part.simplified());
            }
        }
        return parts.join(QLatin1Char(' '));
    };
    QString key = join(a);
    if (key.isEmpty() && !a.formattedName().trimmed().isEmpty()) {
        // Only a formatted name: split it as an editor would, which drops
        // the honorific prefixes and suffixes KContacts knows.
        KContacts::Addressee parsed;
        parsed.setNameFromString(a.formattedName().simplified());
        key = join(parsed);
    }
    if (key.isEmpty()) {
        key = displayName;
    }
    return key.toCaseFolded();
}

}

QString ParsedContact::primaryPhone() const
{
    for (const Phone &p : phones) {
        if (p.pref) {
            return p.raw;
        }
    }
    return phones.isEmpty() ? QString() : phones.constFirst().raw;
}

QString ParsedContact::primaryEmail() const
{
    for (const Email &e : emails) {
        if (e.pref) {
            return e.address;
        }
    }
    return emails.isEmpty() ? QString() : emails.constFirst().address;
}

namespace VCard
{

QList<QByteArray> split(const QByteArray &data)
{
    QList<QByteArray> cards;
    QList<Property> current;
    int depth = 0;
    for (const Property &p : properties(data)) {
        const QByteArray value = p.value().trimmed().toUpper();
        if (p.name == "BEGIN" && value == "VCARD") {
            ++depth;
            if (depth == 1) {
                current.clear();
            }
        }
        if (depth > 0) {
            current.append(p);
        }
        if (p.name == "END" && value == "VCARD" && depth > 0) {
            --depth;
            if (depth == 0) {
                cards.append(join(current));
            }
        }
    }
    return cards;
}

QByteArray withUid(const QByteArray &vcard, const QString &uid)
{
    QList<Property> props = properties(vcard);
    props.removeIf([](const Property &p) {
        return p.name == "UID";
    });
    Property p;
    p.name = "UID";
    p.lines = fold("UID:" + uid.toUtf8());
    qsizetype at = indexOf(props, "VERSION");
    if (at < 0) {
        at = indexOf(props, "BEGIN");
    }
    props.insert(at + 1, p);
    return join(props);
}

QByteArray withPhoto(const QByteArray &vcard, const QByteArray &photo, const QString &mime)
{
    QList<Property> props = properties(vcard);
    if (photo.isEmpty()) {
        return join(props);
    }
    props.removeIf(isInlinePhoto);
    const QByteArray version = versionOf(props);
    QByteArray line;
    if (version.startsWith("4")) {
        line = "PHOTO:data:" + mime.toLatin1() + ";base64," + photo.toBase64();
    } else {
        QByteArray type = mime.section(QLatin1Char('/'), 1).toUpper().toLatin1();
        if (type.isEmpty()) {
            type = "JPEG";
        }
        line = "PHOTO;ENCODING=" + QByteArray(version == "2.1" ? "BASE64" : "b") + ";TYPE=" + type + ':' + photo.toBase64();
    }
    Property p;
    p.name = "PHOTO";
    p.lines = fold(line);
    qsizetype end = props.size();
    for (qsizetype i = props.size() - 1; i >= 0; --i) {
        if (props.at(i).name == "END") {
            end = i;
            break;
        }
    }
    props.insert(end, p);
    QByteArray out = join(props);
    if (version == "2.1") {
        // vCard 2.1 ends a base64 value with an empty line.
        const QByteArray folded = join({p});
        out.replace(folded, QByteArray(folded + "\r\n"));
    }
    return out;
}

std::optional<ParsedContact> parse(const QByteArray &vcard)
{
    const QList<QByteArray> cards = split(vcard);
    if (cards.isEmpty()) {
        return std::nullopt;
    }
    const QByteArray card = cards.constFirst();

    QList<Property> props = properties(card);
    // Only the frame and identification: nothing to store.
    const bool hasData = std::any_of(props.cbegin(), props.cend(), [](const Property &p) {
        static const QList<QByteArray> frame = {"BEGIN", "END", "VERSION", "UID", "PRODID", "REV"};
        return !frame.contains(p.name);
    });
    if (!hasData) {
        return std::nullopt;
    }
    KContacts::VCardConverter converter;
    const KContacts::Addressee a = converter.parseVCard(card);
    if (a.isEmpty()) {
        return std::nullopt;
    }

    ParsedContact c;

    const KContacts::Picture picture = a.photo();
    if (!picture.isEmpty() && picture.isIntern()) {
        c.photo = picture.rawData();
        if (!c.photo.isEmpty()) {
            const QMimeType type = QMimeDatabase().mimeTypeForData(c.photo);
            c.photoMime = type.name().startsWith(QLatin1String("image/")) ? type.name() : QLatin1String("image/") + picture.type().toLower();
        }
    }
    // Embedded photo data lives in the photos table; photo URIs stay.
    props.removeIf(isInlinePhoto);

    // KContacts invents a UID when there is none; only the text counts.
    const qsizetype uid = indexOf(props, "UID");
    c.uid = uid < 0 ? QString() : QString::fromUtf8(props.at(uid).value().trimmed());
    c.vcard = join(props);
    if (c.uid.isEmpty()) {
        c.uid = QUuid::createUuid().toString(QUuid::WithoutBraces);
        c.vcard = withUid(c.vcard, c.uid);
    }

    c.displayName = displayNameOf(a);
    c.sortKey = sortKeyOf(a, c.displayName);

    const KContacts::PhoneNumber::List numbers = a.phoneNumbers();
    for (const KContacts::PhoneNumber &n : numbers) {
        if (n.number().trimmed().isEmpty()) {
            continue;
        }
        c.phones.append({n.number().trimmed(), int(n.type()), bool(n.type() & KContacts::PhoneNumber::Pref)});
    }
    const KContacts::Email::List mails = a.emailList();
    for (const KContacts::Email &m : mails) {
        if (m.mail().trimmed().isEmpty()) {
            continue;
        }
        c.emails.append({m.mail().trimmed(), QString::number(int(m.type())), m.isPreferred()});
    }
    return c;
}

QString foldEmail(const QString &address)
{
    return address.trimmed().toCaseFolded();
}

namespace
{
bool isMultiValued(const QByteArray &name)
{
    static const QSet<QByteArray> names = {"TEL",       "EMAIL",  "ADR",    "URL",    "IMPP",       "RELATED",         "X-SOCIALPROFILE",
                                           "MEMBER",    "KEY",    "LANG",   "CALURI", "CALADRURI",  "FBURL",           "CLIENTPIDMAP",
                                           "X-ABLABEL", "X-ABDATE", "X-ABADR", "X-ABRELATEDNAMES", "CATEGORIES"};
    return names.contains(name);
}

bool isFrame(const QByteArray &name)
{
    return name == "BEGIN" || name == "END" || name == "VERSION" || name == "UID" || name == "PRODID" || name == "REV";
}

// Comparable form of one property: parameter names and values upper case,
// sorted, the value unfolded; an embedded photo by the hash of its bytes.
QByteArray identity(const Property &p)
{
    QByteArray head = p.head();
    const int dot = head.indexOf('.');
    const int semicolon = head.indexOf(';');
    if (dot >= 0 && (semicolon < 0 || dot < semicolon)) {
        head = head.mid(dot + 1);
    }
    QList<QByteArray> params = head.toUpper().split(';');
    const QByteArray name = params.takeFirst();
    QByteArray value = p.value();
    if (isInlinePhoto(p)) {
        QByteArray data = value.trimmed();
        if (data.toLower().startsWith("data:")) {
            data = data.mid(data.indexOf(',') + 1);
        }
        value = "sha256:" + QCryptographicHash::hash(QByteArray::fromBase64(data), QCryptographicHash::Sha256).toHex();
        params.clear();
    }
    std::sort(params.begin(), params.end());
    return name + ';' + params.join(';') + ':' + value;
}

struct Card {
    QList<Property> props;
    QList<QByteArray> order; // property names in order of appearance

    explicit Card(const QByteArray &vcard)
    {
        const QList<QByteArray> cards = split(vcard);
        if (cards.isEmpty()) {
            return;
        }
        props = properties(cards.constFirst());
        for (const Property &p : std::as_const(props)) {
            if (!order.contains(p.name)) {
                order.append(p.name);
            }
        }
    }
    QList<Property> named(const QByteArray &name) const
    {
        QList<Property> out;
        for (const Property &p : props) {
            if (p.name == name) {
                out.append(p);
            }
        }
        return out;
    }
};

QList<QByteArray> identities(const QList<Property> &props)
{
    QList<QByteArray> out;
    for (const Property &p : props) {
        out.append(identity(p));
    }
    std::sort(out.begin(), out.end());
    return out;
}

QString describe(const QList<Property> &props)
{
    QStringList values;
    for (const Property &p : props) {
        values.append(isInlinePhoto(p) ? QStringLiteral("(photo)") : QString::fromUtf8(p.value()));
    }
    return values.isEmpty() ? QStringLiteral("(none)") : values.join(QStringLiteral(", "));
}
}

MergeResult merge(const QByteArray &baseText, const QByteArray &localText, const QByteArray &serverText)
{
    const Card base(baseText);
    const Card local(localText);
    const Card server(serverText);

    QList<QByteArray> names = server.order;
    for (const QByteArray &name : local.order) {
        if (!names.contains(name)) {
            names.append(name);
        }
    }

    MergeResult result;
    QList<Property> out;
    bool localLeft = false;
    for (const QByteArray &name : std::as_const(names)) {
        if (name == "END" || name == "REV") {
            continue;
        }
        const QList<Property> s = server.named(name);
        if (isFrame(name)) {
            out.append(s);
            continue;
        }
        const QList<Property> l = local.named(name);
        const QList<Property> b = base.named(name);
        if (isMultiValued(name)) {
            const QList<QByteArray> bi = identities(b);
            const QList<QByteArray> li = identities(l);
            const QList<QByteArray> si = identities(s);
            // Kept: on both sides, or new on one side. A value of the base
            // missing on either side was removed there.
            for (const Property &p : s) {
                const QByteArray id = identity(p);
                if (li.contains(id) || !bi.contains(id)) {
                    out.append(p);
                } else {
                    localLeft = true;
                }
            }
            QSet<QByteArray> taken;
            for (const Property &p : l) {
                const QByteArray id = identity(p);
                if (!si.contains(id) && !bi.contains(id) && !taken.contains(id)) {
                    out.append(p);
                    taken.insert(id);
                    localLeft = true;
                }
            }
            continue;
        }
        const QList<QByteArray> bi = identities(b);
        const QList<QByteArray> li = identities(l);
        const QList<QByteArray> si = identities(s);
        if (li == si || li == bi) {
            out.append(s);
        } else if (si == bi) {
            out.append(l);
            localLeft = true;
        } else {
            out.append(s);
            result.conflicts.append(QString::fromLatin1(name) + QStringLiteral(": ") + describe(l));
        }
    }
    Property end;
    end.name = "END";
    end.lines = {QByteArrayLiteral("END:VCARD")};
    out.append(end);
    result.vcard = join(out);
    result.sameAsServer = !localLeft;
    return result;
}

}

}
