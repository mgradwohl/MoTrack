#pragma once

#include "legacy_project.hpp"
#include "model/tracker_document.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

/// Composition of standard Tracker exports (docs/tracker-document.md, "From state to SourceEdits", slice B2.3).
///
/// `composeTrackerExport` composes the edits of an export from a typed document's state through the field descriptors
/// and renders them under O8. The checks that encode Tracker's behavior are admission checks, run on the legacy view and
/// the baseline before anything is composed and on the composed output before anything is written; the last of them is
/// the reimport check. No command of the application uses it since the maintainer's
/// decision that MoTrack saves only `.motrack` (docs/migration-plan.md); it goes with the Tracker writers (#470).
/// B1's composition, which diffs the reduced project against a fresh import of its source, goes with it.
namespace motrack
{

/// The linked media of a standard export.
enum class LinkedMedia : std::uint8_t
{
    None,
    Images,
    Movie
};

struct ExportMedia
{
    LinkedMedia kind = LinkedMedia::None;
    /// A linked movie's decoded frame times in seconds, which its path patch checks against the clip timing.
    std::span<const double> frameTimes{};
};

/// The order in which the live elements of `tracks` are exported, which is B1's: bound objects in baseline order, then
/// created point masses and created vectors, each in ascending identity. It is derived, not stored, and the track list
/// has no other order: the legacy view lists each family's tracks in it.
[[nodiscard]] std::vector<model::ObjectId> exportOrder(const model::TrackerDocument& document);

/// The standard export of a typed document with known associations: its baseline with the edits its state implies.
/// The media extension holds the references as the destination spells them. Throws ProjectError with the reason an
/// export is refused; returns the baseline's bytes when nothing changed.
[[nodiscard]] std::string composeTrackerExport(const model::TrackerDocument& document, const ExportMedia& media = {});

namespace detail
{

/// The broad reference rule the composition applies after a label change, a creation or a removal: every saved reference
/// of the document (typed reference fields and slots of untyped owners) renders `Faithful`, so that Tracker binds each name
/// it reloads to the same object, or to the same unresolved candidates. Throws ProjectError naming the owner, field and name.
void requireFaithfulReferences(const model::TrackerDocument& document);

/// B1's composition, which the writers' unit tests still compare with: the reduced project diffed against a fresh import
/// of its source, sharing the admission checks and patchers of the descriptor composition. The writer calls it for one
/// thing, the wording of the refusal of a document without known associations, which the descriptor composition refuses
/// whatever it holds. Throws ProjectError.
[[nodiscard]] std::string composeLegacyExport(const LegacyProject& project, const TrackerSource& source, const ExportMedia& media);

} // namespace detail
} // namespace motrack
