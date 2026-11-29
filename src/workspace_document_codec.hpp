#pragma once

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
/// Accepts standalone document versions 1–5; group-envelope dispatch belongs to the group reader. Every version opens
/// into a typed document through `typedDocumentFromReduced` (docs/tracker-document.md, "Reading versions 1–6").
[[nodiscard]] WorkspaceDocument decodeWorkspaceDocument(const QJsonObject& input, std::shared_ptr<const TrackerArchive> archive);
/// Produces version-5 metadata from the document's legacy view, without serializing or duplicating the archive
/// payload.
[[nodiscard]] QJsonObject encodeWorkspaceDocument(const WorkspaceDocument& document);

} // namespace motrack::detail
