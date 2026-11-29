#include "missing_data.hpp"

#include <utility>

namespace motrack
{

MissingKind missingKind(model::Family family, std::string_view field)
{
    switch (family)
    {
    case model::Family::PointMass:
    case model::Family::Vector:
        return field == "name"                   ? MissingKind::TrackName
               : field == "mass"                 ? MissingKind::Mass
               : field == "keyFrames"            ? MissingKind::KeyFrames
               : family == model::Family::Vector ? MissingKind::VectorSamples
                                                 : MissingKind::Marks;
    case model::Family::Panel:
        return field == "description"        ? MissingKind::Description
               : field == "selectedtrack"    ? MissingKind::SelectedTrack
               : field == "semantic_version" ? MissingKind::SavedVersion
               : field == "referenceframe"   ? MissingKind::ReferenceFrame
                                             : MissingKind::Units;
    case model::Family::ClipControl:
        return field == "rate"      ? MissingKind::PlaybackRate
               : field == "frame"   ? MissingKind::CurrentFrame
               : field == "looping" ? MissingKind::Looping
                                    : MissingKind::VideoTiming;
    case model::Family::Clip:
        return MissingKind::ClipTiming;
    case model::Family::Video:
        return field == "delta_t" ? MissingKind::VideoTiming : MissingKind::MediaPath;
    case model::Family::Coordinates:
        return MissingKind::Calibration;
    case model::Family::Unknown:
        break;
    }
    return MissingKind::WholeObject;
}

MissingDataError::MissingDataError(std::vector<MissingData> missing)
    : ProjectError("This project has lost data that MoTrack cannot open it without. The file has not been changed."),
      m_Missing(std::move(missing))
{}

MissingDataExportError::MissingDataExportError()
    : ProjectError("Tracker export is unavailable: this project has lost data, so the Tracker file would be incomplete.")
{}

void requireNoMissingData(const std::vector<MissingData>& missing)
{
    if (!missing.empty())
    {
        throw MissingDataExportError();
    }
}

} // namespace motrack
