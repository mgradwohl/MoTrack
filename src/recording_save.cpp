#include "recording_save.hpp"

#include "filesystem_path.hpp"
#include "local_media_path.hpp"
#include "native_replacement_calls.hpp"

#include <QDir>
#include <QFileInfo>
#include <QUuid>

#include <algorithm>
#include <array>
#include <filesystem>
#include <system_error>
#include <utility>

#ifndef Q_OS_WIN
#include <sys/stat.h>
#endif

namespace motrack
{
namespace
{

using detail::CallAnswer;
using detail::CallResult;
using detail::IfExists;
using detail::OwnAccess;

constexpr qint64 CHUNK = qint64{1} << 20;

bool isStored(CallResult folderSync)
{
    // Not every system or drive can do this for a folder, and the user may not be allowed to open it.
    return folderSync == CallResult::Done || folderSync == CallResult::NotSupported || folderSync == CallResult::NotAllowed;
}

bool sameFile(const QFile& first, const QFile& second)
{
    const auto identity = localFileIdentity(first);
    return identity && localFileIdentity(second) == identity;
}

} // namespace

namespace detail
{

bool sameContents(QFile& first, QFile& second, const CompareProgress& progress)
{
    if (first.size() != second.size() || !first.seek(0) || !second.seek(0))
        return false;
    for (auto left = first.size(); left > 0;)
    {
        const auto length = std::min(left, CHUNK);
        const auto bytes = first.read(length);
        if (bytes.size() != length || second.read(length) != bytes)
            return false;
        left -= length;
        if (progress && !progress(first.size() - left))
            return false;
    }
    return true;
}

int nameCount([[maybe_unused]] ReplacementCalls& calls, QFile& file)
{
#ifdef Q_OS_WIN
    return calls.links(file).value_or(0);
#else
    struct stat status{};
    return ::fstat(file.handle(), &status) == 0 ? static_cast<int>(status.st_nlink) : 0;
#endif
}

} // namespace detail

RecordingSave::RecordingSave(CaptureFolder& folder, RecordingState known, QStringList captureRoots)
    : RecordingSave(folder, std::move(known), std::move(captureRoots), detail::systemReplacementCalls())
{}

RecordingSave::RecordingSave(CaptureFolder& folder, RecordingState known, QStringList captureRoots, detail::ReplacementCalls& calls)
    : m_Folder(&folder), m_Known(std::move(known)), m_Roots(std::move(captureRoots)), m_Calls(&calls)
{}

CapturePlace capturePlaceOf(const QString& target, const QStringList& captureRoots)
{
    constexpr std::array NAMES{
        QLatin1StringView("motrack-recording-"), QLatin1StringView("motrack-recordings-"), QLatin1StringView("motrack-capture-")};
    auto folder = QFileInfo(QFileInfo(target).absolutePath()).canonicalFilePath();
    if (folder.isEmpty())
        return CapturePlace::Unknown;
    while (true)
    {
        const QFileInfo info(folder);
        if (std::ranges::any_of(NAMES, [&](auto name) { return info.fileName().startsWith(name, Qt::CaseInsensitive); }))
            return CapturePlace::Inside;
        for (const auto& root : captureRoots)
        {
            // Compared as files: another drive letter or a network path can lead to the same folder.
            const auto same = equivalentLocalFiles(folder, root);
            if (!same)
                return CapturePlace::Unknown;
            if (*same)
                return CapturePlace::Inside;
        }
        if (info.isRoot() || info.absolutePath() == folder)
            return CapturePlace::Outside;
        folder = info.absolutePath();
    }
}

std::optional<bool> RecordingSave::clipIsThere() const
{
    return m_Calls->present(m_Folder->clipPath());
}

void RecordingSave::close()
{
    m_Saved.reset();
    m_Part.reset();
    m_PartStamp.reset();
    m_IsCopy = false;
    m_Clip.reset();
}

RecordingSaveReport RecordingSave::notPlaced(RecordingSaveReport report)
{
    close();
    report.hasClip = clipIsThere() == std::optional(true);
    // Without the clip, "saving" stays: it is the only thing that says where the recording could be.
    if (report.hasClip && !m_Folder->writeState(m_Known) && m_Known.phase == RecordingPhase::Kept)
        static_cast<void>(m_Folder->forgetState()); // "Saving" could let a later start delete it without a question.
    return report;
}

RecordingSaveReport RecordingSave::saveAs(const QString& target, bool replace, Way way)
{
    close();
    m_Target = QFileInfo(target).absoluteFilePath();
    m_Synced = false;
    const auto refused = [this](RecordingSaveResult result, const QString& cause = {})
    {
        return RecordingSaveReport{.result = result, .hasClip = clipIsThere() == std::optional(true), .cause = cause};
    };
    if (const auto where = capturePlaceOf(m_Target, m_Roots); where != CapturePlace::Outside)
        return refused(where == CapturePlace::Inside ? RecordingSaveResult::InCaptureFolder : RecordingSaveResult::CannotCheck);
    if (!replace && m_Calls->present(m_Target) != std::optional(false))
        return refused(RecordingSaveResult::TargetExists);
    if (!m_Folder->recording().stillOurs())
        return refused(RecordingSaveResult::Failed);
    // Before it is opened without sharing writing. The placing itself changes only names.
    m_Synced = m_Folder->syncClip();
    auto clip = m_Calls->openOwn(m_Folder->clipPath(), OwnAccess::Read);
    if (!clip)
        return refused(RecordingSaveResult::Failed, clip.error().cause);
    m_Clip = std::move(*clip);

    const QFileInfo info(m_Target);
    const auto part = QStringLiteral(".%1.%2.part").arg(info.fileName(), QUuid::createUuid().toString(QUuid::WithoutBraces));
    m_PartPath = info.absoluteDir().filePath(part);
    auto saving = m_Known;
    saving.phase = RecordingPhase::Saving;
    saving.target = m_Target;
    saving.part = part;
    static_cast<void>(m_Folder->writeState(saving)); // The save goes on without it.

    if (auto problem = way == Way::Copy ? placeCopy(replace) : place(replace))
        return notPlaced(std::move(*problem));
    if (!check())
        return notPlaced({.result = RecordingSaveResult::NotConfirmed});
    const bool hasClip = clipIsThere() != std::optional(false);
    if (!m_Synced)
    {
        if (!hasClip)
        {
            close();
            return {.result = RecordingSaveResult::SavedNoCopy, .hasClip = false};
        }
        m_Known.phase = RecordingPhase::Kept;
        m_Known.target = m_Target;
        if (!m_Folder->writeState(m_Known))
            static_cast<void>(m_Folder->forgetState());
        close();
        return {.result = RecordingSaveResult::SavedAndKept, .hasClip = true};
    }
    const auto identity = localFileIdentity(*m_Clip);
    // Until the clip is gone, Windows lets nobody change or delete a separate copy.
    const auto held = m_IsCopy ? std::move(m_Saved) : nullptr;
    close(); // Otherwise, Windows does not delete the name in the recording folder.
    saving.phase = RecordingPhase::Saved;
    const auto removed = identity ? m_Folder->remove(saving, identity) : RemovalResult::Kept;
    return {.result = RecordingSaveResult::Saved, .hasClip = removed == RemovalResult::Kept && hasClip};
}

std::optional<RecordingSaveReport> RecordingSave::place(bool replace)
{
    if (!replace)
    {
        std::error_code error;
        std::filesystem::create_hard_link(toFilesystemPath(m_Folder->clipPath()), toFilesystemPath(m_Target), error);
        if (!error)
        {
            m_Synced = isStored(m_Calls->syncFolder(QFileInfo(m_Target).absolutePath()).result) && m_Synced;
            return std::nullopt;
        }
        if (error == std::errc::file_exists)
            return RecordingSaveReport{.result = RecordingSaveResult::TargetExists};
        return placeCopy(false);
    }
    CallAnswer placed;
    try
    {
        const ReplacementPermit permit(m_Target);
        // Never std::filesystem::rename: on Windows, it would copy the recording to another drive by itself, under its final name,
        // and delete it here before anything was checked.
        placed = m_Calls->hasOlderWays() ? m_Calls->renameByName(m_Folder->clipPath(), m_Target, IfExists::Replace)
                                         : m_Calls->rename(*m_Clip, m_Folder->clipPath(), m_Target, IfExists::Replace);
    }
    catch (const ProtectedDestinationError& problem)
    {
        return RecordingSaveReport{.result = RecordingSaveResult::Protected, .check = problem.reason()};
    }
    catch (const ProjectError&) // The check could not tell, so nothing is replaced.
    {
        return RecordingSaveReport{.result = RecordingSaveResult::Protected, .check = DestinationCheck::Unknown};
    }
    // An error does not say that nothing happened, for example on a network drive.
    if (!placed.done() && clipIsThere() != std::optional(false))
        return placeCopy(true);
    const bool names = isStored(m_Calls->syncFolder(QFileInfo(m_Target).absolutePath()).result) &&
                       isStored(m_Calls->syncFolder(m_Folder->recording().folder().path()).result);
    m_Synced = names && m_Synced;
    return std::nullopt;
}

std::optional<RecordingSaveReport> RecordingSave::placeCopy(bool replace)
{
    const auto failed = [this](const QString& cause)
    {
        if (m_Part)
            static_cast<void>(m_Calls->remove(*m_Part, m_PartPath));
        m_Part.reset();
        return RecordingSaveReport{.result = RecordingSaveResult::Failed, .cause = cause};
    };
    auto part = m_Calls->create(m_PartPath, {});
    if (!part)
        return failed(part.error().cause);
    m_Part = std::move(*part);
    for (auto left = m_Clip->size(); left > 0;)
    {
        const auto bytes = m_Clip->read(std::min(left, CHUNK));
        if (bytes.isEmpty())
            return failed(m_Clip->errorString());
        if (m_Part->write(bytes) != bytes.size())
            return failed(m_Part->errorString());
        left -= bytes.size();
    }
    const auto synced = m_Calls->sync(*m_Part);
    if (!synced.done() && synced.result != CallResult::NotSupported)
        return failed(synced.cause);

    const auto exists = replace ? IfExists::Replace : IfExists::Refuse;
    const auto rename = [&]
    {
        auto answer = m_Calls->rename(*m_Part, m_PartPath, m_Target, exists);
        if (answer.result == CallResult::NotSupported && m_Calls->hasOlderWays())
        {
            answer = m_Calls->plainRename(*m_Part, m_PartPath, m_Target, exists);
            if (answer.result == CallResult::NotSupported)
            {
                m_Part.reset();
                answer = m_Calls->renameByName(m_PartPath, m_Target, exists);
            }
        }
        // Some drives on Linux and macOS cannot refuse in the same step. Then a small gap stays after this check.
        else if (answer.result == CallResult::NotSupported && !replace && m_Calls->present(m_Target) == std::optional(false))
            answer = m_Calls->rename(*m_Part, m_PartPath, m_Target, IfExists::Replace);
        return answer;
    };
    CallAnswer placed;
    if (replace)
    {
        try
        {
            const ReplacementPermit permit(m_Target);
            placed = rename();
        }
        catch (const ProtectedDestinationError& problem)
        {
            auto report = failed({});
            report.result = RecordingSaveResult::Protected;
            report.check = problem.reason();
            return report;
        }
        catch (const ProjectError&)
        {
            auto report = failed({});
            report.result = RecordingSaveResult::Protected;
            report.check = DestinationCheck::Unknown;
            return report;
        }
    }
    else
        placed = rename();
    if (!placed.done() && m_Calls->present(m_PartPath) != std::optional(false))
    {
        auto report = failed(placed.cause);
        if (!m_Part)
            static_cast<void>(m_Calls->removeByName(m_PartPath));
        if (placed.result == CallResult::Exists)
            report.result = RecordingSaveResult::TargetExists;
        return report;
    }
    if (m_Part)
        m_PartStamp = localFileStamp(*m_Part); // After the rename: some drives give it another identity.
#ifdef Q_OS_WIN
    m_Part.reset(); // It was not shared, so nobody else could open the saved file.
#endif
    m_Synced = synced.done() && isStored(m_Calls->syncFolder(QFileInfo(m_Target).absolutePath()).result);
    return std::nullopt;
}

bool RecordingSave::isTheWrittenCopy(const QString& clipPath) const
{
    if (m_Saved->size() != m_Clip->size())
        return false;
    if (m_PartStamp && localFileStamp(*m_Saved) == m_PartStamp)
        return true;
    // Somebody changed it, or the drive gives a file another number or time after a rename. Then only its content can show it, if
    // it is certainly not the same file as the clip.
    return equivalentLocalFiles(m_Target, clipPath) == std::optional(false) && detail::sameContents(*m_Saved, *m_Clip);
}

bool RecordingSave::check()
{
    const auto openTarget = [this](OwnAccess access)
    {
        auto file = m_Calls->openOwn(m_Target, access);
        for (int attempt = 0; attempt < 20 && !file && file.error().result == CallResult::Blocked; ++attempt)
        {
            m_Calls->pause(50); // For example a virus scanner.
            file = m_Calls->openOwn(m_Target, access);
        }
        return file;
    };
    auto saved = openTarget(OwnAccess::Read);
    if (!saved || capturePlaceOf(m_Target, m_Roots) != CapturePlace::Outside)
        return false;
    m_Saved = std::move(*saved);
    const auto there = clipIsThere();
    if (!there)
        return false;
    if (!*there) // It was moved.
        return sameFile(*m_Saved, *m_Clip);
    const auto clipPath = m_Folder->clipPath();
    const auto clip = m_Calls->openOwn(clipPath, OwnAccess::Read);
    if (!clip || !sameFile(**clip, *m_Clip))
        return false;
    if (!sameFile(*m_Saved, *m_Clip))
    {
        auto fixed = openTarget(OwnAccess::Fixed);
        if (!fixed || sameFile(**fixed, *m_Clip))
            return false;
        m_Saved = std::move(*fixed);
        m_IsCopy = true;
        return isTheWrittenCopy(clipPath);
    }
    // One file. It must have a second name, or else nothing was moved, and deleting the clip would delete the recording.
    return detail::nameCount(*m_Calls, *m_Saved) >= 2;
}

RemovalResult RecordingSave::deleteCopy(const Progress& progress)
{
    if (m_Known.phase != RecordingPhase::Kept || m_Target.isEmpty() || capturePlaceOf(m_Target, m_Roots) != CapturePlace::Outside)
        return RemovalResult::Kept;
    const auto clipPath = m_Folder->clipPath();
    // Until the clip is gone, Windows lets nobody change or delete the saved file.
    auto saved = m_Calls->openOwn(m_Target, OwnAccess::Fixed);
    auto clip = m_Calls->openOwn(clipPath, OwnAccess::Read);
    if (!saved || !clip)
        return RemovalResult::Kept;
    const auto savedBefore = localFileStamp(**saved);
    const auto clipBefore = localFileStamp(**clip);
    if (!savedBefore || !clipBefore)
        return RemovalResult::Kept;
    const auto same = equivalentLocalFiles(m_Target, clipPath);
    if (!same)
        return RemovalResult::Kept;
    if (*same ? detail::nameCount(*m_Calls, **saved) < 2 : !detail::sameContents(**saved, **clip, progress))
        return RemovalResult::Kept;
    // Both names still lead to the files that were compared, and nobody changed those meanwhile.
    if (localFileStamp(**saved) != savedBefore || localFileStamp(m_Target) != savedBefore || localFileStamp(clipPath) != clipBefore)
        return RemovalResult::Kept;
    if (const auto now = m_Calls->openOwn(m_Target, OwnAccess::Read); !now || !sameFile(**now, **saved)) // It became a link.
        return RemovalResult::Kept;
    clip->reset(); // Otherwise, Windows does not delete it.
    if (*same)
        saved->reset();
    auto reason = m_Known;
    reason.phase = RecordingPhase::Discarded;
    return m_Folder->remove(reason, clipBefore->identity);
}

} // namespace motrack
