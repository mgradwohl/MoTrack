#include "archive_group.hpp"
#include "paired_save.hpp"
#include "protected_originals.hpp"
#include "track_edits.hpp"
#include "tracker_archive.hpp"
#include "tracker_tabset.hpp"
#include "tracker_writer.hpp"
#include "workspace_storage.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

/// Every writer must refuse to replace the original of a damaged project, also for another project, and leave its bytes
/// and everything else in the folder as they were.
namespace
{

using motrack::DestinationCheck;
using motrack::PairedSaveProgress;
using motrack::PairedSaveStatus;
using motrack::protectOriginal;

QByteArray damagedBytes()
{
    return "the damaged original";
}

QString fixture(const QString& name = "linked-images.trk")
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/linked-images/" + name;
}

/// A healthy project, which knows nothing about the damaged one.
motrack::WorkspaceDocument healthyDocument()
{
    auto document = motrack::importTrackerDocument(fixture());
    motrack::TrackEdits edits;
    if (!edits.setPointMassValue(document.project, 0, 5.0))
        throw std::runtime_error("Could not edit the fixture.");
    return document;
}

motrack::WorkspaceDocument archiveDocument(const std::shared_ptr<motrack::TrackerArchive>& archive, const char* name)
{
    auto document = motrack::importTrackerDocument(archive->projectPath(name));
    archive->resolveMedia(document.project, name);
    document.archivePayload = archive;
    document.archiveMember = name;
    motrack::TrackEdits edits;
    if (!edits.setPointMassValue(document.project, 0, 5.0))
        throw std::runtime_error("Could not edit the archive fixture.");
    return document;
}

std::shared_ptr<motrack::TrackerArchive> openArchive()
{
    return std::make_shared<motrack::TrackerArchive>(motrack::TrackerArchive::open(fixture("multitab-images.trz")));
}

motrack::ArchiveGroup healthyGroup()
{
    const auto archive = openArchive();
    auto group = motrack::makeArchiveGroup(archiveDocument(archive, "experiment.trk"));
    static_cast<void>(motrack::appendArchiveGroupDocument(group, archiveDocument(archive, "second.trk")));
    return group;
}

/// What the observer should do, since it is a plain function. It runs on the test's thread.
std::function<void(const QString&)> beforeCheck;

class ProtectedWriters : public testing::Test
{
  protected:
    void SetUp() override
    {
        ASSERT_TRUE(m_Directory.isValid());
    }

    /// Also after a test that ended early, so that no later test uses its observer and local variables.
    void TearDown() override
    {
        motrack::detail::setProtectionObserver(nullptr);
        beforeCheck = nullptr;
    }

    [[nodiscard]] QString path(const QString& name) const
    {
        return m_Directory.filePath(name);
    }

    void put(const QString& name, const QByteArray& bytes = damagedBytes()) const
    {
        QFile file(path(name));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(file.write(bytes), bytes.size());
    }

    [[nodiscard]] QByteArray bytes(const QString& name) const
    {
        QFile file(path(name));
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("(missing)");
    }

    [[nodiscard]] QStringList files() const
    {
        return QDir(m_Directory.path()).entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDir::Name);
    }

    /// Runs a writer for `name`, which must refuse it for this reason and leave the folder as it was.
    void expectRefused(const QString& name,
                       const std::function<void(const QString&)>& write,
                       DestinationCheck reason = DestinationCheck::Protected) const
    {
        SCOPED_TRACE(name.toStdString());
        const auto before = files();
        const auto contents = bytes(name);
        try
        {
            write(path(name));
            ADD_FAILURE() << "The writer replaced a protected file.";
        }
        catch (const motrack::ProtectedDestinationError& error)
        {
            EXPECT_EQ(error.reason(), reason);
        }
        EXPECT_EQ(bytes(name), contents);
        EXPECT_EQ(files(), before);
    }

  private:
    QTemporaryDir m_Directory;
};

TEST_F(ProtectedWriters, EachWriterRefusesTheOriginalAndACopyOfIt)
{
    const auto document = healthyDocument();
    const auto archive = openArchive();
    const auto member = archiveDocument(archive, "experiment.trk");
    const auto group = healthyGroup();
    struct Writer
    {
        QString name;
        std::function<void(const QString&)> write;
    };
    const std::vector<Writer> writers{
        {.name = "document.motrack", .write = [&](const QString& to) { motrack::writeNativeDocument(to, document); }},
        {.name = "unlocked.motrack", .write = [&](const QString& to) { motrack::writeWorkspaceDocument(to, document); }},
        {.name = "member.motrack", .write = [&](const QString& to) { motrack::writeNativeDocument(to, member); }},
        {.name = "unlocked-member.motrack", .write = [&](const QString& to) { motrack::writeWorkspaceDocument(to, member); }},
        {.name = "group.motrack", .write = [&](const QString& to) { motrack::writeNativeArchiveGroup(to, group); }},
        {.name = "unlocked-group.motrack", .write = [&](const QString& to) { motrack::writeArchiveGroup(to, group); }},
        {.name = "export.trk", .write = [&](const QString& to) { motrack::writeTrackerDocument(to, document, fixture()); }},
        {.name = "export.trz", .write = [&](const QString& to) { motrack::writeTrackerArchiveDocument(to, member); }},
        {.name = "images.trz", .write = [&](const QString& to) { motrack::writeTrackerImagePackageCopy(to, document, fixture()); }},
        {.name = "unlocked-images.trz", .write = [&](const QString& to) { motrack::writeTrackerImagePackage(to, document, fixture()); }}};
    for (const auto& [name, write] : writers)
    {
        put(name);
        auto original = protectOriginal(path(name));
        expectRefused(name, write);
        const auto copy = "copy-" + name;
        put(copy);
        expectRefused(copy, write, DestinationCheck::SameContents);
#ifndef Q_OS_WIN
        // Some writers refuse every link, so this only says that the original is safe.
        ASSERT_TRUE(QFile::link(path(name), path("link-" + name)));
        EXPECT_ANY_THROW(write(path("link-" + name))) << name.toStdString();
        EXPECT_EQ(bytes(name), damagedBytes());
#endif
        // Another file can be written, and so can this one once the damaged project is closed.
        put("other-" + name, "something else");
        EXPECT_NO_THROW(write(path("other-" + name))) << name.toStdString();
        EXPECT_NE(bytes("other-" + name), "something else");
        original.reset();
        EXPECT_NO_THROW(write(path(name))) << name.toStdString();
        EXPECT_NE(bytes(name), damagedBytes());
    }
}

TEST_F(ProtectedWriters, EachWriterChecksAgainJustBeforeItReplacesTheFile)
{
    const auto document = healthyDocument();
    const auto archive = openArchive();
    const auto member = archiveDocument(archive, "experiment.trk");
    const auto group = healthyGroup();
    struct Writer
    {
        QString name;
        std::function<void(const QString&)> write;
        int checks; ///< Of its destination. Fewer would mean that one has gone.
    };
    const std::vector<Writer> writers{
        {.name = "document.motrack", .write = [&](const QString& to) { motrack::writeNativeDocument(to, document); }, .checks = 3},
        {.name = "unlocked.motrack", .write = [&](const QString& to) { motrack::writeWorkspaceDocument(to, document); }, .checks = 2},
        {.name = "member.motrack", .write = [&](const QString& to) { motrack::writeNativeDocument(to, member); }, .checks = 3},
        {.name = "group.motrack", .write = [&](const QString& to) { motrack::writeNativeArchiveGroup(to, group); }, .checks = 3},
        {.name = "export.trk", .write = [&](const QString& to) { motrack::writeTrackerDocument(to, document, fixture()); }, .checks = 1},
        {.name = "export.trz", .write = [&](const QString& to) { motrack::writeTrackerArchiveDocument(to, member); }, .checks = 2},
        {.name = "images.trz",
         .write = [&](const QString& to) { motrack::writeTrackerImagePackageCopy(to, document, fixture()); },
         .checks = 2},
        {.name = "set.trk",
         .write =
             [&](const QString& to)
         {
             if (!motrack::saveTrackerTabset(to, std::vector<motrack::TabsetEntry>{}))
                 throw std::runtime_error("Could not save the tabset.");
         },
         .checks = 1}};
    motrack::detail::setProtectionObserver(
        [](motrack::detail::ProtectionStep step, const QString& file)
        {
            if (step == motrack::detail::ProtectionStep::Checking)
                beforeCheck(file);
        });
    for (const auto& [name, write, checks] : writers)
    {
        SCOPED_TRACE(name.toStdString());
        int count = 0;
        beforeCheck = [&](const QString& file)
        {
            count += QFileInfo(file).fileName() == name ? 1 : 0;
        };
        put(name, "replaced to count the checks");
        EXPECT_NO_THROW(write(path(name)));
        EXPECT_EQ(count, checks);

        // Another project opens the damaged file just before each check, so that check alone has to find it.
        for (int target = 1; target <= checks; ++target)
        {
            SCOPED_TRACE(target);
            put(name);
            std::shared_ptr<const motrack::ProtectedOriginal> original;
            count = 0;
            beforeCheck = [&](const QString& file)
            {
                if (QFileInfo(file).fileName() == name && ++count == target)
                    original = protectOriginal(path(name));
            };
            expectRefused(name, write);
            EXPECT_TRUE(original);
            EXPECT_EQ(count, target); // It stops there.
        }
    }
    motrack::detail::setProtectionObserver(nullptr);
    beforeCheck = nullptr;
}

TEST_F(ProtectedWriters, ATabsetIsRefusedWithItsReason)
{
    // A saved tabset, since anything else is not replaced in any case.
    ASSERT_TRUE(motrack::saveTrackerTabset(path("set.trk"), std::vector<motrack::TabsetEntry>{}).has_value());
    const auto saved = bytes("set.trk");
    auto original = protectOriginal(path("set.trk"));
    expectRefused("set.trk",
                  [](const QString& to)
                  {
                      if (!motrack::saveTrackerTabset(to, std::vector<motrack::TabsetEntry>{}))
                          throw std::runtime_error("Could not save the tabset.");
                  });

    const std::vector<QString> projects;
    const auto refused = motrack::saveTrackerTabsetFiles(path("set.trk"), projects, path(""));
    EXPECT_EQ(refused.status, motrack::TabsetSave::Status::Failed);
    EXPECT_EQ(refused.refusal, std::optional(DestinationCheck::Protected));
    EXPECT_FALSE(refused.diagnostic.empty());
    EXPECT_EQ(refused.diagnostic.find(path("").toStdString()), std::string::npos);
    EXPECT_EQ(bytes("set.trk"), saved);
    EXPECT_EQ(files(), QStringList{"set.trk"});

    original.reset();
    const auto allowed = motrack::saveTrackerTabsetFiles(path("set.trk"), projects, path(""));
    EXPECT_EQ(allowed.status, motrack::TabsetSave::Status::Saved) << allowed.diagnostic;
    EXPECT_EQ(allowed.refusal, std::nullopt);
}

TEST_F(ProtectedWriters, OtherSavesAreToldThatADamagedFileIsStillBeingRead)
{
    const auto document = healthyDocument();
    put("damaged.motrack");
    put("lab.motrack", "healthy native");
    put("lab.trk", "healthy standard");
    bool checked = false;
    beforeCheck = [&](const QString&)
    {
        checked = true;
        expectRefused("lab.motrack", [&](const QString& to) { motrack::writeNativeDocument(to, document); }, DestinationCheck::Reading);
        const auto before = files();
        const auto result = motrack::writePairedDocuments(path("lab.trk"), document, fixture());
        EXPECT_EQ(result.status, PairedSaveStatus::Failed);
        EXPECT_EQ(result.refusal, std::optional(DestinationCheck::Reading));
        EXPECT_TRUE(result.recoveryPath.isEmpty());
        EXPECT_EQ(files(), before);
        // A file that does not exist yet cannot be the damaged one.
        EXPECT_NO_THROW(motrack::writeNativeDocument(path("new.motrack"), document));
    };
    motrack::detail::setProtectionObserver(
        [](motrack::detail::ProtectionStep step, const QString& file)
        {
            if (step == motrack::detail::ProtectionStep::Listed)
                beforeCheck(file);
        });
    const auto original = protectOriginal(path("damaged.motrack"));
    motrack::detail::setProtectionObserver(nullptr);
    beforeCheck = nullptr;
    EXPECT_TRUE(checked);
    // The same saves work a moment later.
    EXPECT_EQ(motrack::writePairedDocuments(path("lab.trk"), document, fixture()).status, PairedSaveStatus::Saved);
}

TEST_F(ProtectedWriters, RecoveryKeepsItsRecordWhileADamagedFileIsRead)
{
    const auto document = healthyDocument();
    put("damaged.motrack");
    put("lab.motrack", "healthy native");
    std::atomic_bool cancelled = false;
    const auto interrupted =
        motrack::writePairedDocuments(path("lab.trk"),
                                      document,
                                      fixture(),
                                      &cancelled,
                                      [&](PairedSaveProgress progress) { cancelled = progress == PairedSaveProgress::RecoveryRecorded; });
    ASSERT_EQ(interrupted.status, PairedSaveStatus::RecoveryRequired);
    const auto before = files();
    beforeCheck = [&](const QString&)
    {
        const auto refused = motrack::recoverPairedDocuments(interrupted.recoveryPath);
        EXPECT_EQ(refused.status, PairedSaveStatus::RecoveryRequired);
        EXPECT_EQ(refused.refusal, std::optional(DestinationCheck::Reading));
        EXPECT_EQ(files(), before);
        EXPECT_EQ(bytes("lab.motrack"), "healthy native");
    };
    motrack::detail::setProtectionObserver(
        [](motrack::detail::ProtectionStep step, const QString& file)
        {
            if (step == motrack::detail::ProtectionStep::Listed)
                beforeCheck(file);
        });
    const auto original = protectOriginal(path("damaged.motrack"));
    motrack::detail::setProtectionObserver(nullptr);
    beforeCheck = nullptr;
    EXPECT_EQ(motrack::recoverPairedDocuments(interrupted.recoveryPath).status, PairedSaveStatus::Saved);
}

TEST_F(ProtectedWriters, NativeStorageChecksAgainJustBeforeItReplacesTheFile)
{
    // Another project can open a damaged file while a large one is being written over it.
    const std::shared_ptr<const motrack::TrackerArchive> archive = openArchive();
    for (const bool withArchive : {false, true})
    {
        SCOPED_TRACE(withArchive);
        put("lab.motrack");
        std::shared_ptr<const motrack::ProtectedOriginal> original;
        EXPECT_THROW(motrack::writeWorkspaceStorage(path("lab.motrack"),
                                                    "{}",
                                                    withArchive ? archive : nullptr,
                                                    nullptr,
                                                    [&](motrack::WorkspaceWriteProgress progress)
                                                    {
                                                        if (progress == motrack::WorkspaceWriteProgress::ReadyToCommit)
                                                            original = protectOriginal(path("lab.motrack"));
                                                    }),
                     motrack::ProtectedDestinationError);
        EXPECT_TRUE(original);
        EXPECT_EQ(bytes("lab.motrack"), damagedBytes());
        EXPECT_EQ(files(), QStringList{"lab.motrack"});
    }
}

TEST_F(ProtectedWriters, APairRefusesEitherOutputBeforeItWritesAnything)
{
    const auto document = healthyDocument();
    for (const QString& name : {QString("lab.motrack"), QString("lab.trk")})
    {
        SCOPED_TRACE(name.toStdString());
        // The companion's name follows from the standard one, so nobody chose it.
        put("lab.motrack", name == "lab.motrack" ? damagedBytes() : "healthy native");
        put("lab.trk", name == "lab.trk" ? damagedBytes() : "healthy standard");
        const auto native = bytes("lab.motrack");
        const auto standard = bytes("lab.trk");
        const auto original = protectOriginal(path(name));
        std::vector<PairedSaveProgress> steps;
        const auto result = motrack::writePairedDocuments(
            path("lab.trk"), document, fixture(), nullptr, [&](PairedSaveProgress progress) { steps.push_back(progress); });
        EXPECT_EQ(result.status, PairedSaveStatus::Failed);
        EXPECT_EQ(result.refusal, std::optional(DestinationCheck::Protected));
        EXPECT_EQ(QFileInfo(result.refusedPath).fileName(), name);
        EXPECT_FALSE(result.standardCurrent || result.nativeCurrent);
        EXPECT_TRUE(result.recoveryPath.isEmpty());
        EXPECT_TRUE(steps.empty());
        EXPECT_EQ(bytes("lab.motrack"), native);
        EXPECT_EQ(bytes("lab.trk"), standard);
        EXPECT_EQ(files(), (QStringList{"lab.motrack", "lab.trk"}));
    }
    put("lab.motrack", "healthy native");
    put("lab.trk", "healthy standard");
    const auto saved = motrack::writePairedDocuments(path("lab.trk"), document, fixture());
    EXPECT_EQ(saved.status, PairedSaveStatus::Saved) << saved.diagnostic.toStdString();
    EXPECT_EQ(saved.refusal, std::nullopt);
}

TEST_F(ProtectedWriters, APairedGroupRefusesEitherOutput)
{
    const auto group = healthyGroup();
    for (const QString& name : {QString("lab.motrack"), QString("lab.trz")})
    {
        SCOPED_TRACE(name.toStdString());
        put("lab.motrack", name == "lab.motrack" ? damagedBytes() : "healthy native");
        put("lab.trz", name == "lab.trz" ? damagedBytes() : "healthy standard");
        const auto original = protectOriginal(path(name));
        const auto result = motrack::writePairedArchiveGroup(path("lab.trz"), group);
        EXPECT_EQ(result.status, PairedSaveStatus::Failed);
        EXPECT_EQ(result.refusal, std::optional(DestinationCheck::Protected));
        EXPECT_EQ(bytes(name), damagedBytes());
        EXPECT_EQ(files(), (QStringList{"lab.motrack", "lab.trz"}));
    }
}

TEST_F(ProtectedWriters, APairChecksAgainAtEveryStep)
{
    const auto document = healthyDocument();
    const auto contents = [](const QString& file)
    {
        QFile input(file);
        return input.open(QIODevice::ReadOnly) ? input.readAll() : QByteArray();
    };
    for (const QString& name : {QString("lab.motrack"), QString("lab.trk")})
    {
        for (const auto step : {PairedSaveProgress::StandardPrepared,
                                PairedSaveProgress::NativePrepared,
                                PairedSaveProgress::RecoveryRecorded,
                                PairedSaveProgress::StandardSaved})
        {
            if (name == "lab.trk" && step == PairedSaveProgress::StandardSaved)
                continue; // It has been replaced by then.
            SCOPED_TRACE(name.toStdString() + ' ' + std::to_string(static_cast<int>(step)));
            QTemporaryDir folder;
            const auto damaged = folder.filePath(name);
            const auto other = folder.filePath(name == "lab.trk" ? "lab.motrack" : "lab.trk");
            QFile file(damaged);
            ASSERT_TRUE(file.open(QIODevice::WriteOnly));
            ASSERT_EQ(file.write(damagedBytes()), damagedBytes().size());
            file.close();
            std::shared_ptr<const motrack::ProtectedOriginal> original;
            const auto result = motrack::writePairedDocuments(folder.filePath("lab.trk"),
                                                              document,
                                                              fixture(),
                                                              nullptr,
                                                              [&](PairedSaveProgress progress)
                                                              {
                                                                  if (progress == step)
                                                                      original = protectOriginal(damaged);
                                                              });
            ASSERT_TRUE(original);
            EXPECT_EQ(contents(damaged), damagedBytes());
            EXPECT_FALSE(result.nativeCurrent);
            EXPECT_EQ(result.refusal, std::optional(DestinationCheck::Protected));
            EXPECT_EQ(QFileInfo(result.refusedPath).fileName(), name);
            // A record only stays once it was written. The standard file is only replaced before the original was
            // protected.
            const bool recorded = step >= PairedSaveProgress::RecoveryRecorded;
            EXPECT_EQ(result.status, recorded ? PairedSaveStatus::RecoveryRequired : PairedSaveStatus::Failed);
            EXPECT_EQ(QFileInfo::exists(result.recoveryPath), recorded);
            EXPECT_EQ(result.standardCurrent, step == PairedSaveProgress::StandardSaved);
            EXPECT_EQ(QFileInfo::exists(other), step == PairedSaveProgress::StandardSaved);
            if (!recorded)
            {
                EXPECT_EQ(QDir(folder.path()).entryList(QDir::Files | QDir::Hidden), QStringList{name});
                continue;
            }
            // Recovery has no document, and is refused too for as long as the damaged project is open.
            const auto record = contents(result.recoveryPath);
            const auto refused = motrack::recoverPairedDocuments(result.recoveryPath);
            EXPECT_EQ(refused.status, PairedSaveStatus::RecoveryRequired);
            EXPECT_EQ(refused.refusal, std::optional(DestinationCheck::Protected));
            EXPECT_EQ(QFileInfo(refused.refusedPath).fileName(), name);
            EXPECT_EQ(contents(damaged), damagedBytes());
            EXPECT_EQ(contents(result.recoveryPath), record);
            EXPECT_EQ(QFileInfo::exists(other), step == PairedSaveProgress::StandardSaved);

            original.reset();
            const auto recovered = motrack::recoverPairedDocuments(result.recoveryPath);
            EXPECT_EQ(recovered.status, PairedSaveStatus::Saved) << recovered.diagnostic.toStdString();
            EXPECT_NE(contents(damaged), damagedBytes());
        }
    }
}

TEST_F(ProtectedWriters, RecoveryRefusesBothOutputsWithoutReplacingOne)
{
    // A save that was interrupted before it replaced anything. Then the damaged file that it would replace is opened.
    const auto document = healthyDocument();
    for (const QString& name : {QString("lab.motrack"), QString("lab.trk")})
    {
        SCOPED_TRACE(name.toStdString());
        put("lab.motrack", name == "lab.motrack" ? damagedBytes() : "healthy native");
        put("lab.trk", name == "lab.trk" ? damagedBytes() : "healthy standard");
        const auto native = bytes("lab.motrack");
        const auto standard = bytes("lab.trk");
        std::atomic_bool cancelled = false;
        const auto interrupted = motrack::writePairedDocuments(path("lab.trk"),
                                                               document,
                                                               fixture(),
                                                               &cancelled,
                                                               [&](PairedSaveProgress progress)
                                                               { cancelled = progress == PairedSaveProgress::RecoveryRecorded; });
        ASSERT_EQ(interrupted.status, PairedSaveStatus::RecoveryRequired);
        const auto before = files();

        auto original = protectOriginal(path(name));
        const auto refused = motrack::recoverPairedDocuments(interrupted.recoveryPath);
        EXPECT_EQ(refused.status, PairedSaveStatus::RecoveryRequired);
        EXPECT_EQ(refused.refusal, std::optional(DestinationCheck::Protected));
        EXPECT_EQ(QFileInfo(refused.refusedPath).fileName(), name);
        EXPECT_FALSE(refused.standardCurrent || refused.nativeCurrent);
        // The other output is not replaced either, and the record and the prepared files stay.
        EXPECT_EQ(bytes("lab.motrack"), native);
        EXPECT_EQ(bytes("lab.trk"), standard);
        EXPECT_EQ(files(), before);

        // A cancelled recovery is cancelled, and not refused.
        cancelled = true;
        EXPECT_EQ(motrack::recoverPairedDocuments(interrupted.recoveryPath, &cancelled).refusal, std::nullopt);

        original.reset();
        ASSERT_EQ(motrack::recoverPairedDocuments(interrupted.recoveryPath).status, PairedSaveStatus::Saved);
        EXPECT_EQ(files(), (QStringList{"lab.motrack", "lab.trk"}));
    }
}

TEST_F(ProtectedWriters, AMissingOriginalKeepsItsPlace)
{
    put("lab.motrack");
    const auto original = protectOriginal(path("lab.motrack"));
    ASSERT_TRUE(QFile::remove(path("lab.motrack")));
    EXPECT_THROW(motrack::writeNativeDocument(path("lab.motrack"), healthyDocument()), motrack::ProtectedDestinationError);
    const auto result = motrack::writePairedDocuments(path("lab.trk"), healthyDocument(), fixture());
    EXPECT_EQ(result.refusal, std::optional(DestinationCheck::Protected));
    EXPECT_TRUE(files().isEmpty());
}

} // namespace
