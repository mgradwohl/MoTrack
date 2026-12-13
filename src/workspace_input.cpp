#include "workspace_input.hpp"

#include "archive_group_codec.hpp"
#include "local_media_path.hpp"
#include "model/commands.hpp"
#include "tracker_archive.hpp"
#include "video_reader.hpp"
#include "workspace_document_codec.hpp"
#include "workspace_storage.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QImageReader>

#include <algorithm>
#include <cmath>
#include <utility>

namespace motrack
{
namespace
{

void checkCancellation(const std::atomic_bool* cancelled)
{
    if (cancelled && cancelled->load())
        throw ProjectError("Workspace opening canceled.");
}

void prepareMovieMetadata(WorkspaceDocument& document, const QString& mediaProjectPath, const std::atomic_bool* cancelled)
{
    checkCancellation(cancelled);
    const auto& references = document.project.media().references;
    if (!document.movieFrameTimes.empty() || references.size() != 1)
        return;
    const auto path = workspaceMediaPath(document, mediaProjectPath, references.front());
    const QFileInfo media(path);
    if (!media.isFile() || (!document.movie && (QImageReader::supportedImageFormats().contains(media.suffix().toLatin1().toLower()) ||
                                                QImageReader(path).canRead())))
        return;
    const std::atomic_bool running{false};
    auto index = buildMovieIndex(
        path, document.useDisplayOrientation ? VideoOrientation::Display : VideoOrientation::Encoded, cancelled ? *cancelled : running);
    checkCancellation(cancelled);
    if (index.frameCount <= 0)
        throw ProjectError("The project's movie could not be indexed.");
    document.movie = true;
    document.movieTimeline =
        retainMovieTimeline(path, document.useDisplayOrientation ? VideoOrientation::Display : VideoOrientation::Encoded, index);
    document.movieFrameTimes = std::move(index.frameTimes);
    document.movieTimeBase = index.timeBase;
    // Match desktop index adoption: retain the saved clip and never shrink its source-frame extent. Nothing owns the
    // document yet, so the operation's result simply replaces it.
    if (const auto extent = indexedMediaExtent(document.project, index.frameCount))
        document.project = model::adoptMediaExtent(std::move(document.project), extent);
}

} // namespace

bool isWorkspaceProjectPath(const QString& path)
{
    return isTrackerArchivePath(path) || path.endsWith(".trk", Qt::CaseInsensitive) || path.endsWith(".motrack", Qt::CaseInsensitive);
}

PreparedWorkspaceInput
prepareWorkspaceInput(const QString& path, const std::atomic_bool* cancelled, const std::shared_ptr<SessionFiles>& files)
{
    checkCancellation(cancelled);
    const auto physical = QFileInfo(path).canonicalFilePath();
    if (physical.isEmpty() || !QFileInfo(physical).isFile())
        throw ProjectError("Workspace project file is unavailable.");
    PreparedWorkspaceInput result;
    const auto reading = [&](const QString& file)
    {
        if (files)
            result.opening.push_back(std::make_unique<OpeningFile>(files, file));
    };
    // For the file that `reading` got last.
    const auto hasRead = [&](const KnownTarget& file)
    {
        if (files)
            result.opening.back()->read(file);
    };
    reading(physical);
    result.mediaProjectPath = physical;
    WorkspaceDocument document;
    // Tracker loads a .zip exactly as a .trz (TrackerIO.AsyncLoader: ResourceLoader.isJarZipTrz → TYPE_TRZ); so does
    // MoTrack, with the same reader and member rules (#224).
    if (isTrackerArchivePath(path))
    {
        const auto archive = std::make_shared<TrackerArchive>(TrackerArchive::open(physical, cancelled));
        auto opened = sourceTarget(path, physical, archive->sourceContents());
        hasRead(opened);
        ArchiveGroup group{.id = QUuid::createUuid(), .archive = archive, .members = {}};
        group.members.reserve(static_cast<std::size_t>(archive->projects().size()));
        result.mediaProjectPath = QDir(archive->root()).absoluteFilePath("archive.trk");
        for (const auto& member : archive->projects())
        {
            checkCancellation(cancelled);
            WorkspaceDocument loaded;
            try
            {
                loaded = importTrackerDocument(archive->projectPath(member));
                // An unsafe media reference refuses only this project; nothing is extracted for it.
                archive->resolveMedia(loaded.project, member);
            }
            catch (const ProjectError& error)
            {
                // Tracker reports a tab it cannot read and still opens the others. Keep this member's
                // bytes untouched for saving; media and cancellation failures stay fatal below.
                result.unreadableProjects.push_back({.member = member, .reason = QString::fromUtf8(error.what())});
                continue;
            }
            loaded.archivePayload = archive;
            loaded.archiveMember = member.toStdString();
            loaded.alignMovieToClip = true;
            prepareMovieMetadata(loaded, result.mediaProjectPath, cancelled);
            group.members.push_back({.id = QUuid::createUuid(), .member = member.toStdString(), .document = std::move(loaded)});
        }
        checkCancellation(cancelled);
        if (group.members.empty())
            throw ProjectError(
                result.unreadableProjects.isEmpty()
                    ? "Tracker archive contains no experiments."
                    : QCoreApplication::translate("WorkspaceInput", "No Tracker project in this archive could be read. %1: %2")
                          .arg(result.unreadableProjects.front().member, result.unreadableProjects.front().reason)
                          .toStdString());
        result.group = std::make_unique<ArchiveGroupSession>();
        // Validate the complete group once; incremental append revalidates every preceding member.
        result.group->replace(std::move(group), path, ArchiveGroupSource::Tracker, std::move(opened));
        return result;
    }
    // Before anything is read, so that a later save never takes a newer file for the one that was opened (#255).
    auto opened = readSourceTarget(path, physical, cancelled);
    hasRead(opened);
    std::optional<KnownTarget> referenced; // The Tracker archive that an old native file names instead of holding it.
    checkCancellation(cancelled);
    if (path.endsWith(".motrack", Qt::CaseInsensitive))
    {
        const auto storage = readWorkspaceStorage(physical, cancelled);
        checkCancellation(cancelled);
        const auto contents = detail::parseNativeStorage(storage, cancelled);
        const auto& metadata = contents.object;
        if (metadata.value("kind") == "archive-group")
        {
            auto group = detail::decodeArchiveGroup(metadata, storage.archive, contents.checksum, cancelled);
            detail::protectDamagedOriginal(group, physical, storage, cancelled);
            const auto mediaPath = QDir(group.archive->root()).absoluteFilePath("archive.trk");
            for (auto& member : group.members)
            {
                // As for one document below: a reference that names no file of the archive is never looked up on this computer.
                group.archive->resolveMedia(member.document.project, {});
                prepareMovieMetadata(member.document, mediaPath, cancelled);
            }
            result.group = std::make_unique<ArchiveGroupSession>();
            result.group->replace(std::move(group), path, ArchiveGroupSource::Native, std::move(opened));
            return result;
        }
        document = detail::decodeWorkspaceDocument(metadata, storage.archive, contents.checksum);
        detail::protectDamagedOriginal(document, physical, storage, cancelled);
        if (!document.archivePayload && !document.archiveReference.empty())
        {
            const auto source = resolveLocalMediaPath(physical, document.archiveReference);
            reading(source);
            document.archivePayload = std::make_shared<TrackerArchive>(TrackerArchive::open(source, cancelled));
            referenced = sourceTarget(source, source, document.archivePayload->sourceContents());
            hasRead(*referenced);
        }
        if (document.archivePayload)
        {
            // Native media references were already resolved against the archive root at import.
            document.archivePayload->resolveMedia(document.project, {});
            document.archiveReference.clear();
            result.mediaProjectPath = QDir(document.archivePayload->root()).absoluteFilePath("archive.trk");
        }
    }
    else if (path.endsWith(".trk", Qt::CaseInsensitive))
    {
        if (isTrackerTabsetFile(physical))
        {
            // XML.getUserDirectory() is the JVM's launch directory; the process working directory is its analogue.
            result.tabsetFiles.push_back(std::move(opened));
            const TabsetFiles nested{.reading =
                                         [&](const QString& file)
                                     {
                                         const auto place = detail::filePlace(file);
                                         if (std::ranges::contains(result.tabsetListed, place, &UnreadFile::place))
                                             return;
                                         reading(file);
                                         result.tabsetListed.push_back(unreadFile(file));
                                     },
                                     .tabset =
                                         [&](const QString& file)
                                     {
                                         // Protected since `reading`, and its entries are not read yet. It was not the last
                                         // one there if it was listed before, as a link with the name of an archive.
                                         const auto place = detail::filePlace(file);
                                         if (result.tabsetListed.empty() || result.tabsetListed.back().place != place)
                                             reading(file);
                                         result.tabsetFiles.push_back(readSourceTarget(file, file, cancelled));
                                         hasRead(result.tabsetFiles.back());
                                         std::erase_if(result.tabsetListed, [&](const auto& listed) { return listed.place == place; });
                                     }};
            result.tabset = expandTrackerTabset(physical, QDir::currentPath(), cancelled, nested);
            checkCancellation(cancelled);
            return result;
        }
        document = importTrackerDocument(physical);
        document.alignMovieToClip = true;
    }
    else
        throw ProjectError("Choose a Tracker or MoTrack project file.");
    checkCancellation(cancelled);
    if (!document.archivePayload)
        retainWorkspaceMediaLocations(document, physical);
    prepareMovieMetadata(document, result.mediaProjectPath, cancelled);
    result.document = std::make_unique<DocumentSession>();
    result.document->replace(std::move(document), path, DocumentSourceKind::Project, std::move(opened));
    if (referenced)
        result.document->addOpenedFile(*std::move(referenced));
    return result;
}

PreparedWorkspaceInput prepareWorkspaceMovie(const QString& path, const std::atomic_bool* cancelled)
{
    checkCancellation(cancelled);
    const auto physical = QFileInfo(path).canonicalFilePath();
    if (physical.isEmpty() || !QFileInfo(physical).isFile())
        throw ProjectError("Movie file is unavailable.");
    const std::atomic_bool running{false};
    auto index = buildMovieIndex(physical, VideoOrientation::Display, cancelled ? *cancelled : running);
    checkCancellation(cancelled);
    if (index.frameCount <= 0)
        throw ProjectError("The movie could not be indexed.");
    LegacyProject project;
    project.clip.stepCount = index.frameCount;
    project.clip.sourceFrameCount = index.frameCount;
    project.clip.mediaReferences.push_back(QFileInfo(physical).fileName().toStdString());
    auto document = workspaceDocument(project);
    document.movie = true;
    document.useDisplayOrientation = true;
    document.movieTimeline = retainMovieTimeline(physical, VideoOrientation::Display, index);
    document.movieFrameTimes = std::move(index.frameTimes);
    document.movieTimeBase = index.timeBase;
    retainWorkspaceMediaLocations(document, physical);
    PreparedWorkspaceInput result;
    result.mediaProjectPath = physical;
    result.document = std::make_unique<DocumentSession>();
    result.document->replace(std::move(document), physical, DocumentSourceKind::Media);
    return result;
}

PreparedWorkspaceInput prepareWorkspaceImages(const QStringList& paths, double frameRate, const std::atomic_bool* cancelled)
{
    checkCancellation(cancelled);
    const auto duration = frameRate > 0.0 ? 1000.0 / frameRate : 0.0;
    if (paths.isEmpty() || !std::in_range<int>(paths.size()) || !std::isfinite(frameRate) || frameRate < 0.0 || !std::isfinite(duration))
        throw ProjectError("Invalid image sequence or frame rate.");
    const auto physical = QFileInfo(paths.front()).canonicalFilePath();
    if (physical.isEmpty())
        throw ProjectError("An image file is unavailable.");
    const QDir directory(localProjectDirectory(physical));
    LegacyProject project;
    auto& clip = project.clip;
    clip.stepCount = static_cast<int>(paths.size());
    clip.sourceFrameCount = clip.stepCount;
    if (duration > 0.0)
        clip.frameDurationMs = duration;
    for (const auto& path : paths)
    {
        checkCancellation(cancelled);
        const auto image = QFileInfo(path).canonicalFilePath();
        if (image.isEmpty() || !QImageReader(image).canRead())
            throw ProjectError("An image file could not be read.");
        clip.mediaReferences.push_back(directory.relativeFilePath(image).toStdString());
    }
    if (QImageReader(physical).read().isNull())
        throw ProjectError("The first image could not be decoded.");
    checkCancellation(cancelled);
    auto document = workspaceDocument(project);
    retainWorkspaceMediaLocations(document, physical);
    PreparedWorkspaceInput result;
    result.mediaProjectPath = physical;
    result.document = std::make_unique<DocumentSession>();
    result.document->replace(std::move(document), physical, DocumentSourceKind::Media);
    return result;
}

PreparedWorkspaceInput prepareWorkspaceMediaFile(const QString& path, const std::atomic_bool* cancelled)
{
    checkCancellation(cancelled);
    // Counting an animated image's frames can read the whole file, so decide here rather than on the GUI thread.
    if (QImageReader::supportedImageFormats().contains(QFileInfo(path).suffix().toLower().toLatin1()))
        if (const QImageReader reader(path); !(reader.supportsAnimation() && reader.imageCount() != 1))
            return prepareWorkspaceImages({path}, 0.0, cancelled);
    return prepareWorkspaceMovie(path, cancelled);
}

WorkspaceSession::OpenedSource
adoptWorkspaceInput(WorkspaceSession& workspace, PreparedWorkspaceInput& incoming, WorkspaceActivation activation)
{
    if (incoming.tabset || static_cast<bool>(incoming.document) == static_cast<bool>(incoming.group))
        throw ProjectError("A prepared workspace input requires exactly one source.");
    auto result = incoming.group ? workspace.addGroup(incoming.group, activation)
                                 : workspace.addDocument(incoming.document, incoming.mediaProjectPath, activation);
    incoming.opening.clear(); // The session knows the files now.
    return result;
}

std::vector<TabsetItem> adoptWorkspaceTabset(WorkspaceSession& workspace, PreparedWorkspaceInput& incoming)
{
    if (!incoming.tabset)
        throw ProjectError("This workspace input is no tabset.");
    for (const auto& file : incoming.tabsetFiles)
        workspace.addOriginal(file);
    for (const auto& file : incoming.tabsetListed)
        workspace.files()->openedForSession(file);
    incoming.opening.clear();
    return std::move(*incoming.tabset);
}

} // namespace motrack
