#include "paired_save.hpp"

#include "filesystem_path.hpp"
#include "local_media_path.hpp"
#include "reduced_documents.hpp"
#include "track_edits.hpp"
#include "tracker_archive.hpp"
#include "tracker_writer.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <new>
#include <stdexcept>

namespace
{
QString fixture(const QString& name = "linked-images.trk")
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/linked-images/" + name;
}

QByteArray bytes(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        throw std::runtime_error("Could not read paired-save test file.");
    return file.readAll();
}

void put(const QString& path, const QByteArray& data)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size())
        throw std::runtime_error("Could not write paired-save test file.");
}

motrack::WorkspaceDocument editedDocument()
{
    auto document = motrack::importTrackerDocument(fixture());
    motrack::TrackEdits edits;
    if (!edits.setPointMassValue(document.project, 0, 5.0) || !edits.markPointMass(document.project, 0, {.frame = 1, .x = 8, .y = 12}))
        throw std::runtime_error("Could not edit paired-save fixture.");
    return document;
}

QStringList files(const QTemporaryDir& directory)
{
    return QDir(directory.path()).entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDir::Name);
}

QJsonObject record(const QString& path)
{
    return QJsonDocument::fromJson(bytes(path)).object();
}

QString stage(const QString& recovery, int index)
{
    const auto name = record(recovery).value("outputs").toArray().at(index).toObject().value("stage").toString();
    return QFileInfo(recovery).absoluteDir().filePath(name);
}

TEST(PairedSave, NativeCopiesPreserveDestinationsOnCancellationAndPendingRecovery)
{
    QTemporaryDir temporary;
    const auto target = temporary.filePath("saved.trk");
    const auto native = temporary.filePath("saved.motrack");
    const auto document = editedDocument();
    auto snapshot = document;
    motrack::rebaseWorkspaceMedia(snapshot, fixture(), native);
    put(native, "previous native");
    const auto original = bytes(native);
    std::atomic_bool cancelled{true};
    EXPECT_THROW(motrack::writeNativeDocument(native, snapshot, &cancelled), std::exception);
    EXPECT_EQ(bytes(native), original);
    EXPECT_THROW(motrack::writeNativeDocument(temporary.filePath("wrong.txt"), snapshot), motrack::ProjectError);
    EXPECT_THROW(motrack::writeNativeDocument(temporary.filePath("missing/saved.motrack"), snapshot), motrack::ProjectError);
    cancelled = false;
    const auto partial =
        motrack::writePairedDocuments(target,
                                      document,
                                      fixture(),
                                      &cancelled,
                                      [&](auto progress) { cancelled = progress == motrack::PairedSaveProgress::StandardSaved; });
    ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired);
    EXPECT_EQ(bytes(native), original);
    try
    {
        motrack::writeNativeDocument(native, snapshot);
        ADD_FAILURE() << "Native copy overwrote a pending paired save";
    }
    catch (const motrack::SaveDestinationError& error)
    {
        EXPECT_EQ(error.conflict(), motrack::SaveDestinationConflict::PendingRecovery);
    }
    EXPECT_EQ(bytes(native), original);
    ASSERT_EQ(motrack::recoverPairedDocuments(partial.recoveryPath).status, motrack::PairedSaveStatus::Saved);
    const auto saved = motrack::writeNativeDocument(native, snapshot);
    EXPECT_TRUE(saved.saved);
    EXPECT_GT(saved.observation, 0);
    EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project), motrack::test::reduced(snapshot.project));
}

TEST(PairedSave, SavesAndRecoversTextThatStartsWithAByteOrderMark)
{
    const std::string mark = "\xEF\xBB\xBF";
    QTemporaryDir temporary;
    const auto source = temporary.filePath("source.trk");
    QFile baseline(QString::fromUtf8(MOTRACK_FIXTURES) + "/native/baseline.trk");
    ASSERT_TRUE(baseline.open(QIODevice::ReadOnly));
    auto xml = baseline.readAll();
    const auto unnamed = xml;
    xml.replace(">mass A</property>", QByteArray(">") + mark.c_str() + "mass A</property>");
    ASSERT_NE(xml, unnamed);
    put(source, xml);
    const auto document = motrack::importTrackerDocument(source);
    const auto view = motrack::legacyProject(document.project);
    ASSERT_EQ(view.pointMasses.front().name, mark + "mass A");
    const auto target = temporary.filePath("saved.trk");
    const auto native = temporary.filePath("saved.motrack");
    std::atomic_bool cancelled{false};
    const auto partial = motrack::writePairedDocuments(
        target, document, source, &cancelled, [&](auto progress) { cancelled = progress == motrack::PairedSaveProgress::StandardSaved; });
    ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired);
    ASSERT_EQ(motrack::recoverPairedDocuments(partial.recoveryPath).status, motrack::PairedSaveStatus::Saved);
    EXPECT_EQ(motrack::legacyProject(motrack::readWorkspaceDocument(native).project), view);
}

TEST(PairedSave, PostCommitObserverFailuresStillReturnTheWrittenNativeResult)
{
    QTemporaryDir temporary;
    const auto native = temporary.filePath("observed.motrack");
    auto snapshot = editedDocument();
    motrack::rebaseWorkspaceMedia(snapshot, fixture(), native);
    std::uint64_t previous = 0;
    for (const bool allocationFailure : {false, true})
    {
        motrack::NativeSaveResult saved;
        EXPECT_NO_THROW(saved = motrack::writeNativeDocument(native,
                                                             snapshot,
                                                             nullptr,
                                                             [&](auto)
                                                             {
                                                                 if (allocationFailure)
                                                                     throw std::bad_alloc{};
                                                                 throw std::runtime_error("Progress observer failed");
                                                             }));
        EXPECT_TRUE(saved.saved);
        EXPECT_GT(saved.observation, previous);
        EXPECT_EQ(saved.mediaLocations, snapshot.mediaLocations);
        EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project), motrack::test::reduced(snapshot.project));
        previous = saved.observation;
    }
}

TEST(PairedSave, SavesBothLinkedDocumentsAndKeepsTheInputSnapshot)
{
    QTemporaryDir temporary;
    const auto input = fixture();
    const auto originalBytes = bytes(input);
    const auto document = editedDocument();
    const auto original = motrack::test::reduced(document.project);
    const auto destination = temporary.filePath(QString::fromUtf8("élève & paired.trk"));
    std::vector<motrack::PairedSaveProgress> progress;
    const auto result =
        motrack::writePairedDocuments(destination, document, input, nullptr, [&progress](auto state) { progress.push_back(state); });
    ASSERT_EQ(result.status, motrack::PairedSaveStatus::Saved) << result.diagnostic.toStdString();
    EXPECT_TRUE(result.standardCurrent);
    EXPECT_TRUE(result.nativeCurrent);
    EXPECT_TRUE(result.recoveryPath.isEmpty());
    EXPECT_EQ(progress,
              (std::vector{motrack::PairedSaveProgress::StandardPrepared,
                           motrack::PairedSaveProgress::NativePrepared,
                           motrack::PairedSaveProgress::RecoveryRecorded,
                           motrack::PairedSaveProgress::StandardSaved,
                           motrack::PairedSaveProgress::NativeSaved}));
    const auto native = motrack::readWorkspaceDocument(result.nativePath);
    const auto standard = motrack::importTrackerDocument(result.standardPath);
    EXPECT_EQ(motrack::test::reduced(native.project), motrack::test::reduced(standard.project));
    EXPECT_DOUBLE_EQ(motrack::test::reduced(native.project).pointMasses.at(0).mass, 5.0);
    EXPECT_EQ(motrack::test::reduced(native.project).pointMasses.at(0).marks, original.pointMasses.at(0).marks);
    if (!motrack::test::source(native))
        FAIL() << "Saved native source envelope is missing.";
    EXPECT_EQ(motrack::test::requiredSource(native).xml, originalBytes.toStdString());
    ASSERT_EQ(motrack::test::reduced(native.project).clip.mediaReferences.size(), 4u);
    for (std::size_t i = 0; i < motrack::test::reduced(native.project).clip.mediaReferences.size(); ++i)
    {
        const auto resolved =
            motrack::resolveLocalMediaPath(result.nativePath, motrack::test::reduced(native.project).clip.mediaReferences[i]);
        EXPECT_EQ(bytes(resolved), bytes(fixture(QString("images/frame%1.png").arg(i))));
    }
    EXPECT_EQ(motrack::test::reduced(document.project), original);
    EXPECT_EQ(bytes(input), originalBytes);
    const auto standardBytes = bytes(result.standardPath);
    const auto nativeBytes = bytes(result.nativePath);
    const auto repeated = motrack::writePairedDocuments(destination, document, input);
    EXPECT_EQ(repeated.status, motrack::PairedSaveStatus::Saved) << repeated.diagnostic.toStdString();
    EXPECT_EQ(bytes(result.standardPath), standardBytes);
    EXPECT_EQ(bytes(result.nativePath), nativeBytes);
    EXPECT_EQ(files(temporary).size(), 2);
}

TEST(PairedSave, LongAsciiAndUnicodeNamesShareNativePairedAndRecoveryLocks)
{
    for (const auto& stem : {QString(240, 'a'), QString::fromUtf8("é").repeated(120)})
    {
        SCOPED_TRACE(stem.toStdString());
        QTemporaryDir temporary;
        const auto target = temporary.filePath(stem + ".trk");
        const auto native = temporary.filePath(stem + ".motrack");
        const auto document = editedDocument();
        auto snapshot = document;
        motrack::rebaseWorkspaceMedia(snapshot, fixture(), native);
        ASSERT_TRUE(motrack::writeNativeDocument(native, snapshot).saved);
        const auto original = bytes(native);
        std::atomic_bool cancelled{false};
        bool checked = false;
        const auto partial = motrack::writePairedDocuments(
            target,
            document,
            fixture(),
            &cancelled,
            [&](auto state)
            {
                if (state == motrack::PairedSaveProgress::StandardPrepared)
                {
                    checked = true;
                    EXPECT_THROW(motrack::writeNativeDocument(native, snapshot), motrack::SaveDestinationError);
                    EXPECT_EQ(motrack::writePairedDocuments(target, document, fixture()).status, motrack::PairedSaveStatus::Failed);
                    EXPECT_EQ(motrack::recoverPairedDocuments(temporary.filePath(stem + '!')).status,
                              motrack::PairedSaveStatus::RecoveryRequired);
                }
                cancelled = state == motrack::PairedSaveProgress::StandardSaved;
            });
        ASSERT_TRUE(checked);
        ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired) << partial.diagnostic.toStdString();
        EXPECT_EQ(partial.recoveryPath, temporary.filePath(stem + '!'));
        EXPECT_EQ(bytes(native), original);
        EXPECT_THROW(motrack::writeNativeDocument(native, snapshot), motrack::SaveDestinationError);
        const auto blocked = motrack::writePairedDocuments(target, document, fixture());
        EXPECT_EQ(blocked.status, motrack::PairedSaveStatus::RecoveryRequired);
        EXPECT_EQ(blocked.recoveryIdentity, partial.recoveryIdentity);
        const auto recovered = motrack::recoverPairedDocuments(partial.recoveryPath);
        ASSERT_EQ(recovered.status, motrack::PairedSaveStatus::Saved) << recovered.diagnostic.toStdString();
        EXPECT_EQ(recovered.recoveryIdentity, partial.recoveryIdentity);
        EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project),
                  motrack::test::reduced(motrack::importTrackerDocument(target).project));
        EXPECT_EQ(motrack::test::reduced(motrack::importTrackerDocument(target).project), motrack::test::reduced(snapshot.project));
        EXPECT_TRUE(motrack::writeNativeDocument(native, snapshot).saved);
        EXPECT_EQ(files(temporary), (QStringList{stem + ".motrack", stem + ".trk"}));
    }
}

TEST(PairedSave, LongNamesFollowFilesystemCaseIdentityForEverySaveEntryPoint)
{
    QTemporaryDir temporary;
    const auto stem = QString(240, 'a');
    const auto target = temporary.filePath(stem + ".trk");
    const auto other = temporary.filePath(stem.toUpper() + ".trk");
    const auto otherNative = temporary.filePath(stem.toUpper() + ".motrack");
    const auto document = editedDocument();
    std::atomic_bool cancelled{false};
    const auto partial = motrack::writePairedDocuments(
        target, document, fixture(), &cancelled, [&](auto state) { cancelled = state == motrack::PairedSaveProgress::StandardSaved; });
    ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired);
    const bool aliases = QFileInfo::exists(other);
    auto snapshot = document;
    motrack::rebaseWorkspaceMedia(snapshot, fixture(), otherNative);
    if (aliases)
        EXPECT_THROW(motrack::writeNativeDocument(otherNative, snapshot), motrack::SaveDestinationError);
    else
        EXPECT_TRUE(motrack::writeNativeDocument(otherNative, snapshot).saved);
    const auto next = motrack::writePairedDocuments(other, document, fixture());
    EXPECT_EQ(next.status, aliases ? motrack::PairedSaveStatus::RecoveryRequired : motrack::PairedSaveStatus::Saved);
    EXPECT_EQ(next.recoveryIdentity == partial.recoveryIdentity, aliases);
    const auto recovery = motrack::recoverPairedDocuments(temporary.filePath(stem.toUpper() + '!'));
    EXPECT_EQ(recovery.status, aliases ? motrack::PairedSaveStatus::Saved : motrack::PairedSaveStatus::RecoveryNotNeeded);
    EXPECT_EQ(recovery.recoveryIdentity == partial.recoveryIdentity, aliases);
    if (!aliases)
        ASSERT_EQ(motrack::recoverPairedDocuments(partial.recoveryPath).status, motrack::PairedSaveStatus::Saved);
    EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(partial.nativePath).project), motrack::test::reduced(snapshot.project));
}

TEST(PairedSave, BothJournalFormsBlockReplacementAndRemainDistinctRecoverySlots)
{
    QTemporaryDir temporary;
    const auto target = temporary.filePath("saved.trk");
    const auto native = temporary.filePath("saved.motrack");
    const auto document = editedDocument();
    std::atomic_bool cancelled{false};
    const auto partial = motrack::writePairedDocuments(
        target, document, fixture(), &cancelled, [&](auto state) { cancelled = state == motrack::PairedSaveProgress::RecoveryRecorded; });
    ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired);
    const auto compact = temporary.filePath("saved!");
    ASSERT_TRUE(QFile::copy(partial.recoveryPath, compact));
    const auto before = files(temporary);
    const auto conflicting = motrack::recoverPairedDocuments(compact);
    EXPECT_EQ(conflicting.status, motrack::PairedSaveStatus::RecoveryRequired);
    EXPECT_NE(conflicting.recoveryIdentity, partial.recoveryIdentity);
    EXPECT_EQ(motrack::recoverPairedDocuments(partial.recoveryPath).status, motrack::PairedSaveStatus::RecoveryRequired);
    EXPECT_EQ(files(temporary), before);
    EXPECT_FALSE(QFileInfo::exists(target));
    EXPECT_FALSE(QFileInfo::exists(native));
    ASSERT_TRUE(QFile::remove(partial.recoveryPath));
    const auto blocked = motrack::writePairedDocuments(target, document, fixture());
    EXPECT_EQ(blocked.status, motrack::PairedSaveStatus::RecoveryRequired);
    EXPECT_EQ(blocked.recoveryPath, compact);
    EXPECT_EQ(blocked.recoveryIdentity, conflicting.recoveryIdentity);
    EXPECT_THROW(motrack::writeNativeDocument(native, document), motrack::SaveDestinationError);
    ASSERT_EQ(motrack::recoverPairedDocuments(compact).status, motrack::PairedSaveStatus::Saved);
    EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project),
              motrack::test::reduced(motrack::importTrackerDocument(target).project));
    EXPECT_EQ(files(temporary), (QStringList{"saved.motrack", "saved.trk"}));
}

TEST(PairedSave, LongExistingLegacyClaimsArePreservedWithoutCreatingUnremovableLocks)
{
    QTemporaryDir temporary;
    const auto stem = QString(231, 'a');
    const auto claim = temporary.filePath('.' + stem + ".motrack-save.lock");
    put(claim, "existing lock");
    const auto document = editedDocument();
    EXPECT_EQ(motrack::writePairedDocuments(temporary.filePath(stem + ".trk"), document, fixture()).status,
              motrack::PairedSaveStatus::Failed);
    EXPECT_THROW(motrack::writeNativeDocument(temporary.filePath(stem + ".motrack"), document), motrack::ProjectError);
    EXPECT_EQ(motrack::recoverPairedDocuments(temporary.filePath(stem + '!')).status, motrack::PairedSaveStatus::RecoveryRequired);
    EXPECT_EQ(bytes(claim), "existing lock");
    EXPECT_EQ(files(temporary), (QStringList{QFileInfo(claim).fileName()}));
}

TEST(PairedSave, SavesAnArchivePairAfterTheOriginalInputIsRemoved)
{
    QTemporaryDir temporary;
    const auto input = temporary.filePath("input.trz");
    ASSERT_TRUE(QFile::copy(fixture("multitab-images.trz"), input));
    auto payload = std::make_shared<motrack::TrackerArchive>(motrack::TrackerArchive::open(input));
    auto document = motrack::importTrackerDocument(payload->projectPath("experiment.trk"));
    payload->resolveMedia(document.project, "experiment.trk");
    document.archivePayload = payload;
    document.archiveMember = "experiment.trk";
    const auto originalArchive = bytes(payload->sourcePath());
    const auto otherExperiment = bytes(payload->projectPath("second.trk"));
    motrack::TrackEdits edits;
    ASSERT_TRUE(edits.setPointMassValue(document.project, 0, 5));
    ASSERT_TRUE(edits.markPointMass(document.project, 0, {.frame = 1, .x = 8, .y = 12}));
    const auto expectedProject = motrack::test::reduced(document.project);
    ASSERT_TRUE(QFile::remove(input));
    const auto result = motrack::writePairedDocuments(temporary.filePath("saved.trz"), document, input);
    ASSERT_EQ(result.status, motrack::PairedSaveStatus::Saved) << result.diagnostic.toStdString();
    document = {};
    payload.reset();
    const auto native = motrack::readWorkspaceDocument(result.nativePath);
    ASSERT_TRUE(native.archivePayload);
    EXPECT_EQ(motrack::test::reduced(native.project), expectedProject);
    EXPECT_EQ(bytes(native.archivePayload->sourcePath()), originalArchive);
    const auto standard = motrack::TrackerArchive::open(result.standardPath);
    EXPECT_EQ(standard.projects(), native.archivePayload->projects());
    EXPECT_EQ(bytes(standard.projectPath("second.trk")), otherExperiment);
    const auto selected = motrack::importTrackerDocument(standard.projectPath("experiment.trk"));
    EXPECT_EQ(motrack::test::reduced(selected.project).pointMasses, motrack::test::reduced(native.project).pointMasses);
    for (int i = 0; i < 4; ++i)
    {
        const auto member = QString("images/frame%1.png").arg(i);
        EXPECT_EQ(bytes(QDir(standard.root()).filePath(member)), bytes(fixture(member)));
    }
    EXPECT_EQ(files(temporary), (QStringList{"saved.motrack", "saved.trz"}));
}

TEST(PairedSave, CancellationAtEveryBoundaryRetainsARecoverablePair)
{
    using Progress = motrack::PairedSaveProgress;
    const auto document = editedDocument();
    for (const auto boundary :
         {Progress::StandardPrepared, Progress::NativePrepared, Progress::RecoveryRecorded, Progress::StandardSaved, Progress::NativeSaved})
    {
        SCOPED_TRACE(static_cast<int>(boundary));
        QTemporaryDir temporary;
        std::atomic_bool cancelled{false};
        const auto result = motrack::writePairedDocuments(temporary.filePath("saved.trk"),
                                                          document,
                                                          fixture(),
                                                          &cancelled,
                                                          [&cancelled, boundary](auto state) { cancelled = state == boundary; });
        const bool journaled = boundary >= Progress::RecoveryRecorded;
        EXPECT_EQ(result.status, journaled ? motrack::PairedSaveStatus::RecoveryRequired : motrack::PairedSaveStatus::Cancelled);
        EXPECT_EQ(result.standardCurrent, boundary >= Progress::StandardSaved);
        EXPECT_EQ(result.nativeCurrent, boundary >= Progress::NativeSaved);
        EXPECT_EQ(QFileInfo::exists(result.standardPath), boundary >= Progress::StandardSaved);
        EXPECT_EQ(QFileInfo::exists(result.nativePath), boundary >= Progress::NativeSaved);
        if (!journaled)
        {
            EXPECT_TRUE(files(temporary).empty());
            continue;
        }
        ASSERT_TRUE(QFileInfo::exists(result.recoveryPath));
        EXPECT_EQ(motrack::writePairedDocuments(result.standardPath, document, fixture()).status,
                  motrack::PairedSaveStatus::RecoveryRequired);
        const auto savedFiles = files(temporary);
        EXPECT_EQ(motrack::recoverPairedDocuments(result.recoveryPath, &cancelled).status, motrack::PairedSaveStatus::RecoveryRequired);
        EXPECT_EQ(files(temporary), savedFiles);
        cancelled = false;
        const auto recovered = motrack::recoverPairedDocuments(result.recoveryPath, &cancelled);
        ASSERT_EQ(recovered.status, motrack::PairedSaveStatus::Saved) << recovered.diagnostic.toStdString();
        EXPECT_TRUE(recovered.standardCurrent && recovered.nativeCurrent);
        EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(recovered.nativePath).project),
                  motrack::test::reduced(motrack::importTrackerDocument(recovered.standardPath).project));
        EXPECT_EQ(files(temporary), (QStringList{"saved.motrack", "saved.trk"}));
    }
}

TEST(PairedSave, RefusesExternalChangesDuringRecoveryAndPreservesThePreviousCompanion)
{
    const auto document = editedDocument();
    for (const int changed : {0, 1})
    {
        SCOPED_TRACE(changed);
        QTemporaryDir temporary;
        const auto target = temporary.filePath("saved.trk");
        const auto initial = motrack::writePairedDocuments(target, motrack::importTrackerDocument(fixture()), fixture());
        ASSERT_EQ(initial.status, motrack::PairedSaveStatus::Saved);
        const auto previousNative = bytes(initial.nativePath);
        std::atomic_bool cancelled{false};
        const auto partial =
            motrack::writePairedDocuments(target,
                                          document,
                                          fixture(),
                                          &cancelled,
                                          [&cancelled](auto state) { cancelled = state == motrack::PairedSaveProgress::StandardSaved; });
        ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired);
        EXPECT_EQ(bytes(partial.nativePath), previousNative);
        EXPECT_DOUBLE_EQ(motrack::test::reduced(motrack::importTrackerDocument(target).project).pointMasses.at(0).mass, 5);
        const auto changedPath = changed == 0 ? target : partial.nativePath;
        const auto restore = bytes(changedPath);
        put(changedPath, "external edit");
        const auto beforeStandard = bytes(target);
        const auto beforeNative = bytes(partial.nativePath);
        const auto refused = motrack::recoverPairedDocuments(partial.recoveryPath);
        EXPECT_EQ(refused.status, motrack::PairedSaveStatus::RecoveryRequired);
        EXPECT_EQ(bytes(target), beforeStandard);
        EXPECT_EQ(bytes(partial.nativePath), beforeNative);
        EXPECT_EQ(refused.standardCurrent, changed == 1);
        put(changedPath, restore);
        const auto recovered = motrack::recoverPairedDocuments(partial.recoveryPath);
        ASSERT_EQ(recovered.status, motrack::PairedSaveStatus::Saved) << recovered.diagnostic.toStdString();
        EXPECT_DOUBLE_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(partial.nativePath).project).pointMasses.at(0).mass, 5);
    }
}

TEST(PairedSave, RefusesChangedOrMissingStagesButCanFinishInterruptedCleanup)
{
    const auto document = editedDocument();
    for (const int kind : {0, 1, 2, 3})
    {
        SCOPED_TRACE(kind);
        QTemporaryDir temporary;
        std::atomic_bool cancelled{false};
        const auto boundary = kind < 2 ? motrack::PairedSaveProgress::StandardSaved : motrack::PairedSaveProgress::NativeSaved;
        const auto partial = motrack::writePairedDocuments(temporary.filePath("saved.trk"),
                                                           document,
                                                           fixture(),
                                                           &cancelled,
                                                           [&cancelled, boundary](auto state) { cancelled = state == boundary; });
        ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired);
        const auto prepared = stage(partial.recoveryPath, 1);
        const auto original = bytes(prepared);
        if (kind == 0 || kind == 3)
            put(prepared, "changed stage");
        else
            ASSERT_TRUE(QFile::remove(prepared));
        auto recovered = motrack::recoverPairedDocuments(partial.recoveryPath);
        if (kind != 2)
        {
            EXPECT_EQ(recovered.status, motrack::PairedSaveStatus::RecoveryRequired);
            EXPECT_TRUE(QFileInfo::exists(partial.recoveryPath));
            put(prepared, original);
            recovered = motrack::recoverPairedDocuments(partial.recoveryPath);
        }
        EXPECT_EQ(recovered.status, motrack::PairedSaveStatus::Saved) << recovered.diagnostic.toStdString();
        EXPECT_EQ(files(temporary), (QStringList{"saved.motrack", "saved.trk"}));
    }
}

TEST(PairedSave, InvalidRecoveryRecordsCannotReplaceEitherOutput)
{
    QTemporaryDir temporary;
    std::atomic_bool cancelled{false};
    const auto document = editedDocument();
    const auto partial =
        motrack::writePairedDocuments(temporary.filePath("saved.trk"),
                                      document,
                                      fixture(),
                                      &cancelled,
                                      [&cancelled](auto state) { cancelled = state == motrack::PairedSaveProgress::RecoveryRecorded; });
    ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired);
    const auto original = bytes(partial.recoveryPath);
    const auto initial = record(partial.recoveryPath);
    const std::vector<std::function<void(QJsonObject&)>> mutations{[](auto& json) { json["version"] = 2; },
                                                                   [](auto& json) { json["format"] = "Other"; },
                                                                   [](auto& json) { json["outputs"] = QJsonArray{}; },
                                                                   [](auto& json)
                                                                   {
                                                                       auto outputs = json["outputs"].toArray();
                                                                       outputs[0] = false;
                                                                       json["outputs"] = outputs;
                                                                   }};
    for (const auto& mutate : mutations)
    {
        auto json = initial;
        mutate(json);
        put(partial.recoveryPath, QJsonDocument(json).toJson());
        EXPECT_EQ(motrack::recoverPairedDocuments(partial.recoveryPath).status, motrack::PairedSaveStatus::RecoveryRequired);
        EXPECT_FALSE(QFileInfo::exists(partial.standardPath));
        EXPECT_FALSE(QFileInfo::exists(partial.nativePath));
    }
    // A record nested too deeply is refused before Qt parses it (#441), and neither output is written.
    put(partial.recoveryPath, "{\"deep\":" + QByteArray(1'000, '[') + QByteArray(1'000, ']') + "}");
    const auto deep = motrack::recoverPairedDocuments(partial.recoveryPath);
    EXPECT_EQ(deep.status, motrack::PairedSaveStatus::RecoveryRequired);
    EXPECT_TRUE(deep.diagnostic.contains("nested too deeply")) << deep.diagnostic.toStdString();
    EXPECT_FALSE(QFileInfo::exists(partial.standardPath));
    EXPECT_FALSE(QFileInfo::exists(partial.nativePath));
    for (int kind = 0; kind < 12; ++kind)
    {
        SCOPED_TRACE(kind);
        auto json = initial;
        auto outputs = json["outputs"].toArray();
        auto item = outputs[0].toObject();
        switch (kind)
        {
        case 0:
            item["name"] = "../outside.trk";
            break;
        case 1:
            item["stage"] = "../outside.trk";
            break;
        case 2:
            item["stage"] = item["name"];
            break;
        case 3:
            item["name"] = "other.trk";
            break;
        case 4:
            item["stage"] = ".motrack-stage-invalid.motrack";
            break;
        case 5:
            item.remove("before");
            break;
        case 6:
            item["before"] = false;
            break;
        case 7:
            item["after"] = QJsonObject{{"size", 1.5}, {"sha256", QString(64, 'a')}};
            break;
        case 8:
            item["after"] = QJsonObject{{"size", -1}, {"sha256", QString(64, 'a')}};
            break;
        case 9:
            item["after"] = QJsonObject{{"size", 0}, {"sha256", QString(64, 'a')}};
            break;
        case 10:
            item["after"] = QJsonObject{{"size", 1}, {"sha256", "wrong"}};
            break;
        case 11:
            item["after"] = QJsonObject{{"size", 1000000000}, {"sha256", QString(64, 'a')}};
            break;
        default:
            break;
        }
        outputs[0] = item;
        json["outputs"] = outputs;
        put(partial.recoveryPath, QJsonDocument(json).toJson());
        EXPECT_EQ(motrack::recoverPairedDocuments(partial.recoveryPath).status, motrack::PairedSaveStatus::RecoveryRequired);
        EXPECT_FALSE(QFileInfo::exists(partial.standardPath));
        EXPECT_FALSE(QFileInfo::exists(partial.nativePath));
    }
    for (const auto& invalid : {QByteArray{}, QByteArray("{"), QByteArray(65537, ' ')})
    {
        put(partial.recoveryPath, invalid);
        EXPECT_EQ(motrack::recoverPairedDocuments(partial.recoveryPath).status, motrack::PairedSaveStatus::RecoveryRequired);
    }
    put(partial.recoveryPath, original);
    EXPECT_EQ(motrack::recoverPairedDocuments(partial.recoveryPath).status, motrack::PairedSaveStatus::Saved);
    EXPECT_EQ(files(temporary), (QStringList{"saved.motrack", "saved.trk"}));
}

TEST(PairedSave, AJournalUnderAnotherStemCannotWriteAnUnlockedPair)
{
    for (const auto* aliasName : {".other.motrack-save.json", "other!"})
        for (const bool hardLink : {false, true})
        {
            SCOPED_TRACE(hardLink);
            QTemporaryDir temporary;
            std::atomic_bool cancelled{false};
            const auto partial = motrack::writePairedDocuments(temporary.filePath("saved.trk"),
                                                               editedDocument(),
                                                               fixture(),
                                                               &cancelled,
                                                               [&cancelled](auto state)
                                                               { cancelled = state == motrack::PairedSaveProgress::RecoveryRecorded; });
            ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired);
            const auto alias = temporary.filePath(aliasName);
            if (hardLink)
            {
                std::error_code error;
                std::filesystem::create_hard_link(motrack::toFilesystemPath(partial.recoveryPath), motrack::toFilesystemPath(alias), error);
                ASSERT_FALSE(error) << error.message();
            }
            else
                ASSERT_TRUE(QFile::copy(partial.recoveryPath, alias));
            const auto original = bytes(partial.recoveryPath);
            const auto before = files(temporary);
            const auto rejected = motrack::recoverPairedDocuments(alias);
            EXPECT_EQ(rejected.status, motrack::PairedSaveStatus::RecoveryRequired);
            EXPECT_FALSE(rejected.standardCurrent || rejected.nativeCurrent);
            EXPECT_EQ(bytes(partial.recoveryPath), original);
            EXPECT_EQ(bytes(alias), original);
            EXPECT_EQ(files(temporary), before);
            ASSERT_TRUE(QFile::remove(alias));
            EXPECT_EQ(motrack::recoverPairedDocuments(partial.recoveryPath).status, motrack::PairedSaveStatus::Saved);
        }
}

TEST(PairedSave, IdentifiesDifferentTransactionsAtTheSameRecoveryPath)
{
    QTemporaryDir temporary;
    const auto target = temporary.filePath("saved.trk");
    QString previous;
    for (int i = 0; i < 2; ++i)
    {
        std::atomic_bool cancelled{false};
        const auto partial =
            motrack::writePairedDocuments(target,
                                          editedDocument(),
                                          fixture(),
                                          &cancelled,
                                          [&cancelled](auto state) { cancelled = state == motrack::PairedSaveProgress::StandardSaved; });
        ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired);
        ASSERT_FALSE(partial.transactionId.isEmpty());
        EXPECT_NE(partial.transactionId, previous);
        EXPECT_EQ(record(partial.recoveryPath).value("transaction").toString(), partial.transactionId);
        const auto blocked = motrack::writePairedDocuments(target, editedDocument(), fixture());
        EXPECT_EQ(blocked.status, motrack::PairedSaveStatus::RecoveryRequired);
        EXPECT_EQ(blocked.transactionId, partial.transactionId);
        const auto recovered = motrack::recoverPairedDocuments(partial.recoveryPath);
        ASSERT_EQ(recovered.status, motrack::PairedSaveStatus::Saved);
        EXPECT_EQ(recovered.transactionId, partial.transactionId);
        previous = partial.transactionId;
    }
}

TEST(PairedSave, ChecksTheExpectedTransactionBeforeRecoveryCanChangeEitherOutput)
{
    QTemporaryDir temporary;
    const auto target = temporary.filePath("saved.trk");
    std::atomic_bool cancelled{false};
    const auto interrupt = [&cancelled](auto state)
    {
        cancelled = state == motrack::PairedSaveProgress::StandardSaved;
    };
    const auto first = motrack::writePairedDocuments(target, editedDocument(), fixture(), &cancelled, interrupt);
    ASSERT_EQ(first.status, motrack::PairedSaveStatus::RecoveryRequired);
    ASSERT_EQ(motrack::recoverPairedDocuments(first.recoveryPath).status, motrack::PairedSaveStatus::Saved);
    const auto absent = motrack::recoverPairedDocuments(first.recoveryPath, nullptr, {}, first.transactionId);
    EXPECT_EQ(absent.status, motrack::PairedSaveStatus::RecoveryNotNeeded);
    EXPECT_EQ(absent.transactionId, first.transactionId);
    EXPECT_FALSE(absent.standardCurrent || absent.nativeCurrent);
    auto newer = editedDocument();
    motrack::TrackEdits edits;
    ASSERT_TRUE(edits.setPointMassValue(newer.project, 0, 7));
    cancelled = false;
    const auto second = motrack::writePairedDocuments(target, newer, fixture(), &cancelled, interrupt);
    ASSERT_EQ(second.status, motrack::PairedSaveStatus::RecoveryRequired);
    ASSERT_NE(second.transactionId, first.transactionId);
    const auto standard = bytes(target);
    const auto native = bytes(second.nativePath);
    const auto journal = bytes(second.recoveryPath);
    const auto unidentified = motrack::recoverPairedDocuments(second.recoveryPath, nullptr, {}, QString{});
    EXPECT_EQ(unidentified.status, motrack::PairedSaveStatus::RecoveryRequired);
    EXPECT_EQ(unidentified.transactionId, second.transactionId);
    EXPECT_FALSE(unidentified.standardCurrent || unidentified.nativeCurrent);
    EXPECT_EQ(bytes(target), standard);
    EXPECT_EQ(bytes(second.nativePath), native);
    EXPECT_EQ(bytes(second.recoveryPath), journal);
    const auto refused = motrack::recoverPairedDocuments(first.recoveryPath, nullptr, {}, first.transactionId);
    EXPECT_EQ(refused.status, motrack::PairedSaveStatus::RecoveryRequired);
    EXPECT_EQ(refused.transactionId, second.transactionId);
    EXPECT_FALSE(refused.standardCurrent || refused.nativeCurrent);
    EXPECT_EQ(bytes(target), standard);
    EXPECT_EQ(bytes(second.nativePath), native);
    EXPECT_EQ(bytes(second.recoveryPath), journal);
    EXPECT_EQ(motrack::recoverPairedDocuments(second.recoveryPath, nullptr, {}, "invalid").status,
              motrack::PairedSaveStatus::RecoveryRequired);
    EXPECT_EQ(motrack::recoverPairedDocuments(second.recoveryPath, nullptr, {}, second.transactionId).status,
              motrack::PairedSaveStatus::Saved);
    EXPECT_DOUBLE_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(second.nativePath).project).pointMasses.at(0).mass, 7);
}

TEST(PairedSave, RefusesRecoveryWithAnInvalidTransactionIdentity)
{
    QTemporaryDir temporary;
    std::atomic_bool cancelled{false};
    const auto partial =
        motrack::writePairedDocuments(temporary.filePath("saved.trk"),
                                      editedDocument(),
                                      fixture(),
                                      &cancelled,
                                      [&cancelled](auto state) { cancelled = state == motrack::PairedSaveProgress::StandardSaved; });
    ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired);
    const auto original = bytes(partial.recoveryPath);
    for (const auto* value : {"", "invalid", "00000000-0000-0000-0000-000000000000"})
    {
        auto invalid = QJsonDocument::fromJson(original).object();
        invalid["transaction"] = value;
        put(partial.recoveryPath, QJsonDocument(invalid).toJson());
        const auto failed = motrack::recoverPairedDocuments(partial.recoveryPath);
        EXPECT_EQ(failed.status, motrack::PairedSaveStatus::RecoveryRequired);
        EXPECT_FALSE(failed.standardCurrent || failed.nativeCurrent);
        EXPECT_FALSE(QFileInfo::exists(partial.nativePath));
    }
    put(partial.recoveryPath, original);
    const auto recovered = motrack::recoverPairedDocuments(partial.recoveryPath);
    EXPECT_EQ(recovered.status, motrack::PairedSaveStatus::Saved);
    EXPECT_EQ(recovered.transactionId, partial.transactionId);
}

TEST(PairedSave, RecoversAfterTheWriterProcessExitsWithoutCleanup)
{
    for (const auto& stem : {QString("saved"), QString(240, 'a'), QString::fromUtf8("é").repeated(120)})
    {
        SCOPED_TRACE(stem.toStdString());
        QTemporaryDir temporary;
        QProcess child;
        const auto target = temporary.filePath(stem + ".trk");
        child.start(QString::fromUtf8(MOTRACK_CORPUS_PROBE), {"--interrupt-paired-save", fixture(), target});
        ASSERT_TRUE(child.waitForStarted(5000));
        ASSERT_TRUE(child.waitForFinished(15000));
        ASSERT_EQ(child.exitStatus(), QProcess::NormalExit) << child.readAllStandardError().toStdString();
        ASSERT_EQ(child.exitCode(), 0) << child.readAllStandardError().toStdString();
        EXPECT_TRUE(QFileInfo::exists(target));
        EXPECT_FALSE(QFileInfo::exists(temporary.filePath(stem + ".motrack")));
        const auto recovery = stem == "saved" ? QString(".saved.motrack-save.json") : stem + '!';
        const auto result = motrack::recoverPairedDocuments(temporary.filePath(recovery));
        ASSERT_EQ(result.status, motrack::PairedSaveStatus::Saved) << result.diagnostic.toStdString();
        EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(result.nativePath).project),
                  motrack::test::reduced(motrack::importTrackerDocument(target).project));
        EXPECT_EQ(files(temporary), (QStringList{stem + ".motrack", stem + ".trk"}));
    }
}

TEST(PairedSave, RetainedMediaCannotBeOverwrittenAfterItsProjectDirectoryIsRemoved)
{
    for (const auto* mediaName : {"saved.trk", "saved.motrack"})
    {
        SCOPED_TRACE(mediaName);
        QTemporaryDir temporary;
        ASSERT_TRUE(QDir(temporary.path()).mkdir("import"));
        ASSERT_TRUE(QDir(temporary.path()).mkdir("media"));
        const auto input = temporary.filePath("import/input.trk");
        put(input, bytes(fixture()));
        const auto standard = temporary.filePath("media/saved.trk");
        const auto native = temporary.filePath("media/saved.motrack");
        put(standard, "keep standard");
        put(native, "keep native");
        put(temporary.filePath(QString("media/") + mediaName), bytes(fixture("images/frame0.png")));
        const auto standardBefore = bytes(standard);
        const auto nativeBefore = bytes(native);
        auto document = motrack::importTrackerDocument(input);
        motrack::test::changeProject(document,
                                     [&](motrack::LegacyProject& project)
                                     {
                                         for (int frame = 0; frame < 4; ++frame)
                                             project.clip.mediaReferences[static_cast<std::size_t>(frame)] =
                                                 fixture("images/frame" + QString::number(frame) + ".png").toStdString();
                                     });
        motrack::test::changeProject(document,
                                     [&](motrack::LegacyProject& project)
                                     { project.clip.mediaReferences.front() = (QString("../media/") + mediaName).toStdString(); });
        motrack::retainWorkspaceMediaLocations(document, input);
        ASSERT_TRUE(QFile::remove(input));
        ASSERT_TRUE(QDir(temporary.path()).rmdir("import"));
        const auto result = motrack::writePairedDocuments(standard, document, input);
        EXPECT_EQ(result.status, motrack::PairedSaveStatus::Failed);
        EXPECT_FALSE(result.standardCurrent || result.nativeCurrent);
        EXPECT_EQ(bytes(standard), standardBefore);
        EXPECT_EQ(bytes(native), nativeBefore);
    }
}

TEST(PairedSave, ReconcilesAnAbsentUnidentifiedJournalWithOrderedObservations)
{
    QTemporaryDir temporary;
    const auto target = temporary.filePath("saved.trk");
    std::atomic_bool cancelled{false};
    const auto document = editedDocument();
    const auto partial =
        motrack::writePairedDocuments(target,
                                      document,
                                      fixture(),
                                      &cancelled,
                                      [&cancelled](auto state) { cancelled = state == motrack::PairedSaveProgress::StandardSaved; });
    ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired);
    ASSERT_GT(partial.observation, 0u);
    const auto journal = bytes(partial.recoveryPath);
    put(partial.recoveryPath, "temporarily unreadable journal");
    const auto blocked = motrack::writePairedDocuments(target, document, fixture());
    ASSERT_EQ(blocked.status, motrack::PairedSaveStatus::RecoveryRequired);
    EXPECT_TRUE(blocked.transactionId.isEmpty());
    EXPECT_GT(blocked.observation, partial.observation);
    put(partial.recoveryPath, journal);
    const auto external = motrack::recoverPairedDocuments(partial.recoveryPath);
    ASSERT_EQ(external.status, motrack::PairedSaveStatus::Saved);
    EXPECT_GT(external.observation, blocked.observation);
    const auto standardBefore = bytes(target);
    const auto nativeBefore = bytes(partial.nativePath);
    const auto absent = motrack::recoverPairedDocuments(partial.recoveryPath, nullptr, {}, QString{});
    EXPECT_EQ(absent.status, motrack::PairedSaveStatus::RecoveryNotNeeded);
    EXPECT_TRUE(absent.transactionId.isEmpty());
    EXPECT_FALSE(absent.standardCurrent || absent.nativeCurrent);
    EXPECT_GT(absent.observation, external.observation);
    EXPECT_EQ(bytes(target), standardBefore);
    EXPECT_EQ(bytes(partial.nativePath), nativeBefore);
}

TEST(PairedSave, LinkedMediaCollisionChecksFollowFilesystemIdentity)
{
    for (const auto* mediaName : {"saved.MOTRACK", "saved.TRK", "saved.motrack", "saved.trk"})
    {
        SCOPED_TRACE(mediaName);
        QTemporaryDir temporary;
        ASSERT_TRUE(QDir().mkpath(temporary.filePath("images")));
        for (int i = 0; i < 4; ++i)
            ASSERT_TRUE(
                QFile::copy(fixture(QString("images/frame%1.png").arg(i)), temporary.filePath(QString("images/frame%1.png").arg(i))));
        const auto media = temporary.filePath(mediaName);
        const auto original = bytes(fixture("images/frame0.png"));
        put(media, original);
        const auto source = temporary.filePath("input.trk");
        auto xml = bytes(fixture());
        xml.replace("images/frame0.png", mediaName);
        put(source, xml);
        const auto document = motrack::importTrackerDocument(source);
        const bool collision = QFileInfo::exists(temporary.filePath("saved.trk")) || QFileInfo::exists(temporary.filePath("saved.motrack"));
        bool prepared = false;
        const auto result = motrack::writePairedDocuments(
            temporary.filePath("saved.trk"), document, source, nullptr, [&prepared](auto) { prepared = true; });
        EXPECT_EQ(result.status, collision ? motrack::PairedSaveStatus::Failed : motrack::PairedSaveStatus::Saved);
        EXPECT_EQ(result.diagnostic.contains("overwrite linked media"), collision);
        EXPECT_EQ(prepared, !collision);
        EXPECT_EQ(result.standardCurrent && result.nativeCurrent, !collision);
        EXPECT_TRUE(result.recoveryPath.isEmpty());
        EXPECT_EQ(bytes(media), original);
        EXPECT_TRUE(QDir(temporary.path()).entryList({".motrack-stage-*"}, QDir::Files | QDir::Hidden).isEmpty());
    }
}

TEST(PairedSave, RejectsPreparedStagesChangedAfterTheirValidation)
{
    using Progress = motrack::PairedSaveProgress;
    for (const int kind : {0, 1, 2})
    {
        SCOPED_TRACE(kind);
        QTemporaryDir temporary;
        const auto target = temporary.filePath("saved.trk");
        const auto native = temporary.filePath("saved.motrack");
        put(target, "previous standard");
        put(native, "previous native");
        bool changed = false;
        const auto result = motrack::writePairedDocuments(
            target,
            editedDocument(),
            fixture(),
            nullptr,
            [&](auto state)
            {
                if (state != (kind == 0 ? Progress::StandardPrepared : Progress::NativePrepared))
                    return;
                const auto names =
                    QDir(temporary.path())
                        .entryList({kind == 2 ? ".motrack-stage-*.motrack" : ".motrack-stage-*.trk"}, QDir::Files | QDir::Hidden);
                if (names.size() != 1)
                    throw std::runtime_error("Expected one prepared stage.");
                put(temporary.filePath(names.front()), "changed after validation");
                changed = true;
            });
        EXPECT_TRUE(changed);
        EXPECT_EQ(result.status, motrack::PairedSaveStatus::Failed);
        EXPECT_FALSE(result.standardCurrent || result.nativeCurrent);
        EXPECT_TRUE(result.recoveryPath.isEmpty());
        EXPECT_EQ(bytes(target), "previous standard");
        EXPECT_EQ(bytes(native), "previous native");
        EXPECT_EQ(files(temporary), (QStringList{"saved.motrack", "saved.trk"}));
    }
}

TEST(PairedSave, DetectsDestinationChangesDuringPreparationAndCleansStages)
{
    QTemporaryDir temporary;
    const auto target = temporary.filePath("saved.trk");
    const auto native = temporary.filePath("saved.motrack");
    put(target, "previous standard");
    put(native, "previous native");
    const auto result = motrack::writePairedDocuments(target,
                                                      editedDocument(),
                                                      fixture(),
                                                      nullptr,
                                                      [&](auto state)
                                                      {
                                                          if (state == motrack::PairedSaveProgress::NativePrepared)
                                                              put(target, "external edit");
                                                      });
    EXPECT_EQ(result.status, motrack::PairedSaveStatus::Failed);
    EXPECT_FALSE(result.standardCurrent || result.nativeCurrent);
    EXPECT_EQ(bytes(target), "external edit");
    EXPECT_EQ(bytes(native), "previous native");
    EXPECT_EQ(files(temporary), (QStringList{"saved.motrack", "saved.trk"}));
}

TEST(PairedSave, AStandardConflictDuringTheSecondCommitPreservesThePreviousCompanion)
{
    QTemporaryDir temporary;
    const auto target = temporary.filePath("saved.trk");
    const auto original = motrack::writePairedDocuments(target, motrack::importTrackerDocument(fixture()), fixture());
    ASSERT_EQ(original.status, motrack::PairedSaveStatus::Saved);
    const auto previousNative = bytes(original.nativePath);
    const auto partial = motrack::writePairedDocuments(target,
                                                       editedDocument(),
                                                       fixture(),
                                                       nullptr,
                                                       [&](auto state)
                                                       {
                                                           if (state == motrack::PairedSaveProgress::StandardSaved)
                                                               put(target, "external edit");
                                                       });
    ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired);
    EXPECT_FALSE(partial.standardCurrent);
    EXPECT_FALSE(partial.nativeCurrent);
    EXPECT_EQ(bytes(target), "external edit");
    EXPECT_EQ(bytes(original.nativePath), previousNative);
    put(target, bytes(stage(partial.recoveryPath, 0)));
    EXPECT_EQ(motrack::recoverPairedDocuments(partial.recoveryPath).status, motrack::PairedSaveStatus::Saved);
}

TEST(PairedSave, ACorruptCompletedStageCannotPermitAnotherDestinationReplacement)
{
    for (const int changed : {0, 1})
    {
        SCOPED_TRACE(changed);
        QTemporaryDir temporary;
        const auto target = temporary.filePath("saved.trk");
        const auto original = motrack::writePairedDocuments(target, motrack::importTrackerDocument(fixture()), fixture());
        ASSERT_EQ(original.status, motrack::PairedSaveStatus::Saved);
        const auto previousNative = bytes(original.nativePath);
        std::atomic_bool cancelled{false};
        const auto partial =
            motrack::writePairedDocuments(target,
                                          editedDocument(),
                                          fixture(),
                                          &cancelled,
                                          [&cancelled](auto state) { cancelled = state == motrack::PairedSaveProgress::StandardSaved; });
        ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired);
        const auto staged = stage(partial.recoveryPath, changed);
        const auto restore = bytes(staged);
        put(staged, "corrupt prepared data");
        EXPECT_EQ(motrack::recoverPairedDocuments(partial.recoveryPath).status, motrack::PairedSaveStatus::RecoveryRequired);
        EXPECT_EQ(bytes(original.nativePath), previousNative);
        EXPECT_EQ(bytes(staged), "corrupt prepared data");
        put(staged, restore);
        EXPECT_EQ(motrack::recoverPairedDocuments(partial.recoveryPath).status, motrack::PairedSaveStatus::Saved);
    }
}

TEST(PairedSave, FinalConflictsAndUnreadableOutputsClearOnlyTheirCurrentFlags)
{
    for (const int kind : {0, 1, 2, 3})
    {
        SCOPED_TRACE(kind);
        QTemporaryDir temporary;
        const auto target = temporary.filePath("saved.trk");
        const auto changed = temporary.filePath(kind == 0 ? "saved.trk" : "saved.motrack");
        const auto result = motrack::writePairedDocuments(target,
                                                          editedDocument(),
                                                          fixture(),
                                                          nullptr,
                                                          [&](auto state)
                                                          {
                                                              if (state != motrack::PairedSaveProgress::NativeSaved)
                                                                  return;
                                                              if (kind == 2)
                                                              {
                                                                  if (!QFile::remove(changed) || !QDir().mkdir(changed))
                                                                      throw std::runtime_error("Could not prepare unreadable output.");
                                                              }
                                                              else
                                                                  put(changed, "external edit");
                                                              if (kind == 3)
                                                                  put(target, "another external edit");
                                                          });
        ASSERT_EQ(result.status, motrack::PairedSaveStatus::RecoveryRequired);
        EXPECT_EQ(result.standardCurrent, kind == 1 || kind == 2);
        EXPECT_EQ(result.nativeCurrent, kind == 0);
        if (kind == 2)
            ASSERT_TRUE(QDir().rmdir(changed));
        put(changed, bytes(stage(result.recoveryPath, kind == 0 ? 0 : 1)));
        if (kind == 3)
            put(target, bytes(stage(result.recoveryPath, 0)));
        EXPECT_EQ(motrack::recoverPairedDocuments(result.recoveryPath).status, motrack::PairedSaveStatus::Saved);
    }
}

TEST(PairedSave, RecoveryReportsTheCompleteCompanionEvenWhenTheStandardFileConflicts)
{
    for (const bool unreadable : {false, true})
    {
        SCOPED_TRACE(unreadable);
        QTemporaryDir temporary;
        std::atomic_bool cancelled{false};
        const auto partial =
            motrack::writePairedDocuments(temporary.filePath("saved.trk"),
                                          editedDocument(),
                                          fixture(),
                                          &cancelled,
                                          [&cancelled](auto state) { cancelled = state == motrack::PairedSaveProgress::NativeSaved; });
        ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired);
        const auto companion = bytes(partial.nativePath);
        if (unreadable)
        {
            ASSERT_TRUE(QFile::remove(partial.standardPath));
            ASSERT_TRUE(QDir().mkdir(partial.standardPath));
        }
        else
            put(partial.standardPath, "external edit");
        const auto refused = motrack::recoverPairedDocuments(partial.recoveryPath);
        EXPECT_EQ(refused.status, motrack::PairedSaveStatus::RecoveryRequired);
        EXPECT_FALSE(refused.standardCurrent);
        EXPECT_TRUE(refused.nativeCurrent);
        EXPECT_EQ(bytes(partial.nativePath), companion);
        if (unreadable)
            ASSERT_TRUE(QDir().rmdir(partial.standardPath));
        put(partial.standardPath, bytes(stage(partial.recoveryPath, 0)));
        EXPECT_EQ(motrack::recoverPairedDocuments(partial.recoveryPath).status, motrack::PairedSaveStatus::Saved);
    }
}

TEST(PairedSave, ReportsAdapterCancellationBeforeCommitAsCancelled)
{
    QTemporaryDir temporary;
    std::atomic_bool cancelled{false};
    const auto result = motrack::writePairedDocuments(temporary.filePath("saved.trk"),
                                                      editedDocument(),
                                                      fixture(),
                                                      &cancelled,
                                                      [&](auto state)
                                                      {
                                                          if (state == motrack::PairedSaveProgress::StandardPrepared)
                                                          {
                                                              cancelled = true;
                                                              throw motrack::ProjectError("Adapter cancellation");
                                                          }
                                                      });
    EXPECT_EQ(result.status, motrack::PairedSaveStatus::Cancelled);
    EXPECT_FALSE(result.standardCurrent || result.nativeCurrent);
    EXPECT_TRUE(files(temporary).empty());
}

TEST(PairedSave, AnOldLiveOwnerLockRemainsProtectedWithoutNativeLocking)
{
    QTemporaryDir temporary;
    const auto document = editedDocument();
    bool checked = false;
    const auto result = motrack::writePairedDocuments(
        temporary.filePath("saved.trk"),
        document,
        fixture(),
        nullptr,
        [&](auto state)
        {
            if (state != motrack::PairedSaveProgress::StandardPrepared)
                return;
            checked = true;
            // Copy the active owner's real Qt lock identity to a second claimed lock without
            // an OS advisory lock, simulating a filesystem that lacks that additional protection.
            const auto claim = temporary.filePath(".claimed.motrack-save.lock");
            const auto owner = bytes(temporary.filePath(".saved.motrack-save.lock"));
            put(claim, owner);
            QFile age(claim);
            if (!age.open(QIODevice::ReadWrite) ||
                !age.setFileTime(QDateTime::currentDateTimeUtc().addSecs(-120), QFileDevice::FileModificationTime))
                throw std::runtime_error("Could not age the fallback lock fixture.");
            age.close();
            const auto nested = motrack::writePairedDocuments(temporary.filePath("claimed.trk"), document, fixture());
            EXPECT_EQ(nested.status, motrack::PairedSaveStatus::Failed);
            EXPECT_TRUE(nested.diagnostic.contains("already in progress"));
            const auto recovery = motrack::recoverPairedDocuments(temporary.filePath(".claimed.motrack-save.json"));
            EXPECT_EQ(recovery.status, motrack::PairedSaveStatus::RecoveryRequired);
            EXPECT_TRUE(recovery.diagnostic.contains("already in progress"));
            EXPECT_EQ(bytes(claim), owner);
            EXPECT_FALSE(QFileInfo::exists(temporary.filePath("claimed.trk")));
            EXPECT_TRUE(QFile::remove(claim));
        });
    EXPECT_TRUE(checked);
    EXPECT_EQ(result.status, motrack::PairedSaveStatus::Saved) << result.diagnostic.toStdString();
    EXPECT_EQ(files(temporary), (QStringList{"saved.motrack", "saved.trk"}));
}

TEST(PairedSave, RefusesInvalidInputsUnsupportedDocumentsAndConcurrentWritersBeforeCommit)
{
    QTemporaryDir temporary;
    const auto document = editedDocument();
    std::atomic_bool cancelled{true};
    EXPECT_EQ(motrack::writePairedDocuments(temporary.filePath("saved.trk"), document, fixture(), &cancelled).status,
              motrack::PairedSaveStatus::Cancelled);
    for (const auto* name : {"saved.json", "missing/saved.trk", ".trk", "bad:name.trk"})
        EXPECT_EQ(motrack::writePairedDocuments(temporary.filePath(name), document, fixture()).status, motrack::PairedSaveStatus::Failed);
    EXPECT_TRUE(files(temporary).empty());
    const auto destination = temporary.filePath("saved.trk");
    const auto native = temporary.filePath("saved.motrack");
    put(destination, "previous standard");
    put(native, "previous native");
    auto unsupported = document;
    motrack::test::changeReduced(unsupported,
                                 [](motrack::LegacyProject&, std::optional<motrack::TrackerSource>& source) { source.reset(); });
    EXPECT_EQ(motrack::writePairedDocuments(destination, unsupported, fixture()).status, motrack::PairedSaveStatus::Failed);
    EXPECT_EQ(bytes(destination), "previous standard");
    EXPECT_EQ(bytes(native), "previous native");
    bool nestedCalled = false;
    const auto result = motrack::writePairedDocuments(destination,
                                                      document,
                                                      fixture(),
                                                      nullptr,
                                                      [&](auto state)
                                                      {
                                                          if (state == motrack::PairedSaveProgress::StandardPrepared)
                                                          {
                                                              nestedCalled = true;
                                                              const auto nested =
                                                                  motrack::writePairedDocuments(destination, document, fixture());
                                                              EXPECT_EQ(nested.status, motrack::PairedSaveStatus::Failed);
                                                              EXPECT_TRUE(nested.diagnostic.contains("already in progress"));
                                                          }
                                                      });
    EXPECT_TRUE(nestedCalled);
    EXPECT_EQ(result.status, motrack::PairedSaveStatus::Saved) << result.diagnostic.toStdString();
    EXPECT_EQ(files(temporary), (QStringList{"saved.motrack", "saved.trk"}));
    EXPECT_EQ(motrack::recoverPairedDocuments(temporary.filePath("wrong.json")).status, motrack::PairedSaveStatus::RecoveryRequired);
}

#ifndef Q_OS_WIN
TEST(PairedSave, ReturnsRefreshedBindingsForImagesRestoredThroughAnAlias)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(QDir(temporary.path()).mkpath("import"));
    ASSERT_TRUE(QDir(temporary.path()).mkpath("media"));
    ASSERT_TRUE(QDir(temporary.path()).mkpath("exports"));
    const auto input = temporary.filePath("import/input.trk");
    put(input, bytes(fixture()));
    auto document = motrack::importTrackerDocument(input);
    motrack::retainWorkspaceMediaLocations(document, input);
    const auto media = temporary.filePath("media");
    const auto alias = temporary.filePath("import/images");
    ASSERT_TRUE(QFile::link(media, alias));
    for (int frame = 0; frame < 4; ++frame)
    {
        const auto name = "frame" + QString::number(frame) + ".png";
        ASSERT_TRUE(QFile::copy(fixture("images/" + name), media + '/' + name));
    }
    const auto result = motrack::writePairedDocuments(temporary.filePath("exports/first.trk"), document, input);
    ASSERT_EQ(result.status, motrack::PairedSaveStatus::Saved) << result.diagnostic.toStdString();
    for (int frame = 0; frame < 4; ++frame)
    {
        const auto name = "frame" + QString::number(frame) + ".png";
        EXPECT_EQ(result.mediaLocations.value("images/" + name), media + '/' + name);
    }
    document.mediaLocations = result.mediaLocations;
    ASSERT_TRUE(QFile::remove(input));
    ASSERT_TRUE(QFile::remove(alias));
    ASSERT_TRUE(QDir(temporary.path()).rmdir("import"));
    const auto resaved = motrack::writePairedDocuments(temporary.filePath("exports/second.trk"), document, input);
    ASSERT_EQ(resaved.status, motrack::PairedSaveStatus::Saved) << resaved.diagnostic.toStdString();
    const auto standard = motrack::importTrackerDocument(resaved.standardPath);
    const auto native = motrack::readWorkspaceDocument(resaved.nativePath);
    EXPECT_EQ(motrack::test::reduced(standard.project).clip.mediaReferences, motrack::test::reduced(native.project).clip.mediaReferences);
    for (int frame = 0; frame < 4; ++frame)
    {
        const auto name = "frame" + QString::number(frame) + ".png";
        EXPECT_EQ(motrack::test::reduced(standard.project).clip.mediaReferences.at(frame), ("../media/" + name).toStdString());
    }
}

TEST(PairedSave, RejectsFileAliasesAndRecoversThroughADirectoryAlias)
{
    QTemporaryDir temporary;
    const auto physical = temporary.filePath("physical");
    const auto alias = temporary.filePath("alias");
    ASSERT_TRUE(QDir().mkdir(physical));
    ASSERT_TRUE(QFile::link(physical, alias));
    const auto document = editedDocument();
    const auto standard = physical + "/saved.trk";
    const auto native = physical + "/saved.motrack";
    const auto outside = temporary.filePath("outside.trk");
    for (const bool existing : {false, true})
    {
        SCOPED_TRACE(existing);
        if (existing)
            put(outside, "unrelated original");
        for (const auto& linked : {standard, native})
        {
            ASSERT_TRUE(QFile::link(outside, linked));
            EXPECT_EQ(motrack::writePairedDocuments(alias + "/saved.trk", document, fixture()).status, motrack::PairedSaveStatus::Failed);
            EXPECT_TRUE(QFileInfo(linked).isSymLink());
            if (existing)
                EXPECT_EQ(bytes(outside), "unrelated original");
            else
                EXPECT_FALSE(QFileInfo::exists(outside));
            ASSERT_TRUE(QFile::remove(linked));
        }
    }
    std::atomic_bool cancelled{false};
    const auto partial =
        motrack::writePairedDocuments(alias + "/saved.trk",
                                      document,
                                      fixture(),
                                      &cancelled,
                                      [&cancelled](auto state) { cancelled = state == motrack::PairedSaveProgress::StandardSaved; });
    ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired);
    const auto prepared = stage(partial.recoveryPath, 1);
    const auto preparedBytes = bytes(prepared);
    ASSERT_TRUE(QFile::remove(prepared));
    put(outside, preparedBytes);
    ASSERT_TRUE(QFile::link(outside, prepared));
    EXPECT_EQ(motrack::recoverPairedDocuments(partial.recoveryPath).status, motrack::PairedSaveStatus::RecoveryRequired);
    EXPECT_EQ(bytes(outside), preparedBytes);
    ASSERT_TRUE(QFile::remove(prepared));
    put(prepared, preparedBytes);
    const auto recoveryAlias = temporary.filePath(".saved.motrack-save.json");
    ASSERT_TRUE(QFile::link(partial.recoveryPath, recoveryAlias));
    EXPECT_EQ(motrack::recoverPairedDocuments(recoveryAlias).status, motrack::PairedSaveStatus::RecoveryRequired);
    const auto result = motrack::recoverPairedDocuments(alias + "/.saved.motrack-save.json");
    ASSERT_EQ(result.status, motrack::PairedSaveStatus::Saved) << result.diagnostic.toStdString();
    const auto reopened = motrack::readWorkspaceDocument(result.nativePath);
    for (std::size_t i = 0; i < motrack::test::reduced(reopened.project).clip.mediaReferences.size(); ++i)
        EXPECT_EQ(
            bytes(motrack::resolveLocalMediaPath(result.nativePath, motrack::test::reduced(reopened.project).clip.mediaReferences[i])),
            bytes(fixture(QString("images/frame%1.png").arg(i))));
}
#endif
} // namespace
