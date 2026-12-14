// Replacing a project file with a version-8 file (#467): at every moment the old file or the new one is complete, and no
// file that another program wrote is replaced without consent.

#include "native_replacement.hpp"

#include "envelope_fixture.hpp"
#include "filesystem_path.hpp"
#include "local_media_path.hpp"
#include "native_contents.hpp"
#include "native_replacement_calls.hpp"
#include "native_sources.hpp"
#include "protected_originals.hpp"
#include "replacement_calls.hpp"
#include "save_targets.hpp"
#include "stored_media.hpp"
#include "test_switches.hpp"
#include "tracker_archive.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QProcess>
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
#include <tuple>
#include <utility>
#include <vector>

#ifndef Q_OS_WIN
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace
{

using namespace motrack::test;
using motrack::NativeSaveOptions;
using motrack::NativeSaveRefusal;
using motrack::NativeSaveReport;
using motrack::NativeSaveStep;
using motrack::SaveConfirmation;
using motrack::SaveTargets;
using motrack::TargetChange;
using motrack::TargetState;
using motrack::detail::CallAnswer;
using motrack::detail::CallResult;
using motrack::detail::IfExists;
using motrack::detail::systemReplacementCalls;
using Outcome = motrack::NativeSaveOutcome;

/// Some tests save once for each call at which something can happen. On Windows, where files are slow, they try only some of
/// the calls, and not the same ones in each test.
#ifdef Q_OS_WIN
constexpr int CALL_STEP = 4;
#else
constexpr int CALL_STEP = 1;
#endif

/// Which calls a save finds.
enum class Drive : std::uint8_t
{
    System,   ///< What this computer really has.
    Windows,  ///< With deletion on close and the POSIX rename. The same as System on Windows.
    Plain,    ///< Only with the older renames of Windows.
    ByName,   ///< Only with MoveFileEx.
    NoRefusal ///< Linux and macOS without a rename that refuses to replace. Not on Windows.
};

std::vector<Drive> drives()
{
#ifdef Q_OS_WIN
    return {Drive::System, Drive::Plain, Drive::ByName};
#else
    return {Drive::System, Drive::Windows, Drive::Plain, Drive::ByName, Drive::NoRefusal};
#endif
}

QString fixture()
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + "/native/baseline.trk";
}

QByteArray bytesOf(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("(cannot be read)");
}

void writeBytes(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly)) << path.toStdString();
    ASSERT_EQ(file.write(bytes), bytes.size());
}

/// Another program puts its own file there.
void replaceOutside(const QString& path, const QByteArray& bytes)
{
    std::filesystem::remove(motrack::toFilesystemPath(path));
    writeBytes(path, bytes);
}

/// A value that must be there.
template <typename Value> const Value& got(const std::optional<Value>& value)
{
    if (!value)
    {
        throw std::runtime_error("The report has no such value.");
    }
    return *value;
}

const QByteArray& oldBytes()
{
    static const QByteArray bytes("An old project.");
    return bytes;
}
const QByteArray& foreignBytes()
{
    static const QByteArray bytes("The work of somebody else.");
    return bytes;
}

/// Saves in a folder of its own.
struct Saving
{
    explicit Saving(Drive drive = Drive::System)
    {
        QDir(base).mkdir("project");
        writeBytes(picture, "a picture");
        options.writing.checkLocal = [](int, const QString&, QFileDevice&)
        {
            return motrack::LocalMediaAnswer::Same;
        };
        options.sessionHasChanges = []
        {
            return true;
        };
        options.expectation.targets = targets;
        use(drive);
    }

    QTemporaryDir folder;
    QString base = QFileInfo(folder.path()).canonicalFilePath(); ///< As the save names it, on every system.
    QString target = base + "/project/My project.motrack";
    QString picture = base + "/picture.png";
    std::shared_ptr<SaveTargets> targets = std::make_shared<SaveTargets>();
    NativeSaveOptions options;
    HookedCalls calls;
    std::atomic_bool cancelled{false};

    void use(Drive drive)
    {
        calls.likeWindows = drive != Drive::System && drive != Drive::NoRefusal;
        calls.answer = [drive](const CallEvent& event) -> std::optional<CallAnswer>
        {
            const bool older = drive == Drive::Plain || drive == Drive::ByName;
            const bool missing = (older && (event.call == Call::Rename || event.call == Call::Keep)) ||
                                 (drive == Drive::ByName && event.call == Call::PlainRename);
            return missing ? std::optional(HookedCalls::failure(CallResult::NotSupported)) : std::nullopt;
        };
        calls.noRefusal = drive == Drive::NoRefusal;
    }
    /// The target exists, and this session opened it.
    void openOld()
    {
        writeBytes(target, oldBytes());
        know();
    }
    void know()
    {
        targets->add(motrack::model::SaveTarget::Native, motrack::readSourceTarget(target, target));
    }
    NativeSaveReport save()
    {
        calls.log.clear();
        return motrack::detail::saveNativeFile(
            smallSave(fixture(), motrack::LocalMedia{.path = picture}, target), options, {}, calls, &cancelled);
    }
    [[nodiscard]] QStringList files() const
    {
        return QDir(folder.filePath("project")).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    }
    [[nodiscard]] bool isSaved(const NativeSaveReport& report) const
    {
        return report.file && motrack::readNativeContents(target) == got(report.file).contents();
    }
    void expectSaved(const NativeSaveReport& report, Outcome outcome = Outcome::Saved)
    {
        EXPECT_EQ(report.outcome, outcome) << describe(report);
        EXPECT_TRUE(report.replaced());
        EXPECT_TRUE(isSaved(report));
        EXPECT_GT(report.observation, 0U);
        EXPECT_EQ(files(), QStringList{QFileInfo(target).fileName()});
        EXPECT_TRUE(report.temporaryFile.isEmpty());
    }
    /// Nothing was replaced, and nothing but the target is left.
    void expectNot(const NativeSaveReport& report, Outcome outcome, const std::optional<QByteArray>& content)
    {
        EXPECT_EQ(report.outcome, outcome) << describe(report);
        EXPECT_FALSE(report.replaced());
        EXPECT_TRUE(report.temporaryFile.isEmpty()) << report.temporaryFile.toStdString();
        EXPECT_EQ(files(), content ? QStringList{QFileInfo(target).fileName()} : QStringList{});
        if (content)
        {
            EXPECT_EQ(bytesOf(target), *content);
        }
    }
    void expectConflict(const NativeSaveReport& report, TargetChange change, const std::optional<QByteArray>& content)
    {
        expectNot(report, Outcome::Conflict, content);
        ASSERT_TRUE(report.conflict);
        EXPECT_EQ(got(report.conflict).change, change);
        EXPECT_EQ(got(report.conflict).path, report.path);
    }
    static std::string describe(const NativeSaveReport& report)
    {
        return report.problem ? got(report.problem).message + " (" + got(report.problem).cause.toStdString() + ", step " +
                                    std::to_string(static_cast<int>(got(report.problem).step)) + ')'
                              : "no problem, outcome " + std::to_string(static_cast<int>(report.outcome));
    }
};

/// The number of the first call that gives the target its name, or 0.
int replacingCall(const Saving& saving)
{
    for (const auto& event : saving.calls.log)
    {
        if (event.path == saving.target &&
            (event.call == Call::Rename || event.call == Call::PlainRename || event.call == Call::ByName || event.call == Call::Create))
        {
            return event.number;
        }
    }
    return 0;
}

/// Writing the new project to the drive, and not the record of it.
bool syncsProject(const CallEvent& event)
{
    return event.call == Call::Sync && !event.path.endsWith(".json");
}

int syncCall(const Saving& saving)
{
    const auto found = std::ranges::find_if(saving.calls.log, syncsProject);
    return found == saving.calls.log.end() ? 0 : found->number;
}

#ifdef Q_OS_WIN
int keepCall(const Saving& saving)
{
    int result = 0;
    for (const auto& event : saving.calls.log)
    {
        result = event.call == Call::Keep ? event.number : result;
    }
    return result;
}
#endif

// ---- Saving

TEST(NativeReplacement, SavesANewProjectAndReplacesIt)
{
    for (const auto drive : drives())
    {
        SCOPED_TRACE(static_cast<int>(drive));
        Saving saving(drive);
        const auto first = saving.save();
        saving.expectSaved(first);
#ifndef Q_OS_WIN
        EXPECT_EQ(first.confirmation, SaveConfirmation::Confirmed);
#endif
        // The session knows what it wrote, so it can save again, without reading all of the file.
        const auto second = saving.save();
        saving.expectSaved(second);
        EXPECT_NE(got(second.file).contents().saveId, got(first.file).contents().saveId);
        EXPECT_GT(second.observation, first.observation);
        const auto opened = motrack::readNativeSources(saving.target);
        EXPECT_EQ(opened.saveId, got(second.file).contents().saveId);
        EXPECT_EQ(opened.sources.size(), 1U);
    }
}

TEST(NativeReplacement, TheStepsHaveTheirOrder)
{
    for (const auto drive : drives())
    {
        SCOPED_TRACE(static_cast<int>(drive));
        Saving saving(drive);
        saving.openOld();
        saving.expectSaved(saving.save());
        const int replaced = replacingCall(saving);
        ASSERT_GT(replaced, 0);
        EXPECT_GT(syncCall(saving), 0);
        EXPECT_LT(syncCall(saving), replaced);
        int lastKeep = 0;
        int lastLook = 0;
        for (const auto& event : saving.calls.log)
        {
            lastKeep = event.call == Call::Keep ? event.number : lastKeep;
            lastLook = event.call == Call::OpenTarget ? event.number : lastLook;
        }
        EXPECT_GT(lastLook, syncCall(saving));
        EXPECT_LT(lastLook, replaced);
        EXPECT_LT(lastKeep, replaced);
#ifdef Q_OS_WIN
        EXPECT_EQ(lastKeep > syncCall(saving), drive == Drive::System);
#else
        EXPECT_EQ(lastKeep > syncCall(saving), drive == Drive::Windows);
#endif
        // Only the record of the temporary file goes after that.
        auto last = saving.calls.log.back();
        while (last.call == Call::OpenOwn || last.call == Call::Remove)
        {
            saving.calls.log.pop_back();
            last = saving.calls.log.back();
        }
        EXPECT_EQ(last.call, Call::SyncFolder);
        EXPECT_GT(last.number, replaced);
    }
}

TEST(NativeReplacement, MediaIsReadBackIfTheOldFileCouldHaveTheOnlyCopy)
{
    Saving saving;
    const auto first = saving.save();
    saving.expectSaved(first);
    EXPECT_FALSE(got(first.file).mediaReadBack());
    const auto openPicture = [&]
    {
        const auto contents = motrack::readNativeSources(saving.target);
        return motrack::openStoredMedia(saving.target, contents.saveId, {{{.record = contents.media.at(0), .name = "picture.png"}}});
    };
    const auto saveStored = [&](const QString& target)
    {
        auto opened = openPicture();
        return motrack::detail::saveNativeFile(
            smallSave(fixture(), motrack::MediaInProject{.media = std::move(opened.media.at(0))}, target),
            saving.options,
            {},
            saving.calls);
    };
    const auto second = saveStored(saving.target);
    saving.expectSaved(second);
    EXPECT_TRUE(got(second.file).mediaReadBack());
    EXPECT_EQ(openPicture().media.at(0)->readAll(), "a picture");

    const auto other = saving.folder.filePath("project/other.motrack");
    const auto copy = saveStored(other);
    EXPECT_EQ(copy.outcome, Outcome::Saved);
    EXPECT_FALSE(got(copy.file).mediaReadBack());
    ASSERT_TRUE(QFile::remove(other));

    // The session's own file is gone, but a reader still has it open.
    auto opened = openPicture();
    std::filesystem::remove(motrack::toFilesystemPath(saving.target));
    saving.options.expectation.nameChosen = true;
    const auto again = motrack::detail::saveNativeFile(
        smallSave(fixture(), motrack::MediaInProject{.media = std::move(opened.media.at(0))}, saving.target),
        saving.options,
        {},
        saving.calls);
    saving.expectSaved(again);
    EXPECT_TRUE(got(again.file).mediaReadBack());
}

/// The real readers of this build, on every system.
TEST(NativeReplacement, AnOpenReaderKeepsTheOldMedia)
{
    Saving saving;
    const auto first = saving.save();
    saving.expectSaved(first);
    auto opened = motrack::openStoredMedia(
        saving.target, got(first.file).contents().saveId, {{{.record = got(first.file).media().at(0), .name = "picture.png"}}});
    ASSERT_EQ(opened.media.size(), 1U);
    writeBytes(saving.picture, "another picture");
    bool asked = false;
    saving.options.closeReaders = [&asked]
    {
        asked = true;
    };
    const auto second = saving.save();
    EXPECT_EQ(second.outcome, Outcome::Saved) << Saving::describe(second);
    EXPECT_TRUE(saving.isSaved(second));
    EXPECT_FALSE(asked);
    EXPECT_EQ(opened.media.at(0)->readAll(), "a picture");
}

/// Only the older renames need it. It must come when no permit is held: otherwise a reader that protects a file waits for
/// ever.
TEST(NativeReplacement, ReadersAreClosedWithoutAPermit)
{
    for (const auto drive : {Drive::Plain, Drive::ByName})
    {
        for (const bool change : {false, true})
        {
            SCOPED_TRACE(static_cast<int>(drive));
            Saving saving(drive);
            saving.openOld();
            const auto damaged = saving.folder.filePath("damaged.motrack");
            writeBytes(damaged, "damaged");
            saving.calls.foreignReaders = 1;
            int asked = 0;
            std::future<void> protecting;
            saving.options.closeReaders = [&]
            {
                ++asked;
                protecting = std::async(std::launch::async, [&damaged] { std::ignore = motrack::protectOriginal(damaged); });
                EXPECT_EQ(protecting.wait_for(std::chrono::seconds(20)), std::future_status::ready);
                saving.calls.foreignReaders = 0;
                if (change)
                {
                    replaceOutside(saving.target, foreignBytes());
                }
            };
            // The small files of the probe are not in use.
            saving.calls.before = [&](const CallEvent& event)
            {
                saving.calls.foreignReaders = asked == 0 && event.path == saving.target ? 1 : 0;
            };
            const auto report = saving.save();
            EXPECT_EQ(asked, 1);
            if (change)
            {
                saving.expectConflict(report, TargetChange::Changed, foreignBytes());
            }
            else
            {
                saving.expectSaved(report);
            }
        }
    }
}

TEST(NativeReplacement, ABlockedReplacementIsTriedOnceMore)
{
    for (const int blocked : {1, 2})
    {
        SCOPED_TRACE(blocked);
        Saving saving;
        saving.openOld();
        int left = blocked;
        int asked = 0;
        saving.options.closeReaders = [&asked]
        {
            ++asked;
        };
        saving.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
        {
            return event.call == Call::Rename && event.path == saving.target && left-- > 0
                       ? std::optional(HookedCalls::failure(CallResult::Blocked))
                       : std::nullopt;
        };
        const auto report = saving.save();
        EXPECT_EQ(asked, 1);
        if (blocked == 1)
        {
            saving.expectSaved(report);
            continue;
        }
        saving.expectNot(report, Outcome::Failed, oldBytes());
        ASSERT_TRUE(report.problem);
        EXPECT_EQ(got(report.problem).step, NativeSaveStep::Replace);
        EXPECT_EQ(got(report.problem).cause, "The test says no.");
        EXPECT_EQ(got(report.problem).error, 4711);
    }
}

TEST(NativeReplacement, ReadersThatCannotBeClosedStopTheSave)
{
    Saving saving(Drive::Plain);
    saving.openOld();
    saving.options.closeReaders = []
    {
        throw std::runtime_error("still reading");
    };
    const auto report = saving.save();
    saving.expectNot(report, Outcome::Failed, oldBytes());
    EXPECT_NE(got(report.problem).message.find("still reading"), std::string::npos);
}

// ---- The target is not what the session knows

TEST(NativeReplacement, AChangedTargetIsAConflict)
{
    struct Case
    {
        std::function<void(const QString&)> change;
        TargetChange expected;
        std::optional<QByteArray> content;
    };
    const std::vector<Case> cases{{.change = [](const QString& path) { writeBytes(path, foreignBytes()); },
                                   .expected = TargetChange::Changed,
                                   .content = foreignBytes()},
                                  {.change = [](const QString& path) { replaceOutside(path, foreignBytes()); },
                                   .expected = TargetChange::Changed,
                                   .content = foreignBytes()},
                                  {.change = [](const QString& path) { std::filesystem::remove(motrack::toFilesystemPath(path)); },
                                   .expected = TargetChange::Deleted,
                                   .content = {}}};
    for (std::size_t i = 0; i < cases.size(); ++i)
    {
        const auto& [change, expected, content] = cases[i];
        for (const bool during : {false, true})
        {
#ifdef Q_OS_WIN
            if (during && i == 0)
            {
                continue; // Nobody can write to it while the save has it open.
            }
#endif
            SCOPED_TRACE(i);
            SCOPED_TRACE(during);
            Saving saving;
            saving.openOld();
            if (during)
            {
                saving.calls.after = [&](const CallEvent& event)
                {
                    if (syncsProject(event))
                    {
                        change(saving.target);
                    }
                };
            }
            else
            {
                change(saving.target);
            }
            const auto report = saving.save();
            saving.expectConflict(report, expected, content);
            EXPECT_EQ(syncCall(saving) > 0, during); // An early answer spares the work of writing.

            // The student agrees. That counts for exactly this state.
            saving.calls.after = {};
            saving.options.expectation.consent = {got(report.conflict)};
            if (content)
            {
                writeBytes(saving.target, "Something newer.");
                const auto refused = saving.save();
                saving.expectConflict(refused, TargetChange::Changed, "Something newer.");
                writeBytes(saving.target, *content);
            }
            saving.expectSaved(saving.save());
        }
    }
}

/// Version-8 files are compared without reading their media.
TEST(NativeReplacement, AnotherVersion8FileIsAConflict)
{
    Saving first;
    Saving second;
    second.target = first.target;
    first.expectSaved(first.save());
    second.know();
    EXPECT_EQ(second.save().outcome, Outcome::Saved);
    const auto content = bytesOf(first.target);
    const auto report = first.save();
    first.expectConflict(report, TargetChange::Changed, content);
    ASSERT_TRUE(got(report.conflict).found.native);
    EXPECT_TRUE(got(report.conflict).found.contents.sha256.isEmpty());

    first.options.expectation.consent = {got(report.conflict)};
    EXPECT_EQ(second.save().outcome, Outcome::Saved);
    const auto newer = bytesOf(first.target);
    first.expectConflict(first.save(), TargetChange::Changed, newer);
    first.options.expectation.consent = {got(first.save().conflict)};
    first.expectSaved(first.save());
}

/// An archive that nobody has read could have been changed.
TEST(NativeReplacement, AnArchiveThatWasNotReadIsAConflict)
{
    const auto archive = std::make_shared<const motrack::TrackerArchive>(
        motrack::TrackerArchive::open(QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/linked-images/multitab-images.trz"));
    for (const bool read : {false, true})
    {
        SCOPED_TRACE(read);
        Saving saving;
        motrack::NativeSave save;
        save.destination = saving.target;
        auto document = motrack::importTrackerDocument(archive->projectPath("second.trk"));
        archive->resolveMedia(document.project, "second.trk");
        document.archivePayload = archive;
        document.archiveMember = "second.trk";
        save.sources.emplace_back(
            motrack::StandaloneToSave{.id = numbered(1), .document = std::move(document), .mediaProjectPath = {}, .inside = {}});
        save.view.shown.push_back(numbered(1));
        const auto first = motrack::saveNativeFile(save);
        ASSERT_EQ(first.outcome, Outcome::Saved) << Saving::describe(first);
        auto known = got(first.file).contents();
        ASSERT_EQ(known.archiveDigests.size(), 1U);
        if (!read)
        {
            known.archiveDigests.front().clear();
        }
        saving.targets->add(motrack::model::SaveTarget::Native,
                            {.path = saving.target,
                             .place = motrack::detail::filePlace(saving.target),
                             .state = {.kind = TargetState::Kind::File, .contents = {}, .native = known}});
        const auto content = bytesOf(saving.target);
        const auto report = saving.save();
        if (read)
        {
            saving.expectSaved(report);
            continue;
        }
        saving.expectConflict(report, TargetChange::Unchecked, content);
        saving.options.expectation.consent = {got(report.conflict)};
        saving.expectSaved(saving.save());
    }
}

TEST(NativeReplacement, ATargetThatCouldNotBeReadBeforeIsAConflict)
{
    Saving saving;
    writeBytes(saving.target, oldBytes());
    saving.targets->add(motrack::model::SaveTarget::Native,
                        {.path = saving.target, .place = motrack::detail::filePlace(saving.target), .state = {}});
    const auto report = saving.save();
    saving.expectConflict(report, TargetChange::Unchecked, oldBytes());
    saving.options.expectation.consent = {got(report.conflict)};
    saving.expectSaved(saving.save());
}

TEST(NativeReplacement, AnUnknownTargetNeedsTheNameToBeChosen)
{
    Saving saving;
    writeBytes(saving.target, foreignBytes());
    saving.expectConflict(saving.save(), TargetChange::Changed, foreignBytes());
    saving.options.expectation.nameChosen = true;
    // Only the file that was there when the save started.
    saving.calls.after = [&](const CallEvent& event)
    {
        if (syncsProject(event))
        {
            replaceOutside(saving.target, "Something newer.");
        }
    };
    saving.expectConflict(saving.save(), TargetChange::Changed, "Something newer.");
    saving.calls.after = {};
    saving.expectSaved(saving.save());

    // If it is gone, nothing can be lost. The calls for a new target are used then.
    saving.calls.after = [&](const CallEvent& event)
    {
        if (syncsProject(event))
        {
            std::filesystem::remove(motrack::toFilesystemPath(saving.target));
        }
    };
    saving.expectSaved(saving.save());
}

/// The last look has found no target, and then there is one. Each way must refuse to replace it by itself.
TEST(NativeReplacement, ATargetThatAppearsAtTheLastMomentStays)
{
    for (const auto drive : drives())
    {
        SCOPED_TRACE(static_cast<int>(drive));
        Saving saving(drive);
        bool appeared = false;
        saving.calls.before = [&](const CallEvent& event)
        {
            const bool way =
                event.call == Call::Rename || event.call == Call::PlainRename || event.call == Call::ByName || event.call == Call::Create;
            // A call that does not exist here must not be the one.
            if (way && event.path == saving.target && !saving.calls.answer(event) && !appeared)
            {
                appeared = true;
                writeBytes(saving.target, foreignBytes());
            }
        };
        const auto report = saving.save();
        EXPECT_TRUE(appeared);
        saving.expectConflict(report, TargetChange::Changed, foreignBytes());
        // This was no known file before, so only consent lets the save go on.
        saving.calls.before = {};
        saving.expectConflict(saving.save(), TargetChange::Changed, foreignBytes());
        saving.options.expectation.consent = {got(report.conflict)};
        saving.expectSaved(saving.save());
    }
}

/// The file was prepared for a new name, so also an earlier consent does not count.
TEST(NativeReplacement, ATargetThatAppearsStartsAllChecksAgain)
{
    Saving saving;
    writeBytes(saving.target, foreignBytes());
    const auto found = saving.save();
    ASSERT_TRUE(found.conflict);
    saving.options.expectation.consent = {got(found.conflict)};
    ASSERT_TRUE(QFile::remove(saving.target));
    saving.calls.after = [&](const CallEvent& event)
    {
        if (syncsProject(event))
        {
            writeBytes(saving.target, foreignBytes());
        }
    };
    saving.expectConflict(saving.save(), TargetChange::Changed, foreignBytes());
    saving.calls.after = {};
    saving.expectSaved(saving.save());
}

#ifndef Q_OS_WIN
/// Nobody can say what would be lost. So the name from the file dialog is not enough, and neither is consent.
TEST(NativeReplacement, ATargetThatCannotBeReadIsNeverReplaced)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "An administrator can read every file.";
    }
    Saving saving;
    saving.options.expectation.nameChosen = true;
    for (int i = 0; i < 2; ++i)
    {
        writeBytes(saving.target, foreignBytes());
        saving.calls.after = [&](const CallEvent& event)
        {
            if (event.call == Call::ReadOnly)
            {
                ASSERT_EQ(::chmod(motrack::toFilesystemPath(saving.target).c_str(), 0), 0);
            }
        };
        const auto report = saving.save();
        ASSERT_EQ(::chmod(motrack::toFilesystemPath(saving.target).c_str(), 0600), 0);
        saving.expectConflict(report, TargetChange::Unchecked, foreignBytes());
        ASSERT_TRUE(report.conflict);
        saving.options.expectation.consent = {got(report.conflict)};
    }
}
#endif

TEST(NativeReplacement, APlaceholderIsOnlyReplacedWhileItIsEmptyAndTheSame)
{
#ifdef Q_OS_WIN
    GTEST_SKIP() << "Windows needs no placeholder.";
#endif
    enum class Act : std::uint8_t
    {
        Replace,
        Write,
        RenameFails,
        RenameFailsAfterAWrite
    };
    for (const auto act : {Act::Replace, Act::Write, Act::RenameFails, Act::RenameFailsAfterAWrite})
    {
        SCOPED_TRACE(static_cast<int>(act));
        Saving saving(Drive::NoRefusal);
        const auto missing = saving.calls.answer;
        saving.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
        {
            const bool fails = act == Act::RenameFails || act == Act::RenameFailsAfterAWrite;
            if (fails && event.call == Call::Rename && event.path == saving.target && QFileInfo::exists(saving.target))
            {
                if (act == Act::RenameFailsAfterAWrite)
                {
                    writeBytes(saving.target, foreignBytes());
                }
                return HookedCalls::failure();
            }
            return missing(event);
        };
        saving.calls.after = [&](const CallEvent& event)
        {
            if (event.call == Call::Create && event.path == saving.target)
            {
                if (act == Act::Replace)
                {
                    replaceOutside(saving.target, foreignBytes());
                }
                else if (act == Act::Write)
                {
                    writeBytes(saving.target, foreignBytes());
                }
            }
        };
        const auto report = saving.save();
        if (act == Act::RenameFails)
        {
            saving.expectNot(report, Outcome::Failed, std::nullopt);
        }
        else
        {
            saving.expectNot(report, act == Act::RenameFailsAfterAWrite ? Outcome::Failed : Outcome::Conflict, foreignBytes());
        }
        EXPECT_FALSE(report.emptyFileLeft);
    }
}

// ---- Targets that cannot be replaced

TEST(NativeReplacement, RefusesWhatCannotBeReplaced)
{
    const auto expectRefusal = [](Saving& saving, NativeSaveRefusal refusal)
    {
        const auto report = saving.save();
        EXPECT_EQ(report.outcome, Outcome::Refused) << Saving::describe(report);
        EXPECT_EQ(report.refusal, refusal);
        EXPECT_TRUE(report.problem);
        EXPECT_EQ(saving.calls.count(Call::Create), 0); // Before any work.
    };
    {
        Saving saving;
        saving.openOld();
        ASSERT_TRUE(QFile::setPermissions(saving.target, QFileDevice::ReadOwner));
        const auto back = qScopeGuard([&] { QFile::setPermissions(saving.target, QFileDevice::ReadOwner | QFileDevice::WriteOwner); });
#ifndef Q_OS_WIN
        if (::geteuid() != 0)
#endif
        {
            expectRefusal(saving, NativeSaveRefusal::ReadOnly);
            EXPECT_EQ(bytesOf(saving.target), oldBytes());
        }
    }
    {
        Saving saving;
        ASSERT_TRUE(QDir().mkdir(saving.target));
        expectRefusal(saving, NativeSaveRefusal::Unopenable);
        EXPECT_TRUE(QFileInfo(saving.target).isDir());
    }
    {
        Saving saving;
        saving.openOld();
        saving.calls.answer = [](const CallEvent& event) -> std::optional<CallAnswer>
        {
            return event.call == Call::OpenTarget ? std::optional(HookedCalls::failure(CallResult::Blocked)) : std::nullopt;
        };
        expectRefusal(saving, NativeSaveRefusal::InUse);
    }
    {
        Saving saving;
        saving.openOld();
        QLockFile lock(saving.folder.filePath("project/My project~"));
        ASSERT_TRUE(lock.tryLock(0));
        expectRefusal(saving, NativeSaveRefusal::Busy);
    }
    {
        Saving saving;
        writeBytes(saving.folder.filePath("project/.My project.motrack-save.json"), "{}");
        expectRefusal(saving, NativeSaveRefusal::PendingRecovery);
    }
    for (const auto* const name : {"missing/a.motrack", "project/a.trk", ""})
    {
        Saving saving;
        saving.target = *name == '\0' ? QString() : saving.folder.filePath(name);
        expectRefusal(saving, NativeSaveRefusal::InvalidTarget);
    }
}

#ifndef Q_OS_WIN
/// The name says `.motrack`, but a save would replace the video. Reported in the review of #469.
TEST(NativeReplacement, ALinkToAnotherKindOfFileIsRefused)
{
    for (const auto* const name : {"video.mp4", "experiment.trk", "not there.mp4"})
    {
        SCOPED_TRACE(name);
        Saving saving;
        const auto real = saving.folder.filePath(name);
        const bool exists = !real.endsWith("not there.mp4");
        if (exists)
        {
            writeBytes(real, foreignBytes());
        }
        ASSERT_TRUE(QFile::link(real, saving.target));
        const auto report = saving.save();
        EXPECT_EQ(report.outcome, Outcome::Refused);
        EXPECT_EQ(report.refusal, NativeSaveRefusal::InvalidTarget);
        EXPECT_EQ(QFileInfo::exists(real), exists);
        EXPECT_TRUE(!exists || bytesOf(real) == foreignBytes());
        EXPECT_TRUE(QFileInfo(saving.target).isSymLink());
    }
}

TEST(NativeReplacement, APipeDoesNotBlockTheSave)
{
    Saving saving;
    ASSERT_EQ(::mkfifo(motrack::toFilesystemPath(saving.target).c_str(), 0600), 0);
    EXPECT_EQ(saving.save().refusal, NativeSaveRefusal::Unopenable);
}
#endif

TEST(NativeReplacement, AProtectedTargetIsRefusedAlsoAtTheEnd)
{
    for (const bool during : {false, true})
    {
        SCOPED_TRACE(during);
        Saving saving;
        saving.openOld();
        std::shared_ptr<const motrack::ProtectedOriginal> original;
        const auto protect = [&]
        {
            original = motrack::protectOriginal(saving.target);
        };
        if (during)
        {
            saving.calls.after = [&](const CallEvent& event)
            {
                if (syncsProject(event))
                {
                    protect();
                }
            };
        }
        else
        {
            protect();
        }
        const auto report = saving.save();
        saving.expectNot(report, Outcome::Refused, oldBytes());
        EXPECT_EQ(report.refusal, NativeSaveRefusal::Protected);
        EXPECT_EQ(report.check, motrack::DestinationCheck::Protected);
    }
}

TEST(NativeReplacement, AProjectThatCannotBeWrittenIsRefused)
{
    Saving saving;
    saving.openOld();
    ASSERT_TRUE(QFile::remove(saving.picture));
    const auto unreadable = saving.save();
    saving.expectNot(unreadable, Outcome::Failed, oldBytes());
    EXPECT_EQ(got(unreadable.problem).step, NativeSaveStep::Write);
    EXPECT_EQ(got(unreadable.problem).writing, motrack::NativeWriteFailure::MediaUnreadable);
    EXPECT_EQ(got(unreadable.problem).media, 0);
    writeBytes(saving.picture, "");
    const auto refused = saving.save();
    saving.expectNot(refused, Outcome::Refused, oldBytes());
    EXPECT_EQ(refused.refusal, NativeSaveRefusal::Project);
}

TEST(NativeReplacement, LinksAreFollowedAndOtherNamesKeepTheOldFile)
{
    Saving saving;
    saving.openOld();
    const auto other = saving.folder.filePath("other name");
    std::filesystem::create_hard_link(motrack::toFilesystemPath(saving.target), motrack::toFilesystemPath(other));
    saving.expectSaved(saving.save());
    EXPECT_EQ(bytesOf(other), oldBytes());
#ifndef Q_OS_WIN
    const auto link = saving.folder.filePath("link.motrack");
    ASSERT_TRUE(QFile::link(saving.target, link));
    const auto real = std::exchange(saving.target, link);
    const auto report = saving.save();
    EXPECT_EQ(report.path, QFileInfo(real).canonicalFilePath());
    EXPECT_TRUE(QFileInfo(link).isSymLink());
    saving.target = real;
    saving.expectSaved(report);

    // A link takes the target's place during the save.
    const auto elsewhere = saving.folder.filePath("elsewhere");
    writeBytes(elsewhere, foreignBytes());
    saving.calls.after = [&](const CallEvent& event)
    {
        if (syncsProject(event))
        {
            ASSERT_TRUE(QFile::remove(real) && QFile::link(elsewhere, real));
        }
    };
    const auto refused = saving.save();
    EXPECT_EQ(refused.outcome, Outcome::Conflict);
    EXPECT_EQ(bytesOf(elsewhere), foreignBytes());
    EXPECT_TRUE(QFileInfo(real).isSymLink());
#endif
}

#ifndef Q_OS_WIN
TEST(NativeReplacement, TheNewFileHasTheRightsOfTheOldOne)
{
    const auto rights = [](const QString& path)
    {
        struct stat status{};
        EXPECT_EQ(::stat(motrack::toFilesystemPath(path).c_str(), &status), 0);
        return status.st_mode & 0777U;
    };
    const auto mask = ::umask(0027);
    const auto back = qScopeGuard([mask] { ::umask(mask); });
    Saving saving;
    saving.calls.before = [&](const CallEvent& event)
    {
        if (event.call == Call::TakeRights)
        {
            // Until it has the rights of the old file, only the user can read it.
            for (const auto& name : saving.files())
            {
                if (!name.startsWith("My") && !name.startsWith('.'))
                {
                    EXPECT_EQ(rights(saving.folder.filePath("project/" + name)), 0600U);
                }
            }
        }
    };
    saving.expectSaved(saving.save());
    EXPECT_EQ(rights(saving.target), 0640U);
    ASSERT_EQ(::chmod(motrack::toFilesystemPath(saving.target).c_str(), 0664), 0);
    saving.expectSaved(saving.save());
    EXPECT_EQ(rights(saving.target), 0664U);
}
#endif

// ---- Every call fails once

/// What must be true after every save. The content of the target is `content` if nothing was replaced.
void expectNothingLost(Saving& saving, const NativeSaveReport& report, const std::optional<QByteArray>& content)
{
    if (report.replaced())
    {
        EXPECT_TRUE(saving.isSaved(report)) << Saving::describe(report);
    }
    else if (content)
    {
        EXPECT_EQ(bytesOf(saving.target), *content) << Saving::describe(report);
    }
    else
    {
        EXPECT_TRUE(!QFileInfo::exists(saving.target) || (report.emptyFileLeft && QFileInfo(saving.target).size() == 0))
            << Saving::describe(report);
    }
    if (report.temporaryComplete)
    {
        EXPECT_EQ(motrack::readNativeSources(report.temporaryFile).sources.size(), 1U);
    }
}

TEST(NativeReplacement, AFailedCallLosesNothing)
{
    for (const auto drive : drives())
    {
        for (const bool existing : {true, false})
        {
            for (const auto result : {CallResult::Failed, CallResult::NotSupported, CallResult::Blocked})
            {
                int number = 1 + (static_cast<int>(drive) % CALL_STEP);
                for (bool last = false; !last; number += CALL_STEP)
                {
                    Saving saving(drive);
                    if (existing)
                    {
                        saving.openOld();
                    }
                    bool reached = false;
                    auto call = Call::Create;
                    QString path;
                    const auto missing = saving.calls.answer;
                    saving.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
                    {
                        if (event.number != number)
                        {
                            return missing(event);
                        }
                        reached = true;
                        call = event.call;
                        path = event.path;
                        return HookedCalls::failure(result);
                    };
                    const auto report = saving.save();
                    last = std::cmp_greater(number, saving.calls.log.size());
                    SCOPED_TRACE(testing::Message() << "drive " << static_cast<int>(drive) << ", existing " << existing << ", result "
                                                    << static_cast<int>(result) << ", call " << number << " (" << static_cast<int>(call)
                                                    << "): " << Saving::describe(report));
                    expectNothingLost(saving, report, existing ? std::optional(oldBytes()) : std::nullopt);
                    EXPECT_FALSE(report.conflict);
                    const bool onlyCleaning = call == Call::Remove || call == Call::RemoveByName;
                    if (reached && result == CallResult::Failed && !onlyCleaning)
                    {
                        // An unknown error is never taken for a missing call. These calls have an answer of their own.
                        // The first folder sync is only for the record of the temporary file, and that record is cleaned more than once.
                        const bool recording = syncCall(saving) == 0 || number < syncCall(saving);
                        const bool harmless = call == Call::ReadOnly || call == Call::TakeRights || call == Call::Links ||
                                              call == Call::Claim || call == Call::OpenOwn || (call == Call::SyncFolder && recording);
                        EXPECT_EQ(report.outcome,
                                  harmless                   ? Outcome::Saved
                                  : call == Call::SyncFolder ? Outcome::SavedNotConfirmed
                                  : call == Call::OpenTarget ? Outcome::Refused
                                                             : Outcome::Failed);
                        if (report.outcome == Outcome::Failed)
                        {
                            EXPECT_EQ(got(report.problem).cause, "The test says no.");
                        }
                    }
                    if (!onlyCleaning)
                    {
                        EXPECT_TRUE(report.temporaryFile.isEmpty());
                        EXPECT_EQ(saving.files(), existing || report.replaced() ? QStringList{"My project.motrack"} : QStringList{});
                    }
                }
                EXPECT_GT(number, 12 / CALL_STEP);
            }
        }
    }
}

/// Nobody wants to find a file of several GB by accident.
TEST(NativeReplacement, ATemporaryFileThatCannotBeDeletedIsReported)
{
    Saving saving;
    saving.openOld();
    saving.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
    {
        return (event.call == Call::Rename && event.path == saving.target) || (event.call == Call::Remove && syncCall(saving) > 0)
                   ? std::optional(HookedCalls::failure())
                   : std::nullopt;
    };
    const auto report = saving.save();
    EXPECT_EQ(report.outcome, Outcome::Failed);
    EXPECT_EQ(got(report.problem).step, NativeSaveStep::Replace);
    ASSERT_FALSE(report.temporaryFile.isEmpty());
    EXPECT_TRUE(report.temporaryComplete);
    expectNothingLost(saving, report, oldBytes());
}

TEST(NativeReplacement, ACompleteFileStaysIfTheSessionCouldHaveLostTheChanges)
{
    for (const auto drive : drives())
    {
        for (const bool cancel : {false, true})
        {
            SCOPED_TRACE(static_cast<int>(drive));
            SCOPED_TRACE(cancel);
            Saving saving(drive);
            saving.openOld();
            saving.options.sessionHasChanges = {};
            const auto missing = saving.calls.answer;
            if (!cancel)
            {
                saving.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
                {
                    const auto none = missing(event);
                    return !none && event.path == saving.target && event.call != Call::OpenTarget ? std::optional(HookedCalls::failure())
                                                                                                  : none;
                };
            }
            saving.calls.after = [&](const CallEvent& event)
            {
                saving.cancelled = cancel && syncsProject(event);
            };
            const auto report = saving.save();
            EXPECT_EQ(report.outcome, cancel ? Outcome::Cancelled : Outcome::Failed);
            EXPECT_EQ(bytesOf(saving.target), oldBytes());
            ASSERT_FALSE(report.temporaryFile.isEmpty());
            EXPECT_TRUE(report.temporaryComplete);
            EXPECT_EQ(motrack::readNativeSources(report.temporaryFile).sources.size(), 1U);
            EXPECT_EQ(saving.files().size(), 3); // With the record of it.
            EXPECT_FALSE(report.leftoverRecord.isEmpty());
            const auto name = QFileInfo(report.temporaryFile).fileName();
            EXPECT_TRUE(
                std::ranges::all_of(name, [](QChar character) { return character.unicode() < 128 && character.isLetterOrNumber(); }))
                << name.toStdString();
        }
    }
}

TEST(NativeReplacement, AFullDriveLeavesTheOldFile)
{
    Saving saving;
    saving.openOld();
    saving.options.sessionHasChanges = {};
    saving.calls.spaceInFile = 1000;
    const auto report = saving.save();
    saving.expectNot(report, Outcome::Failed, oldBytes()); // An incomplete file is always deleted.
    EXPECT_EQ(got(report.problem).writing, motrack::NativeWriteFailure::NoSpace);
    EXPECT_FALSE(got(report.problem).cause.isEmpty());
}

TEST(NativeReplacement, WhatTheProgressThrowsIsPassedOn)
{
    Saving saving;
    saving.openOld();
    saving.options.writing.progress = [](qint64, qint64)
    {
        throw std::runtime_error("stop");
    };
    EXPECT_THROW(std::ignore = saving.save(), std::runtime_error);
    EXPECT_EQ(saving.files(), QStringList{"My project.motrack"});
    EXPECT_EQ(bytesOf(saving.target), oldBytes());
}

// ---- Other programs and cancelling, between any two calls

TEST(NativeReplacement, AForeignFileSurvivesAtEveryMoment)
{
    for (const auto drive : drives())
    {
        for (const bool existing : {true, false})
        {
            // How the save goes if nobody disturbs it. The gap that stays is between the last look and the replacement, and
            // only for an existing target. A placeholder has it too, before it is replaced.
            Saving quiet(drive);
            if (existing)
            {
                quiet.openOld();
            }
            quiet.expectSaved(quiet.save());
            const int replacing = replacingCall(quiet);
            int lastLook = 0;
            int checked = 0; ///< From this call on, nobody looks at the target any more.
            for (const auto& event : quiet.calls.log)
            {
                lastLook = event.call == Call::ReadOnly || event.call == Call::OpenTarget ? event.number : lastLook;
                checked = event.call == Call::SyncFolder ? event.number : checked;
            }
            const int calls = static_cast<int>(quiet.calls.log.size());
            for (int number = 1 + (static_cast<int>(drive) % CALL_STEP); number <= calls; number += CALL_STEP)
            {
                SCOPED_TRACE(testing::Message() << "drive " << static_cast<int>(drive) << ", existing " << existing << ", call " << number
                                                << " of " << calls << ", replacing " << replacing);
                const bool gap = existing ? number > lastLook && number <= replacing : drive == Drive::NoRefusal && number == replacing + 1;
#ifdef Q_OS_WIN
                // Until the new file is closed, nobody else can replace it.
                const bool held = quiet.calls.log.at(static_cast<std::size_t>(number) - 1).call == Call::Links;
#else
                const bool held = false;
#endif
                if (gap || held)
                {
                    continue; // That is the gap.
                }
                Saving saving(drive);
                if (existing)
                {
                    saving.openOld();
                }
                saving.calls.before = [&](const CallEvent& event)
                {
                    if (event.number == number)
                    {
                        replaceOutside(saving.target, foreignBytes());
                    }
                };
                const auto report = saving.save();
                EXPECT_EQ(bytesOf(saving.target), foreignBytes());
                EXPECT_TRUE(report.outcome == Outcome::Conflict || report.outcome == Outcome::SavedNotAsExpected ||
                            (report.replaced() && number >= checked))
                    << Saving::describe(report);
                // The session never takes the foreign file for its own.
                saving.calls.before = {};
                saving.expectConflict(saving.save(), TargetChange::Changed, foreignBytes());
            }
        }
    }
}

TEST(NativeReplacement, CancellingCountsUntilTheNewFileIsComplete)
{
    for (const auto drive : drives())
    {
        Saving quiet(drive);
        quiet.openOld();
        quiet.expectSaved(quiet.save());
        const int synced = syncCall(quiet);
        const int calls = static_cast<int>(quiet.calls.log.size());
        for (int number = 1 + (static_cast<int>(drive) % CALL_STEP); number <= calls; number += CALL_STEP)
        {
            SCOPED_TRACE(number);
            Saving saving(drive);
            saving.openOld();
            saving.calls.before = [&](const CallEvent& event)
            {
                saving.cancelled = saving.cancelled || event.number == number;
            };
            const auto report = saving.save();
            if (number <= synced)
            {
                saving.expectNot(report, Outcome::Cancelled, oldBytes());
            }
            else
            {
                saving.expectSaved(report);
            }
        }
    }
    Saving saving;
    saving.openOld();
    saving.cancelled = true;
    saving.expectNot(saving.save(), Outcome::Cancelled, oldBytes());
    EXPECT_TRUE(saving.calls.log.empty());
}

/// Another process does the save and ends at once at each call.
TEST(NativeReplacement, AKilledProcessLeavesACompleteFile)
{
    Saving quiet;
    quiet.openOld();
    quiet.expectSaved(quiet.save());
    const int replacing = replacingCall(quiet);
    for (const bool older : {false, true})
    {
        int reached = 0;
        for (const bool before : {true, false})
        {
            for (int number = before ? 1 : CALL_STEP;; number += CALL_STEP)
            {
                SCOPED_TRACE(testing::Message() << (older ? "older calls, " : "") << (before ? "before " : "after ") << number);
                Saving saving;
                writeBytes(saving.target, oldBytes());
                QProcess child;
                child.start(QString::fromUtf8(MOTRACK_CORPUS_PROBE),
                            {"--interrupt-native-save",
                             fixture(),
                             saving.picture,
                             saving.target,
                             QString::number(number),
                             before ? "before" : "after",
                             older ? "older" : "system"});
                ASSERT_TRUE(child.waitForFinished(30000));
                ASSERT_EQ(child.exitStatus(), QProcess::NormalExit);
                if (child.exitCode() == 3)
                {
                    break; // There are not so many calls.
                }
                ASSERT_EQ(child.exitCode(), 0) << child.readAllStandardError().toStdString();
                ++reached;
                const bool old = bytesOf(saving.target) == oldBytes();
                const auto contents = motrack::readNativeContents(saving.target);
                EXPECT_TRUE(old || contents);
                if (!older)
                {
                    EXPECT_EQ(old, before ? number <= replacing : number < replacing);
                }
#ifdef Q_OS_WIN
                // The system deletes the unfinished file by itself.
                if (!older && before && number >= syncCall(quiet) && number <= keepCall(quiet))
                {
                    const auto left = saving.files();
                    EXPECT_FALSE(std::ranges::any_of(left, [](const QString& name) { return name.size() == 26; }));
                }
#endif
                if (contents)
                {
                    EXPECT_EQ(motrack::readNativeSources(saving.target).sources.size(), 1U);
                }
                // The locks of the dead process do not stay in the way.
                saving.options.expectation.nameChosen = true;
                const auto report = saving.save();
                EXPECT_EQ(report.outcome, Outcome::Saved) << Saving::describe(report);
            }
        }
        EXPECT_GT(reached, 20 / CALL_STEP);
    }
}

// ---- After the replacement

TEST(NativeReplacement, AnUnconfirmedSaveIsStillTheOneThatTheSessionKnows)
{
    Saving saving;
    saving.openOld();
    auto result = CallResult::Failed;
    saving.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
    {
        return event.call == Call::SyncFolder ? std::optional(HookedCalls::failure(result)) : std::nullopt;
    };
    const auto report = saving.save();
    saving.expectSaved(report, Outcome::SavedNotConfirmed);
    EXPECT_EQ(report.confirmation, SaveConfirmation::Failed);
    ASSERT_TRUE(report.problem);
    EXPECT_EQ(got(report.problem).step, NativeSaveStep::Confirm);
    EXPECT_EQ(got(report.problem).cause, "The test says no.");

    result = CallResult::NotSupported;
    const auto again = saving.save();
    saving.expectSaved(again);
    EXPECT_EQ(again.confirmation, SaveConfirmation::NotSupported);
    EXPECT_FALSE(again.problem);
}

/// The file itself could not be written to the drive for sure, so a folder that can is no confirmation.
TEST(NativeReplacement, ADriveWithoutSyncConfirmsNothing)
{
    Saving saving;
    saving.calls.answer = [](const CallEvent& event) -> std::optional<CallAnswer>
    {
        return event.call == Call::Sync ? std::optional(HookedCalls::failure(CallResult::NotSupported)) : std::nullopt;
    };
    const auto report = saving.save();
    saving.expectSaved(report);
    EXPECT_EQ(report.confirmation, SaveConfirmation::NotSupported);
}

/// A rename does nothing if both names are the same file.
TEST(NativeReplacement, ARenameThatDidNothingIsNoticed)
{
#ifdef Q_OS_WIN
    GTEST_SKIP() << "Nobody can make a second name for the temporary file there.";
#endif
    Saving saving;
    saving.openOld();
    QString temporary;
    saving.calls.before = [&](const CallEvent& event)
    {
        if (event.call == Call::Create && syncCall(saving) == 0)
        {
            temporary = event.path; // The last one is the real one.
        }
        if (event.call == Call::Rename && event.path == saving.target)
        {
            std::filesystem::remove(motrack::toFilesystemPath(saving.target));
            std::filesystem::create_hard_link(motrack::toFilesystemPath(temporary), motrack::toFilesystemPath(saving.target));
        }
    };
    const auto report = saving.save();
    EXPECT_EQ(report.outcome, Outcome::SavedNotAsExpected);
    EXPECT_TRUE(saving.isSaved(report));
    EXPECT_EQ(report.temporaryFile, temporary);
    EXPECT_TRUE(report.temporaryComplete);
    EXPECT_EQ(saving.files().size(), 3); // Nothing is deleted, so the record still names it.
    EXPECT_EQ(QFileInfo(report.leftoverRecord).fileName(), "My project.motrack.motrack-leftover.json");
}

TEST(NativeReplacement, AForeignFileRightAfterTheReplacementIsNoticed)
{
    for (const auto drive : drives())
    {
#ifdef Q_OS_WIN
        if (drive != Drive::ByName)
        {
            continue; // Until the new file is closed, nobody else can replace it.
        }
#endif
        SCOPED_TRACE(static_cast<int>(drive));
        Saving saving(drive);
        saving.openOld();
        const auto missing = saving.calls.answer;
        saving.calls.after = [&](const CallEvent& event)
        {
            const bool renames = event.call == Call::Rename || event.call == Call::PlainRename || event.call == Call::ByName;
            if (renames && event.path == saving.target && !missing(event))
            {
                replaceOutside(saving.target, foreignBytes());
            }
        };
        const auto report = saving.save();
        EXPECT_EQ(report.outcome, Outcome::SavedNotAsExpected);
        ASSERT_TRUE(report.problem);
        EXPECT_EQ(got(report.problem).step, NativeSaveStep::Check);
        EXPECT_EQ(bytesOf(saving.target), foreignBytes());
        saving.calls.after = {};
        saving.expectConflict(saving.save(), TargetChange::Changed, foreignBytes());
    }
}

/// Only Windows has a number that says it. Elsewhere, the test makes it up.
TEST(NativeReplacement, AWrongNumberOfLinksIsNoticed)
{
    for (const bool wrong : {false, true})
    {
        SCOPED_TRACE(wrong);
        Saving saving;
        saving.openOld();
        saving.calls.madeUpLinks = 2;
        saving.calls.after = [&](const CallEvent& event)
        {
            if (wrong && event.call == Call::Links)
            {
                saving.calls.madeUpLinks = 2;
            }
        };
        const auto report = saving.save();
        EXPECT_EQ(report.outcome, wrong ? Outcome::SavedNotAsExpected : Outcome::Saved);
        EXPECT_EQ(saving.calls.count(Call::Links), 2);
        EXPECT_TRUE(saving.isSaved(report));
    }
}

/// Between closing the new file and `MoveFileEx`, somebody can change it.
TEST(NativeReplacement, AFileThatWasClosedIsReadAgain)
{
    for (const bool damage : {false, true})
    {
        SCOPED_TRACE(damage);
        Saving saving(Drive::ByName);
        saving.openOld();
        saving.calls.after = [&](const CallEvent& event)
        {
            if (damage && event.call == Call::ByName && event.path == saving.target)
            {
                auto bytes = bytesOf(saving.target);
                const auto at = bytes.indexOf("a picture");
                ASSERT_GT(at, 0);
                bytes[at] = 'A';
                writeBytes(saving.target, bytes);
            }
        };
        const auto report = saving.save();
        EXPECT_EQ(report.outcome, damage ? Outcome::SavedNotAsExpected : Outcome::Saved) << Saving::describe(report);
    }
}

TEST(NativeReplacement, ALostAnswerIsNoFailure)
{
    for (const auto drive : drives())
    {
        SCOPED_TRACE(static_cast<int>(drive));
        Saving saving(drive);
        saving.openOld();
        // The call works, and says that it did not.
        saving.calls.loseAnswerFor = saving.target;
        saving.expectSaved(saving.save());
    }
}

// ---- What a drive can do

/// The same without identities, also if the call then says that the name is in use: only the content can tell.
TEST(NativeReplacement, ALostAnswerIsNoticedWithoutIdentities)
{
    motrack::detail::hideFileIdentities(true);
    const auto back = qScopeGuard([] { motrack::detail::hideFileIdentities(false); });
    for (const auto drive : drives())
    {
        for (const auto result : {CallResult::Failed, CallResult::Exists, CallResult::Blocked})
        {
            for (const bool existing : {true, false})
            {
                SCOPED_TRACE(testing::Message() << static_cast<int>(drive) << ' ' << static_cast<int>(result) << ' ' << existing);
                Saving saving(drive);
                if (existing)
                {
                    saving.openOld();
                }
                saving.calls.loseAnswerFor = saving.target;
                saving.calls.lostAnswer = result;
                const auto report = saving.save();
                EXPECT_EQ(report.outcome, Outcome::Saved) << Saving::describe(report);
                EXPECT_TRUE(saving.isSaved(report));
            }
        }
    }
}

/// What the next permit cancels, since an observer is a plain function.
std::atomic_bool* cancelAtPermit = nullptr;

/// On a drive without stamps, the project is read again before each try to replace by name. The student cancels directly before.
TEST(NativeReplacement, ACancelledRetryReplacesNothing)
{
    const HiddenFileIdentities hidden;
    for (const bool existing : {true, false})
    {
        SCOPED_TRACE(existing);
        Saving saving(Drive::ByName);
        if (existing)
        {
            saving.openOld();
        }
        const auto before = QFile::exists(saving.target) ? bytesOf(saving.target) : QByteArray();
        bool blocked = false;
        saving.calls.answer = [&, usual = saving.calls.answer](const CallEvent& event) -> std::optional<CallAnswer>
        {
            if (event.call == Call::ByName && event.path == saving.target && !blocked)
            {
                blocked = true;
                cancelAtPermit = &saving.cancelled;
                return HookedCalls::failure(CallResult::Exists);
            }
            return usual ? usual(event) : std::nullopt;
        };
        const ObservedProtection observed(
            [](motrack::detail::ProtectionStep step, const QString&)
            {
                if (step == motrack::detail::ProtectionStep::Checking && cancelAtPermit != nullptr)
                {
                    *std::exchange(cancelAtPermit, nullptr) = true;
                }
            });
        const auto report = saving.save();
        EXPECT_TRUE(saving.cancelled);
        EXPECT_EQ(report.outcome, Outcome::Cancelled) << Saving::describe(report);
        EXPECT_EQ(QFile::exists(saving.target) ? bytesOf(saving.target) : QByteArray(), before);
        EXPECT_TRUE(report.temporaryFile.isEmpty());
    }
}

/// The rename worked, but its answer is lost and the target cannot be recognised. So nobody may say that nothing was
/// replaced, and the next save does not take its own file for a foreign one.
TEST(NativeReplacement, AnUnknownResultIsUnclear)
{
#ifdef Q_OS_WIN
    const std::vector<Drive> some{Drive::ByName}; // Until the new file is closed, nobody else can replace it.
#else
    const auto some = drives();
#endif
    for (const auto drive : some)
    {
        for (const bool foreign : {false, true})
        {
            SCOPED_TRACE(testing::Message() << static_cast<int>(drive) << ' ' << foreign);
            Saving saving(drive);
            saving.openOld();
            saving.calls.loseAnswerFor = saving.target;
            const auto missing = saving.calls.answer;
            QByteArray written;
            saving.calls.after = [&](const CallEvent& event)
            {
                const bool renames = event.call == Call::Rename || event.call == Call::PlainRename || event.call == Call::ByName;
                if (renames && event.path == saving.target && !missing(event))
                {
                    written = bytesOf(saving.target);
                    replaceOutside(saving.target, foreignBytes());
                }
            };
            const auto report = saving.save();
            EXPECT_EQ(report.outcome, Outcome::Unclear) << Saving::describe(report);
            EXPECT_FALSE(report.conflict);
            EXPECT_EQ(got(report.problem).error, 4711);
            EXPECT_TRUE(report.temporaryFile.isEmpty());
            EXPECT_EQ(bytesOf(saving.target), foreignBytes());
            saving.calls.after = {};
            if (foreign)
            {
                saving.expectConflict(saving.save(), TargetChange::Changed, foreignBytes());
                continue;
            }
            writeBytes(saving.target, written); // Now it can be read again.
            saving.expectSaved(saving.save());
        }
    }
}

/// `ByName` has closed the file, so there is no handle any more for the ways of a new target.
TEST(NativeReplacement, AClosedFileIsOnlyMovedByItsName)
{
    Saving saving(Drive::Plain);
    saving.openOld();
    saving.options.expectation.nameChosen = true;
    const auto missing = saving.calls.answer;
    bool gone = false;
    saving.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
    {
        if (event.path != saving.target || gone)
        {
            return missing(event);
        }
        if (event.call == Call::PlainRename)
        {
            return HookedCalls::failure(CallResult::Blocked);
        }
        if (event.call == Call::ByName)
        {
            gone = true;
            std::filesystem::remove(motrack::toFilesystemPath(saving.target));
            return HookedCalls::failure(CallResult::Exists);
        }
        return missing(event);
    };
    saving.expectSaved(saving.save());
    EXPECT_TRUE(gone);
    EXPECT_EQ(saving.calls.count(Call::ByName), 2);
}

/// While it was closed, another program took its name. That file must not become the project.
TEST(NativeReplacement, AForeignFileInPlaceOfTheClosedOneIsNotMoved)
{
    Saving saving(Drive::ByName);
    saving.openOld();
    const auto missing = saving.calls.answer;
    QString temporary;
    saving.calls.before = [&](const CallEvent& event)
    {
        temporary = event.call == Call::Create ? event.path : temporary;
    };
    int tries = 0;
    saving.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
    {
        if (event.call != Call::ByName || event.path != saving.target || ++tries > 1)
        {
            return missing(event);
        }
        replaceOutside(temporary, foreignBytes());
        return HookedCalls::failure(CallResult::Exists);
    };
    const auto report = saving.save();
    EXPECT_EQ(report.outcome, Outcome::Failed);
    EXPECT_EQ(tries, 1);
    EXPECT_EQ(bytesOf(saving.target), oldBytes());
    EXPECT_EQ(bytesOf(temporary), foreignBytes());
    EXPECT_EQ(report.temporaryFile, temporary);
    EXPECT_FALSE(report.temporaryComplete);
    EXPECT_TRUE(report.temporaryUnchecked);
}

/// Reading the closed file again can take long. A target that changes meanwhile must be noticed.
TEST(NativeReplacement, TheTargetIsLookedAtAfterTheClosedFile)
{
    Saving saving(Drive::ByName);
    saving.openOld();
    const auto missing = saving.calls.answer;
    int tries = 0;
    int questions = 0;
    saving.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
    {
        return event.call == Call::ByName && event.path == saving.target && ++tries == 1
                   ? std::optional(HookedCalls::failure(CallResult::Exists))
                   : missing(event);
    };
    saving.calls.asked = [&](const QString&)
    {
        // The first question is about what the failed call did, and the second one belongs to the new reading.
        if (tries == 1 && ++questions == 2)
        {
            replaceOutside(saving.target, foreignBytes());
        }
    };
    const auto report = saving.save();
    EXPECT_GE(questions, 2);
    saving.expectConflict(report, TargetChange::Changed, foreignBytes());
}

/// Beyond MAX_PATH, Windows needs another form of the path. Otherwise a file that is there looks like a missing one.
TEST(NativeReplacement, WorksWithLongPaths)
{
    for (const auto drive : drives())
    {
        SCOPED_TRACE(static_cast<int>(drive));
        Saving saving(drive);
        const auto folder = saving.base + '/' + QString(120, 'a') + '/' + QString(120, 'b') + '/' + QString(60, 'c');
        ASSERT_TRUE(QDir().mkpath(folder));
        saving.target = folder + "/My project.motrack";
        ASSERT_GT(saving.target.size(), 300);
        for (int i = 0; i < 2; ++i)
        {
            const auto report = saving.save();
            ASSERT_EQ(report.outcome, Outcome::Saved) << Saving::describe(report);
            EXPECT_TRUE(saving.isSaved(report));
        }
        const auto content = bytesOf(saving.target);
        const auto missing = saving.calls.answer;
        saving.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
        {
            const bool renames = event.call == Call::Rename || event.call == Call::PlainRename || event.call == Call::ByName;
            return renames && event.path == saving.target && !missing(event) ? std::optional(HookedCalls::failure(CallResult::Blocked))
                                                                             : missing(event);
        };
        saving.options.sessionHasChanges = {};
        const auto report = saving.save();
        EXPECT_EQ(report.outcome, Outcome::Failed) << Saving::describe(report);
        EXPECT_EQ(bytesOf(saving.target), content);
        EXPECT_FALSE(report.temporaryFile.isEmpty());
        EXPECT_TRUE(report.temporaryComplete);
        EXPECT_FALSE(report.temporaryUnchecked);

        auto& calls = systemReplacementCalls();
        EXPECT_EQ(calls.present(report.temporaryFile), std::optional(true));
        EXPECT_EQ(calls.present(folder + "/none"), std::optional(false));
        // Not every system deletes such a path with the folder for the test.
        EXPECT_TRUE(calls.removeByName(report.temporaryFile).done());
        EXPECT_TRUE(calls.removeByName(saving.target).done());
    }
}

#ifndef Q_OS_WIN
/// A scanner blocks both the rename and the look at the file afterwards.
TEST(NativeReplacement, AClosedFileThatCannotBeReadIsReported)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "An administrator can read every file.";
    }
    for (const bool changes : {false, true})
    {
        SCOPED_TRACE(changes);
        Saving saving(Drive::ByName);
        saving.openOld();
        saving.options.sessionHasChanges = [changes]
        {
            return changes;
        };
        const auto missing = saving.calls.answer;
        QString temporary;
        saving.calls.before = [&](const CallEvent& event)
        {
            temporary = event.call == Call::Create ? event.path : temporary;
        };
        saving.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
        {
            if (event.call != Call::ByName || event.path != saving.target)
            {
                return missing(event);
            }
            EXPECT_EQ(::chmod(motrack::toFilesystemPath(temporary).c_str(), 0), 0);
            return HookedCalls::failure(CallResult::Blocked);
        };
        const auto report = saving.save();
        EXPECT_EQ(report.outcome, Outcome::Failed);
        EXPECT_EQ(report.temporaryFile, temporary);
        EXPECT_FALSE(report.temporaryComplete);
        EXPECT_TRUE(report.temporaryUnchecked);
        EXPECT_TRUE(QFileInfo::exists(temporary));
    }
}

/// The user may save there, but not list the files. That is no error of the drive.
TEST(NativeReplacement, AFolderThatCannotBeOpenedIsNotPossibleToConfirm)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "An administrator can open every folder.";
    }
    Saving saving;
    const auto folder = motrack::toFilesystemPath(saving.base + "/project");
    ASSERT_EQ(::chmod(folder.c_str(), 0300), 0);
    const auto report = saving.save();
    ASSERT_EQ(::chmod(folder.c_str(), 0700), 0);
    saving.expectSaved(report);
    EXPECT_EQ(report.confirmation, SaveConfirmation::NotPossible);
    EXPECT_FALSE(report.problem);
}
#endif

TEST(NativeReplacement, TheFirstErrorIsKept)
{
    Saving saving;
    saving.openOld();
    saving.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
    {
        return event.call == Call::Rename && event.path == saving.target ? std::optional(HookedCalls::failure(CallResult::Exists))
                                                                         : std::nullopt;
    };
    const auto report = saving.save();
    saving.expectNot(report, Outcome::Failed, oldBytes());
    EXPECT_EQ(got(report.problem).error, 4711);
    EXPECT_EQ(got(report.problem).message, "The project file could not be replaced.");
}

/// What a person runs on a USB stick.
TEST(NativeReplacement, TheDriveReportNamesEachCallAndCleansUp)
{
    QTemporaryDir folder;
    writeBytes(folder.filePath("other"), oldBytes());
    QProcess child;
    child.start(QString::fromUtf8(MOTRACK_CORPUS_PROBE), {"--drive-report", folder.path()});
    ASSERT_TRUE(child.waitForFinished(60000));
    ASSERT_EQ(child.exitCode(), 0) << child.readAllStandardError().toStdString();
    const auto text = QString::fromUtf8(child.readAllStandardOutput());
    for (const auto* const part : {"File system: ",
                                   "Turn deletion on close off",
                                   "Rename, new name in use",
                                   "Older rename",
                                   "MoveFileEx",
                                   "Sync of the folder",
                                   "Save with open reader",
                                   "The test folder is gone: yes",
                                   "END OF REPORT"})
    {
        EXPECT_TRUE(text.contains(part)) << part << '\n' << text.toStdString();
    }
    // If the program is killed, its folder can be found.
    const auto name = text.indexOf("Test folder: motrack-drive-test-");
    EXPECT_GE(name, 0);
    EXPECT_LT(name, text.indexOf("--- Single calls"));
    EXPECT_FALSE(text.contains(folder.path())); // The report can be sent to others.
    EXPECT_EQ(QDir(folder.path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot), QStringList{"other"});
}

/// The deletion on close stays on although the call says that it worked. The complete file would be gone.
TEST(NativeReplacement, ADriveThatOnlySaysThatItKeepsFilesIsNoticed)
{
    Saving saving(Drive::Windows);
    saving.openOld();
    saving.calls.keepOnlySaysSo = true;
    saving.expectSaved(saving.save());
    // The temporary file was an ordinary one then.
    EXPECT_LT(std::ranges::find(saving.calls.log, Call::Keep, &CallEvent::call)->number, syncCall(saving));
    EXPECT_EQ(saving.calls.count(Call::Keep), 1);
}

/// A virus scanner can open a new file for a moment.
TEST(NativeReplacement, ABlockedTryOfTheDriveIsRepeated)
{
    for (const int blocked : {2, 3})
    {
        SCOPED_TRACE(blocked);
        Saving saving;
        int left = blocked;
        saving.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
        {
            return event.call == Call::Rename && left-- > 0 ? std::optional(HookedCalls::failure(CallResult::Blocked)) : std::nullopt;
        };
        const auto report = saving.save();
        if (blocked == 2)
        {
            saving.expectSaved(report);
            continue;
        }
        saving.expectNot(report, Outcome::Failed, std::nullopt);
        ASSERT_TRUE(report.problem);
        EXPECT_EQ(got(report.problem).step, NativeSaveStep::Drive);
    }
}

/// `MoveFileEx` can work where a file that is open cannot be renamed.
TEST(NativeReplacement, ABlockedPlainRenameIsFollowedByTheNextWay)
{
    Saving saving(Drive::Plain);
    saving.openOld();
    const auto missing = saving.calls.answer;
    saving.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
    {
        return event.call == Call::PlainRename && event.path == saving.target ? std::optional(HookedCalls::failure(CallResult::Blocked))
                                                                              : missing(event);
    };
    saving.expectSaved(saving.save());
    EXPECT_GT(saving.calls.count(Call::ByName), 0);
}

/// On Linux and macOS, a rename takes whatever has the temporary name.
TEST(NativeReplacement, AForeignFileWithTheTemporaryNameIsNeverUsed)
{
#ifdef Q_OS_WIN
    GTEST_SKIP() << "Nobody else can replace the temporary file there.";
#endif
    Saving saving;
    saving.openOld();
    QString temporary;
    saving.calls.before = [&](const CallEvent& event)
    {
        if (event.call == Call::Create)
        {
            temporary = event.path; // The last one is the real one.
        }
        if (event.call == Call::OpenTarget && syncCall(saving) > 0)
        {
            replaceOutside(temporary, foreignBytes());
        }
    };
    const auto report = saving.save();
    EXPECT_EQ(report.outcome, Outcome::Failed);
    EXPECT_EQ(bytesOf(saving.target), oldBytes());
    EXPECT_EQ(bytesOf(temporary), foreignBytes());
    EXPECT_TRUE(report.temporaryFile.isEmpty()); // It is not ours.
    EXPECT_TRUE(report.leftoverRecord.isEmpty());
}

/// A rename that replaces a file although it must not cannot be used for a new target.
TEST(NativeReplacement, ADriveThatIgnoresTheFlagIsNoticed)
{
    Saving saving;
    saving.calls.ignoresRefusal = true;
    int renames = 0;
    saving.calls.before = [&](const CallEvent& event)
    {
        // Without the placeholder, there would be no file yet.
        if (event.call == Call::Rename && event.path == saving.target)
        {
            ++renames;
            EXPECT_TRUE(QFileInfo::exists(saving.target));
        }
    };
    saving.expectSaved(saving.save());
#ifndef Q_OS_WIN
    EXPECT_EQ(renames, 1);
#endif
}

/// Such drives give no identity and no stamp, so only the content can tell.
TEST(NativeReplacement, WorksWithoutFileIdentities)
{
    motrack::detail::hideFileIdentities(true);
    const auto back = qScopeGuard([] { motrack::detail::hideFileIdentities(false); });
    for (const auto drive : drives())
    {
        SCOPED_TRACE(static_cast<int>(drive));
        Saving saving(drive);
        saving.openOld();
        const auto report = saving.save();
        EXPECT_EQ(report.outcome, Outcome::Saved) << Saving::describe(report);
        EXPECT_TRUE(saving.isSaved(report));
        saving.calls.after = [&](const CallEvent& event)
        {
            if (syncsProject(event))
            {
                replaceOutside(saving.target, foreignBytes());
            }
        };
        const auto changed = saving.save();
        EXPECT_EQ(changed.outcome, Outcome::Conflict);
        EXPECT_EQ(bytesOf(saving.target), foreignBytes());

#ifdef Q_OS_WIN
        if (drive != Drive::ByName)
        {
            continue; // Until the new file is closed, nobody else can replace it.
        }
#endif
        saving.options.expectation.consent = {got(changed.conflict)};
        saving.calls.after = [&](const CallEvent& event)
        {
            if (event.path == saving.target && event.call != Call::OpenTarget && event.call != Call::ReadOnly &&
                !saving.calls.answer(event))
            {
                replaceOutside(saving.target, oldBytes());
            }
        };
        EXPECT_EQ(saving.save().outcome, Outcome::SavedNotAsExpected);
        EXPECT_EQ(bytesOf(saving.target), oldBytes());
    }
}

// ---- The real calls of this system

TEST(ReplacementCalls, ANewFileNeverReplacesAnother)
{
    QTemporaryDir folder;
    const auto path = folder.filePath("file");
    writeBytes(path, oldBytes());
    auto& calls = systemReplacementCalls();
    const auto existing = calls.create(path, {});
    ASSERT_FALSE(existing);
    EXPECT_EQ(existing.error().result, CallResult::Exists);
    EXPECT_FALSE(existing.error().cause.isEmpty());
    EXPECT_NE(existing.error().error, 0);
    const auto nowhere = calls.create(folder.filePath("missing/file"), {});
    ASSERT_FALSE(nowhere);
    EXPECT_NE(nowhere.error().result, CallResult::NotSupported);
    EXPECT_EQ(calls.openTarget(folder.filePath("none")).error().result, CallResult::Missing);
    EXPECT_EQ(calls.openTarget(folder.path()).error().result, CallResult::Failed);
#ifndef Q_OS_WIN
    ASSERT_TRUE(QFile::link(path, folder.filePath("link")));
    EXPECT_EQ(calls.openTarget(folder.filePath("link")).error().result, CallResult::Failed);
#endif
    EXPECT_EQ(bytesOf(path), oldBytes());
}

TEST(ReplacementCalls, RenamesReplaceOnlyIfTheyMay)
{
    auto& calls = systemReplacementCalls();
    for (const bool plain : {false, true})
    {
        if (plain && !calls.hasOlderWays())
        {
            continue;
        }
        SCOPED_TRACE(plain);
        QTemporaryDir folder;
        const auto from = folder.filePath("new");
        const auto to = folder.filePath("old");
        writeBytes(to, oldBytes());
        auto file = calls.create(from, {});
        ASSERT_TRUE(file);
        ASSERT_EQ((*file)->write("new"), 3);
        const auto rename = [&](const QString& target, IfExists exists)
        {
            return plain ? calls.plainRename(**file, from, target, exists) : calls.rename(**file, from, target, exists);
        };
        EXPECT_EQ(rename(to, IfExists::Refuse).result, CallResult::Exists);
        EXPECT_EQ(bytesOf(to), oldBytes());
        EXPECT_EQ(rename(folder.filePath("missing/new"), IfExists::Replace).done(), false);
        const auto replaced = rename(to, IfExists::Replace);
        EXPECT_TRUE(replaced.done()) << replaced.cause.toStdString();
        EXPECT_TRUE(calls.sync(**file).done());
        file->reset();
        EXPECT_EQ(bytesOf(to), "new");
        EXPECT_FALSE(QFileInfo::exists(from));
    }
}

TEST(ReplacementCalls, OnlyTheOpenFileIsDeleted)
{
    auto& calls = systemReplacementCalls();
    QTemporaryDir folder;
    const auto path = folder.filePath("new");
    const auto other = folder.filePath("other");
    writeBytes(other, oldBytes());
    auto file = calls.create(path, {});
    ASSERT_TRUE(file);
    EXPECT_EQ(calls.remove(**file, other).result, CallResult::Failed);
    EXPECT_TRUE(calls.remove(**file, path).done());
    file->reset();
    EXPECT_FALSE(QFileInfo::exists(path));
    EXPECT_EQ(bytesOf(other), oldBytes());
    EXPECT_TRUE(calls.removeByName(other).done());
    EXPECT_FALSE(QFileInfo::exists(other));
}

TEST(ReplacementCalls, AFolderThatIsNotThereIsNotConfirmed)
{
    auto& calls = systemReplacementCalls();
    QTemporaryDir folder;
#ifdef Q_OS_WIN
    EXPECT_EQ(calls.syncFolder(folder.path()).result, CallResult::NotSupported);
#else
    EXPECT_TRUE(calls.syncFolder(folder.path()).done());
    const auto missing = calls.syncFolder(folder.filePath("missing"));
    EXPECT_EQ(missing.result, CallResult::Missing);
    EXPECT_FALSE(missing.cause.isEmpty());
#endif
}

#ifdef Q_OS_WIN
/// The measured facts that the order depends on.
TEST(ReplacementCalls, DeletionOnCloseCanBeTurnedOff)
{
    auto& calls = systemReplacementCalls();
    QTemporaryDir folder;
    for (const bool keep : {false, true})
    {
        const auto path = folder.filePath(keep ? "kept" : "deleted");
        auto file = calls.create(path, {.deletedOnClose = true});
        ASSERT_TRUE(file) << file.error().cause.toStdString();
        EXPECT_EQ(calls.openTarget(path).error().result, CallResult::Blocked); // Nobody else can open it.
        if (keep)
        {
            const auto kept = calls.keep(**file);
            EXPECT_TRUE(kept.done()) << kept.cause.toStdString();
        }
        file->reset();
        EXPECT_EQ(QFileInfo::exists(path), keep);
    }
}
#endif

} // namespace
