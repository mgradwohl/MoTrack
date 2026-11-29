#include "tracker_writer.hpp"

#include "legacy_view.hpp"
#include "local_media_path.hpp"
#include "model/commands.hpp"
#include "model/tracker_document.hpp"
#include "protected_originals.hpp"
#include "tracker_archive.hpp"
#include "tracker_archive_writer.hpp"
#include "tracker_compose.hpp"
#include "workspace_document.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QString>

#include <atomic>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace motrack
{
namespace
{

void require(bool valid)
{
    if (!valid)
    {
        throw ProjectError("This Tracker export cannot preserve all edits or source associations.");
    }
}

std::atomic<detail::CompositionObserver> observer{nullptr};

/// Runs a composition and returns its export, or the refusal it threw.
template <typename Compose> detail::CompositionOutcome outcomeOf(const Compose& compose)
{
    try
    {
        return compose();
    }
    catch (const ProjectError& error)
    {
        return detail::CompositionRefusal{.message = error.what()};
    }
}

/// The export of an outcome, or its refusal thrown again.
std::string exported(detail::CompositionOutcome outcome)
{
    if (const auto* refusal = std::get_if<detail::CompositionRefusal>(&outcome))
    {
        throw ProjectError(refusal->message);
    }
    return std::get<std::string>(std::move(outcome));
}

/// The production composition of a typed document (B2.4b): the descriptor composition. `source` is the document's
/// source view with the bindings its owner kept, which only B1's composition reads.
std::string composeProduction(const model::TrackerDocument& document, const TrackerSource& source, const ExportMedia& media)
{
    if (document.associations() != model::Associations::Known)
    {
        // The descriptor composition exports only known associations, so this export is refused whatever follows.
        // B1's composition words the refusal by what its diff meets first; its message stays until B3 deletes it.
        // Nothing B1 composes is ever written.
        static_cast<void>(detail::composeLegacyExport(legacyProject(document), source, media));
        throw ProjectError("Tracker export requires original object associations.");
    }
    return composeTrackerExport(document, media);
}

/// Production export: the descriptor composition of the typed document. Under an installed observer (tests and the
/// corpus probe) B1's composition of the document's legacy view is composed as well and the two are reported.
std::string renderTrackerDocumentImpl(const model::TrackerDocument& document, const TrackerSource& source, const ExportMedia& media)
{
    const auto report = observer.load();
    if (!report)
    {
        return composeProduction(document, source, media);
    }
    auto descriptor = outcomeOf([&] { return composeProduction(document, source, media); });
    report({.legacy = outcomeOf([&] { return detail::composeLegacyExport(legacyProject(document), source, media); }),
            .descriptor = descriptor});
    return exported(std::move(descriptor));
}

/// B1's composition of a reduced model, which only tests reach (B3 deletes it). Under an installed observer the
/// descriptor composition of the typed document the model converts to is composed as well and the two are reported.
std::string renderTrackerProjectImpl(const LegacyProject& project, const TrackerSource& source)
{
    const ExportMedia media{};
    const auto report = observer.load();
    if (!report)
    {
        return detail::composeLegacyExport(project, source, media);
    }
    auto legacy = outcomeOf([&] { return detail::composeLegacyExport(project, source, media); });
    report(detail::compareWithDescriptorComposition(project, source, media, legacy));
    return exported(std::move(legacy));
}

void writeXml(const QString& path, const std::string& xml)
{
    require(path.endsWith(".trk", Qt::CaseInsensitive));
    QSaveFile output(path);
    const auto size = static_cast<qint64>(xml.size());
    const bool written = output.open(QIODevice::WriteOnly) && output.write(xml.data(), size) == size;
    const ReplacementPermit permit(path);
    if (!written || !output.commit())
    {
        throw ProjectError("Could not write Tracker project: " + output.errorString().toStdString());
    }
}

void requireLocalReference(const std::string& reference)
{
    const auto local = QString::fromStdString(reference);
    require(!local.isEmpty() && local.size() <= 4096 && local.toStdString() == reference && !local.contains("!/") &&
            !local.contains("://") && !local.startsWith(':') && !local.contains("]]>"));
    for (const auto point : local.toUcs4())
        require(QChar::category(point) != QChar::Other_Control && QChar::category(point) != QChar::Other_Format);
}

} // namespace

void detail::setCompositionObserver(CompositionObserver installed) noexcept
{
    observer.store(installed);
}

detail::CompositionObserver detail::compositionObserver() noexcept
{
    return observer.load();
}

std::string renderTrackerProject(const LegacyProject& project, const TrackerSource& source)
{
    return renderTrackerProjectImpl(project, source);
}

void writeTrackerProject(const QString& path, const LegacyProject& project, const TrackerSource& source)
{
    writeXml(path, renderTrackerProject(project, source));
}

namespace
{
/// Chooses the references an export writes, given the ones rebuilt from the media files and rebased to the
/// exported file, in the same order. It may throw to refuse the export.
using ReferenceSpelling = std::function<std::vector<std::string>(const std::vector<std::string>& rebased)>;

/// Renders @p document as the standard file at @p path, with its media references rebased to that file, or as
/// @p spelling chooses when it is given.
std::string prepareTrackerDocument(const QString& path,
                                   const WorkspaceDocument& document,
                                   const QString& mediaProjectPath,
                                   const ReferenceSpelling& spelling = {})
{
    requireNoMissingData(document.missingData);
    // The source view carries the bindings a document without known associations kept, for the refusal's wording.
    const auto sourceView = trackerSourceView(document);
    if (!sourceView)
        throw ProjectError("Tracker export requires its original source.");
    if (!document.trackerSourceRefusal.empty())
        throw ProjectError("Tracker export is unavailable: this MoTrack cannot read the copy of the original Tracker file kept in the "
                           "project (" +
                           document.trackerSourceRefusal + ")");
    if (document.trackerReadingOutdated)
        throw ProjectError("Tracker export is unavailable: an earlier MoTrack read the Tracker file's frame shift, calibration keys, "
                           "frame data or mass unit differently, and the measurements it saved could not be updated safely. Import "
                           "the Tracker file again.");
    const auto& source = *sourceView;
    require(!document.useDisplayOrientation && !document.archivePayload && !document.archiveMember && document.archiveReference.empty());
    require(document.movie ? document.alignMovieToClip && !document.movieFrameTimes.empty() : document.movieFrameTimes.empty());
    // The exported document is this snapshot with the media extension the destination needs: the references as the
    // exported file spells them, and no native frame bound.
    auto references = document.project.media().references;
    auto sourceFrameCount = document.project.media().sourceFrameCount;
    const auto media = document.movie ? LinkedMedia::Movie : references.empty() ? LinkedMedia::None : LinkedMedia::Images;
    if (media != LinkedMedia::None)
    {
        require(references.size() <= 10000 && !mediaProjectPath.isEmpty() && QFileInfo(mediaProjectPath).isAbsolute());
        // A file symlink can be opened under two different project directories. Require a
        // regular destination; directory aliases are resolved consistently by the reader.
        require(!QFileInfo(path).isSymbolicLink());
        const auto targetParent = localProjectDirectory(path);
        require(!targetParent.isEmpty());
        const QDir targetDirectory(targetParent);
        for (auto& reference : references)
        {
            requireLocalReference(reference);
            const auto resolved = workspaceMediaPath(document, mediaProjectPath, reference);
            require(!resolved.isEmpty() && !sameLocalFile(resolved, targetDirectory.filePath(QFileInfo(path).fileName())));
            QFile file(resolved);
            if (!QFileInfo(resolved).isFile() || !file.open(QIODevice::ReadOnly))
                throw ProjectError("Linked media is missing or unreadable: " + resolved.toStdString());
            reference = QDir::fromNativeSeparators(targetDirectory.relativeFilePath(resolved)).toStdString();
            requireLocalReference(reference); // Rebasing can introduce a forbidden marker from a parent directory.
            // Compare file identity: a destination spelled with another case on Windows keeps its spelling (#297).
            require(sameLocalFile(resolveLocalMediaPath(path, reference), resolved));
        }
        // Native frame bounds are runtime metadata, not an edit to the preserved standard clip.
        if (sourceFrameCount)
        {
            const auto count = *sourceFrameCount;
            const auto clip = legacyProject(document.project).clip;
            const auto clipEnd = static_cast<std::int64_t>(clip.firstFrame) +
                                 (static_cast<std::int64_t>(clip.stepCount.value_or(0)) - 1) * clip.stepSize + 1;
            require(count > 0 &&
                    (media == LinkedMedia::Images ? std::cmp_equal(count, references.size())
                                                  : std::cmp_equal(count, document.movieFrameTimes.size()) || count == clipEnd));
            sourceFrameCount.reset();
        }
        if (spelling)
        {
            auto written = spelling(references);
            require(written.size() == references.size());
            references = std::move(written);
        }
    }
    const auto exportedDocument =
        model::resolveArchiveMedia(model::adoptMediaExtent(document.project, sourceFrameCount), std::move(references));
    return renderTrackerDocumentImpl(exportedDocument, source, {.kind = media, .frameTimes = document.movieFrameTimes});
}
} // namespace

void writeTrackerDocument(const QString& path, const WorkspaceDocument& document, const QString& mediaProjectPath)
{
    writeXml(path, prepareTrackerDocument(path, document, mediaProjectPath));
}

namespace
{
std::string prepareArchiveMember(const WorkspaceDocument& document, const std::atomic_bool* cancelled)
{
    require(!cancelled || !cancelled->load());
    const auto& source = document.project.baseline();
    if (!document.archivePayload || !document.archiveMember || !source)
        throw ProjectError("Tracker archive export requires its original archive and selected project.");
    const auto& references = document.project.media().references;
    // Tracker 6.3.5 does not extract archived AVI files for Xuggle (#140). Limit this
    // adapter to the MOV container covered by actual archive load/save/reopen acceptance.
    if (document.movie)
        require(references.size() == 1 &&
                QFileInfo(QString::fromStdString(references.front())).suffix().compare("mov", Qt::CaseInsensitive) == 0);
    require(document.archiveReference.empty());
    const auto& archive = *document.archivePayload;
    const auto member = QString::fromStdString(*document.archiveMember);
    require(member.toStdString() == *document.archiveMember);
    require(archive.memberMatchesSource(member, cancelled));
    const auto originalPath = archive.projectPath(member);
    QFile original(originalPath);
    require(original.open(QIODevice::ReadOnly) && original.size() <= static_cast<qint64>(MAX_TRACKER_XML_BYTES) &&
            original.readAll().toStdString() == source->bytes());
    auto baseline = parseLegacyProject(source->bytes());
    // Tracker finds an archived file only when the reference spells the member's stored name exactly: OSP looks the
    // name up among java.util.zip's entry names, which are never normalized. MoTrack's member identities are NFC
    // (#308), and a reference rebuilt from an identity can differ from the stored bytes (a decomposed name from
    // macOS, a "./" or "archive.trz!/" prefix). Archived media cannot be replaced here, so every reference is
    // written back exactly as the source spells it.
    const auto sourceReferences = baseline.clip.mediaReferences;
    archive.resolveMedia(baseline, member);
    require(baseline.clip.mediaReferences == references);
    std::unordered_set<std::string> checkedMedia;
    for (const auto& reference : references)
        if (checkedMedia.insert(reference).second && !archive.memberMatchesSource(QString::fromStdString(reference), cancelled))
            throw ProjectError("Tracker archive media changed after import; unchanged-media export cannot preserve these edits.");
    auto snapshot = document;
    snapshot.archivePayload.reset();
    snapshot.archiveMember.reset();
    // Imported archive references are validated archive-root-relative members, independent of
    // the original archive's location or the companion document's later location.
    const auto keepSourceSpelling = [&](const std::vector<std::string>& rebased)
    {
        // The references rebuilt from the extracted files must still name the original members, so an alias inside
        // the extraction (a renamed directory behind a link) cannot stand in for one.
        LegacyProject rebuilt;
        rebuilt.clip.mediaReferences = rebased;
        archive.resolveMedia(rebuilt, member);
        require(rebuilt.clip.mediaReferences == baseline.clip.mediaReferences);
        return std::vector<std::string>(sourceReferences);
    };
    auto xml = prepareTrackerDocument(originalPath, snapshot, QDir(archive.root()).filePath("media-base.motrack"), keepSourceSpelling);
    require(parseLegacyProject(xml).clip.mediaReferences == sourceReferences);
    return xml;
}
} // namespace

void writeTrackerArchiveDocument(const QString& path, const WorkspaceDocument& document, const std::atomic_bool* cancelled)
{
    writeTrackerArchiveDocuments(path, std::span(&document, 1), cancelled);
}

void writeTrackerArchiveDocuments(const QString& path, std::span<const WorkspaceDocument> documents, const std::atomic_bool* cancelled)
{
    require(!cancelled || !cancelled->load());
    // All of them are written, so one is enough to refuse the archive.
    for (const auto& document : documents)
        requireNoMissingData(document.missingData);
    require(!documents.empty() && documents.front().archivePayload);
    const auto& source = *documents.front().archivePayload;
    require(documents.size() <= static_cast<std::size_t>(source.projects().size()));
    std::unordered_set<std::string> members;
    const QFileInfo target(path);
    const auto parent = QFileInfo(target.absolutePath()).canonicalFilePath();
    require(!parent.isEmpty() && !target.isSymLink());
    const auto destination = parent + '/' + target.fileName();
    for (const auto& document : documents)
    {
        require(!cancelled || !cancelled->load());
        require(document.archivePayload && document.archiveMember && document.archivePayload->sourceDigest() == source.sourceDigest() &&
                members.insert(archiveMemberKey(*document.archiveMember)).second);
        require(!QFileInfo(document.archivePayload->sourcePath()).isSymLink());
        // Independently reopened companions own separate source/extraction trees. Protect every
        // owner's paths, even though the common original bytes are read only from the first owner.
        for (const auto& owned : {document.archivePayload->root(), QFileInfo(document.archivePayload->sourcePath()).absolutePath()})
        {
            const auto root = QFileInfo(owned).canonicalFilePath();
            require(!root.isEmpty() && destination != root && !destination.startsWith(root + '/'));
        }
    }
    std::vector<std::string> rendered;
    rendered.reserve(documents.size());
    qint64 remaining = MAX_TRACKER_EXTRACTED_BYTES;
    for (const auto& document : documents)
    {
        auto xml = prepareArchiveMember(document, cancelled);
        require(xml.size() <= MAX_TRACKER_XML_BYTES && std::cmp_less_equal(xml.size(), remaining));
        remaining -= static_cast<qint64>(xml.size());
        rendered.push_back(std::move(xml));
    }
    // Create borrowed views only once their owners can no longer move (including small strings).
    std::vector<TrackerArchiveReplacement> replacements;
    replacements.reserve(documents.size());
    for (std::size_t i = 0; i < documents.size(); ++i)
    {
        const auto& member = documents[i].archiveMember;
        if (!member)
            throw ProjectError("Tracker archive export requires a selected project.");
        replacements.push_back({.member = QString::fromStdString(*member), .xml = rendered[i]});
    }
    writeTrackerArchive(path, source, replacements, cancelled);
}

} // namespace motrack
