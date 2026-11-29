#pragma once

#include "native_checksum.hpp"
#include "workspace_document.hpp"

#include <QJsonObject>

#include <memory>
#include <optional>

namespace motrack::detail
{

/// The reduced model that native versions 1–5 store, as the reader presents it (defaults applied, an earlier reading
/// migrated where that is safe) before it becomes a typed document.
struct ReducedDocument
{
    LegacyProject project;
    std::optional<TrackerSource> source;
    /// Opening dropped the stored source associations: bindings that no longer name the source's tracks, values of an
    /// outdated reading, or a source the reader refuses. `source` then holds no bindings.
    bool associationsDropped = false;
    /// Every other field of the document. Its `project` is not set.
    WorkspaceDocument document;
};

/// Decodes the reduced model. The archive is not checked against the document here.
[[nodiscard]] ReducedDocument decodeReducedDocument(const QJsonObject& input, std::shared_ptr<const TrackerArchive> archive);
/// Shared native metadata codec. The supplied archive is the immutable payload owned by the container.
/// Accepts standalone documents of versions 1–5 and 7; group-envelope dispatch belongs to the group reader. Versions
/// 1–5 open into a typed document through `typedDocumentFromReduced` (docs/tracker-document.md, "Reading versions
/// 1–6"), version 7 through `decodeNativeDocument`. A higher version is refused with a message naming a newer MoTrack.
/// Protects the file at `path`, which `storage` was read from, if this open found lost data in it. Decoding cannot do
/// it, because it does not know the file. Everything that reads and decodes a file to open it must call this.
void protectDamagedOriginal(WorkspaceDocument& document,
                            const QString& path,
                            const WorkspaceStorage& storage,
                            const std::atomic_bool* cancelled);
[[nodiscard]] WorkspaceDocument
decodeWorkspaceDocument(const QJsonObject& input, std::shared_ptr<const TrackerArchive> archive, ChecksumResult checksum);
/// Produces the version-7 body (native_document.hpp) without serializing or duplicating the archive payload, and
/// decodes it again: a body that would not reopen as the document it was written from throws ProjectError, so no
/// writer stores it.
[[nodiscard]] QJsonObject encodeWorkspaceDocument(const WorkspaceDocument& document);
/// The exact JSON bytes of a version-7 file, with its checksum, after the same check of these bytes.
[[nodiscard]] QByteArray encodeWorkspaceFile(const WorkspaceDocument& document, const std::atomic_bool* cancelled = nullptr);
/// The archive rules of a document: an embedded payload excludes an external reference, and a known member exists in
/// the payload with exactly the baseline's bytes. Throws ProjectError.
void validateDocumentArchive(const WorkspaceDocument& document);

} // namespace motrack::detail
