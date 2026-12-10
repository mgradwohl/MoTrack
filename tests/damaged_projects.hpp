#pragma once

#include "native_files.hpp"

#include <QFile>
#include <QJsonObject>
#include <QSaveFile>
#include <QString>

#include <stdexcept>

namespace motrack::test
{

/// The identity, as stored, of the first object of a family in a version-7 body (docs/native-format.md, "state").
inline QString firstStoredObject(const QJsonObject& body, const QString& family)
{
    const auto state = body.value("state").toObject();
    for (auto entry = state.begin(); entry != state.end(); ++entry)
        if (entry.value().toObject().value("family").toString() == family)
            return entry.key();
    throw std::runtime_error("The test project stores no " + family.toStdString());
}

/// Removes one stored field of the first object of a family from a saved standalone version-7 project, and writes it
/// back with a right checksum. Opening it then finds damage that the file does not list, so MoTrack protects the file
/// (docs/native-format.md, "Missing data").
inline void removeStoredField(const QString& path, const QString& family, const QString& field)
{
    QFile input(path);
    if (!input.open(QIODevice::ReadOnly))
        throw std::runtime_error("Cannot read the test project");
    auto body = nativeBody(input.readAll());
    input.close();
    const auto key = firstStoredObject(body, family);
    auto state = body.value("state").toObject();
    auto object = state.value(key).toObject();
    auto fields = object.value("fields").toObject();
    if (!fields.contains(field))
        throw std::runtime_error("The test object does not store " + field.toStdString());
    fields.remove(field);
    object.insert("fields", fields);
    state.insert(key, object);
    body.insert("state", state);
    QSaveFile output(path);
    if (!output.open(QIODevice::WriteOnly) || output.write(sealedFile(body)) < 0 || !output.commit())
        throw std::runtime_error("Cannot write the test project");
}

/// Adds a line break to a saved version-7 project, so that its values are unchanged and its checksum no longer matches.
inline void breakChecksum(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::Append) || file.write("\n") != 1)
        throw std::runtime_error("Cannot change the test project");
}

} // namespace motrack::test
