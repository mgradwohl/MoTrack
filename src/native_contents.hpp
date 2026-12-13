#pragma once

#include <QByteArray>
#include <QByteArrayView>
#include <QString>
#include <QUuid>

#include <atomic>
#include <cstdint>
#include <expected>
#include <vector>

class QIODevice;

namespace motrack
{

struct ContainerDirectory;

/// What a version-8 file holds, **except for the content of its media,** so that gigabytes need not be read to recognize
/// it (docs/native-format.md, "Damaged sources").
///
/// The same bytes always give the same values, also if the headers or the content of some media are damaged. The reverse
/// is not true. These differences do not count: other media bytes with the same records, other headers of media, other
/// positions, and other unused fields of the ZIP. Then two files look the same here, which is the safe mistake: one of
/// them is not replaced.
struct NativeContents
{
    qint64 size = 0; ///< Of the whole file.
    QUuid saveId;
    QByteArray directoryDigest; ///< SHA-256 of the name, size and CRC-32 of every entry, also of the media.
    QByteArray projectDigest;   ///< SHA-256 of the exact bytes of `project.json`, which has the records of the media.
    /// SHA-256 of the content of each archive as it is, also if its record has another one. Empty if it was not read, or
    /// if its header is damaged, so that nobody knows where it starts.
    std::vector<QByteArray> archiveDigests;

    bool operator==(const NativeContents&) const = default;
};

/// Whether `now` can be the file that `known` describes. An archive without a digest in `known` says nothing.
///
/// A writer can ask the same before it replaces a file that was opened or saved earlier (docs/native-format.md,
/// "Saving", step 5): `known` is then from `NativeSources::contents` or from its own last save, and `now` is what
/// `readNativeContents` finds at the target.
[[nodiscard]] bool matchesNativeContents(const NativeContents& known, const NativeContents& now);

/// The contents without the archives, for a reader that has the directory and `project.json` already.
[[nodiscard]] NativeContents describeNativeContents(const ContainerDirectory& directory, qint64 size, const QByteArray& projectDigest);

/// Reads the directory, the headers, `save`, `project.json` and the archives, and never the content of media. `input` must
/// be as `readContainerDirectory` needs it. Throws ContainerReadError if the system cannot read it, or if its size or time
/// changes meanwhile, and ProjectError if it is no version-8 file with a directory that can be read, and when cancelled.
[[nodiscard]] NativeContents readNativeContents(QIODevice& input, const std::atomic_bool* cancelled = nullptr);

enum class NativeContentsFailure : std::uint8_t
{
    NoContainer, ///< The bytes show that this is no version-8 file, or that its directory or `project.json` is damaged.
    NoAnswer     ///< It could not be read, changed meanwhile, or is in use, or the reading was cancelled.
};
using NativeReading = std::expected<NativeContents, NativeContentsFailure>;

/// The same for the file at `path`. It does not throw. Never call it on the GUI thread: the archives can be large.
[[nodiscard]] NativeReading readNativeContents(const QString& path, const std::atomic_bool* cancelled = nullptr);

namespace detail
{
/// `readNativeContents` for an open file, without exceptions.
[[nodiscard]] NativeReading nativeReading(QIODevice& input, const std::atomic_bool* cancelled = nullptr);
/// SHA-256. Throws ProjectError when cancelled.
[[nodiscard]] QByteArray digestOf(QByteArrayView bytes, const std::atomic_bool* cancelled = nullptr);
} // namespace detail

} // namespace motrack
