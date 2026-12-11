#pragma once

#include "native_checksum.hpp"
#include "native_document.hpp"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <memory>

namespace motrack::test
{

/// The JSON object of a native file without its checksum, which a change to the object would make wrong.
inline QJsonObject nativeBody(const QByteArray& json)
{
    auto object = QJsonDocument::fromJson(json).object();
    object.remove("checksum");
    return object;
}

/// The JSON bytes of a version-7 file with a right checksum, so that a test of other damage does not test a mismatch.
inline QByteArray sealedFile(const QJsonObject& body, const std::shared_ptr<const TrackerArchive>& archive = {})
{
    return detail::sealNativeJson(detail::nativeJson(body), archive.get());
}

} // namespace motrack::test
