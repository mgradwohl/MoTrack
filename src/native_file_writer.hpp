#pragma once

#include "archive_group.hpp"
#include "native_contents.hpp"
#include "native_envelope.hpp"
#include "native_sources.hpp"
#include "stored_media.hpp"
#include "workspace_document.hpp"

#include <QHash>
#include <QString>
#include <QUuid>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

class QFile;
class QFileDevice;

namespace motrack
{

// Writes the content of a version-8 native file into a file that is already open, and checks it (docs/native-format.md,
// "Saving", steps 2 and 3). It does not choose, create, sync, rename or remove a file. No command uses it yet.

/// A media file of this computer that is copied into the project.
struct LocalMedia
{
    QString path;
};

/// Media from inside an open version-8 file. Each block is checked before it is copied. Its position changes, and it must
/// not be used by another thread meanwhile.
struct MediaInProject
{
    std::shared_ptr<StoredMedia> media;
};

/// Media that was left out before, or is left out now: only its record is kept (`mediaLeftOut`).
struct MediaLeftOut
{
    MediaRecord record;
};

using MediaToSave = std::variant<LocalMedia, MediaInProject, MediaLeftOut>;

/// For each of a document's references, in order, its media and the original file name. `StoredReference::media` is here
/// an index into `NativeSave::media`. The writer changes a name that does not fit (`storedMediaNames`). Nothing if the
/// media stays linked or is in the document's archive.
using MediaInside = std::optional<std::vector<StoredReference>>;

struct StandaloneToSave
{
    QUuid id;
    WorkspaceDocument document; ///< `archivePayload` is its archive, if it has one.
    QString mediaProjectPath;   ///< Linked references without a retained location are relative to this project.
    MediaInside inside;
};

struct GroupToSave
{
    ArchiveGroup group;
    /// One for each member, or empty if the media of every member is in the archive.
    std::vector<MediaInside> inside;
};

using SourceToSave = std::variant<StandaloneToSave, GroupToSave>;

/// Everything that one save writes. It is a snapshot: nothing may change it during the save.
struct NativeSave
{
    /// Where the file will be. Links become relative to its folder, and it must not be one of the media files.
    QString destination;
    /// In the order of `view`, as the format needs it. Every ID is used once.
    std::vector<SourceToSave> sources;
    EnvelopeView view;
    /// Entries that no reference uses are ignored. Several entries can be the same media: it is then stored once.
    std::vector<MediaToSave> media;
};

/// Whether a local file is still the one that the session opened.
enum class LocalMediaAnswer : std::uint8_t
{
    Same,
    Changed,
    OtherIdentity, ///< Only the identity differs, so the student must confirm the file.
    Uncertain      ///< It could not be checked.
};

/// Gets the index in `NativeSave::media`, the path and the open file, which it may read and seek. Every answer but `Same`
/// stops the save, and so does a ProjectError from it, as `Uncertain`.
using LocalMediaCheck = std::function<LocalMediaAnswer(int media, const QString& path, QFileDevice& open)>;

struct NativeWriteOptions
{
    /// Asked once for each local file, before anything is written. Without it, a save with local files is refused.
    LocalMediaCheck checkLocal;
    /// Reads all media back from the new file and checks every block. Otherwise only its records, sizes and positions are
    /// checked. The bytes can come from the system's cache, so this does not prove what is on the drive.
    bool readMediaBack = false;
    /// Called on this thread with bytes. `total` never changes, `done` never gets smaller, and both are equal at the end. It counts
    /// each reading and writing of archives and media, but not `project.json`. It may set the cancellation. What it throws
    /// stops the save and is passed on as it is, also a ProjectError.
    std::function<void(qint64 done, qint64 total)> progress;
};

enum class NativeWriteFailure : std::uint8_t
{
    Cancelled,
    Refused, ///< The input breaks a rule or a limit of the format. Nothing was written.
    /// A local file is not the one that the session opened, or it changed during the save. Or the project file with the
    /// stored media changed.
    MediaChanged,
    MediaOtherIdentity,
    MediaUncertain,    ///< Nothing could show whether a local file is still the same.
    MediaUnreadable,   ///< The system could not read it. **This is not damage.**
    MediaInUse,        ///< Another program has the file open for writing. Only on Windows.
    MediaDamaged,      ///< Stored media does not match its checksums.
    ArchiveUnreadable, ///< The temporary copy of a Tracker archive could not be read, or is not the same any more.
    NoSpace,           ///< The drive is full.
    TooLarge,          ///< Only for a copy of media: the drive cannot have a file of this size (FAT32: 4 GiB).
    WriteFailed,
    CheckFailed ///< The written file is not what was to be saved, or could not be read again.
};

class NativeWriteError final : public ProjectError
{
  public:
    NativeWriteError(NativeWriteFailure failure, const std::string& message, std::optional<int> media = {}, QString cause = {});
    [[nodiscard]] NativeWriteFailure failure() const noexcept
    {
        return m_Failure;
    }
    /// The index in `NativeSave::media`, if the error is about one file.
    [[nodiscard]] std::optional<int> media() const noexcept
    {
        return m_Media;
    }
    /// What the system said when it happened. Empty if it said nothing.
    [[nodiscard]] const QString& cause() const noexcept
    {
        return m_Cause;
    }

  private:
    NativeWriteFailure m_Failure;
    std::optional<int> m_Media;
    QString m_Cause;
};

/// What the file has for one experiment, so that a session can adopt it.
struct WrittenExperiment
{
    QUuid id;
    std::vector<std::string> references;                ///< Links relative to the destination, or the stored names.
    std::optional<std::vector<StoredReference>> stored; ///< Here, the index is the one in `CheckedNativeFile::media`.
    QHash<QString, QString> mediaLocations;             ///< As in `NativeSaveResult`. Empty for stored media.
};

namespace detail
{
struct NativeFileAccess;
}

/// A file that was written completely and then checked through its own handle. **Only `writeNativeFile` makes one,** so
/// code that replaces a file can ask for it. It says nothing about whether the bytes are on the drive already.
class CheckedNativeFile
{
  public:
    /// With the new save ID and the digest of every archive, as `matchNativeContents` needs it for the next save.
    [[nodiscard]] const NativeContents& contents() const noexcept
    {
        return m_Contents;
    }
    [[nodiscard]] const std::vector<MediaRecord>& media() const noexcept
    {
        return m_Media;
    }
    /// In the order of the sources and their members.
    [[nodiscard]] const std::vector<WrittenExperiment>& experiments() const noexcept
    {
        return m_Experiments;
    }
    /// For each entry of `NativeSave::media`, its record here, or nothing if no reference uses it.
    [[nodiscard]] const std::vector<std::optional<int>>& recordOf() const noexcept
    {
        return m_RecordOf;
    }

    /// Whether every block of the media was read again from the new file and matched. Otherwise wrong bytes of media in the
    /// new file would not be known. A file that replaces the only copy of stored media needs this.
    [[nodiscard]] bool mediaReadBack() const noexcept
    {
        return m_MediaReadBack;
    }

  private:
    friend struct detail::NativeFileAccess;
    CheckedNativeFile() = default;

    NativeContents m_Contents;
    std::vector<MediaRecord> m_Media;
    std::vector<WrittenExperiment> m_Experiments;
    std::vector<std::optional<int>> m_RecordOf;
    bool m_MediaReadBack = false;
};

/// Writes a version-8 file with a new save ID into `output`, and then opens it through the same handle with the readers of
/// this build. `output` must be an empty regular file that is open for reading and writing, without Qt's buffer, and that
/// nobody else uses. Run it on a worker. The memory for media is bounded by one block and the block tables.
///
/// Throws NativeWriteError with the first error, or what a callback threw (see there). **After an error the content of
/// `output` is undefined.** If anything was written, this tries to empty the file, so that nobody takes it for a project.
///
/// Media is found to be the same only by its content. Local files with the size of other media are read once before
/// anything is written, unless the file system says that two paths are the same file. All other media is read once. If a
/// local file has the same content as stored media, its bytes are used, so damage of the stored media does not matter.
///
/// **What nothing can find:** on a drive without file identities, a local file that was replaced by another one of the same
/// size with the old time. The save then stores the other file, with right checksums. If that happens between the
/// comparison with equal media and the copy, the digest shows it.
[[nodiscard]] CheckedNativeFile writeNativeFile(QFileDevice& output,
                                                const NativeSave& save,
                                                const NativeWriteOptions& options = {},
                                                const std::atomic_bool* cancelled = nullptr);

/// The names under which a document stores its media, one for each reference. A name that `isStoredMediaName` accepts
/// stays as it is. Otherwise only its last part is used, characters that a system refuses become "_", marks for the
/// direction of text and dots and spaces at the end go, a device name gets "_" at its start, and a long name loses its
/// middle, but never its extension. Different media gets different names, also where case does not count, by a number
/// before the extension. The result depends only on the input, and is its own result.
[[nodiscard]] std::vector<StoredReference> storedMediaNames(std::span<const StoredReference> references);

namespace detail
{
/// Other files and limits for tests, and what `saveNativeFile` has chosen before.
struct NativeWriting
{
    /// The ID of this save. Never use one twice. Without it, the writer makes one.
    std::optional<QUuid> saveId;
    /// Opens a local media file. Without it, `openProjectFile`.
    std::function<std::unique_ptr<QFile>(const QString& path)> openLocal;
    SourceReading reading;
    /// Called after the file is complete and before it is checked.
    std::function<void()> written;
};

[[nodiscard]] CheckedNativeFile writeNativeFile(QFileDevice& output,
                                                const NativeSave& save,
                                                const NativeWriteOptions& options,
                                                const NativeWriting& writing,
                                                const std::atomic_bool* cancelled = nullptr);
} // namespace detail

} // namespace motrack
