#pragma once

#include "legacy_project.hpp"
#include "local_media_path.hpp"

#include <QByteArray>
#include <QString>

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <shared_mutex>

namespace motrack
{

/// What a file holds.
struct FileContents
{
    qint64 size = 0;
    QByteArray sha256;

    bool operator==(const FileContents&) const = default;
};

/// The contents of a file now. Empty if it cannot be read, changes while it is read, or `cancelled` is set. `stamp` gets
/// the stamp of the same open file, if that was equal before and after reading. So it belongs to these contents.
[[nodiscard]] std::optional<FileContents>
readFileContents(const QString& path, const std::atomic_bool* cancelled = nullptr, std::optional<LocalFileStamp>* stamp = nullptr);

/// A damaged native file that an open project came from, as it was when it was opened. MoTrack must not replace it.
/// Runtime only: never serialized, because its path can hold personal names. Create it with `protectOriginal`.
struct ProtectedOriginal
{
    QString physicalPath;
    /// Its bytes when it was protected. They are the only sure way to find it after it was moved: an identity is only
    /// guaranteed while a file is open, and on FAT it can change when a file is renamed. Empty only while
    /// `protectOriginal` still reads the file, never in what it returns.
    std::optional<FileContents> contents;
    /// `localFileIdentity` when the file was protected. Empty where the file system has no identity for it. The same one
    /// means that a file could be the original. A different one means nothing.
    std::optional<QString> identity;
};

/// Protects a file until the last copy of the result is gone. Every document, snapshot and group that came from the file
/// keeps a copy, so the protection lasts as long as its project is open, also after it was saved to another file, and
/// ends when it is closed. Several projects can protect one file. Any thread may call this.
///
/// The list is shared by the whole process because most writers do not know the damaged project: another open project
/// can write to its file, and paired-save recovery has no document at all. Other programs, and another running copy of
/// MoTrack, do not see it.
///
/// The file is protected before this reads it, so that no writer of this process can replace it meanwhile. It waits for
/// writers that already have a `ReplacementPermit`, so do not call it with one. Until the contents are known, the check
/// is Reading for every other existing file, unless it cannot be told apart in another way either.
///
/// It reads the whole file. A caller that read the file before must compare `contents` with what it read, because the
/// file can have been replaced in between. Throws ProjectError for a path that does not name a readable file, or a file
/// that changes while it is read, and DestinationCheckCancelled when `cancelled` is set. Nothing is protected then.
[[nodiscard]] std::shared_ptr<const ProtectedOriginal> protectOriginal(const QString& path, const std::atomic_bool* cancelled = nullptr);

/// In order of importance: with several protected files, the last one of their answers counts.
enum class DestinationCheck : std::uint8_t
{
    Different, ///< Writing here replaces no protected file.
    /// Only that the contents of a protected file are still being read keeps this from being Different. Another try
    /// later can give another answer. The check never waits, because it can run on the GUI thread.
    Reading,
    Unknown,      ///< An existing file that could be a protected one, or a path that cannot be resolved.
    SameContents, ///< A file with the same bytes as a protected one: the file itself under another name, or a copy.
    Protected     ///< This is a protected file, or its place.
};

/// Whether writing to `path` could replace a protected file. Its place, its identity and its contents all count:
/// another program can replace the file, which changes its identity and contents, or rename it while it is open, which
/// changes its place and can change its identity. Aliases are followed first, since Qt's atomic replacement writes to
/// their target. A hard link counts as the file itself.
///
/// Without a protected file it does not access the file system. Otherwise it reads an existing destination only if it
/// has the size of a protected file, or if only their contents can tell two files apart. With `cancelled` set, the
/// answer is Unknown.
[[nodiscard]] DestinationCheck checkDestination(const QString& path, const std::atomic_bool* cancelled = nullptr);

/// The same question for a file that a project was opened from and that nothing is wrong with (SessionFiles). Such a file
/// is not listed for the whole process, and the rules for what could be it are less strict:
/// - A copy of it is Different while the file itself is still in its place. Otherwise an archive that was saved without
///   edits, which has the same bytes, could never be saved again.
/// - The identity alone only makes a file Unknown: file systems give the id of a deleted file to a new one.
/// - `written` is the stamp of the file that the session put at `path`, if it did. With it, its own file is not taken for
///   the original for one of these reasons. It still is if it is in the original's place.
[[nodiscard]] DestinationCheck checkOpenedFile(const QString& path,
                                               const ProtectedOriginal& opened,
                                               const std::optional<LocalFileStamp>& written = std::nullopt,
                                               const std::atomic_bool* cancelled = nullptr);

namespace detail
{

/// Where `path` leads, in a form that is the same for an existing and a missing file. `physicalLocalFilePath` is not:
/// on Windows it gives a missing file backslashes and an existing one slashes. Empty for a path that cannot be
/// resolved.
[[nodiscard]] QString filePlace(const QString& path);

/// Whether two names of files that do not exist could be one place. The file system cannot be asked about them, so a
/// difference in case or Unicode normalization only counts as the same name.
[[nodiscard]] bool couldBeOnePlace(const QString& first, const QString& second);

/// What is known about one protected file and a destination. Empty answers mean that the file system cannot tell.
struct DestinationFacts
{
    bool samePlace = false;        ///< The destination is the original's place.
    bool exists = false;           ///< There is a file at the destination.
    bool originalInPlace = false;  ///< There is a file in the original's place, which may be another one by now.
    bool couldBeSamePlace = false; ///< The names are the same apart from case and Unicode normalization.
    bool sameIdentity = false;     ///< Both have an identity, and it is the same. `false` means nothing.
    bool reading = false;          ///< The original's contents are not known yet, so `sameContents` has no answer.
    /// The destination is the file that is in the original's place now.
    std::optional<bool> sameAsInPlace{};
    /// The destination holds the bytes that the original had when it was protected.
    std::optional<bool> sameContents{};
};

/// The decision of `checkDestination` for one protected file. It is separate so that tests can use answers of file
/// systems that the test machine does not have, such as network drives without file identities.
[[nodiscard]] DestinationCheck checkDestination(const DestinationFacts& facts) noexcept;

} // namespace detail

/// The check was cancelled, so it says nothing about the destination.
class DestinationCheckCancelled final : public ProjectError
{
  public:
    DestinationCheckCancelled();
};

/// Why a write was refused, so that the window can show a translated message that suggests another name or folder.
class ProtectedDestinationError final : public ProjectError
{
  public:
    explicit ProtectedDestinationError(DestinationCheck reason);
    /// Never `Different`.
    [[nodiscard]] DestinationCheck reason() const noexcept
    {
        return m_Reason;
    }

  private:
    DestinationCheck m_Reason;
};

/// Throws ProtectedDestinationError unless `path` is `Different`, and DestinationCheckCancelled when `cancelled` is set.
/// For a check before the work of writing starts. It says nothing about later, so a writer also needs a
/// `ReplacementPermit`.
void requireUnprotectedDestination(const QString& path, const std::atomic_bool* cancelled = nullptr);

/// Permission to replace one file now. Every writer that can replace a file that a user chose, or that follows from one,
/// takes it for the path that it really replaces, just before it does, and keeps it until that is done. While any
/// permit exists, `protectOriginal` waits, so a file cannot become protected between the check and its replacement.
/// Other programs can still change the file. Keep it short, and take no second one on the same thread.
class [[nodiscard]] ReplacementPermit
{
  public:
    /// The check of `requireUnprotectedDestination`, with its errors.
    explicit ReplacementPermit(const QString& path, const std::atomic_bool* cancelled = nullptr);

  private:
    std::shared_lock<std::shared_mutex> m_Lock;
};

namespace detail
{

enum class ProtectionStep : std::uint8_t
{
    Checking, ///< A destination will be checked. A permit has not been taken yet.
    Listed    ///< `protectOriginal` has listed the file and will read it.
};
using ProtectionObserver = void (*)(ProtectionStep step, const QString& path);
/// Only for tests: called on the thread of each step, until it is set to null. It may call `protectOriginal` at
/// `Checking`.
void setProtectionObserver(ProtectionObserver observer) noexcept;

} // namespace detail

} // namespace motrack
