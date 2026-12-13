// The record of temporary files that an interrupted version-8 save leaves (#467): each one is found again, and nothing is
// deleted in a case that is not certain.

#include "native_leftovers.hpp"

#include "filesystem_path.hpp"
#include "legacy_project.hpp"
#include "native_contents.hpp"
#include "native_leftover_record.hpp"
#include "native_replacement.hpp"
#include "native_replacement_calls.hpp"
#include "native_sources.hpp"
#include "paired_save.hpp"
#include "replacement_calls.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <future>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifndef Q_OS_WIN
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace
{

using namespace motrack::test;
using motrack::deleteLeftover;
using motrack::findLeftovers;
using motrack::holdLeftover;
using motrack::keepLeftover;
using motrack::LeftoverFailure;
using motrack::LeftoverFile;
using motrack::LeftoverRecordProblem;
using motrack::Leftovers;
using motrack::LeftoverState;
using motrack::NativeSaveOptions;
using motrack::NativeSaveRefusal;
using motrack::NativeSaveReport;
using motrack::detail::CallAnswer;
using motrack::detail::CallResult;
using motrack::detail::LeftoverEntries;
using Outcome = motrack::NativeSaveOutcome;

/// On Windows, where small files are slow, some tests try only every fourth call.
#ifdef Q_OS_WIN
constexpr int CALL_STEP = 4;
#else
constexpr int CALL_STEP = 1;
#endif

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

void replaceOutside(const QString& path, const QByteArray& bytes)
{
    std::filesystem::remove(motrack::toFilesystemPath(path));
    writeBytes(path, bytes);
}

/// The name of a project's temporary file, or of one of the small files that try the drive.
bool isTemporaryName(const QString& name)
{
    return name.size() == 26 && !name.contains('.');
}

std::string describe(const NativeSaveReport& report)
{
    return "outcome " + std::to_string(static_cast<int>(report.outcome)) +
           (report.problem ? ", " + report.problem->message + " (" + report.problem->cause.toStdString() + ')' : std::string());
}

template <typename Value> LeftoverFailure failureOf(const std::expected<Value, motrack::LeftoverError>& result)
{
    EXPECT_FALSE(result);
    return result ? LeftoverFailure::Failed : result.error().failure;
}

struct Project
{
    Project()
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
        options.expectation.nameChosen = true;
    }

    QTemporaryDir folder;
    QString base = QFileInfo(folder.path()).canonicalFilePath();
    QString target = base + "/project/My project.motrack";
    QString picture = base + "/picture.png";
    NativeSaveOptions options;
    HookedCalls calls;

    [[nodiscard]] QString record() const
    {
        return motrack::detail::leftoverRecordPath(target);
    }
    NativeSaveReport save()
    {
        calls.log.clear();
        return motrack::detail::saveNativeFile(
            smallSave(QString::fromUtf8(MOTRACK_FIXTURES) + "/native/baseline.trk", motrack::LocalMedia{.path = picture}, target),
            options,
            {},
            calls);
    }
    void expectSaved()
    {
        const auto report = save();
        EXPECT_EQ(report.outcome, Outcome::Saved) << describe(report);
    }
    /// A save that cannot replace the target, and cannot delete its temporary file.
    QString leaveOne()
    {
        const auto answer = std::exchange(calls.answer,
                                          [this](const CallEvent& event) -> std::optional<CallAnswer>
                                          {
                                              const bool renames = event.call == Call::Rename || event.call == Call::PlainRename ||
                                                                   event.call == Call::ByName;
                                              return renames && event.path == target ? std::optional(HookedCalls::failure()) : std::nullopt;
                                          });
        const auto changes = std::exchange(options.sessionHasChanges, {});
        const auto report = save();
        calls.answer = answer;
        options.sessionHasChanges = changes;
        EXPECT_TRUE(report.temporaryComplete) << describe(report);
        EXPECT_EQ(report.leftoverRecord, record());
        return report.temporaryFile;
    }
    [[nodiscard]] QStringList files() const
    {
        return QDir(QFileInfo(target).path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDir::Name);
    }
    [[nodiscard]] LeftoverEntries entries() const
    {
        const auto read = motrack::detail::readLeftoverRecord(motrack::detail::systemReplacementCalls(), target);
        EXPECT_TRUE(read);
        return read ? read->files : LeftoverEntries{};
    }
    /// The only leftover.
    [[nodiscard]] LeftoverFile only() const
    {
        const auto found = findLeftovers(target);
        EXPECT_EQ(found.problem, "");
        EXPECT_EQ(found.files.size(), 1U);
        return found.files.size() == 1 ? found.files.front() : LeftoverFile{};
    }
    void writeRecord(const QByteArray& files, const QByteArray& version = "1")
    {
        writeBytes(record(),
                   R"({"format": "MoTrackLeftovers", "version": )" + version + R"(, "target": "My project.motrack", "files": [)" + files +
                       "]}");
    }
};

const QByteArray& someEntry()
{
    static const QByteArray entry(R"({"name": "abcdefghijklmnopqrstuvwxyz", "saveId": "11111111-2222-4333-8444-555555555555"})");
    return entry;
}

// ---- The record during a save

TEST(NativeLeftovers, TheEntryIsWrittenBeforeTheFileAndGoesWithIt)
{
    // This system; Windows with deletion on close; only its older renames; only MoveFileEx; and no rename that refuses.
    for (int drive = 0; drive < 5; ++drive)
    {
#ifdef Q_OS_WIN
        if (drive == 1 || drive == 4)
        {
            continue;
        }
#endif
        for (const bool existing : {false, true})
        {
            SCOPED_TRACE(testing::Message() << "drive " << drive << ", existing " << existing);
            Project project;
            project.calls.likeWindows = drive >= 1 && drive <= 3;
            project.calls.noRefusal = drive == 4;
            project.calls.answer = [drive](const CallEvent& event) -> std::optional<CallAnswer>
            {
                const bool missing = ((drive == 2 || drive == 3) && (event.call == Call::Rename || event.call == Call::Keep)) ||
                                     (drive == 3 && event.call == Call::PlainRename);
                return missing ? std::optional(HookedCalls::failure(CallResult::NotSupported)) : std::nullopt;
            };
            if (existing)
            {
                writeBytes(project.target, "An old project.");
            }
            int created = 0;
            bool synced = false;
            bool folderSynced = false;
            QUuid recorded;
            project.calls.before = [&](const CallEvent& event)
            {
                synced = synced || (event.call == Call::Sync && event.path.endsWith(".json"));
                folderSynced = folderSynced || event.call == Call::SyncFolder;
                const auto name = QFileInfo(event.path).fileName();
                if (event.call != Call::Create || !isTemporaryName(name) || !QFileInfo::exists(project.record()))
                {
                    return;
                }
                ++created;
                EXPECT_TRUE(synced && folderSynced);
                const auto entries = project.entries();
                ASSERT_EQ(entries.size(), 1U);
                EXPECT_EQ(entries.front().name, name);
                recorded = entries.front().saveId;
            };
            const auto report = project.save();
            ASSERT_EQ(report.outcome, Outcome::Saved) << describe(report);
            EXPECT_EQ(created, 1);
            ASSERT_TRUE(report.file);
            EXPECT_EQ(report.file->contents().saveId, recorded);
            EXPECT_EQ(report.leftoverRecord, QString());
            EXPECT_EQ(project.files(), QStringList{"My project.motrack"});
        }
    }
}

TEST(NativeLeftovers, TheRecordSaysNothingPrivate)
{
    Project project;
    const auto left = project.leaveOne();
    EXPECT_EQ(QFileInfo(project.record()).fileName(), "My project.motrack.motrack-leftover.json");
    const auto bytes = bytesOf(project.record());
    const auto object = QJsonDocument::fromJson(bytes).object();
    EXPECT_EQ(object.keys(), (QStringList{"files", "format", "target", "version"}));
    EXPECT_EQ(object.value("target"), "My project.motrack");
    const auto files = object.value("files").toArray();
    ASSERT_EQ(files.size(), 1);
    const auto file = files.at(0).toObject();
    EXPECT_EQ(file.keys(), (QStringList{"name", "saveId"}));
    EXPECT_EQ(file.value("name"), QFileInfo(left).fileName());
    EXPECT_EQ(file.value("saveId").toString(), motrack::readNativeSources(left).saveId.toString(QUuid::WithoutBraces));
    EXPECT_FALSE(bytes.contains('/'));
}

TEST(NativeLeftovers, ALaterSaveKeepsEveryOtherEntry)
{
    Project project;
    const auto first = project.leaveOne();
    const auto second = project.leaveOne();
    EXPECT_EQ(project.entries().size(), 2U);
    const auto before = project.entries();
    ASSERT_TRUE(keepLeftover(project.target, findLeftovers(project.target).files.at(0)));
    project.expectSaved();
    auto after = project.entries();
    ASSERT_EQ(after.size(), 2U);
    EXPECT_TRUE(after.front().kept);
    after.front().kept.reset();
    EXPECT_EQ(after, before);

    // Only an entry whose file is surely gone goes.
    ASSERT_TRUE(QFile::remove(first));
    project.expectSaved();
    ASSERT_EQ(project.entries().size(), 1U);
    EXPECT_EQ(project.entries().front().name, QFileInfo(second).fileName());
    ASSERT_TRUE(QFile::remove(second));
    project.expectSaved();
    EXPECT_EQ(project.files(), QStringList{"My project.motrack"});
}

/// On some drives, a file can have another identity after it was closed. Then it is still MoTrack's, with its entry.
TEST(NativeLeftovers, AFileThatChangesItsIdentityWhenItIsClosedKeepsItsEntry)
{
    Project project;
    project.calls.spaceInFile = qint64{100} * 1024 * 1024;
    int copied = 0;
    project.calls.closed = [&](const QString& path)
    {
        if (isTemporaryName(QFileInfo(path).fileName()) && QFileInfo(path).size() > 30)
        {
            ++copied;
            ASSERT_TRUE(QFile::copy(path, path + ".new"));
            ASSERT_TRUE(QFile::remove(path) && QFile::rename(path + ".new", path));
        }
    };
    const auto left = project.leaveOne(); // It also checks that the file is reported as complete.
    EXPECT_EQ(copied, 1);
    ASSERT_FALSE(left.isEmpty());
    EXPECT_EQ(project.only().path, left);
    EXPECT_EQ(project.only().state, LeftoverState::Complete);
}

TEST(NativeLeftovers, ANameThatIsTakenIsNotUsed)
{
    Project project;
    QStringList taken;
    int most = 2;
    project.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
    {
        const auto name = QFileInfo(event.path).fileName();
        if (event.call != Call::Create || !isTemporaryName(name) || !QFileInfo::exists(project.record()) || taken.size() >= most)
        {
            return std::nullopt;
        }
        taken += event.path;
        writeBytes(event.path, "The work of somebody else.");
        return HookedCalls::failure(CallResult::Exists);
    };
    project.expectSaved();
    ASSERT_EQ(taken.size(), 2);
    EXPECT_FALSE(QFileInfo::exists(project.record()));
    EXPECT_EQ(bytesOf(taken.at(0)), "The work of somebody else.");
    EXPECT_EQ(bytesOf(taken.at(1)), "The work of somebody else.");
    most = 100;
    const auto report = project.save();
    EXPECT_EQ(report.outcome, Outcome::Failed);
    EXPECT_EQ(taken.size(), 5);
    EXPECT_EQ(report.leftoverRecord, QString()); // None of them is one of MoTrack.
}

// ---- Records that cannot be used

TEST(NativeLeftovers, ARecordThatCannotBeUsedIsNeverReplaced)
{
    const auto file = [](const QByteArray& name, const QByteArray& more = {})
    {
        return R"({"name": ")" + name + R"(", "saveId": "11111111-2222-4333-8444-555555555555")" + more + '}';
    };
    const QByteArray good("abcdefghijklmnopqrstuvwxyz");
    const QByteArray digest(64, 'a');
    QByteArray many = file(good);
    for (int i = 0; i < motrack::detail::MAX_LEFTOVERS; ++i)
    {
        many += ", " + file(QByteArray::number(i).rightJustified(26, 'a'));
    }
    const std::vector<std::pair<const char*, std::function<void(Project&)>>> cases{
        {"empty", [](Project& project) { writeBytes(project.record(), ""); }},
        {"no JSON", [](Project& project) { writeBytes(project.record(), "leftover"); }},
        {"other JSON", [](Project& project) { writeBytes(project.record(), "{}"); }},
        {"another format",
         [&](Project& project)
         {
             project.writeRecord(file(good));
             auto bytes = bytesOf(project.record());
             writeBytes(project.record(), bytes.replace("MoTrackLeftovers", "MoTrackPairedSave"));
         }},
        {"deep", [](Project& project) { writeBytes(project.record(), QByteArray(5000, '[')); }},
        {"newer", [&](Project& project) { project.writeRecord(file(good), "2"); }},
        {"version 0", [&](Project& project) { project.writeRecord(file(good), "0"); }},
        {"version 1.5", [&](Project& project) { project.writeRecord(file(good), "1.5"); }},
        {"a folder in front", [&](Project& project) { project.writeRecord(file("../defghijklmnopqrstuvwxyz")); }},
        {"a folder", [&](Project& project) { project.writeRecord(file("abcdefghijkl/nopqrstuvwxyz")); }},
        {"a Windows folder", [&](Project& project) { project.writeRecord(file(R"(abcdefghijkl\\nopqrstuvwxyz)")); }},
        {"a drive", [&](Project& project) { project.writeRecord(file("c:cdefghijklmnopqrstuvwxyz")); }},
        {"a name of somebody", [&](Project& project) { project.writeRecord(file("My project.motrack")); }},
        {"large letters", [&](Project& project) { project.writeRecord(file(good.toUpper())); }},
        {"too long", [&](Project& project) { project.writeRecord(file(good + 'a')); }},
        {"a zero", [&](Project& project) { project.writeRecord(file(R"(abcdefghijklmnopqrstuvwxy\u0000)")); }},
        {"no name", [&](Project& project) { project.writeRecord(R"({"saveId": "11111111-2222-4333-8444-555555555555"})"); }},
        {"no ID", [&](Project& project) { project.writeRecord(R"({"name": "abcdefghijklmnopqrstuvwxyz", "saveId": ""})"); }},
        {"an ID of zeros",
         [&](Project& project)
         { project.writeRecord(file(good).replace("11111111-2222-4333-8444-555555555555", "00000000-0000-0000-0000-000000000000")); }},
        {"twice", [&](Project& project) { project.writeRecord(file(good) + ", " + file(good)); }},
        {"an unknown key", [&](Project& project) { project.writeRecord(file(good, R"(, "path": "/")")); }},
        {"a wrong checksum",
         [&](Project& project) { project.writeRecord(file(good, R"(, "kept": {"size": 1, "sha256": "aa", "modified": 1})")); }},
        {"a negative size",
         [&](Project& project)
         { project.writeRecord(file(good, R"(, "kept": {"size": -1, "sha256": ")" + digest + R"(", "modified": 1})")); }},
        {"too many", [&](Project& project) { project.writeRecord(many); }},
        {"too large",
         [&](Project& project)
         {
             project.writeRecord(file(good));
             writeBytes(project.record(), bytesOf(project.record()) + QByteArray(70'000, ' '));
         }},
        {"a target that is a path",
         [&](Project& project)
         {
             project.writeRecord(file(good));
             auto bytes = bytesOf(project.record());
             writeBytes(project.record(), bytes.replace("My project", "../My project"));
         }},
        {"a target that is no project",
         [&](Project& project)
         {
             project.writeRecord(file(good));
             auto bytes = bytesOf(project.record());
             writeBytes(project.record(), bytes.replace("My project.motrack", "My project.trk"));
         }},
        {"is a folder", [](Project& project) { ASSERT_TRUE(QDir().mkdir(project.record())); }},
#ifndef Q_OS_WIN
        {"a link",
         [&](Project& project)
         {
             project.writeRecord(file(good));
             ASSERT_TRUE(QFile::rename(project.record(), project.base + "/elsewhere"));
             ASSERT_TRUE(QFile::link(project.base + "/elsewhere", project.record()));
         }},
        {"a link to nothing", [](Project& project) { ASSERT_TRUE(QFile::link(project.base + "/nothing", project.record())); }},
        {"a pipe", [](Project& project) { ASSERT_EQ(::mkfifo(motrack::toFilesystemPath(project.record()).c_str(), 0600), 0); }},
#endif
    };
    Project project;
    writeBytes(project.target, "An old project.");
    for (const auto& [name, make] : cases)
    {
        SCOPED_TRACE(name);
        make(project);
        const bool isFile = QFileInfo(project.record()).isFile();
        const auto content = isFile ? bytesOf(project.record()) : QByteArray();
        const auto files = project.files();
        const auto report = project.save();
        EXPECT_EQ(report.outcome, Outcome::Refused) << describe(report);
        EXPECT_EQ(report.refusal, NativeSaveRefusal::Leftovers);
        EXPECT_TRUE(report.problem && report.problem->message.contains("My project.motrack.motrack-leftover.json"));
        EXPECT_EQ(report.leftoverRecord, project.record());
        // The message and the report say what to do: move exactly this file to another folder.
        EXPECT_TRUE(report.problem && report.problem->message.contains("Move it to another folder"));
        const bool unreadable = !isFile || QFileInfo(project.record()).isSymLink();
        const auto problem = std::string(name) == "newer" ? LeftoverRecordProblem::Newer
                             : unreadable                 ? LeftoverRecordProblem::Unreadable
                                                          : LeftoverRecordProblem::Damaged;
        EXPECT_EQ(report.recordProblem, problem);
        EXPECT_EQ(project.calls.count(Call::Create), 0); // Before any work.
        const auto found = findLeftovers(project.target);
        EXPECT_TRUE(QString::fromStdString(found.problem).contains("My project.motrack.motrack-leftover.json"));
        EXPECT_EQ(failureOf(deleteLeftover(project.target, {})), LeftoverFailure::Record);
        EXPECT_EQ(failureOf(keepLeftover(project.target, {})), LeftoverFailure::Record);
        EXPECT_EQ(found.unusable, problem);
        EXPECT_TRUE(found.files.empty());
        EXPECT_EQ(project.files(), files);
        EXPECT_EQ(bytesOf(project.target), "An old project.");
        if (isFile)
        {
            EXPECT_EQ(bytesOf(project.record()), content);
        }
        std::filesystem::remove(motrack::toFilesystemPath(project.record()));
    }
    // The same record without any of this is a good one.
    project.writeRecord(file(good, R"(, "kept": {"size": 1, "sha256": ")" + digest + R"(", "modified": 1})"));
    EXPECT_EQ(project.only().state, LeftoverState::Gone);
    project.expectSaved();
}

TEST(NativeLeftovers, ARecordThatBecomesUnusableDuringTheSaveIsNotReplaced)
{
    Project project;
    project.calls.before = [&](const CallEvent& event)
    {
        if (event.call == Call::Create && !QFileInfo::exists(project.record()))
        {
            writeBytes(project.record(), "somebody else");
        }
    };
    const auto report = project.save();
    EXPECT_EQ(report.refusal, NativeSaveRefusal::Leftovers);
    EXPECT_EQ(bytesOf(project.record()), "somebody else");
    EXPECT_EQ(project.files(), QStringList{QFileInfo(project.record()).fileName()});
}

/// Between the last look at the record and its replacement or deletion.
TEST(NativeLeftovers, ARecordOfSomebodyElseSurvivesTheLastMoment)
{
    Project project;
    project.calls.before = [&](const CallEvent& event)
    {
        if (event.call == Call::Rename && event.path == project.record())
        {
            writeBytes(project.record(), "somebody else");
        }
    };
    EXPECT_EQ(project.save().outcome, Outcome::Failed);
    EXPECT_EQ(bytesOf(project.record()), "somebody else");
    EXPECT_EQ(project.files().size(), 1);

    ASSERT_TRUE(QFile::remove(project.record()));
    int opened = 0;
    project.calls.before = [&](const CallEvent& event)
    {
        // It is opened once to read it, and then to delete it.
        if (event.call == Call::OpenOwn && event.path == project.record() && ++opened == 2)
        {
            writeBytes(project.record(), "somebody else");
        }
    };
    const auto report = project.save();
    EXPECT_EQ(report.outcome, Outcome::Saved);
    EXPECT_EQ(report.leftoverRecord, project.record());
    EXPECT_EQ(bytesOf(project.record()), "somebody else");
}

/// The same with a record that was there before. An added entry is kept, and something else stops the save.
TEST(NativeLeftovers, AChangeOfAnExistingRecordDuringTheSaveIsKept)
{
    for (const bool damaged : {false, true})
    {
        SCOPED_TRACE(damaged);
        Project project;
        const auto left = project.leaveOne();
        ASSERT_FALSE(left.isEmpty());
        const QByteArray other(26, 'q');
        writeBytes(project.base + "/project/" + other, "x");
        bool done = false;
        project.calls.before = [&](const CallEvent& event)
        {
            // The new record is complete, and it only has to get its name.
            if (event.call == Call::Sync && event.path.endsWith(".json") && !std::exchange(done, true))
            {
                auto record = bytesOf(project.record());
                const auto files = record.indexOf('[');
                ASSERT_GE(files, 0);
                record.insert(files + 1, QByteArray(someEntry()).replace("abcdefghijklmnopqrstuvwxyz", other) + ", ");
                writeBytes(project.record(), damaged ? QByteArray("somebody else") : record);
            }
        };
        const auto report = project.save();
        project.calls.before = {};
        EXPECT_TRUE(done);
        if (damaged)
        {
            EXPECT_EQ(report.refusal, NativeSaveRefusal::Leftovers);
            EXPECT_EQ(bytesOf(project.record()), "somebody else");
            continue;
        }
        EXPECT_EQ(report.outcome, Outcome::Saved);
        const auto record = bytesOf(project.record());
        EXPECT_TRUE(record.contains(other));
        EXPECT_TRUE(record.contains(QFileInfo(left).fileName().toUtf8()));
    }
}

/// On a drive that cannot say which file it is, only the content can: an empty or unreadable file may be somebody else's.
TEST(NativeLeftovers, AFileThatCannotBeRecognizedIsNotDeletedInsteadOfTheNewRecord)
{
    for (const bool unreadable : {false, true})
    {
        SCOPED_TRACE(unreadable);
        Project project;
        QString name;
        project.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
        {
            const CallAnswer failed{.result = CallResult::Failed, .error = 0, .cause = {}};
            if (event.call == Call::Sync && event.path.endsWith(".json"))
            {
                name = event.path;
                return failed;
            }
            if (name.isEmpty() || event.path != name)
            {
                return std::nullopt;
            }
            if (event.call == Call::Remove)
            {
                return failed;
            }
            if (event.call == Call::OpenOwn)
            {
                if (unreadable)
                {
                    return failed;
                }
                writeBytes(name, "");
            }
            return std::nullopt;
        };
        EXPECT_EQ(project.save().outcome, Outcome::Failed);
        ASSERT_FALSE(name.isEmpty());
        EXPECT_TRUE(QFileInfo::exists(name));
    }
}

TEST(NativeLeftovers, AFullRecordStopsTheSave)
{
    Project project;
    QByteArray entries;
    for (int i = 0; i < motrack::detail::MAX_LEFTOVERS; ++i)
    {
        const auto name = QByteArray::number(i).rightJustified(26, 'a');
        writeBytes(project.base + "/project/" + name, "");
        entries += (i == 0 ? "" : ", ") + QByteArray(someEntry()).replace("abcdefghijklmnopqrstuvwxyz", name);
    }
    project.writeRecord(entries);
    const auto content = bytesOf(project.record());
    const auto full = project.save();
    EXPECT_EQ(full.refusal, NativeSaveRefusal::Leftovers);
    EXPECT_EQ(full.recordProblem, LeftoverRecordProblem::Full);
    EXPECT_EQ(bytesOf(project.record()), content);
    ASSERT_TRUE(QFile::remove(project.base + "/project/" + QByteArray("0").rightJustified(26, 'a')));
    project.expectSaved();
    EXPECT_EQ(project.entries().size(), static_cast<std::size_t>(motrack::detail::MAX_LEFTOVERS - 1));
}

// ---- Names

TEST(NativeLeftovers, ALongNameHasACompactRecord)
{
    for (const int length : {210, 218, 219, 247})
    {
        SCOPED_TRACE(length);
        Project project;
        project.target = project.base + "/project/" + QString(length, 'n') + ".motrack";
        const auto left = project.leaveOne();
        ASSERT_FALSE(left.isEmpty());
        const auto name = QFileInfo(project.record()).fileName();
        EXPECT_LE(name.size(), 255);
        EXPECT_EQ(name.endsWith("!left"), length > 218) << name.toStdString();
        EXPECT_EQ(project.only().state, LeftoverState::Complete);
        // It is no recovery record of a paired save, which would stop every save.
        project.expectSaved();
        EXPECT_TRUE(deleteLeftover(project.target, project.only()));
        EXPECT_EQ(project.files(), QStringList{QFileInfo(project.target).fileName()});
    }
}

TEST(NativeLeftovers, EveryCharacterOfTheNameSurvives)
{
    std::vector<QString> names{QString(QChar(0xfeff)) + "mark",
                               "a" + QString(QChar(0xfeff)),
                               QString::fromUtf8("e\xCC\x81 \xF0\x9F\x98\x80 \xE6\xBC\xA2 \xC2\x85"),
                               "100% & 'more'"};
#ifdef Q_OS_WIN
    names.push_back("half " + QString(QChar(0xd83d)));
#else
    names.emplace_back(R"(back\slash "quoted")");
#endif
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        SCOPED_TRACE(i);
        Project project;
        project.target = project.base + "/project/" + names.at(i) + ".motrack";
        auto& calls = motrack::detail::systemReplacementCalls();
        const motrack::detail::LeftoverEntry entry{.name = motrack::detail::randomTemporaryName(), .saveId = QUuid::createUuid()};
        ASSERT_TRUE(
            motrack::detail::changeLeftoverRecord(calls, project.target, [&](LeftoverEntries& entries) { entries.push_back(entry); }));
        EXPECT_EQ(project.entries(), LeftoverEntries{entry}); // Another name would be refused.
        const auto bytes = bytesOf(project.record());
        EXPECT_TRUE(std::ranges::all_of(bytes, [](char byte) { return byte == '\n' || (byte >= ' ' && byte <= '~'); }));
    }
}

TEST(NativeLeftovers, NamesThatDifferOnlyInCase)
{
    Project project;
    Project other;
    other.target = project.base + "/project/my PROJECT.motrack";
    const auto left = project.leaveOne();
    const bool same = QFileInfo::exists(other.record());
    const auto found = findLeftovers(other.target);
    if (same)
    {
        // Both names are one file, so it is also one record.
        ASSERT_EQ(found.files.size(), 1U);
        EXPECT_EQ(found.files.front().state, LeftoverState::Complete);
        other.expectSaved();
        EXPECT_EQ(project.entries().size(), 1U);
        return;
    }
    EXPECT_EQ(found.problem, "");
    EXPECT_TRUE(found.files.empty());
    const auto second = other.leaveOne();
    EXPECT_EQ(project.only().path, left);
    EXPECT_EQ(other.only().path, second);
    EXPECT_EQ(project.files().size(), 4);
}

/// The student renames a project together with its record, or copies both. Every save goes on, and no entry is lost.
TEST(NativeLeftovers, ARenamedRecordIsKeptAndExtended)
{
    Project project;
    project.expectSaved();
    const auto left = project.leaveOne();
    Project renamed;
    renamed.target = project.base + "/project/Another name.motrack";
    ASSERT_TRUE(QFile::rename(project.target, renamed.target));
    ASSERT_TRUE(QFile::copy(project.record(), renamed.record()));
    EXPECT_EQ(renamed.only().path, left);
    EXPECT_EQ(renamed.only().state, LeftoverState::Complete);
    {
        // A save to the old name could still be writing the file.
        QLockFile lock(project.base + "/project/My project~");
        ASSERT_TRUE(lock.tryLock(0));
        EXPECT_EQ(renamed.only().state, LeftoverState::InUse);
        auto found = renamed.only();
        EXPECT_EQ(failureOf(deleteLeftover(renamed.target, found)), LeftoverFailure::Busy);
    }
    ASSERT_TRUE(QFile::remove(project.record()));
    const auto second = renamed.leaveOne();
    const auto record = motrack::detail::readLeftoverRecord(motrack::detail::systemReplacementCalls(), renamed.target);
    ASSERT_TRUE(record);
    EXPECT_EQ(record->target, "Another name.motrack");
    ASSERT_EQ(record->files.size(), 2U);
    EXPECT_EQ(record->files.at(0).name, QFileInfo(left).fileName());
    EXPECT_EQ(record->files.at(1).name, QFileInfo(second).fileName());
    renamed.expectSaved();
    EXPECT_EQ(renamed.entries().size(), 2U);
    EXPECT_TRUE(deleteLeftover(renamed.target, findLeftovers(renamed.target).files.at(0)));
    EXPECT_FALSE(QFileInfo::exists(left));
}

TEST(NativeLeftovers, MovedAndCopiedProjects)
{
    Project project;
    project.expectSaved();
    const auto left = project.leaveOne();
    const auto name = QFileInfo(left).fileName();
    QDir base(project.base);
    ASSERT_TRUE(base.mkdir("other"));
    const auto copy = project.base + "/other/My project.motrack";
    ASSERT_TRUE(QFile::copy(project.target, copy));
    // Without its record, nothing is known. With it, the files are only looked for in the new folder.
    EXPECT_TRUE(findLeftovers(copy).files.empty());
    ASSERT_TRUE(QFile::copy(project.record(), motrack::detail::leftoverRecordPath(copy)));
    auto found = findLeftovers(copy);
    ASSERT_EQ(found.files.size(), 1U);
    EXPECT_EQ(found.files.front().state, LeftoverState::Gone);
    EXPECT_EQ(found.files.front().path, project.base + "/other/" + name);
    EXPECT_TRUE(deleteLeftover(copy, found.files.front()));
    EXPECT_FALSE(QFileInfo::exists(motrack::detail::leftoverRecordPath(copy)));
    EXPECT_TRUE(QFileInfo::exists(left));

    // The whole folder moves. The target need not exist.
    ASSERT_TRUE(QFile::remove(project.target));
    ASSERT_TRUE(base.rename("project", "moved"));
    found = findLeftovers(project.base + "/moved/My project.motrack");
    ASSERT_EQ(found.files.size(), 1U);
    EXPECT_EQ(found.files.front().state, LeftoverState::Complete);
    EXPECT_EQ(found.files.front().path, project.base + "/moved/" + name);
    EXPECT_TRUE(findLeftovers(project.target).files.empty()); // Its folder is gone.
    EXPECT_TRUE(findLeftovers(QString()).files.empty());
}

#ifndef Q_OS_WIN
/// NFS gives a lock against everybody only to a file that is open for writing.
TEST(NativeLeftovers, AFileIsOpenedForWritingToLockIt)
{
    using motrack::detail::OwnAccess;
    Project project;
    const auto left = project.leaveOne();
    const auto path = motrack::toFilesystemPath(left);
    auto& calls = motrack::detail::systemReplacementCalls();
    const auto modeOf = [&](OwnAccess access)
    {
        const auto file = calls.openOwn(left, access);
        EXPECT_TRUE(file);
        return file ? ::fcntl((*file)->handle(), F_GETFL) & O_ACCMODE : -1;
    };
    const auto stamp = motrack::localFileStamp(left);
    const auto content = bytesOf(left);
    EXPECT_EQ(modeOf(OwnAccess::Alone), O_RDWR);
    EXPECT_EQ(modeOf(OwnAccess::Share), O_RDONLY);
    EXPECT_EQ(modeOf(OwnAccess::Read), O_RDONLY);
    EXPECT_EQ(motrack::localFileStamp(left), stamp); // Also the times.
    EXPECT_EQ(bytesOf(left), content);
    if (::geteuid() != 0)
    {
        ASSERT_EQ(::chmod(path.c_str(), 0400), 0);
        EXPECT_EQ(modeOf(OwnAccess::Alone), O_RDONLY);
        EXPECT_TRUE(deleteLeftover(project.target, project.only()));
    }
}

TEST(NativeLeftovers, ALinkedTargetUsesTheRecordOfTheRealFile)
{
    Project project;
    project.expectSaved();
    const auto left = project.leaveOne();
    const auto link = project.base + "/link.motrack";
    ASSERT_TRUE(QFile::link(project.target, link));
    const auto found = findLeftovers(link);
    EXPECT_EQ(found.record, project.record());
    ASSERT_EQ(found.files.size(), 1U);
    EXPECT_EQ(found.files.front().path, left);
}

TEST(NativeLeftovers, AFolderWhereNobodyMayWrite)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "An administrator can write everywhere.";
    }
    Project project;
    project.leaveOne();
    const auto folder = motrack::toFilesystemPath(project.base + "/project");
    const auto found = project.only();
    ASSERT_EQ(::chmod(folder.c_str(), 0500), 0);
    const auto back = qScopeGuard([&] { ::chmod(folder.c_str(), 0700); });
    EXPECT_EQ(project.only().state, LeftoverState::Complete); // Looking needs no lock.
    {
        // Nobody can say whether this is the lock of a running save.
        ASSERT_EQ(::chmod(folder.c_str(), 0700), 0);
        writeBytes(project.base + "/project/My project~", "");
        ASSERT_EQ(::chmod(folder.c_str(), 0500), 0);
        const auto state = project.only().state;
        EXPECT_TRUE(state == LeftoverState::Uncertain || state == LeftoverState::InUse) << static_cast<int>(state);
        ASSERT_EQ(::chmod(folder.c_str(), 0700), 0);
        ASSERT_TRUE(QFile::remove(project.base + "/project/My project~"));
        ASSERT_EQ(::chmod(folder.c_str(), 0500), 0);
    }
    EXPECT_EQ(failureOf(deleteLeftover(project.target, found)), LeftoverFailure::Failed);
    EXPECT_EQ(failureOf(keepLeftover(project.target, found)), LeftoverFailure::Failed);
    EXPECT_NE(project.save().outcome, Outcome::Saved);
    EXPECT_EQ(project.entries().size(), 1U);
    EXPECT_TRUE(QFileInfo::exists(found.path));
}
#endif

// ---- Looking

TEST(NativeLeftovers, OnlyFilesOfMoTrackCount)
{
    Project project;
    const auto left = project.leaveOne();
    const auto good = bytesOf(left);
    const auto projectJson = good.indexOf("\"MoTrack\"");
    ASSERT_GT(projectJson, 0);
    auto changed = good;
    changed[projectJson + 1] = 'm';
    auto otherValue = good;
    const auto value = otherValue.lastIndexOf("\"picture.png\"");
    ASSERT_GT(value, projectJson);
    otherValue[value + 1] = 'P';
    auto otherId = good;
    const auto id = motrack::readNativeSources(left).saveId.toByteArray(QUuid::WithoutBraces);
    const auto at = otherId.indexOf(id);
    ASSERT_GT(at, 0);
    otherId[at] = otherId.at(at) == 'a' ? 'b' : 'a';
    Project second;
    second.expectSaved();

    const std::vector<std::tuple<const char*, QByteArray, LeftoverState>> cases{
        {"whole", good, LeftoverState::Complete},
        {"without its end", good.first(good.size() - 5), LeftoverState::Incomplete},
        {"only its start", good.first(good.indexOf(id) + id.size()), LeftoverState::Incomplete},
        {"a shorter start", good.first(good.indexOf(id) + id.size() - 1), LeftoverState::Uncertain},
        {"empty", {}, LeftoverState::Uncertain},
        {"somebody's text", "The work of somebody else.", LeftoverState::Uncertain},
        {"another project", bytesOf(second.target), LeftoverState::Uncertain},
        {"another ID at the start", otherId, LeftoverState::Uncertain},
        {"a changed project", changed, LeftoverState::Uncertain},
        {"a project with a wrong checksum", otherValue, LeftoverState::Uncertain},
    };
    for (const auto& [name, bytes, state] : cases)
    {
        SCOPED_TRACE(name);
        writeBytes(left, bytes);
        const auto record = bytesOf(project.record());
        const auto files = project.files();
        const auto found = project.only();
        EXPECT_EQ(found.state, state);
        EXPECT_EQ(found.path, left);
        EXPECT_EQ(found.size, state == LeftoverState::Uncertain ? 0 : bytes.size());
        // Looking changes nothing.
        EXPECT_EQ(bytesOf(project.record()), record);
        EXPECT_EQ(project.files(), files);
        EXPECT_EQ(bytesOf(left), bytes);
        if (state != LeftoverState::Uncertain)
        {
            EXPECT_TRUE(found.modified.isValid());
            continue;
        }
        // Whatever the caller claims, this file stays.
        auto claimed = found;
        claimed.state = LeftoverState::Complete;
        claimed.size = QFileInfo(left).size();
        claimed.modified = QFileInfo(left).lastModified();
        claimed.stamp = motrack::localFileStamp(left);
        EXPECT_FALSE(deleteLeftover(project.target, found));
        EXPECT_EQ(failureOf(deleteLeftover(project.target, claimed)), LeftoverFailure::Uncertain);
        if (!bytes.startsWith(good.first(good.indexOf(id) + id.size())))
        {
            EXPECT_EQ(failureOf(holdLeftover(project.target, claimed)), LeftoverFailure::Uncertain);
            EXPECT_EQ(failureOf(keepLeftover(project.target, claimed)), LeftoverFailure::Uncertain);
        }
        claimed.state = LeftoverState::Gone;
        EXPECT_FALSE(deleteLeftover(project.target, claimed));
        EXPECT_EQ(bytesOf(left), bytes);
        EXPECT_EQ(project.entries().size(), 1U);
    }
}

TEST(NativeLeftovers, LinksAndFoldersDoNotCount)
{
    Project project;
    const auto left = project.leaveOne();
    const auto elsewhere = project.base + "/elsewhere";
    const auto found = project.only();
    ASSERT_TRUE(QFile::rename(left, elsewhere));
    EXPECT_EQ(project.only().state, LeftoverState::Gone);
    ASSERT_TRUE(QDir().mkdir(left));
    EXPECT_EQ(project.only().state, LeftoverState::Uncertain);
    EXPECT_FALSE(deleteLeftover(project.target, found));
    ASSERT_TRUE(QDir().rmdir(left));
#ifndef Q_OS_WIN
    ASSERT_TRUE(QFile::link(elsewhere, left));
    EXPECT_EQ(project.only().state, LeftoverState::Uncertain);
    EXPECT_FALSE(deleteLeftover(project.target, found));
    EXPECT_FALSE(holdLeftover(project.target, found));
    EXPECT_TRUE(QFileInfo(left).isSymLink());
    ASSERT_TRUE(QFile::remove(left));
    ASSERT_EQ(::mkfifo(motrack::toFilesystemPath(left).c_str(), 0600), 0);
    EXPECT_EQ(project.only().state, LeftoverState::Uncertain);
#endif
    EXPECT_TRUE(QFileInfo::exists(elsewhere));
}

TEST(NativeLeftovers, NothingCanBeSaidWhenCancelledOrNotReadable)
{
    Project project;
    project.leaveOne();
    const auto found = project.only();
    const std::atomic_bool cancelled{true};
    const auto stopped = findLeftovers(project.target, &cancelled);
    ASSERT_EQ(stopped.files.size(), 1U);
    EXPECT_EQ(stopped.files.front().state, LeftoverState::Uncertain);
    EXPECT_EQ(failureOf(keepLeftover(project.target, found, &cancelled)), LeftoverFailure::Cancelled);
    EXPECT_EQ(failureOf(deleteLeftover(project.target, found, &cancelled)), LeftoverFailure::Cancelled);
    // A drive without locks: nobody can say whether the file is in use.
    for (const auto result : {CallResult::NotSupported, CallResult::Failed, CallResult::Missing, CallResult::Blocked})
    {
        project.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
        {
            return event.call == Call::OpenOwn && event.path == found.path ? std::optional(HookedCalls::failure(result)) : std::nullopt;
        };
        const auto blocked = motrack::detail::findLeftovers(project.calls, project.target);
        ASSERT_EQ(blocked.files.size(), 1U);
        EXPECT_EQ(blocked.files.front().state, result == CallResult::Blocked ? LeftoverState::InUse : LeftoverState::Uncertain);
        EXPECT_EQ(failureOf(motrack::detail::deleteLeftover(project.calls, project.target, found)),
                  result == CallResult::Blocked ? LeftoverFailure::InUse : LeftoverFailure::Uncertain);
    }
    EXPECT_TRUE(QFileInfo::exists(found.path));
}

// ---- Keep, delete and open as a copy

TEST(NativeLeftovers, AKeptFileComesBackOnlyAfterAChange)
{
    Project project;
    const auto left = project.leaveOne();
    const auto good = bytesOf(left);
    writeBytes(left, good.first(good.size() - 5));
    ASSERT_TRUE(keepLeftover(project.target, project.only()));
    EXPECT_EQ(project.only().state, LeftoverState::Kept);
    const auto setTime = [&](int seconds)
    {
        QFile file(left);
        ASSERT_TRUE(file.open(QIODevice::ReadWrite));
        ASSERT_TRUE(file.setFileTime(QDateTime::currentDateTime().addSecs(seconds), QFileDevice::FileModificationTime));
    };
    // Only the time changed. The checksum shows that the content did not.
    setTime(-1000);
    EXPECT_EQ(project.only().state, LeftoverState::Kept);
    // The same size, and another content.
    auto other = good.first(good.size() - 5);
    other.back() = other.back() == 'x' ? 'y' : 'x';
    writeBytes(left, other);
    setTime(-2000);
    EXPECT_EQ(project.only().state, LeftoverState::Incomplete);
    ASSERT_TRUE(keepLeftover(project.target, project.only()));
    EXPECT_EQ(project.only().state, LeftoverState::Kept);
    // Another size, or a file of somebody else, with the old time.
    const auto time = QFileInfo(left).lastModified();
    for (const auto& bytes : {good, QByteArray(other.size(), 'x')})
    {
        writeBytes(left, bytes);
        QFile file(left);
        ASSERT_TRUE(file.open(QIODevice::ReadWrite));
        ASSERT_TRUE(file.setFileTime(time, QFileDevice::FileModificationTime));
        file.close();
        EXPECT_EQ(project.only().state, bytes == good ? LeftoverState::Complete : LeftoverState::Uncertain);
    }
    writeBytes(left, good);
    // The student can still delete one that was kept.
    ASSERT_TRUE(keepLeftover(project.target, project.only()));
    const auto kept = project.only();
    EXPECT_EQ(kept.state, LeftoverState::Kept);
    EXPECT_TRUE(deleteLeftover(project.target, kept));
    EXPECT_TRUE(project.files().isEmpty());
}

TEST(NativeLeftovers, DeletingChecksTheFileAgain)
{
    Project project;
    const auto left = project.leaveOne();
    const auto other = project.leaveOne();
    const auto good = bytesOf(left);
    const auto found = findLeftovers(project.target).files.at(0);
    ASSERT_EQ(found.path, left);
    // Another file with the same content, and the same file with another one.
    replaceOutside(left, good);
    {
        QFile file(left);
        ASSERT_TRUE(file.open(QIODevice::ReadWrite));
        ASSERT_TRUE(file.setFileTime(found.modified, QFileDevice::FileModificationTime));
    }
    EXPECT_EQ(failureOf(deleteLeftover(project.target, found)), LeftoverFailure::Changed);
    EXPECT_EQ(failureOf(keepLeftover(project.target, found)), LeftoverFailure::Changed);
    EXPECT_EQ(failureOf(holdLeftover(project.target, found)), LeftoverFailure::Changed);
    writeBytes(left, good + 'x');
    EXPECT_EQ(failureOf(deleteLeftover(project.target, found)), LeftoverFailure::Changed);
    EXPECT_EQ(bytesOf(left), good + 'x');

    // Directly before the deletion, also the second time under the lock.
    writeBytes(left, good);
    const auto again = findLeftovers(project.target).files.at(0);
    ASSERT_EQ(again.state, LeftoverState::Complete);
#ifndef Q_OS_WIN // There, nobody can write to it while it is open.
    int reads = 0;
    project.calls.before = [&](const CallEvent& event)
    {
        if (event.call == Call::OpenOwn && event.path == project.record() && ++reads == 2)
        {
            writeBytes(left, "The work of somebody else.");
        }
    };
    EXPECT_EQ(failureOf(motrack::detail::deleteLeftover(project.calls, project.target, again)), LeftoverFailure::Changed);
    EXPECT_EQ(bytesOf(left), "The work of somebody else.");
    EXPECT_EQ(reads, 2);
    writeBytes(left, good);
#endif

    // An entry of a target that has no such file is never used.
    auto wrong = findLeftovers(project.target).files.at(0);
    ASSERT_EQ(wrong.state, LeftoverState::Complete);
    wrong.path = other;
    EXPECT_EQ(failureOf(deleteLeftover(project.target, wrong)), LeftoverFailure::Changed);
    wrong.path = left;
    wrong.saveId = QUuid::createUuid();
    EXPECT_EQ(failureOf(deleteLeftover(project.target, wrong)), LeftoverFailure::Changed);

    EXPECT_TRUE(deleteLeftover(project.target, findLeftovers(project.target).files.at(0)));
    EXPECT_FALSE(QFileInfo::exists(left));
    EXPECT_EQ(project.only().path, other);
}

TEST(NativeLeftovers, DeletingNoticesWhatDisappearsOrAppears)
{
    Project project;
    const auto left = project.leaveOne();
    const auto found = project.only();
    const auto record = bytesOf(project.record());
    // `act` runs directly before the record is read for the second time.
    const auto deleteWith = [&](const LeftoverFile& file, const std::function<void()>& act)
    {
        int reads = 0;
        project.calls.before = [&](const CallEvent& event)
        {
            if (event.call == Call::OpenOwn && event.path == project.record() && ++reads == 2)
            {
                act();
            }
        };
        const auto result = motrack::detail::deleteLeftover(project.calls, project.target, file);
        EXPECT_GE(reads, 2);
        return result;
    };
    // Its entry is gone.
    EXPECT_EQ(failureOf(deleteWith(found, [&] { project.writeRecord(someEntry()); })), LeftoverFailure::Changed);
    EXPECT_TRUE(QFileInfo::exists(left));
    writeBytes(project.record(), record);
    // The file is gone, though the student saw one.
    ASSERT_TRUE(QFile::rename(left, left + "x"));
    EXPECT_EQ(failureOf(deleteLeftover(project.target, found)), LeftoverFailure::Changed);
    EXPECT_EQ(failureOf(keepLeftover(project.target, found)), LeftoverFailure::Changed);
    EXPECT_EQ(failureOf(holdLeftover(project.target, found)), LeftoverFailure::Changed);
    // There was none, and now there is one.
    const auto gone = project.only();
    ASSERT_EQ(gone.state, LeftoverState::Gone);
    EXPECT_FALSE(deleteWith(gone, [&] { ASSERT_TRUE(QFile::rename(left + "x", left)); }));
    EXPECT_TRUE(QFileInfo::exists(left));
    EXPECT_EQ(project.only().state, LeftoverState::Complete);
}

/// Then only the size and the time can tell, and that is not enough to delete a file.
TEST(NativeLeftovers, WithoutFileIdentitiesNothingIsDeleted)
{
    motrack::detail::hideFileIdentities(true);
    const auto back = qScopeGuard([] { motrack::detail::hideFileIdentities(false); });
    Project project;
    const auto left = project.leaveOne();
    const auto good = bytesOf(left);
    const auto found = project.only();
    ASSERT_EQ(found.state, LeftoverState::Complete);
    EXPECT_FALSE(found.stamp);
    EXPECT_TRUE(holdLeftover(project.target, found));
    EXPECT_EQ(failureOf(deleteLeftover(project.target, found)), LeftoverFailure::Failed);
    EXPECT_EQ(bytesOf(left), good);
    EXPECT_EQ(project.entries().size(), 1U);
    const auto setTime = [&](const QDateTime& time)
    {
        QFile file(left);
        ASSERT_TRUE(file.open(QIODevice::ReadWrite));
        ASSERT_TRUE(file.setFileTime(time, QFileDevice::FileModificationTime));
    };
    setTime(found.modified.addSecs(-100));
    EXPECT_EQ(failureOf(holdLeftover(project.target, found)), LeftoverFailure::Changed);
    writeBytes(left, good + 'x');
    setTime(found.modified);
    EXPECT_EQ(failureOf(holdLeftover(project.target, found)), LeftoverFailure::Changed);
}

TEST(NativeLeftovers, NothingChangesWhileASaveRuns)
{
    Project project;
    const auto left = project.leaveOne();
    const auto found = project.only();
    QLockFile lock(project.base + "/project/My project~");
    ASSERT_TRUE(lock.tryLock(0));
    EXPECT_EQ(project.only().state, LeftoverState::InUse);
    EXPECT_EQ(failureOf(keepLeftover(project.target, found)), LeftoverFailure::Busy);
    EXPECT_EQ(failureOf(deleteLeftover(project.target, found)), LeftoverFailure::Busy);
    EXPECT_EQ(failureOf(holdLeftover(project.target, found)), LeftoverFailure::Busy);
    ASSERT_TRUE(QFile::rename(left, left + "x"));
    EXPECT_EQ(project.only().state, LeftoverState::Gone);
    ASSERT_TRUE(QFile::rename(left + "x", left));
    lock.unlock();
    EXPECT_EQ(project.only().state, LeftoverState::Complete);
}

/// Whatever the look does at that moment, a save could take its lock. This is also true for the saves of today.
TEST(NativeLeftovers, LookingIsNotInTheWayOfASave)
{
    Project project;
    project.leaveOne();
    int moments = 0;
    project.calls.before = [&](const CallEvent&)
    {
        ++moments;
        EXPECT_NO_THROW(motrack::withSaveDestinationLock(project.target, nullptr, [](const QString&) {}));
    };
    EXPECT_EQ(motrack::detail::findLeftovers(project.calls, project.target).files.at(0).state, LeftoverState::Complete);
    EXPECT_GE(moments, 3);
}

/// On Windows, another MoTrack can have the record open for a moment. That is never a reason to move it away.
TEST(NativeLeftovers, ARecordThatIsInUseIsTriedAgain)
{
    Project project;
    project.leaveOne();
    const auto found = project.only();
    const auto content = bytesOf(project.record());
    int blocked = 0;
    project.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
    {
        return event.call == Call::OpenOwn && event.path == project.record() && blocked-- > 0
                   ? std::optional(HookedCalls::failure(CallResult::Blocked))
                   : std::nullopt;
    };
    blocked = 10;
    EXPECT_EQ(motrack::detail::findLeftovers(project.calls, project.target).files.at(0).state, LeftoverState::Complete);
    EXPECT_EQ(project.calls.pauses, 10);
    blocked = 10;
    project.expectSaved();

    constexpr int ALWAYS = 100'000;
    blocked = ALWAYS;
    project.calls.pauses = 0;
    const auto looked = motrack::detail::findLeftovers(project.calls, project.target);
    EXPECT_TRUE(looked.busy);
    EXPECT_FALSE(looked.unusable);
    EXPECT_EQ(looked.problem, "");
    EXPECT_TRUE(looked.files.empty());
    EXPECT_GT(project.calls.pauses, 10);
    EXPECT_LT(project.calls.pauses, 100);
    const auto report = project.save();
    EXPECT_EQ(report.refusal, NativeSaveRefusal::Busy);
    EXPECT_FALSE(report.recordProblem);
    EXPECT_TRUE(report.problem && !report.problem->message.contains("Move"));
    EXPECT_EQ(failureOf(motrack::detail::deleteLeftover(project.calls, project.target, found)), LeftoverFailure::Busy);
    EXPECT_EQ(failureOf(motrack::detail::keepLeftover(project.calls, project.target, found)), LeftoverFailure::Busy);

    // Cancelling ends the wait.
    std::atomic_bool cancelled{false};
    project.calls.pauses = 0;
    project.calls.paused = [&]
    {
        cancelled = project.calls.pauses == 3;
    };
    EXPECT_TRUE(motrack::detail::findLeftovers(project.calls, project.target, &cancelled).busy);
    EXPECT_EQ(project.calls.pauses, 3);
    EXPECT_EQ(bytesOf(project.record()), content);
}

/// Windows says "access denied" for a record that is just being deleted.
TEST(NativeLeftovers, ARecordThatIsJustBeingDeletedIsNoProblem)
{
    Project project;
    project.leaveOne();
    int failures = 2;
    project.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
    {
        return event.call == Call::OpenOwn && event.path == project.record() && failures-- > 0 ? std::optional(HookedCalls::failure())
                                                                                               : std::nullopt;
    };
    EXPECT_EQ(motrack::detail::findLeftovers(project.calls, project.target).problem, "");
}

/// Where only the older renames exist, a look that reads the record is in the way of its replacement.
TEST(NativeLeftovers, ABlockedReplacementOfTheRecordIsTriedAgain)
{
    for (const bool onlyByName : {false, true})
    {
        SCOPED_TRACE(onlyByName);
        Project project;
        project.leaveOne();
        const auto content = bytesOf(project.record());
        project.calls.likeWindows = true;
        int blocked = 0;
        project.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
        {
            if (event.call == Call::Rename || event.call == Call::Keep || (onlyByName && event.call == Call::PlainRename))
            {
                return HookedCalls::failure(CallResult::NotSupported);
            }
            const bool replaces = event.call == Call::PlainRename || event.call == Call::ByName;
            return replaces && event.path == project.record() && blocked-- > 0 ? std::optional(HookedCalls::failure(CallResult::Blocked))
                                                                               : std::nullopt;
        };
        blocked = 10;
        project.expectSaved();
        EXPECT_EQ(project.calls.pauses, 10);
        EXPECT_EQ(bytesOf(project.record()), content);

        const auto target = bytesOf(project.target);
        const auto files = project.files();
        constexpr int ALWAYS = 100'000;
        blocked = ALWAYS;
        project.calls.pauses = 0;
        EXPECT_EQ(project.save().refusal, NativeSaveRefusal::Busy);
        EXPECT_GT(project.calls.pauses, 10);
        EXPECT_LT(project.calls.pauses, 200);

        std::atomic_bool cancelled{false};
        project.calls.pauses = 0;
        project.calls.paused = [&]
        {
            cancelled = true;
        };
        EXPECT_FALSE(motrack::detail::keepLeftover(project.calls, project.target, project.only(), &cancelled));
        EXPECT_EQ(project.calls.pauses, 1);
        EXPECT_EQ(bytesOf(project.record()), content);
        EXPECT_EQ(bytesOf(project.target), target);
        EXPECT_EQ(project.files(), files);
    }
}

/// Writing the folder to the drive can take long. Meanwhile, a look must be able to read the record.
TEST(NativeLeftovers, TheNewRecordIsClosedBeforeTheFolderIsSynced)
{
    Project project;
    project.calls.spaceInFile = qint64{100} * 1024 * 1024;
    bool closed = false;
    int synced = 0;
    project.calls.closed = [&](const QString& path)
    {
        closed = closed || path.endsWith(".json");
    };
    project.calls.before = [&](const CallEvent& event)
    {
        if (event.call == Call::SyncFolder && ++synced == 1)
        {
            EXPECT_TRUE(closed);
            EXPECT_TRUE(motrack::detail::systemReplacementCalls().openOwn(project.record(), motrack::detail::OwnAccess::Read));
        }
    };
    project.expectSaved();
    EXPECT_EQ(synced, 2);
}

#ifdef Q_OS_WIN
/// The same with real handles.
TEST(NativeLeftovers, RealHandlesAreWaitedFor)
{
    using motrack::detail::OwnAccess;
    Project project;
    project.leaveOne();
    auto& calls = motrack::detail::systemReplacementCalls();
    auto held = calls.openOwn(project.record(), OwnAccess::Alone);
    ASSERT_TRUE(held);
    const auto looked = motrack::detail::findLeftovers(project.calls, project.target);
    EXPECT_TRUE(looked.busy);
    EXPECT_EQ(looked.problem, "");
    const auto release = [&]
    {
        held->reset();
    };
    project.calls.paused = release;
    EXPECT_EQ(motrack::detail::findLeftovers(project.calls, project.target).files.size(), 1U);

    // A reader is in the way of the older rename.
    project.calls.answer = [](const CallEvent& event) -> std::optional<CallAnswer>
    {
        return event.call == Call::Rename ? std::optional(HookedCalls::failure(CallResult::NotSupported)) : std::nullopt;
    };
    held = calls.openOwn(project.record(), OwnAccess::Read);
    ASSERT_TRUE(held);
    project.calls.pauses = 0;
    project.expectSaved();
    EXPECT_GE(project.calls.pauses, 1);
    EXPECT_EQ(project.entries().size(), 1U);
}
#endif

/// Another look has the file for a moment.
TEST(NativeLeftovers, AFileThatIsInUseForAMomentIsTriedAgain)
{
    Project project;
    project.leaveOne();
    int blocked = 0;
    project.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
    {
        return event.call == Call::OpenOwn && event.path != project.record() && ++blocked <= 2
                   ? std::optional(HookedCalls::failure(CallResult::Blocked))
                   : std::nullopt;
    };
    const auto found = motrack::detail::findLeftovers(project.calls, project.target);
    EXPECT_EQ(found.files.at(0).state, LeftoverState::Complete);
    blocked = 0;
    EXPECT_TRUE(motrack::detail::deleteLeftover(project.calls, project.target, found.files.at(0)));
}

TEST(NativeLeftovers, ASaveWaitsAMomentForTheLock)
{
    Project project;
    QLockFile lock(project.base + "/project/My project~");
    std::atomic_bool cancelled{false};
    const auto saveWhile = [&](const std::function<void()>& act)
    {
        EXPECT_TRUE(lock.tryLock(0));
        const auto later = std::async(std::launch::async,
                                      [&act]
                                      {
                                          std::this_thread::sleep_for(std::chrono::milliseconds(100));
                                          act();
                                      });
        auto report = motrack::detail::saveNativeFile(smallSave(QString::fromUtf8(MOTRACK_FIXTURES) + "/native/baseline.trk",
                                                                motrack::LocalMedia{.path = project.picture},
                                                                project.target),
                                                      project.options,
                                                      {},
                                                      project.calls,
                                                      &cancelled);
        later.wait();
        return report;
    };
    const auto waited = saveWhile([&] { lock.unlock(); });
    EXPECT_EQ(waited.outcome, Outcome::Saved) << describe(waited);
    // It does not wait for ever, and the student can cancel it.
    const auto busy = saveWhile([] {});
    EXPECT_EQ(busy.refusal, NativeSaveRefusal::Busy);
    lock.unlock();
    const auto stopped = saveWhile([&] { cancelled = true; });
    EXPECT_EQ(stopped.outcome, Outcome::Cancelled);
}

TEST(NativeLeftovers, AnInterruptedPairedSaveIsNotInTheWay)
{
    Project project;
    project.leaveOne();
    writeBytes(project.base + "/project/.My project.motrack-save.json", "{}");
    EXPECT_TRUE(deleteLeftover(project.target, project.only()));
    EXPECT_EQ(project.save().refusal, NativeSaveRefusal::PendingRecovery);
}

TEST(NativeLeftovers, AnOpenCopyKeepsTheFile)
{
    Project project;
    const auto left = project.leaveOne();
    const auto found = project.only();
    {
        const auto held = holdLeftover(project.target, found);
        ASSERT_TRUE(held);
        EXPECT_EQ((*held)->path(), left);
        EXPECT_EQ(motrack::readNativeSources((*held)->path()).sources.size(), 1U);
        EXPECT_EQ(project.only().state, LeftoverState::InUse);
        EXPECT_EQ(failureOf(deleteLeftover(project.target, found)), LeftoverFailure::InUse);
        EXPECT_TRUE(holdLeftover(project.target, found)); // A second window.
        // The student saves the project meanwhile. The entry stays.
        project.expectSaved();
        EXPECT_EQ(project.entries().size(), 1U);
    }
    EXPECT_TRUE(deleteLeftover(project.target, project.only()));

    const auto second = project.leaveOne();
    writeBytes(second, bytesOf(second).first(200));
    EXPECT_EQ(project.only().state, LeftoverState::Incomplete);
    EXPECT_EQ(failureOf(holdLeftover(project.target, project.only())), LeftoverFailure::Uncertain);
}

// ---- Errors of the system

TEST(NativeLeftovers, AFailedCallLosesNoEntry)
{
    enum class Act : std::uint8_t
    {
        Keep,
        DeleteOneOfTwo,
        DeleteTheOnlyOne
    };
    for (const auto act : {Act::Keep, Act::DeleteOneOfTwo, Act::DeleteTheOnlyOne})
    {
        for (const auto result : {CallResult::Failed, CallResult::NotSupported, CallResult::Blocked})
        {
            for (const bool always : {false, true})
            {
                int number = 1;
                for (bool last = false; !last; number += CALL_STEP)
                {
                    SCOPED_TRACE(testing::Message() << "act " << static_cast<int>(act) << ", result " << static_cast<int>(result)
                                                    << (always ? ", from call " : ", call ") << number);
                    Project project;
                    const auto left = project.leaveOne();
                    const auto other = act == Act::DeleteOneOfTwo ? project.leaveOne() : QString();
                    const auto found = findLeftovers(project.target).files.at(0);
                    project.calls.log.clear();
                    project.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
                    {
                        return event.number == number || (always && event.number > number) ? std::optional(HookedCalls::failure(result))
                                                                                           : std::nullopt;
                    };
                    const auto done = act == Act::Keep ? motrack::detail::keepLeftover(project.calls, project.target, found)
                                                       : motrack::detail::deleteLeftover(project.calls, project.target, found);
                    last = std::cmp_greater(number, project.calls.log.size());
                    const auto now = findLeftovers(project.target);
                    EXPECT_EQ(now.problem, "");
                    const bool here = QFileInfo::exists(left);
                    // A file that is there has its entry.
                    EXPECT_TRUE(!here || std::ranges::contains(now.files, left, &LeftoverFile::path));
                    EXPECT_TRUE(act != Act::Keep || here);
                    EXPECT_TRUE(act != Act::DeleteOneOfTwo || std::ranges::contains(now.files, other, &LeftoverFile::path));
                    if (done)
                    {
                        EXPECT_EQ(here, act == Act::Keep);
                        EXPECT_EQ(now.files.size(), act == Act::DeleteTheOnlyOne ? 0U : 1U);
                    }
                    else if (act == Act::Keep)
                    {
                        EXPECT_EQ(now.files.at(0).state, LeftoverState::Complete);
                    }
                    if (!always)
                    {
                        // No half record stays.
                        EXPECT_TRUE(project.files().filter(QRegularExpression("^[a-z0-9]{26}\\.json$")).isEmpty());
                    }
                }
                EXPECT_GT(number, 4);
            }
        }
    }
}

TEST(NativeLeftovers, ALostAnswerOfTheRecordIsNoticed)
{
    Project project;
    project.calls.loseAnswerFor = project.record();
    project.expectSaved();
    EXPECT_EQ(project.calls.loseAnswerFor, QString());
    EXPECT_EQ(project.files(), QStringList{"My project.motrack"});
}

TEST(NativeLeftovers, AFullDriveStopsBeforeTheBigFile)
{
    Project project;
    writeBytes(project.target, "An old project.");
    project.calls.spaceInFile = 60; // Enough for the files that try the drive.
    const auto report = project.save();
    EXPECT_EQ(report.outcome, Outcome::Failed);
    ASSERT_TRUE(report.problem);
    EXPECT_EQ(report.problem->step, motrack::NativeSaveStep::Record);
    EXPECT_FALSE(report.problem->cause.isEmpty());
    EXPECT_EQ(project.files(), QStringList{"My project.motrack"});
    EXPECT_EQ(bytesOf(project.target), "An old project.");
}

// ---- Other processes

struct Child
{
    QProcess process;

    Child() = default;
    ~Child()
    {
        stop();
    }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    Child(Child&&) = delete;
    Child& operator=(Child&&) = delete;

    void start(const QStringList& arguments)
    {
        process.start(QString::fromUtf8(MOTRACK_CORPUS_PROBE), arguments);
    }
    void save(const Project& project, const QString& moment, const QString& when, const QString& calls = "system")
    {
        start({"--interrupt-native-save",
               QString::fromUtf8(MOTRACK_FIXTURES) + "/native/baseline.trk",
               project.picture,
               project.target,
               moment,
               when,
               calls});
    }
    void waitUntilReady()
    {
        ASSERT_TRUE(process.waitForReadyRead(30'000)) << process.readAllStandardError().toStdString();
        ASSERT_TRUE(process.readLine().startsWith("ready"));
    }
    void stop()
    {
        if (process.state() != QProcess::NotRunning)
        {
            process.kill();
            EXPECT_TRUE(process.waitForFinished(30'000));
        }
    }
};

TEST(NativeLeftovers, ARunningSaveOfAnotherProcessIsInUseUntilItIsKilled)
{
    Project quiet;
    quiet.expectSaved();
    const auto& log = quiet.calls.log;
    const auto synced =
        std::ranges::find_if(log, [](const CallEvent& event) { return event.call == Call::Sync && !event.path.endsWith(".json"); });
    ASSERT_NE(synced, log.end());
    Project project;
    Child child;
    child.save(project, QString::number(synced->number), "wait");
    child.waitUntilReady();
    const auto running = project.only();
    EXPECT_EQ(running.state, LeftoverState::InUse);
    EXPECT_EQ(failureOf(deleteLeftover(project.target, running)), LeftoverFailure::Busy);
    EXPECT_EQ(failureOf(keepLeftover(project.target, running)), LeftoverFailure::Busy);
#ifndef Q_OS_WIN
    // Also without the target's lock, for example because the folder got another name: the file has its own one.
    ASSERT_TRUE(QDir(project.base).rename("project", "moved"));
    ASSERT_TRUE(QFile::remove(project.base + "/moved/My project~"));
    ASSERT_TRUE(QFile::remove(project.base + "/moved/.My project.motrack-save.lock"));
    const auto moved = findLeftovers(project.base + "/moved/My project.motrack");
    ASSERT_EQ(moved.files.size(), 1U);
    EXPECT_EQ(moved.files.front().state, LeftoverState::InUse);
    EXPECT_EQ(failureOf(deleteLeftover(project.base + "/moved/My project.motrack", moved.files.front())), LeftoverFailure::InUse);
    ASSERT_TRUE(QDir(project.base).rename("moved", "project"));
#endif
    child.stop();
#ifdef Q_OS_WIN
    // The system has deleted the file. Only the entry is left.
    EXPECT_EQ(project.only().state, LeftoverState::Gone);
#else
    EXPECT_EQ(project.only().state, LeftoverState::Complete);
    EXPECT_TRUE(deleteLeftover(project.target, project.only()));
#endif
    project.expectSaved();
    EXPECT_EQ(project.files(), QStringList{"My project.motrack"});
}

TEST(NativeLeftovers, ACopyThatIsOpenInAnotherProcessIsInUse)
{
    Project project;
    project.leaveOne();
    const auto found = project.only();
    Child child;
    child.start({"--hold-leftover", project.target});
    child.waitUntilReady();
    EXPECT_EQ(project.only().state, LeftoverState::InUse);
    EXPECT_EQ(failureOf(deleteLeftover(project.target, found)), LeftoverFailure::InUse);
    child.stop();
    EXPECT_TRUE(deleteLeftover(project.target, project.only()));
}

/// Whenever the process ends, everything large that it leaves is in the record.
TEST(NativeLeftovers, AKilledSaveIsFoundAtEveryMoment)
{
    for (const bool older : {false, true})
    {
        int left = 0;
        int reached = 0;
        for (int number = 1;; number += CALL_STEP)
        {
            SCOPED_TRACE(testing::Message() << (older ? "older calls, " : "") << "after " << number);
            Project project;
            writeBytes(project.target, "An old project.");
            Child child;
            child.save(project, QString::number(number), "after", older ? "older" : "system");
            ASSERT_TRUE(child.process.waitForFinished(30'000));
            if (child.process.exitCode() == 3)
            {
                break;
            }
            ASSERT_EQ(child.process.exitCode(), 0) << child.process.readAllStandardError().toStdString();
            ++reached;
            const auto found = findLeftovers(project.target);
            EXPECT_EQ(found.problem, "");
            for (const auto& name : project.files())
            {
                const QFileInfo info(project.base + "/project/" + name);
                if (isTemporaryName(name) && info.size() > 30)
                {
                    ++left;
                    const auto file = std::ranges::find(found.files, info.filePath(), &LeftoverFile::path);
                    ASSERT_NE(file, found.files.end());
                    EXPECT_EQ(file->state, LeftoverState::Complete);
                }
            }
            project.expectSaved();
            for (const auto& file : findLeftovers(project.target).files)
            {
                EXPECT_NE(file.state, LeftoverState::Gone); // The save has cleaned them.
            }
        }
        EXPECT_GT(reached, 20 / CALL_STEP);
#ifndef Q_OS_WIN
        EXPECT_GT(left, 3);
#endif
    }
}

TEST(NativeLeftovers, ASaveThatIsKilledWhileItWritesLeavesAnIncompleteFile)
{
    Project project;
    writeBytes(project.picture, QByteArray(qsizetype{3} * 1024 * 1024, 'p'));
    Child child;
    child.save(project, QString::number(5 * 512 * 1024), "writing");
    ASSERT_TRUE(child.process.waitForFinished(30'000));
    ASSERT_EQ(child.process.exitCode(), 0) << child.process.readAllStandardError().toStdString();
    const auto found = project.only();
#ifdef Q_OS_WIN
    EXPECT_EQ(found.state, LeftoverState::Gone);
#else
    EXPECT_EQ(found.state, LeftoverState::Incomplete);
    EXPECT_GT(found.size, 1024 * 1024);
#endif
    EXPECT_TRUE(deleteLeftover(project.target, found));
    EXPECT_TRUE(project.files().isEmpty());
}

} // namespace
