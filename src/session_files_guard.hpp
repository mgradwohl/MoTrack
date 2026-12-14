#pragma once

#include "native_replacement.hpp"
#include "protected_originals.hpp"
#include "session_files.hpp"

#include <QFileInfo>
#include <QString>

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
    SessionFilesGuard(std::shared_ptr<SessionFiles> files, QString path, bool alsoSaveTargets)
        : m_Files(std::move(files)), m_Path(std::move(path)), m_AlsoSaveTargets(alsoSaveTargets)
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
        const auto file = m_Files->check(m_Path, cancelled);
        if (mayReplace(file) || cancelled->load())
        {
            return std::nullopt;
        }
        NativeSaveReport report;
        report.path = place;
        report.outcome = NativeSaveOutcome::Refused;
        report.refusal = NativeSaveRefusal::SessionFile;
        report.problem = {.step = NativeSaveStep::Target,
                          .message = file == SessionFile::PossiblyOriginal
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
        return mayReplace(m_Files->check(target)) ? std::optional(std::move(replacing)) : std::nullopt;
    }

  private:
    [[nodiscard]] bool mayReplace(SessionFile file) const
    {
        return file == SessionFile::None || (!m_AlsoSaveTargets && file == SessionFile::SaveTarget);
    }

    std::shared_ptr<SessionFiles> m_Files;
    QString m_Path;
    bool m_AlsoSaveTargets; ///< Whether a file that a project only saves to is refused too.
};

} // namespace motrack::detail
