#pragma once

#include "archive_group.hpp"
#include "missing_data.hpp"
#include "native_contents.hpp"
#include "native_envelope.hpp"
#include "protected_originals.hpp"
#include "tracker_archive.hpp"
#include "workspace_document.hpp"

#include <QByteArray>
#include <QString>
#include <QUuid>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <variant>
#include <vector>

class QIODevice;

namespace motrack
{

// Opens the sources of a version-8 native file (docs/native-format.md, "Damaged sources"). No window uses it yet.

/// What the archives of one file may extract together.
inline constexpr qint64 MAX_SOURCES_EXTRACTED_BYTES = qint64{2} * 1024 * 1024 * 1024;

/// How many files and folders these archives may have together, also the folders that only a longer name implies.
inline constexpr qint64 MAX_SOURCES_EXTRACTED_PATHS = 65'536;

/// One media file that an experiment uses from inside its project file. `openStoredMedia` needs the record and the name.
struct StoredReference
{
    int media = 0; ///< The index in `NativeSources::media`. That record can be damaged or `missing`.
    QString name;  ///< The original file name, which `isStoredMediaName` accepts.

    bool operator==(const StoredReference&) const = default;
};

/// An experiment, also one that could not be opened.
struct NativeExperiment
{
    QUuid id;
    /// Only for messages: the Tracker file in the archive, or the first media file. Short and without control
    /// characters. Empty if the file does not say it.
    QString name;
    /// One for each of the document's references, in order. Nothing if its media is linked or in its archive, or if the
    /// source has a problem.
    std::optional<std::vector<StoredReference>> stored;
};

struct NativeSource
{
    std::optional<QUuid> groupId; ///< Nothing for a standalone experiment.
    /// A standalone experiment has one. A group has one for each member, in the same order as `ArchiveGroup::members`.
    std::vector<NativeExperiment> experiments;
    /// Nothing exactly if there is a problem. A document is as the readers of version 7 give it: linked media is still
    /// relative to the project file, an external `archiveReference` is not open yet, and `protectedOriginal` is not set.
    std::variant<std::monostate, WorkspaceDocument, ArchiveGroup> content;
    /// The reason names the experiment where it is known.
    std::optional<SourceProblem> problem;
    /// With some problems: what the source has lost, so that the window can show a translated list.
    std::vector<MissingData> missing;
};

struct NativeSources
{
    QUuid saveId;
    EnvelopeView view; ///< It can name experiments that could not be opened.
    std::vector<MediaRecord> media;
    std::vector<NativeSource> sources; ///< As in the file. At least one, but maybe none could be opened.
    /// What this open read, to recognize the file later, also if it is damaged. An archive that was not read has no digest.
    NativeContents contents;
    /// Whether the checksum matches. If not, every document is `Verification::FoundUnverified`.
    bool verified = false;
    /// Whether this open found damage, so that MoTrack must not replace the file. This does not protect it: see `protectNativeSources`. A
    /// source or media that could only not be read does not count, but no file may be written without it either.
    bool mustProtect = false;
};

/// Reads a whole version-8 file except for the content of its media, through one open file. Archives are extracted to
/// temporary files, which their documents own. Run it on a worker.
///
/// What is wrong with one source is in `NativeSource::problem`, and the others open. Throws ProjectError if the file is
/// refused, and when cancelled, and ContainerReadError if the system could not read it, or if it changed while it was
/// read. No temporary file stays then.
///
/// **What looks like damage can be a change by another program.** Before damage is reported, the size, the time, the
/// directory, `save` and `project.json` are read again through the same handle. If only other bytes changed, and the
/// system does not show it in the file's time, nothing can tell the two apart.
[[nodiscard]] NativeSources readNativeSources(const QString& path, const std::atomic_bool* cancelled = nullptr);

/// Protects the file if `opened` says so, and gives every document its copy of the protection. Otherwise it does nothing and
/// returns null. `opened` must come from `path`, and the errors are those of `protectNativeFile`. **If this throws, do not use `opened`:**
/// its documents are damaged and not protected, or the file is another one by now. Run it on a worker, before
/// anything else uses the documents. Keep the result too: maybe no document could be opened.
[[nodiscard]] std::shared_ptr<const ProtectedOriginal>
protectNativeSources(const QString& path, NativeSources& opened, const std::atomic_bool* cancelled = nullptr);

/// Whether a document can have this name for stored media: a file name without a folder that every system can have, and
/// that shows what it is. The rules are those for the members of Tracker archives, with at most 255 bytes of UTF-8 and
/// without control characters, also those for the direction of text. A writer must shorten or change other names.
[[nodiscard]] bool isStoredMediaName(std::string_view name);

namespace detail
{
/// Other limits and answers for tests.
struct SourceReading
{
    qint64 extractedBytes = MAX_SOURCES_EXTRACTED_BYTES;
    qint64 archiveExtractedBytes = MAX_TRACKER_EXTRACTED_BYTES; ///< Of each archive. A larger value has no effect.
    qint64 extractedPaths = MAX_SOURCES_EXTRACTED_PATHS;
    /// The free bytes for temporary files, or nothing if they are unknown. Without it, the system is asked.
    std::function<std::optional<qint64>()> freeSpace;
    std::function<void(const TrackerArchiveCopy&)> copied; ///< After each archive was copied and checked.
    std::function<void(const TrackerArchive&)> extracted;  ///< After each archive was extracted.
};

/// The same for a file that is already open. It must be as `readContainerDirectory` needs it.
[[nodiscard]] NativeSources
readNativeSources(QIODevice& input, const SourceReading& reading = {}, const std::atomic_bool* cancelled = nullptr);
} // namespace detail

} // namespace motrack
