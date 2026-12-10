#pragma once

#include "missing_data.hpp"
#include "paired_save.hpp"
#include "protected_originals.hpp"
#include "workspace_document.hpp"

#include <QCoreApplication>
#include <QString>
#include <QStringList>

#include <span>

namespace motrack
{

/// Translated text about data that a native project lost (docs/native-format.md, "Missing data"). Lost data cannot be
/// restored in MoTrack, so nothing here offers to.
class LostDataText
{
    Q_DECLARE_TR_FUNCTIONS(LostDataText)

  public:
    /// What a kind of lost field held, as a short noun phrase.
    [[nodiscard]] static QString kind(MissingKind kind);
    /// One line per record: whose data it was, then what it lost. The archive member comes first in a group's error.
    [[nodiscard]] static QStringList lines(std::span<const MissingData> missing);
    /// Why a project that lost data it cannot be opened without did not open, and that its file was not changed.
    [[nodiscard]] static QString refusedOpen();
    /// At most `MAX_LISTED` lines, then how many more there are, so that no message grows taller than the screen.
    [[nodiscard]] static QStringList limited(QStringList lines);
    /// The short notice of an open project with damage (`hasDamage`) or a protected original; empty without either.
    [[nodiscard]] static QString notice(const WorkspaceDocument& document);
    /// The paragraphs that explain an open project's damage: what was lost, the hidden tracks, the checksum, the
    /// protected original and Tracker export. Built from the document as it is now. `newNameRequired`: the project has no
    /// save path yet, so Save asks for one; after Save As it saves there, and only the original stays protected.
    [[nodiscard]] static QStringList summary(const WorkspaceDocument& document, bool newNameRequired);

    /// Why a write to `path` was refused (ProtectedDestinationError): it is, or could be, the original of a damaged
    /// project that is open. Says how to save instead; never `Different`.
    [[nodiscard]] static QString refusedDestination(DestinationCheck reason, const QString& path);
    /// Why a Tracker file of a damaged project is not written (DamagedProjectExportError).
    [[nodiscard]] static QString damagedExport();
    /// Why a paired save wrote nothing because of damage or a protected original; empty for any other result.
    [[nodiscard]] static QString pairedRefusal(const PairedSaveResult& result);

    static constexpr qsizetype MAX_LISTED = 20;
};

} // namespace motrack
