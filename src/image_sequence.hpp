#pragma once

#include "legacy_project.hpp"
#include "local_media_path.hpp"
#include "media_failure.hpp"
#include "model/families.hpp"

#include <QHash>
#include <QImage>
#include <QStringList>

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace motrack
{

class StoredMedia;

struct ImageFrame
{
    int number;
    QImage image; ///< Null if it could not be read, and never another picture.
    /// Why stored media could not be read. A picture from its own file does not say why.
    MediaFailure failure = MediaFailure::None;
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

    /// The same for pictures inside a project file, one for each original frame, from one openStoredMedia(). A copy of the
    /// sequence uses the same open file, so use both in one thread.
    static std::optional<ImageSequence> open(const model::ClipTimeline& clip, std::vector<std::unique_ptr<StoredMedia>> pictures);

    [[nodiscard]] int stepCount() const;
    [[nodiscard]] std::optional<ImageFrame> readStep(int step) const;

  private:
    /// The clip's steps of `count` pictures, or nothing if it has none of them.
    static std::optional<ImageSequence> withSteps(const model::ClipTimeline& clip, std::size_t count);

    QStringList m_Paths;
    std::vector<std::shared_ptr<StoredMedia>> m_Stored; ///< Instead of the paths.
    int m_FirstFrame = 0;
    int m_StepSize = 1;
    int m_StepCount = 0;
};

} // namespace motrack
