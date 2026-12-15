// The writer of a version-8 file's content (#467): what it writes opens as exactly what was given, and a file that is
// not finished is never taken for one that is.

// libarchive's Windows headers, which archive_fixture.hpp includes, would otherwise define min and max macros.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "native_file_writer.hpp"

#include "archive_fixture.hpp"
#include "container_fixture.hpp"
#include "container_writer.hpp"
#include "envelope_fixture.hpp"
#include "file_stamps.hpp"
#include "filesystem_path.hpp"
#include "legacy_project.hpp"
#include "local_media_path.hpp"
#include "model/commands.hpp"
#include "native_container.hpp"
#include "native_document.hpp"
#include "native_files.hpp"
#include "native_sources.hpp"
#include "stored_media.hpp"
#include "tracker_archive.hpp"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace
{

using namespace motrack::test;
using motrack::ArchiveGroup;
using motrack::CheckedNativeFile;
using motrack::LocalMediaAnswer;
using motrack::MediaRecord;
using motrack::NativeSave;
using motrack::NativeWriteError;
using motrack::NativeWriteOptions;
using motrack::StoredReference;
using motrack::TrackerArchive;
using motrack::WorkspaceDocument;
using motrack::detail::NativeWriting;
using Failure = motrack::NativeWriteFailure;

constexpr qint64 BLOCK_SIZE = motrack::MEDIA_BLOCK_BYTES;
constexpr auto OUTPUT_MODE = QIODevice::ReadWrite | QIODevice::Unbuffered;
/// Some tests save once for each moment at which something can fail. On Windows, where many small files take 10 to 30 times
/// as long, they try only some of the moments, which are others in each kind of work. The rules are the same there.
#ifdef Q_OS_WIN
constexpr int MOMENT_STEP = 7;
#else
constexpr int MOMENT_STEP = 1;
#endif

// Nobody but the writer can make one.
static_assert(!std::is_default_constructible_v<CheckedNativeFile>);
static_assert(!std::is_aggregate_v<CheckedNativeFile>);

QString fixture(const QString& name)
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + '/' + name;
}

const QString& multitabPath()
{
    static const auto path = fixture("../corpus/fixtures/linked-images/multitab-images.trz");
    return path;
}

QByteArray bytesOf(const QString& path)
{
    QFile file(path);
    EXPECT_TRUE(file.open(QIODevice::ReadOnly)) << path.toStdString();
    return file.readAll();
}

void writeBytes(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly)) << path.toStdString();
    ASSERT_EQ(file.write(bytes), bytes.size());
}

/// Bytes that differ for each `value`, also within a block.
QByteArray content(qint64 size, int value)
{
    auto bytes = mediaBytes(size);
    for (qsizetype i = 0; i < bytes.size(); i += 1000)
    {
        bytes[i] = static_cast<char>(value);
    }
    return bytes;
}

WorkspaceDocument linkedDocument()
{
    return motrack::importTrackerDocument(fixture("native/baseline.trk"));
}

WorkspaceDocument documentWith(const std::vector<std::string>& references)
{
    auto document = linkedDocument();
    document.project = motrack::model::resolveArchiveMedia(std::move(document.project), references);
    return document;
}

std::shared_ptr<const TrackerArchive> openArchive(const QString& path)
{
    return std::make_shared<const TrackerArchive>(TrackerArchive::open(path));
}

WorkspaceDocument memberOf(const std::shared_ptr<const TrackerArchive>& archive, const QString& member)
{
    auto document = motrack::importTrackerDocument(archive->projectPath(member));
    archive->resolveMedia(document.project, member);
    document.archivePayload = archive;
    document.archiveMember = member.toStdString();
    return document;
}

ArchiveGroup multitabGroup(const std::shared_ptr<const TrackerArchive>& archive)
{
    auto group = motrack::makeArchiveGroup(memberOf(archive, "second.trk"));
    std::ignore = motrack::appendArchiveGroupDocument(group, memberOf(archive, "experiment.trk"));
    return group;
}

/// A file whose calls can fail or be short.
class TestFile final : public QFile
{
  public:
    using QFile::QFile;

    int writes = 0;
    int reads = 0;
    qint64 mostWritten = (std::numeric_limits<qint64>::max)();
    std::function<void()> beforeWrite;
    std::function<void()> beforeRead;
    int failWrite = 0; ///< The number of the write that fails, from 1.
    int failRead = 0;
    int fullError = 0; ///< What the system says about it.
    int callsAfterFailure = 0;
    int errorWithCount = 0; ///< The number of the write after which the file has an error, though all bytes were written.

  protected:
    qint64 writeData(const char* data, qint64 size) override
    {
        ++writes;
        if (beforeWrite)
        {
            beforeWrite();
        }
        if (failWrite > 0 && writes >= failWrite)
        {
            callsAfterFailure += writes > failWrite ? 1 : 0;
            setErrorString("The test says no.");
            if (fullError != 0)
            {
#ifdef Q_OS_WIN
                SetLastError(static_cast<DWORD>(fullError));
#else
                errno = fullError;
#endif
            }
            return -1;
        }
        const auto count = QFile::writeData(data, (std::min)(size, mostWritten));
        if (writes == errorWithCount)
        {
            EXPECT_FALSE(rename(fileName())); // It only sets the error.
        }
        return count;
    }
    qint64 readData(char* data, qint64 size) override
    {
        ++reads;
        if (beforeRead)
        {
            beforeRead();
        }
        return failRead > 0 && reads == failRead ? -1 : QFile::readData(data, size);
    }
};

/// A save in a folder of its own.
struct Saving
{
    Saving()
    {
        save.destination = folder.filePath("target.motrack");
        options.checkLocal = [](int, const QString&, QFileDevice&)
        {
            return LocalMediaAnswer::Same;
        };
    }

    QTemporaryDir folder;
    NativeSave save;
    NativeWriteOptions options;
    NativeWriting writing;
    std::atomic_bool cancelled{false};
    int nextId = 1;

    [[nodiscard]] QString path() const
    {
        return folder.filePath("new-file");
    }
    /// Writes a file and adds it as local media.
    int addFile(const QString& name, const QByteArray& bytes)
    {
        const auto file = folder.filePath(name);
        QDir().mkpath(QFileInfo(file).path());
        writeBytes(file, bytes);
        return addMedia(motrack::LocalMedia{.path = file});
    }
    int addMedia(motrack::MediaToSave media)
    {
        save.media.push_back(std::move(media));
        return static_cast<int>(save.media.size()) - 1;
    }
    QUuid add(WorkspaceDocument document, motrack::MediaInside inside = {})
    {
        const auto id = numbered(nextId++);
        save.sources.emplace_back(motrack::StandaloneToSave{
            .id = id, .document = std::move(document), .mediaProjectPath = folder.filePath("source.trk"), .inside = std::move(inside)});
        save.view.shown.push_back(id);
        return id;
    }
    QUuid addStored(const std::vector<StoredReference>& references)
    {
        return add(documentWith(std::vector<std::string>(references.size(), "old.png")), references);
    }
    QUuid addGroup(ArchiveGroup group, std::vector<motrack::MediaInside> inside = {})
    {
        const auto id = group.id;
        save.view.shown.push_back(group.members.front().id);
        save.sources.emplace_back(motrack::GroupToSave{.group = std::move(group), .inside = std::move(inside)});
        return id;
    }
    CheckedNativeFile write(QFileDevice& output)
    {
        return motrack::detail::writeNativeFile(output, save, options, writing, &cancelled);
    }
    CheckedNativeFile write()
    {
        QFile::remove(path());
        QFile output(path());
        EXPECT_TRUE(output.open(OUTPUT_MODE));
        return write(output);
    }
    /// Writes, and expects this error and an empty file.
    void expectError(Failure failure, const std::string& part, std::optional<int> media = {})
    {
        QFile::remove(path());
        QFile output(path());
        ASSERT_TRUE(output.open(OUTPUT_MODE));
        expectError(output, failure, part, media);
    }
    void expectError(QFile& output, Failure failure, const std::string& part, std::optional<int> media = {})
    {
        try
        {
            std::ignore = write(output);
            ADD_FAILURE() << "It was written.";
        }
        catch (const NativeWriteError& error)
        {
            EXPECT_EQ(error.failure(), failure) << error.what();
            EXPECT_NE(std::string(error.what()).find(part), std::string::npos) << error.what();
            EXPECT_EQ(error.media(), media) << error.what();
        }
        EXPECT_EQ(output.size(), 0);
    }
    /// What a window would open now.
    [[nodiscard]] motrack::NativeSources read() const
    {
        return motrack::readNativeSources(path());
    }
    [[nodiscard]] motrack::OpenedStoredMedia openMedia(const std::vector<StoredReference>& references) const
    {
        const auto opened = read();
        std::vector<motrack::ExpectedMedia> wanted;
        wanted.reserve(references.size());
        for (const auto& reference : references)
        {
            wanted.push_back({.record = opened.media.at(static_cast<std::size_t>(reference.media)), .name = reference.name});
        }
        return motrack::openStoredMedia(path(), opened.saveId, wanted);
    }
};

std::vector<StoredReference> storedOf(const motrack::NativeSources& file, std::size_t source, std::size_t experiment = 0)
{
    return file.sources.at(source).experiments.at(experiment).stored.value_or(std::vector<StoredReference>{});
}

const WorkspaceDocument& documentOf(const motrack::NativeSources& file, std::size_t source)
{
    return std::get<WorkspaceDocument>(file.sources.at(source).content);
}

/// The entries in their order, as libarchive reads them, with the checks of the CRC-32 values.
std::vector<std::pair<std::string, QByteArray>> entriesOf(const QString& path)
{
    const motrack::ScopedUtf8ThreadLocale locale;
    std::vector<std::pair<std::string, QByteArray>> result;
    const std::unique_ptr<archive, decltype(&archive_read_free)> reader(archive_read_new(), &archive_read_free);
    auto bytes = bytesOf(path);
    EXPECT_EQ(archive_read_support_format_zip_seekable(reader.get()), ARCHIVE_OK);
    EXPECT_EQ(archive_read_open_memory(reader.get(), bytes.data(), static_cast<std::size_t>(bytes.size())), ARCHIVE_OK);
    archive_entry* entry = nullptr;
    while (archive_read_next_header(reader.get(), &entry) == ARCHIVE_OK)
    {
        QByteArray part(archive_entry_size(entry), Qt::Uninitialized);
        EXPECT_EQ(archive_read_data(reader.get(), part.data(), static_cast<std::size_t>(part.size())), part.size());
        char end = 0;
        EXPECT_EQ(archive_read_data(reader.get(), &end, 1), 0) << archive_error_string(reader.get());
        result.emplace_back(archive_entry_pathname_utf8(entry), part);
    }
    return result;
}

/// Linked, archived, grouped and stored media, with one picture in two experiments, and media that was left out.
struct Mixed
{
    Saving saving;
    QByteArray first = content(BLOCK_SIZE + 17, 1);
    QByteArray second = content(BLOCK_SIZE + 17, 2);
    QByteArray old = content((2 * BLOCK_SIZE), 3);
    MediaRecord lost = motrack::mediaLeftOut(recordOf(content(BLOCK_SIZE + 17, 4)));
    std::shared_ptr<const TrackerArchive> archive = openArchive(multitabPath());
    std::shared_ptr<const TrackerArchive> again = openArchive(multitabPath());
    ArchiveGroup group = multitabGroup(archive);

    Mixed()
    {
        // An earlier project with media, from which some is taken.
        Saving earlier;
        earlier.addStored({{.media = earlier.addFile("old.avi", old), .name = "old.avi"}});
        std::ignore = earlier.write();
        auto opened = earlier.openMedia({{.media = 0, .name = "old.avi"}});
        EXPECT_EQ(opened.state, motrack::StoredMediaState::SameVersion);
        QFile::rename(earlier.path(), saving.folder.filePath("earlier.motrack"));
        opened = openEarlier();

        const auto a = saving.addFile("pictures/a.png", first);
        const auto b = saving.addFile(QString::fromUtf8("pictures/\xE5\x86\x99\xE7\x9C\x9F b.png"), second);
        const auto copy = saving.addFile("elsewhere/copy of a.png", first);
        const auto inProject =
            saving.addMedia(motrack::MediaInProject{.media = std::shared_ptr<motrack::StoredMedia>(std::move(opened.media.at(0)))});
        const auto out = saving.addMedia(motrack::MediaLeftOut{.record = lost});
        writeBytes(saving.folder.filePath("linked.png"), "linked");

        saving.addStored({{.media = a, .name = "a.png"},
                          {.media = b, .name = QString::fromUtf8("\xE5\x86\x99\xE7\x9C\x9F b.png")},
                          {.media = a, .name = "a.png"}});
        saving.add(documentWith({"linked.png"}));
        saving.addGroup(group);
        saving.addStored({{.media = copy, .name = "copy of a.png"}});
        saving.add(memberOf(again, "second.trk"));
        saving.addStored({{.media = inProject, .name = "old.avi"}});
        saving.addStored({{.media = out, .name = "lost.avi"}});
        // An experiment with an archive of its own, and stored media all the same.
        saving.add(memberOf(again, "experiment.trk"), std::vector<StoredReference>(referencesOf(again), {.media = b, .name = "b.png"}));
        saving.save.view.selected = saving.save.view.shown.at(1);
    }

    static std::size_t referencesOf(const std::shared_ptr<const TrackerArchive>& archive)
    {
        return memberOf(archive, "experiment.trk").project.media().references.size();
    }
    [[nodiscard]] motrack::OpenedStoredMedia openEarlier() const
    {
        const auto path = saving.folder.filePath("earlier.motrack");
        const auto file = motrack::readNativeSources(path);
        const std::vector<motrack::ExpectedMedia> wanted{{.record = file.media.at(0), .name = "old.avi"}};
        return motrack::openStoredMedia(path, file.saveId, wanted);
    }
    /// The device of the earlier project is used up by a save that failed while it was read.
    void renewStored()
    {
        saving.save.media.at(3) =
            motrack::MediaInProject{.media = std::shared_ptr<motrack::StoredMedia>(std::move(openEarlier().media.at(0)))};
    }
};

TEST(NativeFileWriter, AFileWithEveryKindOfMediaOpensAsItWasGiven)
{
    Mixed mixed;
    auto& saving = mixed.saving;
    const auto written = saving.write();
    const auto opened = saving.read();
    EXPECT_TRUE(opened.verified);
    EXPECT_FALSE(opened.mustProtect);
    EXPECT_EQ(opened.contents, written.contents());
    EXPECT_EQ(opened.saveId, written.contents().saveId);
    EXPECT_FALSE(opened.saveId.isNull());
    EXPECT_EQ(opened.view, saving.save.view);
    EXPECT_EQ(opened.media, written.media());
    EXPECT_EQ(opened.contents.archiveDigests, std::vector(3, mixed.archive->sourceDigest()));

    // The third file has the bytes of the first one.
    EXPECT_EQ(opened.media, (std::vector{recordOf(mixed.first), recordOf(mixed.second), recordOf(mixed.old), mixed.lost}));
    EXPECT_EQ(written.recordOf(), (std::vector<std::optional<int>>{0, 1, 0, 2, 3}));

    ASSERT_EQ(opened.sources.size(), 8U);
    const auto japanese = QString::fromUtf8("\xE5\x86\x99\xE7\x9C\x9F b.png");
    EXPECT_EQ(storedOf(opened, 0),
              (std::vector<StoredReference>{{.media = 0, .name = "a.png"}, {.media = 1, .name = japanese}, {.media = 0, .name = "a.png"}}));
    EXPECT_FALSE(opened.sources[1].experiments.at(0).stored);
    EXPECT_EQ(documentOf(opened, 1).project.media().references, std::vector<std::string>{"linked.png"});
    const auto& group = std::get<ArchiveGroup>(opened.sources[2].content);
    EXPECT_EQ(group.id, mixed.group.id);
    ASSERT_EQ(group.members.size(), 2U);
    EXPECT_EQ(group.members[1].id, mixed.group.members[1].id);
    EXPECT_EQ(group.members[1].member, "experiment.trk");
    EXPECT_EQ(storedOf(opened, 3), (std::vector<StoredReference>{{.media = 0, .name = "copy of a.png"}}));
    EXPECT_EQ(documentOf(opened, 4).archiveMember, "second.trk");
    EXPECT_EQ(storedOf(opened, 5), (std::vector<StoredReference>{{.media = 2, .name = "old.avi"}}));
    EXPECT_EQ(storedOf(opened, 6), (std::vector<StoredReference>{{.media = 3, .name = "lost.avi"}}));
    EXPECT_TRUE(documentOf(opened, 7).archivePayload);

    // What a session adopts.
    ASSERT_EQ(written.experiments().size(), 9U);
    EXPECT_EQ(written.experiments()[0].stored, storedOf(opened, 0));
    EXPECT_EQ(written.experiments()[0].references, documentOf(opened, 0).project.media().references);
    EXPECT_EQ(written.experiments()[1].references, std::vector<std::string>{"linked.png"});
    EXPECT_EQ(written.experiments()[3].id, mixed.group.members[1].id);
    EXPECT_FALSE(written.mediaReadBack());

    const auto media = saving.openMedia({{.media = 0, .name = {}}, {.media = 1, .name = {}}, {.media = 2, .name = {}}});
    ASSERT_EQ(media.state, motrack::StoredMediaState::SameVersion);
    EXPECT_EQ(media.media.at(0)->readAll(), mixed.first);
    EXPECT_EQ(media.media.at(1)->readAll(), mixed.second);
    EXPECT_EQ(media.media.at(2)->readAll(), mixed.old);
}

TEST(NativeFileWriter, TheEntriesAreInTheOrderOfTheFormat)
{
    Mixed mixed;
    const auto written = mixed.saving.write();
    const auto entries = entriesOf(mixed.saving.path());
    std::vector<std::string> names;
    names.reserve(entries.size());
    for (const auto& [name, bytes] : entries)
    {
        names.push_back(name);
    }
    EXPECT_EQ(names,
              (std::vector<std::string>{
                  "save", "tracker/0.trz", "tracker/1.trz", "tracker/2.trz", "media/0", "media/1", "media/2", "project.json"}));
    EXPECT_EQ(entries.at(0).second, written.contents().saveId.toByteArray(QUuid::WithoutBraces));
    EXPECT_EQ(entries.at(1).second, bytesOf(multitabPath()));
    EXPECT_EQ(entries.at(4).second, mixed.first);
    // Nothing after the end record, which has no comment.
    EXPECT_EQ(bytesOf(mixed.saving.path()).last(22).first(4), QByteArray("PK\x05\x06"));
}

TEST(NativeFileWriter, EverySaveHasANewId)
{
    Saving saving;
    saving.add(linkedDocument());
    const auto first = saving.write().contents().saveId;
    const auto second = saving.write().contents().saveId;
    EXPECT_FALSE(first.isNull());
    EXPECT_NE(first, second);
}

TEST(NativeFileWriter, LinksFollowTheDestination)
{
    Saving saving;
    const auto media = saving.folder.filePath("videos/movie.avi");
    QDir().mkpath(QFileInfo(media).path());
    QDir().mkpath(saving.folder.filePath("out"));
    writeBytes(media, "movie");
    saving.save.destination = saving.folder.filePath("out/target.motrack");
    saving.add(documentWith({"videos/movie.avi"}));
    saving.add(documentWith({"videos/absent.avi"})); // As today, missing media stays linked.
    const auto written = saving.write();
    EXPECT_EQ(written.experiments().at(0).references, std::vector<std::string>{"../videos/movie.avi"});
    EXPECT_EQ(written.experiments().at(1).references, std::vector<std::string>{"../videos/absent.avi"});
    EXPECT_EQ(documentOf(saving.read(), 0).project.media().references, written.experiments().at(0).references);
    EXPECT_FALSE(written.experiments().at(0).stored);
    EXPECT_EQ(written.experiments().at(0).mediaLocations.value("videos/movie.avi"), QFileInfo(media).canonicalFilePath());

    // The project would replace its own media.
    saving.save.destination = media;
    saving.expectError(Failure::Refused, "cannot overwrite linked media");
}

/// Otherwise a session could open the old file for media that the project now has.
TEST(NativeFileWriter, StoredMediaHasNoPlaceOnTheComputer)
{
    Saving saving;
    auto document = documentWith({"movie.avi"});
    document.mediaLocations.insert("movie.avi", saving.folder.filePath("elsewhere/movie.avi"));
    const auto media = saving.addFile("movie.avi", "movie");
    saving.add(document, std::vector<StoredReference>{{.media = media, .name = "movie.avi"}});
    EXPECT_TRUE(saving.write().experiments().at(0).mediaLocations.isEmpty());
}

TEST(NativeFileWriter, AProjectCannotReplaceMediaThatItCopies)
{
    Saving saving;
    const auto movie = saving.addFile("movie.avi", "movie");
    saving.addStored({{.media = movie, .name = "movie.avi"}});
    saving.save.destination = saving.folder.filePath("movie.avi");
    saving.expectError(Failure::Refused, "\"movie.avi\" cannot be replaced", movie);
    EXPECT_EQ(bytesOf(saving.folder.filePath("movie.avi")), "movie");
}

/// Another name of the destination is the same file.
TEST(NativeFileWriter, AProjectCannotReplaceAHardLinkOfItsMedia)
{
    Saving saving;
    const auto movie = saving.addFile("movie.avi", "movie");
    saving.addStored({{.media = movie, .name = "movie.avi"}});
    std::error_code error;
    std::filesystem::create_hard_link(
        motrack::toFilesystemPath(saving.folder.filePath("movie.avi")), motrack::toFilesystemPath(saving.save.destination), error);
    if (error)
    {
        GTEST_SKIP() << "No hard links here: " << error.message();
    }
    saving.expectError(Failure::Refused, "\"movie.avi\" cannot be replaced", movie);
}

/// There, the system takes any two existing files for one.
TEST(NativeFileWriter, AnExistingProjectCanBeSavedOnADriveWithoutFileIdentities)
{
    motrack::detail::hideFileIdentities(true);
    const auto restore = qScopeGuard([] { motrack::detail::hideFileIdentities(false); });
    Saving saving;
    const auto movie = saving.addFile("movie.avi", "movie");
    saving.addStored({{.media = movie, .name = "movie.avi"}});
    writeBytes(saving.save.destination, "the project so far");
    EXPECT_EQ(saving.write().media(), std::vector{recordOf("movie")});
    // Only the paths tell the files apart. The drive can ignore case.
    for (const auto* name : {"movie.avi", "./MOVIE.avi"})
    {
        saving.save.destination = saving.folder.filePath(name);
        saving.expectError(Failure::Refused, "\"movie.avi\" cannot be replaced", movie);
    }
}

/// The values and times of a document do not depend on where its media is.
TEST(NativeFileWriter, EveryVersion7FixtureOpensWithTheSameContent)
{
    int groups = 0;
    const auto names = QDir(fixture("native")).entryList({"v7-*.motrack"});
    ASSERT_GE(names.size(), 13);
    for (const auto& name : names)
    {
        SCOPED_TRACE(name.toStdString());
        Saving saving;
        const auto path = fixture("native/" + name);
        if (name == "v7-group.motrack")
        {
            ++groups;
            auto group = motrack::readArchiveGroup(path);
            saving.addGroup(group);
            std::ignore = saving.write();
            const auto opened = saving.read();
            const auto& members = std::get<ArchiveGroup>(opened.sources.at(0).content).members;
            ASSERT_EQ(members.size(), group.members.size());
            for (std::size_t i = 0; i < members.size(); ++i)
            {
                auto document = members[i].document;
                document.archivePayload = group.archive;
                EXPECT_TRUE(motrack::detail::sameNativeDocument(document, group.members[i].document));
            }
            continue;
        }
        auto document = motrack::readWorkspaceDocument(path);
        const auto count = document.project.media().references.size();
        const auto media = saving.addFile("movie.mp4", "movie");
        motrack::MediaInside inside;
        if (count > 0)
        {
            inside.emplace(count, StoredReference{.media = media, .name = "movie.mp4"});
        }
        else
        {
            saving.save.media.clear();
        }
        saving.add(document, inside);
        std::ignore = saving.write();
        const auto file = saving.read();
        auto opened = documentOf(file, 0);
        EXPECT_EQ(opened.movieFrameTimes, document.movieFrameTimes);
        opened.archivePayload = document.archivePayload;
        document.project = motrack::model::resolveArchiveMedia(std::move(document.project), std::vector<std::string>(count, "movie.mp4"));
        EXPECT_TRUE(motrack::detail::sameNativeDocument(opened, document));
    }
    EXPECT_EQ(groups, 1);
}

TEST(NativeFileWriter, AGroupCanHaveStoredMedia)
{
    Saving saving;
    const auto archive = openArchive(multitabPath());
    const auto group = multitabGroup(archive);
    const auto picture = saving.addFile("a.png", "picture");
    std::vector<motrack::MediaInside> inside(2);
    inside[1].emplace(group.members[1].document.project.media().references.size(), StoredReference{.media = picture, .name = "a.png"});
    saving.addGroup(group, inside);
    const auto written = saving.write();
    const auto opened = saving.read();
    EXPECT_FALSE(opened.sources.at(0).experiments.at(0).stored);
    EXPECT_EQ(opened.sources.at(0).experiments.at(1).stored, inside[1]);
    EXPECT_EQ(written.media().size(), 1U);
}

// ---- The same media

TEST(NativeFileWriter, OnlyTheContentDecidesWhatIsTheSameMedia)
{
    Saving saving;
    const auto setTime = [&](const QString& name)
    {
        QFile file(saving.folder.filePath(name));
        ASSERT_TRUE(file.open(QIODevice::ReadWrite));
        ASSERT_TRUE(file.setFileTime(QDateTime::fromSecsSinceEpoch(1'700'000'000), QFileDevice::FileModificationTime));
    };
    // The same name, size and time, and another last byte.
    auto bytes = content(BLOCK_SIZE + 5, 1);
    const auto a = saving.addFile("one/movie.avi", bytes);
    bytes.back() = 'x';
    const auto b = saving.addFile("two/movie.avi", bytes);
    const auto c = saving.addFile("three/other name.mov", bytes);
    setTime("one/movie.avi");
    setTime("two/movie.avi");
    saving.addStored({{.media = a, .name = "movie.avi"}});
    saving.addStored({{.media = b, .name = "movie.avi"}});
    saving.addStored({{.media = c, .name = "other name.mov"}});
    const auto written = saving.write();
    EXPECT_EQ(written.recordOf(), (std::vector<std::optional<int>>{0, 1, 1}));
    EXPECT_EQ(written.media().at(1), recordOf(bytes));
}

/// Counts how often a local file is opened and read.
struct Reads
{
    QHash<QString, qint64> bytes;

    std::function<std::unique_ptr<QFile>(const QString&)> opener()
    {
        return [this](const QString& path)
        {
            auto file = std::make_unique<TestFile>(path);
            EXPECT_TRUE(file->open(QIODevice::ReadOnly | QIODevice::Unbuffered));
            const auto name = QFileInfo(path).fileName();
            file->beforeRead = [this, name, source = file.get()]
            {
                // One read is one block.
                bytes[name] += (std::min)(BLOCK_SIZE, source->size() - source->pos());
            };
            return file;
        };
    }
};

TEST(NativeFileWriter, MediaIsReadASecondTimeOnlyToCompareIt)
{
    const auto size = (3 * BLOCK_SIZE) + 1;
    Saving saving;
    Reads reads;
    saving.writing.openLocal = reads.opener();
    const auto alone = saving.addFile("alone", content(size + 1, 1));
    const auto twin = saving.addFile("twin", content(size, 1));
    const auto same = saving.addFile("same", content(size, 1));
    const auto twinAgain = saving.addMedia(saving.save.media.at(static_cast<std::size_t>(twin)));
    saving.addStored({{.media = alone, .name = "a"}, {.media = twin, .name = "b"}});
    saving.addStored({{.media = same, .name = "c"}, {.media = twinAgain, .name = "d"}});
    EXPECT_EQ(saving.write().recordOf(), (std::vector<std::optional<int>>{0, 1, 1, 1}));
    EXPECT_EQ(reads.bytes.value("alone"), size + 1);
    EXPECT_EQ(reads.bytes.value("twin"), 2 * size);
    EXPECT_EQ(reads.bytes.value("same"), size);

    // The same path twice is the same file, and needs no comparison.
    reads.bytes.clear();
    saving.save.sources.pop_back();
    saving.save.view.shown.pop_back();
    saving.addStored({{.media = twinAgain, .name = "d"}});
    EXPECT_EQ(saving.write().recordOf(), (std::vector<std::optional<int>>{0, 1, std::nullopt, 1}));
    EXPECT_EQ(reads.bytes.value("twin"), size);

    // Without file identities, the content has to show it.
    reads.bytes.clear();
    motrack::detail::hideFileIdentities(true);
    const auto restore = qScopeGuard([] { motrack::detail::hideFileIdentities(false); });
    EXPECT_EQ(saving.write().recordOf(), (std::vector<std::optional<int>>{0, 1, std::nullopt, 1}));
    EXPECT_EQ(reads.bytes.value("twin"), 3 * size);
}

TEST(NativeFileWriter, TheSameFileAsACopyHasTheContentOfTheFirst)
{
    Saving saving;
    const auto bytes = content(BLOCK_SIZE + 5, 1);
    const auto first = saving.addFile("first.avi", bytes);
    const auto copy = saving.addFile("copy.avi", bytes);
    const auto copyAgain = saving.addMedia(saving.save.media.at(static_cast<std::size_t>(copy)));
    saving.addStored({{.media = first, .name = "a"}, {.media = copy, .name = "b"}, {.media = copyAgain, .name = "c"}});
    const auto written = saving.write();
    EXPECT_EQ(written.recordOf(), (std::vector<std::optional<int>>{0, 0, 0}));
    EXPECT_EQ(written.media(), std::vector{recordOf(bytes)});
}

TEST(NativeFileWriter, MediaThatWasLeftOutCanComeBack)
{
    const auto bytes = content(BLOCK_SIZE + 9, 1);
    const auto known = motrack::mediaLeftOut(recordOf(bytes));
    auto unknown = known;
    unknown.digest.clear();
    Saving saving;
    const auto out = saving.addMedia(motrack::MediaLeftOut{.record = known});
    const auto outAgain = saving.addMedia(motrack::MediaLeftOut{.record = known});
    const auto nobodyKnows = saving.addMedia(motrack::MediaLeftOut{.record = unknown});
    saving.addStored({{.media = out, .name = "a"}, {.media = outAgain, .name = "b"}, {.media = nobodyKnows, .name = "c"}});
    qint64 last = 0;
    qint64 all = 0;
    saving.options.progress = [&](qint64 done, qint64 total)
    {
        last = done;
        all = total;
    };
    EXPECT_EQ(saving.write().media(), (std::vector{known, unknown}));
    EXPECT_EQ(last, all); // Equal records without content are no work.

    // The file has the right content, so it is stored for both. Nothing shows that it is the unknown one.
    saving.addStored({{.media = saving.addFile("found.avi", bytes), .name = "d"}});
    const auto written = saving.write();
    EXPECT_EQ(written.media(), (std::vector{recordOf(bytes), unknown}));
    EXPECT_EQ(written.recordOf(), (std::vector<std::optional<int>>{0, 0, 1, 0}));
}

TEST(NativeFileWriter, ManyPicturesNeedNoMoreThanAFewOpenFiles)
{
    Saving saving;
    int open = 0;
    int most = 0;
    class Counted final : public QFile
    {
      public:
        Counted(const QString& path, int& count) : QFile(path), m_Count(count)
        {}
        ~Counted() override
        {
            --m_Count;
        }
        Counted(const Counted&) = delete;
        Counted& operator=(const Counted&) = delete;
        Counted(Counted&&) = delete;
        Counted& operator=(Counted&&) = delete;

      private:
        int& m_Count;
    };
    saving.writing.openLocal = [&](const QString& path)
    {
        most = (std::max)(most, ++open);
        auto file = std::make_unique<Counted>(path, open);
        EXPECT_TRUE(file->open(QIODevice::ReadOnly | QIODevice::Unbuffered));
        return file;
    };
    std::vector<StoredReference> pictures;
    for (int i = 0; i < 300; ++i)
    {
        const auto name = QStringLiteral("picture%1.png").arg(i);
        pictures.push_back({.media = saving.addFile(name, QByteArray::number(i % 290)), .name = name});
    }
    saving.addStored(pictures);
    const auto written = saving.write();
    EXPECT_EQ(written.media().size(), 290U);
    EXPECT_EQ(open, 0);
    EXPECT_LE(most, 65);
    const auto file = saving.read();
    const auto media = saving.openMedia(storedOf(file, 0));
    ASSERT_EQ(media.media.size(), 300U);
    for (int i = 0; i < 300; ++i)
    {
        EXPECT_EQ(media.media[static_cast<std::size_t>(i)]->readAll(), QByteArray::number(i % 290));
        EXPECT_EQ(media.media[static_cast<std::size_t>(i)]->name(), QStringLiteral("picture%1.png").arg(i));
    }
}

// ---- Local files that are not right

TEST(NativeFileWriter, TheSessionDecidesWhetherALocalFileIsTheSame)
{
    const auto bytes = content(BLOCK_SIZE + 1, 1);
    Saving saving;
    const auto a = saving.addFile("a.avi", bytes);
    const auto b = saving.addFile("b.avi", bytes);
    saving.addStored({{.media = a, .name = "a.avi"}, {.media = b, .name = "b.avi"}});
    std::vector<std::pair<int, QString>> asked;
    auto answer = LocalMediaAnswer::Same;
    saving.options.checkLocal = [&](int media, const QString& path, QFileDevice& open)
    {
        EXPECT_FALSE(QFileInfo(saving.path()).size() > 0) << "Something was written before the check.";
        asked.emplace_back(media, path);
        EXPECT_EQ(open.readAll(), bytes); // It can use the file, and leave it anywhere.
        return media == b ? answer : LocalMediaAnswer::Same;
    };
    std::ignore = saving.write();
    EXPECT_EQ(asked, (std::vector<std::pair<int, QString>>{{a, saving.folder.filePath("a.avi")}, {b, saving.folder.filePath("b.avi")}}));
    EXPECT_EQ(saving.openMedia({{.media = 0, .name = {}}}).media.at(0)->readAll(), bytes);

    answer = LocalMediaAnswer::Changed;
    saving.expectError(Failure::MediaChanged, "\"b.avi\" is not the file that was opened", b);
    answer = LocalMediaAnswer::OtherIdentity;
    saving.expectError(Failure::MediaOtherIdentity, "\"b.avi\" could be another file", b);
    answer = LocalMediaAnswer::Uncertain;
    saving.expectError(Failure::MediaUncertain, "\"b.avi\" could not be checked", b);
    saving.options.checkLocal = [](int, const QString&, QFileDevice&) -> LocalMediaAnswer
    {
        throw motrack::ProjectError("No index.");
    };
    saving.expectError(Failure::MediaUncertain, "No index.", a);
    saving.options.checkLocal = {};
    saving.expectError(Failure::Refused, "nothing checks", a);
}

TEST(NativeFileWriter, ALocalFileWithoutATimeCannotBeChecked)
{
    Saving saving;
    const auto media = saving.addFile("a.avi", "bytes");
    saving.addStored({{.media = media, .name = "a.avi"}});
    // The system can say nothing about a file that is not open.
    saving.writing.openLocal = [](const QString& path)
    {
        return std::make_unique<QFile>(path);
    };
    saving.expectError(Failure::MediaUncertain, "\"a.avi\" has no time", media);
}

TEST(NativeFileWriter, ALocalFileThatCannotBeReadStopsTheSave)
{
    Saving saving;
    const auto media = saving.addFile("a.avi", content(3 * BLOCK_SIZE, 1));
    saving.addStored({{.media = media, .name = "a.avi"}});
    ASSERT_TRUE(QFile::remove(saving.folder.filePath("a.avi")));
    saving.expectError(Failure::MediaUnreadable, "\"a.avi\" could not be opened", media);
    ASSERT_TRUE(QDir().mkpath(saving.folder.filePath("a.avi")));
    saving.expectError(Failure::MediaUnreadable, "\"a.avi\" could not be opened", media);
    ASSERT_TRUE(QDir().rmdir(saving.folder.filePath("a.avi")));

    writeBytes(saving.folder.filePath("a.avi"), {});
    saving.expectError(Failure::Refused, "\"a.avi\" is empty", media);

    writeBytes(saving.folder.filePath("a.avi"), content(3 * BLOCK_SIZE, 1));
    for (const int read : {1, 2, 3})
    {
        saving.writing.openLocal = [read](const QString& path)
        {
            auto file = std::make_unique<TestFile>(path);
            file->failRead = read;
            EXPECT_TRUE(file->open(QIODevice::ReadOnly | QIODevice::Unbuffered));
            return file;
        };
        saving.expectError(Failure::MediaUnreadable, "\"a.avi\" could not be read", media);
    }
}

/// Each read of a file in two passes: for the comparison, and for writing.
TEST(NativeFileWriter, ALocalFileThatChangesStopsTheSave)
{
    const auto bytes = content(3 * BLOCK_SIZE, 1);
    const auto changed = content(3 * BLOCK_SIZE, 2);
    for (const bool keepTime : {false, true})
    {
        for (int at = 0; at <= 6; ++at)
        {
            SCOPED_TRACE(testing::Message() << "read " << at << ", the same time: " << keepTime);
            Saving saving;
            const auto a = saving.addFile("a.avi", bytes);
            const auto b = saving.addFile("b.avi", content(3 * BLOCK_SIZE, 3));
            const auto large = saving.addFile("large.avi", content(6 * BLOCK_SIZE, 1));
            saving.addStored({{.media = large, .name = "large.avi"}, {.media = a, .name = "a.avi"}, {.media = b, .name = "b.avi"}});
            const auto path = saving.folder.filePath("a.avi");
            const auto time = QFileInfo(path).lastModified();
            const auto change = [&]
            {
                QFile file(path);
                ASSERT_TRUE(file.open(QIODevice::ReadWrite | QIODevice::Unbuffered));
                ASSERT_EQ(file.write(changed), changed.size());
                ASSERT_TRUE(file.setFileTime(keepTime ? time : time.addSecs(-100), QFileDevice::FileModificationTime));
            };
            int reads = 0;
            saving.writing.openLocal = [&](const QString& name)
            {
                auto file = std::make_unique<TestFile>(name);
                EXPECT_TRUE(file->open(QIODevice::ReadOnly | QIODevice::Unbuffered));
                if (name == path)
                {
                    file->beforeRead = [&]
                    {
                        if (++reads == at)
                        {
                            change();
                        }
                    };
                }
                return file;
            };
            if (at == 0)
            {
                saving.options.checkLocal = [&](int media, const QString&, QFileDevice&)
                {
                    if (media == a)
                    {
                        change();
                    }
                    return LocalMediaAnswer::Same;
                };
            }
            QFile::remove(saving.path());
            TestFile output(saving.path());
            ASSERT_TRUE(output.open(OUTPUT_MODE));
            saving.expectError(output, Failure::MediaChanged, "\"a.avi\" changed while", a);
            if (at <= 3)
            {
                EXPECT_EQ(output.writes, 0);
            }
        }
    }
}

/// On Windows, nobody can write to a file that `openProjectFile` has open. This one can be changed on every system.
std::unique_ptr<QFile> openChangeable(const QString& path)
{
    auto file = std::make_unique<QFile>(path);
    EXPECT_TRUE(file->open(QIODevice::ReadOnly | QIODevice::Unbuffered));
    return file;
}

/// Without file identities and with the same time, only the content shows a change after the comparison.
TEST(NativeFileWriter, AChangeThatTheSystemDoesNotShowStopsTheSave)
{
    motrack::detail::hideFileIdentities(true);
    const auto restore = qScopeGuard([] { motrack::detail::hideFileIdentities(false); });
    for (int at = 2; at <= 6; ++at)
    {
        SCOPED_TRACE(at);
        Saving saving;
        const auto a = saving.addFile("a.avi", content(3 * BLOCK_SIZE, 1));
        const auto b = saving.addFile("b.avi", content(3 * BLOCK_SIZE, 3));
        saving.addStored({{.media = a, .name = "a.avi"}, {.media = b, .name = "b.avi"}});
        const auto path = saving.folder.filePath("a.avi");
        const auto time = QFileInfo(path).lastModified();
        int reads = 0;
        saving.writing.openLocal = [&](const QString& name)
        {
            auto file = std::make_unique<TestFile>(name);
            EXPECT_TRUE(file->open(QIODevice::ReadOnly | QIODevice::Unbuffered));
            file->beforeRead = [&, name]
            {
                if (name == path && ++reads == at)
                {
                    const auto change = [&]
                    {
                        QFile other(path);
                        EXPECT_TRUE(other.open(QIODevice::ReadWrite | QIODevice::Unbuffered));
                        EXPECT_EQ(other.write(content(3 * BLOCK_SIZE, 2)), 3 * BLOCK_SIZE);
                        EXPECT_TRUE(other.setFileTime(time, QFileDevice::FileModificationTime));
                    };
                    EXPECT_TRUE(changeWithNewStamp(path, change)) << "The time of the file never changed.";
                }
            };
            return file;
        };
        saving.expectError(Failure::MediaChanged, "\"a.avi\" changed while", a);
    }
}

TEST(NativeFileWriter, AChangedFileIsNotReadForNothing)
{
    Saving saving;
    const auto a = saving.addFile("a.avi", content(BLOCK_SIZE, 1));
    const auto b = saving.addFile("b.avi", content(BLOCK_SIZE, 2));
    saving.addStored({{.media = a, .name = "a.avi"}, {.media = b, .name = "b.avi"}});
    saving.writing.openLocal = openChangeable;
    std::vector<qint64> steps;
    saving.options.progress = [&](qint64 done, qint64)
    {
        steps.push_back(done);
        if (done == 0)
        {
            writeBytes(saving.folder.filePath("a.avi"), content(BLOCK_SIZE + 1, 3));
        }
    };
    saving.expectError(Failure::MediaChanged, "\"a.avi\" changed while", a);
    EXPECT_EQ(steps, std::vector<qint64>{0});
}

TEST(NativeFileWriter, ALocalFileThatGetsShorterOrLongerStopsTheSave)
{
    for (const qint64 size : {BLOCK_SIZE, (4 * BLOCK_SIZE) + 1})
    {
        Saving saving;
        const auto media = saving.addFile("a.avi", content(3 * BLOCK_SIZE, 1));
        saving.addStored({{.media = media, .name = "a.avi"}});
        saving.writing.openLocal = openChangeable;
        saving.options.progress = [&](qint64 done, qint64)
        {
            if (done == 2 * BLOCK_SIZE)
            {
                EXPECT_TRUE(QFile::resize(saving.folder.filePath("a.avi"), size));
            }
        };
        saving.expectError(Failure::MediaChanged, "\"a.avi\" changed while", media);
    }
}

/// A file that is only compared is not read again, so something must look at it.
TEST(NativeFileWriter, AnEqualFileThatChangesLaterStopsTheSave)
{
    for (const bool sameFile : {false, true})
    {
        Saving saving;
        const auto bytes = content(BLOCK_SIZE, 1);
        const auto a = saving.addFile("a.avi", bytes);
        const auto b = sameFile ? saving.addMedia(saving.save.media.at(0)) : saving.addFile("b.avi", bytes);
        const auto c = saving.addFile("c.avi", content(BLOCK_SIZE + 1, 1));
        saving.addStored({{.media = a, .name = "a.avi"}, {.media = b, .name = "b.avi"}, {.media = c, .name = "c.avi"}});
        saving.writing.openLocal = openChangeable;
        saving.options.progress = [&](qint64 done, qint64 total)
        {
            if (done == total) // The last block of the last file.
            {
                writeBytes(saving.folder.filePath(sameFile ? "a.avi" : "b.avi"), content(BLOCK_SIZE, 2));
            }
        };
        saving.expectError(Failure::MediaChanged, "\"b.avi\" changed while", b);
    }
}

// ---- Stored media

/// A project with media, and a save that takes it over.
struct Takeover
{
    Saving earlier;
    Saving saving;
    QByteArray bytes = content((3 * BLOCK_SIZE) + 100, 1);
    int media = 0;

    Takeover()
    {
        earlier.addStored({{.media = earlier.addFile("movie.avi", bytes), .name = "movie.avi"}});
        std::ignore = earlier.write();
        media = saving.addMedia(motrack::MediaInProject{.media = open()});
        saving.addStored({{.media = media, .name = "movie.avi"}});
    }
    [[nodiscard]] std::shared_ptr<motrack::StoredMedia> open(std::unique_ptr<QFile> through = {}) const
    {
        const auto file = earlier.read();
        const std::vector<motrack::ExpectedMedia> wanted{{.record = file.media.at(0), .name = "movie.avi"}};
        auto opened = through ? motrack::detail::openStoredMedia(std::move(through), earlier.path(), file.saveId, wanted)
                              : motrack::openStoredMedia(earlier.path(), file.saveId, wanted);
        return std::move(opened.media.at(0));
    }
    [[nodiscard]] qint64 position() const
    {
        QFile file(earlier.path());
        EXPECT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Unbuffered));
        return motrack::readContainerDirectory(file).media.at(0).dataPosition.value_or(0);
    }
    /// Changes one byte. The file keeps its time.
    void damage(int block) const
    {
        QFile file(earlier.path());
        ASSERT_TRUE(file.open(QIODevice::ReadWrite | QIODevice::Unbuffered));
        const auto time = QFileInfo(file).lastModified();
        const auto at = position() + (block * BLOCK_SIZE) + 50;
        ASSERT_TRUE(file.seek(at));
        char byte = 0;
        ASSERT_TRUE(file.getChar(&byte));
        ASSERT_TRUE(file.seek(at));
        ASSERT_TRUE(file.putChar(static_cast<char>(byte ^ 1)));
        ASSERT_TRUE(file.setFileTime(time, QFileDevice::FileModificationTime));
    }
};

TEST(NativeFileWriter, StoredMediaKeepsItsRecord)
{
    Takeover takeover;
    auto& saving = takeover.saving;
    // A reader can have used the device, and the same file can be there once more.
    ASSERT_TRUE(std::get<motrack::MediaInProject>(saving.save.media.at(0)).media->seek(1000));
    saving.addStored({{.media = saving.addFile("copy.avi", takeover.bytes), .name = "copy.avi"}});
    saving.addStored({{.media = saving.addMedia(motrack::MediaInProject{.media = takeover.open()}), .name = "again.avi"}});
    const auto written = saving.write();
    EXPECT_EQ(written.media(), std::vector{recordOf(takeover.bytes)});
    EXPECT_EQ(saving.openMedia({{.media = 0, .name = {}}}).media.at(0)->readAll(), takeover.bytes);
}

/// The local file has the right bytes, so nobody needs the damaged ones.
TEST(NativeFileWriter, AnIntactLocalFileReplacesDamagedStoredMedia)
{
    for (const bool storedFirst : {true, false})
    {
        for (const bool known : {true, false})
        {
            SCOPED_TRACE(testing::Message() << "stored first " << storedFirst << ", damage known " << known);
            Takeover takeover;
            takeover.saving.save.media.at(0) = {}; // On Windows, nobody can write to the file while it is open.
            takeover.damage(1);
            const auto stored = takeover.open();
            if (known)
            {
                std::ignore = stored->readAll();
                ASSERT_EQ(stored->failure(), motrack::MediaFailure::Damaged);
            }
            Saving saving;
            const auto addMedia = [&](bool fromProject)
            {
                const auto media =
                    fromProject ? saving.addMedia(motrack::MediaInProject{.media = stored}) : saving.addFile("local.avi", takeover.bytes);
                saving.addStored({{.media = media, .name = "movie.avi"}});
            };
            addMedia(storedFirst);
            addMedia(!storedFirst);
            EXPECT_EQ(saving.write().media(), std::vector{recordOf(takeover.bytes)});
            EXPECT_EQ(saving.openMedia({{.media = 0, .name = {}}}).media.at(0)->readAll(), takeover.bytes);
        }
    }
}

/// Two projects have the same media, and one copy is known to be damaged.
TEST(NativeFileWriter, AnIntactStoredCopyReplacesOneThatHasFailed)
{
    for (const bool damagedFirst : {true, false})
    {
        SCOPED_TRACE(damagedFirst);
        Takeover intact;
        Takeover damaged;
        damaged.saving.save.media.at(0) = {}; // On Windows, nobody can write to the file while it is open.
        damaged.damage(1);
        const auto failed = damaged.open();
        std::ignore = failed->readAll();
        ASSERT_EQ(failed->failure(), motrack::MediaFailure::Damaged);
        Saving saving;
        for (const auto& media : {damagedFirst ? failed : intact.open(), damagedFirst ? intact.open() : failed})
        {
            saving.addStored({{.media = saving.addMedia(motrack::MediaInProject{.media = media}), .name = "movie.avi"}});
        }
        EXPECT_EQ(saving.write().media(), std::vector{recordOf(intact.bytes)});
        EXPECT_EQ(saving.openMedia({{.media = 0, .name = {}}}).media.at(0)->readAll(), intact.bytes);
    }
}

TEST(NativeFileWriter, ADamagedBlockStopsTheSave)
{
    for (int block = 0; block < 4; ++block)
    {
        SCOPED_TRACE(block);
        Takeover takeover;
        takeover.saving.save.media.at(0) = {}; // On Windows, nobody can write to the file while it is open.
        takeover.damage(block);
        takeover.saving.save.media.at(0) = motrack::MediaInProject{.media = takeover.open()};
        // Not even a block before it stays in the new file.
        takeover.saving.expectError(Failure::MediaDamaged, "\"movie.avi\" is damaged", takeover.media);
        // The device has failed, so the next try writes nothing, also if there is much other media before it.
        const auto large = takeover.saving.addFile("large.avi", content(6 * BLOCK_SIZE, 1));
        auto sources = std::exchange(takeover.saving.save.sources, {});
        auto shown = std::exchange(takeover.saving.save.view.shown, {});
        takeover.saving.addStored({{.media = large, .name = "large.avi"}});
        takeover.saving.save.sources.push_back(std::move(sources.at(0)));
        takeover.saving.save.view.shown.push_back(shown.at(0));
        TestFile output(takeover.saving.path());
        ASSERT_TRUE(output.open(OUTPUT_MODE));
        takeover.saving.expectError(output, Failure::MediaDamaged, "\"movie.avi\" is damaged", takeover.media);
        EXPECT_EQ(output.writes, 0);

        // Without the media, the project can be saved.
        takeover.saving.save.media.at(0) = motrack::MediaLeftOut{.record = motrack::mediaLeftOut(takeover.earlier.read().media.at(0))};
        EXPECT_TRUE(takeover.saving.write().media().at(1).missing);
    }
}

TEST(NativeFileWriter, StoredMediaThatCannotBeReadIsNotDamaged)
{
    Takeover takeover;
    auto file = std::make_unique<TestFile>(takeover.earlier.path());
    auto* const reads = file.get();
    ASSERT_TRUE(file->open(QIODevice::ReadOnly | QIODevice::Unbuffered));
    takeover.saving.save.media.at(0) = motrack::MediaInProject{.media = takeover.open(std::move(file))};
    reads->failRead = reads->reads + 3;
    takeover.saving.expectError(Failure::MediaUnreadable, "\"movie.avi\" could not be read", takeover.media);

    takeover.saving.save.media.at(0) = motrack::MediaInProject{.media = {}};
    takeover.saving.expectError(Failure::Refused, "\"movie.avi\" is not open", takeover.media);
}

/// It has no checksums, so an equal local file cannot be known.
TEST(NativeFileWriter, StoredMediaThatNeverOpenedStopsTheSaveFirst)
{
    for (const auto& [why, failure] : {std::pair(motrack::MediaFailure::Unreadable, Failure::MediaUnreadable),
                                       std::pair(motrack::MediaFailure::Damaged, Failure::MediaDamaged)})
    {
        Takeover takeover;
        takeover.saving.save.media.at(0) =
            motrack::MediaInProject{.media = std::make_shared<motrack::StoredMedia>(qint64{5}, "movie.avi", why)};
        takeover.saving.addStored({{.media = takeover.saving.addFile("local.avi", "bytes"), .name = "local.avi"}});
        bool compared = false;
        takeover.saving.options.progress = [&](qint64, qint64)
        {
            compared = true;
        };
        takeover.saving.expectError(failure, "\"movie.avi\"", takeover.media);
        EXPECT_FALSE(compared);
    }
}

TEST(NativeFileWriter, StoredMediaWhoseProjectChangedIsNotDamaged)
{
    Takeover takeover;
    takeover.saving.options.progress = [&](qint64 done, qint64)
    {
        if (done == BLOCK_SIZE)
        {
            QFile file(takeover.earlier.path());
            // On Windows nobody can write to the open file.
            if (file.open(QIODevice::ReadWrite))
            {
                file.write(QByteArray(file.size(), 'x'));
            }
        }
    };
#ifdef Q_OS_WIN
    std::ignore = takeover.saving.write();
#else
    takeover.saving.expectError(Failure::MediaChanged, "its project file changed", takeover.media);
#endif
}

// ---- Names

std::vector<std::string> namesFor(const std::vector<QString>& names)
{
    std::vector<StoredReference> references;
    references.reserve(names.size());
    for (const auto& name : names)
    {
        references.push_back({.media = static_cast<int>(references.size()), .name = name});
    }
    const auto changed = motrack::storedMediaNames(references);
    EXPECT_EQ(motrack::storedMediaNames(changed), changed) << "It is not its own result.";
    std::vector<std::string> result;
    QSet<QString> keys;
    for (std::size_t i = 0; i < changed.size(); ++i)
    {
        EXPECT_EQ(changed[i].media, references[i].media);
        EXPECT_TRUE(motrack::isStoredMediaName(changed[i].name.toStdString())) << changed[i].name.toStdString();
        keys.insert(changed[i].name.normalized(QString::NormalizationForm_C).toCaseFolded());
        result.push_back(changed[i].name.toStdString());
    }
    EXPECT_EQ(static_cast<std::size_t>(keys.size()), names.size()) << "Two names are equal.";
    return result;
}

TEST(NativeFileWriter, NamesThatFitStay)
{
    const std::vector<QString> names{"movie.mp4",
                                     "a b (2).PNG",
                                     ".hidden",
                                     "no extension",
                                     "a..b",
                                     "console.avi",
                                     QString::fromUtf8("\xE6\x98\xA0\xE5\x83\x8F \xF0\x9F\x8E\xA5.mov"),
                                     QString::fromUtf8("e\xCC\x81.png"),
                                     QChar(0xfeff) + QString("marked.png"),
                                     QString(251, 'x') + ".avi"};
    std::vector<std::string> expected;
    expected.reserve(names.size());
    for (const auto& name : names)
    {
        expected.push_back(name.toStdString());
    }
    EXPECT_EQ(namesFor(names), expected);
}

TEST(NativeFileWriter, NamesThatDoNotFitAreChangedAsLittleAsPossible)
{
    const std::vector<std::pair<QString, std::string>> cases{
        {"videos/first run/movie.mp4", "movie.mp4"},
        {"a:b*c?d\"e<f>g|h\\i.png", "a_b_c_d_e_f_g_h_i.png"},
        {"trailing.mp4. . ", "trailing.mp4"},
        {"NUL.png", "_NUL.png"},
        {"con", "_con"},
        {"COM1 .tar.gz", "_COM1 .tar.gz"},
        {QString::fromUtf8("lpt\xC2\xB9.avi"), "_lpt\xC2\xB9.avi"},
        {QChar(0xfeff) + QString("AUX.avi"), "_AUX.avi"},
        {QString("tab\there") + QChar(0x85) + ".png", "tab_here_.png"},
        {QString("photo") + QChar(0x202e) + "gnp.exe", "photognp.exe"},
        {QString(QChar(0x2067)) + "right" + QChar(0x200f) + ".png", "right.png"},
        {QString("half") + QChar(0xd83c) + ".png", "half_.png"},
        {QString("lost") + QChar(0xfffd) + ".png", "lost_.png"},
        {"", "media"},
        {"..", "media"},
        {"folder/", "media"},
        {QString(QChar(0x202e)), "media"},
    };
    for (const auto& [name, expected] : cases)
    {
        SCOPED_TRACE(name.toStdString());
        EXPECT_EQ(namesFor({name}), std::vector{expected});
    }
}

TEST(NativeFileWriter, LongNamesLoseTheirMiddle)
{
    // 4 units and 4 bytes, 3 bytes, and one character from several code points.
    const auto movie = QString::fromUtf8("\xE5\xAE\x9F\xE9\xA8\x93\xE5\x8B\x95\xE7\x94\xBB");
    const auto family = QString::fromUtf8("\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7");
    for (const auto& part : {movie, family, QString::fromUtf8("\xF0\x9F\x8E\xA5"), QString::fromUtf8("e\xCC\x81"), QString("x")})
    {
        for (int extra = 0; extra < 9; ++extra)
        {
            const auto original = QString(extra, 'a') + part.repeated(300 / part.size() + 60) + "0042.jpeg";
            const auto name = QString::fromStdString(namesFor({original}).at(0));
            SCOPED_TRACE(name.toStdString());
            EXPECT_TRUE(name.endsWith("0042.jpeg"));
            // Almost all the room is used: one character less than the limit at each cut.
            EXPECT_GT(name.toUtf8().size(), 255 - 2 * part.toUtf8().size());
            const auto middle = name.indexOf(QChar(0x2026));
            ASSERT_GT(middle, 0);
            EXPECT_TRUE(original.startsWith(name.first(middle)));
            EXPECT_TRUE(original.endsWith(name.sliced(middle + 1)));
            // Whole characters stay. In a word, any place is good.
            if (part != movie)
            {
                EXPECT_EQ((middle - extra) % part.size(), 0);
                EXPECT_EQ((name.size() - middle - 1 - 9) % part.size(), 0);
            }
        }
    }
    // One character that is longer than any name.
    const auto endless = namesFor({"e" + QString(500, QChar(0x0301)) + ".png"}).at(0);
    EXPECT_TRUE(endless.starts_with("e\xCC\x81"));
    EXPECT_TRUE(endless.ends_with(".png"));
    EXPECT_EQ(namesFor({QString(300, 'x') + "." + QString(40, 'y')}).at(0).size(), 255U); // That is no extension.
    EXPECT_TRUE(namesFor({"NUL." + QString(300, 'x') + ".png"}).at(0).starts_with("_NUL."));
}

TEST(NativeFileWriter, EqualNamesGetANumber)
{
    EXPECT_EQ(namesFor({"a.png", "a.png", "A.PNG", "a (2).png", "x/a.png"}),
              (std::vector<std::string>{"a.png", "a (3).png", "A (4).PNG", "a (2).png", "a (5).png"}));
    EXPECT_EQ(namesFor({"a?b.png", "a_b.png"}), (std::vector<std::string>{"a_b (2).png", "a_b.png"}));
    // macOS takes both forms for the same name.
    EXPECT_EQ(namesFor({QString::fromUtf8("\xC3\xA9.png"), QString::fromUtf8("e\xCC\x81.png")}).at(1), "e\xCC\x81 (2).png");
    const auto longName = QString(400, 'x') + ".png";
    const auto names = namesFor({longName, longName});
    EXPECT_TRUE(names.at(1).ends_with(" (2).png"));
    // The same media twice needs no other name.
    const std::vector<StoredReference> same{{.media = 4, .name = "a.png"}, {.media = 4, .name = "a.png"}, {.media = 5, .name = "a.png"}};
    const auto changed = motrack::storedMediaNames(same);
    EXPECT_EQ(changed[1], same[0]);
    EXPECT_EQ(changed[2].name, "a (2).png");
    // The extension stays at the end, also if there is nothing else.
    EXPECT_EQ(namesFor({".png", ".png", "media (2).png", ".PNG"}),
              (std::vector<std::string>{".png", "media (3).png", "media (2).png", "media (4).PNG"}));
    // As many as a file can have.
    std::ignore = namesFor(std::vector<QString>(5000, "picture.png"));
}

/// Long names that are equal as soon as they get a number: each number is tried for all of them together, and not again
/// for each name.
TEST(NativeFileWriter, ManyLongNamesNeedLittleTime)
{
    std::vector<QString> names;
    constexpr int COUNT = MOMENT_STEP == 1 ? 6000 : 2000; // The debug library of Windows needs 15 s for 6000.
    names.reserve(COUNT + 1);
    for (int i = 0; i < COUNT; ++i)
    {
        // Pairs of equal names. A name without a number keeps these four digits, and one with a number loses them.
        names.push_back(QString(184, 'x') + QString::number(1000 + (i / 2)) + QString(100, 'y') + ".png");
    }
    names.push_back(QString(300'000, 'z') + ".png");
    QElapsedTimer timer;
    timer.start();
    const auto result = namesFor(names);
    // A search from 1 for each name takes minutes.
    EXPECT_LT(timer.elapsed(), 20'000);
    EXPECT_EQ(result.size(), names.size());
}

TEST(NativeFileWriter, ANameOnlyChangesTheName)
{
    Saving saving;
    const auto media = saving.addFile("plain", "bytes");
    const auto other = saving.addFile("other", "other bytes");
    auto document = documentWith({"old.avi", "old.avi"});
    document.movie = true;
    document.movieFrameTimes = {0, 0.04, 0.1};
    document.movieTimeBase = {.numerator = 1, .denominator = 1000};
    saving.add(document, std::vector<StoredReference>{{.media = media, .name = "a:b/NUL.avi"}, {.media = other, .name = "NUL.avi"}});
    const auto written = saving.write();
    const std::vector<std::string> names{"_NUL.avi", "_NUL (2).avi"};
    EXPECT_EQ(written.experiments().at(0).references, names);
    const auto file = saving.read();
    const auto& opened = documentOf(file, 0);
    EXPECT_EQ(opened.movieFrameTimes, document.movieFrameTimes);
    document.project = motrack::model::resolveArchiveMedia(std::move(document.project), names);
    EXPECT_TRUE(motrack::detail::sameNativeDocument(opened, document));
}

// ---- What is refused before anything is written

TEST(NativeFileWriter, InputThatBreaksARuleIsRefusedBeforeWriting)
{
    const auto png = [](int media)
    {
        return StoredReference{.media = media, .name = "a.png"};
    };
    struct Case
    {
        const char* name;
        std::function<void(Saving&)> change;
        std::string reason;
        std::optional<int> media = {};
    };
    const std::vector<Case> cases{
        {.name = "nothing", .change = [](Saving& saving) { saving.save.sources.clear(); }, .reason = "no experiments"},
        {.name = "no destination", .change = [](Saving& saving) { saving.save.destination.clear(); }, .reason = "folder"},
        {.name = "no folder",
         .change = [](Saving& saving) { saving.save.destination = saving.folder.filePath("absent/target.motrack"); },
         .reason = "folder"},
        {.name = "an ID twice",
         .change = [](Saving& saving) { std::get<motrack::StandaloneToSave>(saving.save.sources.at(1)).id = numbered(1); },
         .reason = "an ID is used twice"},
        {.name = "no ID",
         .change = [](Saving& saving) { std::get<motrack::StandaloneToSave>(saving.save.sources.at(1)).id = QUuid(); },
         .reason = "the ID of a source"},
        {.name = "the wrong order",
         .change = [](Saving& saving) { std::ranges::reverse(saving.save.view.shown); },
         .reason = "not in the order"},
        {.name = "an unknown tab",
         .change = [](Saving& saving) { saving.save.view.shown.push_back(numbered(99)); },
         .reason = "does not exist"},
        {.name = "a selected one without a tab",
         .change = [](Saving& saving) { saving.save.view.selected = numbered(99); },
         .reason = "not shown"},
        {.name = "only some media",
         .change = [&](Saving& saving) { saving.add(documentWith({"a.png", "b.png"}), std::vector{png(0)}); },
         .reason = "only some media"},
        {.name = "media that is not there", .change = [&](Saving& saving) { saving.addStored({png(7)}); }, .reason = "not there"},
        {.name = "a negative index", .change = [&](Saving& saving) { saving.addStored({png(-1)}); }, .reason = "not there"},
        {.name = "another archive",
         .change =
             [&](Saving& saving)
         {
             auto document = documentWith({"a.png"});
             document.archiveReference = "other.trz";
             saving.add(document, std::vector{png(0)});
         },
         .reason = "another archive"},
        {.name = "a group with media for one member",
         .change = [](Saving& saving)
         { saving.addGroup(multitabGroup(openArchive(multitabPath())), std::vector<motrack::MediaInside>(1)); },
         .reason = "not complete"},
        {.name = "a group without its archive",
         .change =
             [](Saving& saving)
         {
             auto group = multitabGroup(openArchive(multitabPath()));
             group.archive.reset();
             saving.addGroup(group);
         },
         .reason = "archive group"},
        {.name = "a record that is not missing",
         .change = [&](Saving& saving) { saving.addStored({png(saving.addMedia(motrack::MediaLeftOut{.record = recordOf("bytes")}))}); },
         .reason = "was not left out",
         .media = 1},
        {.name = "a record without its mark",
         .change =
             [&](Saving& saving)
         {
             auto record = motrack::mediaLeftOut(recordOf("bytes"));
             record.missing = false;
             saving.addStored({png(saving.addMedia(motrack::MediaLeftOut{.record = record}))});
         },
         .reason = "was not left out",
         .media = 1},
        {.name = "a Tracker file that is not in the archive",
         .change =
             [](Saving& saving)
         {
             auto document = memberOf(openArchive(multitabPath()), "second.trk");
             document.archiveMember = "absent.trk";
             saving.add(document);
         },
         .reason = ""},
        {.name = "a reference to a member with an unsafe name",
         .change =
             [](Saving& saving)
         {
             const auto path = saving.folder.filePath("unsafe.trz");
             ASSERT_TRUE(writeStoredArchive(path, {{.name = "a.trk", .bytes = "<a/>"}, {.name = "C:/a.png", .bytes = "a"}}));
             auto document = documentWith({"C:/a.png"});
             document.archivePayload = openArchive(path);
             saving.add(document);
         },
         .reason = "unsafe"},
        {.name = "a digest of another length",
         .change =
             [&](Saving& saving)
         {
             auto record = motrack::mediaLeftOut(recordOf("bytes"));
             record.digest.chop(1);
             saving.addStored({png(saving.addMedia(motrack::MediaLeftOut{.record = record}))});
         },
         .reason = "was not left out",
         .media = 1},
        {.name = "missing media without a size",
         .change =
             [&](Saving& saving)
         {
             auto record = motrack::mediaLeftOut(recordOf("bytes"));
             record.size = 0;
             saving.addStored({png(saving.addMedia(motrack::MediaLeftOut{.record = record}))});
         },
         .reason = "is empty",
         .media = 1},
        {.name = "a time that is no number",
         .change =
             [](Saving& saving)
         {
             auto document = linkedDocument();
             document.movieFrameTimes = {0, std::numeric_limits<double>::infinity()};
             saving.add(document);
         },
         .reason = "not finite"},
        {.name = "bindings that a file of this document cannot hold",
         .change =
             [](Saving& saving)
         {
             auto document = linkedDocument();
             document.staleBindings = QJsonObject{{"trackOrdinals", QJsonArray{1}}}; // Its bindings are not stale.
             saving.add(document);
         },
         .reason = "an experiment would not reopen"},
        {.name = "times that would not reopen",
         .change =
             [](Saving& saving)
         {
             auto document = linkedDocument();
             document.movieFrameTimes = {0, 2, 1};
             saving.add(document);
         },
         .reason = ""},
    };
    for (const auto& [name, change, reason, media] : cases)
    {
        SCOPED_TRACE(name);
        Saving saving;
        saving.addStored({png(saving.addFile("a.png", "picture"))});
        saving.add(linkedDocument());
        std::ignore = saving.write();
        change(saving);
        QFile::remove(saving.path());
        TestFile output(saving.path());
        ASSERT_TRUE(output.open(OUTPUT_MODE));
        saving.expectError(output, Failure::Refused, reason, media);
        EXPECT_EQ(output.writes, 0);
    }
}

TEST(NativeFileWriter, OnlyAnEmptyOpenFileIsWritten)
{
    Saving saving;
    saving.add(linkedDocument());
    writeBytes(saving.path(), "somebody's data");
    const auto expectRefused = [&](QIODevice::OpenMode mode)
    {
        QFile output(saving.path());
        ASSERT_TRUE(output.open(mode));
        EXPECT_THROW(std::ignore = saving.write(output), NativeWriteError);
    };
    expectRefused(OUTPUT_MODE);
    EXPECT_EQ(bytesOf(saving.path()), "somebody's data");
    writeBytes(saving.path(), {});
    expectRefused(QIODevice::ReadWrite);
    expectRefused(QIODevice::ReadOnly | QIODevice::Unbuffered);
    expectRefused(QIODevice::WriteOnly | QIODevice::Unbuffered);
    expectRefused(OUTPUT_MODE | QIODevice::Text);
    QFile closed(saving.path());
    EXPECT_THROW(std::ignore = saving.write(closed), NativeWriteError);
}

TEST(NativeFileWriter, LimitsAreCheckedBeforeWriting)
{
    const auto expectRefused = [](Saving& saving, const std::string& reason, std::optional<int> media = {})
    {
        QFile::remove(saving.path());
        TestFile output(saving.path());
        ASSERT_TRUE(output.open(OUTPUT_MODE));
        saving.expectError(output, Failure::Refused, reason, media);
        EXPECT_EQ(output.writes, 0);
    };
    {
        SCOPED_TRACE("sources");
        Saving saving;
        const WorkspaceDocument empty;
        for (int i = 0; i < motrack::MAX_ENVELOPE_SOURCES; ++i)
        {
            saving.add(empty);
        }
        EXPECT_EQ(saving.write().experiments().size(), 256U);
        saving.add(empty);
        expectRefused(saving, "too many sources");
    }
    {
        SCOPED_TRACE("media");
        Saving saving;
        std::vector<StoredReference> references;
        for (int i = 0; i <= motrack::MAX_CONTAINER_MEDIA; ++i)
        {
            const auto record = motrack::mediaLeftOut(recordOf(QByteArray::number(i)));
            references.push_back({.media = saving.addMedia(motrack::MediaLeftOut{.record = record}), .name = QString::number(i)});
        }
        saving.addStored(references);
        expectRefused(saving, "too many media files");
        // Only different media counts.
        saving.save.media.back() = saving.save.media.front();
        EXPECT_EQ(saving.write().media().size(), 20'000U);
    }
    {
        SCOPED_TRACE("the size of one file");
        Saving saving;
        const auto media = saving.addFile("a.avi", "x");
        saving.addStored({{.media = media, .name = "a.avi"}});
        class Huge final : public QFile
        {
          public:
            using QFile::QFile;
            [[nodiscard]] qint64 size() const override
            {
                return (std::numeric_limits<qint64>::max)();
            }
        };
        saving.writing.openLocal = [](const QString& path)
        {
            auto file = std::make_unique<Huge>(path);
            EXPECT_TRUE(file->open(QIODevice::ReadOnly | QIODevice::Unbuffered));
            return file;
        };
        expectRefused(saving, "\"a.avi\" is too large", media);
    }
    {
        SCOPED_TRACE("the block tables together");
        Saving saving;
        const auto half = (motrack::MAX_WORKSPACE_JSON_BYTES / 2 / 64 + 1) * BLOCK_SIZE;
        for (int i = 0; i < 2; ++i)
        {
            const auto name = QString::number(i);
            const auto media = saving.addFile(name, "x");
            saving.addStored({{.media = media, .name = name}});
        }
        class Large final : public QFile
        {
          public:
            Large(const QString& path, qint64 size) : QFile(path), m_Size(size)
            {}
            [[nodiscard]] qint64 size() const override
            {
                return m_Size;
            }

          private:
            qint64 m_Size;
        };
        saving.writing.openLocal = [half](const QString& path)
        {
            auto file = std::make_unique<Large>(path, half + QFileInfo(path).fileName().toInt());
            EXPECT_TRUE(file->open(QIODevice::ReadOnly | QIODevice::Unbuffered));
            return file;
        };
        expectRefused(saving, "too much media");
    }
    {
        SCOPED_TRACE("archives");
        Saving saving;
        const auto archive = openArchive(multitabPath());
        saving.addGroup(multitabGroup(archive));
        saving.add(memberOf(archive, "second.trk"));
        const auto needed = archive->announced(100'000);
        auto& reading = saving.writing.reading;
        const auto paths = needed.paths.value_or(0);
        reading.extractedBytes = 2 * needed.bytes;
        reading.extractedPaths = 2 * paths;
        reading.archiveExtractedBytes = needed.bytes;
        std::ignore = saving.write();
        reading.extractedBytes = (2 * needed.bytes) - 1;
        expectRefused(saving, "too large together");
        reading.extractedBytes = 2 * needed.bytes;
        reading.extractedPaths = (2 * paths) - 1;
        expectRefused(saving, "too many files and folders");
        reading.extractedPaths = 2 * paths;
        reading.archiveExtractedBytes = needed.bytes - 1;
        expectRefused(saving, "its Tracker files are too large when");
    }
    {
        SCOPED_TRACE("depth");
        for (const int depth : {100, 130})
        {
            Saving saving;
            auto document = linkedDocument();
            QJsonObject value{{"end", 1}};
            for (int i = 1; i < depth; ++i)
            {
                value = QJsonObject{{"x", value}};
            }
            document.nativeExtensions = QJsonObject{{"deep", value}};
            saving.add(document);
            if (depth == 100)
            {
                std::ignore = saving.write();
                continue;
            }
            expectRefused(saving, "nested too deeply");
        }
    }
}

TEST(NativeFileWriter, AnArchiveThatChangedStopsTheSave)
{
    const auto archive = openArchive(multitabPath());
    Saving saving;
    saving.add(memberOf(archive, "second.trk"));
    saving.options.progress = [&](qint64 done, qint64)
    {
        if (done == 0)
        {
            QFile copy(archive->sourcePath());
            ASSERT_TRUE(copy.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner));
            ASSERT_TRUE(copy.open(QIODevice::ReadWrite));
            ASSERT_TRUE(copy.seek(copy.size() / 2));
            copy.write("other");
        }
    };
    saving.expectError(Failure::ArchiveUnreadable, "Tracker file");
    saving.options.progress = [&](qint64, qint64)
    {
        QFile::resize(archive->sourcePath(), 10);
    };
    saving.expectError(Failure::ArchiveUnreadable, "Tracker file");
    saving.options.progress = {};
    QFile::remove(archive->sourcePath());
    saving.expectError(Failure::ArchiveUnreadable, "Tracker file");
}

TEST(NativeFileWriter, AnExtractedTrackerFileMustStillBeTheSame)
{
    for (const bool absent : {false, true})
    {
        const auto archive = openArchive(multitabPath());
        Saving saving;
        saving.add(memberOf(archive, "second.trk"));
        const auto path = archive->projectPath("second.trk");
        QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        if (absent)
        {
            ASSERT_TRUE(QFile::remove(path));
        }
        else
        {
            writeBytes(path, bytesOf(path) + "\n");
        }
        saving.expectError(Failure::ArchiveUnreadable, "temporary copy of a Tracker file");
    }
}

// ---- Failures while writing and checking

TEST(NativeFileWriter, ShortWritesGiveTheSameFile)
{
    Mixed mixed;
    TestFile output(mixed.saving.path());
    ASSERT_TRUE(output.open(OUTPUT_MODE));
    output.mostWritten = 9999;
    const auto written = mixed.saving.write(output);
    output.close(); // On Windows, no project opens while somebody can write to it.
    EXPECT_GT(output.writes, 100);
    EXPECT_EQ(mixed.saving.read().contents, written.contents());
}

/// The number of calls that a whole save makes to its file.
std::pair<int, int> countCalls(Mixed& mixed, qint64 mostWritten)
{
    QFile::remove(mixed.saving.path());
    TestFile output(mixed.saving.path());
    EXPECT_TRUE(output.open(OUTPUT_MODE));
    output.mostWritten = mostWritten;
    std::ignore = mixed.saving.write(output);
    return {output.writes, output.reads};
}

TEST(NativeFileWriter, AFailedWriteIsReportedWithItsCause)
{
    Mixed mixed;
    mixed.saving.options.readMediaBack = true;
    constexpr qint64 MOST = 100'000;
    const auto writes = countCalls(mixed, MOST).first;
    ASSERT_GE(writes, 10);
#ifdef Q_OS_WIN
    const std::vector<std::pair<int, Failure>> errors{{ERROR_DISK_FULL, Failure::NoSpace}, {ERROR_IO_DEVICE, Failure::WriteFailed}};
#else
    const std::vector<std::pair<int, Failure>> errors{{ENOSPC, Failure::NoSpace}, {EDQUOT, Failure::NoSpace}, {EIO, Failure::WriteFailed}};
#endif
    for (int write = 1; write <= writes; write += MOMENT_STEP)
    {
        for (const auto& [error, failure] : errors)
        {
            SCOPED_TRACE(testing::Message() << "write " << write << ", error " << error);
            QFile::remove(mixed.saving.path());
            TestFile output(mixed.saving.path());
            ASSERT_TRUE(output.open(OUTPUT_MODE));
            output.mostWritten = MOST;
            output.failWrite = write;
            output.fullError = error;
            mixed.saving.expectError(output, failure, "The test says no.");
            EXPECT_EQ(output.callsAfterFailure, 0) << "It went on after the error.";
        }
    }
}

TEST(NativeFileWriter, AnErrorCountsAlsoIfBytesWereWritten)
{
    Mixed mixed;
    TestFile output(mixed.saving.path());
    ASSERT_TRUE(output.open(OUTPUT_MODE));
    output.mostWritten = 100'000;
    output.errorWithCount = 2;
    mixed.saving.expectError(output, Failure::WriteFailed, "could not be written");
    EXPECT_EQ(output.writes, 2) << "It went on after the error.";
}

/// Also while the new file is read, where the readers would make another error of it.
TEST(NativeFileWriter, WhatProgressThrowsIsPassedOn)
{
    Mixed mixed;
    mixed.saving.options.readMediaBack = true;
    int steps = 0;
    mixed.saving.options.progress = [&](qint64, qint64)
    {
        ++steps;
    };
    EXPECT_TRUE(mixed.saving.write().mediaReadBack());
    const int all = steps;
    ASSERT_GT(all, 10);
    for (int at = 1; at <= all; at += MOMENT_STEP)
    {
        SCOPED_TRACE(at);
        mixed.renewStored();
        QFile::remove(mixed.saving.path());
        QFile output(mixed.saving.path());
        ASSERT_TRUE(output.open(OUTPUT_MODE));
        steps = 0;
        mixed.saving.options.progress = [&](qint64, qint64)
        {
            if (++steps == at)
            {
                throw motrack::ProjectError("The callback says no.");
            }
        };
        try
        {
            std::ignore = mixed.saving.write(output);
            ADD_FAILURE() << "It was written.";
        }
        catch (const NativeWriteError& error)
        {
            ADD_FAILURE() << error.what();
        }
        catch (const motrack::ProjectError& error)
        {
            EXPECT_STREQ(error.what(), "The callback says no.");
        }
        EXPECT_EQ(steps, at);
        EXPECT_EQ(output.size(), 0);
    }
}

TEST(NativeFileWriter, AFailedReadOfTheNewFileStopsTheSave)
{
    Mixed mixed;
    mixed.saving.options.readMediaBack = true;
    const auto reads = countCalls(mixed, (std::numeric_limits<qint64>::max)()).second;
    ASSERT_GT(reads, 30);
    for (int read = 1; read <= reads; read += MOMENT_STEP)
    {
        SCOPED_TRACE(read);
        QFile::remove(mixed.saving.path());
        TestFile output(mixed.saving.path());
        ASSERT_TRUE(output.open(OUTPUT_MODE));
        output.failRead = read;
        mixed.saving.expectError(output, Failure::CheckFailed, "");
    }
}

TEST(NativeFileWriter, ItCanBeCancelledAtAnyMoment)
{
    Mixed mixed;
    auto& saving = mixed.saving;
    saving.options.readMediaBack = true;
    constexpr qint64 MOST = 100'000;
    const auto [writes, reads] = countCalls(mixed, MOST);
    const auto expectCancelled = [&](TestFile& output)
    {
        saving.expectError(output, Failure::Cancelled, "");
        saving.cancelled = false;
        output.beforeRead = output.beforeWrite = {};
    };
    const auto run = [&](const std::function<void(TestFile&)>& prepare)
    {
        QFile::remove(saving.path());
        TestFile output(saving.path());
        ASSERT_TRUE(output.open(OUTPUT_MODE));
        output.mostWritten = MOST;
        prepare(output);
        expectCancelled(output);
    };
    const auto stopAt = [&saving](int& count, int at)
    {
        return [&saving, &count, at]
        {
            if (count == at)
            {
                saving.cancelled = true;
            }
        };
    };
    for (int write = 1; write <= writes; write += MOMENT_STEP)
    {
        SCOPED_TRACE(testing::Message() << "write " << write);
        run([&](TestFile& output) { output.beforeWrite = stopAt(output.writes, write); });
    }
    for (int read = 1; read <= reads; read += MOMENT_STEP)
    {
        SCOPED_TRACE(testing::Message() << "read " << read);
        run([&](TestFile& output) { output.beforeRead = stopAt(output.reads, read); });
    }
    int steps = 0;
    saving.options.progress = [&](qint64, qint64)
    {
        ++steps;
    };
    std::ignore = saving.write();
    const auto all = steps;
    ASSERT_GT(all, 15);
    for (int step = 1; step <= all; step += MOMENT_STEP)
    {
        SCOPED_TRACE(testing::Message() << "step " << step);
        steps = 0;
        saving.options.progress = [&](qint64, qint64)
        {
            if (++steps == step)
            {
                saving.cancelled = true;
            }
            EXPECT_LE(steps, step) << "It went on.";
        };
        run([](TestFile&) {});
    }
    saving.options.progress = {};
    saving.options.checkLocal = [&](int, const QString&, QFileDevice&)
    {
        saving.cancelled = true;
        return LocalMediaAnswer::Same;
    };
    run([](TestFile&) {});
    saving.cancelled = true;
    run([](TestFile&) {});
}

TEST(NativeFileWriter, CancellingWaitsForOneReadOnly)
{
    Saving saving;
    const auto media = saving.addFile("slow.avi", content(20 * BLOCK_SIZE, 1));
    saving.addStored({{.media = media, .name = "slow.avi"}});
    int reads = 0;
    saving.writing.openLocal = [&](const QString& path)
    {
        auto file = std::make_unique<TestFile>(path);
        EXPECT_TRUE(file->open(QIODevice::ReadOnly | QIODevice::Unbuffered));
        file->beforeRead = [&]
        {
            if (++reads == 3)
            {
                saving.cancelled = true; // While the drive is busy.
            }
        };
        return file;
    };
    saving.expectError(Failure::Cancelled, "");
    EXPECT_EQ(reads, 3);
}

TEST(NativeFileWriter, ProgressHasAFixedTotal)
{
    for (const bool back : {false, true})
    {
        Mixed mixed;
        mixed.saving.options.readMediaBack = back;
        std::vector<std::pair<qint64, qint64>> steps;
        mixed.saving.options.progress = [&](qint64 done, qint64 total)
        {
            steps.emplace_back(done, total);
        };
        std::ignore = mixed.saving.write();
        ASSERT_GT(steps.size(), 10U);
        const auto size = mixed.first.size();
        const auto archives = 3 * QFileInfo(multitabPath()).size();
        // Three files of one size are compared. They and the stored one are written, and one of them turns out to be a copy.
        const auto total = (3 * size) + (2 * archives) + (((3 * size) + mixed.old.size()) * (back ? 2 : 1));
        EXPECT_EQ(steps.front(), std::pair(qint64{0}, total));
        EXPECT_EQ(steps.back(), std::pair(total, total));
        EXPECT_TRUE(std::ranges::is_sorted(steps));
        EXPECT_TRUE(std::ranges::all_of(steps, [&](const auto& step) { return step.second == total; }));
    }
}

/// Damage between writing and checking, at places all over the file.
TEST(NativeFileWriter, TheCheckFindsAFileThatIsNotRight)
{
    Mixed mixed;
    auto& saving = mixed.saving;
    std::ignore = saving.write();
    const auto size = QFileInfo(saving.path()).size();
    QFile complete(saving.path());
    ASSERT_TRUE(complete.open(QIODevice::ReadOnly | QIODevice::Unbuffered));
    const auto directory = motrack::readContainerDirectory(complete);
    complete.close();
    const auto inMedia = [&](qint64 at)
    {
        return std::ranges::any_of(directory.media,
                                   [at](const auto& entry) { return at >= *entry.dataPosition && at < *entry.dataPosition + entry.size; });
    };
    int media = 0;
    int other = 0;
    const auto flipAt = [&](qint64 at)
    {
        saving.writing.written = [&, at]
        {
            QFile file(saving.path());
            ASSERT_TRUE(file.open(QIODevice::ReadWrite | QIODevice::Unbuffered));
            char byte = 0;
            ASSERT_TRUE(file.seek(at) && file.getChar(&byte) && file.seek(at) && file.putChar(static_cast<char>(byte ^ 4)));
        };
    };
    std::vector<qint64> places;
    const auto spread = [&places](qint64 from, qint64 to, int count)
    {
        for (int i = 0; i < count; ++i)
        {
            places.push_back(from + ((to - from) * i / count));
        }
    };
    spread(0, size, 25);
    spread(0, directory.media.at(0).dataPosition.value_or(0), 20);
    spread(directory.project.dataPosition.value_or(0), size, 25);
    for (std::size_t i = 0; i < places.size(); i += MOMENT_STEP)
    {
        const auto at = places[i];
        SCOPED_TRACE(at);
        flipAt(at);
        if (inMedia(at))
        {
            ++media;
            saving.options.readMediaBack = false;
            EXPECT_NO_THROW(std::ignore = saving.write()); // This is why it can be read back.
            saving.options.readMediaBack = true;
            saving.expectError(Failure::CheckFailed, "its media has other bytes");
        }
        else
        {
            ++other;
            saving.options.readMediaBack = false;
            saving.expectError(Failure::CheckFailed, "");
        }
    }
    EXPECT_GT(media, 10 / MOMENT_STEP);
    EXPECT_GT(other, 10 / MOMENT_STEP);
    // The header of some media, its descriptor, and the directory.
    saving.options.readMediaBack = false;
    const auto& entry = directory.media.at(1);
    const auto start = entry.dataPosition.value_or(0);
    for (const auto at : {start - 8, start + entry.size + 5, size - 30, size - 1})
    {
        flipAt(at);
        saving.expectError(Failure::CheckFailed, "");
    }
    for (const qint64 change : {-1, 1})
    {
        saving.writing.written = [&]
        {
            QFile::resize(saving.path(), QFileInfo(saving.path()).size() + change);
        };
        saving.expectError(Failure::CheckFailed, "another size");
    }
}

/// Another complete project in the same file is not the one that was saved.
TEST(NativeFileWriter, TheCheckFindsAnotherProject)
{
    Saving other;
    other.add(linkedDocument());
    std::ignore = other.write();
    Saving saving;
    saving.add(linkedDocument());
    saving.writing.written = [&]
    {
        QFile file(saving.path());
        ASSERT_TRUE(file.open(QIODevice::ReadWrite | QIODevice::Unbuffered));
        const auto bytes = bytesOf(other.path());
        ASSERT_EQ(bytes.size(), file.size()); // Only the IDs differ.
        ASSERT_EQ(file.write(bytes), bytes.size());
    };
    saving.expectError(Failure::CheckFailed, "its checksum does not match");
}

/// Changes `project.json` in a complete file, which gets a right checksum.
void changeProject(const QString& path, const std::function<void(QString&)>& change)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadWrite | QIODevice::Unbuffered));
    const auto directory = motrack::readContainerDirectory(file);
    auto text = QString::fromUtf8(motrack::detail::nativeJson(nativeBody(motrack::readContainerProject(file, directory))));
    const auto before = text;
    change(text);
    ASSERT_NE(text, before);
    const auto json = motrack::detail::sealEnvelopeJson(text.toUtf8());
    ASSERT_EQ(json.size(), directory.project.size);
    ASSERT_TRUE(file.seek(directory.project.dataPosition.value_or(0)));
    ASSERT_EQ(file.write(json), json.size());
}

/// Each of these is a valid project.
TEST(NativeFileWriter, TheCheckComparesEveryPart)
{
    Saving saving;
    writeBytes(saving.folder.filePath("linked.png"), "x");
    saving.add(documentWith({"linked.png"}));
    const auto second = saving.addStored({{.media = saving.addFile("a.png", "picture"), .name = "a.png"}});
    const auto last = saving.add(linkedDocument());
    saving.save.view.selected = second;
    const auto text = [](const QUuid& id)
    {
        return id.toString(QUuid::WithoutBraces);
    };
    const auto expectFound = [&](const std::string& part, const std::function<void(QString&)>& change)
    {
        saving.writing.written = [&]
        {
            changeProject(saving.path(), change);
        };
        saving.expectError(Failure::CheckFailed, part);
    };
    expectFound("other experiments",
                [&](QString& json) { json.replace(R"("selected":")" + text(second), R"("selected":")" + text(last)); });
    expectFound("its experiments", [](QString& json) { json.replace("linked.png", "linkeD.png"); });
    expectFound("its experiments", [](QString& json) { json.replace("a.png", "b.png"); });
    expectFound("other experiments", [&](QString& json) { json.replace(text(last), text(numbered(77))); });
    expectFound("its media",
                [](QString& json)
                {
                    const auto record = recordOf("picture");
                    const auto other = recordOf("pictur2");
                    json.replace(QString::fromLatin1(record.digest.toHex()), QString::fromLatin1(other.digest.toHex()));
                    json.replace(QString::fromLatin1(record.blocks.toHex()), QString::fromLatin1(other.blocks.toHex()));
                });
}

/// The documents, the records and the media stay the same. Only which media an experiment shows is another.
TEST(NativeFileWriter, TheCheckFindsSwappedMedia)
{
    Saving saving;
    const auto a = saving.addFile("a.png", "one picture");
    const auto b = saving.addFile("b.png", "another picture");
    saving.addStored({{.media = a, .name = "a.png"}, {.media = b, .name = "b.png"}});
    saving.writing.written = [&]
    {
        changeProject(saving.path(), [](QString& json) { json.replace("[0,1]", "[1,0]"); });
    };
    saving.expectError(Failure::CheckFailed, "its experiments");
}

TEST(NativeFileWriter, TheCheckNeedsTemporarySpaceForArchives)
{
    Saving saving;
    saving.add(memberOf(openArchive(multitabPath()), "second.trk"));
    saving.writing.reading.freeSpace = []
    {
        return qint64{10};
    };
    saving.expectError(Failure::CheckFailed, "not enough free space for temporary files");
}

// ---- The container

TEST(ContainerWriter, AnUnfinishedFileIsNoProject)
{
    QTemporaryDir folder;
    for (int step = 0; step < 4; ++step)
    {
        QFile file(folder.filePath(QString::number(step)));
        ASSERT_TRUE(file.open(OUTPUT_MODE));
        {
            motrack::detail::ContainerWriter writer(file);
            writer.begin("save", 36);
            if (step > 0)
            {
                writer.write(QByteArray(36, 'x'));
            }
            if (step > 1)
            {
                writer.end();
                writer.begin("media/0", 3'000'000);
                writer.write(QByteArray(step > 2 ? 3'000'000 : 2'000'000, 'x'));
            }
            if (step > 2)
            {
                writer.end();
            }
        }
        EXPECT_FALSE(bytesOf(file.fileName()).contains(QByteArray("PK\x05\x06")));
        EXPECT_FALSE(bytesOf(file.fileName()).contains(QByteArray("PK\x01\x02")));
        EXPECT_EQ(file.size() > 0, step > 1);
    }
}

TEST(ContainerWriter, AnEntryHasExactlyItsSize)
{
    QTemporaryDir folder;
    QFile file(folder.filePath("file"));
    ASSERT_TRUE(file.open(OUTPUT_MODE));
    motrack::detail::ContainerWriter writer(file);
    writer.begin("save", 3);
    writer.write("ab");
    EXPECT_THROW(writer.write("cd"), motrack::detail::ContainerWriteError);
    // An error is final.
    EXPECT_THROW(writer.write("c"), motrack::detail::ContainerWriteError);
    EXPECT_THROW(std::ignore = writer.finish(), motrack::detail::ContainerWriteError);

    ASSERT_TRUE(file.resize(0) && file.seek(0));
    motrack::detail::ContainerWriter incomplete(file);
    incomplete.begin("save", 3);
    incomplete.write("ab");
    EXPECT_THROW(incomplete.end(), motrack::detail::ContainerWriteError);
}

#ifdef Q_OS_LINUX
/// A file with Qt's buffer first writes when it is flushed. This device is always full.
TEST(ContainerWriter, AFailedFlushIsAnError)
{
    QFile file("/dev/full");
    if (!file.open(QIODevice::WriteOnly))
    {
        GTEST_SKIP() << "There is no /dev/full.";
    }
    motrack::detail::ContainerWriter writer(file);
    writer.begin("save", 2);
    writer.write("ab");
    writer.end();
    try
    {
        std::ignore = writer.finish();
        ADD_FAILURE() << "It was written.";
    }
    catch (const motrack::detail::ContainerWriteError& error)
    {
        EXPECT_TRUE(error.full()) << error.what();
    }
}
#endif

/// Keeps only the writes that are not all zeros, so that a file of many GiB needs no space and little time.
class SparseFile final : public QFile
{
  public:
    using QFile::QFile;
    std::unique_ptr<SparseDevice> device = std::make_unique<SparseDevice>();

  protected:
    qint64 writeData(const char* data, qint64 size) override
    {
        const auto bytes = QByteArrayView(data, size);
        if (bytes.front() == '\0' && std::ranges::equal(bytes.first(size - 1), bytes.sliced(1)))
        {
            device->length += size;
        }
        else
        {
            device->add(bytes.toByteArray());
        }
        return size;
    }
};

TEST(ContainerWriter, SizesAndPositionsCanNeedMoreThan32Bits)
{
    // The last size without ZIP64 fields, the mark for them, and more.
    for (const qint64 size : {qint64{0xfffffffe}, qint64{0xffffffff}, qint64{0x100000005}})
    {
        SCOPED_TRACE(size);
        QTemporaryDir folder;
        SparseFile file(folder.filePath("file"));
        ASSERT_TRUE(file.open(OUTPUT_MODE));
        const auto id = numbered(3).toByteArray(QUuid::WithoutBraces);
        std::vector<motrack::detail::WrittenEntry> entries;
        {
            motrack::detail::ContainerWriter writer(file);
            const auto add = [&writer](const QByteArray& name, const QByteArray& bytes)
            {
                writer.begin(name, bytes.size());
                writer.write(bytes);
                writer.end();
            };
            add("save", id);
            writer.begin("media/0", size);
            const QByteArray zeros(qsizetype{16} * 1024 * 1024, '\0');
            for (qint64 left = size; left > 0; left -= zeros.size())
            {
                writer.write(QByteArrayView(zeros).first((std::min)(left, zeros.size())));
            }
            writer.end();
            add("media/1", "behind it");
            add("project.json", "{}");
            const auto length = writer.finish(); // It writes, so it must come before the other length is read.
            EXPECT_EQ(length, file.device->length);
            entries = writer.entries();
        }
        auto& device = *file.device;
        ASSERT_TRUE(device.open(QIODevice::ReadOnly | QIODevice::Unbuffered));
        const auto directory = motrack::readContainerDirectory(device);
        EXPECT_EQ(directory.saveId, numbered(3));
        EXPECT_EQ(directory.media.at(0).size, size);
        EXPECT_EQ(directory.media.at(0).dataPosition, entries.at(1).position);
        EXPECT_EQ(directory.media.at(1).dataPosition, entries.at(2).position);
        EXPECT_GT(entries.at(2).position, size);
        EXPECT_EQ(motrack::detail::readPart(device, entries.at(2).position, 9), "behind it");
        EXPECT_EQ(motrack::readContainerProject(device, directory), "{}");
    }
}

} // namespace
