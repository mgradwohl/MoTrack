#pragma once

#include <QByteArray>
#include <QString>

#include <atomic>
#include <cstdint>
#include <expected>
#include <string_view>
#include <vector>

/// What the Library Browser reads from Tracker archives (slice I6.7 of docs/library-browser.md, §3 "Archive reading"):
/// their members, one page or picture, and whether a download is an experiment. Nothing is written to disk.
///
/// The rules are those of `TrackerArchive`, shared through `archive_members.hpp`. The workspace applies them again when it
/// opens the file.
namespace motrack::library_service
{

enum class ArchiveProblem : std::uint8_t
{
    Cancelled,
    /// The file is missing, empty or not a ZIP, or the system could not read it.
    NotAnArchive,
    /// The archive, its number of members or their expanded size is beyond `library::limits`.
    TooLarge,
    /// A member's data or header is damaged, for example its checksum is wrong.
    Damaged,
    /// A member name is not UTF-8. Tracker cannot open the archive either.
    NonUtf8Name,
    /// An encrypted member, a link or another special entry, two members whose names count as the same, or a name that is
    /// both a file and a folder.
    Unsupported,
    /// An experiment (`.trk`) has an unsafe name.
    UnsafeProject,
    /// `verify` only: there is no experiment in the archive.
    NoProject,
    /// `read` and `readDescriptionFile` only: there is no such member, or it may not be read.
    NoSuchMember,
    /// `read` and `readDescriptionFile` only: the member is larger than the caller's bound.
    MemberTooLarge,
};

/// The problem's name, for logs and test messages.
[[nodiscard]] std::string_view archiveProblemName(ArchiveProblem problem) noexcept;

struct ArchiveMember
{
    /// The member's identity (`archiveMemberKey`).
    QString name{};
    /// As the archive declares it.
    std::uint64_t size = 0;
    /// Whether the workspace would extract it. An unsafe name is never used as a path.
    bool safe = false;
    /// An experiment, by its name alone: `verify` also looks at the content.
    bool project = false;

    friend bool operator==(const ArchiveMember&, const ArchiveMember&) = default;
};

/// Reads one archive file. Every operation opens the file again, blocks on it and can take seconds: call it on a worker
/// thread. `cancelled` is checked for each member and each block.
class LibraryArchiveReader
{
  public:
    explicit LibraryArchiveReader(QString path);

    /// The regular members in the archive's order. Reads headers only, so it does not notice damaged data, and it bounds the
    /// expanded size by what the members declare.
    [[nodiscard]] std::expected<std::vector<ArchiveMember>, ArchiveProblem> list(const std::atomic_bool* cancelled = nullptr) const;

    /// The bytes of the safe member `name`, at most `maxBytes`, with its checksum checked.
    [[nodiscard]] std::expected<QByteArray, ArchiveProblem>
    read(const QString& name, std::uint64_t maxBytes, const std::atomic_bool* cancelled = nullptr) const;

    /// For an experiment's info page and thumbnail, and nothing else: as `read`, but when there is no safe member `name`,
    /// the first unsafe member with the same file name. Three ComPADRE archives hold their info page only under an
    /// absolute name, where Tracker's browser finds it by its file name. Only HTML files and pictures are read like this;
    /// the unsafe name is not returned and never used as a path.
    [[nodiscard]] std::expected<QByteArray, ArchiveProblem>
    readDescriptionFile(const QString& name, std::uint64_t maxBytes, const std::atomic_bool* cancelled = nullptr) const;

    /// Reads every member to its end and returns the names of the experiments, sorted. Succeeds for every archive
    /// that `TrackerArchive::open` opens, and for no other, except one whose names the drive cannot hold: the workspace
    /// finds that when it extracts them.
    [[nodiscard]] std::expected<std::vector<QString>, ArchiveProblem> verify(const std::atomic_bool* cancelled = nullptr) const;

  private:
    QString m_Path;
};

} // namespace motrack::library_service
