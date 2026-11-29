#pragma once

#include "legacy_project.hpp"
#include "model/families.hpp"
#include "model/object_id.hpp"

#include <QJsonObject>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace motrack
{

/// Whether the checksum of a native file matched (docs/native-format.md, "Checksum"). When it did not, MoTrack cannot
/// say what changed. The values are used as they are, so results can be wrong.
enum class Verification : std::uint8_t
{
    Verified,         ///< Also for versions 1-6 and Tracker files, which have no checksum.
    ListedUnverified, ///< It did not match earlier, and the file says so.
    FoundUnverified   ///< This open found that it does not match. Saved like `ListedUnverified`.
};

/// What was lost, for messages that should not need the ids of fields.
enum class MissingKind : std::uint8_t
{
    WholeObject, ///< All that was stored for the object.
    TrackName,
    Mass,
    Marks,
    VectorSamples,
    KeyFrames,
    Description,
    SelectedTrack,
    SavedVersion,
    PlaybackRate,
    CurrentFrame,
    Looping,
    MediaPath,
    ClipTiming,
    VideoTiming,
    Calibration,
    Units,
    ReferenceFrame,
};

struct MissingField
{
    /// The field descriptor's id. Empty exactly with `WholeObject`, which is then the only field.
    std::string id;
    MissingKind kind = MissingKind::WholeObject;
    /// This open found it. Otherwise the file already listed it. Never saved.
    bool foundNow = false;

    bool operator==(const MissingField&) const = default;
};

/// What native version 7 stored for one object and a file no longer holds (docs/native-format.md, "Missing data"). A
/// record says what was lost, not what is missing now: setting a listed field later, or deleting its track, keeps it.
/// A field leaves a record in two cases. When the track is withheld, a field that had a new value is in `kept`
/// instead. When `kept` is lost too, the record says that everything is.
/// Lost data is never replaced by a default or by the value in the Tracker baseline.
struct MissingData
{
    model::ObjectId object{};
    std::string className;
    /// A track's saved name, when the file still holds it. Not stored here: it comes from the object or `kept`.
    std::string name;
    /// The object is a track that is not shown, because results from the rest of its data could be wrong. The typed
    /// document then holds a `model::UnknownState` with `withheld`, under the same identity.
    bool withheld = false;
    /// The object is a track that was removed before its data was found to be damaged. It is not in the document. Its
    /// name is only known to the open that finds the damage.
    bool removed = false;
    /// In the order of their ids.
    std::vector<MissingField> fields;
    /// A withheld track's other stored state, as it was read and never used. Empty when all of it was lost.
    QJsonObject kept;
    /// Only in the error of a group: the archive member that this belongs to.
    std::string archiveMember{};

    bool operator==(const MissingData&) const = default;
};

[[nodiscard]] MissingKind missingKind(model::Family family, std::string_view field);

/// A file that cannot be opened because of what it has lost. It lists that, so that the window can show a translated
/// message. The file is not changed.
class MissingDataError final : public ProjectError
{
  public:
    explicit MissingDataError(std::vector<MissingData> missing);
    [[nodiscard]] const std::vector<MissingData>& missing() const noexcept
    {
        return m_Missing;
    }

  private:
    std::vector<MissingData> m_Missing;
};

/// A Tracker file of a damaged project could be incomplete or wrong, and nothing in it could say so.
class DamagedProjectExportError final : public ProjectError
{
  public:
    DamagedProjectExportError();
};

} // namespace motrack
