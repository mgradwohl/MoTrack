#include "lost_data_text.hpp"

#include <QLocale>

#include <string_view>

namespace motrack
{
namespace
{

QString shortClassName(std::string_view className)
{
    const auto package = className.rfind('.');
    const auto name = package == std::string_view::npos ? className : className.substr(package + 1);
    return QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()));
}

} // namespace

QString LostDataText::kind(MissingKind kind)
{
    switch (kind)
    {
    case MissingKind::WholeObject:
        return tr("all of its data");
    case MissingKind::TrackName:
        return tr("its name");
    case MissingKind::Mass:
        return tr("its mass");
    case MissingKind::Marks:
        return tr("its marks");
    case MissingKind::VectorSamples:
        return tr("its vectors");
    case MissingKind::KeyFrames:
        return tr("its key frames");
    case MissingKind::Description:
        return tr("the description");
    case MissingKind::SelectedTrack:
        return tr("the selected track");
    case MissingKind::SavedVersion:
        return tr("the Tracker version it was saved with");
    case MissingKind::PlaybackRate:
        return tr("the playback rate");
    case MissingKind::CurrentFrame:
        return tr("the current frame");
    case MissingKind::Looping:
        return tr("whether playback loops");
    case MissingKind::MediaPath:
        return tr("the location of the video or images");
    case MissingKind::ClipTiming:
        return tr("the clip settings");
    case MissingKind::VideoTiming:
        return tr("the time between frames");
    case MissingKind::Calibration:
        return tr("the scale, origin or axes");
    case MissingKind::Units:
        return tr("the units");
    case MissingKind::ReferenceFrame:
        return tr("the reference frame");
    }
    return tr("some of its data");
}

QStringList LostDataText::lines(std::span<const MissingData> missing)
{
    QStringList result;
    for (const auto& data : missing)
    {
        QStringList kinds;
        for (const auto& field : data.fields)
            if (const auto text = kind(field.kind); !kinds.contains(text))
                kinds.push_back(text);
        const auto name = QString::fromStdString(data.name);
        const auto className = shortClassName(data.className);
        // Each text is an argument of one call, so a saved name that holds "%1" is not replaced again.
        auto owner = data.removed     ? (name.isEmpty() ? tr("A deleted %1").arg(className) : tr("Deleted track “%1”").arg(name))
                     : !name.isEmpty() ? tr("Track “%1”").arg(name)
                                       : className;
        auto line = tr("%1: %2").arg(owner, QLocale().createSeparatedList(kinds));
        if (!data.archiveMember.empty())
            line = tr("%1: %2").arg(QString::fromStdString(data.archiveMember), line);
        result.push_back(line);
    }
    return result;
}

QString LostDataText::refusedOpen()
{
    return tr("This project lost data that it cannot be opened without. Its file has not been changed.");
}

} // namespace motrack
