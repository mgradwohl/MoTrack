// A save never silently replaces what another window, process or program wrote (#255).
//
// Each rule was turned off once to see that a test fails. These were not noticed:
// - Redundant, so nothing is lost without them: matching a known file by its place (sameLocalFile also compares the
//   paths); new SaveTargets and no recorded files for each opened document (callers also start with a new SaveState);
//   the comparison of a pair just before the replacement permit, which only keeps reading large files out of the
//   permit; the early refusal of links in PairTargets::requireKnown, which later steps repeat.
// - Only about time: syncLocalFile before the last comparison.
// - Not possible with the drives and rights of every test machine: a missing file only counts as absent if its folder
//   can be asked; a drive that gives no times has no stamp; another spelling of a saved file, or of one that an agreed
//   save replaces after a recovery, on a drive that ignores case; a write error of the sync before a replacement
//   (isWriteError and the flush have tests, but not that fsync reports one, nor that both writers then refuse).
// - Not tested: a protection refusal goes before a conflict that a pair has at the same time; the opened state is only
//   recorded for a source that is also a save path.

#include "filesystem_path.hpp"
#include "inspector_input.hpp"
#include "main_window.hpp"
#include "protected_originals.hpp"
#include "reduced_documents.hpp"
#include "track_edits.hpp"
#include "tracker_archive.hpp"
#include "workspace_input.hpp"
#include "workspace_window.hpp"

#include <QAction>
#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHash>
#include <QLocale>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QSignalSpy>
#include <QStatusBar>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <gtest/gtest.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace
{

using motrack::PairedSaveProgress;
using motrack::PairedSaveStatus;
using motrack::SaveOutcome;
using motrack::TargetChange;
using motrack::TargetConflict;
using motrack::TargetState;
using SaveTarget = motrack::model::SaveTarget;
using Kind = motrack::TargetState::Kind;

QString fixture(const QString& name)
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/linked-images/" + name;
}

QByteArray bytes(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

void put(const QString& path, const QByteArray& data)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size())
        throw std::runtime_error("Could not write a test file.");
}

/// Another program changes the file: still the same project, with one byte more.
void changeOutside(const QString& path)
{
    put(path, bytes(path) + '\n');
}

TargetState fileState(const QString& path)
{
    const auto contents = motrack::readFileContents(path);
    if (!contents)
        throw std::runtime_error("Could not read a test file.");
    return {.kind = Kind::File, .contents = *contents};
}

/// One session with one open source, as a window or another process has it.
class Session
{
  public:
    explicit Session(const QString& path)
    {
        auto input = motrack::prepareWorkspaceInput(path);
        const auto opened = motrack::adoptWorkspaceInput(model, input);
        source = opened.source;
        document = opened.documents.front();
    }

    void setMass(double mass)
    {
        if (!model.history(document).setPointMassValue(model.project(document), 0, mass))
            throw std::runtime_error("Could not edit the test project.");
    }

    [[nodiscard]] motrack::WorkspaceSaveRequest begin(std::vector<TargetConflict> consent = {})
    {
        auto request = model.beginSave(document, std::move(consent));
        if (!request)
            throw std::runtime_error("Expected a free save slot.");
        return *std::move(request);
    }

    /// As after a file dialog, in which the user chose this name.
    SaveOutcome nativeAs(const QString& path)
    {
        return native(path, {}, true);
    }

    SaveOutcome native(const QString& path, std::vector<TargetConflict> consent = {}, bool nameChosen = false)
    {
        auto request = begin(std::move(consent));
        request.nameChosen = nameChosen;
        const auto result = motrack::writeWorkspaceNative(request, path);
        conflicts = result.conflicts;
        return model.completeSave(request, path, result);
    }

    SaveOutcome pair(const QString& path,
                     std::vector<TargetConflict> consent = {},
                     const motrack::PairedSaveObserver& observer = {},
                     bool nameChosen = false)
    {
        auto request = begin(std::move(consent));
        request.nameChosen = nameChosen;
        last = motrack::writeWorkspacePair(request, path, observer);
        conflicts = last.conflicts;
        return model.completePairedSave(request, last);
    }

    /// The user agrees to finish the interrupted save, and then to save to `standard`, if there is one.
    SaveOutcome recover(const QString& standard = {})
    {
        auto request = model.beginRecovery(document);
        if (!request)
            throw std::runtime_error("Expected an interrupted save.");
        request->replacing = standard;
        return model.completeRecovery(*request, motrack::recoverWorkspacePair(*request));
    }

    /// The names of the files in the record of an interrupted save that this session did not start.
    [[nodiscard]] std::optional<QStringList> othersSave() const
    {
        auto files = model.documentCheckpoint(document).othersSave;
        if (files)
            for (auto& file : *files)
                file = QFileInfo(file).fileName();
        return files;
    }

    [[nodiscard]] bool modified() const
    {
        return model.isModified(source);
    }

    motrack::WorkspaceSession model;
    QUuid source;
    QUuid document;
    std::vector<TargetConflict> conflicts;
    motrack::PairedSaveResult last;
};

std::function<void(const QString&)> beforeCheck;

class SaveConflict : public testing::Test
{
  protected:
    void SetUp() override
    {
        ASSERT_TRUE(m_Directory.isValid());
        ASSERT_TRUE(QDir(m_Directory.path()).mkdir("images"));
        for (const auto& name : QDir(fixture("images")).entryList(QDir::Files))
            ASSERT_TRUE(QFile::copy(fixture("images/" + name), path("images/" + name)));
        ASSERT_TRUE(QFile::copy(fixture("linked-images.trk"), path("lab.trk")));
        ASSERT_TRUE(QFile::copy(fixture("multitab-images.trz"), path("group.trz")));
    }

    void TearDown() override
    {
        motrack::detail::setProtectionObserver(nullptr);
        beforeCheck = nullptr;
    }

    [[nodiscard]] QString path(const QString& name) const
    {
        return m_Directory.filePath(name);
    }

    /// A native project in its own file, without a Tracker file beside it.
    [[nodiscard]] QString project(const QString& name = "lab-native.motrack") const
    {
        Session source(path("lab.trk"));
        if (source.native(path(name)) != SaveOutcome::Saved)
            throw std::runtime_error("Could not prepare a native project.");
        return path(name);
    }

    [[nodiscard]] QString groupProject(const QString& name = "group-native.motrack") const
    {
        Session source(path("group.trz"));
        if (source.native(path(name)) != SaveOutcome::Saved)
            throw std::runtime_error("Could not prepare a native group.");
        return path(name);
    }

    [[nodiscard]] QStringList files() const
    {
        return QDir(m_Directory.path()).entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDir::Name);
    }

    [[nodiscard]] static double mass(const QString& native)
    {
        return motrack::test::reduced(motrack::readWorkspaceDocument(native).project).pointMasses.front().mass;
    }

    /// Runs `change` at the given check of `target` for protected originals. For a native save, the second one is when
    /// its writer starts, and the third one is the last step before the replacement. For a pair, the fourth one is.
    static void whileWriting(const QString& target, std::function<void()> change, int check = 2)
    {
        beforeCheck = [name = QFileInfo(target).fileName(), check, change = std::move(change), count = 0](const QString& file) mutable
        {
            if (QFileInfo(file).fileName() == name && ++count == check)
                change();
        };
        motrack::detail::setProtectionObserver(
            [](motrack::detail::ProtectionStep step, const QString& file)
            {
                if (step == motrack::detail::ProtectionStep::Checking)
                    beforeCheck(file);
            });
    }

    static void
    expectConflict(const Session& session, SaveTarget target, const QString& path, TargetChange change, const TargetState& found)
    {
        ASSERT_EQ(session.conflicts.size(), 1U);
        const auto& conflict = session.conflicts.front();
        EXPECT_EQ(conflict.target, target);
        EXPECT_EQ(QFileInfo(conflict.path).fileName(), QFileInfo(path).fileName());
        EXPECT_EQ(conflict.change, change);
        EXPECT_EQ(conflict.found, found);
    }

  private:
    QTemporaryDir m_Directory;
};

/// The tests with interrupted saves and with windows. CTest runs them as a group of their own.
class SaveConflictRecovery : public SaveConflict
{};

/// One experiment of an archive in a session of its own, as it is before it joins a group.
std::unique_ptr<motrack::DocumentSession>
groupMember(const QString& file, const std::shared_ptr<const motrack::TrackerArchive>& archive, const QString& name)
{
    auto document = motrack::importTrackerDocument(archive->projectPath(name));
    archive->resolveMedia(document.project, name);
    document.archivePayload = archive;
    document.archiveMember = name.toStdString();
    auto session = std::make_unique<motrack::DocumentSession>();
    session->replace(std::move(document),
                     file,
                     motrack::DocumentSourceKind::Project,
                     motrack::sourceTarget(file, QFileInfo(file).canonicalFilePath(), archive->sourceContents()));
    return session;
}

SaveOutcome saveMember(motrack::DocumentSession& session, const QString& target)
{
    const auto checkpoint = session.saveCheckpoint();
    const auto result =
        motrack::writePairedDocuments(target, session.document, session.sourcePath(), nullptr, {}, {.targets = checkpoint.targets});
    return session.completePairedSave(checkpoint, result);
}

motrack::PairedSaveResult saveGroup(motrack::ArchiveGroupSession& group, const QString& target)
{
    const auto request = group.prepareSave();
    auto result = motrack::writePairedArchiveGroup(target, request.snapshot, nullptr, {}, {.targets = request.checkpoint.group.targets});
    (void)group.completePairedSave(request.checkpoint, result);
    return result;
}

TEST_F(SaveConflict, TheLaterOfTwoSessionsIsRefusedUntilItAgreesToReplaceWhatWasFound)
{
    const auto file = project();
    Session first(file);
    Session second(file);
    first.setMass(11);
    second.setMass(22);
    ASSERT_EQ(first.native(file), SaveOutcome::Saved);
    const auto saved = bytes(file);
    const auto before = files();
    EXPECT_EQ(second.native(file), SaveOutcome::Failed);
    expectConflict(second, SaveTarget::Native, file, TargetChange::Changed, fileState(file));
    EXPECT_EQ(bytes(file), saved);
    EXPECT_EQ(files(), before);
    EXPECT_TRUE(second.modified());
    EXPECT_EQ(second.model.nativeSavePath(second.source), file);
    EXPECT_EQ(second.native(file), SaveOutcome::Failed); // Asking again changes nothing.

    // An outdated consent: the first session saved once more meanwhile.
    const auto outdated = second.conflicts;
    first.setMass(12);
    ASSERT_EQ(first.native(file), SaveOutcome::Saved);
    EXPECT_EQ(second.native(file, outdated), SaveOutcome::Failed);
    expectConflict(second, SaveTarget::Native, file, TargetChange::Changed, fileState(file));
    EXPECT_DOUBLE_EQ(mass(file), 12);

    EXPECT_EQ(second.native(file, second.conflicts), SaveOutcome::Saved);
    EXPECT_FALSE(second.modified());
    EXPECT_DOUBLE_EQ(mass(file), 22);
    // Now the first one is the later one. The second one goes on without a question.
    first.setMass(13);
    EXPECT_EQ(first.native(file), SaveOutcome::Failed);
    second.setMass(23);
    EXPECT_EQ(second.native(file), SaveOutcome::Saved);
}

TEST_F(SaveConflict, ASaveOfAnotherProcessIsNoticed)
{
    const auto file = project();
    Session session(file);
    session.setMass(11);
    QProcess child;
    child.start(QString::fromUtf8(MOTRACK_CORPUS_PROBE), {"--save-mass", file, "22"});
    ASSERT_TRUE(child.waitForFinished(30000));
    ASSERT_EQ(child.exitCode(), 0) << child.readAllStandardError().toStdString();
    EXPECT_EQ(session.native(file), SaveOutcome::Failed);
    expectConflict(session, SaveTarget::Native, file, TargetChange::Changed, fileState(file));
    EXPECT_DOUBLE_EQ(mass(file), 22);
    EXPECT_TRUE(session.modified());
}

TEST_F(SaveConflict, ReportsAChangedADeletedAndAnUnreadableFile)
{
    for (const bool group : {false, true})
    {
        SCOPED_TRACE(group);
        const auto file = group ? groupProject() : project();
        Session session(file);
        session.setMass(5);
        changeOutside(file);
        const auto changed = bytes(file);
        EXPECT_EQ(session.native(file), SaveOutcome::Failed);
        expectConflict(session, SaveTarget::Native, file, TargetChange::Changed, fileState(file));
        EXPECT_EQ(bytes(file), changed);

        ASSERT_TRUE(QFile::remove(file));
        EXPECT_EQ(session.native(file), SaveOutcome::Failed);
        expectConflict(session, SaveTarget::Native, file, TargetChange::Deleted, {.kind = Kind::Absent});
        EXPECT_FALSE(QFile::exists(file));

        // A folder cannot be read as a file, also not by an administrator.
        ASSERT_TRUE(QDir().mkdir(file));
        EXPECT_EQ(session.native(file), SaveOutcome::Failed);
        expectConflict(session, SaveTarget::Native, file, TargetChange::Unchecked, {});
        // Nobody can agree to replace something unknown.
        EXPECT_EQ(session.native(file, session.conflicts), SaveOutcome::Failed);
        expectConflict(session, SaveTarget::Native, file, TargetChange::Unchecked, {});
        EXPECT_TRUE(QFileInfo(file).isDir());
        ASSERT_TRUE(QDir().rmdir(file));

        EXPECT_TRUE(session.modified());
        EXPECT_EQ(session.native(file), SaveOutcome::Failed);
        EXPECT_EQ(session.native(file, session.conflicts), SaveOutcome::Saved); // Agreed: the file is gone.
        EXPECT_FALSE(session.modified());
    }
}

TEST_F(SaveConflict, ARefusedSaveDoesNoWork)
{
    const auto file = project();
    Session session(file);
    changeOutside(file);
    bool started = false;
    whileWriting(file, [&] { started = true; });
    EXPECT_EQ(session.native(file), SaveOutcome::Failed);
    EXPECT_FALSE(started);
    EXPECT_EQ(session.native(file, session.conflicts), SaveOutcome::Saved);
}

TEST_F(SaveConflict, ComparesAgainDirectlyBeforeTheReplacement)
{
    for (const bool group : {false, true})
    {
        for (const bool deleted : {false, true})
        {
            SCOPED_TRACE(group ? "group" : "document");
            SCOPED_TRACE(deleted);
            const auto file = group ? groupProject() : project();
            Session session(file);
            session.setMass(5);
            const auto before = files();
            whileWriting(file,
                         [&]
                         {
                             if (deleted)
                                 QFile::remove(file);
                             else
                                 put(file, "from another program");
                         });
            EXPECT_EQ(session.native(file), SaveOutcome::Failed);
            motrack::detail::setProtectionObserver(nullptr);
            ASSERT_EQ(session.conflicts.size(), 1U);
            EXPECT_EQ(session.conflicts.front().change, deleted ? TargetChange::Deleted : TargetChange::Changed);
            EXPECT_EQ(bytes(file), deleted ? QByteArray() : QByteArray("from another program"));
            auto expected = before;
            if (deleted)
                expected.removeAll(QFileInfo(file).fileName());
            EXPECT_EQ(files(), expected);
            EXPECT_TRUE(session.modified());
        }
    }
}

TEST_F(SaveConflict, ComparesAfterEverythingElseThatCanTakeTime)
{
    for (const bool group : {false, true})
    {
        for (const bool replaced : {false, true})
        {
            SCOPED_TRACE(group);
            SCOPED_TRACE(replaced);
            const auto file = group ? groupProject() : project();
            Session session(file);
            session.setMass(5);
            const auto other = QByteArray(bytes(file).size(), 'x'); // The size says nothing.
            const auto change = [&]
            {
                if (replaced)
                {
                    put(path("theirs"), other);
                    std::filesystem::rename(motrack::toFilesystemPath(path("theirs")), motrack::toFilesystemPath(file));
                    return;
                }
                QTest::qSleep(50); // Longer than the steps of the drive's clock.
                put(file, other);
            };
            whileWriting(file, change, 3);
            EXPECT_EQ(session.native(file), SaveOutcome::Failed);
            motrack::detail::setProtectionObserver(nullptr);
            expectConflict(session, SaveTarget::Native, file, TargetChange::Changed, fileState(file));
            EXPECT_EQ(bytes(file), other);
        }
    }
}

TEST_F(SaveConflict, BothFilesOfAPairAreComparedAfterTheLastStepBeforeAReplacement)
{
    const auto standard = path("lab.trk");
    const auto native = path("lab.motrack");
    double edited = 10;
    for (const auto& target : {standard, native})
    {
        SCOPED_TRACE(target.toStdString());
        Session session(standard);
        ASSERT_EQ(session.pair(standard), SaveOutcome::Saved);
        session.setMass(++edited);
        const auto kept = std::pair(bytes(standard), bytes(native));
        const auto before = files();
        whileWriting(standard, [&] { changeOutside(target); }, 4);
        EXPECT_EQ(session.pair(standard), SaveOutcome::Failed);
        motrack::detail::setProtectionObserver(nullptr);
        expectConflict(
            session, target == standard ? SaveTarget::Tracker : SaveTarget::Native, target, TargetChange::Changed, fileState(target));
        EXPECT_EQ(bytes(standard), target == standard ? kept.first + '\n' : kept.first);
        EXPECT_EQ(bytes(native), target == native ? kept.second + '\n' : kept.second);
        EXPECT_EQ(files(), before);
        // And once more before the second replacement. The first one is done, so this is an interrupted save.
        EXPECT_EQ(session.pair(standard, session.conflicts), SaveOutcome::Saved);
        session.setMass(++edited);
        whileWriting(native, [&] { changeOutside(native); }, 4);
        EXPECT_EQ(session.pair(standard), SaveOutcome::Partial);
        motrack::detail::setProtectionObserver(nullptr);
        EXPECT_TRUE(bytes(native).endsWith('\n'));
        ASSERT_TRUE(QFile::remove(session.last.recoveryPath));
        ASSERT_TRUE(QFile::remove(native));
    }
}

TEST_F(SaveConflictRecovery, TheNewContentOfASaveIsNoChangeBySomebodyElse)
{
    const auto standard = path("lab.trk");
    Session session(standard);
    ASSERT_EQ(session.pair(standard), SaveOutcome::Saved);
    const auto stage = [&]
    {
        const auto stages = QDir(path({})).entryList({".motrack-stage-*.trk"}, QDir::Files | QDir::Hidden);
        return stages.size() == 1 ? bytes(path(stages.front())) : QByteArray("no prepared file");
    };
    session.setMass(6);
    EXPECT_EQ(session.pair(standard,
                           {},
                           [&](auto progress)
                           {
                               if (progress == PairedSaveProgress::NativePrepared)
                                   put(standard, stage());
                           }),
              SaveOutcome::Saved);
    session.setMass(7);
    whileWriting(standard, [&] { put(standard, stage()); }, 4);
    EXPECT_EQ(session.pair(standard), SaveOutcome::Partial); // Too late to go on, but there is nothing to ask.
    motrack::detail::setProtectionObserver(nullptr);
    EXPECT_TRUE(session.conflicts.empty());
    EXPECT_EQ(session.recover(), SaveOutcome::Recovered);
    EXPECT_DOUBLE_EQ(mass(path("lab.motrack")), 7);
}

TEST_F(SaveConflict, AStampSavesReadingAFileAgainAndChangesWithIt)
{
    const auto file = path("data.bin");
    put(file, "first");
    const auto modified = QDateTime::fromSecsSinceEpoch(1700000000);
    const auto write = [&](const QByteArray& data)
    {
        QFile other(file);
        return other.open(QIODevice::ReadWrite) && other.write(data) == data.size() && other.flush() &&
               other.setFileTime(modified, QFileDevice::FileModificationTime);
    };
    ASSERT_TRUE(write("first"));
    const auto reading = motrack::readTarget(file);
    EXPECT_EQ(reading.state, fileState(file));
    if (!reading.stamp)
        GTEST_SKIP() << "This drive gives no complete stamp.";
    EXPECT_EQ(reading.stamp, motrack::localFileStamp(file));
    // Wrong contents with the right stamp show that the file is not read.
    auto marked = reading;
    marked.state.contents.sha256 = "marked";
    EXPECT_EQ(motrack::currentReading(file, marked).state, marked.state);
    marked.stamp.reset();
    EXPECT_EQ(motrack::currentReading(file, marked).state, reading.state);

    // The same size and the same modification time, set back by the other program.
    QTest::qSleep(50);
    ASSERT_TRUE(write("other"));
    const auto stamp = motrack::localFileStamp(file);
    ASSERT_TRUE(stamp);
    EXPECT_EQ(stamp->modified, reading.stamp->modified);
    EXPECT_NE(stamp->changed, reading.stamp->changed);
    EXPECT_EQ(motrack::currentReading(file, reading).state, fileState(file));
    EXPECT_NE(motrack::currentReading(file, reading).state, reading.state);
    // Each of the other values.
    put(path("second.bin"), "longer than the first");
    const auto second = motrack::localFileStamp(path("second.bin"));
    ASSERT_TRUE(second);
    EXPECT_EQ(stamp->size, 5);
    EXPECT_EQ(second->size, 21);
    EXPECT_NE(stamp->identity, second->identity);
    EXPECT_EQ(stamp->identity, motrack::localFileIdentity(file));
    EXPECT_NE(stamp->modified, second->modified);

    ASSERT_TRUE(QFile::remove(file));
    EXPECT_EQ(motrack::currentReading(file, reading).state.kind, Kind::Absent);
    EXPECT_FALSE(motrack::localFileStamp(file));
    EXPECT_FALSE(motrack::localFileStamp(path("images"))); // A folder is no target.
    const std::atomic_bool cancelled{true};
    put(file, "again");
    EXPECT_EQ(motrack::currentReading(file, reading, &cancelled).state.kind, Kind::Unchecked);
}

TEST_F(SaveConflict, AFileThatChangesWhileItIsReadHasNoStampAndIsNotTrusted)
{
    const auto file = path("data.bin");
    put(file, QByteArray(qsizetype{16} * 1024 * 1024, 'x')); // Reading this takes much longer than one change.
    if (!motrack::localFileStamp(file))
        GTEST_SKIP() << "This drive gives no complete stamp.";
    std::atomic_bool stop{false};
    std::atomic_int changes{0};
    std::thread writer(
        [&]
        {
            while (!stop)
            {
                // It grows each time, so its stamp changes also if the clock of the drive does not.
                QFile other(file);
                if (other.open(QIODevice::Append) && other.write("a") == 1)
                    ++changes;
                other.close();
            }
        });
    const auto started = QTest::qWaitFor([&] { return changes > 0; });
    const auto reading = motrack::readTarget(file);
    const auto current = motrack::currentReading(file, {});
    stop = true;
    writer.join();
    ASSERT_TRUE(started);
    EXPECT_FALSE(reading.stamp);
    EXPECT_EQ(current.state.kind, Kind::Unchecked);
    EXPECT_EQ(motrack::currentReading(file, reading).state, fileState(file)); // It has come to rest.
}

TEST_F(SaveConflict, AFileBeyondTheLimitOfARecoveryRecordIsNotReplacedByAPair)
{
    const auto standard = path("lab.trk");
    Session session(standard);
    put(standard, QByteArray(qsizetype{33} * 1024 * 1024, 'x'));
    ASSERT_EQ(session.pair(standard), SaveOutcome::Failed);
    ASSERT_EQ(session.conflicts.size(), 1U);
    const auto before = files();
    bool prepared = false;
    EXPECT_EQ(session.pair(standard, session.conflicts, [&](auto) { prepared = true; }), SaveOutcome::Failed);
    EXPECT_FALSE(prepared);
    EXPECT_TRUE(session.last.recoveryPath.isEmpty());
    EXPECT_EQ(files(), before);
}

TEST_F(SaveConflict, AConsentIsOutdatedByAChangeDuringItsOwnSave)
{
    const auto file = project();
    Session session(file);
    session.setMass(5);
    changeOutside(file);
    ASSERT_EQ(session.native(file), SaveOutcome::Failed);
    whileWriting(file, [&] { changeOutside(file); });
    EXPECT_EQ(session.native(file, session.conflicts), SaveOutcome::Failed);
    expectConflict(session, SaveTarget::Native, file, TargetChange::Changed, fileState(file));
}

TEST_F(SaveConflict, AFileThatCouldNotBeReadWhenItWasOpenedIsUncheckedButCanBeAgreedTo)
{
    const auto file = project();
    auto document = motrack::readWorkspaceDocument(file);
    motrack::DocumentSession session;
    session.replace(std::move(document), file, motrack::DocumentSourceKind::Project, motrack::KnownTarget{.path = file, .place = file});
    const auto save = [&](const std::vector<TargetConflict>& consent)
    {
        return motrack::writeNativeDocument(
            file, session.document, nullptr, {}, {.targets = session.saveCheckpoint().targets, .consent = consent});
    };
    const auto refused = save({});
    ASSERT_EQ(refused.conflicts.size(), 1U);
    EXPECT_FALSE(refused.saved);
    EXPECT_EQ(refused.conflicts.front().change, TargetChange::Unchecked);
    EXPECT_EQ(refused.conflicts.front().found, fileState(file)); // It can be read now, so this is a state to agree to.
    EXPECT_TRUE(save(refused.conflicts).saved);

    // "Could not be checked" twice is not the same state twice.
    const auto folder = path("folder.motrack");
    ASSERT_TRUE(QDir().mkdir(folder));
    const auto targets = std::make_shared<motrack::SaveTargets>();
    targets->add(SaveTarget::Native, {.path = folder, .place = folder});
    const auto again = motrack::writeNativeDocument(folder, session.document, nullptr, {}, {.targets = targets, .consent = {}});
    ASSERT_EQ(again.conflicts.size(), 1U);
    EXPECT_EQ(again.conflicts.front().change, TargetChange::Unchecked);
}

TEST_F(SaveConflict, ALateSaveOfAClosedProjectDoesNotCountForTheNextOne)
{
    const auto file = project();
    motrack::DocumentSession session;
    const auto open = [&]
    {
        const auto state = motrack::readSourceTarget(file, file);
        session.replace(motrack::readWorkspaceDocument(file), file, motrack::DocumentSourceKind::Project, state);
    };
    open();
    auto document = session.document;
    const auto late = session.saveCheckpoint();
    open();
    motrack::TrackEdits edits;
    ASSERT_TRUE(edits.setPointMassValue(document.project, 0, 9));
    ASSERT_TRUE(motrack::writeNativeDocument(file, document, nullptr, {}, {.targets = late.targets, .consent = {}}).saved);
    const auto next =
        motrack::writeNativeDocument(file, session.document, nullptr, {}, {.targets = session.saveCheckpoint().targets, .consent = {}});
    EXPECT_FALSE(next.saved);
    EXPECT_EQ(next.conflicts.size(), 1U);
}

TEST_F(SaveConflict, APairChecksBothFilesBeforeItReplacesOne)
{
    const auto standard = path("lab.trk");
    const auto native = path("lab.motrack");
    for (const bool changeStandard : {false, true})
    {
        for (const bool changeNative : {false, true})
        {
            if (!changeStandard && !changeNative)
                continue;
            SCOPED_TRACE(changeStandard);
            SCOPED_TRACE(changeNative);
            Session session(standard);
            session.setMass(5);
            ASSERT_EQ(session.pair(standard), SaveOutcome::Saved);
            session.setMass(6);
            if (changeStandard)
                changeOutside(standard);
            if (changeNative)
                changeOutside(native);
            const auto bytesBefore = std::pair(bytes(standard), bytes(native));
            const auto before = files();
            EXPECT_EQ(session.pair(standard), SaveOutcome::Failed);
            EXPECT_EQ(session.last.status, PairedSaveStatus::Failed);
            const auto conflicts = session.conflicts;
            ASSERT_EQ(conflicts.size(), (changeStandard ? 1U : 0U) + (changeNative ? 1U : 0U)); // All of them at once.
            EXPECT_EQ(conflicts.front().target, changeStandard ? SaveTarget::Tracker : SaveTarget::Native);
            EXPECT_EQ(conflicts.back().target, changeNative ? SaveTarget::Native : SaveTarget::Tracker);
            EXPECT_EQ(std::pair(bytes(standard), bytes(native)), bytesBefore);
            EXPECT_EQ(files(), before);
            EXPECT_TRUE(session.modified());
            EXPECT_TRUE(session.model.recoveryPath(session.source).isEmpty());
            if (conflicts.size() == 2)
            {
                EXPECT_EQ(session.pair(standard, {conflicts.front()}), SaveOutcome::Failed); // Consent for only one.
                EXPECT_EQ(session.conflicts.size(), 2U);
            }
            EXPECT_EQ(session.pair(standard, conflicts), SaveOutcome::Saved);
            EXPECT_FALSE(session.modified());
            EXPECT_DOUBLE_EQ(mass(native), 6);
        }
    }
}

TEST_F(SaveConflict, ASecondWindowCannotReplaceTheFirstPairOfAnImportedProject)
{
    for (const QString name : {"lab", "group"})
    {
        SCOPED_TRACE(name.toStdString());
        const auto standard = path(name == "lab" ? "lab.trk" : "group.trz");
        Session first(standard);
        Session second(standard);
        first.setMass(11);
        second.setMass(22);
        ASSERT_EQ(first.pair(standard), SaveOutcome::Saved);
        const auto saved = std::pair(bytes(standard), bytes(path(name + ".motrack")));
        EXPECT_EQ(second.pair(standard), SaveOutcome::Failed);
        expectConflict(second, SaveTarget::Tracker, standard, TargetChange::Changed, fileState(standard));
        EXPECT_EQ(std::pair(bytes(standard), bytes(path(name + ".motrack"))), saved);
        EXPECT_EQ(second.pair(standard, second.conflicts), SaveOutcome::Saved);
        EXPECT_EQ(first.pair(standard), SaveOutcome::Failed);
        EXPECT_EQ(first.conflicts.size(), 2U);
    }
}

TEST_F(SaveConflict, AChangeWhileAPairIsPreparedLeavesNoRecordAndNoPreparedFiles)
{
    const auto standard = path("lab.trk");
    const auto native = path("lab.motrack");
    Session session(standard);
    ASSERT_EQ(session.pair(standard), SaveOutcome::Saved);
    session.setMass(10);
    const auto before = files();
    using enum PairedSaveProgress;
    for (const auto moment : {StandardPrepared, NativePrepared, RecoveryRecorded})
    {
        for (const auto& target : {standard, native})
        {
            for (const int change : {0, 1, 2})
            {
                SCOPED_TRACE(static_cast<int>(moment));
                SCOPED_TRACE(target.toStdString());
                SCOPED_TRACE(change);
                const auto kept = bytes(target);
                bool disturbed = false;
                const auto disturb = [&](PairedSaveProgress progress)
                {
                    if (progress != moment)
                        return;
                    disturbed = true;
                    QFile::remove(target);
                    if (change == 1)
                        put(target, "from another program");
                    if (change == 2)
                        QDir().mkdir(target);
                };
                EXPECT_EQ(session.pair(standard, {}, disturb), SaveOutcome::Failed);
                ASSERT_TRUE(disturbed); // So the save has begun: the known file of the last case was back.
                EXPECT_EQ(session.last.status, PairedSaveStatus::Failed);
                ASSERT_EQ(session.conflicts.size(), 1U);
                EXPECT_EQ(session.conflicts.front().target, target == standard ? SaveTarget::Tracker : SaveTarget::Native);
                EXPECT_EQ(session.conflicts.front().change,
                          change == 0   ? TargetChange::Deleted
                          : change == 1 ? TargetChange::Changed
                                        : TargetChange::Unchecked);
                EXPECT_TRUE(session.modified());
                EXPECT_TRUE(session.model.recoveryPath(session.source).isEmpty());
                auto expected = before;
                if (change != 1)
                    expected.removeAll(QFileInfo(target).fileName());
                EXPECT_EQ(files(), expected);
                if (change == 2)
                    ASSERT_TRUE(QDir().rmdir(target));
                put(target, kept);
            }
        }
    }
    EXPECT_EQ(session.pair(standard), SaveOutcome::Saved);
}

TEST_F(SaveConflictRecovery, AChangeBetweenTheTwoReplacementsStaysAnInterruptedSave)
{
    const auto standard = path("lab.trk");
    const auto native = path("lab.motrack");
    Session session(standard);
    ASSERT_EQ(session.pair(standard), SaveOutcome::Saved);
    const auto known = bytes(native);
    session.setMass(6);
    EXPECT_EQ(session.pair(standard,
                           {},
                           [&](auto progress)
                           {
                               if (progress == PairedSaveProgress::StandardSaved)
                                   changeOutside(native);
                           }),
              SaveOutcome::Partial);
    EXPECT_EQ(session.last.status, PairedSaveStatus::RecoveryRequired);
    EXPECT_TRUE(session.conflicts.empty()); // One file was replaced, so this is no refused save.
    EXPECT_EQ(session.recover(), SaveOutcome::Partial);
    put(native, known);
    EXPECT_EQ(session.recover(), SaveOutcome::Recovered);
    EXPECT_EQ(session.pair(standard), SaveOutcome::Saved);
}

TEST_F(SaveConflict, APairWhoseTrackerFileStaysTheSameReplacedNothingUntilItsNativeFileIs)
{
    const auto standard = path("lab.trk");
    const auto native = path("lab.motrack");
    for (const auto moment : {PairedSaveProgress::RecoveryRecorded, PairedSaveProgress::StandardSaved})
    {
        SCOPED_TRACE(static_cast<int>(moment));
        Session session(standard);
        ASSERT_EQ(session.pair(standard), SaveOutcome::Saved);
        const auto same = bytes(standard);
        ASSERT_EQ(session.pair(standard), SaveOutcome::Saved);
        ASSERT_EQ(bytes(standard), same);
        put(native, "not the native file"); // So that it must be replaced, after an agreement.
        ASSERT_EQ(session.pair(standard), SaveOutcome::Failed);
        const auto before = files();
        EXPECT_EQ(session.pair(standard,
                               session.conflicts,
                               [&](auto progress)
                               {
                                   if (progress == moment)
                                       changeOutside(native);
                               }),
                  SaveOutcome::Failed);
        EXPECT_FALSE(session.last.standardCurrent);
        expectConflict(session, SaveTarget::Native, native, TargetChange::Changed, fileState(native));
        EXPECT_EQ(files(), before);
        ASSERT_TRUE(QFile::remove(native));
    }
}

TEST_F(SaveConflict, SaveTrackerProjectChecksTheNativeFileOfTheSession)
{
    const auto native = project("experiment.motrack");
    const auto standard = path("experiment.trk");
    Session session(native);
    session.setMass(6);
    changeOutside(native);
    EXPECT_EQ(session.pair(standard), SaveOutcome::Failed);
    expectConflict(session, SaveTarget::Native, native, TargetChange::Changed, fileState(native));
    EXPECT_FALSE(QFile::exists(standard));
    EXPECT_TRUE(session.model.standardSavePath(session.source).isEmpty());
    EXPECT_EQ(session.pair(standard, session.conflicts), SaveOutcome::Saved);
    ASSERT_TRUE(QFile::remove(standard));
    EXPECT_EQ(session.pair(standard), SaveOutcome::Failed);
    expectConflict(session, SaveTarget::Tracker, standard, TargetChange::Deleted, {.kind = Kind::Absent});
}

TEST_F(SaveConflict, SavingAgainMovingBetweenPathsAndTouchingFilesAreNoChanges)
{
    for (const bool group : {false, true})
    {
        SCOPED_TRACE(group);
        const auto file = group ? groupProject("a.motrack") : project("a.motrack");
        const auto other = path("b.motrack");
        Session session(file);
        session.setMass(5);
        EXPECT_EQ(session.native(file), SaveOutcome::Saved);
        EXPECT_EQ(session.native(file), SaveOutcome::Saved);
        put(file, bytes(file)); // The same content, with a new time.
        QFile touched(file);
        ASSERT_TRUE(touched.open(QIODevice::ReadWrite));
        ASSERT_TRUE(touched.setFileTime(QDateTime::currentDateTime().addDays(-3), QFileDevice::FileModificationTime));
        touched.close();
        EXPECT_EQ(session.native(file), SaveOutcome::Saved);

        // Save As over a file that the session does not know, after the question of the file dialog.
        put(other, "unrelated");
        EXPECT_EQ(session.native(other), SaveOutcome::Saved);
        EXPECT_EQ(session.native(other), SaveOutcome::Saved);
        // Back to the first file, which nobody changed.
        EXPECT_EQ(session.nativeAs(file), SaveOutcome::Saved);
        EXPECT_EQ(session.nativeAs(other), SaveOutcome::Saved);
        // Save As to the current path is checked.
        changeOutside(other);
        EXPECT_EQ(session.native(other), SaveOutcome::Failed);
        ASSERT_TRUE(QFile::remove(other));
    }
}

TEST_F(SaveConflict, SaveAsBackToAnEarlierFileChecksIt)
{
    const auto file = project("a.motrack");
    const auto other = path("b.motrack");
    Session session(file);
    const auto first = session.begin();
    const auto queued = session.begin(); // A save of the session's own file, from before the Save As ended.
    ASSERT_TRUE(motrack::writeWorkspaceNative(first, other).saved);
    put(file, "somebody else's work");
    const auto refused = motrack::writeWorkspaceNative(queued, file);
    EXPECT_FALSE(refused.saved);
    EXPECT_EQ(refused.conflicts.size(), 1U);
    EXPECT_EQ(session.model.completeSave(first, other, {.saved = true, .observation = 1}), SaveOutcome::Saved);
    EXPECT_EQ(session.model.completeSave(queued, file, refused), SaveOutcome::Failed);

    EXPECT_EQ(session.nativeAs(file), SaveOutcome::Failed);
    expectConflict(session, SaveTarget::Native, file, TargetChange::Changed, fileState(file));
    EXPECT_EQ(bytes(file), "somebody else's work");
    EXPECT_EQ(session.native(file, session.conflicts, true), SaveOutcome::Saved);

    // The same for a pair.
    Session pair(path("lab.trk"));
    ASSERT_EQ(pair.pair(path("lab.trk")), SaveOutcome::Saved);
    ASSERT_EQ(pair.pair(path("moved.trk")), SaveOutcome::Saved);
    changeOutside(path("lab.motrack"));
    EXPECT_EQ(pair.pair(path("lab.trk"), {}, {}, true), SaveOutcome::Failed);
    expectConflict(pair, SaveTarget::Native, path("lab.motrack"), TargetChange::Changed, fileState(path("lab.motrack")));
}

TEST_F(SaveConflict, ANameChosenInADialogMayBeThatOfADeletedFile)
{
    const auto file = project();
    Session session(file);
    ASSERT_TRUE(QFile::remove(file));
    EXPECT_EQ(session.native(file), SaveOutcome::Failed); // A plain Save says that the file is gone.
    EXPECT_EQ(session.nativeAs(file), SaveOutcome::Saved);
    ASSERT_TRUE(QFile::remove(file));
    ASSERT_TRUE(QDir().mkdir(file));
    EXPECT_EQ(session.nativeAs(file), SaveOutcome::Failed);
    expectConflict(session, SaveTarget::Native, file, TargetChange::Unchecked, {});

    const auto standard = path("lab.trk");
    Session pair(standard);
    ASSERT_EQ(pair.pair(standard), SaveOutcome::Saved);
    ASSERT_TRUE(QFile::remove(standard));
    ASSERT_TRUE(QFile::remove(path("lab.motrack")));
    EXPECT_EQ(pair.pair(standard), SaveOutcome::Failed);
    EXPECT_EQ(pair.pair(standard, {}, {}, true), SaveOutcome::Saved);
    ASSERT_TRUE(QFile::remove(standard));
    changeOutside(path("lab.motrack"));
    EXPECT_EQ(pair.pair(standard, {}, {}, true), SaveOutcome::Failed);
}

TEST_F(SaveConflict, PairsAndNativeCopiesOfOneSessionAreNoConflicts)
{
    for (const QString name : {"lab", "group"})
    {
        SCOPED_TRACE(name.toStdString());
        const QString suffix = name == "lab" ? ".trk" : ".trz";
        Session session(path(name + suffix));
        session.setMass(5);
        EXPECT_EQ(session.pair(path(name + suffix)), SaveOutcome::Saved);
        EXPECT_EQ(session.pair(path(name + suffix)), SaveOutcome::Saved);
        EXPECT_EQ(session.pair(path("moved" + suffix)), SaveOutcome::Saved);
        EXPECT_EQ(session.native(path("copy.motrack")), SaveOutcome::Saved);
        session.setMass(6);
        EXPECT_EQ(session.native(path("moved.motrack")), SaveOutcome::Saved);
        EXPECT_EQ(session.pair(path("moved" + suffix)), SaveOutcome::Saved);
        EXPECT_EQ(session.pair(path(name + suffix)), SaveOutcome::Saved);
        EXPECT_FALSE(session.modified());
    }
}

TEST_F(SaveConflict, ASaveThatWaitsBehindAnotherOneOfItsSessionSeesWhatThatOneWrote)
{
    const auto file = groupProject();
    Session session(file);
    session.setMass(5);
    const auto first = session.begin();
    session.setMass(6);
    const auto second = session.begin(); // As from another tab of the group, before the first one has ended.
    const auto written = motrack::writeWorkspaceNative(first, file);
    const auto writtenAgain = motrack::writeWorkspaceNative(second, file);
    EXPECT_TRUE(written.saved);
    EXPECT_TRUE(writtenAgain.saved);
    EXPECT_TRUE(writtenAgain.conflicts.empty());
    EXPECT_EQ(session.model.completeSave(second, file, writtenAgain), SaveOutcome::Saved);
    EXPECT_EQ(session.model.completeSave(first, file, written), SaveOutcome::Superseded);
    EXPECT_EQ(session.native(file), SaveOutcome::Saved);
}

TEST_F(SaveConflict, ARestoredExperimentStillKnowsItsFile)
{
    for (const bool group : {false, true})
    {
        SCOPED_TRACE(group);
        const auto file = group ? groupProject() : project();
        Session session(file);
        session.setMass(5);
        ASSERT_EQ(session.native(file), SaveOutcome::Saved);
        session.setMass(6);
        session.model.hideDocument(session.document);
        ASSERT_TRUE(session.model.restoreSavedDocument(session.document));
        session.setMass(7);
        EXPECT_EQ(session.native(file), SaveOutcome::Saved);
        changeOutside(file);
        EXPECT_EQ(session.native(file), SaveOutcome::Failed);
    }
}

TEST_F(SaveConflict, LinksAndOtherSpellingsNameTheSameFile)
{
    const auto file = project();
    ASSERT_TRUE(QDir(path({})).mkdir("sub"));
    const auto spelled = path("sub/../lab-native.motrack");
    Session session(spelled);
    session.setMass(5);
    EXPECT_EQ(session.native(file), SaveOutcome::Saved);
    EXPECT_EQ(session.native(spelled), SaveOutcome::Saved);
    changeOutside(file);
    EXPECT_EQ(session.native(spelled), SaveOutcome::Failed);
    EXPECT_EQ(session.native(spelled, session.conflicts), SaveOutcome::Saved);
    ASSERT_TRUE(QFile::remove(file));
    EXPECT_EQ(session.native(file), SaveOutcome::Failed); // Also when there is no file left to compare with.
    EXPECT_EQ(session.native(file, session.conflicts), SaveOutcome::Saved);

    // Where names ignore case, another spelling is the same file and must be checked too.
    const auto upper = path("LAB-NATIVE.motrack");
    if (QFile::exists(upper))
    {
        EXPECT_EQ(session.native(upper), SaveOutcome::Saved);
        changeOutside(file);
        EXPECT_EQ(session.native(upper), SaveOutcome::Failed);
        EXPECT_EQ(session.native(upper, session.conflicts), SaveOutcome::Saved);
    }

    std::error_code error;
    const auto link = path("link.motrack");
    std::filesystem::create_symlink(motrack::toFilesystemPath(file), motrack::toFilesystemPath(link), error);
    if (error)
        GTEST_SKIP() << "This system does not allow links: " << error.message();
    Session linked(link);
    linked.setMass(6);
    EXPECT_EQ(linked.native(link), SaveOutcome::Saved);
    EXPECT_EQ(linked.native(file), SaveOutcome::Saved);
    EXPECT_EQ(linked.native(link), SaveOutcome::Saved);
    EXPECT_TRUE(QFileInfo(link).isSymLink());
    changeOutside(file);
    EXPECT_EQ(linked.native(link), SaveOutcome::Failed);
    EXPECT_EQ(linked.native(link, linked.conflicts), SaveOutcome::Saved);
    // The link leads to another file now, which this session never opened. The first file keeps its state.
    const auto unrelated = path("unrelated.motrack");
    put(unrelated, "unrelated");
    ASSERT_TRUE(QFile::remove(link));
    std::filesystem::create_symlink(motrack::toFilesystemPath(unrelated), motrack::toFilesystemPath(link), error);
    ASSERT_FALSE(error);
    EXPECT_EQ(linked.native(link), SaveOutcome::Failed);
    EXPECT_EQ(bytes(unrelated), "unrelated");
    linked.setMass(7);
    EXPECT_EQ(linked.native(link, linked.conflicts), SaveOutcome::Saved);
    EXPECT_EQ(linked.native(link), SaveOutcome::Saved);
    put(unrelated, bytes(file)); // What the session wrote to the first file is no known content of this one.
    EXPECT_EQ(linked.native(link), SaveOutcome::Failed);
    changeOutside(file);
    EXPECT_EQ(linked.native(file), SaveOutcome::Failed);
}

TEST_F(SaveConflict, ASecondNameOfTheSameFileIsCheckedToo)
{
    const auto file = project();
    const auto second = path("second-name.motrack");
    std::error_code error;
    std::filesystem::create_hard_link(motrack::toFilesystemPath(file), motrack::toFilesystemPath(second), error);
    if (error)
        GTEST_SKIP() << "This file system has no hard links: " << error.message();
    Session session(file);
    changeOutside(second); // In place, so both names still lead to one file.
    ASSERT_EQ(bytes(file), bytes(second));
    EXPECT_EQ(session.native(second), SaveOutcome::Failed);
}

TEST_F(SaveConflict, AConsentIsForOneFile)
{
    const TargetState found{.kind = Kind::File, .contents = {.size = 1, .sha256 = "x"}};
    const TargetConflict conflict{.target = SaveTarget::Native, .path = "/a", .change = TargetChange::Changed, .found = found};
    EXPECT_TRUE(motrack::consented({}, {}));
    EXPECT_TRUE(motrack::consented({conflict}, {.consent = {conflict}}));
    auto other = conflict;
    other.path = "/b";
    EXPECT_FALSE(motrack::consented({conflict}, {.consent = {other}}));
    other = conflict;
    other.target = SaveTarget::Tracker;
    EXPECT_FALSE(motrack::consented({conflict}, {.consent = {other}}));
}

TEST_F(SaveConflictRecovery, AnInterruptedSaveOfTheSessionIsNoChangeAfterItWasFinished)
{
    using enum PairedSaveProgress;
    const auto standard = path("lab.trk");
    for (const auto moment : {RecoveryRecorded, StandardSaved, NativeSaved})
    {
        for (const bool byAnother : {false, true})
        {
            SCOPED_TRACE(static_cast<int>(moment));
            SCOPED_TRACE(byAnother);
            Session session(standard);
            session.setMass(5);
            ASSERT_EQ(session.pair(standard), SaveOutcome::Saved);
            session.setMass(6);
            ASSERT_EQ(session.pair(standard,
                                   {},
                                   [&](auto progress)
                                   {
                                       if (progress == moment)
                                           throw std::runtime_error("Interrupted.");
                                   }),
                      SaveOutcome::Partial);
            if (byAnother)
                ASSERT_EQ(motrack::recoverPairedDocuments(session.last.recoveryPath).status, PairedSaveStatus::Saved);
            ASSERT_EQ(session.recover(), SaveOutcome::Recovered);
            EXPECT_EQ(session.pair(standard), SaveOutcome::Saved);
            EXPECT_FALSE(session.modified());
            session.setMass(7);
            changeOutside(path("lab.motrack"));
            EXPECT_EQ(session.pair(standard), SaveOutcome::Failed);
            EXPECT_EQ(session.conflicts.size(), 1U);
            ASSERT_TRUE(QFile::remove(path("lab.motrack")));
        }
    }
}

TEST_F(SaveConflictRecovery, AnInterruptedSaveThatIsGivenUpLeavesKnownFiles)
{
    // Save As over a pair that the session does not know. It is interrupted, and someone removes its record.
    const auto standard = path("other.trk");
    put(standard, bytes(path("lab.trk")));
    put(path("other.motrack"), "unrelated");
    Session session(path("lab.trk"));
    ASSERT_EQ(session.pair(standard,
                           {},
                           [](auto progress)
                           {
                               if (progress == PairedSaveProgress::RecoveryRecorded)
                                   throw std::runtime_error("Interrupted.");
                           }),
              SaveOutcome::Partial);
    ASSERT_TRUE(QFile::remove(session.last.recoveryPath));
    EXPECT_EQ(session.recover(), SaveOutcome::Recovered);
    EXPECT_EQ(session.pair(standard), SaveOutcome::Saved);
}

TEST_F(SaveConflictRecovery, TheOldContentOfAReplacedFileIsAChange)
{
    const auto standard = path("lab.trk");
    const auto old = bytes(standard);
    Session session(standard);
    session.setMass(5);
    ASSERT_EQ(session.pair(standard,
                           {},
                           [](auto progress)
                           {
                               if (progress == PairedSaveProgress::StandardSaved)
                                   throw std::runtime_error("Interrupted.");
                           }),
              SaveOutcome::Partial);
    ASSERT_EQ(session.recover(), SaveOutcome::Recovered);
    put(standard, old);
    EXPECT_EQ(session.pair(standard), SaveOutcome::Failed);
    expectConflict(session, SaveTarget::Tracker, standard, TargetChange::Changed, fileState(standard));
}

TEST_F(SaveConflictRecovery, FinishingAnotherSessionsInterruptedSaveDoesNotMakeItsWorkReplaceable)
{
    const auto standard = path("lab.trk");
    Session first(standard);
    Session second(standard);
    first.setMass(11);
    second.setMass(22);
    ASSERT_EQ(first.pair(standard,
                         {},
                         [](auto progress)
                         {
                             if (progress == PairedSaveProgress::RecoveryRecorded)
                                 throw std::runtime_error("Interrupted.");
                         }),
              SaveOutcome::Partial);
    ASSERT_EQ(second.pair(standard), SaveOutcome::Partial);
    ASSERT_EQ(second.recover(), SaveOutcome::Recovered);
    EXPECT_EQ(second.pair(standard), SaveOutcome::Failed);
    ASSERT_EQ(second.conflicts.size(), 2U); // Both files are the other session's work.
    EXPECT_EQ(second.conflicts.front().found, fileState(standard));
    EXPECT_EQ(second.conflicts.back().found, fileState(path("lab.motrack")));
    EXPECT_DOUBLE_EQ(mass(path("lab.motrack")), 11);
}

TEST_F(SaveConflictRecovery, APathTakenOverFromAnotherSessionsInterruptedSaveIsChecked)
{
    for (const auto moment : {PairedSaveProgress::RecoveryRecorded, PairedSaveProgress::StandardSaved})
    {
        for (const bool existing : {false, true})
        {
            SCOPED_TRACE(static_cast<int>(moment));
            SCOPED_TRACE(existing);
            const auto shared = path("shared.trk");
            const auto native = path("shared.motrack");
            if (existing)
            {
                put(shared, "an older file");
                put(native, "an older file");
            }
            Session first(path("lab.trk"));
            Session second(path("lab.trk"));
            first.setMass(11);
            ASSERT_EQ(first.pair(shared,
                                 {},
                                 [&](auto progress)
                                 {
                                     if (progress == moment)
                                         throw std::runtime_error("Interrupted.");
                                 }),
                      SaveOutcome::Partial);
            ASSERT_EQ(second.pair(shared, {}, {}, true), SaveOutcome::Partial);
            ASSERT_EQ(second.model.standardSavePath(second.source), shared);
            ASSERT_EQ(second.recover(), SaveOutcome::Recovered);
            EXPECT_EQ(second.pair(shared), SaveOutcome::Failed);
            ASSERT_FALSE(second.conflicts.empty());
            EXPECT_EQ(second.conflicts.back().target, SaveTarget::Native);
            EXPECT_EQ(second.conflicts.back().change, TargetChange::Changed);
            EXPECT_DOUBLE_EQ(mass(native), 11);
            EXPECT_EQ(second.pair(shared, second.conflicts), SaveOutcome::Saved);
            ASSERT_TRUE(QFile::remove(shared));
            ASSERT_TRUE(QFile::remove(native));
        }
    }
}

/// Another session saves the project with this mass, and is interrupted.
void interruptOther(const QString& project,
                    const QString& standard,
                    double mass,
                    PairedSaveProgress moment = PairedSaveProgress::RecoveryRecorded)
{
    Session other(project);
    other.setMass(mass);
    const auto outcome = other.pair(standard,
                                    {},
                                    [&](auto progress)
                                    {
                                        if (progress == moment)
                                            throw std::runtime_error("Interrupted.");
                                    });
    if (outcome != SaveOutcome::Partial)
        throw std::runtime_error("Expected an interrupted save: " + other.last.diagnostic.toStdString());
}

TEST_F(SaveConflictRecovery, TheConsentAfterARecoveryIsForExactlyWhatItPutInPlace)
{
    const auto shared = path("shared.trk");
    const auto native = path("shared.motrack");
    Session session(path("lab.trk"));
    interruptOther(path("lab.trk"), shared, 11);
    ASSERT_EQ(session.pair(shared), SaveOutcome::Partial);
    ASSERT_EQ(session.recover(shared), SaveOutcome::Recovered);
    for (const auto& changed : {shared, native}) // Between the recovery and the save.
    {
        const auto before = bytes(changed);
        changeOutside(changed);
        EXPECT_EQ(session.pair(shared), SaveOutcome::Failed);
        EXPECT_EQ(session.conflicts.size(), 1U);
        EXPECT_EQ(bytes(changed), before + '\n');
        put(changed, before);
    }
    EXPECT_EQ(session.pair(shared), SaveOutcome::Saved);

    // The save has used it up: the recovered content would be a change by somebody else now.
    put(native, "other");
    EXPECT_EQ(session.pair(shared), SaveOutcome::Failed);
}

TEST_F(SaveConflictRecovery, TheConsentAfterARecoveryOutlivesASaveThatFails)
{
    const auto file = path("lab.trk");
    for (const int stop : {0, 1, 2})
    {
        SCOPED_TRACE(stop);
        Session session(file);
        session.setMass(20 + stop);
        interruptOther(file, file, 11 + stop, PairedSaveProgress::StandardSaved);
        ASSERT_EQ(session.pair(file), SaveOutcome::Partial);
        ASSERT_EQ(session.recover(file), SaveOutcome::Recovered);
        auto request = session.begin();
        *request.operation.cancelled = stop == 0; // Before the save starts.
        const auto result = motrack::writeWorkspacePair(request,
                                                        file,
                                                        [&](auto progress)
                                                        {
                                                            if (progress != PairedSaveProgress::StandardPrepared)
                                                                return;
                                                            if (stop == 2)
                                                                throw std::runtime_error("A passing failure.");
                                                            *request.operation.cancelled = true;
                                                        });
        EXPECT_EQ(result.status, stop == 2 ? PairedSaveStatus::Failed : PairedSaveStatus::Cancelled);
        EXPECT_EQ(session.model.completePairedSave(request, result), SaveOutcome::Failed);
        EXPECT_EQ(session.pair(file), SaveOutcome::Saved);
        EXPECT_DOUBLE_EQ(mass(path("lab.motrack")), 20 + stop);
        ASSERT_TRUE(QFile::remove(path("lab.motrack")));
    }
}

TEST_F(SaveConflictRecovery, ThereIsNoConsentForFilesThatTheAgreedSaveDoesNotReplace)
{
    const auto shared = path("shared.trk");
    Session session(path("lab.trk"));
    interruptOther(path("lab.trk"), shared, 11);
    ASSERT_EQ(session.pair(shared), SaveOutcome::Partial);
    ASSERT_EQ(session.recover(path("mine.trk")), SaveOutcome::Recovered);
    ASSERT_EQ(session.pair(path("mine.trk")), SaveOutcome::Saved);
    EXPECT_EQ(session.pair(shared), SaveOutcome::Failed);
    EXPECT_EQ(session.conflicts.size(), 2U);
    EXPECT_EQ(session.pair(shared, {}, {}, true), SaveOutcome::Failed); // Also if its name was chosen in a dialog.
    EXPECT_EQ(session.native(path("shared.motrack")), SaveOutcome::Failed);
    EXPECT_DOUBLE_EQ(mass(path("shared.motrack")), 11);

    // Another spelling names the same files on some drives, and two other files on the rest.
    const auto spelled = path("spelled.trk");
    Session other(path("lab.trk"));
    interruptOther(path("lab.trk"), spelled, 12);
    ASSERT_EQ(other.pair(spelled), SaveOutcome::Partial);
    ASSERT_EQ(other.recover(path("SPELLED.trk")), SaveOutcome::Recovered);
    EXPECT_EQ(other.pair(spelled), QFile::exists(path("SPELLED.trk")) ? SaveOutcome::Saved : SaveOutcome::Failed);
}

TEST_F(SaveConflictRecovery, ThereIsNoConsentIfSomebodyElseFinishedTheInterruptedSave)
{
    const auto shared = path("shared.trk");
    Session session(path("lab.trk"));
    interruptOther(path("lab.trk"), shared, 11);
    ASSERT_EQ(session.pair(shared), SaveOutcome::Partial);
    ASSERT_EQ(motrack::recoverPairedDocuments(session.last.recoveryPath).status, PairedSaveStatus::Saved);
    Session other(shared);
    other.setMass(12);
    ASSERT_EQ(other.pair(shared), SaveOutcome::Saved); // And went on working.
    ASSERT_EQ(session.recover(shared), SaveOutcome::Recovered);
    EXPECT_EQ(session.pair(shared), SaveOutcome::Failed);
    EXPECT_EQ(session.conflicts.size(), 2U);
    EXPECT_DOUBLE_EQ(mass(path("shared.motrack")), 12);
}

TEST_F(SaveConflict, AProjectThatIsOpenedAgainDidNotStartTheInterruptedSave)
{
    const auto file = path("lab.trk");
    motrack::DocumentSession session;
    session.replace(motrack::importTrackerDocument(file), file);
    const auto save = [&](const motrack::PairedSaveObserver& observer)
    {
        const auto checkpoint = session.saveCheckpoint();
        const auto result = motrack::writePairedDocuments(file, session.document, file, nullptr, observer, {.targets = checkpoint.targets});
        return session.completePairedSave(checkpoint, result);
    };
    ASSERT_EQ(save(
                  [](auto progress)
                  {
                      if (progress == PairedSaveProgress::RecoveryRecorded)
                          throw std::runtime_error("Interrupted.");
                  }),
              SaveOutcome::Partial);
    EXPECT_FALSE(session.saveCheckpoint().othersSave);
    session.replace(motrack::importTrackerDocument(file), file);
    ASSERT_EQ(save({}), SaveOutcome::Partial);
    EXPECT_TRUE(session.saveCheckpoint().othersSave);
}

TEST_F(SaveConflictRecovery, ASessionKnowsWhichInterruptedSaveIsItsOwn)
{
    const auto interrupt = [](auto progress)
    {
        if (progress == PairedSaveProgress::RecoveryRecorded)
            throw std::runtime_error("Interrupted.");
    };
    const auto shared = path("shared.trk");
    Session session(path("lab.trk"));
    EXPECT_FALSE(session.othersSave());
    for (const auto& name : {QString("first"), QString("shared")})
    {
        interruptOther(path("lab.trk"), path(name + ".trk"), 11);
        ASSERT_EQ(session.pair(path(name + ".trk")), SaveOutcome::Partial);
        EXPECT_EQ(session.othersSave(), (QStringList{name + ".trk", name + ".motrack"}));
        ASSERT_EQ(session.recover(path(name + ".trk")), SaveOutcome::Recovered);
        EXPECT_FALSE(session.othersSave());
    }
    ASSERT_EQ(session.pair(shared, {}, interrupt), SaveOutcome::Partial);
    EXPECT_FALSE(session.othersSave());
    ASSERT_EQ(session.pair(shared), SaveOutcome::Partial); // Its next save finds that record.
    EXPECT_FALSE(session.othersSave());

    // Another session finishes it, and leaves one of its own in the same place.
    ASSERT_EQ(motrack::recoverPairedDocuments(session.last.recoveryPath).status, PairedSaveStatus::Saved);
    interruptOther(shared, shared, 12);
    EXPECT_EQ(session.recover(shared), SaveOutcome::Partial);
    EXPECT_EQ(session.othersSave(), (QStringList{"shared.trk", "shared.motrack"}));

    // Two saves of one session, and the one that was stopped by the other one ends first.
    Session busy(path("lab.trk"));
    const auto own = busy.begin();
    const auto second = busy.begin();
    const auto interrupted = motrack::writeWorkspacePair(own, path("busy.trk"), interrupt);
    const auto blocked = motrack::writeWorkspacePair(second, path("busy.trk"));
    ASSERT_EQ(busy.model.completePairedSave(second, blocked), SaveOutcome::Partial);
    ASSERT_EQ(busy.model.completePairedSave(own, interrupted), SaveOutcome::Partial);
    EXPECT_FALSE(busy.othersSave());

    // Nobody can say whose a damaged record is.
    Session later(path("lab.trk"));
    put(session.last.recoveryPath, "damaged");
    ASSERT_EQ(later.pair(shared), SaveOutcome::Partial);
    EXPECT_EQ(later.othersSave(), QStringList{});
}

// The user has agreed to replace every file of the record, so it does not matter any more which of them the session
// opened or saved. A refusal here would come again and again.
TEST_F(SaveConflictRecovery, TheConsentAfterARecoveryAlsoCoversFilesThatTheSessionOpenedOrSaved)
{
    for (const QString name : {"lab.trk", "group.trz"})
    {
        for (const auto moment : {PairedSaveProgress::RecoveryRecorded, PairedSaveProgress::StandardSaved})
        {
            SCOPED_TRACE(name.toStdString());
            SCOPED_TRACE(static_cast<int>(moment));
            const auto opened = path(name);
            const auto before = bytes(opened);
            Session session(opened);
            interruptOther(opened, opened, moment == PairedSaveProgress::StandardSaved ? 13 : 12, moment);
            ASSERT_EQ(session.pair(opened), SaveOutcome::Partial);
            EXPECT_TRUE(session.othersSave());
            ASSERT_EQ(session.recover(opened), SaveOutcome::Recovered);
            // The version that the session opened is older now. Somebody puts it back.
            const auto recovered = bytes(opened);
            ASSERT_NE(recovered, before);
            put(opened, before);
            EXPECT_EQ(session.pair(opened), SaveOutcome::Failed);
            EXPECT_EQ(session.conflicts.size(), 1U);
            put(opened, recovered);
            EXPECT_EQ(session.pair(opened), SaveOutcome::Saved);
            ASSERT_TRUE(QFile::remove(path(QFileInfo(name).completeBaseName() + ".motrack")));
        }
    }
}

TEST_F(SaveConflict, TheDocumentsOfAGroupShareWhatItsSourceKnows)
{
    motrack::WorkspaceSession session;
    auto input = motrack::prepareWorkspaceInput(path("group.trz"));
    const auto opened = motrack::adoptWorkspaceInput(session, input);
    ASSERT_GT(opened.documents.size(), 1U);
    const auto first = session.documentCheckpoint(opened.documents.front()).targets;
    EXPECT_EQ(session.documentCheckpoint(opened.documents.back()).targets, first);
    EXPECT_EQ(first->known(SaveTarget::Tracker, path("group.trz"), path("group.trz")).size(), 1U);
}

TEST_F(SaveConflictRecovery, ACancelledSaveBehindAnInterruptedOneLeavesNothingUnchecked)
{
    const auto shared = path("shared.trk");
    interruptOther(path("lab.trk"), shared, 11, PairedSaveProgress::StandardSaved);
    const auto size = QFileInfo(shared).size();
    ASSERT_TRUE(QFile::resize(shared, qint64{1} << 30)); // So the cancel comes while the save reads it.
    Session session(path("lab.trk"));
    auto request = session.begin();
    const auto before = files().size();
    std::atomic_bool done{false};
    std::thread user(
        [&]
        {
            while (!done && files().size() <= before) // Its lock file says that the save has begun.
                std::this_thread::yield();
            *request.operation.cancelled = true;
        });
    const auto result = motrack::writeWorkspacePair(request, shared);
    done = true;
    user.join();
    EXPECT_EQ(result.status, PairedSaveStatus::Cancelled);
    EXPECT_EQ(session.model.completePairedSave(request, result), SaveOutcome::Failed);
    EXPECT_EQ(session.model.standardSavePath(session.source), path("lab.trk"));
    EXPECT_TRUE(session.model.recoveryPath(session.source).isEmpty());

    ASSERT_TRUE(QFile::resize(shared, size));
    ASSERT_EQ(session.pair(shared), SaveOutcome::Partial);
    const auto targets = session.model.documentCheckpoint(session.document).targets;
    const auto known = targets->known(SaveTarget::Tracker, shared, shared);
    ASSERT_EQ(known.size(), 1U);
    EXPECT_EQ(known.front(), fileState(shared));
}

TEST_F(SaveConflict, OnlyAWriteErrorOfTheSyncRefusesTheSave)
{
#ifdef Q_OS_WIN
    for (const int error : {29, 1117, 23, 112, 39, 1295, 596, 59, 64}) // As in isWriteError, in that order.
        EXPECT_TRUE(motrack::isWriteError(error)) << error;
    for (const int error : {0, 1, 5, 6, 50}) // INVALID_FUNCTION, ACCESS_DENIED, INVALID_HANDLE, NOT_SUPPORTED
        EXPECT_FALSE(motrack::isWriteError(error)) << error;
#else
    for (const int error : {EIO, ENOSPC, EDQUOT})
        EXPECT_TRUE(motrack::isWriteError(error)) << error;
    for (const int error : {0, EINVAL, EROFS, EINTR, EBADF})
        EXPECT_FALSE(motrack::isWriteError(error)) << error;
#endif
    QFile file(path("data.bin"));
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_EQ(file.write("x"), 1);
    EXPECT_TRUE(motrack::syncLocalFile(file));
#ifdef Q_OS_LINUX
    QFile full("/dev/full"); // Every write fails with ENOSPC.
    ASSERT_TRUE(full.open(QIODevice::WriteOnly));
    ASSERT_EQ(full.write("x"), 1); // It is in Qt's buffer.
    EXPECT_FALSE(motrack::syncLocalFile(full));
    QFile null("/dev/null"); // It does not support fsync.
    ASSERT_TRUE(null.open(QIODevice::WriteOnly));
    EXPECT_TRUE(motrack::syncLocalFile(null));
#endif
}

TEST_F(SaveConflict, AGroupKnowsWhatItsAdoptedDocumentsOpenedAndSaved)
{
    const auto file = path("group.trz");
    // Nothing, a save of the second member before it joined, a save of the first member, or another program. The last one
    // leaves bytes after the archive, which the next round could not copy.
    for (const int change : {0, 1, 3, 2})
    {
        SCOPED_TRACE(change);
        const auto archive = std::make_shared<const motrack::TrackerArchive>(motrack::TrackerArchive::open(file));
        auto first = groupMember(file, archive, "experiment.trk");
        auto second = groupMember(file, archive, "second.trk");
        // The first one saves somewhere else before. The group still saves to the archive that was opened.
        ASSERT_EQ(saveMember(*first, path("elsewhere.trz")), SaveOutcome::Saved);
        if (change == 3)
        {
            ASSERT_TRUE(first->history.setPointMassValue(first->document.project, 0, 8));
            ASSERT_EQ(saveMember(*first, file), SaveOutcome::Saved);
        }
        motrack::ArchiveGroupSession group;
        (void)group.promote(first);
        if (change == 1)
        {
            ASSERT_TRUE(second->history.setPointMassValue(second->document.project, 0, 9));
            ASSERT_EQ(saveMember(*second, file), SaveOutcome::Saved);
        }
        (void)group.append(second);
        if (change == 2)
            changeOutside(file);
        const auto result = saveGroup(group, file);
        EXPECT_EQ(result.conflicts.size(), change == 2 ? 1U : 0U);
        EXPECT_EQ(result.status, change == 2 ? PairedSaveStatus::Failed : PairedSaveStatus::Saved);
        // The group also knows the other file of its first document.
        const auto elsewhere = path("elsewhere.trz");
        const auto kept = bytes(elsewhere);
        changeOutside(elsewhere);
        EXPECT_EQ(saveGroup(group, elsewhere).conflicts.size(), 1U);
        put(elsewhere, kept);
        EXPECT_EQ(saveGroup(group, elsewhere).status, PairedSaveStatus::Saved);
    }
}

TEST_F(SaveConflict, AGroupStartsWithTheCurrentFilesOfTheSessionThatJoinsIt)
{
    const auto file = path("group.trz");
    const auto native = path("group.motrack");
    const auto original = bytes(file);
    enum Saver : std::uint8_t
    {
        First,        // Before the group starts with it.
        Second,       // Before it joins the group.
        FirstOfGroup, // The second one joins later, and only knows the archive as it was opened.
    };
    for (const auto saver : {First, Second, FirstOfGroup})
    {
        for (const int change : {0, 1, 2, 3})
        {
            SCOPED_TRACE(static_cast<int>(saver));
            SCOPED_TRACE(change);
            const auto archive = std::make_shared<const motrack::TrackerArchive>(motrack::TrackerArchive::open(file));
            auto first = groupMember(file, archive, "experiment.trk");
            auto second = groupMember(file, archive, "second.trk");
            auto& saving = saver == Second ? *second : *first;
            ASSERT_TRUE(saving.history.setPointMassValue(saving.document.project, 0, 8));
            ASSERT_EQ(saveMember(saving, file), SaveOutcome::Saved);
            motrack::ArchiveGroupSession group;
            (void)group.promote(first);
            if (saver != First)
                (void)group.append(second);
            if (change == 1)
                changeOutside(native);
            if (change == 2)
                put(file, original); // Somebody puts back the archive as it was opened.
            if (change == 3)
                ASSERT_TRUE(QFile::remove(native));
            const auto result = saveGroup(group, file);
            ASSERT_EQ(result.conflicts.size(), change == 0 ? 0U : 1U);
            EXPECT_EQ(result.status, change == 0 ? PairedSaveStatus::Saved : PairedSaveStatus::Failed);
            if (change != 0)
                EXPECT_EQ(result.conflicts.front().target, change == 2 ? SaveTarget::Tracker : SaveTarget::Native);
            put(file, original);
            QFile::remove(native);
        }
    }
}

TEST_F(SaveConflictRecovery, AGroupAlsoKnowsAnInterruptedSaveOfADocumentThatJoinsIt)
{
    const auto file = path("group.trz");
    const auto archive = std::make_shared<const motrack::TrackerArchive>(motrack::TrackerArchive::open(file));
    auto first = groupMember(file, archive, "experiment.trk");
    auto second = groupMember(file, archive, "second.trk");
    ASSERT_TRUE(first->history.setPointMassValue(first->document.project, 0, 8));
    ASSERT_EQ(saveMember(*first, file), SaveOutcome::Saved);
    motrack::ArchiveGroupSession group;
    (void)group.promote(first);

    // The user agrees that the second one replaces that file, and somebody else finishes its interrupted save.
    const auto checkpoint = second->saveCheckpoint();
    const auto save = [&](std::vector<TargetConflict> consent, const motrack::PairedSaveObserver& observer)
    {
        return motrack::writePairedDocuments(
            file, second->document, file, nullptr, observer, {.targets = checkpoint.targets, .consent = std::move(consent)});
    };
    const auto refused = save({}, {});
    ASSERT_EQ(refused.conflicts.size(), 1U);
    const auto interrupted = save(refused.conflicts,
                                  [](auto progress)
                                  {
                                      if (progress == PairedSaveProgress::RecoveryRecorded)
                                          throw std::runtime_error("Interrupted.");
                                  });
    ASSERT_EQ(second->completePairedSave(checkpoint, interrupted), SaveOutcome::Partial);
    const auto pending = second->saveCheckpoint();
    const auto record = second->recoveryPath();
    ASSERT_EQ(motrack::recoverPairedDocuments(record).status, PairedSaveStatus::Saved);
    ASSERT_EQ(second->completePairedRecovery(
                  pending, record, motrack::recoverPairedDocuments(record, nullptr, {}, pending.recoveryTransactions.value(record))),
              SaveOutcome::Recovered);
    (void)group.append(second);
    EXPECT_EQ(saveGroup(group, file).status, PairedSaveStatus::Saved);
}

TEST_F(SaveConflict, WhatWasWrittenLastCountsIfTwoSessionsKnowOneFile)
{
    const auto file = path("lab.trk");
    const auto state = [&](const QString& name, const QByteArray& contents)
    {
        put(path("contents"), contents);
        return motrack::KnownTarget{.path = path(name), .place = path(name), .state = fileState(path("contents"))};
    };
    const auto known = [&](const motrack::SaveTargets& targets)
    {
        return targets.known(SaveTarget::Tracker, file, file);
    };
    const auto opened = state("lab.trk", "opened");
    const auto older = state("lab.trk", "older");
    const auto newer = state("lab.trk", "newer");
    motrack::SaveTargets early;
    motrack::SaveTargets late;
    motrack::SaveTargets reader;
    early.saved(SaveTarget::Tracker, older);
    late.saved(SaveTarget::Tracker, newer);
    reader.add(SaveTarget::Tracker, opened);
    late.adopt(early);
    late.adopt(reader);
    EXPECT_EQ(known(late), std::vector{newer.state});
    early.adopt(late);
    EXPECT_EQ(known(early), std::vector{newer.state});

    // The same file under another name, as another spelling is on some drives.
    std::error_code error;
    std::filesystem::create_hard_link(motrack::toFilesystemPath(file), motrack::toFilesystemPath(path("other.trk")), error);
    if (error)
        GTEST_SKIP() << "This drive has no hard links.";
    motrack::SaveTargets other;
    const auto last = state("other.trk", "last");
    other.saved(SaveTarget::Tracker, last);
    early.adopt(other);
    EXPECT_EQ(known(early), std::vector{last.state});
    early.adopt(late);
    EXPECT_EQ(known(early), std::vector{last.state});
}

TEST_F(SaveConflict, TheRecordedStatesAreTheBytesThatWereReadOrWritten)
{
    const auto native = project();
    const auto group = groupProject();
    for (const auto& file : {path("lab.trk"), path("group.trz"), native, group})
    {
        SCOPED_TRACE(file.toStdString());
        Session session(file);
        const auto request = session.begin();
        const auto* grouped = std::get_if<motrack::ArchiveGroupSession::SaveRequest>(&request.snapshot);
        const auto targets =
            grouped ? grouped->checkpoint.group.targets : std::get<motrack::WorkspaceDocumentSnapshot>(request.snapshot).checkpoint.targets;
        const auto target = file.endsWith(".motrack") ? SaveTarget::Native : SaveTarget::Tracker;
        const auto place = motrack::detail::filePlace(file);
        EXPECT_EQ(targets->known(target, file, place), std::vector{fileState(file)});
        if (target == SaveTarget::Native)
        {
            session.setMass(8);
            const auto edited = session.begin();
            ASSERT_TRUE(motrack::writeWorkspaceNative(edited, file).saved);
            EXPECT_EQ(targets->known(target, file, place), std::vector{fileState(file)});
        }
    }
    // A ZIP is opened like an archive, but it is never a target.
    ASSERT_TRUE(QFile::copy(path("group.trz"), path("group.zip")));
    Session zip(path("group.zip"));
    EXPECT_TRUE(zip.model.standardSavePath(zip.source).isEmpty());
    changeOutside(path("group.zip"));
    EXPECT_EQ(zip.pair(path("from-zip.trz")), SaveOutcome::Saved);
}

TEST_F(SaveConflict, ACancelledSaveIsNoConflict)
{
    const auto file = project();
    Session session(file);
    changeOutside(file);
    const auto request = session.begin();
    *request.operation.cancelled = true;
    EXPECT_ANY_THROW((void)motrack::writeWorkspaceNative(request, file));
    const std::atomic_bool cancelled{true};
    EXPECT_EQ(motrack::readTargetState(file, &cancelled).kind, Kind::Unchecked);
    EXPECT_EQ(motrack::readTargetState(path("missing.motrack")).kind, Kind::Absent);
    EXPECT_EQ(motrack::readTargetState(path("missing/folder/lab.motrack")).kind, Kind::Absent);
}

bool openProject(motrack::WorkspaceWindow& window, const QString& path)
{
    QSignalSpy opened(window.context().get(), &motrack::WorkspaceContext::inputOpened);
    return window.openProject(path).has_value() && QTest::qWaitFor([&] { return opened.count() == 1; });
}

bool editMass(motrack::WorkspaceWindow& window, double mass)
{
    auto* tabs = window.findChild<QTabWidget*>("experimentTabs");
    auto* view = tabs ? dynamic_cast<motrack::MainWindow*>(tabs->currentWidget()) : nullptr;
    return view && motrack::test::editMass(*view, mass);
}

/// Runs a menu command that asks for a file name, and chooses `path`. It answers no question, because it would compete
/// with AgreeToSave or AnswerRecovery for it.
void saveAs(motrack::MainWindow& window, const char* command, const QString& path)
{
    QTimer timer;
    QObject::connect(&timer,
                     &QTimer::timeout,
                     [&]
                     {
                         if (auto* dialog = qobject_cast<QFileDialog*>(QApplication::activeModalWidget()))
                         {
                             dialog->setOption(QFileDialog::DontConfirmOverwrite);
                             timer.stop();
                             if (auto* focused = dialog->focusWidget())
                                 focused->clearFocus();
                             dialog->selectFile(path);
                             EXPECT_TRUE(QTest::qWaitFor([&] { return dialog->selectedFiles() == QStringList{path}; }, 1500));
                             QMetaObject::invokeMethod(dialog, "accept");
                             timer.start(1);
                         }
                     });
    timer.start(1);
    auto* action = window.findChild<QAction*>(command);
    if (!action)
        throw std::runtime_error("Expected a menu command.");
    action->trigger();
}

/// Answers Save when a window asks whether to close, and Yes when it asks whether to replace a MoTrack companion.
class AgreeToSave
{
  public:
    AgreeToSave()
    {
        QObject::connect(&m_Timer,
                         &QTimer::timeout,
                         []
                         {
                             if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget()))
                                 dialog
                                     ->button(dialog->objectName() == "workspaceCloseQuestion" ? QMessageBox::Save
                                              : dialog->objectName() == "changedFileQuestion"  ? QMessageBox::Cancel
                                                                                               : QMessageBox::Yes)
                                     ->click();
                         });
        m_Timer.start(1);
    }

  private:
    QTimer m_Timer;
};

TEST_F(SaveConflictRecovery, SaveAllAndCloseKeepAWindowWhoseFileChanged)
{
    {
        const QString name = "lab-native.motrack"; // A Tracker file is never saved over (#469).
        const auto file = project(name);
        motrack::WorkspaceWindow first;
        motrack::WorkspaceWindow second;
        first.show();
        second.show();
        ASSERT_TRUE(openProject(first, file));
        ASSERT_TRUE(openProject(second, file));
        ASSERT_TRUE(editMass(first, 11));
        ASSERT_TRUE(editMass(second, 22));
        const AgreeToSave answer;
        ASSERT_TRUE(first.saveAll());
        const auto saved = bytes(file);
        EXPECT_FALSE(second.saveAll());
        const auto message = second.statusBar()->currentMessage();
        EXPECT_TRUE(message.contains(name + " has changed since it was opened or last saved")) << message.toStdString();
        EXPECT_TRUE(message.contains("save it under another name")) << message.toStdString();
        const auto source = second.context()->session().sources().front();
        EXPECT_TRUE(second.context()->session().isModified(source));
        EXPECT_FALSE(second.closeSource(source));
        EXPECT_FALSE(second.close());
        EXPECT_TRUE(second.isVisible());
        EXPECT_EQ(second.context()->session().sources().size(), 1U);
        EXPECT_TRUE(second.context()->session().isModified(source));
        EXPECT_EQ(bytes(file), saved);
        EXPECT_TRUE(first.saveAll());
    }
}

TEST_F(SaveConflictRecovery, AnEditorNamesTheFileAndWhatHappenedToIt)
{
    const auto native = project();
    motrack::MainWindow window;
    ASSERT_TRUE(window.loadProject(native));
    ASSERT_TRUE(motrack::test::editMass(window, 5));
    ASSERT_TRUE(window.saveWorkspace(native));
    ASSERT_TRUE(window.saveWorkspace(native));
    ASSERT_TRUE(motrack::test::editMass(window, 6));
    const auto message = [&]
    {
        return window.statusBar()->currentMessage();
    };
    changeOutside(native);
    EXPECT_FALSE(window.saveWorkspace(native));
    EXPECT_TRUE(message().contains("lab-native.motrack has changed since")) << message().toStdString();
    ASSERT_TRUE(QFile::remove(native));
    EXPECT_FALSE(window.saveWorkspace(native));
    EXPECT_TRUE(message().contains("lab-native.motrack was deleted or moved")) << message().toStdString();
    ASSERT_TRUE(QDir().mkdir(native));
    EXPECT_FALSE(window.saveWorkspace(native));
    EXPECT_TRUE(message().contains("could not check whether lab-native.motrack")) << message().toStdString();
    EXPECT_TRUE(window.isWindowModified());
    ASSERT_TRUE(window.saveWorkspace(path("kept.motrack")));
    EXPECT_FALSE(window.isWindowModified());

    ASSERT_TRUE(window.loadProject(path("lab.trk")));
    ASSERT_TRUE(motrack::test::editMass(window, 7));
    changeOutside(path("lab.trk"));
    EXPECT_FALSE(window.saveTrackerProject(path("lab.trk")));
    EXPECT_TRUE(message().contains("lab.trk has changed since")) << message().toStdString();
    EXPECT_TRUE(window.isWindowModified());
    EXPECT_FALSE(QFile::exists(path("lab.motrack")));

    const auto archive = path("one.trz");
    ASSERT_TRUE(QFile::copy(QString::fromUtf8(MOTRACK_FIXTURES) + "/archive.trz", archive));
    ASSERT_TRUE(window.loadProject(archive));
    changeOutside(archive);
    EXPECT_FALSE(window.saveTrackerProject(archive));
    EXPECT_TRUE(message().contains("one.trz has changed since")) << message().toStdString();
}

TEST_F(SaveConflictRecovery, TheAdviceForARefusedSaveKeepsTheWork)
{
    const auto native = project();
    const auto standard = bytes(path("lab.trk"));
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, native));
    ASSERT_TRUE(editMass(window, 6));
    const AgreeToSave answer;
    changeOutside(native);
    const auto kept = bytes(native);
    EXPECT_FALSE(window.saveAll());
    const auto message = window.statusBar()->currentMessage();
    EXPECT_TRUE(message.contains("save it under another name")) << message.toStdString();
    auto* tabs = window.findChild<QTabWidget*>("experimentTabs");
    ASSERT_NE(tabs, nullptr);
    auto* view = dynamic_cast<motrack::MainWindow*>(tabs->currentWidget());
    ASSERT_NE(view, nullptr);
    saveAs(*view, "saveWorkspace", path("new.motrack"));
    auto& session = window.context()->session();
    const auto source = session.sources().front();
    EXPECT_FALSE(session.isModified(source));
    EXPECT_DOUBLE_EQ(mass(path("new.motrack")), 6);
    // Save goes to the new file now.
    ASSERT_TRUE(editMass(window, 7));
    EXPECT_TRUE(view->saveCurrentWorkspace());
    EXPECT_FALSE(session.isModified(source));
    EXPECT_DOUBLE_EQ(mass(path("new.motrack")), 7);
    EXPECT_EQ(bytes(native), kept);
    EXPECT_EQ(bytes(path("lab.trk")), standard);
}

/// Answers the questions about saving, and records the one about an interrupted save.
class AnswerRecovery
{
  public:
    explicit AnswerRecovery(bool agree)
    {
        QObject::connect(&m_Timer,
                         &QTimer::timeout,
                         [this, agree]
                         {
                             auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
                             if (!dialog)
                                 return;
                             // By its text, because a message box has no window title on macOS.
                             const bool recovery = dialog->text().startsWith("Recover the saved files") ||
                                                   dialog->text().contains("left an interrupted save of");
                             if (recovery)
                             {
                                 text = dialog->text();
                                 standard = dialog->standardButton(dialog->defaultButton());
                                 if (whileOpen)
                                     std::exchange(whileOpen, nullptr)();
                             }
                             const bool changed = dialog->objectName() == "changedFileQuestion";
                             if (changed && whileChangedOpen)
                                 std::exchange(whileChangedOpen, nullptr)();
                             auto* button =
                                 dialog->button((recovery && !agree) || (changed && !replace) ? QMessageBox::Cancel : QMessageBox::Yes);
                             if (!button)
                             {
                                 ADD_FAILURE() << "An unexpected question: " << dialog->text().toStdString();
                                 dialog->reject();
                                 return;
                             }
                             button->click();
                             if (changed)
                                 ++changedQuestions;
                             if (changedQuestions >= 3) // A consent that has no effect would be asked for without end.
                                 replace = false;
                         });
        m_Timer.start(1);
    }

    QString text;
    QMessageBox::StandardButton standard = QMessageBox::NoButton;
    std::function<void()> whileOpen;
    std::function<void()> whileChangedOpen; ///< Runs while the question about a changed file is open.
    bool replace = false;                   ///< The answer to that question.
    int changedQuestions = 0;

  private:
    QTimer m_Timer;
};

/// One of the two editors, with a project in which the mass is 5 now.
std::unique_ptr<motrack::MainWindow> edited(const QString& source, bool bound)
{
    std::unique_ptr<motrack::MainWindow> view;
    if (bound)
    {
        auto workspace = std::make_shared<motrack::WorkspaceContext>();
        auto input = motrack::prepareWorkspaceInput(source);
        const auto opened = motrack::adoptWorkspaceInput(workspace->session(), input);
        view = std::make_unique<motrack::MainWindow>(std::move(workspace), opened.documents.front());
    }
    else
    {
        view = std::make_unique<motrack::MainWindow>();
        if (!view->loadProject(source))
            throw std::runtime_error("Could not open a test project.");
    }
    if (!motrack::test::editMass(*view, 5))
        throw std::runtime_error("Could not edit a test project.");
    return view;
}

/// Answers questions by their object name, each time the same, and lists them. Others get Cancel.
class AnswerByName
{
  public:
    explicit AnswerByName(QHash<QString, QMessageBox::StandardButton> answers) : m_Answers(std::move(answers))
    {
        QObject::connect(&m_Timer,
                         &QTimer::timeout,
                         [this]
                         {
                             auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
                             if (!dialog)
                                 return;
                             const auto name = dialog->objectName();
                             asked.push_back(name);
                             dialog->button(asked.size() > 9 ? QMessageBox::Cancel : m_Answers.value(name, QMessageBox::Cancel))->click();
                         });
        m_Timer.start(1);
    }
    QStringList asked;

  private:
    QHash<QString, QMessageBox::StandardButton> m_Answers;
    QTimer m_Timer;
};

// Only with what the application offers: an earlier version left the interrupted save (#469).
TEST_F(SaveConflictRecovery, SaveFinishesAnInterruptedSaveOfAnEarlierVersion)
{
    const QString finish = "interruptedSaveQuestion";
    const QString replace = "changedFileQuestion";
    int number = 0;
    for (const auto moment : {PairedSaveProgress::RecoveryRecorded, PairedSaveProgress::StandardSaved})
    {
        SCOPED_TRACE(static_cast<int>(moment));
        const auto name = QString("old%1").arg(number++);
        const auto tracker = path(name + ".trk");
        ASSERT_TRUE(QFile::copy(path("lab.trk"), tracker));
        const auto native = project(name + ".motrack");
        interruptOther(tracker, tracker, 11, moment);
        motrack::WorkspaceWindow window;
        window.show();
        ASSERT_TRUE(openProject(window, native));
        ASSERT_TRUE(editMass(window, 5));
        auto* view = dynamic_cast<motrack::MainWindow*>(window.findChild<QTabWidget*>("experimentTabs")->currentWidget());
        ASSERT_NE(view, nullptr);
        auto* save = view->findChild<QAction*>("saveProject");
        const auto before = files();
        const auto old = bytes(native);
        {
            const AnswerByName answer({});
            save->trigger();
            EXPECT_EQ(answer.asked, QStringList{finish});
        }
        EXPECT_EQ(files(), before);
        EXPECT_EQ(bytes(native), old);
        {
            // The interrupted work is back, and is not replaced without a question.
            const AnswerByName answer({{finish, QMessageBox::Yes}});
            save->trigger();
            EXPECT_EQ(answer.asked, (QStringList{finish, replace}));
        }
        EXPECT_DOUBLE_EQ(mass(native), 11);
        EXPECT_TRUE(view->isWindowModified());
        {
            const AnswerByName answer({{replace, QMessageBox::Yes}});
            save->trigger();
            EXPECT_EQ(answer.asked, QStringList{replace});
        }
        EXPECT_DOUBLE_EQ(mass(native), 5);
        EXPECT_FALSE(view->isWindowModified());
        ASSERT_TRUE(editMass(window, 6));
        {
            const AnswerByName answer({});
            save->trigger();
            EXPECT_TRUE(answer.asked.isEmpty()) << answer.asked.join(' ').toStdString();
        }
        EXPECT_DOUBLE_EQ(mass(native), 6);
    }
}

// The user chose the name before the interrupted save put a file there, so that choice does not agree to replace it.
TEST_F(SaveConflictRecovery, AChosenNameDoesNotReplaceWhatAnInterruptedSaveBringsBack)
{
    const QStringList both{"interruptedSaveQuestion", "changedFileQuestion"};
    for (const bool saveAsCommand : {false, true})
    {
        SCOPED_TRACE(saveAsCommand);
        const auto name = QString("chosen%1").arg(static_cast<int>(saveAsCommand));
        const auto tracker = path(name + ".trk");
        const auto native = path(name + ".motrack");
        ASSERT_TRUE(QFile::copy(path("lab.trk"), tracker));
        if (saveAsCommand)
            ASSERT_EQ(project(name + ".motrack"), native);
        interruptOther(tracker, tracker, 11);
        motrack::WorkspaceWindow window;
        window.show();
        ASSERT_TRUE(openProject(window, saveAsCommand ? path("lab.trk") : tracker));
        ASSERT_TRUE(editMass(window, 5));
        auto* view = dynamic_cast<motrack::MainWindow*>(window.findChild<QTabWidget*>("experimentTabs")->currentWidget());
        ASSERT_NE(view, nullptr);
        {
            const AnswerByName answer({{both.front(), QMessageBox::Yes}});
            saveAs(*view, saveAsCommand ? "saveWorkspace" : "saveProject", native);
            EXPECT_EQ(answer.asked, both);
        }
        EXPECT_DOUBLE_EQ(mass(native), 11);
        EXPECT_TRUE(view->isWindowModified());
        {
            const AnswerByName answer({{both.back(), QMessageBox::Yes}});
            saveAs(*view, "saveWorkspace", path(name + "-mine.motrack")); // Both are kept.
            EXPECT_TRUE(answer.asked.isEmpty());
        }
        EXPECT_DOUBLE_EQ(mass(path(name + "-mine.motrack")), 5);
        EXPECT_DOUBLE_EQ(mass(native), 11);
        EXPECT_FALSE(view->isWindowModified());
    }
}

TEST_F(SaveConflictRecovery, TheWindowSaysWhoseInterruptedSaveWouldBeReplaced)
{
    for (const bool bound : {false, true})
    {
        for (const bool group : {false, true})
        {
            if (group && !bound)
                continue; // That editor asks for one experiment of an archive.
            SCOPED_TRACE(bound);
            SCOPED_TRACE(group);
            const auto name = QString("shared%1%2").arg(bound).arg(group);
            const QString suffix = group ? ".trz" : ".trk";
            const auto source = group ? path("group.trz") : path("lab.trk");
            const auto savedMass = [&](const QString& file)
            {
                return group ? motrack::test::reduced(motrack::readArchiveGroup(file).members.front().document.project)
                                   .pointMasses.front()
                                   .mass
                             : mass(file);
            };
            const auto shared = path(name + suffix);
            const auto native = path(name + ".motrack");
            const auto view = edited(source, bound);
            interruptOther(source, shared, 11);
            EXPECT_FALSE(view->saveTrackerProject(shared));

            // Cancel is the default and changes nothing.
            const auto before = files();
            {
                AnswerRecovery answer(false);
                EXPECT_FALSE(view->saveCurrentWorkspace());
                EXPECT_TRUE(answer.text.contains(name + suffix)) << answer.text.toStdString();
                EXPECT_TRUE(answer.text.contains(name + ".motrack")) << answer.text.toStdString();
                EXPECT_TRUE(answer.text.contains("replaces it")) << answer.text.toStdString();
                EXPECT_EQ(answer.standard, QMessageBox::Cancel);
            }
            if (!bound) // In a workspace, that command writes only a Tracker file, and never one that a project is saved in.
            {
                AnswerRecovery answer(false); // On some drives, these are the same files, and nothing can tell before they exist.
                saveAs(*view, "saveTrackerProject", path(name.toUpper() + suffix));
                EXPECT_TRUE(answer.text.contains("replaces it")) << answer.text.toStdString();
            }
            EXPECT_EQ(files(), before);
            EXPECT_TRUE(view->isWindowModified());

            // A MoTrack copy needs no recovery.
            EXPECT_TRUE(view->saveWorkspace(path(name + "-copy.motrack")));
            // As the question says: another name keeps both. It finishes the other save, so the ordinary question comes.
            {
                AnswerRecovery answer(true);
                const auto mine = path(name + "-mine" + suffix);
                if (bound)
                    EXPECT_TRUE(view->saveTrackerProject(mine, true)) << view->statusBar()->currentMessage().toStdString();
                else
                {
                    saveAs(*view, "saveTrackerProject", mine);
                    EXPECT_TRUE(answer.text.startsWith("Recover the saved files")) << answer.text.toStdString();
                    EXPECT_EQ(answer.standard, QMessageBox::Yes);
                }
            }
            EXPECT_FALSE(view->isWindowModified()) << view->statusBar()->currentMessage().toStdString();
            EXPECT_DOUBLE_EQ(savedMass(native), 11);
            EXPECT_DOUBLE_EQ(savedMass(path(name + "-mine.motrack")), 5);
            ASSERT_TRUE(motrack::test::editMass(*view, 6));
            EXPECT_TRUE(view->saveCurrentWorkspace());
            EXPECT_DOUBLE_EQ(savedMass(path(name + "-mine.motrack")), 6);
            EXPECT_DOUBLE_EQ(savedMass(native), 11);
        }
    }
}

TEST_F(SaveConflictRecovery, TheQuestionNamesWhatTheSaveReplacesAndTheSaveFollowsTheAnswer)
{
    const auto check = [&](const QString& source, const QString& standard, bool bound, const QString& named)
    {
        const auto view = edited(source, bound);
        EXPECT_FALSE(view->saveTrackerProject(standard));
        AnswerRecovery answer(true);
        EXPECT_TRUE(view->saveCurrentWorkspace()) << view->statusBar()->currentMessage().toStdString();
        EXPECT_FALSE(view->isWindowModified());
        EXPECT_TRUE(answer.text.contains("an interrupted save of " + named + ". ")) << answer.text.toStdString();
        EXPECT_EQ(answer.standard, QMessageBox::Cancel);
        const QFileInfo target(standard);
        EXPECT_DOUBLE_EQ(mass(path(target.completeBaseName() + ".motrack")), 5);
    };
    const auto both = [](const QString& name)
    {
        return QLocale().createSeparatedList({name + ".trk", name + ".motrack"});
    };
    for (const bool bound : {false, true})
    {
        SCOPED_TRACE(bound);
        const auto number = QString::number(static_cast<int>(bound));
        // MoTrack stopped between the two files and starts again. The project that opens already has the first one.
        const auto crash = "crash" + number;
        ASSERT_TRUE(QFile::copy(path("lab.trk"), path(crash + ".trk")));
        interruptOther(path(crash + ".trk"), path(crash + ".trk"), 11, PairedSaveProgress::StandardSaved);
        check(path(crash + ".trk"), path(crash + ".trk"), bound, both(crash));

        // An archive with the same companion. Only that one is replaced.
        const auto shared = "shared" + number;
        interruptOther(path("group.trz"), path(shared + ".trz"), 11);
        check(path("lab.trk"), path(shared + ".trk"), bound, shared + ".motrack");
        EXPECT_TRUE(QFile::exists(path(shared + ".trz")));

        // The session opened the companion.
        const auto mixed = "mixed" + number;
        const auto native = project(mixed + ".motrack");
        interruptOther(path("lab.trk"), path(mixed + ".trk"), 14);
        check(native, path(mixed + ".trk"), bound, both(mixed));
    }
}

TEST_F(SaveConflictRecovery, TheAnswerStillCountsIfTheSaveAfterTheRecoveryFails)
{
    for (const bool bound : {false, true})
    {
        for (const bool cancel : {false, true})
        {
            SCOPED_TRACE(bound);
            SCOPED_TRACE(cancel);
            const auto name = QString("again%1%2").arg(bound).arg(cancel);
            const auto file = path(name + ".trk");
            ASSERT_TRUE(QFile::copy(path("lab.trk"), file));
            interruptOther(file, file, 11, PairedSaveProgress::StandardSaved);
            const auto view = edited(file, bound);
            EXPECT_FALSE(view->saveTrackerProject(file));
            QAction click; // Lives on the GUI thread, and the save runs on another one.
            QObject::connect(&click, &QAction::triggered, [&] { view->findChild<QPushButton*>("cancelPairedSave")->click(); });
            const auto stop = [&]
            {
                if (!cancel)
                    throw std::runtime_error("A passing failure.");
                QMetaObject::invokeMethod(&click, "trigger", Qt::BlockingQueuedConnection);
            };
            // The recovery still has its record during these checks, and the save has none yet.
            beforeCheck = [&, stopped = false](const QString&) mutable
            {
                if (!stopped && files().filter("motrack-save.json").isEmpty() && !std::exchange(stopped, true))
                    stop();
            };
            motrack::detail::setProtectionObserver(
                [](motrack::detail::ProtectionStep step, const QString& checked)
                {
                    if (step == motrack::detail::ProtectionStep::Checking)
                        beforeCheck(checked);
                });
            {
                AnswerRecovery answer(true);
                EXPECT_FALSE(view->saveCurrentWorkspace());
                EXPECT_FALSE(answer.text.isEmpty());
            }
            motrack::detail::setProtectionObserver(nullptr);
            EXPECT_DOUBLE_EQ(mass(path(name + ".motrack")), 11);
            AnswerRecovery answer(true);
            EXPECT_TRUE(view->saveCurrentWorkspace()) << view->statusBar()->currentMessage().toStdString();
            EXPECT_TRUE(answer.text.isEmpty()) << answer.text.toStdString();
            EXPECT_DOUBLE_EQ(mass(path(name + ".motrack")), 5);
        }
    }
}

TEST_F(SaveConflictRecovery, TheQuestionAlsoKnowsTheFilesThroughALinkedFolder)
{
    ASSERT_TRUE(QDir().mkdir(path("real")));
    std::error_code error;
    std::filesystem::create_directory_symlink(motrack::toFilesystemPath(path("real")), motrack::toFilesystemPath(path("link")), error);
    if (error)
        GTEST_SKIP() << "This account or drive cannot make links.";
    interruptOther(path("lab.trk"), path("real/shared.trk"), 11);
    const auto view = edited(path("lab.trk"), false);
    EXPECT_FALSE(view->saveTrackerProject(path("link/shared.trk")));
    AnswerRecovery answer(true);
    saveAs(*view, "saveTrackerProject", path("link/shared.trk"));
    EXPECT_EQ(answer.standard, QMessageBox::Cancel) << answer.text.toStdString();
    EXPECT_FALSE(view->isWindowModified()) << view->statusBar()->currentMessage().toStdString();
}

TEST_F(SaveConflictRecovery, TheOrdinaryQuestionIsForAnInterruptedSaveOfThisWindow)
{
    for (const bool bound : {false, true})
    {
        SCOPED_TRACE(bound);
        const auto file = path(QString("own%1.trk").arg(bound));
        const auto view = edited(path("lab.trk"), bound);
        // The third check of this file comes with the permit to replace it, when there is a record already.
        whileWriting(file, [] { throw std::runtime_error("Interrupted."); }, 3);
        EXPECT_FALSE(view->saveTrackerProject(file));
        motrack::detail::setProtectionObserver(nullptr);
        AnswerRecovery answer(true);
        EXPECT_TRUE(view->saveCurrentWorkspace()) << view->statusBar()->currentMessage().toStdString();
        EXPECT_TRUE(answer.text.startsWith("Recover the saved files")) << answer.text.toStdString();
        EXPECT_EQ(answer.standard, QMessageBox::Yes);
    }
}

TEST_F(SaveConflictRecovery, TheQuestionIsCautiousIfNobodyCanSayWhoseTheInterruptedSaveIs)
{
    const auto shared = path("shared.trk");
    interruptOther(path("lab.trk"), shared, 11);
    for (const auto& file : files().filter("motrack-save.json") + files().filter("shared!"))
        put(path(file), "damaged");
    const auto view = edited(path("lab.trk"), false);
    EXPECT_FALSE(view->saveTrackerProject(shared));
    AnswerRecovery answer(true);
    EXPECT_FALSE(view->saveCurrentWorkspace());
    EXPECT_TRUE(answer.text.contains("an interrupted save of " + QLocale().createSeparatedList({"shared.trk", "shared.motrack"}) + ". "))
        << answer.text.toStdString();
    EXPECT_EQ(answer.standard, QMessageBox::Cancel);
}

TEST_F(SaveConflictRecovery, TheAnswerAboutAnInterruptedSaveDoesNotCoverNewerWork)
{
    for (const bool bound : {false, true})
    {
        for (const bool meanwhile : {false, true})
        {
            SCOPED_TRACE(bound);
            SCOPED_TRACE(meanwhile);
            const auto name = QString("shared%1%2").arg(bound).arg(meanwhile);
            const auto shared = path(name + ".trk");
            const auto view = edited(path("lab.trk"), bound);
            interruptOther(path("lab.trk"), shared, 11);
            EXPECT_FALSE(view->saveTrackerProject(shared));
            AnswerRecovery answer(true);
            if (meanwhile) // The other window finishes its save while the question is open, and saves again.
                answer.whileOpen = [&]
                {
                    const auto records = QDir(path({})).entryList({'.' + name + ".*"}, QDir::Files | QDir::Hidden);
                    for (const auto& file : records)
                        (void)motrack::recoverPairedDocuments(path(file));
                    Session other(shared);
                    other.setMass(12);
                    ASSERT_EQ(other.pair(shared), SaveOutcome::Saved);
                };
            EXPECT_EQ(view->saveCurrentWorkspace(), !meanwhile);
            EXPECT_TRUE(answer.text.contains("Another window or an earlier session")) << answer.text.toStdString();
            EXPECT_DOUBLE_EQ(mass(path(name + ".motrack")), meanwhile ? 12 : 5);
            EXPECT_EQ(view->isWindowModified(), meanwhile);
            if (!meanwhile)
                continue;
            EXPECT_TRUE(view->statusBar()->currentMessage().contains(name + ".trk has changed since"));
            // Now the user knows, and may replace the newer work.
            answer.replace = true;
            answer.changedQuestions = 0;
            EXPECT_TRUE(view->saveCurrentWorkspace()) << view->statusBar()->currentMessage().toStdString();
            EXPECT_EQ(answer.changedQuestions, 1);
            EXPECT_DOUBLE_EQ(mass(path(name + ".motrack")), 5);
        }
    }
}

TEST_F(SaveConflictRecovery, ReplaceDoesNotFinishAnotherInterruptedSave)
{
    for (const bool bound : {false, true})
    {
        SCOPED_TRACE(bound);
        const auto name = QString("shared%1").arg(bound);
        const auto shared = path(name + ".trk");
        const auto second = path(QString("second%1.trk").arg(bound));
        const auto view = edited(path("lab.trk"), bound);
        interruptOther(path("lab.trk"), shared, 11);
        EXPECT_FALSE(view->saveTrackerProject(shared));
        AnswerRecovery answer(true);
        answer.replace = true;
        answer.whileOpen = [&] // The other window finishes its save, and saves newer work.
        {
            const auto records = QDir(path({})).entryList({'.' + name + ".*"}, QDir::Files | QDir::Hidden);
            for (const auto& file : records)
                (void)motrack::recoverPairedDocuments(path(file));
            Session other(shared);
            other.setMass(12);
            ASSERT_EQ(other.pair(shared), SaveOutcome::Saved);
        };
        const auto secondFiles = [&]
        {
            QHash<QString, QByteArray> contents;
            for (const auto& file : files().filter(QFileInfo(second).completeBaseName()))
                contents.insert(file, bytes(path(file)));
            return contents;
        };
        QHash<QString, QByteArray> interrupted;
        answer.whileChangedOpen = [&] // Now a save of this window to other files is interrupted.
        {
            whileWriting(second, [] { throw std::runtime_error("Interrupted."); }, 3);
            EXPECT_FALSE(view->saveTrackerProject(second));
            motrack::detail::setProtectionObserver(nullptr);
            interrupted = secondFiles();
        };
        // Replace agrees to the shared files. Nobody was asked about the second save.
        EXPECT_FALSE(view->saveCurrentWorkspace());
        EXPECT_EQ(answer.changedQuestions, 1);
        EXPECT_FALSE(interrupted.isEmpty());
        EXPECT_EQ(secondFiles(), interrupted);
        EXPECT_DOUBLE_EQ(mass(path(name + ".motrack")), 12);
        EXPECT_TRUE(view->isWindowModified());
        EXPECT_TRUE(view->statusBar()->currentMessage().startsWith("Finish the interrupted save"))
            << view->statusBar()->currentMessage().toStdString();
    }
}

TEST_F(SaveConflictRecovery, TheFileDialogsMayChooseTheNameOfADeletedFile)
{
    const auto check = [&](motrack::MainWindow& window, const QString& file, const char* command, bool paired)
    {
        SCOPED_TRACE(file.toStdString());
        ASSERT_TRUE(motrack::test::editMass(window, 5));
        ASSERT_TRUE(QFile::remove(file));
        EXPECT_FALSE(paired ? window.saveTrackerProject(file) : window.saveWorkspace(file));
        EXPECT_FALSE(QFile::exists(file));
        saveAs(window, command, file);
        EXPECT_TRUE(QFile::exists(file)) << window.statusBar()->currentMessage().toStdString();
        EXPECT_FALSE(window.isWindowModified());
    };
    const auto native = project();
    const auto original = bytes(path("lab.trk"));
    motrack::MainWindow alone;
    ASSERT_TRUE(alone.loadProject(native));
    check(alone, native, "saveWorkspace", false);
    ASSERT_TRUE(alone.loadProject(path("lab.trk")));
    check(alone, path("lab.trk"), "saveTrackerProject", true);

    put(path("lab.trk"), original);
    auto workspace = std::make_shared<motrack::WorkspaceContext>();
    auto input = motrack::prepareWorkspaceInput(native);
    const auto opened = motrack::adoptWorkspaceInput(workspace->session(), input);
    motrack::MainWindow bound(workspace, opened.documents.front());
    check(bound, native, "saveWorkspace", false);
}

TEST_F(SaveConflictRecovery, ABoundPairReportsBothFiles)
{
    auto input = motrack::prepareWorkspaceInput(path("lab.trk"));
    auto workspace = std::make_shared<motrack::WorkspaceContext>();
    const auto opened = motrack::adoptWorkspaceInput(workspace->session(), input);
    motrack::MainWindow view(workspace, opened.documents.front());
    ASSERT_TRUE(motrack::test::editMass(view, 5));
    ASSERT_TRUE(view.saveTrackerProject(path("lab.trk")));
    ASSERT_TRUE(motrack::test::editMass(view, 6));
    changeOutside(path("lab.trk"));
    ASSERT_TRUE(QFile::remove(path("lab.motrack")));
    EXPECT_FALSE(view.saveTrackerProject(path("lab.trk")));
    const auto message = view.statusBar()->currentMessage();
    EXPECT_TRUE(message.contains("lab.trk has changed since")) << message.toStdString();
    EXPECT_TRUE(message.contains("lab.motrack was deleted or moved")) << message.toStdString();
    EXPECT_TRUE(view.isWindowModified());
}

} // namespace
