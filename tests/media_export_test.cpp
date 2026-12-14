// "Save the media as a file…": copies media from inside a version-8 file into ordinary files (docs/native-format.md,
// "Getting the media out").

#include "media_export.hpp"

#include "file_stamps.hpp"
#include "filesystem_path.hpp"
#include "local_media_path.hpp"
#include "native_file_writer.hpp"
#include "native_leftover_record.hpp"
#include "native_leftovers.hpp"
#include "native_set_fixture.hpp"
#include "native_set_input.hpp"
#include "native_set_save.hpp"
#include "protected_originals.hpp"
#include "replacement_calls.hpp"
#include "session_files.hpp"
#include "stored_media.hpp"
#include "test_switches.hpp"
#include "workspace_session.hpp"
#include "workspace_sets.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace
{

using namespace motrack::test;
using motrack::DestinationCheck;
using motrack::MediaExportOptions;
using motrack::MediaExportRequest;
using motrack::NativeSaveOutcome;
using motrack::NativeSaveRefusal;
using motrack::NativeSaveReport;
using motrack::NativeSaveStep;
using motrack::NativeWriteFailure;
using motrack::detail::CallAnswer;
using motrack::detail::CallResult;

constexpr qint64 BLOCK = motrack::MEDIA_BLOCK_BYTES;

QByteArray bytesFor(int seed, qint64 size)
{
    QByteArray result(size, Qt::Uninitialized);
    auto value = static_cast<std::uint32_t>(seed) + 1;
    for (auto& byte : result)
    {
        value = value * 1664525U + 1013904223U;
        byte = static_cast<char>(value >> 24U);
    }
    return result;
}

const QByteArray& movie()
{
    static const auto bytes = bytesFor(0, (3 * BLOCK) + 1234);
    return bytes;
}
QByteArray picture(int number)
{
    return bytesFor(number + 1, number == 1 ? BLOCK + 7 : 5000 + number);
}

enum Experiment : std::uint8_t
{
    Movie = 1,
    Pictures,
    Linked
};

/// A project with a movie, a sequence of three pictures that shows the second one twice, and an experiment with linked pictures.
/// They are fixed bytes, because a copy does not look into them.
void writeProject(const QString& path, const QString& linkedProject)
{
    const QTemporaryDir folder;
    motrack::NativeSave save;
    const auto add = [&](const QString& name, const QByteArray& bytes)
    {
        writeAll(folder.filePath(name), bytes);
        save.media.emplace_back(motrack::LocalMedia{.path = folder.filePath(name)});
    };
    const auto document = [](const QString& source, std::vector<std::string> names)
    {
        auto result = motrack::importTrackerDocument(source);
        result.project = motrack::model::resolveArchiveMedia(std::move(result.project), std::move(names));
        return result;
    };
    const auto baseline = QString::fromUtf8(MOTRACK_FIXTURES) + "/native/baseline.trk";
    add("movie", movie());
    save.sources.emplace_back(
        motrack::StandaloneToSave{.id = numbered(Movie),
                                  .document = document(baseline, {"Ball 1.mp4"}),
                                  .mediaProjectPath = baseline,
                                  .inside = std::vector<motrack::StoredReference>{{.media = 0, .name = "Ball 1.mp4"}}});
    for (int number = 0; number < 3; ++number)
        add(QString::number(number), picture(number));
    save.sources.emplace_back(motrack::StandaloneToSave{
        .id = numbered(Pictures),
        .document = document(linkedProject, {"b.png", "a.png", "a.png", "c.png"}),
        .mediaProjectPath = linkedProject,
        .inside = std::vector<motrack::StoredReference>{
            {.media = 1, .name = "b.png"}, {.media = 2, .name = "a.png"}, {.media = 2, .name = "a.png"}, {.media = 3, .name = "c.png"}}});
    save.sources.emplace_back(motrack::StandaloneToSave{.id = numbered(Linked),
                                                        .document = motrack::importTrackerDocument(linkedProject),
                                                        .mediaProjectPath = linkedProject,
                                                        .inside = {}});
    save.view = {.shown = {numbered(Movie), numbered(Pictures), numbered(Linked)}, .selected = numbered(Movie)};
    save.destination = path;
    motrack::NativeWriteOptions options;
    options.checkLocal = [](int, const QString&, QFileDevice&)
    {
        return motrack::LocalMediaAnswer::Same;
    };
    QFile output(path);
    ASSERT_TRUE(output.open(QIODevice::ReadWrite | QIODevice::Truncate | QIODevice::Unbuffered));
    std::ignore = motrack::writeNativeFile(output, save, options);
}

struct Export
{
    QTemporaryDir folder;
    QString base = QFileInfo(folder.path()).canonicalFilePath();
    QString project = base + "/Ball.motrack";
    QString linked = base + "/linked";
    QString out = base + "/out";
    QString target = out + "/Ball 1.mp4";
    QString sequence = out + "/Pictures";
    HookedCalls calls;
    motrack::WorkspaceSession session;
    motrack::WorkspaceSets& sets = session.sets();
    motrack::OpenedSet opened;
    MediaExportOptions options;
    motrack::detail::DriveSpace space;

    Export()
    {
        QDir(base).mkdir("out");
        QDir(base).mkpath("linked/images");
        QFile::copy(setFixture("linked-images.trk"), linked + "/linked-images.trk");
        for (int number = 0; number < 4; ++number)
            writeAll(linked + QString("/images/frame%1.png").arg(number), bytesFor(100 + number, 300));
        writeProject(project, linked + "/linked-images.trk");
        auto prepared = motrack::prepareNativeSet(project, nullptr, session.files());
        opened = sets.adopt(prepared);
    }
    [[nodiscard]] MediaExportRequest request(Experiment number) const
    {
        auto result = session.mediaExport(opened.sources.at(static_cast<std::size_t>(number) - 1).documents.front());
        if (!result)
            throw std::runtime_error("The media is not stored.");
        return *std::move(result);
    }
    NativeSaveReport copyTo(const QString& path, const MediaExportRequest& request, int reference = 0)
    {
        return motrack::detail::exportMedia(request, reference, path, options, calls, [this](const QString&) { return space; });
    }
    NativeSaveReport copyTo(const QString& path)
    {
        return copyTo(path, request(Movie));
    }
    NativeSaveReport copyPictures(const QString& path, const MediaExportRequest& request)
    {
        return motrack::detail::exportPictures(request, path, options, calls, [this](const QString&) { return space; });
    }
    NativeSaveReport copyPictures()
    {
        return copyPictures(sequence, request(Pictures));
    }
    [[nodiscard]] static QStringList names(const QString& folder)
    {
        return QDir(folder).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDir::Name);
    }
    void expectPictures(const QString& in) const
    {
        EXPECT_EQ(names(in), (QStringList{"a.png", "b.png", "c.png"}));
        EXPECT_EQ(readAll(in + "/b.png"), picture(0));
        EXPECT_EQ(readAll(in + "/a.png"), picture(1));
        EXPECT_EQ(readAll(in + "/c.png"), picture(2));
    }
    /// Changes one byte inside the project, and nothing else that shows it.
    void damage(const QByteArray& content, qint64 offset) const
    {
        QFile file(project);
        ASSERT_TRUE(file.open(QIODevice::ReadWrite | QIODevice::Unbuffered));
        const auto time = file.fileTime(QFileDevice::FileModificationTime);
        const auto at = file.readAll().indexOf(content);
        ASSERT_GE(at, 0);
        ASSERT_TRUE(file.seek(at + offset));
        ASSERT_TRUE(file.putChar(static_cast<char>(content.at(offset) ^ 1)));
        ASSERT_TRUE(file.setFileTime(time, QFileDevice::FileModificationTime));
    }
};

void expectSaved(const NativeSaveReport& report)
{
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Saved) << (report.problem ? report.problem->message : "");
    EXPECT_TRUE(report.replaced());
    EXPECT_FALSE(report.problem);
    EXPECT_TRUE(report.temporaryFile.isEmpty());
    EXPECT_TRUE(report.leftoverRecord.isEmpty());
}

void expectRefused(const NativeSaveReport& report, NativeSaveRefusal refusal)
{
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Refused);
    EXPECT_EQ(report.refusal, refusal);
    EXPECT_FALSE(report.replaced());
}

/// The reference that the problem names.
std::optional<int> problemMedia(const NativeSaveReport& report)
{
    return report.problem ? report.problem->media : std::nullopt;
}

/// Stopped by the content, and nothing is left.
void expectFailed(const NativeSaveReport& report, NativeWriteFailure failure)
{
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Failed);
    EXPECT_FALSE(report.replaced());
    ASSERT_TRUE(report.problem);
    EXPECT_EQ(report.problem->writing, failure) << report.problem->message;
    EXPECT_TRUE(report.temporaryFile.isEmpty());
}

// ---- One file

TEST(MediaExport, AMovieGetsEveryByteAndTheProjectStays)
{
    Export lesson;
    const auto before = readAll(lesson.project);
    std::vector<std::pair<qint64, qint64>> told;
    lesson.options.progress = [&](qint64 done, qint64 total)
    {
        told.emplace_back(done, total);
        EXPECT_FALSE(QFile::exists(lesson.target)); // It appears only when it is complete.
    };
    const auto start = QDateTime::currentDateTime().addSecs(-5);
    const auto report = lesson.copyTo(lesson.target);
    expectSaved(report);
    EXPECT_EQ(report.path, lesson.target);
    EXPECT_FALSE(report.file);
    EXPECT_EQ(readAll(lesson.target), movie());
    EXPECT_EQ(Export::names(lesson.out), QStringList{"Ball 1.mp4"});
    EXPECT_GT(QFileInfo(lesson.target).lastModified(), start);
    ASSERT_EQ(told.size(), 8U);
    EXPECT_TRUE(std::ranges::is_sorted(told));
    EXPECT_EQ(told.back(), std::pair(2 * movie().size(), 2 * movie().size()));
    EXPECT_EQ(readAll(lesson.project), before);
    EXPECT_FALSE(lesson.sets.changes(lesson.opened.set).unconfirmed);
    // The same rights as any new file.
    writeAll(lesson.out + "/other", "x");
    EXPECT_EQ(QFile::permissions(lesson.target), QFile::permissions(lesson.out + "/other"));
    // One picture of a sequence.
    lesson.options.progress = {};
    expectSaved(lesson.copyTo(lesson.out + "/one.png", lesson.request(Pictures), 3));
    EXPECT_EQ(readAll(lesson.out + "/one.png"), picture(2));
    // Linked media is a file already.
    EXPECT_FALSE(lesson.session.mediaExport(lesson.opened.sources.at(Linked - 1).documents.front()));
}

TEST(MediaExport, AnExistingFileNeedsAQuestion)
{
    Export lesson;
    writeAll(lesson.target, "my own film");
    const auto asks = lesson.copyTo(lesson.target);
    EXPECT_EQ(asks.outcome, NativeSaveOutcome::Conflict);
    EXPECT_EQ(readAll(lesson.target), "my own film");
    ASSERT_TRUE(asks.conflict);
    // The answer counts only for this file.
    lesson.options.consent = {*asks.conflict};
    writeAll(lesson.target, "another film");
    EXPECT_EQ(lesson.copyTo(lesson.target).outcome, NativeSaveOutcome::Conflict);
    EXPECT_EQ(readAll(lesson.target), "another film");
    writeAll(lesson.target, "my own film");
    expectSaved(lesson.copyTo(lesson.target));
    EXPECT_EQ(readAll(lesson.target), movie());

    // A file dialog has asked. But not for a file that appears or changes during the copy.
    lesson.options = {.progress = {}, .nameChosen = true};
    writeAll(lesson.target, "my own film");
    expectSaved(lesson.copyTo(lesson.target));
    for (const QString name : {"appears.mp4", "changes.mp4", "replaced.mp4"})
    {
        SCOPED_TRACE(name.toStdString());
        const auto path = lesson.out + '/' + name;
        if (name != "appears.mp4")
            writeAll(path, "my own film");
        bool changed = false;
        lesson.options.progress = [&](qint64 done, qint64 total)
        {
            if (done != total || changed)
                return;
            if (name == "replaced.mp4")
                EXPECT_TRUE(QFile::rename(path, lesson.base + "/moved away"));
            QFile file(path);
            changed = file.open(QIODevice::WriteOnly) && file.write("from another program") > 0;
        };
        const auto report = lesson.copyTo(path);
#ifdef Q_OS_WIN
        if (name == "changes.mp4") // There, nobody can write to the file that will be replaced, so it is still the one of the question.
        {
            EXPECT_FALSE(changed);
            expectSaved(report);
            continue;
        }
#endif
        EXPECT_TRUE(changed);
        EXPECT_EQ(report.outcome, NativeSaveOutcome::Conflict);
        EXPECT_EQ(readAll(path), "from another program");
    }
    EXPECT_EQ(Export::names(lesson.out), (QStringList{"Ball 1.mp4", "appears.mp4", "changes.mp4", "replaced.mp4"}));
}

TEST(MediaExport, FilesOfTheSessionAreNeverReplaced)
{
    Export lesson;
    lesson.options.nameChosen = true;
    // A project can have any name, so its ending does not protect it.
    const auto request = lesson.request(Movie);
    const auto tracker = lesson.out + "/opened.mp4";
    writeAll(tracker, "opened");
    lesson.session.addOriginal(tracker);
    const auto linked = lesson.linked + "/images/frame2.png";
    const auto linkedBytes = readAll(linked);
    lesson.options.progress = [](qint64, qint64)
    {
        ADD_FAILURE() << "Nothing should be copied for nothing.";
    };
    for (const auto& path : {tracker, linked})
    {
        SCOPED_TRACE(path.toStdString());
        expectRefused(lesson.copyTo(path, request), NativeSaveRefusal::SessionFile);
    }
    EXPECT_EQ(readAll(linked), linkedBytes);
    // Another name of the same file, and its place when it is missing: the copy would become the linked picture.
    // The system can refuse a link: not every drive has them, and on Windows a symbolic one needs a right. `QFile::link` makes
    // a shortcut there, which is a file of its own.
    std::error_code noLink;
    const auto hard = lesson.out + "/hard link.png";
    std::filesystem::create_hard_link(motrack::toFilesystemPath(linked), motrack::toFilesystemPath(hard), noLink);
    if (!noLink)
        expectRefused(lesson.copyTo(hard, request), NativeSaveRefusal::SessionFile);
    const auto symbolic = lesson.out + "/symbolic link.png";
    std::filesystem::create_symlink(motrack::toFilesystemPath(linked), motrack::toFilesystemPath(symbolic), noLink);
    if (!noLink)
        expectRefused(lesson.copyTo(symbolic, request), NativeSaveRefusal::SessionFile);
    EXPECT_EQ(readAll(linked), linkedBytes);
    ASSERT_TRUE(QFile::remove(linked));
    expectRefused(lesson.copyTo(linked, request), NativeSaveRefusal::SessionFile);
    EXPECT_FALSE(QFile::exists(linked));
    // Pictures in a new folder, where those of an experiment are missing.
    ASSERT_TRUE(QDir(lesson.linked + "/images").removeRecursively());
    expectRefused(lesson.copyPictures(lesson.linked + "/images", lesson.request(Pictures)), NativeSaveRefusal::SessionFile);
    EXPECT_FALSE(QFile::exists(lesson.linked + "/images"));
    // The project, under every name.
    for (const auto& path : {lesson.project, lesson.out + "/new.motrack", lesson.out + "/new.TRK", lesson.out + "/new.trz"})
        expectRefused(lesson.copyTo(path, request), NativeSaveRefusal::InvalidTarget);
    const auto alias = lesson.out + "/alias.mp4";
    std::filesystem::create_symlink(motrack::toFilesystemPath(lesson.project), motrack::toFilesystemPath(alias), noLink);
    if (!noLink)
        expectRefused(lesson.copyTo(alias, request), NativeSaveRefusal::InvalidTarget);
}

/// Another program gives a linked picture the name of the target as well.
TEST(MediaExport, ALinkedFileThatAppearsIsNotReplaced)
{
    Export lesson;
    const auto linked = lesson.linked + "/images/frame2.png";
    std::error_code error;
    lesson.options.progress = [&](qint64 done, qint64 total)
    {
        if (done == total)
            std::filesystem::create_hard_link(motrack::toFilesystemPath(linked), motrack::toFilesystemPath(lesson.target), error);
    };
    const auto report = lesson.copyTo(lesson.target);
    if (error)
        GTEST_SKIP() << "This drive has no hard links.";
    expectRefused(report, NativeSaveRefusal::SessionFile);
    EXPECT_EQ(readAll(lesson.target), readAll(linked));
}

/// It was opened while the copy was running.
TEST(MediaExport, AFileThatIsOpenedMeanwhileIsNotReplaced)
{
    for (const bool pictures : {false, true})
    {
        SCOPED_TRACE(pictures);
        Export lesson;
        lesson.options.nameChosen = true;
        const auto path = pictures ? lesson.sequence : lesson.target;
        if (!pictures)
            writeAll(path, "project");
        lesson.options.progress = [&](qint64 done, qint64 total)
        {
            if (done == total)
                lesson.session.addOriginal(path);
        };
        expectRefused(pictures ? lesson.copyPictures() : lesson.copyTo(path), NativeSaveRefusal::SessionFile);
        EXPECT_EQ(QFile::exists(path), !pictures);
        EXPECT_EQ(Export::names(lesson.out).size(), pictures ? 0 : 1);
    }
}

TEST(MediaExport, AProtectedFileIsRefused)
{
    Export lesson;
    lesson.options.nameChosen = true;
    writeAll(lesson.target, "damaged project");
    {
        const auto original = motrack::protectOriginal(lesson.target);
        const auto report = lesson.copyTo(lesson.target);
        expectRefused(report, NativeSaveRefusal::Protected);
        EXPECT_EQ(report.check, DestinationCheck::Protected);
    }
    EXPECT_EQ(readAll(lesson.target), "damaged project");
    // The place counts, also if the file was moved.
    writeAll(lesson.sequence, "damaged project");
    const auto original = motrack::protectOriginal(lesson.sequence);
    ASSERT_TRUE(QFile::rename(lesson.sequence, lesson.out + "/moved"));
    lesson.options.progress = [](qint64, qint64)
    {
        ADD_FAILURE() << "Nothing should be copied for nothing.";
    };
    expectRefused(lesson.copyPictures(), NativeSaveRefusal::Protected);
    // And if it is protected at the last moment.
    std::shared_ptr<const motrack::ProtectedOriginal> late;
    lesson.options.progress = [&](qint64 done, qint64 total)
    {
        if (done == total)
        {
            writeAll(lesson.out + "/Late", "x");
            late = motrack::protectOriginal(lesson.out + "/Late");
            QFile::remove(lesson.out + "/Late");
        }
    };
    expectRefused(lesson.copyPictures(lesson.out + "/Late", lesson.request(Pictures)), NativeSaveRefusal::Protected);
    EXPECT_EQ(Export::names(lesson.out), (QStringList{"Ball 1.mp4", "moved"}));
}

// ---- Names

TEST(MediaExport, OnlyNamesThatEverySystemCanHave)
{
    Export lesson;
    const auto request = lesson.request(Movie);
    const auto pictures = lesson.request(Pictures);
    const QStringList names{"New.mp4~media",
                            "New.mp4~MEDIA",
                            "New~",
                            "New.mp4~media.rmlock",
                            "New.mp4.motrack-leftover.json",
                            "a:b.mp4",
                            ".hidden",
                            ".hidden.mp4",
                            "what?.mp4",
                            "CON.mp4",
                            "lpt1",
                            "end.",
                            "end ",
                            QString(241, 'x'),
                            "a\u202Eb.mp4",
                            "line\nbreak.mp4"};
    for (const auto& name : names)
    {
        SCOPED_TRACE(name.toStdString());
        const auto path = lesson.out + '/' + name;
        expectRefused(lesson.copyTo(path, request), NativeSaveRefusal::InvalidTarget);
        expectRefused(lesson.copyPictures(path, pictures), NativeSaveRefusal::InvalidTarget);
    }
    expectRefused(lesson.copyTo(lesson.out + "/no folder/a.mp4", request), NativeSaveRefusal::InvalidTarget);
    expectRefused(lesson.copyPictures(lesson.out + "/no folder/a", pictures), NativeSaveRefusal::InvalidTarget);
    EXPECT_TRUE(Export::names(lesson.out).isEmpty());
    // The longest one, and one from another script.
    for (const auto& name : {QString(236, 'x') + ".mp4", QString(QStringLiteral("Бросок мяча №1 – 落体.mp4"))})
    {
        expectSaved(lesson.copyTo(lesson.out + '/' + name, request));
        EXPECT_EQ(readAll(lesson.out + '/' + name), movie());
    }
    expectSaved(lesson.copyPictures(lesson.out + '/' + QString(240, 'y'), pictures));
}

TEST(MediaExport, ASuggestedNameCanAlwaysBeUsed)
{
    Export lesson;
    const auto suggested = [&lesson](const QString& name)
    {
        auto stored = *lesson.request(Movie).stored;
        stored.references.front().media.name = name;
        const auto result = motrack::suggestedMediaName(stored, 0);
        const auto path = lesson.out + '/' + result;
        EXPECT_EQ(lesson.copyTo(path).outcome, NativeSaveOutcome::Saved) << result.toStdString();
        EXPECT_TRUE(QFile::remove(path));
        return result;
    };
    EXPECT_EQ(suggested("Ball 1.mp4"), "Ball 1.mp4");
    EXPECT_EQ(suggested("../../etc/x.mp4"), "x.mp4");
    EXPECT_EQ(suggested("C:\\films\\x.mp4"), "C__films_x.mp4");
    EXPECT_EQ(suggested("what?.mp4"), "what_.mp4");
    EXPECT_EQ(suggested("CON.mp4"), "_CON.mp4");
    EXPECT_EQ(suggested("old.trk"), "old_trk");
    EXPECT_EQ(suggested(".hidden"), "_hidden");
    EXPECT_EQ(suggested(".hidden.mp4"), "_hidden.mp4");
    EXPECT_EQ(suggested(".motrack"), "_motrack");
    EXPECT_EQ(suggested("film.mp4~"), "film.mp4_");
    EXPECT_EQ(suggested("film.mp4~media"), "film.mp4~medi_");
    // No ending that a program knows.
    EXPECT_EQ(suggested("a." + QString(250, 'x')), "a." + QString(238, 'x'));
    EXPECT_GT(suggested("a." + QString(245, QChar(0x00e4))).toUtf8().size(), 230);
    // One that could be known stays.
    EXPECT_EQ(suggested(QString(240, 'x') + ".jpeg"), QString(235, 'x') + ".jpeg");
    EXPECT_FALSE(suggested("").isEmpty());
    EXPECT_FALSE(suggested("...").isEmpty());
    const auto shortened = suggested(QString(120, QChar(0x843d)) + ".mp4");
    EXPECT_TRUE(shortened.endsWith(".mp4"));
    EXPECT_LE(shortened.toUtf8().size(), 240);
    EXPECT_GT(shortened.toUtf8().size(), 230);
}

// ---- What can go wrong with the content

TEST(MediaExport, DamagedMediaLeavesNoFile)
{
    Export lesson;
    lesson.options.nameChosen = true;
    writeAll(lesson.target, "my own film");
    ASSERT_NO_FATAL_FAILURE(lesson.damage(movie(), (2 * BLOCK) + 5));
    const auto report = lesson.copyTo(lesson.target);
    expectFailed(report, NativeWriteFailure::MediaDamaged);
    EXPECT_EQ(problemMedia(report), 0);
    EXPECT_EQ(readAll(lesson.target), "my own film");
    EXPECT_EQ(Export::names(lesson.out).size(), 1);
    ASSERT_TRUE(report.damage);
    EXPECT_EQ(report.damage->block, 2);
    EXPECT_EQ(report.damage->name, "Ball 1.mp4");
    EXPECT_TRUE(lesson.sets.mediaDamaged(*report.damage));

    // One damaged picture stops all of them, and the report says which. The others can be copied alone.
    ASSERT_NO_FATAL_FAILURE(lesson.damage(picture(2), 100));
    const auto pictures = lesson.copyPictures();
    expectFailed(pictures, NativeWriteFailure::MediaDamaged);
    EXPECT_EQ(problemMedia(pictures), 3);
    ASSERT_TRUE(pictures.damage);
    EXPECT_EQ(pictures.damage->name, "c.png");
    EXPECT_EQ(Export::names(lesson.out).size(), 1);
    expectSaved(lesson.copyTo(lesson.out + "/a.png", lesson.request(Pictures), 1));
}

/// "2 c.png (1)" is picture 2, c.png, for the reason Unreadable.
QStringList missingIn(const std::optional<motrack::MediaLoss>& loss)
{
    QStringList result;
    for (const auto& one : loss.value_or(motrack::MediaLoss{}).missing)
        result.append(QString("%1 %2 (%3)").arg(one.reference).arg(one.name).arg(static_cast<int>(one.reason)));
    return result;
}

/// All undamaged pictures can be copied, if the student agrees to exactly the ones that are missing.
TEST(MediaExport, TheOtherPicturesOfADamagedSequenceCanBeCopied)
{
    for (const bool emptyFolder : {false, true})
    {
        SCOPED_TRACE(emptyFolder);
        Export lesson;
        if (emptyFolder)
            QDir(lesson.out).mkdir("Pictures");
        const auto before = Export::names(lesson.out);
        ASSERT_NO_FATAL_FAILURE(lesson.damage(picture(0), 100)); // b.png
        const auto one = lesson.copyPictures();
        expectFailed(one, NativeWriteFailure::MediaDamaged);
        EXPECT_EQ(missingIn(one.possible), QStringList{"0 b.png (2)"});
        ASSERT_TRUE(one.possible);
        EXPECT_EQ(one.possible->copied, 2);

        ASSERT_NO_FATAL_FAILURE(lesson.damage(picture(2), 100)); // c.png
        const QStringList both{"0 b.png (2)", "3 c.png (2)"};
        // The earlier consent is not enough, and the new offer names both.
        for (const bool agreed : {false, true})
        {
            lesson.options.agreed = agreed ? one.possible : std::nullopt;
            const auto report = lesson.copyPictures();
            expectFailed(report, NativeWriteFailure::MediaDamaged);
            EXPECT_FALSE(report.loss);
            EXPECT_EQ(problemMedia(report), 0);
            ASSERT_TRUE(report.possible && report.damage);
            EXPECT_EQ(report.possible->kind, motrack::MediaLoss::Kind::MissingPictures);
            EXPECT_EQ(missingIn(report.possible), both);
            EXPECT_EQ(report.possible->copied, 1);
            EXPECT_FALSE(report.possible->mayBeTemporary());
            EXPECT_EQ(Export::names(lesson.out), before);
            EXPECT_TRUE(Export::names(lesson.sequence).isEmpty());
            lesson.options.agreed = report.possible;
        }
        std::pair<qint64, qint64> last;
        lesson.options.progress = [&](qint64 done, qint64 total)
        {
            EXPECT_GE(done, last.first);
            last = {done, total};
        };
        const auto report = lesson.copyPictures();
        EXPECT_EQ(report.outcome, NativeSaveOutcome::SavedWithLoss);
        EXPECT_TRUE(report.replaced());
        EXPECT_FALSE(report.problem || report.possible);
        EXPECT_EQ(missingIn(report.loss), both);
        EXPECT_EQ(report.loss.value_or(motrack::MediaLoss{}).copied, 1);
        ASSERT_TRUE(report.damage);
        EXPECT_TRUE(lesson.sets.mediaDamaged(*report.damage));
        EXPECT_EQ(last.first, last.second);
        EXPECT_EQ(Export::names(lesson.sequence), QStringList{"a.png"});
        EXPECT_EQ(readAll(lesson.sequence + "/a.png"), picture(1));
        EXPECT_EQ(Export::names(lesson.out), QStringList{"Pictures"});
    }
}

/// The consent for pictures that cannot even be opened, with the same number and the same name, but of another project.
TEST(MediaExport, TheConsentIsNotForAnotherPictureWithTheSameName)
{
    Export lesson;
    const auto request = lesson.request(Pictures);
    const auto with = [&](const std::function<void(motrack::StoredDocumentMedia&)>& change)
    {
        auto result = request;
        auto stored = *request.stored;
        change(stored);
        result.stored = std::make_shared<const motrack::StoredDocumentMedia>(std::move(stored));
        return result;
    };
    const auto missing = [](motrack::StoredDocumentMedia& stored)
    {
        stored.references.front().media.record.missing = true;
    };
    const auto damagedRecord = [](motrack::StoredDocumentMedia& stored)
    {
        stored.references.front().media.record.damage = motrack::MediaDamage::Record;
    };
    const auto first = with(missing);
    const auto second = with(damagedRecord);
    auto otherDocument = second;
    otherDocument.document = QUuid::createUuid();
    const std::vector<std::pair<MediaExportRequest, MediaExportRequest>> cases{
        {first,
         with(
             [&](auto& stored)
             {
                 missing(stored);
                 stored.references.front().media.record.digest[0] = static_cast<char>(~stored.references.front().media.record.digest[0]);
             })},
        {second,
         with(
             [&](auto& stored)
             {
                 damagedRecord(stored);
                 stored.saveId = QUuid::createUuid();
             })},
        {second, otherDocument},
    };
    for (std::size_t i = 0; i < cases.size(); ++i)
    {
        SCOPED_TRACE(i);
        const auto& [asked, other] = cases[i];
        lesson.options.agreed = {};
        const auto offer = lesson.copyPictures(lesson.sequence, asked);
        ASSERT_TRUE(offer.possible);
        lesson.options.agreed = offer.possible;
        const auto refused = lesson.copyPictures(lesson.sequence, other);
        EXPECT_FALSE(refused.replaced());
        EXPECT_TRUE(refused.possible);
        EXPECT_FALSE(QFile::exists(lesson.sequence));
        EXPECT_EQ(lesson.copyPictures(lesson.sequence, asked).outcome, NativeSaveOutcome::SavedWithLoss);
        ASSERT_TRUE(QDir(lesson.sequence).removeRecursively());
    }
}

TEST(MediaExport, WithoutAnyGoodPictureThereIsNoOffer)
{
    Export lesson;
    motrack::MediaLoss all;
    const auto stored = lesson.request(Pictures).stored->references;
    for (const auto& [reference, name] : {std::pair{0, "b.png"}, {1, "a.png"}, {3, "c.png"}})
        all.missing.push_back(
            {.reference = reference, .name = name, .digest = stored.at(static_cast<std::size_t>(reference)).media.record.digest});
    lesson.options.agreed = all;
    expectSaved(lesson.copyPictures(lesson.out + "/All", lesson.request(Pictures))); // Nothing is missing, whatever was agreed.
    for (const int number : {0, 1, 2})
        ASSERT_NO_FATAL_FAILURE(lesson.damage(picture(number), 50));
    const auto report = lesson.copyPictures();
    expectFailed(report, NativeWriteFailure::MediaDamaged);
    EXPECT_FALSE(report.possible || report.loss);
    EXPECT_TRUE(report.damage);
    EXPECT_EQ(Export::names(lesson.out), QStringList{"All"});
}

/// The drive goes away during the copy. That is no damage.
TEST(MediaExport, PicturesThatCannotBeReadNowAreTriedAgainFirst)
{
    Export lesson;
    const auto away = lesson.base + "/away";
    lesson.options.progress = [&](qint64, qint64)
    {
        const motrack::StoredMediaPause pause(lesson.project);
        QFile::rename(lesson.project, away);
    };
    const auto report = lesson.copyPictures();
    expectFailed(report, NativeWriteFailure::MediaUnreadable);
    EXPECT_FALSE(report.damage);
    ASSERT_TRUE(report.possible);
    EXPECT_TRUE(report.possible->mayBeTemporary());
    EXPECT_EQ(missingIn(report.possible), (QStringList{"1 a.png (1)", "3 c.png (1)"}));
    EXPECT_EQ(report.possible->copied, 1);
    EXPECT_TRUE(Export::names(lesson.out).isEmpty());
    ASSERT_TRUE(QFile::rename(away, lesson.project));
    lesson.options.progress = {};
    expectSaved(lesson.copyPictures());
    lesson.expectPictures(lesson.sequence);
}

/// A program for repairs can perhaps still use it. But nobody may take it for a good copy.
TEST(MediaExport, ADamagedMovieCanBeCopiedAsItIs)
{
    Export lesson;
    lesson.options.nameChosen = true;
    writeAll(lesson.target, "my own film");
    ASSERT_NO_FATAL_FAILURE(lesson.damage(movie(), 5));
    ASSERT_NO_FATAL_FAILURE(lesson.damage(movie().sliced(BLOCK), (2 * BLOCK) + 7)); // In the last, short block.
    const auto refused = lesson.copyTo(lesson.target);
    expectFailed(refused, NativeWriteFailure::MediaDamaged);
    ASSERT_TRUE(refused.possible);
    EXPECT_EQ(refused.possible->kind, motrack::MediaLoss::Kind::WrongBytes);
    EXPECT_EQ(refused.possible->damagedBlocks, (std::vector<qint64>{0, 3})); // All of them.
    EXPECT_EQ(readAll(lesson.target), "my own film");

    // The consent holds only for this video and what the offer says. Otherwise, there is a new offer.
    auto less = *refused.possible;
    less.damagedBlocks = {0};
    auto another = *refused.possible;
    another.digest[0] = static_cast<char>(another.digest[0] ^ 1);
    for (const auto& agreed : {less, another})
    {
        lesson.options.agreed = agreed;
        const auto again = lesson.copyTo(lesson.target);
        expectFailed(again, NativeWriteFailure::MediaDamaged);
        EXPECT_FALSE(again.loss);
        ASSERT_TRUE(again.possible);
        EXPECT_EQ(again.possible->damagedBlocks, (std::vector<qint64>{0, 3}));
        EXPECT_EQ(readAll(lesson.target), "my own film");
    }

    lesson.options.agreed = refused.possible;
    const auto report = lesson.copyTo(lesson.target);
    EXPECT_EQ(report.outcome, NativeSaveOutcome::SavedWithLoss);
    EXPECT_TRUE(report.replaced());
    EXPECT_FALSE(report.possible);
    ASSERT_TRUE(report.loss && report.damage);
    EXPECT_EQ(report.loss->kind, motrack::MediaLoss::Kind::WrongBytes);
    EXPECT_EQ(report.loss->damagedBlocks, (std::vector<qint64>{0, 3}));
    EXPECT_EQ(report.damage->block, 0);
    auto expected = movie();
    expected[5] = static_cast<char>(expected[5] ^ 1);
    expected[(3 * BLOCK) + 7] = static_cast<char>(expected[(3 * BLOCK) + 7] ^ 1);
    EXPECT_EQ(readAll(lesson.target), expected);

    // A drive that changes the copy is still noticed.
    lesson.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
    {
        return event.call == Call::SyncFolder ? std::optional(HookedCalls::failure()) : std::nullopt;
    };
    const auto unconfirmed = lesson.copyTo(lesson.out + "/Other.mp4");
    EXPECT_EQ(unconfirmed.outcome, NativeSaveOutcome::SavedNotConfirmed);
    EXPECT_TRUE(unconfirmed.loss);

    // The system says that the replacement failed, but it worked. Then the file is compared with what was written.
    const auto lost = lesson.out + "/Lost answer.mp4";
    lesson.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
    {
        return event.call == Call::Rename || event.call == Call::PlainRename || event.call == Call::Keep
                   ? std::optional(HookedCalls::failure(CallResult::NotSupported))
                   : std::nullopt;
    };
    lesson.calls.likeWindows = true;
    lesson.calls.loseAnswerFor = lost;
    EXPECT_EQ(lesson.copyTo(lost).outcome, NativeSaveOutcome::SavedWithLoss);
    EXPECT_EQ(readAll(lost), expected);
}

/// If the rest cannot be read, nobody knows how much is damaged, so there is only another try.
TEST(MediaExport, AMovieThatCannotBeReadToItsEndHasNoOffer)
{
    Export lesson;
    ASSERT_NO_FATAL_FAILURE(lesson.damage(movie(), BLOCK + 5));
    const auto away = lesson.base + "/away";
    lesson.calls.before = [&](const CallEvent& event)
    {
        if (event.call == Call::Remove && QFile::exists(lesson.project)) // The part that was written goes.
        {
            const motrack::StoredMediaPause pause(lesson.project);
            QFile::rename(lesson.project, away);
        }
    };
    const auto report = lesson.copyTo(lesson.target);
    EXPECT_TRUE(QFile::exists(away));
    expectFailed(report, NativeWriteFailure::MediaUnreadable);
    EXPECT_TRUE(report.damage);
    EXPECT_FALSE(report.possible || report.loss);
}

/// The consent changes nothing for a good movie, and nothing where nobody knows which bytes are the right ones.
TEST(MediaExport, OnlyBlocksAreCopiedAsTheyAre)
{
    const auto agreed = motrack::MediaLoss{.kind = motrack::MediaLoss::Kind::WrongBytes,
                                           .missing = {},
                                           .copied = 0,
                                           .damagedBlocks = {0},
                                           .digest = Export().request(Movie).stored->references.front().media.record.digest};
    {
        Export lesson;
        lesson.options.agreed = agreed;
        expectSaved(lesson.copyTo(lesson.target));
        EXPECT_EQ(readAll(lesson.target), movie());
        // One picture of a sequence has no such offer.
        ASSERT_NO_FATAL_FAILURE(lesson.damage(picture(0), 100));
        const auto report = lesson.copyTo(lesson.out + "/b.png", lesson.request(Pictures), 0);
        expectFailed(report, NativeWriteFailure::MediaDamaged);
        EXPECT_FALSE(report.possible);
    }
    for (const bool record : {false, true})
    {
        SCOPED_TRACE(record);
        Export lesson;
        lesson.options.agreed = agreed;
        const auto bytes = readAll(lesson.project);
        if (record)
        {
            const auto digest = lesson.request(Movie).stored->references.front().media.record.digest.toHex();
            const auto digit = std::ranges::find_if(digest, [](char one) { return one >= '0' && one <= '9'; });
            ASSERT_NE(digit, digest.end());
            ASSERT_NO_FATAL_FAILURE(lesson.damage(digest, digit - digest.begin()));
        }
        else
        {
            const auto header = bytes.lastIndexOf("PK\x03\x04", bytes.indexOf(movie()));
            ASSERT_NO_FATAL_FAILURE(lesson.damage(bytes.sliced(header, 200), 0));
        }
        const auto report = lesson.copyTo(lesson.target);
        expectFailed(report, NativeWriteFailure::MediaDamaged);
        EXPECT_FALSE(report.possible || report.loss);
        EXPECT_TRUE(Export::names(lesson.out).isEmpty());
    }
}

TEST(MediaExport, MediaThatWasLeftOutOrChangedIsNoFile)
{
    Export lesson;
    auto request = lesson.request(Movie);
    auto stored = *request.stored;
    stored.references.front().media.record = motrack::mediaLeftOut(stored.references.front().media.record);
    request.stored = std::make_shared<const motrack::StoredDocumentMedia>(stored);
    expectFailed(lesson.copyTo(lesson.target, request), NativeWriteFailure::MediaUnreadable);
    auto pictures = lesson.request(Pictures);
    stored = *pictures.stored;
    stored.references.back().media.record = motrack::mediaLeftOut(stored.references.back().media.record);
    pictures.stored = std::make_shared<const motrack::StoredDocumentMedia>(stored);
    const auto report = lesson.copyPictures(lesson.sequence, pictures);
    expectFailed(report, NativeWriteFailure::MediaUnreadable);
    EXPECT_EQ(problemMedia(report), 3);
    EXPECT_EQ(lesson.calls.count(Call::CreateFolder), 0); // The good ones are not copied for nothing.
    // Another file has taken the place of the project.
    ASSERT_TRUE(QFile::remove(lesson.project));
    writeAll(lesson.project, "something else");
    expectFailed(lesson.copyTo(lesson.target), NativeWriteFailure::MediaChanged);
    expectFailed(lesson.copyPictures(), NativeWriteFailure::MediaChanged);
    ASSERT_TRUE(QFile::remove(lesson.project));
    expectFailed(lesson.copyTo(lesson.target), NativeWriteFailure::MediaUnreadable);
    EXPECT_TRUE(Export::names(lesson.out).isEmpty());
}

/// A drive that wrote something else, or another program.
TEST(MediaExport, TheWrittenFileIsReadBack)
{
    for (const bool pictures : {false, true})
    {
        SCOPED_TRACE(pictures);
        Export lesson;
        bool broken = false;
        lesson.options.progress = [&](qint64 done, qint64)
        {
            if (broken || done != (pictures ? picture(0).size() : movie().size()))
                return;
            auto path = lesson.out + '/';
            for (const auto& name : Export::names(lesson.out))
                if (name.size() == 26)
                    path += name + (pictures ? "/b.png" : "");
            QFile file(path);
            // On Windows, nobody else can open it.
            if (file.open(QIODevice::ReadWrite | QIODevice::Unbuffered) && file.seek(4000))
                broken = file.putChar('\0') && file.putChar('\0');
        };
        const auto report = pictures ? lesson.copyPictures() : lesson.copyTo(lesson.target);
        if (!broken)
            continue;
        expectFailed(report, NativeWriteFailure::CheckFailed);
        EXPECT_TRUE(Export::names(lesson.out).isEmpty());
    }
}

TEST(MediaExport, AFullDriveLeavesNothing)
{
    Export lesson;
    lesson.options.nameChosen = true;
    writeAll(lesson.target, "my own film");
    // It is asked first, so that nobody waits for nothing.
    int written = 0;
    lesson.options.progress = [&written](qint64, qint64)
    {
        ++written;
    };
    lesson.space.free = movie().size() - 1;
    expectFailed(lesson.copyTo(lesson.target), NativeWriteFailure::NoSpace);
    const auto all = picture(0).size() + picture(1).size() + picture(2).size();
    lesson.space.free = all - 1;
    expectFailed(lesson.copyPictures(), NativeWriteFailure::NoSpace);
    lesson.space = {.free = {}, .largestFile = movie().size() - 1};
    expectFailed(lesson.copyTo(lesson.target), NativeWriteFailure::TooLarge);
    lesson.space.largestFile = picture(1).size() - 1;
    expectFailed(lesson.copyPictures(), NativeWriteFailure::TooLarge);
    EXPECT_EQ(written, 0);
    lesson.space = {.free = all, .largestFile = picture(1).size()};
    expectSaved(lesson.copyPictures());
    ASSERT_TRUE(QDir(lesson.sequence).removeRecursively());
    // The answer can be wrong, or somebody else uses the space.
    lesson.space = {};
    lesson.calls.spaceInFile = BLOCK + 2;
    expectFailed(lesson.copyTo(lesson.target), NativeWriteFailure::NoSpace);
    expectFailed(lesson.copyPictures(), NativeWriteFailure::NoSpace);
    EXPECT_EQ(Export::names(lesson.out), QStringList{"Ball 1.mp4"});
    EXPECT_EQ(readAll(lesson.target), "my own film");
    EXPECT_GT(motrack::detail::driveSpace(lesson.out).free.value_or(0), 0);
}

TEST(MediaExport, ACancelledCopyLeavesNothing)
{
    for (const bool pictures : {false, true})
    {
        SCOPED_TRACE(pictures);
        Export lesson;
        const auto request = lesson.request(pictures ? Pictures : Movie);
        const auto copy = [&]
        {
            return pictures ? lesson.copyPictures(lesson.sequence, request) : lesson.copyTo(lesson.target, request);
        };
        for (const bool atTheEnd : {false, true})
        {
            request.cancelled->store(false);
            lesson.options.progress = [&](qint64 done, qint64 total)
            {
                if (!atTheEnd || done == total)
                    request.cancelled->store(true);
            };
            const auto report = copy();
            EXPECT_EQ(report.outcome, NativeSaveOutcome::Cancelled);
            EXPECT_FALSE(report.problem);
            EXPECT_TRUE(Export::names(lesson.out).isEmpty());
        }
        EXPECT_EQ(copy().outcome, NativeSaveOutcome::Cancelled); // Before it began.
        // An error of the caller is passed on, and nothing is left either.
        request.cancelled->store(false);
        lesson.options.progress = [](qint64, qint64)
        {
            throw std::runtime_error("window");
        };
        EXPECT_THROW(std::ignore = copy(), std::runtime_error);
        EXPECT_TRUE(Export::names(lesson.out).isEmpty());
    }
}

// ---- A save of the project during the copy

TEST(MediaExport, TheProjectCanBeSavedMeanwhile)
{
    for (const bool blocked : {false, true})
    {
        SCOPED_TRACE(blocked);
        Export lesson;
        // Beside the project and with its name: the likely place.
        const auto target = lesson.base + "/Ball.mp4";
        HookedCalls saveCalls;
        if (blocked)
            saveCalls.answer = [&, tries = 0](const CallEvent& event) mutable -> std::optional<CallAnswer>
            {
                return event.call == Call::Rename && event.path == lesson.project && ++tries == 1
                           ? std::optional(HookedCalls::failure(CallResult::Blocked))
                           : std::nullopt;
            };
        int saves = 0;
        lesson.options.progress = [&](qint64, qint64)
        {
            if (++saves > 2)
                return;
            const auto request = lesson.sets.beginSave(lesson.opened.set, {});
            ASSERT_TRUE(request);
            const auto report = motrack::detail::writeNativeSet(*request, lesson.project, {}, saveCalls);
            EXPECT_EQ(report.outcome, NativeSaveOutcome::Saved) << (report.problem ? report.problem->message : "");
            EXPECT_EQ(lesson.sets.completeSave(*request, lesson.project, report), motrack::SaveOutcome::Saved);
        };
        expectSaved(lesson.copyTo(target));
        EXPECT_GE(saves, 4);
        EXPECT_EQ(readAll(target), movie());
    }
}

/// The names that could share a lock: a folder with the project's name, and a project with the whole name of the movie.
TEST(MediaExport, ACopyNeverBlocksAProjectButAnotherCopyToTheSamePlace)
{
    for (const auto& [pictures, name, other] : {std::tuple(true, "Throw", "Throw.motrack"),
                                                std::tuple(true, "Throw.zip", "Throw.motrack"),
                                                std::tuple(false, "clip.mp4", "clip.mp4.motrack"),
                                                std::tuple(false, "clip.mp4", "clip.trk"),
                                                std::tuple(false, "clip.mp4", "clip.mp4~media.motrack")})
    {
        SCOPED_TRACE(name);
        SCOPED_TRACE(other);
        Export lesson;
        const auto path = lesson.out + '/' + name;
        const auto request = lesson.request(pictures ? Pictures : Movie);
        int asked = 0;
        lesson.options.progress = [&](qint64, qint64)
        {
            if (++asked > 1)
                return;
            EXPECT_NO_THROW(motrack::withSaveDestinationLock(lesson.out + '/' + other, nullptr, [](const QString&) {}));
            const auto second = pictures ? motrack::exportPictures(request, path) : motrack::exportMedia(request, 0, path);
            expectRefused(second, NativeSaveRefusal::Busy);
        };
        expectSaved(pictures ? lesson.copyPictures(path, request) : lesson.copyTo(path, request));
        EXPECT_GT(asked, 1);
        EXPECT_EQ(Export::names(lesson.out), QStringList{name});
    }
    // Other versions of MoTrack use these.
    const QTemporaryDir folder;
    const auto base = QFileInfo(folder.path()).canonicalFilePath();
    for (const auto* const name : {"/Throw.motrack", "/Throw.trk", "/Throw.TRZ"})
        EXPECT_EQ(motrack::saveDestinationLockPath(base + name), base + "/Throw~");
}

/// Only the windows know the files of each other.
TEST(MediaExport, FilesThatTheRequestNamesAreNeverReplaced)
{
    Export lesson;
    lesson.options.nameChosen = true;
    auto request = lesson.request(Movie);
    const auto other = lesson.out + "/Other window.mp4";
    const auto missing = lesson.out + "/Missing.mp4";
    writeAll(other, "film");
    request.pathsInUse = {other, missing, lesson.out + "/Pictures/a.png", lesson.base + "/no folder/film.mp4"};
    for (const auto& path : {other, missing, lesson.out + "/./Missing.mp4"})
    {
        const auto report = lesson.copyTo(path, request);
        expectRefused(report, NativeSaveRefusal::SessionFile);
        EXPECT_TRUE(report.problem);
    }
    EXPECT_EQ(readAll(other), "film");
    auto pictures = lesson.request(Pictures);
    pictures.pathsInUse = request.pathsInUse;
    expectRefused(lesson.copyPictures(lesson.sequence, pictures), NativeSaveRefusal::SessionFile);
    EXPECT_EQ(Export::names(lesson.out), QStringList{"Other window.mp4"});
    expectSaved(lesson.copyTo(lesson.target, request));

    // Nor the file of a save that has not been completed.
    const auto saving = lesson.out + "/Saving.mp4";
    motrack::SaveClaim claim(lesson.session.files(), QUuid::createUuid());
    claim.take(saving);
    expectRefused(lesson.copyTo(saving), NativeSaveRefusal::SessionFile);
    claim.release();
    expectSaved(lesson.copyTo(saving));
}

/// The student's own file or folder has the name that the lock needs.
TEST(MediaExport, SomethingInPlaceOfTheLockIsNamed)
{
    for (const bool folder : {false, true})
    {
        SCOPED_TRACE(folder);
        Export lesson;
        const auto lock = lesson.out + "/Ball 1.mp4~media";
        folder ? static_cast<void>(QDir().mkdir(lock)) : writeAll(lock, "my notes");
        const auto report = lesson.copyTo(lesson.target);
        EXPECT_EQ(report.outcome, NativeSaveOutcome::Failed);
        EXPECT_FALSE(report.refusal);
        ASSERT_TRUE(report.problem);
        EXPECT_NE(report.problem->message.find("\"Ball 1.mp4~media\" is in the way"), std::string::npos) << report.problem->message;
        EXPECT_EQ(Export::names(lesson.out), QStringList{"Ball 1.mp4~media"});
        if (!folder)
            EXPECT_EQ(readAll(lock), "my notes");
    }
}

/// A save can need the project file closed for a moment.
TEST(MediaExport, AWaitingCopyCanBeCancelled)
{
    Export lesson;
    const auto request = lesson.request(Movie);
    std::optional<motrack::StoredMediaPause> pause;
    // std::thread and a guard, as Apple's libc++ has no std::jthread. Also if nobody waits, the thread must end.
    std::thread window;
    std::atomic_bool over{false};
    const QScopeGuard end(
        [&]
        {
            over = true;
            if (window.joinable())
                window.join();
        });
    lesson.options.progress = [&](qint64, qint64)
    {
        if (window.joinable())
            return;
        pause.emplace(lesson.project);
        window = std::thread(
            [&]
            {
                while (!over && motrack::detail::waitingForStoredMedia() == 0)
                    std::this_thread::yield();
                request.cancelled->store(true);
            });
    };
    EXPECT_EQ(lesson.copyTo(lesson.target, request).outcome, NativeSaveOutcome::Cancelled);
    EXPECT_TRUE(Export::names(lesson.out).isEmpty());
}

/// Where nobody can say which file is in the place, its content is compared.
TEST(MediaExport, TheFinishedFileIsChecked)
{
    for (const auto way : {Call::Rename, Call::ByName})
        for (const bool changed : {false, true})
        {
            SCOPED_TRACE(changed);
            SCOPED_TRACE(static_cast<int>(way));
            Export lesson;
            lesson.calls.likeWindows = way == Call::ByName;
            lesson.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
            {
                const bool missing =
                    way == Call::ByName && (event.call == Call::Rename || event.call == Call::PlainRename || event.call == Call::Keep);
                return missing ? std::optional(HookedCalls::failure(CallResult::NotSupported)) : std::nullopt;
            };
            // As soon as the new file has its name and is closed. Before that, nobody can write to it on Windows.
            bool written = false;
            const auto change = [&]
            {
                if (!changed || written || !QFile::exists(lesson.target))
                    return;
                auto other = movie();
                other[10] = static_cast<char>(other[10] ^ 1);
                QFile file(lesson.target);
                written = file.open(QIODevice::WriteOnly) && file.write(other) == other.size();
            };
            lesson.calls.spaceInFile = 2 * movie().size();
            lesson.calls.closed = [&](const QString&)
            {
                change();
            };
            lesson.calls.after = [&](const CallEvent& event)
            {
                if (way == Call::ByName && event.call == way)
                    change();
            };
            const auto report = [&]
            {
                const HiddenFileIdentities hidden(way == Call::Rename);
                return lesson.copyTo(lesson.target);
            }();
            EXPECT_EQ(written, changed);
            EXPECT_EQ(report.outcome, changed ? NativeSaveOutcome::SavedNotAsExpected : NativeSaveOutcome::Saved);
            EXPECT_TRUE(report.replaced());
            EXPECT_EQ(report.problem.has_value(), changed);
        }
}

// ---- Pictures

TEST(MediaExport, APictureSequenceGetsAFolderOfItsOwn)
{
    Export lesson;
    std::vector<std::pair<qint64, qint64>> told;
    lesson.options.progress = [&](qint64 done, qint64 total)
    {
        told.emplace_back(done, total);
        EXPECT_FALSE(QFile::exists(lesson.sequence)); // All or nothing.
    };
    const auto report = lesson.copyPictures();
    expectSaved(report);
    EXPECT_EQ(report.path, lesson.sequence);
    lesson.expectPictures(lesson.sequence);
    EXPECT_EQ(Export::names(lesson.out), QStringList{"Pictures"});
    const auto all = picture(0).size() + picture(1).size() + picture(2).size();
    EXPECT_EQ(told.back(), std::pair(2 * all, 2 * all));
}

/// Another program changes a picture after it was closed, or the drive loses the answer of the rename as well.
TEST(MediaExport, TheFinishedPicturesAreChecked)
{
    for (const bool emptyFolder : {false, true})
        for (const bool late : {false, true})
            for (const bool lostAnswer : {false, true})
            {
                SCOPED_TRACE(testing::Message() << emptyFolder << late << lostAnswer);
                Export lesson;
                if (emptyFolder)
                    QDir(lesson.out).mkdir("Pictures");
                const auto naming = emptyFolder ? Call::FillFolder : Call::RenameFolder;
                int names = 0;
                const auto temporary = [&]
                {
                    const auto parent = emptyFolder ? lesson.sequence : lesson.out;
                    for (const auto& name : Export::names(parent))
                        if (name.size() == 26)
                            return parent + '/' + name;
                    return QString();
                };
                const auto change = [](const QString& path)
                {
                    auto other = picture(0); // Of the same size.
                    other[7] = static_cast<char>(other[7] ^ 1);
                    writeAll(path, other);
                };
                // The first picture is "b.png".
                lesson.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
                {
                    if (event.call != naming || ++names > 1)
                        return std::nullopt;
                    const auto from = emptyFolder ? temporary() + "/b.png" : temporary();
                    if (!late)
                        change(emptyFolder ? from : from + "/b.png");
                    if (!late && !lostAnswer)
                        return std::nullopt;
                    EXPECT_TRUE(QDir().rename(from, event.path));
                    if (late)
                        change(lesson.sequence + "/b.png");
                    return lostAnswer ? HookedCalls::failure() : CallAnswer{};
                };
                const auto report = lesson.copyPictures();
                EXPECT_EQ(report.outcome, NativeSaveOutcome::SavedNotAsExpected);
                EXPECT_TRUE(report.replaced());
                ASSERT_TRUE(report.problem);
                EXPECT_EQ(report.problem->step, NativeSaveStep::Check);
                EXPECT_TRUE(report.problem->message.contains("b.png")) << report.problem->message;
                EXPECT_EQ(Export::names(lesson.sequence), (QStringList{"a.png", "b.png", "c.png"})); // Nothing is deleted.
                EXPECT_EQ(readAll(lesson.sequence + "/a.png"), picture(1));
                EXPECT_EQ(Export::names(lesson.out), QStringList{"Pictures"});
            }
}

/// A file dialog creates an empty folder. It stays the same one, with its rights, so nobody else can see the pictures.
TEST(MediaExport, AnEmptyFolderIsFilledAndNotReplaced)
{
    Export lesson;
    const auto folder = lesson.out + "/Empty";
    QDir(lesson.out).mkdir("Empty");
    constexpr auto PRIVATELY = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
    ASSERT_TRUE(QFile::setPermissions(folder, PRIVATELY));
    const auto rights = QFileInfo(folder).permissions();
    const auto identity = motrack::localFileIdentity(folder);
    lesson.options.progress = [&](qint64, qint64)
    {
        EXPECT_EQ(Export::names(folder).size(), 1);     // Only the temporary folder: no picture has its name before all are complete.
        EXPECT_EQ(Export::names(lesson.out).size(), 2); // And the lock. Nobody can look at the pictures beside the folder.
    };
    writeAll(lesson.base + "/damaged", "damaged project");
    const auto original = motrack::protectOriginal(lesson.base + "/damaged"); // A folder is never taken for it.
    expectSaved(lesson.copyPictures(folder, lesson.request(Pictures)));
    lesson.expectPictures(folder);
    EXPECT_EQ(QFileInfo(folder).permissions(), rights);
    EXPECT_EQ(motrack::localFileIdentity(folder), identity);
    EXPECT_EQ(Export::names(lesson.out), QStringList{"Empty"});
}

/// Between the first look and the last picture.
TEST(MediaExport, FilesThatAppearInAnEmptyFolderStay)
{
    for (const bool late : {false, true})
    {
        SCOPED_TRACE(late);
        Export lesson;
        QDir(lesson.out).mkdir("Pictures");
        const auto mine = lesson.sequence + "/a.png"; // The second picture.
        lesson.options.progress = [&](qint64 done, qint64 total)
        {
            if (!late && done == total)
                writeAll(mine, "mine");
        };
        lesson.calls.after = [&](const CallEvent& event)
        {
            if (late && event.call == Call::FillFolder && !QFile::exists(mine))
                writeAll(mine, "mine");
        };
        expectRefused(lesson.copyPictures(), NativeSaveRefusal::Exists);
        EXPECT_EQ(lesson.calls.count(Call::FillFolder), late ? 3 : 0); // The last one takes the first picture back.
        EXPECT_EQ(Export::names(lesson.sequence), QStringList{"a.png"});
        EXPECT_EQ(readAll(mine), "mine");
    }
}

/// The first picture has its name already when the second one cannot get its own. Meanwhile, the student works with the first one.
TEST(MediaExport, TheRollbackNeverDeletesAFileOfTheStudent)
{
    enum Case : std::uint8_t
    {
        Overwritten, ///< The same file with other bytes.
        Replaced,
        WithoutIdentity, ///< The drive gives no stamps.
        JustBefore,      ///< After the last look at it.
        NameTaken        ///< And then somebody uses its name again.
    };
    for (const auto what : {Overwritten, Replaced, WithoutIdentity, JustBefore, NameTaken})
    {
        SCOPED_TRACE(static_cast<int>(what));
        Export lesson;
        QDir(lesson.out).mkdir("Pictures");
        const auto mine = lesson.sequence + "/b.png"; // The first picture.
        const auto change = [&]
        {
            if (what == Replaced || what == WithoutIdentity)
                EXPECT_TRUE(QFile::remove(mine));
            QFile file(mine);
            EXPECT_TRUE(file.open(QIODevice::ReadWrite));
            EXPECT_EQ(file.write("mine"), 4);
        };
        int moves = 0;
        lesson.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
        {
            if (event.call != Call::FillFolder)
                return std::nullopt;
            ++moves;
            const bool early = what == Overwritten || what == Replaced || what == WithoutIdentity;
            if (moves == (early ? 2 : 3))
                change();
            if (moves == 4 && what == NameTaken)
                writeAll(mine, "another one");
            return moves == 2 ? std::optional(HookedCalls::failure()) : std::nullopt;
        };
        const auto report = [&]
        {
            const HiddenFileIdentities hidden(what == WithoutIdentity);
            return lesson.copyPictures();
        }();
        EXPECT_EQ(report.outcome, NativeSaveOutcome::Failed);
        if (what == NameTaken)
        {
            EXPECT_EQ(readAll(mine), "another one");
            ASSERT_FALSE(report.temporaryFile.isEmpty());
            EXPECT_EQ(Export::names(report.temporaryFile), QStringList{"b.png"});
            EXPECT_TRUE(readAll(report.temporaryFile + "/b.png").startsWith("mine"));
            continue;
        }
        EXPECT_TRUE(readAll(mine).startsWith("mine"));
        EXPECT_EQ(Export::names(lesson.sequence), QStringList{"b.png"});
        EXPECT_EQ(report.uncertainFiles, QStringList{mine});
        EXPECT_TRUE(report.temporaryFile.isEmpty());
    }
}

/// For example, FAT can give a file another identity. Here its date changes.
TEST(MediaExport, ThePicturesThatStayAfterAFailureAreReported)
{
    Export lesson;
    QDir(lesson.out).mkdir("Pictures");
    int moves = 0;
    lesson.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
    {
        if (event.call != Call::FillFolder || ++moves != 3)
            return std::nullopt;
        for (const auto* const name : {"/a.png", "/b.png"})
        {
            QFile file(lesson.sequence + name);
            EXPECT_TRUE(file.open(QIODevice::ReadWrite));
            EXPECT_TRUE(file.setFileTime(QDateTime::currentDateTime().addDays(-1), QFileDevice::FileModificationTime));
        }
        return HookedCalls::failure();
    };
    const auto report = lesson.copyPictures();
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Failed);
    auto left = report.uncertainFiles;
    left.sort();
    EXPECT_EQ(left, (QStringList{lesson.sequence + "/a.png", lesson.sequence + "/b.png"}));
    EXPECT_EQ(Export::names(lesson.sequence), (QStringList{"a.png", "b.png"}));
}

/// Somebody creates the folder while the pictures are copied.
TEST(MediaExport, AnEmptyFolderThatAppearsStays)
{
    Export lesson;
    std::optional<QString> identity;
    lesson.options.progress = [&](qint64 done, qint64 total)
    {
        if (done != total)
            return;
        QDir(lesson.out).mkdir("Pictures");
        identity = motrack::localFileIdentity(lesson.sequence);
    };
    expectRefused(lesson.copyPictures(), NativeSaveRefusal::Exists);
    EXPECT_EQ(Export::names(lesson.out), QStringList{"Pictures"});
    EXPECT_TRUE(Export::names(lesson.sequence).isEmpty());
    EXPECT_EQ(motrack::localFileIdentity(lesson.sequence), identity);
}

TEST(MediaExport, PicturesNeverGoIntoAFolderWithOtherFiles)
{
    Export lesson;
    lesson.options.nameChosen = true; // This does not help here: nobody has asked for each picture.
    lesson.options.progress = [](qint64, qint64)
    {
        ADD_FAILURE() << "Nothing should be copied for nothing.";
    };
    QDir(lesson.out).mkdir("Pictures");
    writeAll(lesson.sequence + "/a.png", "my own picture");
    expectRefused(lesson.copyPictures(), NativeSaveRefusal::Exists);
    EXPECT_EQ(Export::names(lesson.sequence), QStringList{"a.png"});
    EXPECT_EQ(readAll(lesson.sequence + "/a.png"), "my own picture");
    writeAll(lesson.out + "/file", "x");
    expectRefused(lesson.copyPictures(lesson.out + "/file", lesson.request(Pictures)), NativeSaveRefusal::Exists);
    // Something appears there during the copy.
    for (const bool folder : {true, false})
    {
        SCOPED_TRACE(folder);
        const auto path = lesson.out + (folder ? "/new folder" : "/new file");
        lesson.options.progress = [&](qint64 done, qint64 total)
        {
            if (done != total)
                return;
            if (folder)
                QDir().mkdir(path);
            writeAll(folder ? path + "/mine" : path, "mine");
        };
        expectRefused(lesson.copyPictures(path, lesson.request(Pictures)), NativeSaveRefusal::Exists);
        EXPECT_EQ(readAll(folder ? path + "/mine" : path), "mine");
    }
    EXPECT_EQ(Export::names(lesson.out), (QStringList{"Pictures", "file", "new file", "new folder"}));
}

TEST(MediaExport, EveryFailedCallLeavesNoPictures)
{
    Export lesson;
    const auto request = lesson.request(Pictures);
    const auto counted = [&]
    {
        lesson.calls.log.clear();
        std::ignore = lesson.copyPictures(lesson.out + "/counted", request);
        return static_cast<int>(lesson.calls.log.size());
    }();
    ASSERT_GT(counted, 10);
    for (int number = 1; number <= counted; ++number)
    {
        SCOPED_TRACE(number);
        lesson.calls.log.clear();
        lesson.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
        {
            return std::cmp_equal(lesson.calls.log.size(), number) ? std::optional(HookedCalls::failure()) : std::nullopt;
        };
        const auto path = lesson.out + "/try";
        const auto report = lesson.copyPictures(path, request);
        lesson.calls.answer = {};
        EXPECT_EQ(QFile::exists(path), report.replaced());
        if (report.replaced())
        {
            lesson.expectPictures(path);
            ASSERT_TRUE(QDir(path).removeRecursively());
        }
        else
        {
            EXPECT_TRUE(report.problem);
        }
        for (const auto& name : Export::names(lesson.out))
            if (name != "counted")
            {
                const auto left = lesson.out + '/' + name;
                EXPECT_TRUE(left == report.temporaryFile || left == report.leftoverRecord) << name.toStdString();
                EXPECT_TRUE(QFileInfo(left).isDir() ? QDir(left).removeRecursively() : QFile::remove(left));
            }
    }
}

TEST(MediaExport, EveryFailedCallLeavesAnEmptyFolderAsItWas)
{
    Export lesson;
    const auto request = lesson.request(Pictures);
    const auto& path = lesson.sequence;
    QDir(lesson.out).mkdir("Pictures");
    const auto identity = motrack::localFileIdentity(path);
    expectSaved(lesson.copyPictures(path, request));
    const auto counted = static_cast<int>(lesson.calls.log.size());
    ASSERT_GT(counted, 10);
    int refused = 0;
    for (int number = 1; number <= counted; ++number)
    {
        SCOPED_TRACE(number);
        for (const auto& name : Export::names(path))
            ASSERT_TRUE(QFile::remove(path + '/' + name) || QDir(path).rmdir(name));
        lesson.calls.log.clear();
        lesson.calls.answer = [&](const CallEvent&) -> std::optional<CallAnswer>
        {
            return std::cmp_equal(lesson.calls.log.size(), number) ? std::optional(HookedCalls::failure()) : std::nullopt;
        };
        const auto report = lesson.copyPictures(path, request);
        EXPECT_EQ(motrack::localFileIdentity(path), identity);
        auto names = Export::names(path);
        if (!report.temporaryFile.isEmpty())
            EXPECT_TRUE(names.removeOne(QFileInfo(report.temporaryFile).fileName()));
        EXPECT_EQ(names, report.replaced() ? (QStringList{"a.png", "b.png", "c.png"}) : QStringList());
        EXPECT_TRUE(report.replaced() || report.problem);
        refused += report.replaced() ? 0 : 1;
    }
    EXPECT_GT(refused, 5);
}

TEST(MediaExport, AVirusScannerDelaysTheFolder)
{
    Export lesson;
    int blocked = 3;
    lesson.calls.answer = [&blocked](const CallEvent& event) -> std::optional<CallAnswer>
    {
        return event.call == Call::RenameFolder && blocked-- > 0 ? std::optional(HookedCalls::failure(CallResult::Blocked)) : std::nullopt;
    };
    expectSaved(lesson.copyPictures());
    EXPECT_EQ(lesson.calls.pauses, 3);
    lesson.expectPictures(lesson.sequence);
    blocked = 1000;
    const auto report = lesson.copyPictures(lesson.out + "/other", lesson.request(Pictures));
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Failed);
    EXPECT_EQ(Export::names(lesson.out), QStringList{"Pictures"});
}

/// After a crash, the record names what is left. Another copy to the same place says so, and deletes nothing.
TEST(MediaExport, ACrashLeavesARecord)
{
    for (const bool pictures : {false, true})
    {
        SCOPED_TRACE(pictures);
        Export lesson;
        const auto path = pictures ? lesson.sequence : lesson.target;
        const auto recordPath = motrack::detail::leftoverRecordPath(path);
        QString temporary;
        QByteArray record;
        lesson.options.progress = [&](qint64 done, qint64 total)
        {
            if (done != total)
                return;
            const auto found = motrack::detail::readLeftoverRecord(motrack::detail::systemReplacementCalls(), path);
            ASSERT_TRUE(found);
            ASSERT_EQ(found->files.size(), 1U);
            temporary = lesson.out + '/' + found->files.front().name;
            EXPECT_TRUE(QFile::exists(temporary));
            record = readAll(recordPath);
        };
        expectSaved(pictures ? lesson.copyPictures() : lesson.copyTo(path));
        ASSERT_FALSE(temporary.isEmpty());
        EXPECT_FALSE(QFile::exists(temporary));
        // As if it had crashed there.
        ASSERT_TRUE(pictures ? QDir(path).removeRecursively() : QFile::remove(path));
        writeAll(recordPath, record);
        if (pictures)
            QDir().mkdir(temporary);
        else
            writeAll(temporary, "half a movie");
        lesson.options.progress = {};
        const auto report = pictures ? lesson.copyPictures() : lesson.copyTo(path);
        EXPECT_EQ(report.outcome, NativeSaveOutcome::Saved);
        EXPECT_EQ(report.leftoverRecord, recordPath);
        EXPECT_TRUE(QFile::exists(temporary));
        const auto leftovers = motrack::findLeftovers(path);
        ASSERT_EQ(leftovers.files.size(), 1U);
        EXPECT_EQ(leftovers.files.front().state, motrack::LeftoverState::Uncertain);
    }
}

// ---- The replacement, for any content

/// A copy does not run on the worker for saves, so both must take the two locks in the same order.
TEST(MediaExport, TheLockOfTheSessionComesBeforeThePermit)
{
    for (const bool folder : {false, true})
    {
        SCOPED_TRACE(folder);
        Export lesson;
        static std::function<void()> beforePermit;
        bool isHeld = false;
        std::vector<std::future<void>> opening; // Each one waits until nobody has the lock of the session.
        beforePermit = [&]
        {
            opening.push_back(
                std::async(std::launch::async,
                           [&] { const motrack::OpeningFile file(lesson.session.files(), lesson.linked + "/linked-images.trk"); }));
            isHeld = opening.back().wait_for(std::chrono::milliseconds(300)) != std::future_status::ready;
        };
        {
            const ObservedProtection observed(
                [](motrack::detail::ProtectionStep step, const QString&)
                {
                    if (step == motrack::detail::ProtectionStep::Checking)
                        beforePermit();
                });
            expectSaved(folder ? lesson.copyPictures() : lesson.copyTo(lesson.target));
        }
        beforePermit = {};
        EXPECT_TRUE(isHeld); // At the last one, directly before the replacement.
    }
}

/// The windows save with the lock of the session from the start (#545). Meanwhile, others wait for each of the two locks alone.
TEST(MediaExport, ACopyAndASaveNeverWaitForEachOther)
{
    Export lesson;
    const auto linked = lesson.linked + "/linked-images.trk";
    auto incoming = std::make_unique<motrack::DocumentSession>();
    incoming->replace(
        motrack::importTrackerDocument(linked), linked, motrack::DocumentSourceKind::Project, motrack::readSourceTarget(linked, linked));
    const auto own = lesson.session.addDocument(incoming, linked).documents.front();
    const auto save = lesson.session.beginSave(own);
    ASSERT_TRUE(save);
    const auto request = lesson.request(Movie);
    const auto& files = lesson.session.files();
    writeAll(lesson.base + "/damaged", "damaged");
    std::atomic_int running{2};
    const auto untilDone = [&](const std::function<void()>& step)
    {
        return std::async(std::launch::async,
                          [&running, step]
                          {
                              while (running > 0)
                                  step();
                          });
    };
    auto opening = untilDone([&] { const motrack::OpeningFile file(files, linked); });
    auto protecting = untilDone([&] { std::ignore = motrack::protectOriginal(lesson.base + "/damaged"); });
    auto saving = std::async(std::launch::async,
                             [&]
                             {
                                 const QScopeGuard end([&] { --running; });
                                 int saved = 0;
                                 for (int round = 0; round < 15; ++round)
                                 {
                                     const auto replacing = files->replacing();
                                     saved +=
                                         motrack::writeWorkspaceNative(*save, lesson.base + QString("/Own %1.motrack").arg(round)).saved;
                                 }
                                 return saved;
                             });
    {
        const QScopeGuard end([&] { --running; });
        for (int round = 0; round < 15; ++round)
            expectSaved(lesson.copyTo(lesson.out + QString("/Ball %1.mp4").arg(round), request));
    }
    EXPECT_EQ(saving.get(), 15);
    opening.get();
    protecting.get();
}

/// Long content, as the one of a movie. Each time that it is compared, another project of this process protects its file.
class SlowContent final : public motrack::detail::ReplacementContent
{
  public:
    explicit SlowContent(QString other) : m_Other(std::move(other))
    {}
    mutable int compared = 0;
    mutable int blocked = 0;
    mutable std::function<void()> comparing;
    bool seesCancel = true;

    [[nodiscard]] std::string what() const override
    {
        return "file";
    }
    [[nodiscard]] bool canBeCalled(const QString&) const override
    {
        return true;
    }
    void write(QFile& output, const Writing&, const std::atomic_bool*) override
    {
        output.write("new");
    }
    [[nodiscard]] bool isIn(const QString& path, const std::atomic_bool* cancelled) const override
    {
        ++compared;
        if (comparing)
            comparing();
        // It waits as long as somebody has a permit. Then this would wait for itself, so it goes on after a while.
        m_Protecting.push_back(std::async(std::launch::async, [this] { std::ignore = motrack::protectOriginal(m_Other); }));
        if (m_Protecting.back().wait_for(std::chrono::seconds(2)) != std::future_status::ready)
            ++blocked;
        return readAll(path) == "new" && (!seesCancel || cancelled == nullptr || !cancelled->load());
    }
    [[nodiscard]] bool isWholeIn(const QString&) const override
    {
        return true;
    }

  private:
    QString m_Other;
    mutable std::vector<std::future<void>> m_Protecting;
};

struct Replacing
{
    QTemporaryDir folder;
    QString base = QFileInfo(folder.path()).canonicalFilePath();
    QString target = base + "/film.mp4";
    QString other = base + "/damaged.motrack";
    HookedCalls calls;
    std::atomic_bool cancelled{false};

    Replacing()
    {
        writeAll(other, "damaged project");
        calls.likeWindows = true;
    }
    /// Only `ByName` works, and its first try says that something is in the way.
    void onlyByName(bool twice)
    {
        calls.answer = [this, twice, tries = 0](const CallEvent& event) mutable -> std::optional<CallAnswer>
        {
            if (event.call == Call::Rename || event.call == Call::PlainRename || event.call == Call::Keep)
                return HookedCalls::failure(CallResult::NotSupported);
            return twice && event.call == Call::ByName && event.path == target && ++tries == 1
                       ? std::optional(HookedCalls::failure(CallResult::Exists))
                       : std::nullopt;
        };
    }
    NativeSaveReport run(SlowContent& content)
    {
        motrack::NativeSaveOptions options;
        options.sessionHasChanges = []
        {
            return true;
        };
        return motrack::detail::replaceFile(content, target, options, calls, &cancelled);
    }
};

TEST(MediaExport, LongContentIsComparedWithoutThePermit)
{
    enum Case : std::uint8_t
    {
        AnotherTry,
        LostAnswer,
        BothNames
    };
    for (const auto what : {AnotherTry, LostAnswer, BothNames})
    {
        SCOPED_TRACE(static_cast<int>(what));
        Replacing replacing;
        ASSERT_TRUE(motrack::localFileStamp(replacing.other)) << "Without stamps, the content is compared under the permit too.";
        replacing.onlyByName(what == AnotherTry);
        if (what == LostAnswer)
            replacing.calls.loseAnswerFor = replacing.target;
        QString copy;
        if (what == BothNames)
            replacing.calls.answer = [&, only = replacing.calls.answer](const CallEvent& event) -> std::optional<CallAnswer>
            {
                if (event.call != Call::ByName || event.path != replacing.target)
                    return only(event);
                for (const auto& name : Export::names(replacing.base))
                    if (name.size() == 26)
                        copy = replacing.base + '/' + name;
                QFile::copy(copy, replacing.target); // Both names are there after a rename that says "done".
                return CallAnswer{};
            };
        SlowContent content(replacing.other);
        const auto report = replacing.run(content);
        EXPECT_TRUE(report.replaced());
        EXPECT_EQ(report.outcome, what == BothNames ? NativeSaveOutcome::SavedNotAsExpected : NativeSaveOutcome::Saved);
        EXPECT_EQ(report.temporaryFile, copy);
        EXPECT_EQ(report.temporaryComplete, what == BothNames);
        EXPECT_FALSE(report.temporaryUnchecked);
        EXPECT_EQ(readAll(replacing.target), "new");
        EXPECT_EQ(content.compared, 2);
        EXPECT_EQ(content.blocked, 0);
    }
}

/// After the comparison, only the stamp says that it is still the same file.
TEST(MediaExport, AClosedFileThatChangesIsNotUsed)
{
    Replacing replacing;
    replacing.onlyByName(true);
    SlowContent content(replacing.other);
    static std::function<void()> beforePermit;
    int changed = 0;
    beforePermit = [&]
    {
        if (content.compared != 1 || changed > 0)
            return;
        for (const auto& name : Export::names(replacing.base))
            if (name.size() == 26)
            {
                const auto path = replacing.base + '/' + name;
                // Of the same size, so only the time shows it.
                EXPECT_TRUE(changeWithNewStamp(path, [&] { writeAll(path, "bad"); })) << "The time of the file never changed.";
                ++changed;
            }
    };
    const auto report = [&]
    {
        const ObservedProtection observed(
            [](motrack::detail::ProtectionStep step, const QString&)
            {
                if (step == motrack::detail::ProtectionStep::Checking)
                    beforePermit();
            });
        return replacing.run(content);
    }();
    beforePermit = {};
    EXPECT_EQ(changed, 1);
    EXPECT_FALSE(report.replaced());
    EXPECT_FALSE(QFile::exists(replacing.target));
}

/// The comparison ends with "the same", but the student has stopped the save meanwhile, or directly after it.
TEST(MediaExport, ACancelledComparisonReplacesNothing)
{
    for (const bool hidden : {false, true})
        for (const int cancelAt : {1, 2})
        {
            if (!hidden && cancelAt == 2)
                continue; // With stamps, the second one comes after the replacement.
            SCOPED_TRACE(testing::Message() << hidden << cancelAt);
            Replacing replacing;
            replacing.onlyByName(true);
            SlowContent content(replacing.other);
            content.seesCancel = false;
            content.comparing = [&]
            {
                replacing.cancelled = replacing.cancelled || content.compared == cancelAt;
            };
            const HiddenFileIdentities without(hidden);
            EXPECT_EQ(replacing.run(content).outcome, NativeSaveOutcome::Cancelled);
            EXPECT_EQ(Export::names(replacing.base), QStringList{"damaged.motrack"});
        }
}

/// Without stamps, the content is compared again under the permit. Then the student can still stop it.
TEST(MediaExport, TheLastComparisonCanBeCancelled)
{
    Replacing replacing;
    replacing.onlyByName(true);
    SlowContent content(replacing.other);
    content.comparing = [&]
    {
        replacing.cancelled.store(content.compared == 2);
    };
    const HiddenFileIdentities hidden;
    const auto report = replacing.run(content);
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Cancelled);
    EXPECT_GE(content.compared, 2);
    EXPECT_FALSE(QFile::exists(replacing.target));
}

} // namespace
