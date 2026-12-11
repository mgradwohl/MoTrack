#pragma once

#include "model/tracker_document.hpp"
#include "osp/source.hpp"
#include "workspace_document.hpp"

#include <QByteArray>
#include <QJsonObject>

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

/// Native version 7 (docs/tracker-document.md, "Native version 7"; docs/native-format.md, "Version 7"): the body that
/// a standalone document and each member of an archive group store. It holds the import baseline, the identity
/// sidecar, every typed field of every typed object by descriptor id with the writer's reading of each edited field,
/// the allocators, the media fields and MoTrack-only extension data. It never holds re-rendered Tracker XML, the
/// dependency graph, a history or a presentation order of the tracks.
namespace motrack::detail
{

enum class ChecksumResult : std::uint8_t;

inline constexpr int NATIVE_DOCUMENT_VERSION = 7;

/// Whether the first version-7 writer stores this field. The list is fixed: never add a field to it, because earlier
/// files do not store that field, and never remove one, because a damaged file would then open without it.
[[nodiscard]] bool isFirstVersion7Field(model::Family family, std::string_view field);

/// The reader of Tracker baselines a codec works with: the loader revision it writes as `readerRevision` and compares
/// stored revisions with, and its typed import of a parsed baseline. The application always uses
/// `currentNativeReader()`. Tests pass a variant to simulate an older or newer reader; a variant's documents still
/// carry `model::CURRENT_READER_REVISION` where their associations are known, since that is what this build's typed
/// document accepts.
struct NativeReader
{
    std::uint32_t revision = model::CURRENT_READER_REVISION;
    std::function<std::expected<model::TrackerDocument, model::DocumentError>(std::shared_ptr<const osp::Source>)> import;
    /// Whether every version-7 file stores this field, so one without it is damaged, whatever its revision. Only a field
    /// that a later build adds may be missing, from the files of earlier builds.
    std::function<bool(model::Family, std::string_view)> requiresField = isFirstVersion7Field;
};

/// This build's reader: `model::CURRENT_READER_REVISION` and B1's typed import with its (translated) refusals.
[[nodiscard]] const NativeReader& currentNativeReader();

/// The version-7 body of a document. Throws ProjectError for a document it cannot store exactly: a frame element bound
/// to a node other than its frame's in the writer's reading, a duration or time that is not finite, or an archive
/// member that no longer matches the baseline. Does not serialize the archive payload.
[[nodiscard]] QJsonObject encodeNativeDocument(const WorkspaceDocument& document, const NativeReader& reader = currentNativeReader());

/// Reads a version-7 body, without the file's checksum, whose result is `checksum` (native_checksum.hpp). When it does
/// not match, the values are still read, but the document is native-only. `archive` is the immutable payload the container owns, or null
/// for plain JSON. Throws ProjectError for anything that is not a valid body (docs/native-format.md lists the rules) and for a `requires`
/// entry this build does not implement. A body whose bindings do not hold with `reader` (a path that no longer names
/// an object of the recorded class, an object without an entry, a conflicting edited field, a refused baseline) opens
/// with every stored value, native-only, and stale associations instead of failing.
[[nodiscard]] WorkspaceDocument decodeNativeDocument(const QJsonObject& input,
                                                     std::shared_ptr<const TrackerArchive> archive,
                                                     ChecksumResult checksum,
                                                     const NativeReader& reader = currentNativeReader());

/// Bindings of native versions 4-6 in the form `staleBindings` keeps them: `{"trackOrdinals": [...]}` with each
/// record's `trackId`, `sourceIndex` and `kind` as version 4 wrote them.
[[nodiscard]] QJsonObject staleTrackOrdinals(const std::vector<TrackSourceBinding>& bindings);

/// Whether two typed documents hold the same state: `TrackerDocument`'s equality, except that a value that is not a
/// number equals itself, so a document that holds one (a saved `NaN`) equals its own copy read back from a file.
[[nodiscard]] bool sameTypedState(const model::TrackerDocument& left, const model::TrackerDocument& right);

/// The bytes of a native file's JSON, which every writer stores and checks. Qt's JSON parser drops a U+FEFF that begins
/// a string unless the string is escaped, so this writes the character as the escape `\\ufeff`.
[[nodiscard]] QByteArray nativeJson(const QJsonObject& object);

/// Whether the open that gave this document found damage that its file did not list.
[[nodiscard]] bool foundDamage(const WorkspaceDocument& document);

/// Whether a body read back holds what `document` holds: the typed state, the media fields, the archive association,
/// the stale bindings and the extension data. The writers check it before they replace a file.
[[nodiscard]] bool sameNativeDocument(const WorkspaceDocument& left, const WorkspaceDocument& right);

} // namespace motrack::detail
