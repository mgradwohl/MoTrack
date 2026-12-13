#include "library_service/archive_reader.hpp"

#include "archive_members.hpp"
#include "library/limits.hpp"
#include "utf8_thread_locale.hpp"

#include <QFileInfo>
#include <QSet>

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <functional>
#include <optional>
#include <string_view>
#include <utility>

#include <archive.h>
#include <archive_entry.h>

namespace motrack::library_service
{
namespace
{

using namespace std::string_view_literals;

bool isProjectName(const QString& name)
{
    return name.endsWith(QLatin1StringView(".trk"), Qt::CaseInsensitive);
}

bool isDescriptionFile(const QString& name)
{
    static constexpr std::array SUFFIXES{QLatin1StringView(".html"),
                                         QLatin1StringView(".htm"),
                                         QLatin1StringView(".png"),
                                         QLatin1StringView(".jpg"),
                                         QLatin1StringView(".jpeg"),
                                         QLatin1StringView(".gif")};
    return std::ranges::any_of(SUFFIXES, [&name](QLatin1StringView suffix) { return name.endsWith(suffix, Qt::CaseInsensitive); });
}

/// Passes the current member's data to `use` until its end, which checks its checksum. `limit` bounds the bytes read.
std::optional<ArchiveProblem> readData(archive* reader,
                                       std::uint64_t limit,
                                       ArchiveProblem beyond,
                                       const std::atomic_bool* cancelled,
                                       const std::function<void(QByteArrayView)>& use)
{
    std::array<char, archive_members::READ_BLOCK_BYTES> buffer{};
    for (;;)
    {
        if (cancelled != nullptr && *cancelled)
            return ArchiveProblem::Cancelled;
        const auto count = archive_read_data(reader, buffer.data(), buffer.size());
        if (count == 0)
            return std::nullopt;
        if (count < 0)
            return ArchiveProblem::Damaged;
        if (std::cmp_greater(count, limit))
            return beyond;
        limit -= static_cast<std::uint64_t>(count);
        use(QByteArrayView(buffer.data(), count));
    }
}

/// The names that the workspace would extract, to find one that is both a file and a folder: extraction fails on it.
/// Compares exact names. Names that clash only on a drive that ignores case are left to the workspace.
class ExtractedNames
{
  public:
    void add(const QString& name, bool folder)
    {
        m_Names.push_back({.path = name + '/', .folder = folder});
    }
    [[nodiscard]] bool clash()
    {
        // With the '/' at its end, a name comes directly before every name inside it.
        std::ranges::sort(m_Names, {}, &Name::path);
        return std::ranges::adjacent_find(m_Names,
                                          [](const Name& name, const Name& next)
                                          { return !name.folder && next.path.startsWith(name.path); }) != m_Names.end();
    }

  private:
    struct Name
    {
        QString path;
        bool folder = false;
    };
    std::vector<Name> m_Names;
};

/// The current member of a walk. Its data can be read once, through `reader`.
struct Visit
{
    archive* reader = nullptr;
    const ArchiveMember& member;
    std::size_t index = 0;
    /// What is left of the bound on the expanded size.
    std::uint64_t remaining = 0;
};

/// What the member takes from the bound on the expanded size, none to end the walk, or why the walk fails.
using Next = std::expected<std::optional<std::uint64_t>, ArchiveProblem>;

/// Visits the regular members in the archive's order, after the checks that `TrackerArchive::open` makes on every header:
/// one that fails ends the walk. Refuses a member that declares more than is left of the bound
/// on the expanded size.
std::optional<ArchiveProblem> walk(const QString& path, const std::atomic_bool* cancelled, const std::function<Next(const Visit&)>& visit)
try
{
    if (cancelled != nullptr && *cancelled)
        return ArchiveProblem::Cancelled;
    const QFileInfo info(path);
    if (!info.isFile() || info.size() <= 0)
        return ArchiveProblem::NotAnArchive;
    if (std::cmp_greater(info.size(), library::limits::MAX_ARCHIVE_BYTES))
        return ArchiveProblem::TooLarge;
    // libarchive converts names through the thread's locale on POSIX; outlives the reader below.
    const ScopedUtf8ThreadLocale utf8Names;
    const auto reader = archive_members::openZipReader(path);
    if (!reader)
        return ArchiveProblem::NotAnArchive;
    const auto stored = archive_members::storedMembers(path);
    QSet<QString> seen;
    ExtractedNames extracted;
    std::size_t headers = 0;
    std::uint64_t remaining = library::limits::MAX_ARCHIVE_EXPANDED_BYTES;
    archive_entry* entry = nullptr;
    for (auto status = archive_read_next_header(reader.get(), &entry); status != ARCHIVE_EOF;
         status = archive_read_next_header(reader.get(), &entry))
    {
        if (archive_members::nonUtf8Name(reader.get(), status))
            return ArchiveProblem::NonUtf8Name;
        if (status != ARCHIVE_OK || entry == nullptr)
            return ArchiveProblem::Damaged;
        if (cancelled != nullptr && *cancelled)
            return ArchiveProblem::Cancelled;
        const auto index = headers++;
        if (headers > library::limits::MAX_ARCHIVE_MEMBERS)
            return ArchiveProblem::TooLarge;
        const auto type = archive_entry_filetype(entry);
        if (archive_entry_is_encrypted(entry) != 0 || archive_entry_hardlink(entry) != nullptr || (type != AE_IFREG && type != AE_IFDIR))
            return ArchiveProblem::Unsupported;
        // The record of the member that libarchive returned, if it reads it as libarchive does (#378).
        const auto* record = stored && index < stored->size() ? &(*stored)[index] : nullptr;
        if (record != nullptr && archive_entry_size_is_set(entry) != 0 && std::cmp_not_equal(archive_entry_size(entry), record->size))
            record = nullptr;
        auto name = archive_members::trackerName(archive_members::memberIdentity(entry), type, record);
        if (type == AE_IFDIR && name.endsWith('/'))
            name.chop(1);
        const auto key = archive_members::memberKey(name);
        if (seen.contains(key))
            return ArchiveProblem::Unsupported;
        seen.insert(key);
        const bool safe = archive_members::safeMember(name);
        if (safe)
            extracted.add(name, type == AE_IFDIR);
        if (type == AE_IFDIR)
            continue;
        if (!safe && isProjectName(name))
            return ArchiveProblem::UnsafeProject;
        const auto size = archive_entry_size(entry);
        if (size < 0 || std::cmp_greater(size, remaining))
            return ArchiveProblem::TooLarge;
        const ArchiveMember member{.name = name,
                                   .size = static_cast<std::uint64_t>(size),
                                   .safe = safe,
                                   .project = isProjectName(name) && !archive_members::appleDouble(name, {})};
        const auto next = visit({.reader = reader.get(), .member = member, .index = index, .remaining = remaining});
        if (!next)
            return next.error();
        if (!*next)
            return std::nullopt;
        remaining -= **next;
    }
    return extracted.clash() ? std::optional(ArchiveProblem::Unsupported) : std::nullopt;
}
catch (const archive_members::NonUtf8MemberName&)
{
    return ArchiveProblem::NonUtf8Name;
}
catch (const ProjectError&)
{
    // The system has no UTF-8 locale.
    return ArchiveProblem::NotAnArchive;
}

/// The data of the member at `index`. The earlier pass that chose it has checked the whole archive's headers.
std::expected<QByteArray, ArchiveProblem>
readAt(const QString& path, const ArchiveMember& chosen, std::size_t index, std::uint64_t maxBytes, const std::atomic_bool* cancelled)
{
    if (chosen.size > maxBytes)
        return std::unexpected(ArchiveProblem::MemberTooLarge);
    std::optional<QByteArray> bytes;
    const auto problem = walk(path,
                              cancelled,
                              [&](const Visit& visit) -> Next
                              {
                                  if (visit.index != index)
                                      return visit.member.size;
                                  // Another file may have taken the path since.
                                  if (visit.member != chosen)
                                      return std::unexpected(ArchiveProblem::NoSuchMember);
                                  QByteArray data;
                                  if (const auto failed = readData(visit.reader,
                                                                   maxBytes,
                                                                   ArchiveProblem::MemberTooLarge,
                                                                   cancelled,
                                                                   [&data](QByteArrayView block) { data.append(block); }))
                                      return std::unexpected(*failed);
                                  // libarchive does not notice a member without data that declares a size.
                                  if (std::cmp_not_equal(data.size(), chosen.size))
                                      return std::unexpected(ArchiveProblem::Damaged);
                                  bytes = std::move(data);
                                  return std::nullopt;
                              });
    if (problem)
        return std::unexpected(*problem);
    if (!bytes)
        return std::unexpected(ArchiveProblem::NoSuchMember);
    return *std::move(bytes);
}

struct Choice
{
    ArchiveMember member{};
    std::size_t index = 0;
};

} // namespace

std::string_view archiveProblemName(ArchiveProblem problem) noexcept
{
    switch (problem)
    {
    case ArchiveProblem::Cancelled:
        return "Cancelled"sv;
    case ArchiveProblem::NotAnArchive:
        return "NotAnArchive"sv;
    case ArchiveProblem::TooLarge:
        return "TooLarge"sv;
    case ArchiveProblem::Damaged:
        return "Damaged"sv;
    case ArchiveProblem::NonUtf8Name:
        return "NonUtf8Name"sv;
    case ArchiveProblem::Unsupported:
        return "Unsupported"sv;
    case ArchiveProblem::UnsafeProject:
        return "UnsafeProject"sv;
    case ArchiveProblem::NoProject:
        return "NoProject"sv;
    case ArchiveProblem::NoSuchMember:
        return "NoSuchMember"sv;
    case ArchiveProblem::MemberTooLarge:
        return "MemberTooLarge"sv;
    }
    return "Unknown"sv;
}

LibraryArchiveReader::LibraryArchiveReader(QString path) : m_Path(std::move(path))
{}

std::expected<std::vector<ArchiveMember>, ArchiveProblem> LibraryArchiveReader::list(const std::atomic_bool* cancelled) const
{
    std::vector<ArchiveMember> members;
    const auto problem = walk(m_Path,
                              cancelled,
                              [&members](const Visit& visit) -> Next
                              {
                                  members.push_back(visit.member);
                                  return visit.member.size;
                              });
    if (problem)
        return std::unexpected(*problem);
    return members;
}

std::expected<QByteArray, ArchiveProblem>
LibraryArchiveReader::read(const QString& name, std::uint64_t maxBytes, const std::atomic_bool* cancelled) const
{
    const auto wanted = archiveMemberKey(name);
    std::optional<Choice> choice;
    const auto problem = walk(m_Path,
                              cancelled,
                              [&](const Visit& visit) -> Next
                              {
                                  if (visit.member.safe && visit.member.name == wanted)
                                      choice = Choice{.member = visit.member, .index = visit.index};
                                  return visit.member.size;
                              });
    if (problem)
        return std::unexpected(*problem);
    if (!choice)
        return std::unexpected(ArchiveProblem::NoSuchMember);
    return readAt(m_Path, choice->member, choice->index, maxBytes, cancelled);
}

std::expected<QByteArray, ArchiveProblem>
LibraryArchiveReader::readDescriptionFile(const QString& name, std::uint64_t maxBytes, const std::atomic_bool* cancelled) const
{
    if (!isDescriptionFile(name))
        return std::unexpected(ArchiveProblem::NoSuchMember);
    const auto wanted = archiveMemberKey(name);
    const auto wantedFile = archive_members::fileName(wanted);
    std::optional<Choice> safe;
    std::optional<Choice> unsafe;
    const auto problem = walk(m_Path,
                              cancelled,
                              [&](const Visit& visit) -> Next
                              {
                                  if (visit.member.safe && visit.member.name == wanted)
                                      safe = Choice{.member = visit.member, .index = visit.index};
                                  else if (!visit.member.safe && !unsafe && archive_members::fileName(visit.member.name) == wantedFile)
                                      unsafe = Choice{.member = visit.member, .index = visit.index};
                                  return visit.member.size;
                              });
    if (problem)
        return std::unexpected(*problem);
    const auto& choice = safe ? safe : unsafe;
    if (!choice)
        return std::unexpected(ArchiveProblem::NoSuchMember);
    return readAt(m_Path, choice->member, choice->index, maxBytes, cancelled);
}

std::expected<std::vector<QString>, ArchiveProblem> LibraryArchiveReader::verify(const std::atomic_bool* cancelled) const
{
    std::vector<QString> projects;
    const auto problem =
        walk(m_Path,
             cancelled,
             [&](const Visit& visit) -> Next
             {
                 QByteArray head;
                 std::uint64_t used = 0;
                 // Every member is read, because a damaged one refuses the archive in the workspace too.
                 if (const auto failed = readData(visit.reader,
                                                  visit.remaining,
                                                  ArchiveProblem::TooLarge,
                                                  cancelled,
                                                  [&](QByteArrayView block)
                                                  {
                                                      used += static_cast<std::uint64_t>(block.size());
                                                      if (head.size() < 4)
                                                          head.append(block.first(std::min<qsizetype>(4 - head.size(), block.size())));
                                                  }))
                     return std::unexpected(*failed);
                 if (visit.member.project && !archive_members::appleDouble(visit.member.name, head))
                     projects.push_back(visit.member.name);
                 // As the workspace, which counts what it extracted and not what was declared.
                 return used;
             });
    if (problem)
        return std::unexpected(*problem);
    if (projects.empty())
        return std::unexpected(ArchiveProblem::NoProject);
    std::ranges::sort(projects);
    return projects;
}

} // namespace motrack::library_service
