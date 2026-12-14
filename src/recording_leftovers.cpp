#include "recording_leftovers.hpp"

#include "local_media_path.hpp"
#include "native_replacement_calls.hpp"
#include "recording_save.hpp"
#include "video_reader.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QThread>

#include <algorithm>
#include <exception>
#include <expected>
#include <optional>
#include <utility>

namespace motrack
{
namespace
{

using detail::CallResult;
using detail::OwnAccess;

constexpr qint64 CHUNK = qint64{1} << 20;

/// Looks at one recording, whose locks are held.
class Examination
{
  public:
    Examination(std::shared_ptr<CaptureFolder> folder,
                RecordingPlace place,
                const QStringList& roots,
                detail::ReplacementCalls& calls,
                const LeftoverSearch& search,
                const std::atomic_bool& cancelled)
        : m_Folder(std::move(folder)), m_Place(place), m_Roots(&roots), m_Calls(&calls), m_Search(&search), m_Cancelled(&cancelled)
    {}

    /// Nothing if the student has nothing to decide.
    /// `ownerEnded`: this program itself made the folder, and nobody writes to it any more.
    [[nodiscard]] std::optional<RecordingLeftover> run(bool ownerEnded = false)
    {
        const auto read = m_Folder->readState();
        if (!read && (read.error() == StateProblem::Unknown || read.error() == StateProblem::Unreadable))
            return std::nullopt;
        m_HasFinalState = read && read->phase != RecordingPhase::Recording && read->phase != RecordingPhase::Finishing;
        const bool begun = read && (read->phase == RecordingPhase::Recording || read->phase == RecordingPhase::Finishing);
        // Without a lock file, its owner can be about to make one.
        if (!ownerEnded && !m_Folder->recording().hadLockFile() && (!read || begun) &&
            !isUnchangedForADay(m_Folder->recording().folder().path(), m_Search->now))
            return std::nullopt;
        m_State = read.value_or(RecordingState{.phase = RecordingPhase::Finished});
        if (read &&
            (read->phase == RecordingPhase::Removing || read->phase == RecordingPhase::Discarded || read->phase == RecordingPhase::Saved))
        {
            const auto there = clipSize();
            if (!there)
                return std::nullopt;
            auto reason = *read;
            if (*there == 0)
                reason.clip.clear(); // Nothing can be lost, whichever file it is.
            if (*there == 0 || (!reason.clip.isEmpty() && reason.clip == m_Folder->clipMark()))
            {
                static_cast<void>(m_Folder->remove(reason)); // It was decided before.
                return std::nullopt;
            }
            // That was decided for another file. Nobody has decided anything about this one.
            m_State = {.phase = RecordingPhase::Finished};
            m_HasFinalState = false;
        }
        m_Folder->releaseReserve(); // Nobody records here any more.
        const auto size = clipSize();
        if (!size)
            return std::nullopt;
        if (read && read->phase == RecordingPhase::Saving)
        {
            if (*size > 0)
                removePart();
            if (m_Folder->recording().isFolderLocked() && removeIfSaved())
                return std::nullopt;
        }
        if (*size == 0)
            return withoutData(read);
        return withData(read && read->phase == RecordingPhase::Recording);
    }

  private:
    [[nodiscard]] RecordingLeftover offered(LeftoverKind kind) const
    {
        return {.folder = m_Folder, .place = m_Place, .kind = kind, .state = m_State};
    }

    /// After the search, there is no lock file any more. Without this, the recording would then look like one whose owner is about to
    /// make it, and wait for a day.
    void noteFinished()
    {
        if (std::exchange(m_HasFinalState, true))
            return;
        m_State.phase = RecordingPhase::Finished;
        static_cast<void>(m_Folder->writeState(m_State));
    }

    /// 0 if there is none. Nothing if nobody can say it, or if it is no regular file.
    [[nodiscard]] std::optional<qint64> clipSize() const
    {
        const auto clip = m_Calls->openOwn(m_Folder->clipPath(), OwnAccess::Read);
        if (clip)
            return (*clip)->size();
        return clip.error().result == CallResult::Missing ? std::optional<qint64>(0) : std::nullopt;
    }

    [[nodiscard]] std::optional<RecordingLeftover> withoutData(const std::expected<RecordingState, StateProblem>& read)
    {
        // The student has not heard yet that these could not be confirmed.
        const bool uncertain =
            read ? read->phase == RecordingPhase::Saving || read->phase == RecordingPhase::Kept : read.error() == StateProblem::Damaged;
        if (uncertain)
        {
            // Otherwise, it would wait for a day after "Later". Without a target, its details stay unknown.
            if (!read)
                static_cast<void>(m_Folder->writeState({.phase = RecordingPhase::Saving}));
            return offered(LeftoverKind::NotConfirmed);
        }
        static_cast<void>(m_Folder->remove({.phase = RecordingPhase::Removing}));
        return std::nullopt;
    }

    [[nodiscard]] std::optional<RecordingLeftover> withData(bool neverFinished)
    {
        if (!neverFinished)
            noteFinished();
        const auto clip = m_Folder->clipPath();
        const auto before = localFileStamp(clip);
        switch (m_Search->content(clip, *m_Cancelled))
        {
        case ClipContent::Movie:
            noteFinished();
            return offered(LeftoverKind::Movie);
        case ClipContent::Unreadable:
            return std::nullopt;
        case ClipContent::NoMovie:
            if (*m_Cancelled)
                return std::nullopt;
            // Only MoTrack's own note of a program that has ended proves it. Everything else is for the student.
            if (neverFinished && m_Folder->recording().hadLockFile() && before && localFileStamp(clip) == before &&
                m_Folder->remove({.phase = RecordingPhase::Removing}, before->identity) != RemovalResult::Kept)
                return std::nullopt;
            break;
        case ClipContent::Uncertain:
            break;
        }
        noteFinished();
        return offered(LeftoverKind::OnlyData);
    }

    /// False unless the recording is certainly at the target now. What was written down about it proves nothing without its content.
    [[nodiscard]] bool removeIfSaved()
    {
        const auto& target = m_State.target;
        if (target.isEmpty() || QFileInfo(target).isSymLink() || capturePlaceOf(target, *m_Roots) != CapturePlace::Outside)
            return false;
        {
            QFile writable(target); // Windows only syncs a file that is open for writing.
            if (!writable.open(QIODevice::ReadWrite | QIODevice::ExistingOnly | QIODevice::Unbuffered) || !m_Calls->sync(writable).done())
                return false;
        }
        const auto folder = m_Calls->syncFolder(QFileInfo(target).absolutePath()).result;
        if (folder != CallResult::Done && folder != CallResult::NotSupported && folder != CallResult::NotAllowed)
            return false;
        auto saved = m_Calls->openOwn(target, OwnAccess::Fixed);
        if (!saved)
            return false;
        const auto before = localFileStamp(**saved);
        if (!before || !isRecording(**saved) || localFileStamp(**saved) != before)
            return false;
        {
            const auto now = m_Calls->openOwn(target, OwnAccess::Read); // Its name can have become a link.
            if (!now || localFileStamp(**now) != before)
                return false;
        }
        // A separate copy stays open until the clip is gone. So nobody can change or delete it meanwhile on Windows.
        if (equivalentLocalFiles(target, m_Folder->clipPath()) != std::optional(false))
            saved->reset();
        auto reason = m_State;
        reason.phase = RecordingPhase::Saved;
        static_cast<void>(m_Folder->remove(reason));
        return true;
    }

    [[nodiscard]] bool isRecording(QFile& saved) const
    {
        const auto clip = m_Calls->openOwn(m_Folder->clipPath(), OwnAccess::Read);
        if (!clip)
            return false; // Also if it was moved. Nothing is left to compare the saved file with.
        const auto same = equivalentLocalFiles(m_State.target, m_Folder->clipPath());
        if (!same)
            return false;
        return *same ? detail::nameCount(*m_Calls, saved) >= 2
                     : detail::sameContents(saved, **clip, [this](qint64) { return !*m_Cancelled; });
    }

    /// Deletes what an interrupted copy left beside the target, if the clip certainly contains all of it. Its name is random and
    /// was written down before the copy began, so MoTrack made it.
    void removePart() const
    {
        if (m_State.part.isEmpty() || m_State.target.isEmpty())
            return;
        const auto path = QFileInfo(m_State.target).absoluteDir().filePath(m_State.part);
        auto part = m_Calls->openOwn(path, OwnAccess::Alone);
        const auto clip = m_Calls->openOwn(m_Folder->clipPath(), OwnAccess::Read);
        if (!part || !clip || (*part)->size() > (*clip)->size())
            return;
        for (auto left = (*part)->size(); left > 0;)
        {
            const auto bytes = (*part)->read(std::min(left, CHUNK));
            if (bytes.isEmpty() || (*clip)->read(bytes.size()) != bytes || *m_Cancelled)
                return;
            left -= bytes.size();
        }
        if (m_Folder->recording().stillOurs())
            static_cast<void>(m_Calls->remove(**part, path));
    }

    std::shared_ptr<CaptureFolder> m_Folder;
    RecordingPlace m_Place;
    const QStringList* m_Roots;
    detail::ReplacementCalls* m_Calls;
    const LeftoverSearch* m_Search;
    const std::atomic_bool* m_Cancelled;
    RecordingState m_State;
    bool m_HasFinalState = false;
};

} // namespace

ClipContent clipContent(const QString& path, const std::atomic_bool& cancelled)
{
    if (cancelled)
        return ClipContent::Unreadable;
    // The reader opens it itself. The caller compares the file before and after.
    if (!detail::systemReplacementCalls().openOwn(path, OwnAccess::Read))
        return ClipContent::Unreadable;
    try
    {
        VideoReader reader(path);
        return reader.readNext() ? ClipContent::Movie : ClipContent::Uncertain;
    }
    catch (const VideoReadError&)
    {
        return ClipContent::Unreadable;
    }
    catch (const NoMovieError&)
    {
        return ClipContent::NoMovie;
    }
    catch (const std::exception&) // Also too little memory.
    {
        return ClipContent::Uncertain;
    }
}

std::vector<RecordingLeftover> findRecordingLeftovers(const std::vector<RecordingRoot>& roots,
                                                      const std::atomic_bool& cancelled,
                                                      const LeftoverSearch& search,
                                                      UncheckedRecordings* unchecked)
{
    auto& calls = search.calls ? *search.calls : detail::systemReplacementCalls();
    QStringList paths;
    for (const auto& root : roots)
        paths << root.folder.path();
    std::vector<RecordingLeftover> found;
    const auto isUncertain = [](FolderProblem problem)
    {
        return problem == FolderProblem::Failed || problem == FolderProblem::Damaged;
    };
    for (const auto& root : roots)
    {
        for (const auto& name : QDir(root.folder.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name))
        {
            if (cancelled)
                return {};
            if (!isRecordingFolderName(name))
                continue;
            const auto path = root.folder.path() + QLatin1Char('/') + name;
            // Each time: this search writes too, and so can other programs.
            const auto free = search.freeSpace ? search.freeSpace(root.folder.path()) : -1;
            if (free >= 0 && free < SPACE_FOR_LOCKS)
            {
                if (unchecked && CaptureFolder::hasClip(path) && !LockedRecording::isInUse(root, name))
                {
                    unchecked->folders.append(path);
                    unchecked->driveFull = true;
                }
                continue;
            }
            const auto lock = [&]
            {
                auto first = LockedRecording::leftover(root, name, search.now);
                if (first || !isUncertain(first.error()))
                    return first;
                // Another MoTrack can be just making or deleting its lock file.
                QThread::msleep(100);
                return LockedRecording::leftover(root, name, search.now);
            };
            auto locked = lock();
            if (!locked)
            {
                // Another MoTrack has it, or nobody can say it.
                if (unchecked && isUncertain(locked.error()) && CaptureFolder::hasClip(path))
                    unchecked->folders.append(path);
                continue;
            }
            auto folder = std::make_shared<CaptureFolder>(std::move(*locked), calls);
            if (auto leftover = Examination(std::move(folder), root.place, paths, calls, search, cancelled).run())
                found.push_back(std::move(*leftover));
        }
    }
    return cancelled ? std::vector<RecordingLeftover>{} : std::move(found);
}

std::optional<RecordingLeftover> examineFailedRecording(std::shared_ptr<CaptureFolder> folder,
                                                        RecordingPlace place,
                                                        const std::vector<RecordingRoot>& roots,
                                                        const std::atomic_bool& cancelled,
                                                        const LeftoverSearch& search)
{
    auto& calls = search.calls ? *search.calls : detail::systemReplacementCalls();
    QStringList paths;
    for (const auto& root : roots)
        paths << root.folder.path();
    return Examination(std::move(folder), place, paths, calls, search, cancelled).run(true);
}

} // namespace motrack
