// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QBuffer>
#include <QByteArray>
#include <QColor>
#include <QImage>
#include <QString>

namespace TestUtil
{

inline QByteArray jpeg(int width, int height, QColor color = Qt::red)
{
    QImage image(width, height, QImage::Format_RGB32);
    image.fill(color);
    QByteArray out;
    QBuffer buffer(&out);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "JPEG", 90);
    return out;
}

inline QByteArray card(const QString &name, const QString &phone = QString(), const QString &email = QString(), const QString &uid = QString())
{
    QByteArray v = "BEGIN:VCARD\r\nVERSION:3.0\r\nFN:" + name.toUtf8() + "\r\nN:" + name.toUtf8() + ";;;;\r\n";
    if (!uid.isEmpty()) {
        v += "UID:" + uid.toUtf8() + "\r\n";
    }
    if (!phone.isEmpty()) {
        v += "TEL;TYPE=CELL:" + phone.toUtf8() + "\r\n";
    }
    if (!email.isEmpty()) {
        v += "EMAIL;TYPE=INTERNET:" + email.toUtf8() + "\r\n";
    }
    v += "END:VCARD\r\n";
    return v;
}

inline QByteArray withPhoto3(const QByteArray &card, const QByteArray &photo)
{
    QByteArray line = "PHOTO;ENCODING=b;TYPE=JPEG:" + photo.toBase64();
    QByteArray folded = line.left(75);
    for (int i = 75; i < line.size(); i += 74) {
        folded += "\r\n " + line.mid(i, 74);
    }
    QByteArray out = card;
    out.replace("END:VCARD", folded + "\r\nEND:VCARD");
    return out;
}

}
