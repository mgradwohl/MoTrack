#pragma once

#include "native_envelope.hpp"

#include <QByteArray>
#include <QByteArrayView>
#include <QCryptographicHash>
#include <QUuid>

namespace motrack::test
{

/// A valid ID for each number from 0.
inline QUuid numbered(int number)
{
    return {static_cast<uint>(number) + 1U, 0, 0x4000, 0x80, 0, 0, 0, 0, 0, 0, 1};
}

inline QByteArray sha256(QByteArrayView bytes)
{
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
}

inline QByteArray mediaBytes(qint64 size)
{
    QByteArray bytes(size, Qt::Uninitialized);
    for (qsizetype i = 0; i < bytes.size(); ++i)
    {
        bytes[i] = static_cast<char>(i % 251);
    }
    return bytes;
}

inline MediaRecord recordOf(const QByteArray& bytes)
{
    MediaRecord record{.size = bytes.size(), .digest = {}, .blocks = {}};
    for (qsizetype at = 0; at < bytes.size(); at += MEDIA_BLOCK_BYTES)
    {
        record.blocks += sha256(QByteArrayView(bytes).sliced(at, qMin(MEDIA_BLOCK_BYTES, bytes.size() - at)));
    }
    record.digest = mediaDigest(record.size, record.blocks);
    return record;
}

} // namespace motrack::test
