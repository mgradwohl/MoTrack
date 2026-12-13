#pragma once

#include "archive_members.hpp"
#include "legacy_project.hpp"
#include "model/tracker_document.hpp"
#include "protected_originals.hpp"

#include <QByteArray>
#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QStringView>
#include <QTemporaryDir>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace motrack
{

/// Whether @p path names a Tracker experiment archive by its suffix, in any letter case: a `.trz`, or a `.zip`, which
/// Tracker opens the same way (`ResourceLoader.isJarZipTrz`, #224). TrackerArchive::open reads either.
[[nodiscard]] bool isTrackerArchivePath(const QString& path);
/// Whether @p path names a `.zip` experiment archive. It is never a save target: Tracker never writes into the archive
/// a tab came from, and its archive export always writes `.trz`. A standard save asks for a `.trz` instead (#224).
[[nodiscard]] bool isTrackerZipPath(const QString& path);
/// The NFC names of the `.trk` members of the Tracker archive at @p path, read from its member headers alone within
/// TrackerArchive::open's size and member bounds, without extracting anything. Nullopt when the file cannot be read as
/// a Tracker archive, including a member name that is not UTF-8. Finder metadata under `__MACOSX/` is left out by
/// name; TrackerArchive::open still decides which members are projects.
[[nodiscard]] std::optional<QSet<QString>> trackerArchiveProjectNames(const QString& path);

/// The system could not create or write the temporary files of an archive. This says nothing about its content, and
/// another try can succeed.
class TemporaryFileError final : public ProjectError
{
  public:
    TemporaryFileError();
};

/// A member has a longer name than this computer can store, so another try does not help. This is no damage either: the
/// archive can open on another computer.
class ExtractedNameError final : public ProjectError
{
  public:
    ExtractedNameError();
};

enum class ExtractedTotal : std::uint8_t
{
    Bytes,
    Paths
};

/// Several archives together would extract more than their caller allows.
class ExtractedTotalError final : public ProjectError
{
  public:
    explicit ExtractedTotalError(ExtractedTotal total);
    [[nodiscard]] ExtractedTotal total() const noexcept
    {
        return m_Total;
    }

  private:
    ExtractedTotal m_Total;
};

/// What several archives may still extract together, or what one of them announces.
struct ExtractionRoom
{
    qint64 bytes = 0;
    /// Files and folders, also the folders above them that no member names. Nothing means that nobody counts them.
    std::optional<qint64> paths;
};

/// The exact bytes of a Tracker archive in temporary space, of which nothing is extracted yet. The file is removed with
/// this object.
class TrackerArchiveCopy
{
  public:
    /// Copies a file. Throws ProjectError.
    explicit TrackerArchiveCopy(const QString& path, const std::atomic_bool* cancelled = nullptr);
    /// Copies `size` bytes, for example a part of another file. `next` gives the next ones, or nothing at the end, and can
    /// throw. Throws ProjectError if there are more or fewer bytes, or more than an archive may have.
    TrackerArchiveCopy(const std::function<QByteArray()>& next, qint64 size, const std::atomic_bool* cancelled = nullptr);

    [[nodiscard]] QString path() const;
    /// SHA-256 of the bytes that were copied.
    [[nodiscard]] const QByteArray& digest() const;
    /// What the archive's headers announce. It refuses all that `TrackerArchive::open` can refuse without reading a
    /// member's data, so nothing is extracted from such an archive. `paths` stops at `mostPaths + 1`. Throws ProjectError,
    /// also when cancelled.
    [[nodiscard]] ExtractionRoom announced(qint64 mostPaths, const std::atomic_bool* cancelled = nullptr) const;

  private:
    void copy(const std::function<QByteArray()>& next, qint64 size, const std::atomic_bool* cancelled);

    QTemporaryDir m_Directory;
    QByteArray m_Digest;
};

namespace detail
{
/// Only for tests: asked at each write to a temporary file of an archive, and at its end. True makes it fail, as on a
/// full drive. Null until it is set.
using TemporaryFileFault = bool (*)();
void setTemporaryFileFault(TemporaryFileFault fault) noexcept;
} // namespace detail

/// Owns a temporary, validated extraction of a Tracker experiment archive.
/// Members with unsafe names (absolute, drive-letter, UNC, '\', '.'/'..', empty-segment, control-character,
/// replacement-character, reserved-device or overlong) are never extracted, listed as projects or used to resolve
/// media; an unsafe project (.trk) name, or a media reference naming an unsafe member, rejects the archive.
/// So does an archive with no project, which Tracker reports as "Not a Tracker file".
/// Member names are UTF-8 whether or not their ZIP UTF-8 flag is set, as Tracker reads them; a name that is not
/// UTF-8 rejects the archive, as it does in Tracker (#275).
class TrackerArchive
{
  public:
    [[nodiscard]] static TrackerArchive open(const QString& path, const std::atomic_bool* cancelled = nullptr);
    /// The same for an archive that was copied before. `room` gets smaller, also if this fails. Throws
    /// ExtractedTotalError if it is not enough, TemporaryFileError, ExtractedNameError, and otherwise ProjectError.
    [[nodiscard]] static TrackerArchive
    open(std::shared_ptr<const TrackerArchiveCopy> copy, ExtractionRoom& room, const std::atomic_bool* cancelled = nullptr);
    /// Extracted .trk members, sorted. macOS AppleDouble files (magic 0x00051607, or "._" names under
    /// `__MACOSX/`) are not projects.
    [[nodiscard]] const QStringList& projects() const;
    /// Extracted path of a project. Like every lookup here, @p member may be in any normalization form.
    [[nodiscard]] QString projectPath(const QString& member) const;
    [[nodiscard]] QString root() const;
    /// Exact compressed input snapshot, owned until this archive is destroyed. Extraction uses these bytes.
    [[nodiscard]] QString sourcePath() const;
    /// Immutable SHA-256 of the exact compressed bytes captured at import.
    [[nodiscard]] const QByteArray& sourceDigest() const;
    /// Its size with that digest: the bytes of the original file that were read, also if the file changed since.
    [[nodiscard]] FileContents sourceContents() const;
    /// What extracting it again would need, as `TrackerArchiveCopy::announced`.
    [[nodiscard]] ExtractionRoom announced(qint64 mostPaths, const std::atomic_bool* cancelled = nullptr) const;
    /// Archive-order names of members skipped because their names are unsafe. They are never extracted;
    /// their bytes stay in the source snapshot, and standard saves copy them except omittedOnSave().
    [[nodiscard]] const QStringList& skippedMembers() const;
    /// Skipped members that standard saves omit: exact copies of an extracted member with the same file
    /// name (OSP JarTool absolute copies), which Tracker never uses.
    [[nodiscard]] const QStringList& omittedOnSave() const;
    /// Import-time SHA-256 of each extracted regular member, keyed by its identity (archiveMemberKey).
    [[nodiscard]] const QHash<QString, QByteArray>& memberDigests() const;
    /// Maps references to the identities of extracted members; unresolved references become empty and are never
    /// looked up on disk. Throws ProjectError when a reference names a skipped unsafe member. A reference that
    /// differs from a stored name only in Unicode normalization resolves here, though Tracker would not find it.
    /// An empty `projectMember` means the references of a MoTrack project: one that names a member is kept as it is.
    [[nodiscard]] std::vector<std::string> resolvedMedia(const std::vector<std::string>& references, const QString& projectMember) const;
    /// `resolvedMedia` for the references of a reduced project, in place.
    void resolveMedia(LegacyProject& project, const QString& projectMember) const;
    /// `resolvedMedia` for a typed document that nothing owns yet, as the document operation
    /// `model::resolveArchiveMedia`.
    void resolveMedia(model::TrackerDocument& document, const QString& projectMember) const;
    /// Checks extracted bytes against their immutable import-time digest, with bounded, cancellable I/O.
    [[nodiscard]] bool memberMatchesSource(const QString& member, const std::atomic_bool* cancelled = nullptr) const;

  private:
    QTemporaryDir m_Directory;
    std::shared_ptr<const TrackerArchiveCopy> m_Source;
    QString m_CanonicalRoot;
    QStringList m_Projects;
    QStringList m_SkippedMembers;
    QStringList m_OmittedOnSave;
    QSet<QString> m_SkippedKeys;
    QHash<QString, QByteArray> m_MemberDigests;
};

} // namespace motrack
