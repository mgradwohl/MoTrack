#include "capture_folder.hpp"

#include "local_media_path.hpp"
#include "native_replacement_calls.hpp"

#include <QDir>
#include <QFile>

#include <algorithm>
#include <array>
#include <utility>
#include <variant>

namespace motrack
{
namespace
{

using detail::CallAnswer;
using detail::CallResult;
using detail::IfExists;
using detail::OwnAccess;

constexpr auto CLIP = "capture.mov";
constexpr auto STATE = "state.json";
constexpr auto NEW_STATE = "state.json.new"; // Never read.
constexpr auto RESERVE = "reserve";          // Only space. Its content means nothing.

QString markOf(const std::optional<LocalFileStamp>& stamp)
{
    if (!stamp)
        return {};
    // Without the number of the drive, which can be another one after the computer starts again. The clip is always on the same one.
    const auto file = stamp->identity.section(QLatin1Char(':'), -1);
    return QStringLiteral("%1 %2 %3.%4").arg(file).arg(stamp->size).arg(stamp->modified[0]).arg(stamp->modified[1]);
}

} // namespace

CaptureFolder::CaptureFolder(LockedRecording recording) : CaptureFolder(std::move(recording), detail::systemReplacementCalls())
{}

CaptureFolder::CaptureFolder(LockedRecording recording, detail::ReplacementCalls& calls)
    : m_Recording(std::move(recording)), m_Calls(&calls)
{}

QString CaptureFolder::pathOf(const char* name) const
{
    return m_Recording.folder().path() + '/' + QLatin1StringView(name);
}

QString CaptureFolder::clipPath() const
{
    return pathOf(CLIP);
}

bool CaptureFolder::hasClip(const QString& folder)
{
    const QFileInfo clip(QDir(folder).filePath(CLIP));
    return !clip.isSymLink() && !clip.isJunction() && clip.isFile() && clip.size() > 0;
}

QString CaptureFolder::clipMark() const
{
    const auto clip = m_Calls->openOwn(clipPath(), OwnAccess::Read);
    return clip ? markOf(localFileStamp(**clip)) : QString();
}

std::expected<RecordingState, StateProblem> CaptureFolder::readState() const
{
    const auto file = m_Calls->openOwn(pathOf(STATE), OwnAccess::Read);
    if (!file)
        return std::unexpected(file.error().result == CallResult::Missing ? StateProblem::Missing : StateProblem::Unreadable);
    const auto bytes = (*file)->read(MAX_RECORDING_STATE + 1);
    if ((*file)->error() != QFileDevice::NoError)
        return std::unexpected(StateProblem::Unreadable);
    auto state = readRecordingState(bytes);
    if (const auto* problem = std::get_if<NoRecordingState>(&state))
        return std::unexpected(*problem == NoRecordingState::Unknown ? StateProblem::Unknown : StateProblem::Damaged);
    return std::get<RecordingState>(std::move(state));
}

bool CaptureFolder::writeState(const RecordingState& state)
{
    const auto temporary = pathOf(NEW_STATE);
    const auto target = pathOf(STATE);
    if (!m_Recording.stillOurs() || !deleteFile(temporary)) // An earlier attempt can have left one.
        return false;
    auto file = m_Calls->create(temporary, {.deletedOnClose = false, .privately = true});
    if (!file)
        return false;
    const auto bytes = writeRecordingState(state);
    if ((*file)->write(bytes) != bytes.size() || !(*file)->flush() || !m_Calls->sync(**file).done() || !m_Recording.stillOurs())
        return false;
    auto renamed = m_Calls->rename(**file, temporary, target, IfExists::Replace);
    file->reset();
    if (renamed.result == CallResult::NotSupported && m_Calls->hasOlderWays())
        renamed = m_Calls->renameByName(temporary, target, IfExists::Replace);
    if (!renamed.done())
        return false;
    const auto folder = m_Calls->syncFolder(m_Recording.folder().path()).result;
    return folder == CallResult::Done || folder == CallResult::NotSupported;
}

bool CaptureFolder::forgetState()
{
    if (!deleteFile(pathOf(STATE)))
        return false;
    const auto folder = m_Calls->syncFolder(m_Recording.folder().path()).result;
    return folder == CallResult::Done || folder == CallResult::NotSupported;
}

CaptureFolder::Reserve CaptureFolder::makeReserve(qint64 bytes)
{
    if (!m_Recording.stillOurs())
        return Reserve::NotPossible;
    CallAnswer problem;
    {
        auto file = m_Calls->create(pathOf(RESERVE), {.deletedOnClose = false, .privately = true});
        problem = file ? m_Calls->allocate(**file, bytes) : file.error();
    }
    if (problem.done())
        return Reserve::Made;
    static_cast<void>(deleteFile(pathOf(RESERVE)));
    return detail::isFullDrive(problem.error) ? Reserve::Full : Reserve::NotPossible;
}

bool CaptureFolder::releaseReserve()
{
    return m_Calls->present(pathOf(RESERVE)) == std::optional(true) && deleteFile(pathOf(RESERVE));
}

bool CaptureFolder::syncClip()
{
    QFile file(clipPath()); // Windows only does it for a file that is open for writing.
    return file.open(QIODevice::ReadWrite | QIODevice::ExistingOnly | QIODevice::Unbuffered) && m_Calls->sync(file).done();
}

bool CaptureFolder::deleteFile(const QString& path, const std::optional<QString>& expected)
{
    if (!m_Recording.stillOurs())
        return false;
    auto file = m_Calls->openOwn(path, OwnAccess::Alone);
    if (!file)
        return file.error().result == CallResult::Missing && m_Calls->present(path) == std::optional(false);
    if (expected && localFileIdentity(**file) != expected)
        return false;
    const auto removed = m_Calls->remove(**file, path);
    file->reset(); // On Windows, it is only gone now.
    return removed.done() && m_Calls->present(path) == std::optional(false);
}

bool CaptureFolder::hasForeignFiles() const
{
    const auto entries = QDir(m_Recording.folder().path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    constexpr std::array OWN{QLatin1StringView(CLIP), QLatin1StringView(STATE), QLatin1StringView(NEW_STATE), QLatin1StringView(RESERVE)};
    return std::ranges::any_of(entries, [&OWN](const QString& entry) { return !std::ranges::contains(OWN, entry); });
}

bool CaptureFolder::mayRemove(const RecordingState& reason)
{
    const auto before = readState();
    if (!before && before.error() == StateProblem::Unknown)
        return false;
    switch (reason.phase)
    {
    case RecordingPhase::Saved:
    case RecordingPhase::Discarded:
        releaseReserve();                      // The state needs some space too.
        static_cast<void>(writeState(reason)); // For the next start, if this one ends now. It was already decided.
        return true;
    case RecordingPhase::Removing:
        if (before && before->phase == RecordingPhase::Removing && before->clip == reason.clip)
            return true;
        return m_Recording.isFolderLocked() && !m_Recording.wasRepaired() && !hasForeignFiles() && writeState(reason);
    default:
        return false;
    }
}

RemovalResult CaptureFolder::remove(RecordingState reason, const std::optional<QString>& clip)
{
    auto expected = clip;
    if (const auto now = m_Calls->openOwn(clipPath(), OwnAccess::Read))
    {
        const auto identity = localFileIdentity(**now);
        const auto mark = markOf(localFileStamp(**now)); // Of the same file, also if the name leads to another one by now.
        // Before anything is written: the next start believes the state.
        if ((clip && identity != clip) || (!reason.clip.isEmpty() && reason.clip != mark))
            return RemovalResult::Kept;
        reason.clip = mark;
        expected = identity;
    }
    else if (now.error().result != CallResult::Missing)
        return RemovalResult::Kept;
    if (!mayRemove(reason) || !deleteFile(clipPath(), expected))
        return RemovalResult::Kept;
    // The state goes last, so that the next start goes on if this one ends in between.
    if (!deleteFile(pathOf(RESERVE)) || !deleteFile(pathOf(NEW_STATE)) || hasForeignFiles() || !deleteFile(pathOf(STATE)))
        return RemovalResult::FilesLeft;
    return m_Recording.removeEmptyFolder() ? RemovalResult::Removed : RemovalResult::FilesLeft;
}

} // namespace motrack
