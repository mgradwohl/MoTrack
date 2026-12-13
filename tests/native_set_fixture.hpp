#pragma once

#include "envelope_fixture.hpp"
#include "model/commands.hpp"
#include "native_file_writer.hpp"
#include "native_set_input.hpp"
#include "tracker_archive.hpp"
#include "workspace_document.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QString>
#include <QTemporaryDir>

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace motrack::test
{

// A version-8 file with one source of each kind. It is written once for all tests of a process.

inline QString setFixture(const QString& name)
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/linked-images/" + name;
}

inline QByteArray readAll(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("(cannot be read)");
}

inline void writeAll(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size())
    {
        throw std::runtime_error("The test could not write " + path.toStdString());
    }
}

/// The experiments of the file, by their number in `numbered`.
enum SetExperimentNumber : std::uint8_t
{
    FirstMember = 1, ///< Of the group. It has no tab.
    SecondMember,    ///< The first tab.
    Linked,          ///< The third tab, with a link to pictures.
    Stored,          ///< The second tab, and selected. Its picture is in the file.
    Hidden           ///< The last source, with the same stored picture and no tab.
};

inline const QByteArray& storedPicture()
{
    static const QByteArray bytes("The bytes of a stored picture.");
    return bytes;
}

inline ArchiveGroup twoMembers(const QUuid& id, const QUuid& first, const QUuid& second)
{
    const auto archive = std::make_shared<const TrackerArchive>(TrackerArchive::open(setFixture("multitab-images.trz")));
    ArchiveGroup group{.id = id, .archive = archive, .members = {}};
    for (const auto& [member, name] : {std::pair(first, "experiment.trk"), std::pair(second, "second.trk")})
    {
        auto document = importTrackerDocument(archive->projectPath(name));
        archive->resolveMedia(document.project, name);
        document.archivePayload = archive;
        document.archiveMember = name;
        group.members.push_back({.id = member, .member = name, .document = std::move(document)});
    }
    return group;
}

inline StandaloneToSave withStoredPicture(int number)
{
    auto document = importTrackerDocument(QString::fromUtf8(MOTRACK_FIXTURES) + "/native/baseline.trk");
    document.project = model::resolveArchiveMedia(std::move(document.project), {std::string("picture.png")});
    return {.id = numbered(number),
            .document = std::move(document),
            .mediaProjectPath = setFixture("linked-images.trk"),
            .inside = std::vector<StoredReference>{{.media = 0, .name = "picture.png"}}};
}

inline QByteArray makeSetFile()
{
    const QTemporaryDir folder;
    const auto picture = folder.filePath("picture.png");
    writeAll(picture, storedPicture());
    NativeSave save;
    save.destination = folder.filePath("Lesson.motrack");
    save.media.emplace_back(LocalMedia{.path = picture});
    save.sources.emplace_back(GroupToSave{.group = twoMembers(numbered(0), numbered(FirstMember), numbered(SecondMember)), .inside = {}});
    save.sources.emplace_back(withStoredPicture(Stored));
    const auto linked = setFixture("linked-images.trk");
    save.sources.emplace_back(
        StandaloneToSave{.id = numbered(Linked), .document = importTrackerDocument(linked), .mediaProjectPath = linked, .inside = {}});
    save.sources.emplace_back(withStoredPicture(Hidden));
    save.view = {.shown = {numbered(SecondMember), numbered(Stored), numbered(Linked)}, .selected = numbered(Stored)};
    NativeWriteOptions options;
    options.checkLocal = [](int, const QString&, QFileDevice&)
    {
        return LocalMediaAnswer::Same;
    };
    const auto path = folder.filePath("output");
    QFile output(path);
    if (!output.open(QIODevice::ReadWrite | QIODevice::NewOnly | QIODevice::Unbuffered))
    {
        throw std::runtime_error("The test could not create its file.");
    }
    std::ignore = writeNativeFile(output, save, options);
    output.close();
    return readAll(path);
}

inline const QByteArray& setFileBytes()
{
    static const auto bytes = makeSetFile();
    return bytes;
}

/// The same file with one other byte in the Tracker archive, so that the group is damaged.
inline QByteArray withDamagedGroup()
{
    auto bytes = setFileBytes();
    const auto archive = readAll(setFixture("multitab-images.trz"));
    const auto at = bytes.indexOf(archive);
    if (at < 0)
    {
        throw std::runtime_error("The test file has no archive.");
    }
    const auto changed = at + archive.size() / 2;
    bytes[changed] = static_cast<char>(bytes.at(changed) ^ 1);
    return bytes;
}

} // namespace motrack::test
