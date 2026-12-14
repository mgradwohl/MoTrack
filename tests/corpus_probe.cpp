#include "app_locale.hpp"
#include "archive_group.hpp"
#include "archive_group_session.hpp"
#include "corpus_edits.hpp"
#include "drive_report.hpp"
#include "filesystem_path.hpp"
#include "legacy_project.hpp"
#include "legacy_view.hpp"
#include "library/collection.hpp"
#include "library/compadre.hpp"
#include "library/library.hpp"
#include "library/resource.hpp"
#include "measurements.hpp"
#include "model/command_json.hpp"
#include "model/descriptors.hpp"
#include "model/document_history.hpp"
#include "model/tracker_document.hpp"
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
#include "tracker_references.hpp"
#include "tracker_tabset.hpp"
#include "workspace_document.hpp"
#include "workspace_document_codec.hpp"
#include "workspace_input.hpp"
#include "workspace_session.hpp"
#include "workspace_storage.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStringList>

#include <algorithm>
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
/// What `corpus.py native-check` needs from a native format: the application's own ways to save with it, and a strict
/// reading of the file. A second format is another entry in `nativeFormat`; the check itself does not change.
struct NativeFormat
{
    motrack::NativeSaveResult (*save)(const motrack::WorkspaceSaveRequest& request, const QString& path);
    motrack::NativeSaveResult (*saveDocument)(const motrack::WorkspaceDocument& document, const QString& path);
    motrack::NativeSaveResult (*saveGroup)(const motrack::ArchiveGroup& group, const QString& path);
    /// Every document of the file. Throws if its checksum is wrong, or if it does not store exactly what it opens as.
    std::vector<motrack::WorkspaceDocument> (*read)(const QString& path);
};

std::vector<motrack::WorkspaceDocument> readVersion7(const QString& path)
{
    if (motrack::parseWorkspaceJson(motrack::readWorkspaceStorage(path, nullptr).json).value("kind") != "archive-group")
        return {reopenNative(path)};
    std::vector<motrack::WorkspaceDocument> documents;
    for (auto& member : reopenGroup(path).members)
        documents.push_back(std::move(member.document));
    return documents;
}

NativeFormat nativeFormat(const QString& name)
{
    if (name != "7")
        throw motrack::ProjectError("Unknown native format: " + name.toStdString());
    return {.save = [](const motrack::WorkspaceSaveRequest& request, const QString& path)
            { return motrack::writeWorkspaceNative(request, path); },
            .saveDocument = [](const motrack::WorkspaceDocument& document, const QString& path)
            { return motrack::writeNativeDocument(path, document); },
            .saveGroup = [](const motrack::ArchiveGroup& group, const QString& path)
            { return motrack::writeNativeArchiveGroup(path, group); },
            .read = readVersion7};
}

QString sha256(QByteArrayView bytes)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

/// The media files that a document finds now, by their contents, in clip order; null for one that is not there.
QJsonArray mediaContents(const motrack::WorkspaceDocument& document, const QString& mediaProjectPath)
{
    QJsonArray result;
    for (const auto& reference : document.project.media().references)
    {
        const auto path = document.archivePayload ? QDir(document.archivePayload->root()).filePath(QString::fromStdString(reference))
                                                  : motrack::workspaceMediaPath(document, mediaProjectPath, reference);
        QFile file(path);
        result.append(!path.isEmpty() && file.open(QIODevice::ReadOnly) ? QJsonValue(sha256(file.readAll())) : QJsonValue::Null);
    }
    return result;
}

/// The bound references of the typed tracks and of the tracks that MoTrack only keeps: who refers to whom, by name.
QJsonArray boundReferences(const motrack::model::TrackerDocument& document)
{
    using motrack::model::Facet;
    const auto& graph = document.graph();
    const auto label = [&graph](std::optional<motrack::model::ObjectId> id)
    {
        const auto* object = id ? graph.object(*id) : nullptr;
        return object && object->label ? QJsonValue(QString::fromStdString(*object->label)) : QJsonValue::Null;
    };
    QJsonArray result;
    for (const auto& object : document.objects())
        for (const auto facet : {Facet::Definition, Facet::Geometry, Facet::Data})
            for (const auto& dependency : graph.dependencies({.object = object.id, .facet = facet}))
            {
                const auto kind = motrack::model::dependencyKindName(dependency.kind);
                result.append(QJsonObject{{"owner", label(object.id)},
                                          {"kind", QString::fromUtf8(kind.data(), static_cast<qsizetype>(kind.size()))},
                                          {"slot", static_cast<qint64>(dependency.slot)},
                                          {"target", label(dependency.target)}});
            }
    return result;
}

/// Everything that `corpus.py native-check` compares of one document, before it is saved and after it is opened again, and
/// what `resave-check` compares of a file that Tracker saved (`--import`).
QJsonObject nativeSnapshot(const motrack::WorkspaceDocument& document, const QString& mediaProjectPath)
{
    namespace model = motrack::model;
    const auto& project = document.project;
    const auto view = motrack::legacyProject(project);
    const auto* panelSlot = project.singleton(model::Role::Panel);
    const auto* panel = panelSlot ? std::get_if<model::PanelState>(panelSlot->value.get()) : nullptr;
    // The track that the file selects, by the name it has now. The file keeps the name that the track had in Tracker.
    QJsonValue selected = QJsonValue::Null;
    QJsonArray tracks;
    QJsonArray keyFrames;
    QJsonArray savedKeyFrames;
    for (const auto& object : project.objects())
    {
        if (object.role != model::Role::Track || object.state != model::ObjectState::Live)
            continue;
        const auto name = model::graphLabel(object);
        tracks.append(QJsonObject{{"class", QString::fromStdString(object.className)},
                                  {"name", name ? QJsonValue(QString::fromStdString(*name)) : QJsonValue::Null}});
        if (name && panel && panel->selectedTrack && object.binding &&
            model::savedLabel(*project.baseline(), *object.binding) == *panel->selectedTrack)
            selected = QString::fromStdString(*name);
        if (const auto* mass = std::get_if<model::PointMassState>(object.value.get()))
        {
            QJsonArray keys;
            for (const auto frame : model::loadedKeyFrames(*mass))
                keys.append(frame);
            keyFrames.append(keys);
            QJsonArray savedKeys;
            if (mass->keyFrames)
                for (const auto frame : *mass->keyFrames)
                    savedKeys.append(frame);
            savedKeyFrames.append(savedKeys);
        }
    }
    QJsonValue calibration = QJsonValue::Null;
    if (view.calibration)
    {
        QJsonArray keys;
        for (const auto& key : view.calibration->keyframes)
            keys.append(QJsonObject{{"frame", key.frame},
                                    {"origin", statePoint(key.originX, key.originY)},
                                    {"angle", stateNumber(key.angleDegrees)},
                                    {"scale", statePoint(key.scaleX, key.scaleY)}});
        calibration = QJsonObject{{"fixed_origin", view.calibration->fixedOrigin},
                                  {"fixed_angle", view.calibration->fixedAngle},
                                  {"fixed_scale", view.calibration->fixedScale},
                                  {"keys", keys}};
    }
    QJsonArray frameTimes;
    for (const auto time : document.movieFrameTimes)
        frameTimes.append(time);
    // `stateSnapshot` lists the coordinates of every frame and refuses a clip that ends far away ("clip-boundary").
    const bool far = motrack::clipFrameOfStep(view.clip, view.clip.stepCount.value_or(1) - 1).value_or(0) > 100000;
    const auto& bytes = project.baseline()->bytes();
    const auto associations = model::associationsName(project.associations());
    return {
        {"member", document.archiveMember ? QJsonValue(QString::fromStdString(*document.archiveMember)) : QJsonValue::Null},
        {"project", snapshot(view)},
        {"state", far ? QJsonValue(QJsonValue::Null) : stateSnapshot(project)["panel"]},
        {"tracks", tracks},
        {"selected_track", selected},
        {"key_frames", keyFrames},
        {"saved_key_frames", savedKeyFrames}, // Without them, every mark is a key frame.
        {"calibration", calibration},
        {"frame_duration_ms", view.clip.frameDurationMs ? QJsonValue(*view.clip.frameDurationMs) : QJsonValue::Null},
        {"references", boundReferences(project)},
        {"movie", document.movie},
        {"movie_frame_times", frameTimes},
        {"align_movie_to_clip", document.alignMovieToClip},
        {"display_orientation", document.useDisplayOrientation},
        {"media_sha256", mediaContents(document, mediaProjectPath)},
        {"associations", QString::fromUtf8(associations.data(), static_cast<qsizetype>(associations.size()))},
        {"source_sha256", sha256(QByteArrayView(bytes.data(), static_cast<qsizetype>(bytes.size())))},
        {"archive_sha256",
         document.archivePayload ? QJsonValue(QString::fromLatin1(document.archivePayload->sourceDigest().toHex())) : QJsonValue::Null}};
}

/// Undoes every step of an edit and does them all again: the project must be as it was before and after the edit.
/// Identities that the edit used stay used, so an undone project is compared without them.
void replayEdit(motrack::model::TrackerDocument& live, motrack::TrackEdits& edits, const motrack::model::TrackerDocument& original)
{
    using motrack::detail::sameTypedState;
    const auto edited = live;
    // Some edits end with an undo of their own, and leave that step to be done again.
    const bool ahead = edits.canRedo();
    if (sameTypedState(edited, original))
        throw motrack::ProjectError("The edit changed nothing.");
    std::size_t steps = 0;
    for (; edits.canUndo(); ++steps)
        if (!edits.undo(live))
            throw motrack::ProjectError("Could not undo the edit.");
    auto parts = live.parts();
    std::erase_if(parts.objects,
                  [&original](const motrack::model::ObjectSlot& object)
                  { return object.state == motrack::model::ObjectState::Removed && !original.object(object.id); });
    parts.nextObjectId = original.nextObjectId();
    parts.countdownLowWater = original.countdownLowWater();
    const auto undone = motrack::model::TrackerDocument::assemble(std::move(parts));
    if (!undone || !sameTypedState(*undone, original))
        throw motrack::ProjectError("Undoing the edit did not restore the project.");
    for (; steps > 0; --steps)
        if (!edits.redo(live))
            throw motrack::ProjectError("Could not redo the edit.");
    if (edits.canRedo() != ahead || !sameTypedState(live, edited))
        throw motrack::ProjectError("Redoing the edit did not give the edited project.");
}

void requireSaved(const motrack::NativeSaveResult& result)
{
    if (!result.saved)
        throw motrack::ProjectError("The project was not saved.");
}

/// Reads a file back that was just written and compares it with what was to be saved, value by value.
void requireStored(const NativeFormat& format, const QString& path, std::vector<motrack::WorkspaceDocument> expected)
{
    const auto stored = format.read(path);
    if (stored.size() != expected.size())
        throw motrack::ProjectError("The native file does not hold every experiment.");
    for (std::size_t index = 0; index < stored.size(); ++index)
    {
        const auto& archive = stored[index].archivePayload;
        auto& document = expected[index];
        if (static_cast<bool>(archive) != static_cast<bool>(document.archivePayload) ||
            (archive && archive->sourceDigest() != document.archivePayload->sourceDigest()))
            throw motrack::ProjectError("The native file does not hold the original archive.");
        document.archivePayload = archive; // The same archive, read from the file.
        if (!motrack::detail::sameNativeDocument(stored[index], document))
            throw motrack::ProjectError("The native file does not hold the project that was saved.");
    }
}

/// `--native-save`: opens a project as the application does, makes one edit ("unedited" for none) with undo and redo, and
/// saves it as `project.motrack` in `directory`. A project from an archive is also saved alone, as `member.motrack`, and for
/// "archive-group-reverse" the experiments are saved in the other order. Reports the documents as they were to be saved.
QJsonObject nativeSave(const QString& formatName, const QString& edit, const QString& input, const QDir& directory)
{
    const auto format = nativeFormat(formatName);
    auto prepared = motrack::prepareWorkspaceInput(input);
    if (prepared.tabset || !prepared.unreadableProjects.isEmpty())
        throw motrack::ProjectError("Expected a project that opens completely.");
    motrack::WorkspaceSession session;
    const auto opened = motrack::adoptWorkspaceInput(session, prepared);
    const bool everyMember = edit.startsWith("archive-group");
    if (everyMember && opened.documents.size() != 2)
        throw motrack::ProjectError("Expected both experiments of the archive.");
    if (edit != "unedited")
        for (std::size_t index = 0; index < (everyMember ? opened.documents.size() : 1); ++index)
        {
            const auto id = opened.documents[index];
            const auto original = session.project(id);
            motrack::test::applyCorpusEdit(session.project(id), session.history(id), edit, index);
            replayEdit(session.project(id), session.history(id), original);
        }
    if (session.isModified(opened.source) != (edit != "unedited"))
        throw motrack::ProjectError("The project does not say whether it has changes to save.");

    const auto path = directory.filePath("project.motrack");
    const auto request = session.beginSave(opened.documents.front());
    if (!request)
        throw motrack::ProjectError("Could not begin the save.");
    std::vector<motrack::WorkspaceDocument> expected;
    QJsonArray documents;
    if (const auto* group = std::get_if<motrack::ArchiveGroupSession::SaveRequest>(&request->snapshot))
    {
        auto snapshot = group->snapshot;
        if (edit == "archive-group-reverse")
            std::ranges::reverse(snapshot.members);
        for (const auto& member : snapshot.members)
        {
            expected.push_back(member.document);
            documents.append(nativeSnapshot(member.document, {}));
        }
        if (edit == "archive-group-reverse")
            requireSaved(format.saveGroup(snapshot, path));
        const auto alone = directory.filePath("member.motrack");
        requireSaved(format.saveDocument(expected.front(), alone));
        requireStored(format, alone, {expected.front()});
    }
    else
    {
        const auto& snapshot = std::get<motrack::WorkspaceDocumentSnapshot>(request->snapshot);
        documents.append(nativeSnapshot(snapshot.document, snapshot.mediaProjectPath));
        expected.push_back(snapshot.document);
        motrack::refreshWorkspaceMediaLocations(expected.front(), snapshot.mediaProjectPath);
        motrack::rebaseWorkspaceMedia(expected.front(), snapshot.mediaProjectPath, path);
    }
    if (edit != "archive-group-reverse")
    {
        const auto result = format.save(*request, path);
        requireSaved(result);
        if (session.completeSave(*request, path, result) != motrack::SaveOutcome::Saved || session.isModified(opened.source))
            throw motrack::ProjectError("The session does not know that the project is saved.");
    }
    requireStored(format, path, std::move(expected));
    return {{"documents", documents}};
}

/// `--native-open`: opens saved projects as the application does and reports their documents, in the order of the file.
QJsonObject nativeOpen(const QString& formatName, const QStringList& files)
{
    const auto format = nativeFormat(formatName);
    QJsonArray reports;
    for (const auto& file : files)
    {
        static_cast<void>(format.read(file));
        const auto prepared = motrack::prepareWorkspaceInput(file);
        QJsonArray documents;
        if (prepared.group)
            for (const auto id : prepared.group->memberIds())
                documents.append(nativeSnapshot(prepared.group->document(id), {}));
        else
            documents.append(nativeSnapshot(prepared.document->document, prepared.mediaProjectPath));
        reports.append(QJsonObject{{"documents", documents}});
    }
    return {{"files", reports}};
}

void writeReport(const QString& path, const QJsonObject& report)
{
    const auto bytes = QJsonDocument(report).toJson();
    QSaveFile output(path);
    if (!output.open(QIODevice::WriteOnly) || output.write(bytes) != bytes.size() || !output.commit())
        throw motrack::ProjectError("Could not write the report.");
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
    if (args.size() == 3 && args[1] == "--native-edits")
    {
        writeReport(args[2], {{"edits", QJsonArray::fromStringList(motrack::test::corpusEdits())}});
        return 0;
    }
    if (args.size() == 7 && args[1] == "--native-save")
    {
        writeReport(args[6], nativeSave(args[2], args[3], args[4], QDir(args[5])));
        return 0;
    }
    if (args.size() == 4 && args[1] == "--import")
    {
        static_cast<void>(readTrackerProjectWithParity(motrack::toFilesystemPath(args[2])));
        writeReport(args[3], nativeSnapshot(motrack::importTrackerDocument(args[2]), args[2]));
        return 0;
    }
    if (args.size() >= 5 && args[1] == "--native-open")
    {
        writeReport(args[3], nativeOpen(args[2], args.sliced(4)));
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
    const bool references = args.size() == 4 && args[1] == "--references";
    const bool state = args.size() == 4 && args[1] == "--state";
    const bool open = args.size() == 4 && args[1] == "--open";
    const bool flagged = references || state || open;
    if (args.size() != 3 && !flagged)
    {
        std::fputs("Usage: motrack_corpus_probe [--references|--state|--osp-dump] input.trk output.json"
                   " | --apply operations.json input.trk output.json"
                   " | --open input.trk|.trz|.zip output.json | --library-dump kind input output.json"
                   " | --native-edits output.json | --native-save format edit input directory output.json"
                   " | --import input.trk output.json"
                   " | --native-open format output.json file.motrack...\n",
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
        return snapshot(readTrackerProjectWithParity(input).first.project);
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
