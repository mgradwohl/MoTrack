#include "workspace_document.hpp"

#include "filesystem_path.hpp"
#include "legacy_view.hpp"
#include "local_media_path.hpp"
#include "measurements.hpp"
#include "model/commands.hpp"
#include "model/tracker_loaders.hpp"
#include "track_identity.hpp"
#include "tracker_archive.hpp"
#include "tracker_import.hpp"
#include "workspace_document_codec.hpp"
#include "workspace_storage.hpp"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace motrack
{
namespace
{

constexpr int DOCUMENT_VERSION = 5;

void require(bool valid)
{
    if (!valid)
    {
        throw ProjectError("Invalid MoTrack workspace.");
    }
}

double number(const QJsonValue& value)
{
    const auto result = value.toDouble(std::numeric_limits<double>::quiet_NaN());
    require(std::isfinite(result));
    return result;
}

int integer(const QJsonValue& value, int minimum)
{
    const auto result = value.toInt(std::numeric_limits<int>::min());
    require(result >= minimum);
    return result;
}

std::string string(const QJsonValue& value)
{
    require(value.isString());
    return value.toString().toStdString();
}

TrackId identity(const QJsonValue& value)
{
    const auto text = string(value);
    TrackId result = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), result);
    require(parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && result > 0 && std::to_string(result) == text);
    return result;
}

QJsonArray array(const QJsonValue& value, qsizetype size)
{
    require(value.isArray());
    auto result = value.toArray();
    require(size < 0 || result.size() == size);
    return result;
}

std::vector<std::string> strings(const QJsonValue& value)
{
    const auto input = array(value, -1);
    std::vector<std::string> result;
    result.reserve(static_cast<std::size_t>(input.size()));
    for (const auto& entry : input)
    {
        result.push_back(string(entry));
    }
    return result;
}

QJsonArray writeStrings(const std::vector<std::string>& values)
{
    QJsonArray result;
    for (const auto& value : values)
    {
        result.append(QString::fromStdString(value));
    }
    return result;
}

std::optional<std::vector<TrackSourceBinding>> readBindings(const QJsonValue& value)
{
    if (value.isNull())
    {
        return std::nullopt;
    }
    std::vector<TrackSourceBinding> result;
    for (const auto& entry : array(value, -1))
    {
        require(entry.isObject());
        const auto binding = entry.toObject();
        const auto kind = string(binding.value("kind"));
        require(kind == "pointMass" || kind == "vector");
        result.push_back({.trackId = identity(binding.value("trackId")),
                          .sourceIndex = static_cast<std::size_t>(integer(binding.value("sourceIndex"), 0)),
                          .kind = kind == "pointMass" ? TrackKind::PointMass : TrackKind::Vector});
    }
    return result;
}

QJsonValue writeBindings(const std::optional<std::vector<TrackSourceBinding>>& bindings)
{
    if (!bindings)
    {
        return QJsonValue::Null;
    }
    QJsonArray result;
    for (const auto& binding : *bindings)
    {
        require(std::in_range<int>(binding.sourceIndex));
        result.append(QJsonObject{{"trackId", QString::fromStdString(std::to_string(binding.trackId))},
                                  {"sourceIndex", static_cast<int>(binding.sourceIndex)},
                                  {"kind", binding.kind == TrackKind::PointMass ? "pointMass" : "vector"}});
    }
    return result;
}

std::optional<TrackerSource> readTrackerSource(const QJsonValue& value, int version)
{
    if (value.isNull())
    {
        return std::nullopt;
    }
    require(value.isObject());
    const auto object = value.toObject();
    const auto encoded = object.value("xmlBase64");
    require(encoded.isString());
    const auto text = encoded.toString();
    constexpr auto MAX_ENCODED_SIZE = (static_cast<qsizetype>(MAX_TRACKER_XML_BYTES) + 2) / 3 * 4;
    require(text.size() <= MAX_ENCODED_SIZE);
    const auto bytes = QByteArray::fromBase64Encoding(text.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    require(static_cast<bool>(bytes));
    // Require the canonical ASCII encoding: rejects ignored characters and non-Latin text substitutions.
    require(QString::fromLatin1(bytes.decoded.toBase64()) == text);
    TrackerSource result{.xml = bytes.decoded.toStdString()};
    if (version >= 4)
    {
        result.bindings = readBindings(object.value("bindings"));
    }
    else
    {
        require(!object.contains("bindings"));
    }
    return result;
}

QJsonValue writeTrackerSource(const std::optional<TrackerSource>& source, const LegacyProject& project)
{
    if (!source)
    {
        return QJsonValue::Null;
    }
    validateTrackerSource(*source, project);
    const auto bytes = QByteArray::fromRawData(source->xml.data(), static_cast<qsizetype>(source->xml.size()));
    return QJsonObject{{"xmlBase64", QString::fromLatin1(bytes.toBase64())}, {"bindings", writeBindings(source->bindings)}};
}

QJsonValue writeCalibration(const std::optional<Calibration>& calibration)
{
    if (!calibration)
    {
        return QJsonValue::Null;
    }
    QJsonArray keys;
    for (const auto& key : calibration->keyframes)
    {
        keys.append(QJsonArray{key.frame, key.originX, key.originY, key.angleDegrees, key.scaleX, key.scaleY});
    }
    return QJsonObject{{"fixedOrigin", calibration->fixedOrigin},
                       {"fixedAngle", calibration->fixedAngle},
                       {"fixedScale", calibration->fixedScale},
                       {"keys", keys}};
}

std::optional<Calibration> readCalibration(const QJsonValue& value)
{
    if (value.isNull())
    {
        return std::nullopt;
    }
    const auto input = value.toObject();
    const auto keys = array(input.value("keys"), -1);
    Calibration result{.keyframes = {},
                       .fixedOrigin = input.value("fixedOrigin").toBool(),
                       .fixedAngle = input.value("fixedAngle").toBool(),
                       .fixedScale = input.value("fixedScale").toBool()};
    for (const auto& entry : keys)
    {
        const auto key = array(entry, 6);
        const int frame = integer(key.at(0), 0);
        require(result.keyframes.empty() || result.keyframes.back().frame < frame);
        result.keyframes.push_back({.frame = frame,
                                    .originX = number(key.at(1)),
                                    .originY = number(key.at(2)),
                                    .angleDegrees = number(key.at(3)),
                                    .scaleX = number(key.at(4)),
                                    .scaleY = number(key.at(5))});
    }
    return result;
}

QJsonArray writeTracks(const std::vector<PointMass>& tracks)
{
    QJsonArray result;
    for (const auto& track : tracks)
    {
        QJsonArray marks;
        for (const auto& mark : track.marks)
        {
            marks.append(QJsonArray{mark.frame, mark.x, mark.y});
        }
        result.append(QJsonObject{{"name", QString::fromStdString(track.name)},
                                  {"marks", marks},
                                  {"mass", track.mass},
                                  {"id", QString::fromStdString(std::to_string(track.id))}});
    }
    return result;
}

std::vector<PointMass> readTracks(const QJsonValue& value, int version)
{
    const auto tracks = array(value, -1);
    std::vector<PointMass> result;
    for (const auto& entry : tracks)
    {
        const auto track = entry.toObject();
        PointMass mass{.name = string(track.value("name")), .marks = {}};
        if (version >= 3)
        {
            mass.id = identity(track.value("id"));
        }
        else
        {
            require(!track.contains("id"));
        }
        if (const auto savedMass = track.value("mass"); !savedMass.isUndefined())
        {
            mass.mass = number(savedMass);
            require(mass.mass >= MIN_POINT_MASS);
        }
        const auto marks = array(track.value("marks"), -1);
        for (const auto& item : marks)
        {
            const auto mark = array(item, 3);
            const auto frame = integer(mark.at(0), 0);
            require(mass.marks.empty() || mass.marks.back().frame < frame);
            mass.marks.push_back({.frame = frame, .x = number(mark.at(1)), .y = number(mark.at(2))});
        }
        result.push_back(std::move(mass));
    }
    return result;
}

QJsonArray writeVectors(const std::vector<VectorTrack>& tracks)
{
    QJsonArray result;
    for (const auto& track : tracks)
    {
        QJsonArray samples;
        for (const auto& sample : track.samples)
        {
            samples.append(QJsonArray{sample.frame, sample.tailX, sample.tailY, sample.componentX, sample.componentY});
        }
        result.append(QJsonObject{
            {"name", QString::fromStdString(track.name)}, {"samples", samples}, {"id", QString::fromStdString(std::to_string(track.id))}});
    }
    return result;
}

std::vector<VectorTrack> readVectors(const QJsonValue& value, int version)
{
    std::vector<VectorTrack> result;
    for (const auto& entry : array(value, -1))
    {
        const auto track = entry.toObject();
        VectorTrack vector{.name = string(track.value("name")), .samples = {}};
        if (version >= 3)
        {
            vector.id = identity(track.value("id"));
        }
        else
        {
            require(!track.contains("id"));
        }
        for (const auto& item : array(track.value("samples"), -1))
        {
            const auto sample = array(item, 5);
            const auto frame = integer(sample.at(0), 0);
            require(vector.samples.empty() || vector.samples.back().frame < frame);
            vector.samples.push_back({.frame = frame,
                                      .tailX = number(sample.at(1)),
                                      .tailY = number(sample.at(2)),
                                      .componentX = number(sample.at(3)),
                                      .componentY = number(sample.at(4))});
        }
        result.push_back(std::move(vector));
    }
    return result;
}

/// Tracks by source ordinal, in increasing ordinal order.
template <typename Track> using Bound = std::vector<std::pair<std::size_t, const Track*>>;

/// A project's bound tracks. `complete` when every binding names a live track and every live track is bound, so the
/// project has neither deleted nor created tracks.
struct BoundTracks
{
    Bound<PointMass> masses;
    Bound<VectorTrack> vectors;
    bool complete = true;
};

BoundTracks boundTracks(const LegacyProject& project, const std::vector<TrackSourceBinding>& bindings)
{
    BoundTracks result;
    std::size_t live = 0;
    for (const auto& binding : bindings)
    {
        if (binding.kind == TrackKind::PointMass)
        {
            if (const auto track = std::ranges::find(project.pointMasses, binding.trackId, &PointMass::id);
                track != project.pointMasses.end())
            {
                result.masses.emplace_back(binding.sourceIndex, &*track);
                ++live;
                continue;
            }
        }
        else if (const auto track = std::ranges::find(project.vectors, binding.trackId, &VectorTrack::id); track != project.vectors.end())
        {
            result.vectors.emplace_back(binding.sourceIndex, &*track);
            ++live;
            continue;
        }
        result.complete = false;
    }
    std::ranges::sort(result.masses, {}, &std::pair<std::size_t, const PointMass*>::first);
    std::ranges::sort(result.vectors, {}, &std::pair<std::size_t, const VectorTrack*>::first);
    result.complete = result.complete && live == project.pointMasses.size() + project.vectors.size();
    return result;
}

/// The track bound to a source ordinal; callers have checked that it exists.
template <typename Track> const Track& boundTrack(const Bound<Track>& tracks, std::size_t sourceIndex)
{
    const auto found = std::ranges::lower_bound(tracks, sourceIndex, {}, &std::pair<std::size_t, const Track*>::first);
    require(found != tracks.end() && found->first == sourceIndex);
    return *found->second;
}

template <typename Track, typename Samples> bool sameSamples(const Bound<Track>& first, const Bound<Track>& second, Samples samples)
{
    return std::ranges::equal(
        first,
        second,
        [samples](const auto& left, const auto& right)
        { return left.first == right.first && std::invoke(samples, *left.second) == std::invoke(samples, *right.second); });
}

bool sameFrames(const Clip& firstClip, const BoundTracks& first, const Clip& secondClip, const BoundTracks& second)
{
    return firstClip.firstFrame == secondClip.firstFrame && firstClip.stepSize == secondClip.stepSize &&
           firstClip.stepCount == secondClip.stepCount && sameSamples(first.masses, second.masses, &PointMass::marks) &&
           sameSamples(first.vectors, second.vectors, &VectorTrack::samples);
}

/// Whether moving samples from their earlier to their current frames keeps every one: none is dropped and each one on an
/// earlier clip step stays on that step of the current clip. A shift drops none only when it keeps their order and count.
template <typename Track, typename Samples>
bool keepsSamples(
    const Bound<Track>& earlier, const Bound<Track>& current, Samples samples, const Clip& earlierClip, const Clip& currentClip)
{
    return std::ranges::equal(earlier,
                              current,
                              [&](const auto& before, const auto& after)
                              {
                                  const auto& from = std::invoke(samples, *before.second);
                                  const auto& to = std::invoke(samples, *after.second);
                                  if (before.first != after.first || from.size() != to.size())
                                      return false;
                                  for (std::size_t index = 0; index < from.size(); ++index)
                                  {
                                      const auto step = clipStepOfFrame(earlierClip, from[index].frame);
                                      if (step && clipStepOfFrame(currentClip, to[index].frame) != step)
                                          return false;
                                  }
                                  return true;
                              });
}

using Reduced = detail::ReducedDocument;

/// Takes the values the current reading's fixes change (#313-#315) from that reading, all or nothing, when every stored
/// value they cover is exactly what the document's earlier reading gave the same source. A native file cannot tell an
/// unedited old reading from an edit, so any other stored value, or a frame shift that would drop marks or move them off
/// their clip steps, leaves every stored value as it is: the source associations are dropped, so standard export
/// refuses, and the document keeps its earlier reading, so every later open explains it again.
void migrateTrackerReading(Reduced& reduced, const detail::ImportedTracker& current)
{
    auto& document = reduced.document;
    if (!reduced.source || document.trackerReading == CURRENT_TRACKER_READING)
    {
        document.trackerReading = CURRENT_TRACKER_READING;
        return;
    }
    std::optional<detail::ImportedTracker> reproduced;
    try
    {
        reproduced = detail::importTracker(detail::parseTrackerXml(reduced.source->xml), document.trackerReading);
    }
    catch (const ProjectError&)
    {
        // Values of a reading that cannot be reproduced cannot be verified: keep them and explain.
        reduced.source->bindings.reset();
        document.trackerReadingOutdated = true;
        return;
    }
    const auto& earlier = *reproduced;
    const auto& project = reduced.project;
    auto migrated = project;
    const auto& before = earlier.project;
    const auto& after = current.project;
    bool outdated = false;
    // #314: the earlier reader read a coordinate system with a duplicate key as no calibration.
    if (before.calibration != after.calibration && project.calibration != after.calibration)
    {
        if (!before.calibration && !project.calibration)
            migrated.calibration = after.calibration;
        else
            outdated = true;
    }
    // #315: the earlier reader showed an empty or unreadable saved mass unit as "kg", the label it then stored.
    if (before.massUnit != after.massUnit && project.massUnit != after.massUnit)
    {
        if (project.massUnit == before.massUnit)
            migrated.massUnit = after.massUnit;
        else
            outdated = true;
    }
    // #313: the earlier reader ignored the clip frame shift.
    const auto earlierTracks = boundTracks(before, earlier.bindings);
    const auto currentTracks = boundTracks(after, current.bindings);
    if (!sameFrames(before.clip, earlierTracks, after.clip, currentTracks))
    {
        const auto& bindings = reduced.source->bindings;
        const auto stored = bindings ? boundTracks(project, *bindings) : BoundTracks{.masses = {}, .vectors = {}, .complete = false};
        if (!stored.complete || !sameFrames(project.clip, stored, after.clip, currentTracks))
        {
            if (stored.complete && sameFrames(project.clip, stored, before.clip, earlierTracks) &&
                keepsSamples(earlierTracks.masses, currentTracks.masses, &PointMass::marks, before.clip, after.clip) &&
                keepsSamples(earlierTracks.vectors, currentTracks.vectors, &VectorTrack::samples, before.clip, after.clip))
            {
                // Every live track is bound (stored.complete), so each has a binding and a current counterpart.
                const auto sourceIndex = [&bindings](TrackId id)
                {
                    return std::ranges::find(bindings.value(), id, &TrackSourceBinding::trackId)->sourceIndex;
                };
                migrated.clip.firstFrame = after.clip.firstFrame;
                for (auto& track : migrated.pointMasses)
                    track.marks = boundTrack(currentTracks.masses, sourceIndex(track.id)).marks;
                for (auto& track : migrated.vectors)
                    track.samples = boundTrack(currentTracks.vectors, sourceIndex(track.id)).samples;
            }
            else
            {
                outdated = true;
            }
        }
    }
    if (outdated)
    {
        reduced.source->bindings.reset();
        document.trackerReadingOutdated = true;
        return;
    }
    document.trackerReadingMigrated = migrated != project;
    reduced.project = std::move(migrated);
    document.trackerReading = CURRENT_TRACKER_READING;
}

void validateArchive(const WorkspaceDocument& document)
{
    require(!document.archivePayload || document.archiveReference.empty());
    if (!document.archiveMember)
    {
        return;
    }
    require(document.archivePayload && !document.archiveMember->empty());
    const auto member = QString::fromStdString(*document.archiveMember);
    const auto path = document.archivePayload->projectPath(member);
    if (const auto& baseline = document.project.baseline())
    {
        QFile original(path);
        require(original.open(QIODevice::ReadOnly) && original.size() <= static_cast<qint64>(MAX_TRACKER_XML_BYTES));
        const auto bytes = original.read(static_cast<qint64>(MAX_TRACKER_XML_BYTES) + 1);
        require(std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())) == baseline->bytes());
    }
}

} // namespace

void retainWorkspaceMediaLocations(WorkspaceDocument& document, const QString& sourcePath)
{
    document.mediaLocations.clear();
    if (document.archivePayload || document.archiveMember || !document.archiveReference.empty())
        return;
    for (const auto& reference : document.project.media().references)
        document.mediaLocations.insert(QString::fromStdString(reference), resolveLocalMediaPath(sourcePath, reference));
}

QString workspaceMediaPath(const WorkspaceDocument& document, const QString& sourcePath, const std::string& reference)
{
    const auto retained = document.mediaLocations.constFind(QString::fromStdString(reference));
    // An unresolved location captured no physical base. Retry after the original alias is repaired.
    if (retained == document.mediaLocations.cend() || retained.value().isEmpty())
        return resolveLocalMediaPath(sourcePath, reference);
    // Keep the captured base, but refresh restored/dangling file or directory aliases before saving.
    // The retained path is absolute, so removing the original project directory cannot change its base.
    return physicalLocalFilePath(retained.value());
}

void refreshWorkspaceMediaLocations(WorkspaceDocument& document, const QString& sourcePath)
{
    if (document.archivePayload || document.archiveMember || !document.archiveReference.empty())
        return;
    QHash<QString, QString> resolved;
    for (const auto& reference : document.project.media().references)
        resolved.insert(QString::fromStdString(reference), workspaceMediaPath(document, sourcePath, reference));
    document.mediaLocations = std::move(resolved);
}

WorkspaceDocument workspaceDocument(const LegacyProject& project,
                                    const std::optional<TrackerSource>& source,
                                    WorkspaceDocument fields,
                                    bool associationsDropped)
{
    const bool dropped = associationsDropped || fields.trackerReadingOutdated || !fields.trackerSourceRefusal.empty();
    // The conversion never transforms the values again, and refuses rather than change what the reduced model holds.
    fields.project = typedDocumentFromReduced(project, source, dropped, fields.trackerReading);
    fields.trackerBindingsKept.reset();
    if (source && source->bindings && !dropped && fields.project.associations() != model::Associations::Known)
    {
        fields.trackerBindingsKept = source->bindings;
    }
    return fields;
}

std::optional<TrackerSource> trackerSourceView(const WorkspaceDocument& document)
{
    auto source = trackerSourceView(document.project);
    if (source && !source->bindings && document.trackerBindingsKept)
    {
        source->bindings = document.trackerBindingsKept;
    }
    return source;
}

bool trackerBindingsReset(const WorkspaceDocument& document)
{
    return document.project.associations() == model::Associations::Stale && !document.trackerReadingOutdated &&
           document.trackerSourceRefusal.empty() && !document.trackerBindingsKept;
}

std::optional<std::int32_t> indexedMediaExtent(const model::TrackerDocument& project, int frameCount)
{
    const auto clip = model::clipTimeline(project);
    const auto steps = clip.stepCount.value_or(0);
    const auto last = static_cast<std::int64_t>(clip.firstFrame) + static_cast<std::int64_t>(steps - 1) * clip.stepSize;
    if (steps != 0 && last >= frameCount)
    {
        return std::nullopt;
    }
    const auto extent = std::max(clip.sourceFrameCount.value_or(0), frameCount);
    return clip.sourceFrameCount == extent ? std::nullopt : std::optional<std::int32_t>(extent);
}

WorkspaceDocument importTrackerDocument(const QString& path)
{
    // One bounded snapshot of the file, typed with B1's import policy and its refusals.
    return {.project = importTypedTracker(readTrackerXml(toFilesystemPath(path))), .movieFrameTimes = {}};
}

WorkspaceDocument readWorkspaceDocument(const QString& path, const std::atomic_bool* cancelled)
{
    auto storage = readWorkspaceStorage(path, cancelled);
    return detail::decodeWorkspaceDocument(QJsonDocument::fromJson(storage.json).object(), std::move(storage.archive));
}

WorkspaceDocument detail::decodeWorkspaceDocument(const QJsonObject& input, std::shared_ptr<const TrackerArchive> payload)
{
    auto reduced = decodeReducedDocument(input, std::move(payload));
    // Every version opens into a typed document (docs/tracker-document.md, "Reading versions 1-6").
    auto result = workspaceDocument(reduced.project, reduced.source, std::move(reduced.document), reduced.associationsDropped);
    validateArchive(result);
    return result;
}

detail::ReducedDocument detail::decodeReducedDocument(const QJsonObject& input, std::shared_ptr<const TrackerArchive> payload)
{
    const auto version = input.value("version").toInt();
    require(input.value("format") == "MoTrack" && version >= 1 && version <= DOCUMENT_VERSION && !input.contains("kind"));
    ReducedDocument reduced;
    auto& result = reduced.document;
    if (version >= 5)
    {
        const auto embedded = input.value("embeddedArchive");
        require(embedded.isBool() && embedded.toBool() == static_cast<bool>(payload));
        result.archivePayload = std::move(payload);
        const auto member = input.value("archiveMember");
        if (!member.isNull())
        {
            // Companions saved before #308 may hold macOS's NFD spelling; member identities are NFC.
            result.archiveMember = archiveMemberKey(string(member));
        }
    }
    else
    {
        require(!payload && !input.contains("embeddedArchive") && !input.contains("archiveMember"));
    }
    auto& source = reduced.source;
    if (version >= 2)
    {
        source = readTrackerSource(input.value("trackerSource"), version);
    }
    else
    {
        // Version 1 did not preserve source XML. Never imply its lost content can be recovered.
        require(!input.contains("trackerSource"));
    }
    // Files written before the reading revision was recorded hold values of revision 0, the reader before #313/#314.
    if (const auto reading = input.value("trackerReading"); !reading.isUndefined())
    {
        const auto revision = integer(reading, static_cast<int>(TrackerReading::SavedIndices));
        if (revision > static_cast<int>(CURRENT_TRACKER_READING))
        {
            // Its values follow a reading this build does not know, so it cannot check or migrate them.
            throw ProjectError("This project was saved by a newer MoTrack (Tracker reading revision " + std::to_string(revision) +
                               "). Open it with that version.");
        }
        result.trackerReading = static_cast<TrackerReading>(revision);
    }
    else
    {
        result.trackerReading = TrackerReading::SavedIndices;
    }
    require(input.value("movie").isBool());
    result.movie = input.value("movie").toBool();
    const auto orientation = input.value("displayOrientation");
    require(orientation.isUndefined() || orientation.isBool());
    result.useDisplayOrientation = orientation.toBool();
    const auto alignment = input.value("alignMovieToClip");
    require(alignment.isUndefined() || alignment.isBool());
    result.alignMovieToClip = alignment.toBool();
    const auto archive = input.value("archive");
    if (!archive.isUndefined())
    {
        result.archiveReference = string(archive);
    }
    // Read the preserved source once with the current reader. A source saved by an earlier MoTrack that this reader
    // cannot parse cannot be kept as a Tracker source, so explain that instead of a bare XML error.
    std::shared_ptr<const osp::Source> parsed;
    std::optional<detail::ImportedTracker> preserved;
    if (source)
    {
        try
        {
            parsed = detail::parseTrackerXml(source->xml);
        }
        catch (const ProjectError& error)
        {
            throw ProjectError(std::string("The copy of the original Tracker file kept in this MoTrack project can no longer be read (") +
                               error.what() +
                               ") Open the project with the MoTrack version that saved it, or import the original Tracker file again.");
        }
        try
        {
            preserved = detail::importTracker(parsed);
        }
        catch (const ProjectError& error)
        {
            // The reader parses the source but refuses to import it, for example because Tracker cannot load it either
            // (#315). The stored values open native-only, unchanged: nothing is re-associated or migrated, standard
            // export refuses, and the window says why on every open (docs/native-format.md).
            result.trackerSourceRefusal = error.what();
        }
    }
    auto& project = reduced.project;
    project.version = string(input.value("trackerVersion"));
    project.description = string(input.value("description"));
    project.lengthUnit = string(input.value("lengthUnit"));
    if (const auto unit = input.value("massUnit"); !unit.isUndefined())
    {
        project.massUnit = string(unit);
    }
    if (const auto unit = input.value("timeUnit"); !unit.isUndefined())
    {
        project.timeUnit = string(unit);
    }
    else if (parsed)
    {
        // Earlier native files retained this label only in the original Tracker XML, which holds it even where the
        // reader refuses the rest.
        project.timeUnit = preserved ? preserved->project.timeUnit : detail::timeUnitLabel(tracker::loadPanel(*parsed));
    }
    project.unsupportedTrackTypes = strings(input.value("unsupportedTrackTypes"));
    project.calibration = readCalibration(input.value("calibration"));
    project.pointMasses = readTracks(input.value("pointMasses"), version);
    if (const auto vectors = input.value("vectors"); version >= 3 || !vectors.isUndefined())
    {
        project.vectors = readVectors(vectors, version);
    }
    if (version >= 3)
    {
        project.nextTrackId = identity(input.value("nextTrackId"));
    }
    else
    {
        require(!input.contains("nextTrackId"));
        for (auto& track : project.pointMasses)
        {
            track.id = allocateTrackId(project);
        }
        for (auto& track : project.vectors)
        {
            track.id = allocateTrackId(project);
        }
    }
    validateTrackIdentities(project);
    if (source && source->bindings && !result.trackerSourceRefusal.empty())
    {
        // Nothing binds to a refused source; its bindings must still not contradict the document itself.
        static_cast<void>(detail::trackerBindingsMatch(*source->bindings, project, detail::ImportedTracker{}));
        source->bindings.reset();
    }
    if (preserved && source && source->bindings && !detail::trackerBindingsMatch(*source->bindings, project, *preserved))
    {
        // Bindings written before B1 hold ordinals from MoTrack's former DOM reader. Where OSP's reader sees other
        // track objects they are stale: keep the measurements and the source, but drop the associations rather than
        // guess them. Standard export then refuses, as for a native file that never recorded them.
        source->bindings.reset();
        reduced.associationsDropped = true;
    }
    const auto clip = input.value("clip").toObject();
    project.clip.firstFrame = integer(clip.value("firstFrame"), 0);
    project.clip.stepSize = integer(clip.value("stepSize"), 1);
    project.clip.mediaReferences = strings(clip.value("media"));
    project.clip.startTimeMs = number(clip.value("startTimeMs"));
    if (!clip.value("stepCount").isNull())
    {
        project.clip.stepCount = integer(clip.value("stepCount"), 0);
    }
    if (!clip.value("frameDurationMs").isNull())
    {
        project.clip.frameDurationMs = number(clip.value("frameDurationMs"));
        require(project.clip.frameDurationMs.value() > 0.0);
    }
    const auto sourceCount = clip.value("sourceFrameCount");
    if (!sourceCount.isNull() && !sourceCount.isUndefined())
    {
        project.clip.sourceFrameCount = integer(sourceCount, 1);
        const auto steps = project.clip.stepCount.value_or(1);
        const auto last = project.clip.firstFrame + static_cast<std::int64_t>(steps - 1) * project.clip.stepSize;
        require(steps == 0 || last < project.clip.sourceFrameCount.value());
    }
    const auto frameTimes = array(input.value("movieFrameTimes"), -1);
    for (const auto& entry : frameTimes)
    {
        const auto time = number(entry);
        require(result.movieFrameTimes.empty() ? time == 0.0 : time > result.movieFrameTimes.back());
        result.movieFrameTimes.push_back(time);
    }
    // Optional since #331: [numerator, denominator] of the stream time base; older documents leave it unknown.
    if (const auto timeBase = input.value("movieTimeBase"); !timeBase.isUndefined() && !timeBase.isNull())
    {
        const auto parts = array(timeBase, 2);
        result.movieTimeBase = {.numerator = integer(parts.at(0), 1), .denominator = integer(parts.at(1), 1)};
        require(!result.movieFrameTimes.empty());
    }
    // Optional since #335: [numerator, denominator] of the precision inferred for the timestamps, beside the time
    // base. As inferred, it is at least the tick and at most max(tick, 1 ms). Older documents leave it unknown, and
    // the tick then applies.
    if (const auto precision = input.value("movieTimestampPrecision"); !precision.isUndefined() && !precision.isNull())
    {
        const auto parts = array(precision, 2);
        auto& timeBase = result.movieTimeBase;
        timeBase.precisionNumerator = integer(parts.at(0), 1);
        timeBase.precisionDenominator = integer(parts.at(1), 1);
        require(timeBase.known());
        // Compare p = pn / pd with the tick n / d and with 1/1000 s in 64-bit integers (each product is below 2^62).
        const auto precisionTimesDenominator = std::int64_t{timeBase.precisionNumerator} * timeBase.denominator;
        const auto tickTimesPrecisionDenominator = std::int64_t{timeBase.numerator} * timeBase.precisionDenominator;
        require(precisionTimesDenominator >= tickTimesPrecisionDenominator &&
                (precisionTimesDenominator == tickTimesPrecisionDenominator ||
                 std::int64_t{timeBase.precisionNumerator} * 1000 <= timeBase.precisionDenominator));
    }
    if (preserved && (project.lengthUnit.empty() || (!project.clip.frameDurationMs && project.clip.mediaReferences.empty())))
    {
        // Native files written before MoTrack applied Tracker's loader defaults (#214) stored the unset values
        // for sources that save neither label nor clip control. Edits cannot produce an empty length unit or
        // clear a clip duration (calibration requires a Tracker unit label), so take the defaults the source now
        // loads with; otherwise the next standard export would refuse to "clear" them. A file from an earlier
        // MoTrack that accepted an empty calibration unit also adopts "m", which Tracker would show for it.
        const auto& loaded = preserved->project;
        if (project.lengthUnit.empty() && loaded.lengthUnit == tracker::DEFAULT_LENGTH_UNIT)
        {
            project.lengthUnit = loaded.lengthUnit;
        }
        if (!project.clip.frameDurationMs && project.clip.mediaReferences.empty() && !result.movie && loaded.clip.mediaReferences.empty() &&
            loaded.clip.frameDurationMs == tracker::DEFAULT_STEPPER_FRAME_DURATION_MS)
        {
            project.clip.frameDurationMs = loaded.clip.frameDurationMs;
        }
    }
    if (preserved)
    {
        migrateTrackerReading(reduced, *preserved);
    }
    else if (!source)
    {
        result.trackerReading = CURRENT_TRACKER_READING; // No source: there is no reading to follow.
    }
    // A refused source keeps the reading its stored values follow: this reader cannot check or migrate them.
    reduced.associationsDropped = reduced.associationsDropped || result.trackerReadingOutdated || !result.trackerSourceRefusal.empty();
    return reduced;
}

void rebaseWorkspaceMedia(WorkspaceDocument& document, const QString& sourcePath, const QString& destinationPath)
{
    if (!document.archivePayload)
    {
        const auto directory = localProjectDirectory(destinationPath);
        if (directory.isEmpty())
        {
            throw ProjectError("Could not resolve the native project destination.");
        }
        const QDir destination(directory);
        const auto target = localProjectPath(destinationPath);
        std::unique_ptr<QTemporaryDir> probeDirectory;
        QFile nameProbe; // Close before its owning temporary directory is removed.
        auto references = document.project.media().references;
        for (auto& reference : references)
        {
            const auto source = workspaceMediaPath(document, sourcePath, reference);
            if (source.isEmpty())
                throw ProjectError("Could not resolve a native project media reference.");
            if (sameLocalFile(source, target))
                throw ProjectError("Native saving cannot overwrite linked media.");
            if (!QFileInfo::exists(source) && !QFileInfo::exists(target) && sameLocalFile(QFileInfo(source).absolutePath(), directory))
            {
                // A private child directory inherits the destination filesystem's naming policy.
                // Keep the full original basenames: adding a UUID prefix can exceed NAME_MAX.
                if (!nameProbe.isOpen())
                {
                    probeDirectory = std::make_unique<QTemporaryDir>(destination.filePath(".motrack-name-XXXXXX"));
                    if (!probeDirectory->isValid())
                        throw ProjectError("Could not verify the native destination against missing media filenames.");
                    nameProbe.setFileName(probeDirectory->filePath(QFileInfo(target).fileName()));
                    if (!nameProbe.open(QIODevice::WriteOnly | QIODevice::NewOnly))
                        throw ProjectError("Could not verify the native destination against missing media filenames.");
                }
                // This private directory contains only the destination probe. Resolving the
                // source spelling therefore identifies an alias, including Windows long paths.
                if (QFileInfo::exists(probeDirectory->filePath(QFileInfo(source).fileName())))
                    throw ProjectError("Native saving cannot overwrite linked media.");
            }
            const auto rebased = destination.relativeFilePath(source).toStdString();
            const auto resolved = resolveLocalMediaPath(destinationPath, rebased);
            if (resolved.isEmpty() || QDir::cleanPath(resolved) != QDir::cleanPath(source))
            {
                throw ProjectError("Could not preserve a native project media reference.");
            }
            reference = rebased;
        }
        // A private snapshot: nothing owns it, so the new spellings simply replace the old.
        document.project = model::resolveArchiveMedia(std::move(document.project), std::move(references));
    }
}

void writeWorkspaceDocument(const QString& path, const WorkspaceDocument& document, const std::atomic_bool* cancelled)
{
    if (cancelled && *cancelled)
        throw ProjectError("Project save canceled.");
    const auto bytes = QJsonDocument(detail::encodeWorkspaceDocument(document)).toJson(QJsonDocument::Compact);
    writeWorkspaceStorage(path, bytes, document.archivePayload, cancelled);
}

QJsonObject detail::encodeWorkspaceDocument(const WorkspaceDocument& document)
{
    // Native versions 5 and 6 store the reduced model, serialized from the legacy view until version 7 (B2.5).
    const auto project = legacyProject(document.project);
    validateTrackIdentities(project);
    validateArchive(document);
    const auto& clip = project.clip;
    if (clip.frameDurationMs)
        require(std::isfinite(*clip.frameDurationMs) && *clip.frameDurationMs > 0.0);
    QJsonArray frameTimes;
    for (const auto time : document.movieFrameTimes)
    {
        frameTimes.append(time);
    }
    // The time base describes the frame times, so it is written only with them, and the precision only with it.
    const auto& timeBase = document.movieTimeBase;
    const bool writeTimeBase = timeBase.known() && !document.movieFrameTimes.empty();
    const bool writePrecision = writeTimeBase && timeBase.precisionKnown();
    const QJsonObject clipObject{{"firstFrame", clip.firstFrame},
                                 {"stepSize", clip.stepSize},
                                 {"stepCount", clip.stepCount ? QJsonValue(*clip.stepCount) : QJsonValue::Null},
                                 {"media", writeStrings(clip.mediaReferences)},
                                 {"frameDurationMs", clip.frameDurationMs ? QJsonValue(*clip.frameDurationMs) : QJsonValue::Null},
                                 {"sourceFrameCount", clip.sourceFrameCount ? QJsonValue(*clip.sourceFrameCount) : QJsonValue::Null},
                                 {"startTimeMs", clip.startTimeMs}};
    return QJsonObject{
        {"format", "MoTrack"},
        {"version", DOCUMENT_VERSION},
        {"nextTrackId", QString::fromStdString(std::to_string(project.nextTrackId))},
        {"trackerSource", writeTrackerSource(trackerSourceView(document), project)},
        {"trackerReading", static_cast<int>(document.trackerReading)},
        {"trackerVersion", QString::fromStdString(project.version)},
        {"description", QString::fromStdString(project.description)},
        {"lengthUnit", QString::fromStdString(project.lengthUnit)},
        {"massUnit", QString::fromStdString(project.massUnit)},
        {"timeUnit", QString::fromStdString(project.timeUnit)},
        {"unsupportedTrackTypes", writeStrings(project.unsupportedTrackTypes)},
        {"calibration", writeCalibration(project.calibration)},
        {"pointMasses", writeTracks(project.pointMasses)},
        {"vectors", writeVectors(project.vectors)},
        {"movie", document.movie},
        {"displayOrientation", document.useDisplayOrientation},
        {"alignMovieToClip", document.alignMovieToClip},
        {"archive", QString::fromStdString(document.archiveReference)},
        {"embeddedArchive", static_cast<bool>(document.archivePayload)},
        {"archiveMember", document.archiveMember ? QJsonValue(QString::fromStdString(*document.archiveMember)) : QJsonValue::Null},
        {"movieFrameTimes", frameTimes},
        {"movieTimeBase", writeTimeBase ? QJsonValue(QJsonArray{timeBase.numerator, timeBase.denominator}) : QJsonValue::Null},
        {"movieTimestampPrecision",
         writePrecision ? QJsonValue(QJsonArray{timeBase.precisionNumerator, timeBase.precisionDenominator}) : QJsonValue::Null},
        {"clip", clipObject}};
}

} // namespace motrack
