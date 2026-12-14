#include "native_set_input.hpp"

#include "local_media_path.hpp"
#include "protected_originals.hpp"
#include "tracker_archive.hpp"
#include "workspace_document.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStringList>

#include <algorithm>
#include <iterator>
#include <string>
#include <utility>
#include <variant>

namespace motrack
{
namespace
{

void requireRunning(const std::atomic_bool* cancelled)
{
    if (cancelled != nullptr && cancelled->load())
    {
        throw ProjectError("Opening the project was canceled.");
    }
}

/// Relative references of a document from an archive start in the folder where the archive is extracted.
QString archiveMediaPath(const TrackerArchive& archive)
{
    return QDir(archive.root()).absoluteFilePath("archive.trk");
}

class SetReader
{
  public:
    SetReader(const QString& path,
              const detail::SourceReading& reading,
              const std::atomic_bool* cancelled,
              const std::shared_ptr<SessionFiles>& files)
        : m_Physical(QFileInfo(path).canonicalFilePath()), m_Reading(reading), m_Cancelled(cancelled), m_Files(files)
    {
        m_Result.path = QFileInfo(path).absoluteFilePath();
    }

    PreparedSet read()
    {
        requireRunning(m_Cancelled);
        if (m_Physical.isEmpty() || !QFileInfo(m_Physical).isFile())
        {
            throw ProjectError("Workspace project file is unavailable.");
        }
        auto opened = readFile();
        m_Result.saveId = opened.saveId;
        for (auto& source : opened.sources)
        {
            requireRunning(m_Cancelled);
            if (!source.problem)
            {
                prepare(source, opened);
            }
            if (source.problem)
            {
                stop(source, *source.problem);
            }
        }
        requireRunning(m_Cancelled);
        if (m_Result.sources.empty())
        {
            refuse();
        }
        m_Result.view = std::move(opened.view);
        return std::move(m_Result);
    }

  private:
    /// Before the file is read, so that nothing replaces it meanwhile.
    void reading(const QString& file)
    {
        if (m_Files)
        {
            m_Result.opening.push_back(std::make_unique<OpeningFile>(m_Files, file));
        }
    }
    void hasRead(KnownTarget file)
    {
        if (m_Files)
        {
            m_Result.opening.back()->read(file);
        }
        m_Result.opened.push_back(std::move(file));
    }

    NativeSources readFile()
    {
        reading(m_Physical);
        const auto before = localFileStamp(m_Physical);
        auto file = detail::openProjectFile(m_Physical);
        if (!file)
        {
            throw ContainerReadError(file.error() == StoredMediaState::InUse
                                         ? "Another program uses this project file, so it cannot be read safely."
                                         : "The project file could not be opened.");
        }
        auto opened = detail::readNativeSources(**file, m_Reading, m_Cancelled);
        file->reset();
        // If this throws, the documents are damaged and not protected, so nothing of them may be used.
        m_Result.original = protectNativeSources(m_Physical, opened, m_Cancelled);
        // The contents are what was read, also if the path leads to another file by now. The stamp must belong to them.
        hasRead({.path = m_Result.path,
                 .place = detail::filePlace(m_Physical),
                 .state = {.kind = TargetState::Kind::File, .contents = {}, .native = opened.contents},
                 .stamp = localFileStamp(m_Physical) == before ? before : std::nullopt});
        return opened;
    }

    void prepare(NativeSource& source, const NativeSources& opened)
    {
        PreparedSetSource result{.document = {}, .group = {}, .mediaProjectPath = m_Physical, .experiments = {}};
        result.experiments.reserve(source.experiments.size());
        for (const auto& experiment : source.experiments)
        {
            result.experiments.push_back({.id = experiment.id, .stored = storedMedia(experiment, opened)});
        }
        if (auto* const group = std::get_if<ArchiveGroup>(&source.content))
        {
            for (std::size_t i = 0; i < group->members.size(); ++i)
            {
                if (const auto& stored = result.experiments[i].stored)
                {
                    group->members[i].document.mediaLocations = stored->locations();
                }
                else
                {
                    // A reference that names no file of the archive is never looked up on this computer (#535).
                    group->archive->resolveMedia(group->members[i].document.project, {});
                }
            }
            result.mediaProjectPath = archiveMediaPath(*group->archive);
            result.group = std::make_unique<ArchiveGroupSession>();
            // With what is known about the file: `appendMember` tells the session the files of the group.
            result.group->replace(std::move(*group), m_Result.path, ArchiveGroupSource::Native, m_Result.opened.front());
        }
        else
        {
            auto& document = std::get<WorkspaceDocument>(source.content);
            if (!openReference(source, document))
            {
                return;
            }
            if (document.archivePayload)
            {
                result.mediaProjectPath = archiveMediaPath(*document.archivePayload);
            }
            if (const auto& stored = result.experiments.front().stored)
            {
                document.mediaLocations = stored->locations();
            }
            else if (document.archivePayload)
            {
                document.archivePayload->resolveMedia(document.project, {});
            }
            else
            {
                retainWorkspaceMediaLocations(document, m_Physical);
            }
            result.document = std::make_unique<DocumentSession>();
            result.document->replace(std::move(document), m_Result.path);
        }
        m_Result.sources.push_back(std::move(result));
    }

    [[nodiscard]] std::shared_ptr<const StoredDocumentMedia> storedMedia(const NativeExperiment& experiment,
                                                                         const NativeSources& opened) const
    {
        if (!experiment.stored)
        {
            return nullptr;
        }
        auto result = std::make_shared<StoredDocumentMedia>();
        result->projectFile = detail::filePlace(m_Physical);
        result->saveId = opened.saveId;
        result->references.reserve(experiment.stored->size());
        for (const auto& reference : *experiment.stored)
        {
            result->references.push_back(
                {.index = reference.media,
                 .media = {.record = opened.media.at(static_cast<std::size_t>(reference.media)), .name = reference.name}});
        }
        return result;
    }

    /// Opens the Tracker file that the document names instead of holding it, if it does. If that does not work, the project
    /// file is not damaged. So the source counts as one that could not be read, and no save can lose it.
    bool openReference(NativeSource& source, WorkspaceDocument& document)
    {
        if (document.archivePayload || document.archiveReference.empty())
        {
            return true;
        }
        QString file;
        try
        {
            file = resolveLocalMediaPath(m_Physical, document.archiveReference);
            reading(file);
            document.archivePayload = std::make_shared<const TrackerArchive>(TrackerArchive::open(file, m_Cancelled));
            hasRead(sourceTarget(file, file, document.archivePayload->sourceContents()));
            document.archiveReference.clear();
            return true;
        }
        catch (const ProjectError& error)
        {
            requireRunning(m_Cancelled);
            if (QFileInfo::exists(file))
            {
                m_Result.unread.push_back(unreadFile(file));
            }
            source.problem = {.kind = SourceProblem::Kind::Unreadable,
                              .reason = std::string("The Tracker file that it needs could not be opened: ") + error.what()};
            return false;
        }
    }

    void stop(NativeSource& source, const SourceProblem& problem)
    {
        auto& stopped = m_Result.stopped.emplace_back();
        stopped.id = QUuid::createUuid();
        std::ranges::transform(source.experiments, std::back_inserter(stopped.names), &NativeExperiment::name);
        stopped.problem = problem;
        stopped.missing = std::move(source.missing);
    }

    [[noreturn]] void refuse() const
    {
        std::vector<MissingData> missing;
        for (const auto& source : m_Result.stopped)
        {
            std::ranges::copy(source.missing, std::back_inserter(missing));
        }
        if (!missing.empty())
        {
            throw MissingDataError(std::move(missing));
        }
        throw ProjectError("No experiment in this project could be opened. " + m_Result.stopped.front().problem.reason);
    }

    QString m_Physical;
    const detail::SourceReading& m_Reading;
    const std::atomic_bool* m_Cancelled;
    const std::shared_ptr<SessionFiles>& m_Files;
    PreparedSet m_Result;
};

} // namespace

std::string experimentNames(const std::vector<StoppedSource>& sources)
{
    QStringList names;
    for (const auto& source : sources)
    {
        std::ranges::transform(source.names,
                               std::back_inserter(names),
                               [](const QString& name) { return name.isEmpty() ? QStringLiteral("(no name)") : name; });
    }
    return names.join(QStringLiteral(", ")).toStdString();
}

QHash<QString, QString> StoredDocumentMedia::locations() const
{
    QHash<QString, QString> result;
    for (const auto& reference : references)
    {
        // Nothing can be below a file.
        result.insert(reference.media.name, projectFile + "/media/" + QString::number(reference.index));
    }
    return result;
}

PreparedSet detail::prepareNativeSet(const QString& path,
                                     const SourceReading& reading,
                                     const std::atomic_bool* cancelled,
                                     const std::shared_ptr<SessionFiles>& files)
{
    return SetReader(path, reading, cancelled, files).read();
}

PreparedSet prepareNativeSet(const QString& path, const std::atomic_bool* cancelled, const std::shared_ptr<SessionFiles>& files)
{
    return detail::prepareNativeSet(path, {}, cancelled, files);
}

} // namespace motrack
