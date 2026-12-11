#pragma once

#include "archive_group.hpp"
#include "legacy_project.hpp"
#include "legacy_view.hpp"
#include "track_identity.hpp"
#include "tracker_archive.hpp"
#include "workspace_document.hpp"
#include "workspace_document_codec.hpp"
#include "workspace_storage.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QUuid>

#include <cmath>
#include <optional>
#include <string>
#include <utility>
#include <vector>

/// The writers of native versions 5 and 6, which stored the reduced model. The application writes version 7 since
/// slice B2.5 and never writes these again; tests keep them to build inputs of versions 1 to 6 (a version-5 body with
/// keys removed or changed) and to regenerate the native migration fixtures. The code is the application's last
/// version-5 writer, unchanged, including the checks it made before writing.
namespace motrack::test
{

inline void requireVersion5(bool valid)
{
    if (!valid)
    {
        throw ProjectError("Invalid MoTrack workspace.");
    }
}

inline QJsonArray writeStrings(const std::vector<std::string>& values)
{
    QJsonArray result;
    for (const auto& value : values)
    {
        result.append(QString::fromStdString(value));
    }
    return result;
}

inline QJsonValue writeBindings(const std::optional<std::vector<TrackSourceBinding>>& bindings)
{
    if (!bindings)
    {
        return QJsonValue::Null;
    }
    QJsonArray result;
    for (const auto& binding : *bindings)
    {
        requireVersion5(std::in_range<int>(binding.sourceIndex));
        result.append(QJsonObject{{"trackId", QString::fromStdString(std::to_string(binding.trackId))},
                                  {"sourceIndex", static_cast<int>(binding.sourceIndex)},
                                  {"kind", binding.kind == TrackKind::PointMass ? "pointMass" : "vector"}});
    }
    return result;
}

inline QJsonValue writeTrackerSource(const std::optional<TrackerSource>& source, const LegacyProject& project)
{
    if (!source)
    {
        return QJsonValue::Null;
    }
    validateTrackerSource(*source, project);
    const auto bytes = QByteArray::fromRawData(source->xml.data(), static_cast<qsizetype>(source->xml.size()));
    return QJsonObject{{"xmlBase64", QString::fromLatin1(bytes.toBase64())}, {"bindings", writeBindings(source->bindings)}};
}

inline QJsonValue writeCalibration(const std::optional<Calibration>& calibration)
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

inline QJsonArray writeTracks(const std::vector<PointMass>& tracks)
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

inline QJsonArray writeVectors(const std::vector<VectorTrack>& tracks)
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

/// The version-5 body of a document, as the last writer of the reduced model produced it, with that writer's checks.
[[nodiscard]] inline QJsonObject encodeVersion5Document(const WorkspaceDocument& document)
{
    const auto project = legacyProject(document.project);
    validateTrackIdentities(project);
    detail::validateDocumentArchive(document);
    const auto& clip = project.clip;
    if (clip.frameDurationMs)
        requireVersion5(std::isfinite(*clip.frameDurationMs) && *clip.frameDurationMs > 0.0);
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
        {"version", 5},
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

/// Writes a document as native version 5: plain JSON, or the ZIP container for an archive-backed document.
inline void writeVersion5Document(const QString& path, const WorkspaceDocument& document)
{
    writeWorkspaceStorage(path, QJsonDocument(encodeVersion5Document(document)).toJson(QJsonDocument::Compact), document.archivePayload);
}

/// Writes a group as native version 6: the group envelope around a version-5 body for each member.
inline void writeVersion6Group(const QString& path, const ArchiveGroup& group)
{
    validateArchiveGroupMembership(group);
    QJsonArray members;
    for (const auto& member : group.members)
    {
        members.append(QJsonObject{{"documentId", member.id.toString(QUuid::WithoutBraces)},
                                   {"member", QString::fromStdString(member.member)},
                                   {"document", encodeVersion5Document(member.document)}});
    }
    const QJsonObject output{{"format", "MoTrack"},
                             {"version", 6},
                             {"kind", "archive-group"},
                             {"groupId", group.id.toString(QUuid::WithoutBraces)},
                             {"sourceDigest", QString::fromLatin1(group.archive->sourceDigest().toHex())},
                             {"members", members}};
    writeWorkspaceStorage(path, QJsonDocument(output).toJson(QJsonDocument::Compact), group.archive);
}

} // namespace motrack::test
