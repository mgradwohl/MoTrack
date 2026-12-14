#include "native_set_save.hpp"

#include "native_replacement_calls.hpp"
#include "protected_originals.hpp"
#include "session_files.hpp"
#include "stored_media.hpp"

#include <QFileInfo>
#include <QHash>

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <utility>

namespace motrack
{
namespace
{

/// The stored media of one project file that the save copies.
struct MediaFile
{
    QString path;
    QUuid saveId;
    std::vector<int> saved; ///< For each of them, the index in `NativeSave::media`.
    std::vector<ExpectedMedia> media;
};

/// Nothing could be opened, for the whole file.
NativeSaveProblem cannotOpen(const OpenedStoredMedia& opened)
{
    auto failure = NativeWriteFailure::MediaUnreadable;
    std::string reason = "could not be read.";
    switch (opened.state)
    {
    case StoredMediaState::Changed:
        failure = NativeWriteFailure::MediaChanged;
        reason = "is not the one that was opened any more.";
        break;
    case StoredMediaState::Damaged:
        failure = NativeWriteFailure::MediaDamaged;
        reason = "is damaged. " + opened.refusal;
        break;
    case StoredMediaState::InUse:
        failure = NativeWriteFailure::MediaInUse;
        reason = "is used by another program.";
        break;
    case StoredMediaState::SameVersion:
    case StoredMediaState::NewVersion:
    case StoredMediaState::Unreadable:
        break;
    }
    return {.step = NativeSaveStep::Write,
            .message = "The project file with the stored media " + reason,
            .cause = {},
            .error = 0,
            .writing = failure,
            .media = {}};
}

/// Makes the writer's input from what the session captured.
class SaveInput
{
  public:
    SaveInput(const SetSnapshot& content, const QString& path)
    {
        m_Save.destination = path;
        m_Save.view = content.view;
        m_Save.sources.reserve(content.sources.size());
        for (const auto& source : content.sources)
        {
            add(source);
        }
    }

    /// Opens the stored media, each project file once. Throws ProjectError only when cancelled.
    std::optional<NativeSaveProblem> openMedia(const std::atomic_bool* cancelled)
    {
        for (const auto& file : m_Files)
        {
            auto opened = openStoredMedia(file.path, file.saveId, file.media, cancelled);
            // Another version of the file is as good if it still has the same media. A single damaged or unreadable one
            // says so when the writer needs its bytes.
            if (opened.media.size() != file.media.size())
            {
                m_Damage = opened.damage;
                return cannotOpen(opened);
            }
            for (std::size_t i = 0; i < file.saved.size(); ++i)
            {
                m_Damages.insert(file.saved[i], opened.media[i]->damage());
                m_Save.media[static_cast<std::size_t>(file.saved[i])] = MediaInProject{.media = std::move(opened.media[i])};
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] NativeSave take()
    {
        return std::move(m_Save);
    }
    /// The damage that stopped the save, also after `take`. `media` is the one of the problem.
    [[nodiscard]] std::optional<StoredMediaDamage> damage(std::optional<int> media) const
    {
        const auto found = media ? m_Damages.constFind(*media) : m_Damages.cend();
        return found == m_Damages.cend() ? m_Damage : **found;
    }
    /// The documents that the file will belong to after a save of their set.
    [[nodiscard]] const std::vector<QUuid>& documents() const noexcept
    {
        return m_Documents;
    }

  private:
    void add(const SetSourceSnapshot& source)
    {
        if (const auto* const document = std::get_if<WorkspaceDocumentSnapshot>(&source.snapshot))
        {
            const auto& experiment = source.experiments.front();
            m_Save.sources.emplace_back(StandaloneToSave{.id = experiment.id,
                                                         .document = document->document,
                                                         .mediaProjectPath = document->mediaProjectPath,
                                                         .inside = inside(experiment)});
            return;
        }
        GroupToSave result{.group = std::get<ArchiveGroupSession::SaveRequest>(source.snapshot).snapshot, .inside = {}};
        result.group.id = source.groupId;
        for (std::size_t i = 0; i < source.experiments.size(); ++i)
        {
            result.group.members.at(i).id = source.experiments[i].id;
            result.inside.push_back(inside(source.experiments[i]));
        }
        m_Save.sources.emplace_back(std::move(result));
    }

    MediaInside inside(const SetExperiment& experiment)
    {
        if (!experiment.stored)
        {
            return std::nullopt;
        }
        m_Documents.push_back(experiment.document);
        std::vector<StoredReference> result;
        result.reserve(experiment.stored->references.size());
        for (const auto& reference : experiment.stored->references)
        {
            result.push_back({.media = savedIndex(*experiment.stored, reference), .name = reference.media.name});
        }
        return result;
    }

    int savedIndex(const StoredDocumentMedia& stored, const StoredDocumentMedia::Reference& reference)
    {
        auto file = std::ranges::find_if(
            m_Files, [&](const MediaFile& known) { return known.path == stored.projectFile && known.saveId == stored.saveId; });
        if (file == m_Files.end())
        {
            m_Files.push_back({.path = stored.projectFile, .saveId = stored.saveId, .saved = {}, .media = {}});
            file = std::prev(m_Files.end());
        }
        auto& known = m_Known[static_cast<std::size_t>(file - m_Files.begin())];
        if (const auto found = known.constFind(reference.index); found != known.cend())
        {
            return *found;
        }
        const auto index = static_cast<int>(m_Save.media.size());
        known.insert(reference.index, index);
        if (reference.media.record.missing)
        {
            m_Save.media.emplace_back(MediaLeftOut{.record = reference.media.record});
            return index;
        }
        m_Save.media.emplace_back(MediaInProject{}); // Until `openMedia`.
        file->saved.push_back(index);
        file->media.push_back(reference.media);
        return index;
    }

    NativeSave m_Save;
    std::vector<MediaFile> m_Files;
    std::vector<QUuid> m_Documents;                                                ///< With stored media.
    std::optional<StoredMediaDamage> m_Damage;                                     ///< Of a whole file.
    QHash<int, std::shared_ptr<const std::optional<StoredMediaDamage>>> m_Damages; ///< By the index in `NativeSave::media`.
    QHash<std::size_t, QHash<int, int>> m_Known; ///< By file, and then by the index there: the index in `NativeSave::media`.
};

/// `isCopy`: the documents stay with their old files.
NativeSaveReport write(const SetSnapshot& content,
                       const QString& path,
                       NativeSaveOptions options,
                       detail::ReplacementCalls& calls,
                       const std::atomic_bool* cancelled,
                       bool isCopy)
{
    NativeSaveReport report;
    report.path = detail::filePlace(path);
    SaveInput input(content, path);
    try
    {
        if (auto problem = input.openMedia(cancelled))
        {
            report.problem = std::move(problem);
            report.damage = input.damage({});
            return report;
        }
    }
    catch (const ProjectError&)
    {
        report.outcome = NativeSaveOutcome::Cancelled;
        return report;
    }
    {
        // Only for the replacement itself: the content is written before it. On Windows, the handle of the writer keeps readers
        // out, so the pause ends when that is closed. If nothing was replaced, it ends here.
        std::optional<StoredMediaPause> pause;
        options.closeReaders = [&pause, place = report.path]
        {
            pause.emplace(place);
        };
        options.readersMayOpen = [&pause]
        {
            pause.reset();
        };
        report = detail::saveNativeFile(input.take(), options, {}, calls, cancelled);
    }
    if (report.problem && report.problem->writing == NativeWriteFailure::MediaDamaged)
    {
        report.damage = input.damage(report.problem->media);
    }
    if (report.file)
    {
        // As in `WorkspaceSets::completeSave`: only then does the set belong to this file.
        const bool saved = report.outcome == NativeSaveOutcome::Saved || report.outcome == NativeSaveOutcome::SavedNotConfirmed;
        switchStoredMedia(
            report.path, report.file->contents().saveId, saved && !isCopy ? std::span(input.documents()) : std::span<const QUuid>());
    }
    return report;
}

/// A complete temporary file is only deleted while the session still has everything.
std::function<bool()> stillOpen(const std::weak_ptr<const void>& session)
{
    return [session]
    {
        return !session.expired();
    };
}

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

} // namespace

NativeSaveReport
detail::writeNativeSet(const SetSaveRequest& request, const QString& path, const SetWriteOptions& options, ReplacementCalls& calls)
{
    const auto* const cancelled = request.operation.cancelled.get();
    NativeSaveOptions saving;
    saving.writing.progress = options.progress;
    saving.expectation = {.targets = request.checkpoint.targets, .consent = request.consent, .nameChosen = request.nameChosen};
    saving.sessionHasChanges = stillOpen(request.session);
    if (request.leftOut.empty())
    {
        return write(request.content, path, saving, calls, cancelled, false);
    }
    // A file that this set alone saves to is fine: an earlier try can have ended there without a clear answer.
    SessionFilesGuard guard(request.files, path, false);
    if (auto refused = guard.look(cancelled))
    {
        if (refused->problem)
        {
            refused->problem->message += " The new file would not have " + experimentNames(request.leftOut) + ". Choose another name.";
        }
        return *std::move(refused);
    }
    saving.mayReplace = [&guard](const QString& target)
    {
        return guard.lookAgain(target);
    };
    // From now on, for all writers of this process. It does not matter whether the file is there at the moment: it can come
    // back, or have another name.
    auto original = request.opened.state.native ? protectKnownFile(request.opened.place, *request.opened.state.native) : nullptr;
    auto report = write(request.content, path, saving, calls, cancelled, false);
    report.original = std::move(original);
    return report;
}

NativeSaveReport
detail::writeNativeSetCopy(const SetCopyRequest& request, const QString& path, const SetWriteOptions& options, ReplacementCalls& calls)
{
    const auto* const cancelled = request.operation.cancelled.get();
    SessionFilesGuard guard(request.files, path, true);
    if (auto refused = guard.look(cancelled))
    {
        return *std::move(refused);
    }
    NativeSaveOptions saving;
    saving.writing.progress = options.progress;
    saving.expectation = {.targets = {}, .consent = request.consent, .nameChosen = request.nameChosen};
    saving.sessionHasChanges = stillOpen(request.session);
    saving.mayReplace = [&guard](const QString& target)
    {
        return guard.lookAgain(target);
    };
    return write(request.content, path, saving, calls, cancelled, true);
}

NativeSaveReport writeNativeSet(const SetSaveRequest& request, const QString& path, const SetWriteOptions& options)
{
    return detail::writeNativeSet(request, path, options, detail::systemReplacementCalls());
}

NativeSaveReport writeNativeSetCopy(const SetCopyRequest& request, const QString& path, const SetWriteOptions& options)
{
    return detail::writeNativeSetCopy(request, path, options, detail::systemReplacementCalls());
}

} // namespace motrack
