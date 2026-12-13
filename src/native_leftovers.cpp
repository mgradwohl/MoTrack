#include "native_leftovers.hpp"

#include "legacy_project.hpp"
#include "native_container.hpp"
#include "native_contents.hpp"
#include "native_leftover_record.hpp"
#include "native_replacement_calls.hpp"
#include "native_sources.hpp"
#include "paired_save.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <functional>
#include <tuple>
#include <utility>

namespace motrack
{
namespace
{

using detail::CallResult;
using detail::LeftoverEntries;
using detail::LeftoverEntry;
using detail::OwnAccess;
using detail::ReplacementCalls;
using Failure = LeftoverFailure;
using State = LeftoverState;
using Done = std::expected<void, LeftoverError>;

bool isCancelled(const std::atomic_bool* cancelled)
{
    return cancelled != nullptr && cancelled->load();
}

std::unexpected<LeftoverError> failed(Failure failure, std::string message, QString cause = {})
{
    return std::unexpected(LeftoverError{.failure = failure, .message = std::move(message), .cause = std::move(cause), .record = {}});
}

std::unexpected<LeftoverError> changed()
{
    return failed(Failure::Changed, "The temporary file changed meanwhile.");
}

std::unexpected<LeftoverError> recordError(const detail::LeftoverRecordError& error)
{
    auto result = failed(error.busy       ? Failure::Busy
                         : error.unusable ? Failure::Record
                                          : Failure::Failed,
                         error.message,
                         error.answer.cause);
    result.error().record = error.unusable;
    return result;
}

/// As the save names it. Empty if there can be no project.
QString physicalTarget(const QString& target)
{
    return target.isEmpty() ? QString() : QDir::fromNativeSeparators(physicalLocalFilePath(target));
}

QString pathOf(const QString& target, const LeftoverEntry& entry)
{
    return QDir(QFileInfo(target).path()).filePath(entry.name);
}

/// Runs `work` with the target's lock, or says why not.
Done withLock(const QString& target, const std::function<Done()>& work)
{
    Done result;
    bool locked = false;
    try
    {
        withSaveDestinationLockOnly(target,
                                    [&](const QString&)
                                    {
                                        locked = true;
                                        result = work();
                                    });
    }
    catch (const SaveDestinationError& error)
    {
        if (locked)
        {
            throw;
        }
        return failed(Failure::Busy, error.what());
    }
    catch (const ProjectError& error)
    {
        if (locked)
        {
            throw;
        }
        return failed(Failure::Failed, error.what());
    }
    return result;
}

struct Look
{
    qint64 size = 0;
    QDateTime modified;
    std::optional<LocalFileStamp> stamp;

    explicit Look(QFile& file) : size(file.size()), modified(detail::changeTime(file)), stamp(localFileStamp(file))
    {}
    bool operator==(const Look&) const = default;
    [[nodiscard]] bool isOf(const LeftoverFile& found) const
    {
        return modified.isValid() && size == found.size && modified == found.modified && stamp == found.stamp;
    }
};

/// Whether the file starts as a save with this ID does. Only then it is MoTrack's own.
bool isOwn(QFile& file, const QUuid& saveId, const std::atomic_bool* cancelled)
{
    try
    {
        return readFirstSaveId(file, cancelled) == saveId;
    }
    catch (const ProjectError&)
    {
        return false;
    }
}

/// Only whether it opens as a project without any damage. Its archives are extracted for that.
bool isValidProject(QFile& file, const QUuid& saveId, const std::atomic_bool* cancelled)
{
    try
    {
        const auto opened = detail::readNativeSources(file, {}, cancelled);
        return opened.saveId == saveId && opened.verified && !opened.mustProtect &&
               std::ranges::none_of(opened.sources, [](const NativeSource& source) { return source.problem.has_value(); }) &&
               std::ranges::all_of(opened.media, [](const MediaRecord& media) { return media.damage == MediaDamage::None; });
    }
    catch (const ProjectError&)
    {
        return false;
    }
}

/// `Incomplete`, `Complete` or `Uncertain`.
State assess(QFile& file, const QUuid& saveId, const std::atomic_bool* cancelled)
{
    if (!isOwn(file, saveId, cancelled))
    {
        return State::Uncertain;
    }
    try
    {
        std::ignore = readContainerDirectory(file, cancelled);
    }
    catch (const ContainerReadError&)
    {
        return State::Uncertain;
    }
    catch (const ProjectError&)
    {
        return isCancelled(cancelled) ? State::Uncertain : State::Incomplete;
    }
    // The writer adds the list of contents at the end. So a file that has one and is not valid was changed by somebody else.
    return isValidProject(file, saveId, cancelled) ? State::Complete : State::Uncertain;
}

/// SHA-256 of the whole file. Empty if it cannot be read, or when cancelled.
QByteArray fileDigest(QFile& file, const std::atomic_bool* cancelled)
{
    constexpr qsizetype BYTES = qsizetype{1024} * 1024;
    if (!file.seek(0)) // It also clears an earlier error.
    {
        return {};
    }
    QCryptographicHash digest(QCryptographicHash::Sha256);
    QByteArray buffer(BYTES, Qt::Uninitialized);
    for (;;)
    {
        const auto count = file.read(buffer.data(), buffer.size());
        if (count < 0 || file.error() != QFileDevice::NoError || isCancelled(cancelled))
        {
            return {};
        }
        if (count == 0)
        {
            return digest.result();
        }
        digest.addData(QByteArrayView(buffer).first(count));
    }
}

qint64 recordedTime(const Look& look)
{
    return std::max<qint64>(look.modified.isValid() ? look.modified.toMSecsSinceEpoch() : 0, 0);
}

/// The second question is only needed if something has changed the time.
bool isStillKept(QFile& file, const Look& look, const LeftoverEntry& entry, const std::atomic_bool* cancelled)
{
    const auto& kept = entry.kept;
    if (!kept || kept->size != look.size || !isOwn(file, entry.saveId, cancelled))
    {
        return false;
    }
    const auto time = recordedTime(look);
    return (time != 0 && time == kept->modified) || fileDigest(file, cancelled) == kept->sha256;
}

LeftoverFile examine(QFile& file, const LeftoverEntry& entry, LeftoverFile result, const std::atomic_bool* cancelled)
{
    const Look before(file);
    result.state = isStillKept(file, before, entry, cancelled) ? State::Kept : assess(file, entry.saveId, cancelled);
    if (result.state == State::Uncertain || !before.modified.isValid() || isCancelled(cancelled) || Look(file) != before)
    {
        result.state = State::Uncertain;
        return result;
    }
    result.size = before.size;
    result.modified = before.modified;
    result.stamp = before.stamp;
    return result;
}

/// Another look has the file `Alone` for a moment. Only a file that stays in use is in use.
detail::OpenedFile openPatiently(ReplacementCalls& calls, const QString& path, OwnAccess access)
{
    constexpr int TRIES = 5;
    constexpr int WAIT_MS = 2;
    for (int attempt = 1;; ++attempt)
    {
        auto file = calls.openOwn(path, access);
        if (file || file.error().result != CallResult::Blocked || attempt == TRIES)
        {
            return file;
        }
        calls.pause(WAIT_MS);
    }
}

/// What one entry leads to, when no save is writing it. A file that is nobody's is opened for `examine`.
std::pair<State, std::unique_ptr<QFile>> openUnused(ReplacementCalls& calls, const QString& path)
{
    const auto stateOf = [&](const detail::CallAnswer& error)
    {
        return error.result == CallResult::Blocked                                                  ? State::InUse
               : error.result == CallResult::Missing && calls.present(path) == std::optional(false) ? State::Gone
                                                                                                    : State::Uncertain;
    };
    // Only for a moment, so that two MoTracks can look at the same time. Nobody starts to write an old file again.
    if (const auto alone = openPatiently(calls, path, OwnAccess::Alone); !alone)
    {
        return {stateOf(alone.error()), nullptr};
    }
    auto file = openPatiently(calls, path, OwnAccess::Read);
    return file ? std::pair(State::Uncertain, std::move(*file)) : std::pair(stateOf(file.error()), std::unique_ptr<QFile>());
}

/// Runs `open` when no save can be writing a recorded file. `read` reads the record, and gives its target's name.
///
/// **It takes no lock while there is no lock file,** so it is in nobody's way. That is enough: each entry was written by a save
/// that had the lock, so without a lock file after the reading, that save is over. No later save writes to an old file. The
/// lock file of a killed save stays, and only taking the lock shows that it is one.
Done whenNoSaveRuns(ReplacementCalls& calls,
                    const QString& target,
                    const std::function<std::expected<QString, LeftoverError>()>& read,
                    const std::function<Done()>& open)
{
    const auto name = read();
    if (!name)
    {
        return std::unexpected(name.error());
    }
    const auto present = [&calls](const QString& path)
    {
        return !path.isEmpty() && calls.present(path) != std::optional(false);
    };
    const auto lock = saveDestinationLockPath(target);
    // The record can have been renamed or copied while a save to the other name was running.
    const auto other = QDir(QFileInfo(target).path()).filePath(*name);
    const auto otherLock = other == target ? QString() : saveDestinationLockPath(other);
    const bool locked = present(lock);
    const bool otherLocked = present(otherLock) && !(locked && equivalentLocalFiles(lock, otherLock) == true);
    const auto openOther = [&]
    {
        return otherLocked ? withLock(other, open) : open();
    };
    if (!locked)
    {
        return openOther();
    }
    return withLock(target,
                    [&]() -> Done
                    {
                        const auto again = read(); // The save can have changed it before its lock was free.
                        if (!again)
                        {
                            return std::unexpected(again.error());
                        }
                        return *again == *name ? openOther() : failed(Failure::Busy, "The record of temporary files changed meanwhile.");
                    });
}

/// The entry of a file that was found earlier.
std::expected<LeftoverEntry, LeftoverError> entryOf(const detail::LeftoverRecord& record, const QString& target, const LeftoverFile& found)
{
    const auto entry = std::ranges::find_if(
        record.files, [&](const LeftoverEntry& one) { return one.saveId == found.saveId && pathOf(target, one) == found.path; });
    return entry == record.files.end() ? std::expected<LeftoverEntry, LeftoverError>(changed()) : *entry;
}

/// For `whenNoSaveRuns`.
std::expected<QString, LeftoverError>
readInto(detail::LeftoverRecord& record, ReplacementCalls& calls, const QString& target, const std::atomic_bool* cancelled)
{
    auto found = detail::readLeftoverRecord(calls, target, cancelled);
    if (!found)
    {
        return recordError(found.error());
    }
    record = *std::move(found);
    return record.target;
}

struct OpenedLeftover
{
    LeftoverEntry entry;
    QString path;
    std::unique_ptr<QFile> file; ///< Nothing if there is no such file any more.
};

/// Opens a file that was found earlier. If there is one, it is still MoTrack's own, and unchanged as far as `Look` shows.
std::expected<OpenedLeftover, LeftoverError>
openAgain(ReplacementCalls& calls, const QString& target, const LeftoverFile& found, OwnAccess access, const std::atomic_bool* cancelled)
{
    OpenedLeftover result;
    detail::LeftoverRecord record;
    const auto locked = whenNoSaveRuns(
        calls,
        target,
        [&] { return readInto(record, calls, target, cancelled); },
        [&]() -> Done
        {
            const auto entry = entryOf(record, target, found);
            if (!entry)
            {
                return std::unexpected(entry.error());
            }
            result.entry = *entry;
            result.path = pathOf(target, *entry);
            auto file = openPatiently(calls, result.path, access);
            if (file)
            {
                result.file = std::move(*file);
                return {};
            }
            const auto& error = file.error();
            if (error.result == CallResult::Missing && calls.present(result.path) == std::optional(false))
            {
                return {};
            }
            return error.result == CallResult::Blocked ? failed(Failure::InUse, "The temporary file is in use.", error.cause)
                                                       : failed(Failure::Uncertain, "The temporary file cannot be checked.", error.cause);
        });
    if (!locked)
    {
        return std::unexpected(locked.error());
    }
    if (result.file && !Look(*result.file).isOf(found))
    {
        return changed();
    }
    if (result.file && !isOwn(*result.file, result.entry.saveId, cancelled))
    {
        return isCancelled(cancelled) ? failed(Failure::Cancelled, "Canceled.")
                                      : failed(Failure::Uncertain, "Nobody can say whether the temporary file is one of MoTrack.");
    }
    return result;
}

} // namespace

Leftovers detail::findLeftovers(ReplacementCalls& calls, const QString& target, const std::atomic_bool* cancelled)
{
    Leftovers result;
    const auto physical = physicalTarget(target);
    if (physical.isEmpty())
    {
        return result;
    }
    result.record = leftoverRecordPath(physical);
    if (calls.present(result.record) == std::optional(false))
    {
        return result;
    }
    LeftoverRecord record;
    const auto& entries = record.files;
    std::vector<std::pair<State, std::unique_ptr<QFile>>> opened;
    const auto read = [&]
    {
        return readInto(record, calls, physical, cancelled);
    };
    const auto done = whenNoSaveRuns(calls,
                                     physical,
                                     read,
                                     [&]() -> Done
                                     {
                                         for (const auto& entry : entries)
                                         {
                                             opened.push_back(openUnused(calls, pathOf(physical, entry)));
                                         }
                                         return {};
                                     });
    auto problem = done ? std::optional<LeftoverError>() : std::optional(done.error());
    if (problem && problem->failure != Failure::Record)
    {
        // A save could be writing any of them.
        const auto state = problem->failure == Failure::Busy ? State::InUse : State::Uncertain;
        const auto again = read();
        problem = again ? std::nullopt : std::optional(again.error());
        for (const auto& entry : entries)
        {
            opened.emplace_back(calls.present(pathOf(physical, entry)) == std::optional(false) ? State::Gone : state, nullptr);
        }
    }
    if (problem)
    {
        result.busy = problem->failure == Failure::Busy;
        result.unusable = problem->record;
        result.problem = result.busy ? std::string() : problem->message;
        return result;
    }
    for (std::size_t i = 0; i < entries.size(); ++i)
    {
        const auto& entry = entries[i];
        LeftoverFile file{.path = pathOf(physical, entry), .saveId = entry.saveId, .state = opened[i].first, .modified = {}, .stamp = {}};
        result.files.push_back(opened[i].second ? examine(*opened[i].second, entry, std::move(file), cancelled) : std::move(file));
        opened[i].second.reset();
    }
    return result;
}

std::expected<void, LeftoverError>
detail::keepLeftover(ReplacementCalls& calls, const QString& target, const LeftoverFile& found, const std::atomic_bool* cancelled)
{
    const auto physical = physicalTarget(target);
    const auto opened = openAgain(calls, physical, found, OwnAccess::Read, cancelled);
    if (!opened)
    {
        return std::unexpected(opened.error());
    }
    if (!opened->file)
    {
        return changed();
    }
    const Look look(*opened->file);
    const auto digest = fileDigest(*opened->file, cancelled);
    if (digest.isEmpty())
    {
        return isCancelled(cancelled) ? failed(Failure::Cancelled, "Canceled.")
                                      : failed(Failure::Failed, "The temporary file cannot be read.", opened->file->errorString());
    }
    if (Look(*opened->file) != look || !look.isOf(found))
    {
        return changed();
    }
    return withLock(physical,
                    [&]() -> Done
                    {
                        bool there = false;
                        const auto written = changeLeftoverRecord(
                            calls,
                            physical,
                            [&](LeftoverEntries& entries)
                            {
                                const auto entry = std::ranges::find(entries, opened->entry);
                                there = entry != entries.end();
                                if (there)
                                {
                                    entry->kept = {.size = look.size, .sha256 = digest, .modified = recordedTime(look)};
                                }
                            },
                            cancelled);
                        return !written ? recordError(written.error()) : there ? Done() : changed();
                    });
}

std::expected<void, LeftoverError>
detail::deleteLeftover(ReplacementCalls& calls, const QString& target, const LeftoverFile& found, const std::atomic_bool* cancelled)
{
    const auto physical = physicalTarget(target);
    auto opened = openAgain(calls, physical, found, OwnAccess::Alone, cancelled);
    if (!opened)
    {
        return std::unexpected(opened.error());
    }
    auto& [entry, path, file] = *opened;
    if (!file && found.state != State::Gone)
    {
        return changed();
    }
    // This can take long, so it is done without the target's lock. Meanwhile, no other MoTrack can open the file.
    if (file)
    {
        const bool kept = found.state == State::Kept && isStillKept(*file, Look(*file), entry, cancelled);
        const auto state = kept ? State::Kept : assess(*file, entry.saveId, cancelled);
        if (isCancelled(cancelled))
        {
            return failed(Failure::Cancelled, "Canceled.");
        }
        if (state == State::Uncertain)
        {
            return failed(Failure::Uncertain, "Nobody can say whether the temporary file is one of MoTrack.");
        }
        if (state != found.state)
        {
            return changed();
        }
    }
    return withLock(physical,
                    [&]() -> Done
                    {
                        LeftoverRecord record;
                        if (const auto read = readInto(record, calls, physical, cancelled); !read)
                        {
                            return std::unexpected(read.error());
                        }
                        if (const auto now = entryOf(record, physical, found); !now)
                        {
                            return std::unexpected(now.error());
                        }
                        if (file)
                        {
                            if (!Look(*file).isOf(found))
                            {
                                return changed();
                            }
                            const auto removed = calls.remove(*file, path);
                            file.reset();
                            if (!removed.done())
                            {
                                return failed(Failure::Failed, "The temporary file could not be deleted.", removed.cause);
                            }
                        }
                        if (calls.present(path) != std::optional(false))
                        {
                            return failed(Failure::Failed, "Something has the name of the temporary file again. Its entry stays.");
                        }
                        const auto forgotten = forgetLeftover(calls, physical, entry.name);
                        return forgotten ? Done()
                                         : failed(Failure::Failed,
                                                  "The temporary file is gone, but its entry stays for now. " + forgotten.error().message,
                                                  forgotten.error().answer.cause);
                    });
}

std::expected<std::shared_ptr<const HeldLeftover>, LeftoverError>
detail::holdLeftover(ReplacementCalls& calls, const QString& target, const LeftoverFile& found)
{
    if (found.state != State::Complete)
    {
        return failed(Failure::Uncertain, "The temporary file is not known to be a whole project.");
    }
    auto opened = openAgain(calls, physicalTarget(target), found, OwnAccess::Share, nullptr);
    if (!opened)
    {
        return std::unexpected(opened.error());
    }
    if (!opened->file)
    {
        return changed();
    }
    return std::make_shared<const HeldLeftover>(opened->path, std::move(opened->file));
}

HeldLeftover::HeldLeftover(QString path, std::unique_ptr<QFile> file) : m_Path(std::move(path)), m_File(std::move(file))
{}

HeldLeftover::~HeldLeftover() = default;

Leftovers findLeftovers(const QString& target, const std::atomic_bool* cancelled)
{
    return detail::findLeftovers(detail::systemReplacementCalls(), target, cancelled);
}

std::expected<void, LeftoverError> keepLeftover(const QString& target, const LeftoverFile& found, const std::atomic_bool* cancelled)
{
    return detail::keepLeftover(detail::systemReplacementCalls(), target, found, cancelled);
}

std::expected<void, LeftoverError> deleteLeftover(const QString& target, const LeftoverFile& found, const std::atomic_bool* cancelled)
{
    return detail::deleteLeftover(detail::systemReplacementCalls(), target, found, cancelled);
}

std::expected<std::shared_ptr<const HeldLeftover>, LeftoverError> holdLeftover(const QString& target, const LeftoverFile& found)
{
    return detail::holdLeftover(detail::systemReplacementCalls(), target, found);
}

} // namespace motrack
