#pragma once

#include "legacy_project.hpp"
#include "local_media_path.hpp"
#include "model/families.hpp"

#include <QHash>
#include <QImage>
#include <QStringList>

#include <optional>
#include <span>
#include <string>

namespace motrack
{

struct ImageFrame
{
    int number;
    QImage image;
};

class ImageSequence
{
  public:
    /// The clip's steps of the image files `references`, one per original frame in index order, resolved against
    /// `projectPath` unless `mediaLocations` retains a location for a reference. Nothing for a movie, an empty or
    /// unreadable list, or a clip that starts beyond it.
    static std::optional<ImageSequence> open(const QString& projectPath,
                                             const model::ClipTimeline& clip,
                                             std::span<const std::string> references,
                                             const QHash<QString, QString>& mediaLocations = {});
    /// The same for a legacy clip, which holds its references. Removed with the legacy view in B3.5b.
    static std::optional<ImageSequence>
    open(const QString& projectPath, const Clip& clip, const QHash<QString, QString>& mediaLocations = {});

    [[nodiscard]] int stepCount() const;
    [[nodiscard]] std::optional<ImageFrame> readStep(int step) const;

  private:
    QStringList m_Paths;
    int m_FirstFrame = 0;
    int m_StepSize = 1;
    int m_StepCount = 0;
};

} // namespace motrack
