#include "lost_data_text.hpp"

#include <QFileInfo>
// text-api: allowed (LostDataText builds only window text, which lists in the display language)
#include <QLocale>

#include <algorithm>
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
        auto owner = data.removed      ? (name.isEmpty() ? tr("A deleted %1").arg(className) : tr("Deleted track “%1”").arg(name))
                     : !name.isEmpty() ? tr("Track “%1”").arg(name)
                                       : className;
        // text-api: allowed (a list for people to read, in the display language)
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

QStringList LostDataText::limited(QStringList lines)
{
    if (const auto more = static_cast<int>(lines.size() - MAX_LISTED); more > 0)
    {
        lines.resize(MAX_LISTED);
        lines.push_back(tr("…and %n more.", nullptr, more));
    }
    return lines;
}

QString LostDataText::notice(const WorkspaceDocument& document)
{
    if (!hasDamage(document))
        // An undamaged member of an archive in which another experiment lost data shares its protected file.
        return document.protectedOriginal ? tr("Another experiment in this project's original file lost data, so MoTrack keeps "
                                               "that file unchanged. Tracker export is unavailable.")
                                          : QString{};
    return document.missingData.empty()
               ? tr("This project's file was changed outside MoTrack, so its values may be wrong. Tracker export is unavailable.")
               : tr("Some of this project's saved data was lost. Tracker export is unavailable.");
}

QStringList LostDataText::summary(const WorkspaceDocument& document, bool newNameRequired)
{
    QStringList paragraphs;
    if (!document.missingData.empty())
        paragraphs.push_back(tr("What was lost:") + '\n' + limited(lines(document.missingData)).join('\n'));
    if (const auto hidden = std::ranges::count_if(document.missingData, &MissingData::withheld); hidden > 0)
        paragraphs.push_back(tr("%n track(s) with lost data are hidden, because results from the rest of their data could be wrong. "
                                "What remains of them is kept in the file.",
                                nullptr,
                                static_cast<int>(hidden)));
    switch (document.verification)
    {
    case Verification::Verified:
        break;
    case Verification::FoundUnverified:
        paragraphs.push_back(tr("The file's checksum does not match its contents, so MoTrack cannot tell what changed. "
                                "Results can be wrong."));
        break;
    case Verification::ListedUnverified:
        paragraphs.push_back(tr("An earlier open found that the file's checksum did not match its contents, so MoTrack cannot "
                                "tell what changed. Results can be wrong."));
        break;
    }
    // Every copy of the document keeps the protection until the project closes, also after Save As (workspace_document.hpp).
    if (document.protectedOriginal)
    {
        auto kept = tr("MoTrack keeps the original file, %1, unchanged, so that nothing more of it is lost.")
                        .arg(QFileInfo(document.protectedOriginal->physicalPath).fileName());
        if (newNameRequired)
            kept += ' ' + tr("Save asks for a new name.");
        paragraphs.push_back(kept);
    }
    paragraphs.push_back(tr("Tracker export is unavailable, because a Tracker file of this project could be incomplete or wrong. "
                            "MoTrack cannot restore lost data."));
    return paragraphs;
}

QString LostDataText::refusedDestination(DestinationCheck reason, const QString& path)
{
    const auto name = QFileInfo(path).fileName();
    switch (reason)
    {
    case DestinationCheck::Reading:
        return tr("%1 was not saved: MoTrack is still reading a project that lost data, and cannot yet tell whether this is "
                  "its file. Try again in a moment, or choose another name.")
            .arg(name);
    case DestinationCheck::Unknown:
        return tr("%1 was not saved: it could be the file of an open project that lost data, which MoTrack does not save over. "
                  "Choose another name or folder.")
            .arg(name);
    case DestinationCheck::SameContents:
        return tr("%1 was not saved: it holds the same data as the file of an open project that lost data, which MoTrack does "
                  "not save over. Choose another name or folder.")
            .arg(name);
    case DestinationCheck::Protected:
    case DestinationCheck::Different:
        break;
    }
    return tr("%1 was not saved: it is the file of an open project that lost data, which MoTrack does not save over. Choose "
              "another name or folder.")
        .arg(name);
}

QString LostDataText::damagedExport()
{
    return tr("Tracker export is unavailable: this project lost data, so a Tracker file of it could be incomplete or wrong. "
              "Save it as a MoTrack project instead.");
}

QString LostDataText::pairedRefusal(const PairedSaveResult& result)
{
    if (result.damaged)
        return damagedExport();
    if (result.refusal)
        return refusedDestination(*result.refusal, result.refusedPath);
    return {};
}

} // namespace motrack
