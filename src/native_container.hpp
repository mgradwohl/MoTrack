#pragma once

#include "legacy_project.hpp"

#include <QByteArray>
#include <QUuid>

#include <atomic>
#include <cstdint>
#include <optional>
#include <vector>

class QIODevice;

namespace motrack
{

// The container of a version-8 native file: a ZIP with stored entries (docs/native-format.md, "Container").
// This part knows nothing about the JSON. So it does not compare the entries with the envelope.

/// `tracker/<n>.trz`, one for each source at most.
inline constexpr int MAX_CONTAINER_ARCHIVES = 256;
/// All of them together. Each one can have MAX_TRACKER_ARCHIVE_BYTES.
inline constexpr qint64 MAX_CONTAINER_ARCHIVE_BYTES = qint64{2} * 1024 * 1024 * 1024;
/// `media/<n>`. Media that was left out has a number too, so this also limits `n`.
inline constexpr int MAX_CONTAINER_MEDIA = 20'000;
/// About 200 bytes for each possible entry. The pinned libarchive needs less than 110.
inline constexpr qint64 MAX_CONTAINER_DIRECTORY_BYTES = qint64{4} * 1024 * 1024;

/// The system could not read the file. This says nothing about its content, and another try can succeed.
class ContainerReadError : public ProjectError
{
  public:
    using ProjectError::ProjectError;
};

enum class ContainerEntryKind : std::uint8_t
{
    Save,
    Archive,
    Media,
    ProjectJson
};

struct ContainerEntry
{
    QByteArray name; ///< As in the file, and always canonical. Never a path.
    ContainerEntryKind kind = ContainerEntryKind::Save;
    int index = 0;     ///< The `n` of an archive or a media file, otherwise 0.
    qint64 size = 0;   ///< In bytes, from the directory.
    quint32 crc32 = 0; ///< From the directory. Only `save` is compared with it here.
    /// Where the content starts in the file. Empty if the entry is damaged: its local header or data descriptor does not
    /// match the directory, or could not be read. **This does not prove that the content is right,** or even that it
    /// starts here: some damage looks like a longer header. Only the checksums in the envelope show that.
    std::optional<qint64> dataPosition;
    /// There is no `dataPosition` because the system could not read the header or the descriptor. So nothing shows that
    /// the entry is damaged.
    bool unreadable = false;
};

struct ContainerDirectory
{
    QUuid saveId;                         ///< The content of `save`.
    ContainerEntry save;                  ///< Never damaged.
    ContainerEntry project;               ///< Never damaged, and at most MAX_WORKSPACE_JSON_BYTES long.
    std::vector<ContainerEntry> archives; ///< By index, without gaps.
    std::vector<ContainerEntry> media;    ///< By index. There can be gaps.
};

/// Reads and checks the directory, every local header and data descriptor, and `save`. It does not read the content of
/// the other entries. The caller owns `input`, which must be open for reading, seekable and not in text mode. Its
/// position changes. Open a QFile unbuffered: otherwise an error in bytes that nobody asked for counts too. **The result is valid only with
/// this open handle:** another one can lead to another file. Throws ContainerReadError if the system cannot read what is needed to open the
/// file, and ProjectError if the file is refused, and when cancelled. An archive or a media file with a wrong local header or descriptor,
/// or one that cannot be read, does not refuse the file. It has no `dataPosition`.
[[nodiscard]] ContainerDirectory readContainerDirectory(QIODevice& input, const std::atomic_bool* cancelled = nullptr);

/// Whether a file that was refused is still a version-8 project: it starts with the entry `save`, or its directory is
/// readable and has one. Throws ContainerReadError, and ProjectError when cancelled.
[[nodiscard]] bool isContainer(QIODevice& input, const std::atomic_bool* cancelled = nullptr);

/// The ID in the entry `save` if the file starts with it, also if the rest is missing or damaged. Nothing if it starts with
/// anything else. Throws ContainerReadError if it cannot be read, and ProjectError when cancelled.
[[nodiscard]] std::optional<QUuid> readFirstSaveId(QIODevice& input, const std::atomic_bool* cancelled = nullptr);

/// Reads `save` again, for example to find out whether the file changed. Throws ProjectError if it is not a valid ID or
/// does not match its CRC-32, and when cancelled, and ContainerReadError if it cannot be read.
[[nodiscard]] QUuid readContainerSaveId(QIODevice& input, const ContainerDirectory& directory, const std::atomic_bool* cancelled = nullptr);

/// The bytes of `project.json`. It neither parses them nor checks their CRC-32: the envelope has a better checksum, and
/// after damage the project can often still be read, as unverified. Throws ContainerReadError if the bytes cannot be
/// read, and ProjectError if the file is shorter now, and when cancelled.
[[nodiscard]] QByteArray
readContainerProject(QIODevice& input, const ContainerDirectory& directory, const std::atomic_bool* cancelled = nullptr);

namespace detail
{
/// Reads `size` bytes, or fewer if the file ends before. The caller bounds the memory. Throws ContainerReadError if the
/// system reports an error, also together with bytes, or an end that is not there. Throws ProjectError when cancelled.
[[nodiscard]] QByteArray readPart(QIODevice& input, qint64 offset, qint64 size, const std::atomic_bool* cancelled = nullptr);
} // namespace detail

} // namespace motrack
