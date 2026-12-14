#include "drive_report.hpp"

#include "filesystem_path.hpp"
#include "legacy_project.hpp"
#include "local_media_path.hpp"
#include "native_replacement.hpp"
#include "native_replacement_calls.hpp"
#include "native_sources.hpp"
#include "replacement_calls.hpp"
#include "stored_media.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStorageInfo>
#include <QSysInfo>
#include <QUuid>

#include <cstdio>
#include <exception>
#include <memory>
#include <optional>
#include <utility>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(Q_OS_DARWIN)
#include <cerrno>

#include <fcntl.h>
#include <unistd.h>
#endif

namespace motrack::test
{
namespace
{

using detail::CallAnswer;
using detail::CallResult;
using detail::IfExists;

void print(const QString& line)
{
    std::fputs((line + '\n').toUtf8().constData(), stdout);
    std::fflush(stdout); // So that the last line shows where a drive hangs.
}

QString nameOf(CallResult result)
{
    switch (result)
    {
    case CallResult::Done:
        return "done";
    case CallResult::NotSupported:
        return "NOT SUPPORTED";
    case CallResult::Exists:
        return "exists";
    case CallResult::Missing:
        return "missing";
    case CallResult::Blocked:
        return "blocked";
    case CallResult::NotAllowed:
        return "not allowed";
    case CallResult::Failed:
        break;
    }
    return "FAILED";
}

QString nameOf(Call call)
{
    switch (call)
    {
    case Call::Create:
        return "create";
    case Call::Keep:
        return "turn deletion off";
    case Call::OpenTarget:
        return "open target";
    case Call::Sync:
        return "sync file";
    case Call::Rename:
        return "rename";
    case Call::PlainRename:
        return "older rename";
    case Call::ByName:
        return "MoveFileEx";
    case Call::Remove:
    case Call::RemoveByName:
        return "delete";
    case Call::SyncFolder:
        return "sync folder";
    case Call::CreateFolder:
        return "Create a folder";
    case Call::RenameFolder:
        return "Rename a folder";
    case Call::FillFolder:
        return "Move a file";
    case Call::RemoveFolder:
        return "Delete a folder";
    case Call::OpenOwn:
        return "open a file of MoTrack";
    case Call::Claim:
        return "lock the new file";
    case Call::ReadOnly:
    case Call::TakeRights:
    case Call::Links:
        break;
    }
    return "other";
}

QString nameOf(NativeSaveOutcome outcome)
{
    switch (outcome)
    {
    case NativeSaveOutcome::Saved:
        return "SAVED";
    case NativeSaveOutcome::SavedWithLoss: // Only for copies of media.
        return "SAVED, WITH LOSS";
    case NativeSaveOutcome::SavedNotConfirmed:
        return "SAVED, NOT CONFIRMED";
    case NativeSaveOutcome::SavedNotAsExpected:
        return "SAVED, NOT AS EXPECTED";
    case NativeSaveOutcome::Unclear:
        return "UNCLEAR";
    case NativeSaveOutcome::Conflict:
        return "CONFLICT";
    case NativeSaveOutcome::Cancelled:
        return "CANCELLED";
    case NativeSaveOutcome::Refused:
        return "REFUSED";
    case NativeSaveOutcome::Failed:
        break;
    }
    return "FAILED";
}

QString textOf(const CallAnswer& answer)
{
    const auto name = nameOf(answer.result);
    return answer.done() ? name : QStringLiteral("%1, error %2 (%3)").arg(name, QString::number(answer.error), answer.cause.trimmed());
}

void print(const QString& what, const CallAnswer& answer)
{
    print(QStringLiteral("%1: %2").arg(what, textOf(answer)));
}

QString yesNo(bool yes)
{
    return yes ? "yes" : "NO";
}

void writeFile(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size())
    {
        print("Writing a small file FAILED: " + file.errorString());
    }
}

QByteArray readFile(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

/// One open new file and an old one, for each try.
struct Pair
{
    explicit Pair(const QString& folder, const QString& name)
        : fresh(folder + '/' + name + "new"), old(folder + '/' + name + "old"), free(folder + '/' + name + "free")
    {
        writeFile(old, "old");
        auto made = detail::systemReplacementCalls().create(fresh, {});
        if (!made)
        {
            print("Create a file", made.error());
            return;
        }
        file = std::move(*made);
        file->write("new");
    }
    QString fresh;
    QString old;
    QString free;
    std::unique_ptr<QFile> file;
};

using Rename = CallAnswer (detail::ReplacementCalls::*)(QFile&, const QString&, const QString&, IfExists);

void tryRename(const QString& folder, const QString& name, Rename rename)
{
    auto& calls = detail::systemReplacementCalls();
    const auto run = [&](const QString& what, IfExists exists, bool toOld, bool reader)
    {
        Pair pair(folder, name.left(1) + QString::number(qHash(what)));
        if (!pair.file)
        {
            return;
        }
        auto target = reader ? calls.openTarget(pair.old) : detail::OpenedFile{};
        const auto& to = toOld ? pair.old : pair.free;
        print(name + ", " + what, (calls.*rename)(*pair.file, pair.fresh, to, exists));
        const bool counted = reader && target;
        const auto links = counted ? calls.links(**target) : std::nullopt;
        pair.file.reset();
        if (target)
        {
            target->reset();
        }
        print(QStringLiteral("    afterwards: target \"%1\", temporary name %2%3")
                  .arg(QString::fromUtf8(readFile(to)),
                       QFileInfo::exists(pair.fresh) ? "in use" : "gone",
                       links ? ", links of the old file " + QString::number(*links) : QString()));
    };
    run("new name in use", IfExists::Refuse, true, false);
    run("new name free", IfExists::Refuse, false, false);
    run("replace", IfExists::Replace, true, false);
    run("replace with open reader", IfExists::Replace, true, true);
}

void tryCalls(const QString& folder)
{
    auto& calls = detail::systemReplacementCalls();
    const auto kept = folder + "/kept";
    auto deleted = calls.create(kept, {.deletedOnClose = true});
    print("Create a file that is deleted on close", deleted ? CallAnswer{} : deleted.error());
    if (deleted)
    {
        (*deleted)->write("new");
        print("Turn deletion on close off", calls.keep(**deleted));
        deleted->reset();
        print("    is the file still there after closing: " + yesNo(QFileInfo::exists(kept)));
        auto again = calls.create(folder + "/deleted", {.deletedOnClose = true});
        if (again)
        {
            again->reset();
            print("    is another one gone after closing: " + yesNo(!QFileInfo::exists(folder + "/deleted")));
        }
    }
    else
    {
        print("Turn deletion on close off: not tried");
    }
    tryRename(folder, "Rename", &detail::ReplacementCalls::rename);
    tryRename(folder, "Older rename", &detail::ReplacementCalls::plainRename);
    for (const auto exists : {IfExists::Refuse, IfExists::Replace})
    {
        Pair pair(folder, exists == IfExists::Refuse ? "mr" : "mx");
        pair.file.reset();
        print(exists == IfExists::Refuse ? "MoveFileEx, new name in use" : "MoveFileEx, replace",
              calls.renameByName(pair.fresh, pair.old, exists));
    }
    {
        Pair pair(folder, "s");
        if (pair.file)
        {
            print("Sync of a file", calls.sync(*pair.file));
            print("    file identity: " + yesNo(localFileIdentity(*pair.file).has_value()));
            print("    identity, size and times: " + yesNo(localFileStamp(*pair.file).has_value()));
            print("    the path gives the same identity: " + yesNo(localFileIdentity(pair.fresh) == localFileIdentity(*pair.file)));
            print("Delete the open file", calls.remove(*pair.file, pair.fresh));
        }
        auto target = calls.openTarget(pair.old);
        print("Open a target", target ? CallAnswer{} : target.error());
        if (target)
        {
            QFile writer(pair.old);
            print("    can others write to it meanwhile: " + QString(writer.open(QIODevice::ReadWrite) ? "yes" : "no"));
        }
    }
    print("Sync of the folder", calls.syncFolder(folder));
#ifdef Q_OS_WIN
    // MoTrack does not use this call. This finds out whether it could.
    const auto native = QDir::toNativeSeparators(folder);
    const auto path = (native.startsWith(R"(\\)") ? native : R"(\\?\)" + native).toStdWString(); // Also beyond MAX_PATH.
    const auto handle = CreateFileW(path.c_str(),
                                    GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr,
                                    OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS,
                                    nullptr);
    if (handle == INVALID_HANDLE_VALUE)
    {
        print("FlushFileBuffers on the folder: cannot open it, error " + QString::number(GetLastError()));
    }
    else
    {
        const bool flushed = FlushFileBuffers(handle) != 0;
        const auto error = GetLastError();
        print("FlushFileBuffers on the folder: " + (flushed ? QString("done") : "error " + QString::number(error)));
        CloseHandle(handle);
    }
#elif defined(Q_OS_DARWIN)
    for (const auto& path : {folder, kept})
    {
        // If the first one is not there, MoTrack uses the second one without saying it.
        const int descriptor = ::open(toFilesystemPath(path).c_str(), O_RDONLY | O_CREAT * (path == kept ? 1 : 0), 0600);
        const int full = ::fcntl(descriptor, F_FULLFSYNC) == -1 ? errno : 0;
        const int plain = ::fsync(descriptor) == -1 ? errno : 0;
        ::close(descriptor);
        print(QStringLiteral("%1: F_FULLFSYNC error %2, fsync error %3 (0 is done)")
                  .arg(path == kept ? "A file" : "The folder", QString::number(full), QString::number(plain)));
    }
#endif
}

void trySave(const QString& what, const QString& folder, const QString& picture, std::shared_ptr<StoredMedia>* reader = nullptr)
{
    HookedCalls calls;
    calls.said = [](const CallEvent& event, const CallAnswer& answer)
    {
        const bool expected = answer.result == CallResult::Exists || answer.result == CallResult::Missing;
        if (!answer.done() && !expected)
        {
            print(QStringLiteral("    call %1, %2: %3").arg(QString::number(event.number), nameOf(event.call), textOf(answer)));
        }
    };
    NativeSaveOptions options;
    options.writing.checkLocal = [](int, const QString&, QFileDevice&)
    {
        return LocalMediaAnswer::Same;
    };
    options.expectation.nameChosen = true;
    options.sessionHasChanges = []
    {
        return true;
    };
    options.closeReaders = [reader]
    {
        if (reader != nullptr)
        {
            print("    the reader had to be closed");
            reader->reset(); // The last owner closes the file.
        }
    };
    const auto report = detail::saveNativeFile(
        smallSave(QString::fromUtf8(MOTRACK_FIXTURES) + "/native/baseline.trk", LocalMedia{.path = picture}, folder + "/project.motrack"),
        options,
        {},
        calls);
    QString used = "none";
    for (const auto& event : calls.log)
    {
        const bool renames = event.call == Call::Rename || event.call == Call::PlainRename || event.call == Call::ByName;
        used = renames && QFileInfo(event.path).fileName() == "project.motrack" ? nameOf(event.call) : used;
    }
    print(QStringLiteral("%1: %2; last way: %3").arg(what, nameOf(report.outcome), used));
    if (report.problem)
    {
        print(QStringLiteral("    step %1, error %2: %3 (%4)")
                  .arg(QString::number(static_cast<int>(report.problem->step)),
                       QString::number(report.problem->error),
                       QString::fromStdString(report.problem->message),
                       report.problem->cause.trimmed()));
    }
    const auto names = QDir(folder).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    print(QStringLiteral("    files in the folder: %1 (1 is right)").arg(QString::number(names.size())));
}

/// The real reader of media in a project, so it has the file open as MoTrack would.
std::shared_ptr<StoredMedia> openReader(const QString& project)
{
    const auto contents = readNativeContents(project);
    const auto sources = contents ? std::optional(readNativeSources(project)) : std::nullopt;
    if (!sources || sources->media.empty())
    {
        print("The saved project cannot be opened.");
        return nullptr;
    }
    auto opened = openStoredMedia(project, sources->saveId, {{{.record = sources->media.front(), .name = "picture.png"}}});
    return opened.media.empty() ? nullptr : std::shared_ptr<StoredMedia>(std::move(opened.media.front()));
}

void tryDrive(const QString& base)
{
    const auto calls = base + "/calls";
    const auto saves = base + "/saves";
    if (!QDir(base).mkdir("calls") || !QDir(base).mkdir("saves"))
    {
        throw ProjectError("The test folder cannot be used.");
    }
    print("--- Single calls");
    tryCalls(calls);
    print("--- Whole saves");
    const auto picture = base + "/picture.png";
    writeFile(picture, "a picture");
    trySave("Save a new project", saves, picture);
    trySave("Save over it", saves, picture);
    auto reader = openReader(saves + "/project.motrack");
    trySave("Save with open reader", saves, picture, &reader);
    if (reader)
    {
        print("    the old reader still reads the old picture: " + yesNo(reader->readAll() == "a picture"));
    }
}

} // namespace

int reportDrive(const QString& folder)
{
    print("MOTRACK DRIVE REPORT 3");
    // Without this check, an empty name would mean the current folder.
    const auto place = QFileInfo(folder).canonicalFilePath();
    if (folder.isEmpty() || place.isEmpty() || !QFileInfo(place).isDir())
    {
        print("STOPPED: name a drive or a folder that exists.");
        return 1;
    }
    const QStorageInfo drive(place);
    print("System: " + QSysInfo::prettyProductName() + ", " + QSysInfo::kernelVersion() + ", " + QSysInfo::currentCpuArchitecture());
    print("File system: " + QString::fromUtf8(drive.fileSystemType()) + ", block " + QString::number(drive.blockSize()));
    const auto name = "motrack-drive-test-" + QUuid::createUuid().toString(QUuid::Id128).first(12);
    const auto base = QDir(place).filePath(name);
    // Before anything is written: if this program is killed, somebody can find its folder.
    print("Test folder: " + name);
    if (!QDir(place).mkdir(name))
    {
        print("STOPPED: the test folder cannot be created.");
        return 1;
    }
    bool finished = false;
    try
    {
        tryDrive(base);
        finished = true;
    }
    catch (const std::exception& error)
    {
        print("STOPPED: " + QString::fromUtf8(error.what()).replace(base, "(test folder)"));
    }
    const bool gone = QDir(base).removeRecursively();
    print("The test folder is gone: " + yesNo(gone));
    print("END OF REPORT");
    return finished ? 0 : 1;
}

} // namespace motrack::test
