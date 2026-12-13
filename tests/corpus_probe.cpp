#include "app_locale.hpp"
#include "archive_group.hpp"
#include "archive_group_session.hpp"
#include "compose_scenarios.hpp"
#include "drive_report.hpp"
#include "filesystem_path.hpp"
#include "legacy_project.hpp"
#include "legacy_view.hpp"
#include "library/collection.hpp"
#include "library/compadre.hpp"
#include "library/library.hpp"
#include "library/resource.hpp"
#include "measurements.hpp"
#include "media_vectors.hpp"
#include "model/command_json.hpp"
#include "model/descriptors.hpp"
#include "model/document_history.hpp"
#include "model/tracker_document.hpp"
#include "movie_authoring.hpp"
#include "native_checksum.hpp"
#include "native_document.hpp"
#include "native_leftovers.hpp"
#include "native_replacement.hpp"
#include "osp/java_text.hpp"
#include "osp/render.hpp"
#include "osp/source.hpp"
#include "paired_save.hpp"
#include "reduced_documents.hpp"
#include "replacement_calls.hpp"
#include "track_edits.hpp"
#include "tracker_archive.hpp"
#include "tracker_compose.hpp"
#include "tracker_references.hpp"
#include "tracker_tabset.hpp"
#include "tracker_writer.hpp"
#include "video_reader.hpp"
#include "workspace_document.hpp"
#include "workspace_document_codec.hpp"
#include "workspace_input.hpp"
#include "workspace_session.hpp"
#include "workspace_storage.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStringList>
#include <QTemporaryDir>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32) && defined(_DEBUG)
#include <crtdbg.h>
#endif

namespace
{

#if defined(_WIN32) && defined(_DEBUG)
/// Debug-CRT assertions and heap checks normally open a modal dialog and block an unattended probe.
/// Report them on stderr and fail at once so corpus runs record the defect instead of timing out.
int reportCrtFailure(int type, char* message, int* /*result*/)
{
    if (type == _CRT_WARN)
    {
        return 0; // Default handling for warnings.
    }
    std::fputs(message, stderr);
    std::fflush(stderr);
    std::_Exit(3);
}
#endif

QJsonObject referenceSnapshot(const motrack::ImportedTrackerProject& imported)
{
    const auto index = motrack::indexTrackerReferences(imported.source, imported.project);
    QJsonArray tracks;
    for (const auto& track : index.tracks)
    {
        tracks.append(QJsonObject{{"source_index", static_cast<qint64>(track.sourceIndex)},
                                  {"class", QString::fromStdString(track.className)},
                                  {"name", track.originalName ? QJsonValue(QString::fromStdString(*track.originalName)) : QJsonValue::Null},
                                  {"native_id", track.nativeId ? QJsonValue(QString::number(*track.nativeId)) : QJsonValue::Null}});
    }
    QJsonArray references;
    const QStringList kinds{"selected_track",
                            "reference_frame",
                            "plot",
                            "table",
                            "table_column_owner",
                            "table_format_owner",
                            "plot_owner",
                            "center_of_mass_member",
                            "vector_sum_member",
                            "plot_guest",
                            "table_dataset_owner",
                            "attachment",
                            "circle_step_attachment",
                            "model_booster",
                            "dynamic_system_member"};
    const QStringList states{"resolved", "missing", "ambiguous", "no_target", "unclassified"};
    for (const auto& reference : index.references)
    {
        QJsonArray targets;
        for (const auto target : reference.candidateSourceIndices)
        {
            targets.append(static_cast<qint64>(target));
        }
        references.append(QJsonObject{{"kind", kinds.at(static_cast<int>(reference.kind))},
                                      {"path", QString::fromStdString(reference.path)},
                                      {"name", QString::fromStdString(reference.originalName)},
                                      {"resolution", states.at(static_cast<int>(reference.resolution))},
                                      {"targets", targets}});
    }
    QJsonArray malformed;
    for (const auto& path : index.malformedPaths)
    {
        malformed.append(QString::fromStdString(path));
    }
    return {{"tracks", tracks}, {"references", references}, {"malformed_paths", malformed}};
}

QJsonValue world(const motrack::LegacyProject& project, int frame, double x, double y)
{
    if (project.calibration)
    {
        if (const auto point = motrack::worldPosition(*project.calibration, {.frame = frame, .x = x, .y = y}))
        {
            return QJsonArray{point->x, point->y};
        }
    }
    return QJsonValue::Null;
}

QJsonObject snapshot(const motrack::LegacyProject& project)
{
    QJsonArray masses;
    for (const auto& track : project.pointMasses)
    {
        QJsonArray samples;
        for (const auto& mark : track.marks)
        {
            samples.append(QJsonObject{
                {"frame", mark.frame}, {"image", QJsonArray{mark.x, mark.y}}, {"world", world(project, mark.frame, mark.x, mark.y)}});
        }
        masses.append(QJsonObject{{"name", QString::fromStdString(track.name)}, {"mass", track.mass}, {"samples", samples}});
    }
    QJsonArray vectors;
    for (const auto& track : project.vectors)
    {
        QJsonArray samples;
        for (const auto& sample : track.samples)
        {
            samples.append(QJsonObject{{"frame", sample.frame},
                                       {"tail", QJsonArray{sample.tailX, sample.tailY}},
                                       {"components", QJsonArray{sample.componentX, sample.componentY}}});
        }
        vectors.append(QJsonObject{{"name", QString::fromStdString(track.name)}, {"samples", samples}});
    }
    QJsonArray unsupported;
    for (const auto& type : project.unsupportedTrackTypes)
    {
        unsupported.append(QString::fromStdString(type));
    }
    const auto& clip = project.clip;
    const auto count = clip.stepCount.value_or(0);
    const auto last = count == 0 ? std::int64_t{clip.firstFrame} : clip.firstFrame + std::int64_t{clip.stepSize} * (count - 1);
    if (last > std::numeric_limits<int>::max())
    {
        throw motrack::ProjectError("Corpus clip frame overflow.");
    }
    QJsonArray coordinates;
    for (const auto frame : {clip.firstFrame, static_cast<int>(last)})
    {
        coordinates.append(
            QJsonObject{{"frame", frame}, {"image", QJsonArray{13.5, 17.25}}, {"world", world(project, frame, 13.5, 17.25)}});
    }
    return {{"source_version", QString::fromStdString(project.version)},
            {"length_unit", QString::fromStdString(project.lengthUnit)},
            {"mass_unit", QString::fromStdString(project.massUnit)},
            {"time_unit", QString::fromStdString(project.timeUnit)},
            {"clip",
             QJsonObject{{"first_frame", clip.firstFrame},
                         {"step_size", clip.stepSize},
                         {"step_count", clip.stepCount ? QJsonValue(*clip.stepCount) : QJsonValue::Null},
                         {"start_ms", clip.startTimeMs}}},
            {"point_masses", masses},
            {"vectors", vectors},
            {"unsupported_tracks", unsupported},
            {"coordinate_samples", coordinates}};
}

constexpr auto POINT_MASS_CLASS = "org.opensourcephysics.cabrillo.tracker.PointMass";
constexpr auto VECTOR_CLASS = "org.opensourcephysics.cabrillo.tracker.Vector";

/// Loaded-state dumps (docs/oracle-dumps.md) write IEEE specials as strings; JSON has no NaN.
QJsonValue stateNumber(double value)
{
    if (std::isnan(value))
    {
        return QStringLiteral("NaN");
    }
    if (std::isinf(value))
    {
        return value > 0 ? QStringLiteral("Infinity") : QStringLiteral("-Infinity");
    }
    return value;
}

QJsonArray statePoint(double x, double y)
{
    return QJsonArray{stateNumber(x), stateNumber(y)};
}

/// B2.1's parity oracle: the typed document's legacy view and source view equal B1's import of the same bytes.
void requireTypedParity(const motrack::model::TrackerDocument& document, const motrack::ImportedTrackerProject& imported)
{
    const auto source = motrack::trackerSourceView(document);
    if (motrack::legacyProject(document) != imported.project || !source || source->xml != imported.source.xml ||
        source->bindings != imported.source.bindings)
    {
        throw motrack::ProjectError("The typed document's legacy view differs from B1's import.");
    }
}

/// B1's import of a Tracker file and its typed document, which must agree: the same view, or the same refusal.
std::pair<motrack::ImportedTrackerProject, motrack::model::TrackerDocument> readTrackerProjectWithParity(const std::filesystem::path& input)
{
    std::optional<motrack::ImportedTrackerProject> imported;
    std::string refusal;
    try
    {
        imported = motrack::readTrackerProject(input);
    }
    catch (const motrack::ProjectError& error)
    {
        refusal = error.what();
    }
    if (imported)
    {
        std::optional<motrack::model::TrackerDocument> document;
        try
        {
            document = motrack::importTypedTracker(imported->source.xml);
        }
        catch (const motrack::ProjectError& typed)
        {
            throw motrack::ProjectError(std::string("The typed document refuses what B1 accepts: ") + typed.what());
        }
        requireTypedParity(*document, *imported);
        return {std::move(*imported), std::move(*document)};
    }
    std::ifstream stream(input, std::ios::binary);
    const std::string bytes{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
    if (stream.bad() || bytes.empty())
    {
        throw motrack::ProjectError(refusal); // An unreadable file: B1's I/O refusal, before either reader runs.
    }
    try
    {
        static_cast<void>(motrack::importTypedTracker(bytes));
    }
    catch (const motrack::ProjectError& typed)
    {
        if (std::string_view(typed.what()) == refusal)
        {
            throw motrack::ProjectError(refusal);
        }
        throw motrack::ProjectError("The typed document refuses differently: " + std::string(typed.what()) + " / " + refusal);
    }
    throw motrack::ProjectError("The typed document accepts what B1 refuses: " + refusal);
}

/// The JSON of a native file this build saved, without its checksum, which must match.
QJsonObject verifiedNative(const motrack::WorkspaceStorage& storage, const std::string& label)
{
    auto contents = motrack::detail::parseNativeStorage(storage);
    if (contents.checksum != motrack::detail::ChecksumResult::Matches)
    {
        throw motrack::ProjectError("The checksum of the native file " + label + " does not match.");
    }
    return std::move(contents.object);
}

/// A native document this build saved must store exactly the document it opens as. A version-7 body is the typed
/// document: written again from the opened document it must be the stored body, so nothing was dropped, defaulted or
/// left unbound on the way in (a body whose bindings did not hold would open stale and be written differently). A body
/// of versions 1 to 5 stores the reduced model: the legacy view must show it, and the associations it records must be
/// kept, since the conversion's stale fallback is for files of former readers (B2.1). `metadata` is the document's body.
void requireTypedNative(const motrack::WorkspaceDocument& document,
                        const QJsonObject& metadata,
                        const std::shared_ptr<const motrack::TrackerArchive>& archive,
                        const std::string& label)
{
    if (metadata.value("version").toInt() == motrack::detail::NATIVE_DOCUMENT_VERSION)
    {
        if (motrack::detail::encodeWorkspaceDocument(document) != metadata)
        {
            throw motrack::ProjectError("The native version-7 file of " + label + " does not store exactly the document it opens as.");
        }
        return;
    }
    const auto stored = motrack::detail::decodeReducedDocument(metadata, archive);
    if (motrack::legacyProject(document.project) != stored.project)
    {
        throw motrack::ProjectError("The typed document of " + label + " does not show the reduced model the native file stores.");
    }
    if (!motrack::keepsRecordedAssociations(document.project, stored.source, stored.associationsDropped, stored.document.trackerReading))
    {
        throw motrack::ProjectError("The typed conversion of " + label +
                                    " lost the source associations the native file records; its bound conversion failed.");
    }
}

motrack::WorkspaceDocument reopenNative(const QString& path)
{
    auto document = motrack::readWorkspaceDocument(path);
    const auto storage = motrack::readWorkspaceStorage(path, nullptr);
    const auto label = QFileInfo(path).fileName().toStdString();
    requireTypedNative(document, verifiedNative(storage, label), storage.archive, label);
    return document;
}

motrack::ArchiveGroup reopenGroup(const QString& path)
{
    auto group = motrack::readArchiveGroup(path);
    const auto storage = motrack::readWorkspaceStorage(path, nullptr);
    const auto members = verifiedNative(storage, QFileInfo(path).fileName().toStdString()).value("members").toArray();
    if (std::cmp_not_equal(members.size(), group.members.size()))
    {
        throw motrack::ProjectError("The native group does not list the members it opened.");
    }
    for (std::size_t index = 0; index < group.members.size(); ++index)
    {
        const auto& member = group.members[index];
        requireTypedNative(member.document,
                           members.at(static_cast<qsizetype>(index)).toObject().value("document").toObject(),
                           group.archive,
                           QFileInfo(path).fileName().toStdString() + "!" + member.member);
    }
    return group;
}
/// An OSP saver tree in the oracle dump's form (docs/oracle-dumps.md): typed values, arrays by index with absent
/// elements null, compact primitive arrays expanded, and objects with their class.
QJsonValue saverJson(const motrack::osp::PropertyValue& property);

QJsonObject saverObject(const motrack::osp::ObjectValue& object)
{
    QJsonObject result{{"@class", QString::fromStdString(object.className)}};
    for (const auto& property : object.properties)
    {
        result.insert(QString::fromStdString(property.name.value_or(std::string{})), saverJson(property));
    }
    return result;
}

QJsonValue saverJson(const motrack::osp::PropertyValue& property)
{
    using motrack::osp::PropertyType;
    const auto& content = property.content;
    switch (property.type())
    {
    case PropertyType::Int:
    {
        const auto value = motrack::osp::parseJavaInt(content);
        if (!value)
        {
            throw motrack::ProjectError("Unreadable int in a saver tree.");
        }
        return *value;
    }
    case PropertyType::Double:
    {
        // Java's spelling, including Infinity and NaN.
        const auto value = motrack::osp::parseJavaDouble(content);
        if (!value)
        {
            throw motrack::ProjectError("Unreadable double in a saver tree.");
        }
        return stateNumber(*value);
    }
    case PropertyType::Boolean:
        return content == "true";
    case PropertyType::Object:
        return property.object ? QJsonValue(saverObject(*property.object)) : QJsonValue(QJsonValue::Null);
    case PropertyType::Array:
    {
        QJsonArray items;
        if (!property.elements.empty() && property.elements.front().name == "array")
        {
            const auto compact = motrack::osp::parseCompactArray(property.elements.front().content, property.className);
            if (!compact)
            {
                throw motrack::ProjectError("Unreadable compact array in a saver tree.");
            }
            for (const auto value : compact->ints)
            {
                items.append(value);
            }
            for (const auto value : compact->doubles)
            {
                items.append(stateNumber(value));
            }
            for (const bool value : compact->booleans)
            {
                items.append(value);
            }
        }
        else
        {
            for (const auto& element : property.elements)
            {
                const auto& name = element.name.value_or(std::string{});
                std::size_t index = 0;
                if (name.size() < 3 || std::from_chars(name.data() + 1, name.data() + name.size() - 1, index).ec != std::errc{})
                {
                    throw motrack::ProjectError("Unindexed array element in a saver tree.");
                }
                while (std::cmp_less(items.size(), index))
                {
                    items.append(QJsonValue::Null);
                }
                items.append(saverJson(element));
            }
        }
        return QJsonObject{{"@array", QString::fromStdString(property.className)}, {"items", items}};
    }
    case PropertyType::Collection:
    {
        QJsonArray items;
        for (const auto& element : property.elements)
        {
            items.append(saverJson(element));
        }
        return QJsonObject{{"@collection", QString::fromStdString(property.className)}, {"items", items}};
    }
    case PropertyType::String:
    case PropertyType::Unknown:
        break;
    }
    return QString::fromStdString(content);
}

QJsonObject saverTree(const motrack::model::TypedValue& value)
{
    QJsonObject result;
    for (const auto& property : motrack::model::saverProperties(value))
    {
        result.insert(QString::fromStdString(property.name.value_or(std::string{})), saverJson(property));
    }
    return result;
}

/// Tracker's DatasetManager columns that MoTrack computes for a point mass, read from MoTrack's own
/// measurement series and clip mapping, keyed by original frame. Rows are the frames of MoTrack's position
/// series (marks inside the clip whose position is defined). Untimed clips have no time or derivatives and
/// uncalibrated projects no world quantities; both stay absent rather than zero and are reported as gaps.
QJsonObject pointMassData(const motrack::LegacyProject& project, std::size_t index)
{
    const auto& mass = project.pointMasses.at(index);
    const auto positions = motrack::measurementPlot(project, index, motrack::PlotQuantity::PositionX);
    struct Column
    {
        const char* name;
        const char* dimensions;
        std::optional<motrack::PlotQuantity> quantity;
    };
    std::vector<Column> columns{{.name = "step", .dimensions = "I", .quantity = std::nullopt},
                                {.name = "frame", .dimensions = "I", .quantity = std::nullopt},
                                {.name = "pixel_{x}", .dimensions = "P", .quantity = std::nullopt},
                                {.name = "pixel_{y}", .dimensions = "P", .quantity = std::nullopt}};
    if (positions.timed)
    {
        columns.push_back({.name = "t", .dimensions = "T", .quantity = std::nullopt});
    }
    if (positions.calibrated)
    {
        columns.push_back({.name = "x", .dimensions = "L", .quantity = motrack::PlotQuantity::PositionX});
        columns.push_back({.name = "y", .dimensions = "L", .quantity = motrack::PlotQuantity::PositionY});
    }
    if (positions.calibrated && positions.timed)
    {
        using enum motrack::PlotQuantity;
        for (const auto& column : std::initializer_list<Column>{{.name = "v_{x}", .dimensions = "L/T", .quantity = VelocityX},
                                                                {.name = "v_{y}", .dimensions = "L/T", .quantity = VelocityY},
                                                                {.name = "v", .dimensions = "L/T", .quantity = Speed},
                                                                {.name = "a_{x}", .dimensions = "L/TT", .quantity = AccelerationX},
                                                                {.name = "a_{y}", .dimensions = "L/TT", .quantity = AccelerationY},
                                                                {.name = "p_{x}", .dimensions = "ML/T", .quantity = MomentumX},
                                                                {.name = "p_{y}", .dimensions = "ML/T", .quantity = MomentumY},
                                                                {.name = "K", .dimensions = "MLL/TT", .quantity = KineticEnergy}})
        {
            columns.push_back(column);
        }
    }
    // Each plotted quantity is indexed by its source frame. Frames without a value stay NaN.
    std::vector<std::vector<motrack::PlotSample>> series;
    series.reserve(columns.size());
    for (const auto& column : columns)
    {
        series.push_back(column.quantity ? motrack::measurementPlot(project, index, *column.quantity).samples
                                         : std::vector<motrack::PlotSample>{});
    }
    QJsonArray names;
    for (const auto& column : columns)
    {
        names.append(QJsonObject{{"name", column.name}, {"dimensions", column.dimensions}});
    }
    QJsonArray rows;
    for (const auto& sample : positions.samples)
    {
        const auto mark = std::ranges::find(mass.marks, sample.frame, &motrack::Mark::frame);
        const auto step = motrack::clipStepOfFrame(project.clip, sample.frame);
        if (mark == mass.marks.end() || !step)
        {
            throw motrack::ProjectError("Measurement sample has no mark inside the clip.");
        }
        QJsonArray row;
        for (std::size_t column = 0; column < columns.size(); ++column)
        {
            const std::string_view name = columns[column].name;
            if (name == "step")
            {
                row.append(*step);
            }
            else if (name == "frame")
            {
                row.append(sample.frame);
            }
            else if (name == "pixel_{x}" || name == "pixel_{y}")
            {
                row.append(stateNumber(name == "pixel_{x}" ? mark->x : mark->y));
            }
            else if (name == "t")
            {
                row.append(stateNumber(sample.horizontal)); // The position series' time, in seconds.
            }
            else
            {
                const auto& values = series[column];
                const auto found = std::ranges::find(values, sample.frame, &motrack::PlotSample::frame);
                row.append(stateNumber(found == values.end() ? std::numeric_limits<double>::quiet_NaN() : found->vertical));
            }
        }
        rows.append(row);
    }
    return {{"columns", names}, {"constants", QJsonObject{{"m", stateNumber(mass.mass)}}}, {"rows", rows}};
}

/// MoTrack's loaded state in the oracle schema, from the typed document (O3, B2.1): the typed point masses and
/// independent vectors with their descriptor saver trees, and the clip, timing and calibration of the document's
/// legacy view. Tracks follow their original source order.
QJsonObject stateSnapshot(const motrack::model::TrackerDocument& document)
{
    const auto view = motrack::legacyProject(document);
    const auto& project = view;
    QJsonObject units{{"mass", QString::fromStdString(project.massUnit)}, {"time", QString::fromStdString(project.timeUnit)}};
    if (!project.lengthUnit.empty())
    {
        // The importer applies Tracker's default length unit when the file has none (#214); an empty unit is a gap.
        units.insert("length", QString::fromStdString(project.lengthUnit));
    }
    const auto& clip = project.clip;
    QJsonObject clipState{{"first_frame", clip.firstFrame}, {"step_size", clip.stepSize}, {"start_time_ms", stateNumber(clip.startTimeMs)}};
    std::optional<int> endFrame;
    if (clip.stepCount)
    {
        clipState.insert("step_count", *clip.stepCount);
        if (*clip.stepCount > 0)
        {
            endFrame = motrack::clipFrameOfStep(clip, *clip.stepCount - 1);
            if (!endFrame)
            {
                throw motrack::ProjectError("Corpus clip frame overflow.");
            }
            clipState.insert("end_frame", *endFrame);
        }
    }
    if (clip.frameDurationMs)
    {
        clipState.insert("frame_duration_ms", stateNumber(*clip.frameDurationMs));
    }
    if (clip.stepCount)
    {
        // Step-to-frame rows exist for untimed clips too; their time is null (unknown, not zero).
        QJsonArray steps;
        for (int step = 0; step < *clip.stepCount; ++step)
        {
            const auto frame = motrack::clipFrameOfStep(clip, step);
            if (!frame)
            {
                throw motrack::ProjectError("Corpus clip frame overflow.");
            }
            const auto time = motrack::clipFrameTimeMs(clip, *frame);
            steps.append(QJsonArray{step, *frame, time ? stateNumber(*time) : QJsonValue(QJsonValue::Null)});
        }
        clipState.insert("steps", steps);
    }
    QJsonObject panel{{"units", units}, {"clip", clipState}};
    if (project.calibration)
    {
        const auto& calibration = *project.calibration;
        const auto last = std::max(calibration.keyframes.back().frame, endFrame.value_or(0));
        if (last > 100000)
        {
            throw motrack::ProjectError("Corpus coordinate frame limit exceeded.");
        }
        QJsonArray frames;
        for (int frame = 0; frame <= last; ++frame)
        {
            if (const auto key = motrack::calibrationAt(calibration, frame))
            {
                // Tracker reports ImageCoordSystem.getAngle: radians from atan2(sin, cos), in (-pi, pi].
                const auto radians = key->angleDegrees * (std::numbers::pi / 180.0);
                frames.append(QJsonArray{frame,
                                         stateNumber(key->originX),
                                         stateNumber(key->originY),
                                         stateNumber(std::atan2(std::sin(radians), std::cos(radians))),
                                         stateNumber(key->scaleX),
                                         stateNumber(key->scaleY)});
            }
        }
        // ImageCoordSystem reports no key frames when origin, angle and scale are all fixed; otherwise the
        // saved keys are MoTrack's calibration keyframes.
        QJsonArray keys;
        if (!calibration.fixedOrigin || !calibration.fixedAngle || !calibration.fixedScale)
        {
            for (const auto& key : calibration.keyframes)
            {
                keys.append(key.frame);
            }
        }
        panel.insert("coords",
                     QJsonObject{{"fixed_origin", calibration.fixedOrigin},
                                 {"fixed_angle", calibration.fixedAngle},
                                 {"fixed_scale", calibration.fixedScale},
                                 {"key_frames", keys},
                                 {"frames", frames}});
    }
    // Typed tracks in source order, each with its descriptor saver tree and its steps from the typed document. Data
    // columns still come from measurements.cpp over the legacy view (O4 changes in C2).
    QJsonArray tracks;
    for (const auto& object : document.objects())
    {
        if (object.role != motrack::model::Role::Track || object.state != motrack::model::ObjectState::Live)
        {
            continue;
        }
        if (const auto* mass = std::get_if<motrack::model::PointMassState>(object.value.get()))
        {
            QJsonArray steps;
            mass->marks.forEach([&](std::int32_t frame, const motrack::model::FrameElement<motrack::model::Mark>& mark)
                                { steps.append(QJsonObject{{"frame", frame}, {"position", statePoint(mark.value.x, mark.value.y)}}); });
            const auto found = std::ranges::find(project.pointMasses, object.id.value, &motrack::PointMass::id);
            if (found == project.pointMasses.end())
            {
                throw motrack::ProjectError("Typed point mass is not in the legacy view.");
            }
            const auto index = static_cast<std::size_t>(found - project.pointMasses.begin());
            tracks.append(QJsonObject{{"class", POINT_MASS_CLASS},
                                      {"name", QString::fromStdString(motrack::model::loadedName(mass->name))},
                                      {"properties", saverTree(*object.value)},
                                      {"steps", steps},
                                      {"data", pointMassData(project, index)}});
        }
        else if (const auto* vector = std::get_if<motrack::model::VectorState>(object.value.get()))
        {
            QJsonArray steps;
            vector->samples.forEach(
                [&](std::int32_t frame, const motrack::model::FrameElement<motrack::model::VectorSample>& element)
                {
                    const auto& sample = element.value;
                    steps.append(QJsonObject{{"frame", frame},
                                             {"tail", statePoint(sample.xTail, sample.yTail)},
                                             {"tip", statePoint(sample.xTail + sample.xComponent, sample.yTail + sample.yComponent)},
                                             {"components", statePoint(sample.xComponent, sample.yComponent)}});
                });
            tracks.append(QJsonObject{{"class", VECTOR_CLASS},
                                      {"name", QString::fromStdString(motrack::model::loadedName(vector->name))},
                                      {"properties", saverTree(*object.value)},
                                      {"steps", steps}});
        }
    }
    panel.insert("tracks", tracks);
    return {{"schema_version", 1},
            {"producer", QJsonObject{{"kind", "motrack"}, {"supported_classes", QJsonArray{POINT_MASS_CLASS, VECTOR_CLASS}}}},
            {"panel", panel}};
}

/// The MoTrack side of oracle O6 (docs/tracker-document.md §5): applies an operations file (tests/model/command_json.hpp)
/// to the typed document of a Tracker file through one history and returns the state snapshot of the result, in the
/// schema of `--state`. An operation whose outcome differs from its `expect` fails the run.
QJsonObject applySnapshot(const QString& operationsPath, const std::filesystem::path& input)
{
    auto document = readTrackerProjectWithParity(input).second;
    QFile file(operationsPath);
    if (!file.open(QIODevice::ReadOnly))
    {
        throw motrack::ProjectError("Could not read the operations file.");
    }
    QJsonParseError parsed{};
    const auto json = QJsonDocument::fromJson(file.readAll(), &parsed);
    if (parsed.error != QJsonParseError::NoError || !json.isObject() || json["schema_version"].toInt() != 1 ||
        !json["operations"].isArray())
    {
        throw motrack::ProjectError("Expected an operations file of schema version 1.");
    }
    motrack::model::DocumentHistory history;
    const auto operations = json["operations"].toArray();
    for (qsizetype index = 0; index < operations.size(); ++index)
    {
        const auto operation = operations[index].toObject();
        const auto expect = operation["expect"].toString("applied");
        if (expect != "applied" && expect != "refused")
        {
            throw motrack::ProjectError("Operation " + std::to_string(index) + " expects neither applied nor refused.");
        }
        const auto result = operation.contains("undo")   ? history.undo(document)
                            : operation.contains("redo") ? history.redo(document)
                                                         : history.apply(document, motrack::test::decodeCommand(operation));
        if (result.has_value() != (expect == "applied"))
        {
            throw motrack::ProjectError("Operation " + std::to_string(index) +
                                        (result ? " applied but was expected to be refused." : " was refused: " + result.error().message));
        }
    }
    return stateSnapshot(document);
}

/// Summarizes one experiment prepared through the desktop open path, without measurements.
QJsonObject openedExperiment(const motrack::WorkspaceDocument& document)
{
    QJsonArray unsupported;
    for (const auto& type : motrack::test::reduced(document.project).unsupportedTrackTypes)
    {
        unsupported.append(QString::fromStdString(type));
    }
    return {{"member", document.archiveMember ? QJsonValue(QString::fromStdString(*document.archiveMember)) : QJsonValue::Null},
            {"source_version", QString::fromStdString(motrack::test::reduced(document.project).version)},
            {"point_masses", static_cast<qint64>(motrack::test::reduced(document.project).pointMasses.size())},
            {"vectors", static_cast<qint64>(motrack::test::reduced(document.project).vectors.size())},
            {"unsupported_tracks", unsupported},
            {"media_references", static_cast<qint64>(motrack::test::reduced(document.project).clip.mediaReferences.size())},
            {"movie", document.movie},
            {"movie_frames", static_cast<qint64>(document.movieFrameTimes.size())}};
}

/// Opens a .trk, .trz or .zip exactly as the workspace does (bounded archive reader, every archive member,
/// media resolution and movie indexing), then reports what was prepared. Rejection exits nonzero.
void appendOpened(QJsonArray& experiments, const motrack::PreparedWorkspaceInput& prepared)
{
    if (prepared.group)
    {
        for (const auto id : prepared.group->memberIds())
        {
            experiments.append(openedExperiment(prepared.group->document(id)));
        }
    }
    else
    {
        experiments.append(openedExperiment(prepared.document->document));
    }
}

QJsonObject openSnapshot(const QString& path)
{
    auto prepared = motrack::prepareWorkspaceInput(path);
    QJsonArray experiments;
    if (!prepared.tabset)
    {
        appendOpened(experiments, prepared);
        return {{"experiments", experiments}};
    }
    // A tabset opens each file it lists, as the workspace does but without asking to locate missing files.
    QStringList problems;
    for (const auto& item : *prepared.tabset)
    {
        const auto listed = QString::fromStdString(item.entry.relative);
        if (item.status == motrack::TabsetItemStatus::Duplicate)
        {
            continue;
        }
        if (item.status != motrack::TabsetItemStatus::Resolved)
        {
            problems.push_back(listed + (item.status == motrack::TabsetItemStatus::Missing ? ": not found" : ": not opened"));
            continue;
        }
        try
        {
            appendOpened(experiments,
                         motrack::isWorkspaceProjectPath(item.file) ? motrack::prepareWorkspaceInput(item.file)
                                                                    : motrack::prepareWorkspaceMediaFile(item.file));
        }
        catch (const motrack::ProjectError& error)
        {
            problems.push_back(listed + ": " + QString::fromUtf8(error.what()));
        }
    }
    if (experiments.isEmpty())
    {
        throw motrack::ProjectError("No file listed in this Tracker tabset could be opened" +
                                    (problems.isEmpty() ? std::string(".") : " (" + problems.front().toStdString() + ")."));
    }
    return {{"experiments", experiments}, {"tabset_problems", QJsonArray::fromStringList(problems)}};
}

/// Where the native route of each export is reported (MOTRACK_NATIVE_ROUTE_REPORT); `corpus.py roundtrip` reads it.
QString& nativeRouteReport()
{
    static QString path;
    return path;
}

/// Whether the composition observer is installed, so that the second export of the native route can run without it:
/// each export is compared with the descriptor composition once.
bool& compositionObserved()
{
    static bool observed = false;
    return observed;
}

QString& compositionCommand();
void reportComposition(const motrack::detail::CompositionComparison& comparison);

void reportNativeRoute(bool exported)
{
    if (nativeRouteReport().isEmpty())
        return;
    const QJsonObject line{{"command", compositionCommand()}, {"exported", exported}, {"equal", true}};
    QFile file(nativeRouteReport());
    if (!file.open(QIODevice::WriteOnly | QIODevice::Append) || file.write(QJsonDocument(line).toJson(QJsonDocument::Compact) + '\n') < 0)
        throw motrack::ProjectError("Could not write the native route report.");
}

std::optional<QByteArray> exportedBytes(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return std::nullopt;
    return file.readAll();
}

void saveAndRecoverPair(const QString& path, const motrack::WorkspaceDocument& document, const QString& mediaPath)
{
    std::atomic_bool cancelled{false};
    const auto partial =
        motrack::writePairedDocuments(path,
                                      document,
                                      mediaPath,
                                      &cancelled,
                                      [&cancelled](auto state) { cancelled = state == motrack::PairedSaveProgress::StandardSaved; });
    if (partial.status != motrack::PairedSaveStatus::RecoveryRequired || !partial.standardCurrent || partial.nativeCurrent ||
        partial.recoveryPath.isEmpty())
        throw motrack::ProjectError("Paired corpus save did not retain the interrupted standard/native pair.");
    const auto recovered = motrack::recoverPairedDocuments(partial.recoveryPath);
    if (recovered.status != motrack::PairedSaveStatus::Saved || !recovered.standardCurrent || !recovered.nativeCurrent ||
        QFileInfo::exists(partial.recoveryPath))
        throw motrack::ProjectError("Paired corpus recovery did not complete both outputs.");
    auto expected = document;
    motrack::rebaseWorkspaceMedia(expected, mediaPath, recovered.nativePath);
    const auto reopened = reopenNative(recovered.nativePath);
    if (reopened.project != expected.project || reopened.archiveMember != expected.archiveMember || !motrack::test::source(reopened) ||
        !motrack::test::source(expected) || motrack::test::requiredSource(reopened).xml != motrack::test::requiredSource(expected).xml ||
        reopened.movie != expected.movie || reopened.movieFrameTimes != expected.movieFrameTimes ||
        reopened.alignMovieToClip != expected.alignMovieToClip || reopened.useDisplayOrientation != expected.useDisplayOrientation)
        throw motrack::ProjectError("Recovered native companion changed the edited project or original source.");
    // O5, native route: the pair's native companion is version 7. Reopened, it exports what the pair's standard file
    // holds, written beside it so that linked media keep their relative references.
    const auto standard = exportedBytes(path);
    const QFileInfo destination(path);
    const auto again = destination.dir().filePath(destination.completeBaseName() + ".native-route." + destination.suffix());
    if (compositionObserved())
        motrack::detail::setCompositionObserver(nullptr);
    if (reopened.archivePayload && reopened.archiveMember)
        motrack::writeTrackerArchiveDocument(again, reopened);
    else
        motrack::writeTrackerDocument(again, reopened, recovered.nativePath);
    if (compositionObserved())
        motrack::detail::setCompositionObserver(&reportComposition);
    if (!standard || exportedBytes(again) != standard)
        throw motrack::ProjectError("The export after reopening the pair's native version-7 companion differs from the pair's export.");
    if (!QFile::remove(again))
        throw motrack::ProjectError("Could not remove the native route's export.");
    reportNativeRoute(true);
}

void editMovieCalibration(motrack::WorkspaceDocument& document, motrack::TrackEdits& edits)
{
    const auto before = motrack::test::reduced(document.project);
    if (!edits.setCoordinateAxes(document.project, {.frame = 1, .originX = 10, .originY = 18, .positiveX = 10, .positiveY = 10}) ||
        !edits.calibrateDistance(document.project, {.frame = 2, .imageDeltaX = 8, .imageDeltaY = 0, .knownLength = 2, .unit = "cm"}))
        throw motrack::ProjectError("Could not calibrate the movie reference.");
    const auto edited = motrack::test::reduced(document.project);
    if (!edits.undo(document.project) || !edits.undo(document.project) || motrack::test::reduced(document.project) != before ||
        !edits.redo(document.project) || !edits.redo(document.project) || motrack::test::reduced(document.project) != edited)
        throw motrack::ProjectError("Movie calibration history did not preserve the experiment.");
}

void editKeyedMovieCalibration(motrack::WorkspaceDocument& document, motrack::TrackEdits& edits)
{
    const auto before = motrack::test::reduced(document.project);
    if (!edits.calibrateDistance(document.project, {.frame = 2, .imageDeltaX = 8, .imageDeltaY = 0, .knownLength = 1, .unit = "cm"}) ||
        !edits.setCoordinateAxes(document.project, {.frame = 2, .originX = 12, .originY = 16, .positiveX = 20, .positiveY = 16}) ||
        !edits.setCoordinateAxes(document.project, {.frame = 1, .originX = 6, .originY = 14, .positiveX = 6, .positiveY = 22}))
        throw motrack::ProjectError("Could not edit keyed movie calibration.");
    const auto edited = motrack::test::reduced(document.project);
    for (int index = 0; index < 3; ++index)
        if (!edits.undo(document.project))
            throw motrack::ProjectError("Could not undo keyed movie calibration.");
    if (motrack::test::reduced(document.project) != before)
        throw motrack::ProjectError("Undo changed the original keyed movie project.");
    for (int index = 0; index < 3; ++index)
        if (!edits.redo(document.project))
            throw motrack::ProjectError("Could not redo keyed movie calibration.");
    if (motrack::test::reduced(document.project) != edited)
        throw motrack::ProjectError("Redo changed the edited keyed movie project.");
}

QJsonValue ospText(std::string_view text)
{
    return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
}

/// Double.doubleToLongBits: every NaN has the canonical bits.
QString ospDoubleBits(double value)
{
    const auto bits = std::isnan(value) ? std::uint64_t{0x7ff8000000000000} : std::bit_cast<std::uint64_t>(value);
    return QStringLiteral("%1").arg(bits, 16, 16, QLatin1Char('0'));
}

QJsonValue ospCompact(const motrack::osp::CompactArray& array)
{
    using Kind = motrack::osp::CompactArray::Kind;
    QJsonArray values;
    switch (array.kind)
    {
    case Kind::Null:
        return QJsonValue::Null;
    case Kind::Int:
        for (const auto value : array.ints)
            values.append(value);
        break;
    case Kind::Double:
        for (const auto value : array.doubles)
            values.append(ospDoubleBits(value));
        break;
    case Kind::Boolean:
        for (const auto value : array.booleans)
            values.append(static_cast<bool>(value));
        break;
    case Kind::Nested:
        for (const auto& row : array.rows)
            values.append(ospCompact(row));
        break;
    }
    return values;
}

QJsonObject ospObject(const motrack::osp::Source& source, motrack::osp::NodeId id, bool root);

/// One property in the O1 dump schema shared with tools/reference/XmlControlDump.java (docs/osp-xmlcontrol.md).
QJsonObject ospProperty(const motrack::osp::Source& source, motrack::osp::NodeId id)
{
    using motrack::osp::PropertyType;
    const auto& node = source.node(id);
    QJsonObject result{{"name", node.name ? ospText(*node.name) : QJsonValue::Null},
                       {"type", ospText(motrack::osp::propertyTypeName(node.type))}};
    switch (node.type)
    {
    case PropertyType::Array:
    case PropertyType::Collection:
    {
        result["class"] = ospText(node.className);
        QJsonArray elements;
        for (const auto child : node.children)
            elements.append(ospProperty(source, child));
        result["elements"] = elements;
        if (node.type == PropertyType::Array && motrack::osp::isPrimitiveArrayClass(node.className) && !node.children.empty())
        {
            const auto& first = source.node(node.children.front());
            if (first.name == "array" && motrack::osp::isTextType(first.type))
            {
                const auto compact = motrack::osp::parseCompactArray(first.content, node.className);
                result["compact"] = compact ? ospCompact(*compact) : QJsonValue::Null;
            }
        }
        break;
    }
    case PropertyType::Object:
        result["object"] = node.children.empty() ? QJsonValue::Null : QJsonValue(ospObject(source, node.children.front(), false));
        break;
    default:
    {
        result["content"] = ospText(node.content);
        const motrack::osp::PropertyView property(source, id);
        if (node.type == PropertyType::Int)
        {
            const auto value = property.intValue();
            result["int"] = value ? QJsonValue(*value) : QJsonValue::Null;
        }
        else if (node.type == PropertyType::Double)
        {
            const auto value = property.doubleValue();
            result["double"] = value ? QJsonValue(ospDoubleBits(*value)) : QJsonValue::Null;
        }
        else if (node.type == PropertyType::Boolean)
        {
            result["boolean"] = *property.booleanValue();
        }
        else if (node.type == PropertyType::String)
        {
            const auto value = property.stringValue();
            result["string"] = value ? ospText(*value) : QJsonValue::Null;
        }
        break;
    }
    }
    return result;
}

QJsonObject ospObject(const motrack::osp::Source& source, motrack::osp::NodeId id, bool root)
{
    const auto& node = source.node(id);
    QJsonObject result{{"class", ospText(node.className)}};
    if (root)
        result["version"] = node.version ? ospText(*node.version) : QJsonValue::Null;
    QJsonArray properties;
    for (const auto child : node.children)
        properties.append(ospProperty(source, child));
    result["properties"] = properties;
    return result;
}

/// Oracles O1/O2 for one document: dumps MoTrack's OSP tree and requires an unedited render to be byte-identical.
QJsonObject ospDump(const std::filesystem::path& input)
{
    std::ifstream stream(input, std::ios::binary);
    if (!stream)
        throw motrack::ProjectError("Could not open the OSP document.");
    std::string bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    QJsonObject report{{"schema", "motrack.osp-xmlcontrol-dump/1"}};
    motrack::osp::ParseLimits limits;
    auto source = motrack::osp::parse(bytes, limits);
    if (!source && source.error().code == motrack::osp::ParseError::Code::Truncated)
    {
        // Deliberate difference (#243): MoTrack refuses what OSP loads partially. The partial tree is still
        // dumped so that O1 checks it; the runner requires the rejection to be a registered difference.
        report["motrack_rejects"] = "truncated";
        limits.acceptTruncated = true;
        source = motrack::osp::parse(bytes, limits);
    }
    report["read"] = source.has_value();
    if (!source)
    {
        const auto message = "MoTrack OSP reader: " + source.error().message + " (line " + std::to_string(source.error().line) + ")\n";
        std::fputs(message.c_str(), stderr);
        return report;
    }
    const auto rendered = motrack::osp::render(**source, motrack::osp::Patch(**source), limits);
    if (!rendered || *rendered != bytes)
        throw motrack::ProjectError("O2 failed: an unedited render does not reproduce the document byte for byte.");
    report["root"] = ospObject(**source, (*source)->root(), true);
    return report;
}

/// One resource in the library oracle schema shared with tools/reference/LibraryDump.java
/// (docs/library-collections.md). `lineage` ends with the resource.
QJsonObject libraryResource(std::vector<const motrack::library::Resource*>& lineage)
{
    namespace library = motrack::library;
    const auto& resource = *lineage.back();
    const auto optionalText = [](const std::optional<std::string>& text)
    {
        return text ? ospText(*text) : QJsonValue::Null;
    };
    QJsonObject result{{"class", resource.isCollection() ? "LibraryCollection" : "LibraryResource"},
                       {"name", ospText(resource.name)},
                       {"description", ospText(resource.description)},
                       {"base_path", ospText(resource.basePath)},
                       {"html_path", ospText(resource.htmlPath)},
                       {"target", ospText(resource.target)},
                       {"type", ospText(library::resourceTypeName(library::effectiveType(resource)))},
                       {"type_field", ospText(library::resourceTypeName(resource.type))},
                       {"thumbnail", optionalText(resource.thumbnail)},
                       {"absolute_target", ospText(library::absoluteTarget(lineage))},
                       {"absolute_html", ospText(library::absoluteHtmlPath(lineage))},
                       {"inherited_base", ospText(library::inheritedBasePath(lineage))},
                       {"external_html", library::hasExternalHtml(resource)}};
    QJsonArray metadata;
    for (const auto& item : resource.metadata)
        metadata.append(QJsonArray{ospText(item.key), ospText(item.value)});
    result["metadata"] = metadata;
    QJsonArray properties;
    for (const auto& [key, value] : resource.properties)
        properties.append(QJsonArray{ospText(key), optionalText(value)});
    result["properties"] = properties;
    if (resource.isCollection())
    {
        QJsonArray children;
        for (const auto& child : resource.children)
        {
            lineage.push_back(&child);
            children.append(libraryResource(lineage));
            lineage.pop_back();
        }
        result["resources"] = children;
    }
    return result;
}

QJsonValue libraryWritten(const motrack::library::Resource& resource)
{
    const auto written = motrack::library::writeCollection(resource);
    if (!written)
        throw motrack::ProjectError("MoTrack could not write the collection: " + written.error().message);
    return ospText(*written);
}

QJsonArray libraryStrings(const std::vector<std::optional<std::string>>& values)
{
    QJsonArray array;
    for (const auto& value : values)
        array.append(value ? ospText(*value) : QJsonValue::Null);
    return array;
}

QJsonObject libraryObject(const motrack::library::Library& library)
{
    const auto optionalText = [](const std::optional<std::string>& text)
    {
        return text ? ospText(*text) : QJsonValue::Null;
    };
    QJsonArray collections;
    for (const auto& entry : library.collections)
        collections.append(QJsonArray{ospText(entry.path), ospText(entry.name)});
    QJsonArray recent;
    for (const auto& path : library.recentlyOpened)
        recent.append(ospText(path));
    QJsonArray pathNames;
    for (const auto& [path, name] : library.pathNames)
        pathNames.append(QJsonArray{ospText(path), optionalText(name)});
    QJsonArray noSearch;
    for (const auto& path : library.noSearchPaths)
        noSearch.append(ospText(path));
    return {{"name", optionalText(library.name)},
            {"collections", collections},
            {"sublibrary_paths", libraryStrings(library.subLibraryPaths)},
            {"imported_library_paths", libraryStrings(library.importedLibraryPaths)},
            {"recently_opened", recent},
            {"path_names", pathNames},
            {"no_search_paths", noSearch},
            {"open_tabs", library.openTabs ? QJsonValue(libraryStrings(*library.openTabs)) : QJsonValue::Null},
            {"chooser_directory", optionalText(library.chooserDirectory)},
            {"cache", optionalText(library.cache)}};
}

/// The library oracle: MoTrack's view of a collection, Library or ComPADRE response in LibraryDump's schema.
/// ComPADRE responses use Tracker 6.3.5's selection (ComPadreMode::Tracker635) so that the dumps can be equal.
QJsonObject libraryDump(const QString& kind, const std::filesystem::path& input)
{
    namespace library = motrack::library;
    std::ifstream stream(input, std::ios::binary);
    if (!stream)
        throw motrack::ProjectError("Could not open the library document.");
    std::string bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    QJsonObject report{{"schema", "motrack.library-dump/1"}, {"kind", kind}};
    if (kind == "collection" || kind == "library")
    {
        const auto source = motrack::osp::parse(bytes);
        report["read"] = source.has_value();
        if (!source)
            return report;
        report["class"] = ospText((*source)->node((*source)->root()).className);
        if (kind == "collection")
        {
            const auto document = library::loadCollection(*source);
            report["loaded"] = document.has_value();
            if (!document)
                return report;
            // O2 for collections: saving an unedited document reproduces it byte for byte.
            const auto saved = library::saveCollection(*document);
            if (!saved)
                throw motrack::ProjectError("Saving an unedited collection failed: " + saved.error().message);
            if (*saved != bytes)
                throw motrack::ProjectError("Saving an unedited collection changed it.");
            std::vector<const library::Resource*> lineage{&document->root};
            report["root"] = libraryResource(lineage);
            report["written"] = libraryWritten(document->root);
            return report;
        }
        const auto document = library::loadLibrary(*source);
        report["loaded"] = document.has_value();
        if (!document)
            return report;
        const auto saved = library::saveLibrary(*document);
        if (!saved)
            throw motrack::ProjectError("Saving an unedited library failed: " + saved.error().message);
        if (*saved != bytes)
            throw motrack::ProjectError("Saving an unedited library changed it.");
        report["library"] = libraryObject(document->library);
        return report;
    }
    if (kind == "compadre-tree")
    {
        auto collection = library::makeCollection("tree");
        report["loaded"] = library::loadComPadreTree(collection, bytes);
        std::vector<const library::Resource*> lineage{&collection};
        report["root"] = libraryResource(lineage);
        report["written"] = libraryWritten(collection);
        return report;
    }
    if (kind == "compadre-records")
    {
        auto collection = library::makeCollection("records");
        library::setDescription(collection, "<p>Loading</p>");
        library::setTarget(collection, "&OSPSubject=1", {});
        library::ComPadreOptions options;
        options.mode = library::ComPadreMode::Tracker635;
        const auto result = library::loadComPadreRecords(
            collection, bytes, "https://www.compadre.org/osp/services/REST/osp_tracker.cfm?OSPType=Tracker&OSPSubject=1", options);
        report["records"] = static_cast<int>(result.records);
        report["completed"] = result.completed;
        report["success"] = result.success;
        std::vector<const library::Resource*> lineage{&collection};
        report["root"] = libraryResource(lineage);
        report["written"] = libraryWritten(collection);
        return report;
    }
    throw motrack::ProjectError("Unknown library dump kind.");
}
/// Where B2.3's comparison of each export with the descriptor composition is reported (MOTRACK_COMPOSE_REPORT), and the
/// probe command it belongs to.
QString& compositionReport()
{
    static QString path;
    return path;
}

QString& compositionCommand()
{
    static QString command;
    return command;
}

/// O5, native route (docs/tracker-document.md, "Oracles and tests"): the export of a document must equal the export of
/// the same document saved as native version 7 and reopened. `exportDocument` writes `output` for the document it is
/// given; it runs for `document` (the export before closing) and again for the reopened one, and the two must write the
/// same bytes, or refuse with the same message. The companion is saved beside `native`, so linked media keep their
/// relative references. A refusal is thrown again after both routes agree on it.
template <typename Export>
void exportOnBothRoutes(const motrack::WorkspaceDocument& document, const QString& native, const QString& output, Export exportDocument)
{
    std::optional<std::string> refusal;
    try
    {
        exportDocument(document);
    }
    catch (const motrack::ProjectError& error)
    {
        refusal = error.what();
    }
    const auto direct = exportedBytes(output);
    const auto companion = native + ".native-route.motrack";
    motrack::writeWorkspaceDocument(companion, document);
    const auto reopened = reopenNative(companion);
    if (!motrack::detail::sameTypedState(reopened.project, document.project))
        throw motrack::ProjectError("A native version-7 save and reopen changed the typed document.");
    std::optional<std::string> again;
    if (compositionObserved())
        motrack::detail::setCompositionObserver(nullptr);
    try
    {
        exportDocument(reopened);
    }
    catch (const motrack::ProjectError& error)
    {
        again = error.what();
    }
    if (compositionObserved())
        motrack::detail::setCompositionObserver(&reportComposition);
    if (!QFile::remove(companion))
        throw motrack::ProjectError("Could not remove the native route's companion.");
    if (again != refusal)
        throw motrack::ProjectError("After a native version-7 save and reopen the export " +
                                    (again ? "is refused (" + *again + ")" : std::string("is written")) + ", before closing it " +
                                    (refusal ? "was refused (" + *refusal + ")." : std::string("was written.")));
    if (exportedBytes(output) != direct)
        throw motrack::ProjectError("The export after a native version-7 save and reopen differs from the export before closing.");
    reportNativeRoute(!refusal);
    if (refusal)
        throw motrack::ProjectError(*refusal);
}

/// Appends one JSON line for every export of this run, which the writer composed with the descriptors (production) and
/// with B1's composition; `corpus.py compose-check` and `roundtrip` read them. The export itself is unchanged.
void reportComposition(const motrack::detail::CompositionComparison& comparison)
{
    const QJsonObject line{{"command", compositionCommand()},
                           {"exported", std::holds_alternative<std::string>(comparison.legacy)},
                           {"equivalent", comparison.equivalent()},
                           {"identical", comparison.identical()},
                           {"description", QString::fromStdString(comparison.describe())}};
    QFile file(compositionReport());
    if (!file.open(QIODevice::WriteOnly | QIODevice::Append) || file.write(QJsonDocument(line).toJson(QJsonDocument::Compact) + '\n') < 0)
        throw motrack::ProjectError("Could not write the composition report.");
}
} // namespace

int main(int argc, char** argv)
try
{
#if defined(_WIN32) && defined(_DEBUG)
    _CrtSetReportHook2(_CRT_RPTHOOK_INSTALL, reportCrtFailure);
#endif
    const QCoreApplication application(argc, argv);
    motrack::configureProcessLocale();
    const auto args = application.arguments();
    if (const auto report = qEnvironmentVariable("MOTRACK_COMPOSE_REPORT"); !report.isEmpty())
    {
        compositionReport() = report;
        compositionCommand() = args.size() > 1 ? args[1] : QString();
        compositionObserved() = true;
        motrack::detail::setCompositionObserver(&reportComposition);
    }
    if (const auto report = qEnvironmentVariable("MOTRACK_NATIVE_ROUTE_REPORT"); !report.isEmpty())
    {
        nativeRouteReport() = report;
        compositionCommand() = args.size() > 1 ? args[1] : QString();
    }
    if (args.size() >= 4 && args[1] == "--write-tabset")
    {
        // MoTrack's tabset writer, with paths relative to the destination's directory.
        const auto directory = QFileInfo(QFileInfo(args[2]).absoluteFilePath()).path();
        std::vector<motrack::TabsetEntry> entries;
        for (const auto& file : args.sliced(3))
            entries.push_back(motrack::tabsetEntry(QFileInfo(file).canonicalFilePath(), directory));
        if (const auto written = motrack::saveTrackerTabset(args[2], entries); !written)
            throw motrack::ProjectError(written.error());
        return EXIT_SUCCESS;
    }
    if (args.size() >= 4 && args[1] == "--save-tabset")
    {
        // Save tabset as… after its prompts: the window's file work (saveTrackerTabsetFiles) with the canonical
        // destination localProjectPath gives it, so an existing tabset at the destination is edited in place.
        std::vector<QString> files;
        for (const auto& file : args.sliced(3))
            files.push_back(QFileInfo(file).canonicalFilePath());
        const QFileInfo destination(args[2]);
        const auto folder = QFileInfo(destination.absolutePath()).canonicalFilePath();
        const auto tabset = folder.isEmpty() ? destination.absoluteFilePath() : QDir(folder).filePath(destination.fileName());
        const auto saved = motrack::saveTrackerTabsetFiles(tabset, files, QDir::currentPath());
        if (saved.status != motrack::TabsetSave::Status::Saved)
            throw motrack::ProjectError(saved.diagnostic.empty() ? std::string("The destination is not a tabset.") : saved.diagnostic);
        return EXIT_SUCCESS;
    }
    if (args.size() == 4 && args[1] == "--read-tabset")
    {
        QJsonArray items;
        for (const auto& item : motrack::expandTrackerTabset(args[2], QDir::currentPath()))
            items.push_back(
                QJsonObject{{"status", static_cast<int>(std::to_underlying(item.status))},
                            {"file", item.file},
                            {"member", item.member},
                            {"relative", QString::fromStdString(item.entry.relative)},
                            {"absolute", item.entry.absolute ? QJsonValue(QString::fromStdString(*item.entry.absolute)) : QJsonValue()}});
        QSaveFile output(args[3]);
        if (!output.open(QIODevice::WriteOnly) || output.write(QJsonDocument(items).toJson()) < 0 || !output.commit())
            throw motrack::ProjectError("Could not write the tabset report.");
        return EXIT_SUCCESS;
    }
    if (args.size() == 4 && args[1] == "--compose-scenarios")
    {
        // B2.3's corpus comparison: every edit of tests/compose_scenarios.hpp exported by B1's composition and by the
        // descriptor composition. A file B1 refuses to import reports no scenarios.
        QJsonArray scenarios;
        std::optional<motrack::ImportedTrackerProject> imported;
        QString refused;
        try
        {
            imported = motrack::readTrackerProject(motrack::toFilesystemPath(args[2]));
        }
        catch (const motrack::ProjectError& error)
        {
            refused = QString::fromStdString(error.what());
        }
        if (imported)
        {
            for (const auto& [scenario, route, comparison] :
                 motrack::test::compareScenarios(*imported, motrack::importTypedTracker(imported->source.xml)))
            {
                scenarios.append(QJsonObject{{"scenario", QString::fromUtf8(scenario.data(), static_cast<qsizetype>(scenario.size()))},
                                             {"route",
                                              route == motrack::LinkedMedia::None     ? "media-free"
                                              : route == motrack::LinkedMedia::Images ? "linked-images"
                                                                                      : "linked-movie"},
                                             {"exported", std::holds_alternative<std::string>(comparison.legacy)},
                                             {"equivalent", comparison.equivalent()},
                                             {"identical", comparison.identical()},
                                             {"description", QString::fromStdString(comparison.describe())}});
            }
        }
        const auto bytes =
            QJsonDocument(QJsonObject{{"imported", imported.has_value()}, {"refused", refused}, {"scenarios", scenarios}}).toJson();
        QSaveFile output(args[3]);
        if (!output.open(QIODevice::WriteOnly) || output.write(bytes) != bytes.size() || !output.commit())
            throw motrack::ProjectError("Could not write the composition comparison.");
        return 0;
    }
    if (args.size() == 5 && args[1] == "--apply")
    {
        const auto bytes = QJsonDocument(applySnapshot(args[2], motrack::toFilesystemPath(args[3]))).toJson();
        QSaveFile output(args[4]);
        if (!output.open(QIODevice::WriteOnly) || output.write(bytes) != bytes.size() || !output.commit())
            throw motrack::ProjectError("Could not write corpus snapshot.");
        return 0;
    }
    if (args.size() == 4 && args[1] == "--osp-dump")
    {
        const auto input = motrack::toFilesystemPath(args[2]);
        const auto bytes = QJsonDocument(ospDump(input)).toJson(QJsonDocument::Compact);
        QSaveFile output(args[3]);
        if (!output.open(QIODevice::WriteOnly) || output.write(bytes) != bytes.size() || !output.commit())
            throw motrack::ProjectError("Could not write the OSP dump.");
        return 0;
    }
    if (args.size() == 5 && args[1] == "--library-dump")
    {
        const auto input = motrack::toFilesystemPath(args[3]);
        const auto bytes = QJsonDocument(libraryDump(args[2], input)).toJson(QJsonDocument::Compact);
        QSaveFile output(args[4]);
        if (!output.open(QIODevice::WriteOnly) || output.write(bytes) != bytes.size() || !output.commit())
            throw motrack::ProjectError("Could not write the library dump.");
        return 0;
    }
    if (args.size() == 4 && args[1] == "--save-mass")
    {
        // Another running MoTrack that opens a native project, edits it and saves it to the same file.
        auto document = motrack::readWorkspaceDocument(args[2]);
        motrack::TrackEdits edits;
        if (!edits.setPointMassValue(document.project, 0, args[3].toDouble()) || !motrack::writeNativeDocument(args[2], document).saved)
            throw motrack::ProjectError("Could not edit and save the project.");
        return 0;
    }
    if (args.size() == 4 && args[1] == "--interrupt-paired-save")
    {
        // Run only as a short-lived test child: simulate abrupt process loss without destructors.
        // The input is standalone, so the recovery files are the only owned temporary artifacts.
        const auto document = motrack::importTrackerDocument(args[2]);
        const auto result = motrack::writePairedDocuments(args[3],
                                                          document,
                                                          args[2],
                                                          nullptr,
                                                          [](auto state)
                                                          {
                                                              if (state == motrack::PairedSaveProgress::StandardSaved)
                                                                  std::_Exit(0);
                                                          });
        throw motrack::ProjectError("Interruption probe did not reach the first commit: " + result.diagnostic.toStdString());
    }
    if (args.size() == 3 && args[1] == "--drive-report")
    {
        return motrack::test::reportDrive(args[2]);
    }
    if (args.size() == 8 && args[1] == "--interrupt-native-save")
    {
        // As above: a process that ends at one moment of replacing a version-8 file. Nothing of it runs afterwards.
        const int moment = args[5].toInt();
        motrack::test::HookedCalls calls;
        if (args[7] == "older")
        {
            calls.likeWindows = true;
            calls.answer = [](const motrack::test::CallEvent& event)
            {
                return event.call == motrack::test::Call::Rename
                           ? std::optional(motrack::test::HookedCalls::failure(motrack::detail::CallResult::NotSupported))
                           : std::nullopt;
            };
        }
        // With "wait", it stops there until it is killed, or until its input ends.
        const auto stop = [moment, waits = args[6] == "wait"](const motrack::test::CallEvent& event)
        {
            if (event.number == moment)
            {
                if (waits)
                {
                    std::puts("ready");
                    std::fflush(stdout);
                    std::ignore = std::getchar();
                }
                std::_Exit(0);
            }
        };
        (args[6] == "before" ? calls.before : calls.after) = stop;
        motrack::NativeSaveOptions options;
        options.writing.checkLocal = [](int, const QString&, QFileDevice&)
        {
            return motrack::LocalMediaAnswer::Same;
        };
        options.expectation.nameChosen = true;
        if (args[6] == "writing")
        {
            // Here, the moment is a number of bytes.
            calls.before = {};
            calls.after = {};
            options.writing.progress = [moment](qint64 done, qint64)
            {
                if (done >= moment)
                    std::_Exit(0);
            };
        }
        const auto report = motrack::detail::saveNativeFile(
            motrack::test::smallSave(args[2], motrack::LocalMedia{.path = args[3]}, args[4]), options, {}, calls);
        // The test asks for moments until there are none left.
        return report.outcome == motrack::NativeSaveOutcome::Saved ? 3 : 1;
    }
    if (args.size() == 3 && args[1] == "--hold-leftover")
    {
        // Another MoTrack that has the first leftover of a project open as a copy.
        const auto found = motrack::findLeftovers(args[2]);
        if (found.files.empty())
            throw motrack::ProjectError("There is no leftover.");
        const auto held = motrack::holdLeftover(args[2], found.files.front());
        if (!held)
            throw motrack::ProjectError("Could not hold the leftover: " + held.error().message);
        std::puts("ready");
        std::fflush(stdout);
        std::ignore = std::getchar();
        return 0;
    }
    if (args.size() == 4 && args[1].startsWith("--export-media-vectors-"))
    {
        const auto mode = args[1].sliced(QStringLiteral("--export-media-vectors-").size());
        const auto kind = mode.section('-', 0, 0);
        const auto route = mode.section('-', 1, 1);
        const auto scenario = mode.section('-', 2);
        const bool movie = kind == "movie";
        const bool archive = route == "archive" || route == "paired";
        const bool packaged = route == "packaged";
        if ((kind != "movie" && kind != "images") || (route != "linked" && !archive && !packaged))
            throw motrack::ProjectError("Unknown media vector route.");
        QTemporaryDir temporary;
        const auto source = temporary.filePath(archive ? "input.trz" : "input.trk");
        const auto native = temporary.filePath("saved.motrack");
        const QDir originalDirectory(QFileInfo(args[2]).absolutePath());
        const auto mediaDirectory = QDir(QFileInfo(args[3]).absolutePath()).filePath(QString::fromUtf8("media é & vectors"));
        if (!temporary.isValid() || !QFile::copy(args[2], source))
            throw motrack::ProjectError("Could not prepare media vector round trip.");
        motrack::WorkspaceDocument document;
        std::shared_ptr<motrack::TrackerArchive> payload;
        QString moviePath;
        QStringList copiedMedia;
        if (archive)
        {
            payload = std::make_shared<motrack::TrackerArchive>(motrack::TrackerArchive::open(source));
            if (payload->projects() != QStringList{"experiment.trk", "second.trk"})
                throw motrack::ProjectError("Expected both vector archive experiments.");
            document = motrack::importTrackerDocument(payload->projectPath("experiment.trk"));
            payload->resolveMedia(document.project, "experiment.trk");
            document.archivePayload = payload;
            document.archiveMember = "experiment.trk";
            moviePath = QDir(payload->root()).filePath("constant-rate.mov");
        }
        else
        {
            document = motrack::importTrackerDocument(source);
            if (!QDir().mkdir(mediaDirectory))
                throw motrack::ProjectError("Could not prepare vector media relocation.");
            auto references = document.project.media().references;
            for (auto& reference : references)
            {
                const auto original = originalDirectory.filePath(QString::fromStdString(reference));
                const auto copy = QDir(mediaDirectory).filePath(QFileInfo(original).fileName());
                if (!QFile::copy(original, copy))
                    throw motrack::ProjectError("Could not relocate vector media.");
                copiedMedia.append(copy);
                reference = QDir(temporary.path()).relativeFilePath(copy).toStdString();
            }
            document.project = motrack::model::resolveArchiveMedia(std::move(document.project), std::move(references));
            moviePath = QDir(mediaDirectory).filePath("constant-rate.mov");
        }
        if (movie)
        {
            const std::atomic_bool cancelled{false};
            const auto index = motrack::buildMovieIndex(moviePath, motrack::VideoOrientation::Encoded, cancelled);
            if (index.frameCount != 4 || index.frameTimes != std::vector<double>{0.0, 0.125, 0.25, 0.375})
                throw motrack::ProjectError("Media vector movie timing differs from the independent reference.");
            document.movie = true;
            document.alignMovieToClip = true;
            document.movieFrameTimes = index.frameTimes;
            motrack::test::changeProject(document,
                                         [&](motrack::LegacyProject& project) { project.clip.sourceFrameCount = index.frameCount; });
        }
        motrack::TrackEdits edits;
        editMediaVectors(document.project, edits, scenario);
        motrack::writeWorkspaceDocument(native, document);
        const auto expectedProject = motrack::legacyProject(document.project);
        document = {};
        payload.reset();
        if (!QFile::remove(source))
            throw motrack::ProjectError("Could not remove original media vector project.");
        document = reopenNative(native);
        if (motrack::legacyProject(document.project) != expectedProject)
            throw motrack::ProjectError("Native reopen changed the edited media vectors.");
        if (route == "paired")
            saveAndRecoverPair(args[3], document, native);
        else if (archive)
            exportOnBothRoutes(document,
                               native,
                               args[3],
                               [&](const motrack::WorkspaceDocument& saved) { motrack::writeTrackerArchiveDocument(args[3], saved); });
        else if (packaged)
        {
            if (movie)
                exportOnBothRoutes(document,
                                   native,
                                   args[3],
                                   [&](const motrack::WorkspaceDocument& saved)
                                   { motrack::writeTrackerMoviePackage(args[3], saved, native); });
            else
                exportOnBothRoutes(document,
                                   native,
                                   args[3],
                                   [&](const motrack::WorkspaceDocument& saved)
                                   { motrack::writeTrackerImagePackage(args[3], saved, native); });
            for (const auto& path : copiedMedia)
                if (!QFile::remove(path))
                    throw motrack::ProjectError("Could not remove external packaged vector media.");
            if (!QDir().rmdir(mediaDirectory))
                throw motrack::ProjectError("Could not remove vector media directory.");
        }
        else
            exportOnBothRoutes(document,
                               native,
                               args[3],
                               [&](const motrack::WorkspaceDocument& saved) { motrack::writeTrackerDocument(args[3], saved, native); });
        return 0;
    }
    if (args.size() == 4 && (args[1] == "--export-archive-group-forward" || args[1] == "--export-archive-group-reverse"))
    {
        QTemporaryDir temporary;
        const auto source = temporary.filePath("original.trz");
        const auto relocated = temporary.filePath(QString::fromUtf8("réouverture"));
        if (!temporary.isValid() || !QDir().mkdir(relocated) || !QFile::copy(args[2], source))
            throw motrack::ProjectError("Could not prepare the multi-member archive round trip.");
        auto initialInput = motrack::prepareWorkspaceInput(source);
        if (!initialInput.group)
            throw motrack::ProjectError("Expected a prepared archive group.");
        auto initialGroup = initialInput.group->prepareSave().snapshot;
        auto payload = initialGroup.archive;
        const QStringList members{"experiment.trk", "second.trk"};
        if (payload->projects() != members)
            throw motrack::ProjectError("Expected both independently pinned archive experiments.");
        std::vector<motrack::LegacyProject> expected;
        std::optional<motrack::ArchiveGroup> nativeGroup;
        for (int i = 0; i < members.size(); ++i)
        {
            auto document = initialGroup.members[static_cast<std::size_t>(i)].document;
            if (motrack::test::reduced(document.project).clip.mediaReferences == std::vector<std::string>{"constant-rate.mov"})
            {
                if (!document.movie || !document.alignMovieToClip || motrack::test::reduced(document.project).clip.sourceFrameCount != 4 ||
                    document.movieFrameTimes != std::vector<double>{0.0, 0.125, 0.25, 0.375})
                    throw motrack::ProjectError("Multi-member movie timing differs from the independent reference.");
            }
            motrack::TrackEdits edits;
            if (!edits.setPointMassValue(document.project, 0, i == 0 ? 5.0 : 7.0) ||
                !edits.markPointMass(document.project, 0, {.frame = 1, .x = 8.0 + i, .y = 12.0 - i}) || !edits.undo(document.project) ||
                !edits.redo(document.project))
                throw motrack::ProjectError("Could not edit both archived experiments.");
            expected.push_back(motrack::legacyProject(document.project));
            if (nativeGroup)
                (void)motrack::appendArchiveGroupDocument(*nativeGroup, document);
            else
                nativeGroup = motrack::makeArchiveGroup(document);
            const auto native = temporary.filePath(QString("saved-%1.motrack").arg(i));
            motrack::writeWorkspaceDocument(native, document);
            if (!QFile::copy(native, QDir(relocated).filePath(QFileInfo(native).fileName())) || !QFile::remove(native))
                throw motrack::ProjectError("Could not relocate the native archive companions.");
        }
        if (!nativeGroup)
            throw motrack::ProjectError("Expected a shared native archive group.");
        const auto groupId = nativeGroup->id;
        const auto originalDigest = nativeGroup->archive->sourceDigest();
        std::vector<QUuid> documentIds;
        documentIds.reserve(nativeGroup->members.size());
        for (const auto& member : nativeGroup->members)
            documentIds.push_back(member.id);
        const auto originalGroupPath = temporary.filePath("saved-group.motrack");
        const auto relocatedGroupPath = QDir(relocated).filePath("shared-group.motrack");
        motrack::writeArchiveGroup(originalGroupPath, *nativeGroup);
        if (!QFile::copy(originalGroupPath, relocatedGroupPath) || !QFile::remove(originalGroupPath))
            throw motrack::ProjectError("Could not relocate the shared native archive group.");
        const auto originalExtraction = payload->root();
        nativeGroup.reset();
        initialGroup = {};
        initialInput = {};
        payload.reset();
        if (QFileInfo::exists(originalExtraction))
            throw motrack::ProjectError("Original archive extraction remained owned before native reopen.");
        if (!QFile::remove(source))
            throw motrack::ProjectError("Could not remove the original multi-member archive.");
        std::vector<motrack::WorkspaceDocument> documents;
        for (std::size_t i = 0; i < expected.size(); ++i)
        {
            auto document = reopenNative(QDir(relocated).filePath(QString("saved-%1.motrack").arg(i)));
            if (motrack::test::reduced(document.project) != expected[i])
                throw motrack::ProjectError("Native reopen changed an edited archive experiment.");
            documents.push_back(std::move(document));
        }
        if (args[1].endsWith("-reverse"))
            std::ranges::reverse(documents);
        motrack::writeTrackerArchiveDocuments(args[3], documents);
        QFile separateExport(args[3]);
        if (!separateExport.open(QIODevice::ReadOnly) || separateExport.size() > motrack::MAX_TRACKER_ARCHIVE_BYTES)
            throw motrack::ProjectError("Could not check the independent-companion export.");
        const auto separateBytes = separateExport.readAll();
        if (separateExport.error() != QFileDevice::NoError)
            throw motrack::ProjectError("Could not read the independent-companion export.");
        separateExport.close();
        documents.clear();
        for (std::size_t i = 0; i < expected.size(); ++i)
            if (!QFile::remove(QDir(relocated).filePath(QString("saved-%1.motrack").arg(i))))
                throw motrack::ProjectError("Could not remove the independent native companions.");
        auto reopened = reopenGroup(relocatedGroupPath);
        if (reopened.id != groupId || reopened.archive->sourceDigest() != originalDigest || reopened.members.size() != expected.size())
            throw motrack::ProjectError("Native group reopen changed its identity or immutable source.");
        for (std::size_t i = 0; i < expected.size(); ++i)
        {
            const auto& member = reopened.members[i];
            if (member.id != documentIds[i] || member.member != members[static_cast<qsizetype>(i)].toStdString() ||
                motrack::test::reduced(member.document.project) != expected[i] || member.document.archivePayload != reopened.archive)
                throw motrack::ProjectError("Native group reopen changed an experiment or its shared ownership.");
            documents.push_back(member.document);
        }
        if (args[1].endsWith("-reverse"))
            std::ranges::reverse(documents);
        motrack::writeTrackerArchiveDocuments(args[3], documents);
        QFile groupedExport(args[3]);
        if (!groupedExport.open(QIODevice::ReadOnly) || groupedExport.readAll() != separateBytes ||
            groupedExport.error() != QFileDevice::NoError)
            throw motrack::ProjectError("Shared native persistence changed the independently verified archive export.");
        groupedExport.close();
        // The native route of the group: the members exported from their own version-7 companions, and again after the
        // version-7 group envelope was reopened, give the same archive.
        reportNativeRoute(true);
        if (args[1].endsWith("-reverse"))
            std::ranges::reverse(reopened.members);
        std::atomic_bool cancelled{false};
        const auto partial = motrack::writePairedArchiveGroup(
            args[3], reopened, &cancelled, [&](auto state) { cancelled = state == motrack::PairedSaveProgress::StandardSaved; });
        if (partial.status != motrack::PairedSaveStatus::RecoveryRequired || !partial.standardCurrent || partial.nativeCurrent)
            throw motrack::ProjectError("Expected an interrupted shared-group pair after standard saving.");
        documents.clear();
        reopened = {};
        if (!QFile::remove(relocatedGroupPath))
            throw motrack::ProjectError("Could not remove the previous shared native group.");
        const auto recovered = motrack::recoverPairedDocuments(partial.recoveryPath, nullptr, {}, partial.transactionId);
        if (recovered.status != motrack::PairedSaveStatus::Saved || !recovered.standardCurrent || !recovered.nativeCurrent)
            throw motrack::ProjectError("Could not recover the complete shared archive group.");
        const auto recoveredGroup = reopenGroup(recovered.nativePath);
        if (recoveredGroup.id != groupId || recoveredGroup.archive->sourceDigest() != originalDigest ||
            recoveredGroup.members.size() != expected.size())
            throw motrack::ProjectError("Shared-group recovery changed its identity or immutable source.");
        for (std::size_t i = 0; i < recoveredGroup.members.size(); ++i)
        {
            const auto index = args[1].endsWith("-reverse") ? expected.size() - 1 - i : i;
            const auto& member = recoveredGroup.members[i];
            if (member.id != documentIds[index] || member.member != members[static_cast<qsizetype>(index)].toStdString() ||
                motrack::test::reduced(member.document.project) != expected[index] ||
                member.document.archivePayload != recoveredGroup.archive)
                throw motrack::ProjectError("Shared-group recovery changed an experiment or its owner.");
        }
        if (!groupedExport.open(QIODevice::ReadOnly) || groupedExport.readAll() != separateBytes ||
            groupedExport.error() != QFileDevice::NoError)
            throw motrack::ProjectError("Shared paired recovery changed the independently verified archive export.");
        groupedExport.close();
        auto prepared = motrack::prepareWorkspaceInput(recovered.nativePath);
        motrack::WorkspaceSession live;
        const auto opened = motrack::adoptWorkspaceInput(live, prepared);
        const auto liveId = opened.documents.front();
        const auto otherId = opened.documents.back();
        const auto tracking = live.beginJob(liveId, motrack::WorkspaceJob::AutoTrack);
        live.showDocument(otherId);
        live.hideDocument(otherId);
        live.cancelJobs(otherId);
        if (!live.accepts(tracking))
            throw motrack::ProjectError("Switching or closing another experiment invalidated the first experiment's job.");
        const auto staleRequest = live.beginSave(liveId);
        if (!staleRequest)
            throw motrack::ProjectError("Could not capture the workspace group save.");
        if (!live.history(liveId).setPointMassValue(
                live.project(liveId), 0, motrack::test::reduced(live.project(liveId)).pointMasses.front().mass + 1.0))
            throw motrack::ProjectError("Could not prepare an edit while the group snapshot was pending.");
        const auto staleSaved = motrack::writeWorkspacePair(*staleRequest, args[3]);
        if (live.completePairedSave(*staleRequest, staleSaved) != motrack::SaveOutcome::Stale || !live.isModified(opened.source) ||
            !live.history(liveId).undo(live.project(liveId)) || !live.isModified(opened.source))
            throw motrack::ProjectError("A stale group completion cleared a newer edit or its invalidated checkpoint.");
        const auto liveRequest = live.beginSave(otherId);
        if (!liveRequest)
            throw motrack::ProjectError("Could not capture the hidden experiment's complete group save.");
        const auto livePartial = motrack::writeWorkspacePair(
            *liveRequest,
            args[3],
            [&](auto state) { liveRequest->operation.cancelled->store(state == motrack::PairedSaveProgress::StandardSaved); });
        if (live.completePairedSave(*liveRequest, livePartial) != motrack::SaveOutcome::Partial || !live.isModified(opened.source))
            throw motrack::ProjectError("An interrupted live group was incorrectly marked saved.");
        const auto recoveryRequest = live.beginRecovery(liveId);
        if (!recoveryRequest || recoveryRequest->transaction != livePartial.transactionId)
            throw motrack::ProjectError("Workspace recovery did not capture the interrupted transaction.");
        const auto liveRecovery = motrack::recoverWorkspacePair(*recoveryRequest);
        if (live.completeRecovery(*recoveryRequest, liveRecovery) != motrack::SaveOutcome::Recovered || !live.isModified(opened.source) ||
            !live.recoveryPath(opened.source).isEmpty())
            throw motrack::ProjectError("Group recovery did not preserve the requirement for a fresh save.");
        const auto finalRequest = live.beginSave(otherId);
        if (!finalRequest)
            throw motrack::ProjectError("Could not capture the final workspace save.");
        const auto finalSaved = motrack::writeWorkspacePair(*finalRequest, args[3]);
        if (live.completePairedSave(*finalRequest, finalSaved) != motrack::SaveOutcome::Saved || live.isModified(opened.source) ||
            !live.accepts(tracking))
            throw motrack::ProjectError("Could not save the current complete group after recovery.");
        const auto finalGroup = reopenGroup(finalSaved.nativePath);
        if (finalGroup.id != recoveredGroup.id || finalGroup.members.size() != recoveredGroup.members.size())
            throw motrack::ProjectError("Live group coordination changed persisted membership.");
        for (std::size_t i = 0; i < finalGroup.members.size(); ++i)
            if (finalGroup.members[i].id != recoveredGroup.members[i].id ||
                motrack::test::reduced(finalGroup.members[i].document.project) !=
                    motrack::test::reduced(recoveredGroup.members[i].document.project))
                throw motrack::ProjectError("Live group coordination changed an independently checked experiment.");
        if (!groupedExport.open(QIODevice::ReadOnly) || groupedExport.readAll() != separateBytes ||
            groupedExport.error() != QFileDevice::NoError)
            throw motrack::ProjectError("Live group saving changed the independently verified archive export.");
        return 0;
    }
    if (args.size() == 4 &&
        (args[1] == "--export-archive-images" || args[1] == "--export-paired-archive-images" ||
         args[1] == "--export-multitab-archive-images" || args[1] == "--export-archive-image-clip" || args[1] == "--export-archive-movie" ||
         args[1] == "--export-archive-movie-clip" || args[1] == "--export-archive-movie-clip-single" ||
         args[1] == "--export-paired-archive-movie" || args[1] == "--export-archive-movie-calibration" ||
         args[1] == "--export-paired-archive-movie-calibration" || args[1] == "--export-archive-movie-keyed-calibration" ||
         args[1] == "--export-paired-archive-movie-keyed-calibration" || args[1].startsWith("--export-archive-movie-tracks-") ||
         args[1].startsWith("--export-paired-archive-movie-tracks-")))
    {
        const bool movie = args[1].contains("movie");
        QTemporaryDir temporary;
        const auto source = temporary.filePath("input.trz");
        const auto native = temporary.filePath("saved.motrack");
        if (!temporary.isValid() || !QFile::copy(args[2], source))
            throw motrack::ProjectError("Could not prepare archive round trip.");
        auto payload = std::make_shared<motrack::TrackerArchive>(motrack::TrackerArchive::open(source));
        const auto expected = movie || args[1] == "--export-multitab-archive-images" ? QStringList{"experiment.trk", "second.trk"}
                                                                                     : QStringList{"experiment.trk"};
        if (payload->projects() != expected)
            throw motrack::ProjectError("Expected the pinned archive experiment.");
        auto document = motrack::importTrackerDocument(payload->projectPath("experiment.trk"));
        payload->resolveMedia(document.project, "experiment.trk");
        document.archivePayload = payload;
        document.archiveMember = "experiment.trk";
        if (movie)
        {
            if (motrack::test::reduced(document.project).clip.mediaReferences != std::vector<std::string>{"constant-rate.mov"})
                throw motrack::ProjectError("Expected the pinned archived movie.");
            const std::atomic_bool cancelled{false};
            const auto index = motrack::buildMovieIndex(
                QDir(payload->root()).filePath("constant-rate.mov"), motrack::VideoOrientation::Encoded, cancelled);
            if (index.frameCount != 4 || index.frameTimes != std::vector<double>{0.0, 0.125, 0.25, 0.375})
                throw motrack::ProjectError("The archived movie index differs from the independent timing values.");
            document.movie = true;
            document.alignMovieToClip = true;
            document.movieFrameTimes = index.frameTimes;
            motrack::test::changeProject(document,
                                         [&](motrack::LegacyProject& project) { project.clip.sourceFrameCount = index.frameCount; });
        }
        motrack::TrackEdits edits;
        if (!edits.setPointMassValue(document.project, 0, 5.0) ||
            !edits.markPointMass(document.project, 0, {.frame = 1, .x = 8.0, .y = 12.0}) || !edits.undo(document.project) ||
            !edits.redo(document.project))
            throw motrack::ProjectError("Could not edit archived media reference.");
        if (args[1].endsWith("-movie-calibration"))
            editMovieCalibration(document, edits);
        if (args[1].endsWith("-movie-keyed-calibration"))
            editKeyedMovieCalibration(document, edits);
        if (args[1].contains("-movie-tracks-"))
            editMovieTracks(document.project, edits, args[1].section("-movie-tracks-", 1, 1));
        if (args[1] == "--export-archive-image-clip" || args[1] == "--export-archive-movie-clip" ||
            args[1] == "--export-archive-movie-clip-single")
        {
            const bool single = args[1] == "--export-archive-movie-clip-single";
            if (!edits.setClipRange(document.project, single ? 2 : 1, single ? 2 : 3, single ? 1 : 2) || !edits.undo(document.project) ||
                !edits.redo(document.project))
                throw motrack::ProjectError("Could not edit the archived media clip.");
        }
        motrack::writeWorkspaceDocument(native, document);
        document = {};
        payload.reset();
        if (!QFile::remove(source))
            throw motrack::ProjectError("Could not remove original archive reference.");
        document = reopenNative(native);
        if (args[1] == "--export-paired-archive-images" || args[1].startsWith("--export-paired-archive-movie"))
            saveAndRecoverPair(args[3], document, native);
        else
            exportOnBothRoutes(document,
                               native,
                               args[3],
                               [&](const motrack::WorkspaceDocument& saved) { motrack::writeTrackerArchiveDocument(args[3], saved); });
        return 0;
    }
    if (args.size() == 4 &&
        (args[1] == "--export-linked-movie" || args[1] == "--export-linked-movie-clip" || args[1] == "--export-linked-movie-clip-single" ||
         args[1] == "--export-packaged-movie" || args[1] == "--export-packaged-movie-clip" ||
         args[1] == "--export-packaged-movie-clip-single" || args[1] == "--export-linked-movie-calibration" ||
         args[1] == "--export-packaged-movie-calibration" || args[1] == "--export-linked-movie-keyed-calibration" ||
         args[1] == "--export-packaged-movie-keyed-calibration" || args[1].startsWith("--export-linked-movie-tracks-") ||
         args[1].startsWith("--export-packaged-movie-tracks-")))
    {
        const bool packaged = args[1].startsWith("--export-packaged-movie");
        QTemporaryDir temporary;
        const auto inputDirectory = temporary.filePath("source");
        const auto source = inputDirectory + "/input.trk";
        const auto native = temporary.filePath("saved.motrack");
        const QDir originalDirectory(QFileInfo(args[2]).absolutePath());
        const QDir destinationDirectory(QFileInfo(args[3]).absolutePath());
        const auto mediaDirectory = destinationDirectory.absoluteFilePath(QString::fromUtf8("média & movie"));
        const bool keyed = args[1].endsWith("-movie-keyed-calibration");
        const bool authoring = args[1].contains("-movie-tracks-");
        const auto name = packaged || keyed || authoring ? QStringLiteral("constant-rate.mov") : QStringLiteral("constant-rate.avi");
        const auto movie = mediaDirectory + '/' + name;
        if (!temporary.isValid() || !QDir().mkdir(inputDirectory) || !QDir().mkdir(mediaDirectory) || !QFile::copy(args[2], source) ||
            !QFile::copy(originalDirectory.filePath(name), movie))
            throw motrack::ProjectError("Could not prepare linked-movie round trip.");
        auto document = motrack::importTrackerDocument(source);
        if (motrack::test::reduced(document.project).clip.mediaReferences != std::vector<std::string>{name.toStdString()})
            throw motrack::ProjectError("Expected the pinned movie reference.");
        const std::atomic_bool cancelled{false};
        const auto index = motrack::buildMovieIndex(movie, motrack::VideoOrientation::Encoded, cancelled);
        if (index.frameCount != 4 || index.frameTimes != std::vector<double>{0.0, 0.125, 0.25, 0.375})
            throw motrack::ProjectError("The native movie index differs from the independent timing values.");
        document.movie = true;
        document.alignMovieToClip = true;
        document.movieFrameTimes = index.frameTimes;
        motrack::test::changeProject(document, [&](motrack::LegacyProject& project) { project.clip.sourceFrameCount = index.frameCount; });
        motrack::test::changeProject(
            document,
            [&](motrack::LegacyProject& project)
            { project.clip.mediaReferences.front() = QDir(inputDirectory).relativeFilePath(movie).toStdString(); });
        motrack::TrackEdits edits;
        if (!edits.setPointMassValue(document.project, 0, 5.0) ||
            !edits.markPointMass(document.project, 0, {.frame = 1, .x = 8.0, .y = 12.0}) || !edits.undo(document.project) ||
            !edits.redo(document.project))
            throw motrack::ProjectError("Could not edit linked-movie reference.");
        if (args[1].endsWith("-movie-calibration"))
            editMovieCalibration(document, edits);
        if (keyed)
            editKeyedMovieCalibration(document, edits);
        if (authoring)
            editMovieTracks(document.project, edits, args[1].section("-movie-tracks-", 1, 1));
        if (args[1].contains("-clip"))
        {
            const bool single = args[1].endsWith("-single");
            if (!edits.setClipRange(document.project, single ? 2 : 1, single ? 2 : 3, single ? 1 : 2) || !edits.undo(document.project) ||
                !edits.redo(document.project))
                throw motrack::ProjectError("Could not edit the movie clip range.");
        }
        motrack::rebaseWorkspaceMedia(document, source, native);
        motrack::writeWorkspaceDocument(native, document);
        document = {};
        if (!QFile::remove(source) || !QDir().rmdir(inputDirectory))
            throw motrack::ProjectError("Could not remove the original movie project directory.");
        document = reopenNative(native);
        if (packaged)
        {
            exportOnBothRoutes(document,
                               native,
                               args[3],
                               [&](const motrack::WorkspaceDocument& saved) { motrack::writeTrackerMoviePackage(args[3], saved, native); });
            if (!QFile::remove(movie) || !QDir().rmdir(mediaDirectory))
                throw motrack::ProjectError("Could not remove original packaged movie.");
        }
        else
            exportOnBothRoutes(document,
                               native,
                               args[3],
                               [&](const motrack::WorkspaceDocument& saved) { motrack::writeTrackerDocument(args[3], saved, native); });
        return 0;
    }
    if (args.size() == 4 && (args[1] == "--export-linked-images" || args[1] == "--export-paired-linked-images" ||
                             args[1] == "--export-packaged-images" || args[1] == "--export-linked-image-clip" ||
                             args[1] == "--export-linked-image-clip-single" || args[1] == "--export-packaged-image-clip"))
    {
        QTemporaryDir temporary;
        const auto source = temporary.filePath("input.trk");
        const auto native = temporary.filePath("saved.motrack");
        const QDir originalDirectory(QFileInfo(args[2]).absolutePath());
        const QDir destinationDirectory(QFileInfo(args[3]).absolutePath());
        const auto mediaDirectory = destinationDirectory.absoluteFilePath(QString::fromUtf8("media é & frames"));
        if (!temporary.isValid() || !QFile::copy(args[2], source) || !QDir().mkdir(mediaDirectory))
            throw motrack::ProjectError("Could not prepare linked-image round trip.");
        auto document = motrack::importTrackerDocument(source);
        if (motrack::test::reduced(document.project).clip.mediaReferences.size() != 4)
            throw motrack::ProjectError("Expected four reference images.");
        for (int frame = 0; frame < 4; ++frame)
        {
            const auto name = "frame" + QString::number(frame) + ".png";
            const auto original = "images/" + name;
            if (motrack::test::reduced(document.project).clip.mediaReferences[static_cast<std::size_t>(frame)] != original.toStdString() ||
                !QFile::copy(originalDirectory.absoluteFilePath(original), mediaDirectory + "/" + name))
                throw motrack::ProjectError("Could not relocate the reference image.");
            auto references = document.project.media().references;
            references[static_cast<std::size_t>(frame)] =
                QDir(temporary.path()).relativeFilePath(mediaDirectory + "/" + name).toStdString();
            document.project = motrack::model::resolveArchiveMedia(std::move(document.project), std::move(references));
        }
        motrack::TrackEdits edits;
        if (!edits.setPointMassValue(document.project, 0, 5.0) ||
            !edits.markPointMass(document.project, 0, {.frame = 1, .x = 8.0, .y = 12.0}) || !edits.undo(document.project) ||
            !edits.redo(document.project))
            throw motrack::ProjectError("Could not edit linked-image reference.");
        if (args[1] == "--export-linked-image-clip" || args[1] == "--export-linked-image-clip-single" ||
            args[1] == "--export-packaged-image-clip")
        {
            const bool single = args[1] != "--export-linked-image-clip";
            if (!edits.setClipRange(document.project, single ? 2 : 1, single ? 2 : 3, single ? 1 : 2) || !edits.undo(document.project) ||
                !edits.redo(document.project))
                throw motrack::ProjectError("Could not edit the linked-image clip range.");
        }
        motrack::writeWorkspaceDocument(native, document);
        document = {};
        if (!QFile::remove(source))
            throw motrack::ProjectError("Could not remove linked-image source.");
        document = reopenNative(native);
        if (args[1] == "--export-paired-linked-images")
            saveAndRecoverPair(args[3], document, native);
        else if (args[1] == "--export-packaged-images" || args[1] == "--export-packaged-image-clip")
        {
            exportOnBothRoutes(document,
                               native,
                               args[3],
                               [&](const motrack::WorkspaceDocument& saved) { motrack::writeTrackerImagePackage(args[3], saved, native); });
            for (int frame = 0; frame < 4; ++frame)
                if (!QFile::remove(mediaDirectory + "/frame" + QString::number(frame) + ".png"))
                    throw motrack::ProjectError("Could not remove original packaged media.");
            if (!QDir().rmdir(mediaDirectory))
                throw motrack::ProjectError("Could not remove original packaged-media directory.");
        }
        else
            exportOnBothRoutes(document,
                               native,
                               args[3],
                               [&](const motrack::WorkspaceDocument& saved) { motrack::writeTrackerDocument(args[3], saved, native); });
        return 0;
    }
    if (args.size() == 4 &&
        (args[1] == "--export-mass" || args[1] == "--export-marks" || args[1] == "--export-empty-marks" ||
         args[1] == "--export-first-mark" || args[1] == "--export-vectors" || args[1] == "--export-empty-vectors" ||
         args[1] == "--export-first-vector" || args[1] == "--export-clip" || args[1] == "--export-snap-origin" ||
         args[1] == "--export-snap-vector" || args[1] == "--export-length-unit" || args[1] == "--export-calibration" ||
         args[1] == "--export-clip-boundary" || args[1] == "--export-keyed-calibration" || args[1] == "--export-mixed-calibration" ||
         args[1] == "--export-mass-unit" || args[1] == "--export-time-unit" || args[1] == "--export-name" ||
         args[1] == "--export-unselected-name" || args[1] == "--export-vector-name" || args[1] == "--export-plot-owner-name" ||
         args[1] == "--export-plot-guest-name" || args[1] == "--export-center-member-name" || args[1] == "--export-attachment-first-name" ||
         args[1] == "--export-attachment-last-name" || args[1] == "--export-model-booster-name" || args[1] == "--export-clip-timing" ||
         args[1] == "--export-clip-timing-range" || args[1] == "--export-create-mass" || args[1] == "--export-create-empty-mass" ||
         args[1] == "--export-create-vector" || args[1] == "--export-create-empty-vector" || args[1] == "--export-delete-mass" ||
         args[1] == "--export-delete-vector" || args[1] == "--export-delete-all-vectors" || args[1] == "--export-delete-selected-mass" ||
         args[1] == "--export-delete-all-masses" || args[1] == "--export-delete-plot-owner" || args[1] == "--export-delete-plot-guest" ||
         args[1] == "--export-delete-first-plot-guest" || args[1] == "--export-delete-first-table-owner" ||
         args[1] == "--export-delete-selected-table-owner" || args[1] == "--export-delete-last-table-owner" ||
         args[1] == "--export-delete-all-table-owners"))
    {
        QTemporaryDir temporary;
        const auto source = temporary.filePath("input.trk");
        const auto native = temporary.filePath("saved.motrack");
        if (!temporary.isValid() || !QFile::copy(args[2], source))
        {
            throw motrack::ProjectError("Could not prepare round-trip source.");
        }
        auto document = motrack::importTrackerDocument(source);
        motrack::TrackEdits edits;
        if (args[1] == "--export-delete-first-table-owner" || args[1] == "--export-delete-selected-table-owner" ||
            args[1] == "--export-delete-last-table-owner" || args[1] == "--export-delete-all-table-owners")
        {
            if (motrack::test::reduced(document.project).pointMasses.size() != 3)
                throw motrack::ProjectError("Expected the round-trip table owners.");
            const std::size_t index = args[1] == "--export-delete-selected-table-owner" ? 1
                                      : args[1] == "--export-delete-last-table-owner"   ? 2
                                                                                        : 0;
            const int count = args[1] == "--export-delete-all-table-owners" ? 3 : 1;
            for (int i = 0; i < count; ++i)
                if (!edits.removePointMass(document.project, index))
                    throw motrack::ProjectError("Could not delete the round-trip table owner.");
            if (!edits.undo(document.project) || !edits.redo(document.project))
                throw motrack::ProjectError("Could not replay the round-trip table deletion.");
        }
        else if (args[1] == "--export-delete-plot-owner" || args[1] == "--export-delete-plot-guest" ||
                 args[1] == "--export-delete-first-plot-guest")
        {
            const std::size_t index = args[1] == "--export-delete-plot-owner" ? 0 : args[1] == "--export-delete-plot-guest" ? 1 : 2;
            if (motrack::test::reduced(document.project).pointMasses.size() != 3 || !edits.removePointMass(document.project, index) ||
                !edits.undo(document.project) || !edits.redo(document.project))
                throw motrack::ProjectError("Could not replay the round-trip plot deletion.");
        }
        else if (args[1] == "--export-delete-mass" || args[1] == "--export-delete-vector" || args[1] == "--export-delete-all-vectors" ||
                 args[1] == "--export-delete-selected-mass" || args[1] == "--export-delete-all-masses")
        {
            const bool mass =
                args[1] == "--export-delete-mass" || args[1] == "--export-delete-selected-mass" || args[1] == "--export-delete-all-masses";
            const std::size_t massIndex = args[1] == "--export-delete-mass" ? 0 : 1;
            if ((mass && (motrack::test::reduced(document.project).pointMasses.size() != 2 ||
                          !edits.removePointMass(document.project, massIndex))) ||
                (!mass && (motrack::test::reduced(document.project).vectors.size() != 2 || !edits.removeVector(document.project, 0))))
                throw motrack::ProjectError("Could not delete the round-trip track.");
            if (args[1] == "--export-delete-all-vectors" && !edits.removeVector(document.project, 0))
                throw motrack::ProjectError("Could not delete the final round-trip vector.");
            if (args[1] == "--export-delete-all-masses" && !edits.removePointMass(document.project, 0))
                throw motrack::ProjectError("Could not delete the final round-trip mass.");
            if (!edits.undo(document.project) || !edits.redo(document.project))
                throw motrack::ProjectError("Could not replay the round-trip deletion.");
        }
        else if (args[1] == "--export-create-vector" || args[1] == "--export-create-empty-vector")
        {
            const auto name = QString::fromUtf8("vecteur β & <C>").toStdString();
            if (motrack::test::reduced(document.project).vectors.size() != 2 || !edits.createVector(document.project, "discarded") ||
                !edits.undo(document.project) || !edits.createVector(document.project, name))
                throw motrack::ProjectError("Could not create the round-trip vector.");
            if (args[1] == "--export-create-vector")
                for (const auto& sample :
                     std::array<motrack::VectorSample, 3>{{{.frame = 1, .tailX = 100, .tailY = 120, .componentX = 4, .componentY = -8},
                                                           {.frame = 6, .tailX = 200, .tailY = 180, .componentX = 0, .componentY = 0},
                                                           {.frame = 8, .tailX = 160, .tailY = 100, .componentX = -6, .componentY = 12}}})
                    if (!edits.markVector(document.project, 2, sample))
                        throw motrack::ProjectError("Could not mark the new round-trip vector.");
            if (!edits.undo(document.project) || !edits.redo(document.project) || !edits.removeVector(document.project, 2) ||
                !edits.undo(document.project))
                throw motrack::ProjectError("Could not restore the new round-trip vector.");
            // No list order is stored: the list is the export order, the imported vectors and then the created one.
            if (const auto listed = motrack::test::reduced(document.project).vectors;
                listed.size() != 3 || listed[0].id >= listed[2].id || listed[1].id >= listed[2].id || listed[2].name != name)
                throw motrack::ProjectError("The created round-trip vector is not listed in export order.");
        }
        else if (args[1] == "--export-create-mass" || args[1] == "--export-create-empty-mass")
        {
            const auto name = QString::fromUtf8("nouvelle β & <C>").toStdString();
            if (motrack::test::reduced(document.project).pointMasses.size() != 2 || !edits.createPointMass(document.project, "discarded") ||
                !edits.undo(document.project) || !edits.createPointMass(document.project, name) ||
                !edits.setPointMassValue(document.project, 2, 3))
                throw motrack::ProjectError("Could not create the round-trip point mass.");
            if (args[1] == "--export-create-mass")
                for (const auto& mark : std::array<motrack::Mark, 3>{
                         {{.frame = 1, .x = 330, .y = 220}, {.frame = 4, .x = 340, .y = 210}, {.frame = 8, .x = 360, .y = 230}}})
                    if (!edits.markPointMass(document.project, 2, mark))
                        throw motrack::ProjectError("Could not mark the new round-trip point mass.");
            if (!edits.undo(document.project) || !edits.redo(document.project) || !edits.removePointMass(document.project, 2) ||
                !edits.undo(document.project))
                throw motrack::ProjectError("Could not restore the new round-trip point mass.");
            // No list order is stored: the list is the export order, the imported point masses and then the created one.
            if (const auto listed = motrack::test::reduced(document.project).pointMasses;
                listed.size() != 3 || listed[0].id >= listed[2].id || listed[1].id >= listed[2].id || listed[2].name != name)
                throw motrack::ProjectError("The created round-trip point mass is not listed in export order.");
        }
        else if (args[1] == "--export-model-booster-name")
        {
            const auto name = QString::fromUtf8("élève β & <B>").toStdString();
            if (motrack::test::reduced(document.project).pointMasses.size() != 1 ||
                !edits.renamePointMass(document.project, 0, "temporary rename") || !edits.renamePointMass(document.project, 0, name) ||
                !edits.undo(document.project) || !edits.redo(document.project))
            {
                throw motrack::ProjectError("Could not rename the round-trip model booster.");
            }
        }
        else if (args[1] == "--export-attachment-first-name" || args[1] == "--export-attachment-last-name")
        {
            const std::size_t index = args[1] == "--export-attachment-first-name" ? 0 : 1;
            const auto name = QString::fromUtf8("élève β & <B>").toStdString();
            if (motrack::test::reduced(document.project).pointMasses.size() != 2 ||
                !edits.renamePointMass(document.project, index, "temporary rename") ||
                !edits.renamePointMass(document.project, index, name) || !edits.undo(document.project) || !edits.redo(document.project))
            {
                throw motrack::ProjectError("Could not rename the round-trip attachment target.");
            }
        }
        else if (args[1] == "--export-center-member-name")
        {
            const auto name = QString::fromUtf8("élève β & <B>").toStdString();
            if (motrack::test::reduced(document.project).pointMasses.size() != 2 ||
                !edits.renamePointMass(document.project, 0, "temporary rename") || !edits.renamePointMass(document.project, 0, name) ||
                !edits.undo(document.project) || !edits.redo(document.project))
            {
                throw motrack::ProjectError("Could not rename the round-trip center constituent.");
            }
        }
        else if (args[1] == "--export-plot-owner-name" || args[1] == "--export-plot-guest-name")
        {
            const std::size_t index = args[1] == "--export-plot-owner-name" ? 0 : 1;
            const auto name = QString::fromUtf8("élève β & <B>").toStdString();
            if (motrack::test::reduced(document.project).pointMasses.size() != 3 ||
                !edits.renamePointMass(document.project, index, "temporary rename") ||
                !edits.renamePointMass(document.project, index, name) || !edits.undo(document.project) || !edits.redo(document.project))
            {
                throw motrack::ProjectError("Could not rename the round-trip comparison track.");
            }
        }
        else if (args[1] == "--export-vector-name")
        {
            const auto name = QString::fromUtf8("élève β & <B>").toStdString();
            if (motrack::test::reduced(document.project).vectors.size() != 2 ||
                !edits.renameVector(document.project, 1, "temporary rename") || !edits.renameVector(document.project, 1, name) ||
                !edits.undo(document.project) || !edits.redo(document.project))
            {
                throw motrack::ProjectError("Could not rename the round-trip vector.");
            }
        }
        else if (args[1] == "--export-name" || args[1] == "--export-unselected-name")
        {
            const std::size_t index = args[1] == "--export-name" ? 1 : 0;
            const auto name = QString::fromUtf8("élève β & <B>").toStdString();
            if (motrack::test::reduced(document.project).pointMasses.size() != 2 ||
                !edits.renamePointMass(document.project, index, "temporary rename") ||
                !edits.renamePointMass(document.project, index, name) || !edits.undo(document.project) || !edits.redo(document.project))
            {
                throw motrack::ProjectError("Could not rename the round-trip point mass.");
            }
        }
        else if (args[1] == "--export-mass")
        {
            if (motrack::test::reduced(document.project).pointMasses.empty() ||
                !edits.setPointMassValue(document.project, 0, motrack::test::reduced(document.project).pointMasses.front().mass * 2.5))
            {
                throw motrack::ProjectError("Could not edit round-trip mass.");
            }
        }
        else if (args[1] == "--export-time-unit")
        {
            if (!edits.setTimeUnit(document.project, "temporary") ||
                !edits.setTimeUnit(document.project, QString::fromUtf8("τ & <tick>").toStdString()) || !edits.undo(document.project) ||
                !edits.redo(document.project))
            {
                throw motrack::ProjectError("Could not edit round-trip time unit.");
            }
        }
        else if (args[1] == "--export-mass-unit")
        {
            if (!edits.setMassUnit(document.project, "g"))
            {
                throw motrack::ProjectError("Could not edit round-trip mass unit.");
            }
        }
        else if (args[1] == "--export-length-unit")
        {
            if (!edits.calibrateDistance(document.project,
                                         {.frame = 0,
                                          .imageDeltaX = 4,
                                          .imageDeltaY = 0,
                                          .knownLength = 2,
                                          .defaultOriginX = 320,
                                          .defaultOriginY = 240,
                                          .unit = "\xC2\xB5m"}))
            {
                throw motrack::ProjectError("Could not edit round-trip length unit.");
            }
        }
        else if (args[1] == "--export-keyed-calibration" || args[1] == "--export-mixed-calibration")
        {
            if (!edits.calibrateDistance(document.project,
                                         {.frame = 4,
                                          .imageDeltaX = 8,
                                          .imageDeltaY = 0,
                                          .knownLength = 1,
                                          .defaultOriginX = 0,
                                          .defaultOriginY = 0,
                                          .unit = motrack::test::reduced(document.project).lengthUnit}) ||
                !edits.setCoordinateAxes(document.project,
                                         {.frame = 4, .originX = 120, .originY = 140, .positiveX = 128, .positiveY = 140}) ||
                !edits.setCoordinateAxes(document.project, {.frame = 3, .originX = 80, .originY = 90, .positiveX = 80, .positiveY = 98}))
            {
                throw motrack::ProjectError("Could not edit round-trip calibration keys.");
            }
        }
        else if (args[1] == "--export-calibration")
        {
            if (!edits.calibrateDistance(document.project,
                                         {.frame = 0,
                                          .imageDeltaX = 8,
                                          .imageDeltaY = 0,
                                          .knownLength = 2,
                                          .defaultOriginX = 320,
                                          .defaultOriginY = 240,
                                          .unit = motrack::test::reduced(document.project).lengthUnit}) ||
                !edits.setCoordinateAxes(document.project,
                                         {.frame = 0, .originX = 100, .originY = 120, .positiveX = 100, .positiveY = 112}))
            {
                throw motrack::ProjectError("Could not edit round-trip calibration.");
            }
        }
        else if (args[1] == "--export-clip-timing" || args[1] == "--export-clip-timing-range")
        {
            if ((args[1] == "--export-clip-timing-range" && !edits.setClipRange(document.project, 2, 8, 2)) ||
                !edits.setClipTiming(document.project, 250, -500) || !edits.undo(document.project) || !edits.redo(document.project))
            {
                throw motrack::ProjectError("Could not edit round-trip clip timing.");
            }
        }
        else if (args[1] == "--export-clip" || args[1] == "--export-clip-boundary")
        {
            const bool boundary = args[1] == "--export-clip-boundary";
            if (!edits.setClipRange(document.project, boundary ? 500000 : 2, boundary ? 500000 : 8, boundary ? 1 : 2))
            {
                throw motrack::ProjectError("Could not edit round-trip clip range.");
            }
        }
        else if (args[1].startsWith("--export-snap-"))
        {
            const bool origin = args[1] == "--export-snap-origin";
            if (motrack::test::reduced(document.project).vectors.size() != 2 ||
                !edits.markVector(document.project,
                                  origin ? 0 : 1,
                                  origin ? motrack::VectorSample{.frame = 0, .tailX = 321, .tailY = 240, .componentX = 3, .componentY = -4}
                                         : motrack::VectorSample{.frame = 2, .tailX = 14, .tailY = 16, .componentX = 0, .componentY = 0}))
            {
                throw motrack::ProjectError("Could not prepare rejected snapping export.");
            }
        }
        else if (args[1].contains("vector"))
        {
            if (motrack::test::reduced(document.project).vectors.size() != 2)
            {
                throw motrack::ProjectError("Expected the pinned two-vector case.");
            }
            if (args[1] == "--export-vectors")
            {
                if (!edits.markVector(
                        document.project, 0, {.frame = 0, .tailX = 22.5, .tailY = 16.75, .componentX = -6.5, .componentY = 8.25}) ||
                    !edits.markVector(
                        document.project, 0, {.frame = 3, .tailX = 100.125, .tailY = 200.5, .componentX = 0, .componentY = -2.5}) ||
                    !edits.removeVectorSample(document.project, 0, 5) || !edits.removeVectorSample(document.project, 1, 2) ||
                    !edits.markVector(document.project, 1, {.frame = 7, .tailX = 50, .tailY = 60, .componentX = -10, .componentY = 20}))
                {
                    throw motrack::ProjectError("Could not edit round-trip vectors.");
                }
            }
            else if (args[1] == "--export-empty-vectors")
            {
                const auto original = motrack::test::reduced(document.project).vectors.front().samples;
                for (const auto& sample : original)
                {
                    if (!edits.removeVectorSample(document.project, 0, sample.frame))
                    {
                        throw motrack::ProjectError("Could not clear round-trip vector samples.");
                    }
                }
            }
            else if (!motrack::test::reduced(document.project).vectors.front().samples.empty() ||
                     !edits.markVector(document.project, 0, {.frame = 4, .tailX = 11.25, .tailY = 22.5, .componentX = 0, .componentY = 0}))
            {
                throw motrack::ProjectError("Could not add the first round-trip vector sample.");
            }
        }
        else if (args[1] == "--export-marks")
        {
            if (motrack::test::reduced(document.project).pointMasses.size() != 2 ||
                motrack::test::reduced(document.project).pointMasses.front().marks.empty())
            {
                throw motrack::ProjectError("Expected the pinned two-point-mass mark case.");
            }
            const auto original = motrack::test::reduced(document.project).pointMasses.front().marks.front();
            if (!edits.markPointMass(document.project, 0, {.frame = original.frame, .x = original.x + 12.5, .y = original.y - 3.25}) ||
                !edits.markPointMass(document.project, 0, {.frame = 3, .x = 100.125, .y = 200.5}) ||
                !edits.removeMark(document.project, 1, 0) || !edits.markPointMass(document.project, 1, {.frame = 7, .x = 50, .y = 60}))
            {
                throw motrack::ProjectError("Could not edit round-trip marks.");
            }
        }
        else
        {
            if (motrack::test::reduced(document.project).pointMasses.size() != 2)
            {
                throw motrack::ProjectError("Expected the pinned empty-mark case.");
            }
            if (args[1] == "--export-empty-marks")
            {
                const auto original = motrack::test::reduced(document.project).pointMasses.front().marks;
                for (const auto& mark : original)
                {
                    if (!edits.removeMark(document.project, 0, mark.frame))
                    {
                        throw motrack::ProjectError("Could not clear round-trip marks.");
                    }
                }
            }
            else if (!motrack::test::reduced(document.project).pointMasses.front().marks.empty() ||
                     !edits.markPointMass(document.project, 0, {.frame = 4, .x = 11.25, .y = 22.5}))
            {
                throw motrack::ProjectError("Could not add the first round-trip mark.");
            }
        }
        motrack::writeWorkspaceDocument(native, document);
        document = {};
        if (!QFile::remove(source))
        {
            throw motrack::ProjectError("Could not remove round-trip source copy.");
        }
        document = reopenNative(native);
        if (!motrack::test::source(document))
        {
            throw motrack::ProjectError("Native reopen lost Tracker source.");
        }
        if (args[1].startsWith("--export-snap-"))
        {
            if (!QFile::copy(args[2], args[3]))
            {
                throw motrack::ProjectError("Could not prepare existing destination.");
            }
            bool rejected = false;
            try
            {
                exportOnBothRoutes(document,
                                   native,
                                   args[3],
                                   [&](const motrack::WorkspaceDocument& saved)
                                   {
                                       motrack::writeTrackerProject(
                                           args[3], motrack::test::reduced(saved.project), motrack::test::requiredSource(saved));
                                   });
            }
            catch (const motrack::ProjectError&)
            {
                rejected = true;
            }
            QFile output(args[3]);
            if (!rejected || !output.open(QIODevice::ReadOnly) ||
                output.readAll().toStdString() != motrack::test::requiredSource(document).xml)
            {
                throw motrack::ProjectError("Snapping export was not rejected without replacing its destination.");
            }
        }
        else
        {
            exportOnBothRoutes(
                document,
                native,
                args[3],
                [&](const motrack::WorkspaceDocument& saved)
                { motrack::writeTrackerProject(args[3], motrack::test::reduced(saved.project), motrack::test::requiredSource(saved)); });
        }
        return 0;
    }
    const bool references = args.size() == 4 && args[1] == "--references";
    const bool timing = args.size() == 4 && args[1] == "--timing";
    const bool state = args.size() == 4 && args[1] == "--state";
    const bool open = args.size() == 4 && args[1] == "--open";
    const bool flagged = references || timing || state || open;
    if (args.size() != 3 && !flagged)
    {
        std::fputs("Usage: motrack_corpus_probe [--references|--timing|--state|--osp-dump] input.trk output.json"
                   " | --apply operations.json input.trk output.json"
                   " | --open input.trk|.trz|.zip output.json | --library-dump kind input output.json"
                   " | --export-<case> input.trk output.trk\n",
                   stderr);
        return 1;
    }
    const auto& inputArgument = args[flagged ? 2 : 1];
    const auto input = motrack::toFilesystemPath(inputArgument);
    const auto report = [&]() -> QJsonObject
    {
        if (open)
        {
            return openSnapshot(inputArgument);
        }
        if (references)
        {
            return referenceSnapshot(readTrackerProjectWithParity(input).first);
        }
        if (state)
        {
            return stateSnapshot(readTrackerProjectWithParity(input).second);
        }
        const auto project = readTrackerProjectWithParity(input).first.project;
        if (!timing)
        {
            return snapshot(project);
        }
        const auto& clip = project.clip;
        if (!clip.frameDurationMs || !clip.stepCount || !motrack::validConstantClipTiming(clip))
        {
            throw motrack::ProjectError("Expected valid constant clip timing.");
        }
        const auto last = clip.firstFrame + (*clip.stepCount - 1) * clip.stepSize;
        QJsonArray times;
        for (const auto frame : {clip.firstFrame, last})
        {
            times.append(QJsonObject{{"frame", frame}, {"time_ms", clip.startTimeMs + (frame - clip.firstFrame) * *clip.frameDurationMs}});
        }
        return {{"frame_duration_ms", *clip.frameDurationMs}, {"time_samples", times}};
    }();
    const auto bytes = QJsonDocument(report).toJson();
    QSaveFile output(args[flagged ? 3 : 2]);
    if (!output.open(QIODevice::WriteOnly) || output.write(bytes) != bytes.size() || !output.commit())
    {
        throw motrack::ProjectError("Could not write corpus snapshot.");
    }
    return 0;
}
catch (const std::exception& error)
{
    std::fputs(error.what(), stderr);
    std::fputc('\n', stderr);
    return 1;
}
