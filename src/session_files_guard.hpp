#pragma once

#include "native_replacement.hpp"
#include "protected_originals.hpp"
#include "session_files.hpp"

#include <QFileInfo>
#include <QString>
#include <QUuid>

#include <atomic>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <utility>

namespace motrack::detail
{

/// Keeps a save away from the files of this session: before any work, and again directly before the replacement.
class SessionFilesGuard
{
  public:
    struct Refuses
    {
        bool originals = false;   ///< A file that a project was, or could have been, opened from.
        bool saveTargets = false; ///< A file that any project saves to, or did.
        /// For a save of this source: a file that another project saves to now, or that is just being opened (#545).
        std::optional<QUuid> otherThan = {};
        const SaveClaim* claim = nullptr; ///< The one of that save. It was taken already.
    };
    SessionFilesGuard(std::shared_ptr<SessionFiles> files, QString path, const Refuses& refuses)
        : m_Files(std::move(files)), m_Path(std::move(path)), m_Refuses(refuses)
    {}

    /// Nothing if the save may go on.
    std::optional<NativeSaveReport> look(const std::atomic_bool* cancelled)
    {
        const auto place = detail::filePlace(m_Path);
        // Without its folder, nobody can say which file this would be. `saveNativeFile` refuses it with the right reason.
        if (place.isEmpty() || !QFileInfo(QFileInfo(place).path()).isDir())
        {
            return std::nullopt;
        }
        if (mayReplace(m_Path, cancelled) || cancelled->load())
        {
            return std::nullopt;
        }
        NativeSaveReport report;
        report.path = place;
        report.outcome = NativeSaveOutcome::Refused;
        report.refusal = NativeSaveRefusal::SessionFile;
        report.user = m_User;
        report.problem = {.step = NativeSaveStep::Target,
                          .message = m_User && !m_User->source ? "This file is just being opened."
                                     : m_User                  ? "Another open project uses this file for its saved work."
                                     : m_Found == SessionFile::PossiblyOriginal
                                         ? "This file could be one that a project of this window was opened from."
                                         : "A project of this window was opened from this file or saves to it.",
                          .cause = {}};
        return report;
    }
    /// As NativeSaveOptions::mayReplace.
    std::optional<std::shared_lock<std::shared_mutex>> lookAgain(const QString& target)
    {
        auto replacing = m_Files->replacing(); // From here on, nobody begins to open the file.
        // Always, also if nothing was opened since `look`: if the original was moved or deleted, a file that was only a copy
        // of it can be the last one now.
        return mayReplace(target, nullptr) ? std::optional(std::move(replacing)) : std::nullopt;
    }
    /// The other project that the last look has found.
    [[nodiscard]] const std::optional<FileUser>& user() const noexcept
    {
        return m_User;
    }

  private:
    [[nodiscard]] bool mayReplace(const QString& path, const std::atomic_bool* cancelled)
    {
        m_User = m_Refuses.otherThan ? m_Files->otherUser(path, *m_Refuses.otherThan, m_Refuses.claim) : std::nullopt;
        m_Found = !m_User && m_Refuses.originals ? m_Files->check(path, cancelled) : SessionFile::None;
        return !m_User && (m_Found == SessionFile::None || (!m_Refuses.saveTargets && m_Found == SessionFile::SaveTarget));
    }

    std::shared_ptr<SessionFiles> m_Files;
    QString m_Path;
    Refuses m_Refuses;
    std::optional<FileUser> m_User;
    SessionFile m_Found = SessionFile::None;
};

} // namespace motrack::detail
