#pragma once

#include "legacy_project.hpp"
#include "model/tracker_document.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <variant>
#include <vector>

/// Composition of standard Tracker exports (docs/tracker-document.md, "From state to SourceEdits", slice B2.3).
///
/// `composeTrackerExport` composes the edits of an export from a typed document's state through the field descriptors
/// and renders them under O8. The checks that encode Tracker's behavior are admission checks, run on the legacy view and
/// the baseline before anything is composed and on the composed output before anything is written; the last of them is
/// the reimport check. It is the production export since B2.4b. B1's composition, which diffs the reduced project
/// against a fresh import of its source, stays only as the comparison: tests and the corpus probe install an observer,
/// under which every export is composed both ways, and a different decision or different bytes fails them. Production
/// runs no comparison. B3 deletes B1's composition.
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

/// B1's composition (the production export until B2.4b, now the comparison; B3 deletes it): the reduced project diffed
/// against a fresh import of its source, sharing the admission checks and patchers of the descriptor composition.
/// Production still calls it for one thing, the wording of the refusal of a document without known associations,
/// which the descriptor composition refuses whatever it holds. Throws ProjectError.
[[nodiscard]] std::string composeLegacyExport(const LegacyProject& project, const TrackerSource& source, const ExportMedia& media);

/// A composition's result: the exported XML, or the refusal message.
struct CompositionRefusal
{
    std::string message;

    bool operator==(const CompositionRefusal&) const = default;
};
using CompositionOutcome = std::variant<std::string, CompositionRefusal>;

/// The descriptor composition of the same export as B1's, compared with B1's outcome: the exit criterion of B2.3 is the
/// same decision, and the same bytes where both accept.
struct CompositionComparison
{
    CompositionOutcome legacy;
    CompositionOutcome descriptor;

    [[nodiscard]] bool sameDecision() const noexcept;
    /// The same decision and, for exports, the same bytes; refusals may give different reasons.
    [[nodiscard]] bool equivalent() const noexcept;
    /// Also the same refusal message.
    [[nodiscard]] bool identical() const noexcept;
    /// A one-line account of a difference, or of the agreement.
    [[nodiscard]] std::string describe() const;
};

/// Composes the export B1 composed from `project` and `source` with the descriptors, from the typed document the reduced
/// model converts to, and compares the two outcomes.
[[nodiscard]] CompositionComparison compareWithDescriptorComposition(const LegacyProject& project,
                                                                     const TrackerSource& source,
                                                                     const ExportMedia& media,
                                                                     CompositionOutcome legacy);

/// Called with both compositions of every export while it is installed: the production export of a typed document
/// (the descriptor composition) with B1's composition of its legacy view, and B1's export of a reduced model
/// (`renderTrackerProject`, tests only) with the descriptor composition of the document it converts to. Unset in
/// production, which then composes once; tests and the corpus probe install it before exporting.
using CompositionObserver = void (*)(const CompositionComparison& comparison);
void setCompositionObserver(CompositionObserver observer) noexcept;
[[nodiscard]] CompositionObserver compositionObserver() noexcept;

} // namespace detail
} // namespace motrack
