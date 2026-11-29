#pragma once

#include "legacy_project.hpp"
#include "model/tracker_document.hpp"

namespace motrack
{

[[nodiscard]] bool hasTrackIdCapacity(const LegacyProject& project);
/// Whether a typed document can still create a track: its counter stays below the countdown identities.
[[nodiscard]] bool hasTrackIdCapacity(const model::TrackerDocument& document);
/// Allocate a document-scoped identity. Zero is reserved; exhaustion throws ProjectError.
[[nodiscard]] TrackId allocateTrackId(LegacyProject& project);
/// Reject zero/duplicate identities and a counter that could reuse an existing identity.
void validateTrackIdentities(const LegacyProject& project);

} // namespace motrack
