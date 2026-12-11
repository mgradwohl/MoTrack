#pragma once

#include "legacy_project.hpp"
#include "model/tracker_document.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

/// The read-only `LegacyProject` view of a typed document and the conversion from the reduced model of native
/// versions 1–6 (docs/tracker-document.md, "What LegacyProject keeps until B3" and "Reading versions 1–6").
/// Nothing writes through the view: index-based consumers read it until B3 replaces them with ID-based ones.
namespace motrack
{

/// The reduced project that B1's import policy presents for the typed state: B1's defaults and clamps,
/// `unsupportedTrackTypes` from the Unknown tracks, and each family's tracks in export order, which is the only order a
/// document has: tracks bound to the baseline in baseline order, then the unbound ones in ascending identity.
[[nodiscard]] LegacyProject legacyProject(const model::TrackerDocument& document);

/// The panel an unbound document holds to show the unit labels a bound `panel` shows: a bound panel shows Tracker's
/// reading of its saved labels (an empty time unit as "s", an unreadable label empty), an unbound one shows its labels
/// as stored. Native version 7 uses it when a document's bindings no longer hold, so its view does not change.
[[nodiscard]] model::PanelState nativeOnlyPanel(const model::PanelState& panel);

/// The `TrackerSource` that writer code still takes: the baseline bytes and, with known associations, a binding for
/// every bound point mass and vector (live or removed) by its `tracks` ordinal. Nothing without a baseline.
[[nodiscard]] std::optional<TrackerSource> trackerSourceView(const model::TrackerDocument& document);

/// Imports Tracker XML as a typed document, with B1's size bound, parse diagnostics and refusals. Throws ProjectError.
[[nodiscard]] model::TrackerDocument importTypedTracker(std::string_view xml);

/// Converts the reduced model a native file of versions 1–6 holds, as the native reader returns it (migrated to the
/// current reading where that is safe, docs/native-format.md), into a typed document, for B2.4a's native reader.
/// `reading` is the reading the values follow (the body's `trackerReading`; versions 1–4 count as revision 0) and
/// becomes the document's reader revision; the values are never transformed again. Without a source: native-only
/// objects. With a source but no bindings, or with `associationsDropped` (opening dropped stale bindings or kept an
/// outdated reading), or with values of an earlier reading: the baseline preserved but not indexed (associations
/// unknown, or stale when dropped). Otherwise the baseline's typed import with the stored identities, the stored
/// values of edited fields, created tracks unbound and bound tracks missing from the model removed; a field whose
/// stored value equals the baseline's reading keeps that reading, so no conversion turns it into an edit. When the
/// stored model does not match that import beyond the bindings (an unknown track MoTrack's former DOM reader saw), every
/// stored value is kept native-only with stale associations instead. Throws ProjectError only when even that result's
/// legacy view would differ from `project`, so a conversion never changes data silently. The comparison matches each
/// family's tracks by identity: a stored list in another order than the export order converts, and the view then lists
/// it in export order.
[[nodiscard]] model::TrackerDocument typedDocumentFromReduced(const LegacyProject& project,
                                                              const std::optional<TrackerSource>& source,
                                                              bool associationsDropped = false,
                                                              TrackerReading reading = CURRENT_TRACKER_READING);

/// Whether a converted document kept the associations its native file records: bindings that opening neither dropped
/// nor left at an earlier reading must convert to known associations. The stale fallback of `typedDocumentFromReduced`
/// exists for files whose stored model the baseline's typed import cannot hold, such as ones a former reader wrote;
/// for a file this build saved, it would hide a defect of the bound conversion, so round-trip checks require this.
[[nodiscard]] bool keepsRecordedAssociations(const model::TrackerDocument& document,
                                             const std::optional<TrackerSource>& source,
                                             bool associationsDropped = false,
                                             TrackerReading reading = CURRENT_TRACKER_READING);

/// The key of an owner's caches: the live owner's runtime identity and its document revision, which also advances on
/// every update outside history and every assignment, so a restored or replaced value never matches an old view.
struct DocumentStamp
{
    std::uint64_t runtime = 0;
    std::uint64_t revision = 0;

    bool operator==(const DocumentStamp&) const = default;
};

/// The legacy view cache of one live owner (a document session or archive-group member). It is rebuilt at most once
/// per stamp, and a copy of the owner starts with an empty cache, so a view is never shared between copies.
/// Owner-thread only; the view it returns is immutable and may be handed to workers.
class LegacyViewCache
{
  public:
    LegacyViewCache() = default;
    LegacyViewCache(const LegacyViewCache& /*other*/) noexcept
    {}
    LegacyViewCache& operator=(const LegacyViewCache& other) noexcept
    {
        if (this != &other)
        {
            clear();
        }
        return *this;
    }
    LegacyViewCache(LegacyViewCache&&) noexcept = default;
    LegacyViewCache& operator=(LegacyViewCache&&) noexcept = default;
    ~LegacyViewCache() = default;

    /// The view of `document` at `stamp`, built only when the stamp differs from the cached one.
    [[nodiscard]] std::shared_ptr<const LegacyProject> view(const model::TrackerDocument& document, DocumentStamp stamp);
    /// Adopts a view built elsewhere, such as the first view built on the open worker.
    void prime(DocumentStamp stamp, std::shared_ptr<const LegacyProject> view);
    /// Brings the view of `from` to `to` by editing it in place, for an edit whose effect on the view the owner knows
    /// (a frame-keyed edit, so that a long tracking run does not rebuild the view for every mark). Only a view this
    /// cache built and nobody else holds is edited: one handed to a worker, or adopted from elsewhere, stays as it is
    /// and the next `view` rebuilds. False when nothing was edited.
    bool patch(DocumentStamp from, DocumentStamp to, const std::function<void(LegacyProject&)>& edit);
    void clear() noexcept;
    [[nodiscard]] std::optional<DocumentStamp> stamp() const noexcept;

  private:
    std::optional<DocumentStamp> m_Stamp;
    std::shared_ptr<const LegacyProject> m_View;
    /// The same object as `m_View` when this cache built it, for `patch`; null for an adopted view.
    std::shared_ptr<LegacyProject> m_Own;
};

} // namespace motrack
