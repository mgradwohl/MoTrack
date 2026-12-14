#pragma once

#include "legacy_project.hpp"
#include "local_media_path.hpp"
#include "media_failure.hpp"
#include "model/families.hpp"
#include "stored_media.hpp"

#include <QHash>
#include <QImage>
#include <QStringList>
#include <QUuid>

#include <atomic>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace motrack
{

struct ImageFrame
{
    int number;
    QImage image; ///< Null if it could not be read, and never another picture.
    /// Why stored media could not be read. A picture from its own file does not say why.
    MediaFailure failure = MediaFailure::None;
    /// For `WorkspaceSets::mediaDamaged`.
    std::optional<StoredMediaDamage> damage = {};
};

/// The pictures of a document that are inside its project file, one for each original frame.
struct StoredPictures
{
    StoredMediaState state = StoredMediaState::Unreadable;
    /// Empty if the file could not be opened. A single picture that cannot be read has its failure.
    std::vector<std::shared_ptr<StoredMedia>> pictures;
    std::optional<StoredMediaDamage> damage; ///< As in OpenedStoredMedia.
};
/// Opens them. Run it on a worker. Throws ProjectError only when cancelled.
[[nodiscard]] StoredPictures
openStoredPictures(const StoredDocumentMedia& stored, const QUuid& document, const std::atomic_bool* cancelled = nullptr);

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

    /// The same for pictures inside a project file (`StoredPictures::pictures`). It does not open the file, so after another
    /// clip, or its undo, make a new sequence of the same pictures. All of them use one open file, so read them in one thread.
    /// **A save needs nothing:** the pictures go on in the new file. `readStep` never waits for it: if the save has closed
    /// the file for a moment, the failure is `Paused`, and the step can be read when the save has ended.
    static std::optional<ImageSequence> open(const model::ClipTimeline& clip, std::vector<std::shared_ptr<StoredMedia>> pictures);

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
