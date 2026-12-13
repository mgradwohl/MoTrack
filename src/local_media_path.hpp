#pragma once

#include <QString>

#include <array>
#include <cstdint>
#include <optional>
#include <string>

class QFileDevice;

namespace motrack
{
/// Physical save destination, including a file alias whose target does not exist yet.
/// Returns empty for cyclic aliases or missing parent directories.
[[nodiscard]] QString localProjectPath(const QString& projectPath);
/// Physical parent of an existing project, or its existing parent when the project has not been saved yet.
/// Resolves directory/file aliases before relative media paths are interpreted. Missing parents return empty.
[[nodiscard]] QString localProjectDirectory(const QString& projectPath);
/// Resolves local media using the physical project directory. Archive/URL references return empty.
/// Existing paths are canonicalized before '..' can be lexically collapsed across a symbolic link.
[[nodiscard]] QString resolveLocalMediaPath(const QString& projectPath, const std::string& reference);
/// Refresh an already resolved physical path, including missing targets and restored file aliases.
/// Unlike a serialized Tracker reference, a physical path may contain literal archive delimiters.
[[nodiscard]] QString physicalLocalFilePath(QString path);
/// The file system's identity of an existing file: its volume and file id, as std::filesystem::equivalent compares
/// them. Two paths share it exactly when they name one file, whether through case variants, aliases, hard links or
/// Windows short names. Empty for a missing or unreadable file, and where fileIdentityKey finds no identity.
/// sameLocalFile and tabsetIdentityKey both use it. An id names a file only while it exists: a later file can get the
/// id of a deleted one, so a stored identity must not stand alone for a file that may have gone since.
[[nodiscard]] std::optional<QString> localFileIdentity(const QString& path);
/// The same for the file that is open, also if its path leads to another file by now.
[[nodiscard]] std::optional<QString> localFileIdentity(const QFileDevice& open);
/// Which file this is and when it last changed, as the file system says without reading it. Times are in the units of the
/// platform and only comparable with each other.
struct LocalFileStamp
{
    QString identity; ///< As in localFileIdentity.
    qint64 size = 0;
    std::array<qint64, 2> modified{}; ///< A program can set this one back.
    std::array<qint64, 2> changed{};  ///< The last change of content or attributes: ctime, or ChangeTime on Windows.

    bool operator==(const LocalFileStamp&) const = default;
};
/// Empty unless the file system gives every value, so that a missing value never looks like an equal one. Equal stamps
/// do not prove equal content: see currentReading.
[[nodiscard]] std::optional<LocalFileStamp> localFileStamp(const QString& path);
/// The same for the file that is open, also if its path leads to another file by now.
[[nodiscard]] std::optional<LocalFileStamp> localFileStamp(const QFileDevice& open);
/// Writes the data of an open file to the drive. An atomic replacement does this itself, right before it renames the
/// file, and ignores errors. Done earlier, it does not lengthen the time between a last check and the replacement.
/// False if the data could not be written, so that nothing is replaced with it. A drive that does not support this is no
/// error.
[[nodiscard]] bool syncLocalFile(QFileDevice& open);
/// Whether this error of the platform (errno, or GetLastError) says that data could not be written to the drive.
[[nodiscard]] bool isWriteError(int error);
/// The identity key of a volume serial or device and a 128-bit file id (`high`, `low`). Empty when either is zero:
/// some network redirectors answer id 0 for every file, and a zero serial does not tell their shares apart, so such
/// files compare by name rather than all as one file.
[[nodiscard]] std::optional<QString> fileIdentityKey(std::uint64_t volume, std::uint64_t high, std::uint64_t low);
/// Whether the file system says that two paths name one file now. Empty where it cannot tell, as for a missing or
/// unreadable file. It never compares the spelling of the paths. Both files must exist at the time, so this is no
/// comparison with a file as it was earlier.
[[nodiscard]] std::optional<bool> equivalentLocalFiles(const QString& first, const QString& second);
/// The decision of equivalentLocalFiles, from both identities and what std::filesystem::equivalent says. Identities
/// that match, or a "same" of the file system where both exist, mean the same file: each identity was read with only
/// its own file open, and the file system can compare both while they are open, which is when Windows guarantees them.
/// So identities that differ are no proof. Without both, a "same" of the file system is no answer either: some network
/// drives give id 0 for every file, and MSVC's equivalent compares the ids as they are. Only a "different" of the file
/// system, without identities that match, means different files.
[[nodiscard]] std::optional<bool>
equivalentFiles(const std::optional<QString>& first, const std::optional<QString>& second, std::optional<bool> fileSystem);
/// Compare existing file identities using the actual filesystem, preserving distinct case/Unicode spellings.
/// Missing paths compare by their absolute spelling; callers resolve directory aliases first.
[[nodiscard]] bool sameLocalFile(const QString& first, const QString& second);

namespace detail
{
/// Only for tests: with true, every drive answers as a network drive that gives id 0 for each file. So no file has an
/// identity or a stamp, and the file system takes any two existing files for the same one.
void hideFileIdentities(bool hide) noexcept;
} // namespace detail
} // namespace motrack
