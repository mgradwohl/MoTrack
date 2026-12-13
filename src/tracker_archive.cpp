#include "tracker_archive.hpp"

#include "model/commands.hpp"
#include "utf8_thread_locale.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>

#include <algorithm>
#include <array>
#include <climits>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include <archive.h>
#include <archive_entry.h>

namespace motrack
{

using namespace archive_members;

namespace
{

void require(bool valid)
{
    if (!valid)
    {
        throw ProjectError("Invalid or unsupported Tracker archive.");
    }
}

/// A member name that is not UTF-8. Tracker's java.util.zip refuses the whole archive too (#275).
[[noreturn]] void refuseNonUtf8Name()
{
    throw ProjectError(QCoreApplication::translate("TrackerArchive",
                                                   "A member name in this Tracker archive is not valid UTF-8 text, so the archive "
                                                   "cannot be opened. Tracker cannot open it either.")
                           .toStdString());
}

std::atomic<detail::TemporaryFileFault>& temporaryFileFault()
{
    static std::atomic<detail::TemporaryFileFault> instance{nullptr};
    return instance;
}

void requireStored(bool stored)
{
    const auto fault = temporaryFileFault().load();
    if (!stored || (fault != nullptr && fault()))
    {
        throw TemporaryFileError();
    }
}

void writeTemporary(QFile& file, const char* data, qint64 size)
{
    requireStored(file.write(data, size) == size);
}

void flushTemporary(QFile& file)
{
    requireStored(file.flush());
}

/// Whether a path that could not be created has a longer name than file systems can have. The limits are those of the
/// usual ones: 255 units for each name, and on Linux and macOS also one for the whole path.
bool isTooLong(const QString& path)
{
#ifdef Q_OS_WIN
    const auto length = [](QStringView name)
    {
        return name.size();
    };
    constexpr auto LONGEST_PATH = qsizetype{32'767};
#else
    const auto length = [](QStringView name)
    {
        return name.toUtf8().size();
    };
    constexpr auto LONGEST_PATH = qsizetype{PATH_MAX};
#endif
    constexpr qsizetype LONGEST_NAME = 255;
    return length(path) >= LONGEST_PATH ||
           std::ranges::any_of(path.split('/'), [&](const QString& name) { return length(name) > LONGEST_NAME; });
}

/// A path of the extraction could not be created. The archive itself is wrong if another member is in the way.
[[noreturn]] void refuseExtractedPath(const QString& root, const QString& member)
{
    auto path = root;
    for (const auto& part : member.split('/'))
    {
        path += '/' + part;
        const QFileInfo info(path);
        require(!info.exists() || (info.isDir() && path.size() < root.size() + 1 + member.size()));
    }
    if (isTooLong(path))
    {
        throw ExtractedNameError();
    }
    throw TemporaryFileError();
}

/// The files and folders that members need, also the folders above them.
class ExtractedPaths
{
  public:
    /// Counts the new ones for this member, but no more than `most`, so that nobody keeps an endless list.
    qint64 add(const QString& member, bool folder, qint64 most)
    {
        qint64 count = 0;
        auto path = member;
        if (!folder)
        {
            ++count;
            path = parentOf(path);
        }
        while (count < most && !path.isEmpty() && !m_Folders.contains(path))
        {
            m_Folders.insert(path);
            ++count;
            path = parentOf(path);
        }
        return count;
    }

  private:
    static QString parentOf(const QString& path)
    {
        return path.left((std::max)(path.lastIndexOf('/'), qsizetype{0}));
    }
    QSet<QString> m_Folders;
};

/// Whether a file has the name of a folder, also of one that only another member's name implies. The names of folders end
/// with a '/'. This needs no list of the implied folders, which can be very long.
bool collide(QStringList names)
{
    names.sort();
    return std::ranges::any_of(names,
                               [&](const QString& name)
                               {
                                   const auto folder = name + '/';
                                   const auto inside = std::ranges::lower_bound(names, folder);
                                   return !name.endsWith('/') && inside != names.end() && inside->startsWith(folder);
                               });
}

/// Reads the headers of an archive's members, and refuses what can be refused without reading their data.
class MemberReader
{
  public:
    struct Member
    {
        QString name; ///< Its identity, without a '/' at the end.
        QString key;
        bool folder = false;
        bool safe = false; ///< Otherwise it is never extracted.
    };

    MemberReader(const QString& path, const std::atomic_bool* cancelled) : m_Reader(openZipReader(path)), m_Cancelled(cancelled)
    {
        require(m_Reader != nullptr);
        try
        {
            m_Stored = storedMembers(path);
        }
        catch (const NonUtf8MemberName&)
        {
            refuseNonUtf8Name();
        }
    }

    [[nodiscard]] archive* handle() const
    {
        return m_Reader.get();
    }
    /// Of the current member.
    [[nodiscard]] qint64 size() const
    {
        return archive_entry_size(m_Entry);
    }

    /// The next member, or nothing at the end.
    std::optional<Member> next()
    {
        const auto status = archive_read_next_header(m_Reader.get(), &m_Entry);
        if (status == ARCHIVE_EOF)
        {
            return std::nullopt;
        }
        if (nonUtf8Name(m_Reader.get(), status))
        {
            refuseNonUtf8Name();
        }
        if (status != ARCHIVE_OK)
        {
            const auto* error = archive_error_string(m_Reader.get());
            throw ProjectError(std::string("Could not read Tracker archive member: ") + (error ? error : "unknown archive error"));
        }
        require((!m_Cancelled || !*m_Cancelled) && ++m_Members <= MAX_MEMBERS && m_Entry && archive_entry_is_encrypted(m_Entry) == 0 &&
                !archive_entry_hardlink(m_Entry));
        const auto type = archive_entry_filetype(m_Entry);
        require(type == AE_IFREG || type == AE_IFDIR);
        // From here on the member is known by its identity, so every platform lists, extracts and looks up the same
        // names (#308). Names that differ only in normalization share an identity and are refused as duplicates
        // below. A name holding U+FFFD is valid UTF-8 and unsafe: safeMember() rejects it like any other.
        Member result{.name = trackerName(memberIdentity(m_Entry), type, stored()), .key = {}, .folder = type == AE_IFDIR};
        if (result.folder && result.name.endsWith('/'))
        {
            result.name.chop(1);
        }
        // Every name, extracted or not, takes part in duplicate detection: an unsafe spelling of a safe
        // member's name (such as "videos\a.mp4" or "./videos/a.mp4") would leave the archive ambiguous.
        result.key = memberKey(result.name);
        require(!m_Seen.contains(result.key));
        m_Seen.insert(result.key);
        result.safe = safeMember(result.name);
        // Tracker would list an unsafe .trk as a tab; MoTrack refuses instead of extracting it by that name.
        if (!result.safe && !result.folder && result.name.endsWith(".trk", Qt::CaseInsensitive))
        {
            throw ProjectError(
                QCoreApplication::translate(
                    "TrackerArchive", "This Tracker archive contains a project with an unsafe member name, which MoTrack does not extract.")
                    .toStdString());
        }
        return result;
    }

  private:
    /// The record of the member that libarchive returned, if it reads it as libarchive does.
    const StoredMember* stored()
    {
        const auto* record = m_Stored && m_Next < m_Stored->size() ? &(*m_Stored)[m_Next] : nullptr;
        ++m_Next;
        return record && (!archive_entry_size_is_set(m_Entry) || std::cmp_equal(archive_entry_size(m_Entry), record->size)) ? record
                                                                                                                            : nullptr;
    }

    ScopedUtf8ThreadLocale m_Utf8Names; // libarchive converts names through the thread's LC_CTYPE on POSIX.
    ArchiveReader m_Reader;
    const std::atomic_bool* m_Cancelled;
    std::optional<std::vector<StoredMember>> m_Stored;
    archive_entry* m_Entry = nullptr;
    QSet<QString> m_Seen;
    std::size_t m_Next = 0;
    int m_Members = 0;
};

[[noreturn]] void refuseWithoutProject()
{
    // Tracker warns "Not a Tracker file" for a ZIP or TRZ without a .trk member and opens nothing (#224).
    throw ProjectError(QCoreApplication::translate("TrackerArchive",
                                                   "This archive contains no Tracker project (.trk file), so it is not a Tracker "
                                                   "experiment.")
                           .toStdString());
}

} // namespace

// The text for people is the same as for every other failure to open an archive.
TemporaryFileError::TemporaryFileError() : ProjectError("Invalid or unsupported Tracker archive.")
{}

ExtractedNameError::ExtractedNameError()
    : ProjectError(QCoreApplication::translate("TrackerArchive",
                                               "A file name in this Tracker archive is too long for this computer, so the archive "
                                               "cannot be opened here.")
                       .toStdString())
{}

ExtractedTotalError::ExtractedTotalError(ExtractedTotal total)
    : ProjectError(total == ExtractedTotal::Bytes ? "These Tracker archives are too large together."
                                                  : "These Tracker archives have too many files and folders together."),
      m_Total(total)
{}

void detail::setTemporaryFileFault(TemporaryFileFault fault) noexcept
{
    temporaryFileFault() = fault;
}

TrackerArchiveCopy::TrackerArchiveCopy(const QString& path, const std::atomic_bool* cancelled)
{
    require(!cancelled || !*cancelled);
    QFile input(path);
    require(QFileInfo(path).isFile() && input.open(QIODevice::ReadOnly));
    QByteArray buffer(static_cast<qsizetype>(READ_BLOCK_BYTES), Qt::Uninitialized);
    const auto next = [&]
    {
        const auto count = input.read(buffer.data(), buffer.size());
        require(count >= 0);
        return buffer.first(count);
    };
    copy(next, input.size(), cancelled);
}

TrackerArchiveCopy::TrackerArchiveCopy(const std::function<QByteArray()>& next, qint64 size, const std::atomic_bool* cancelled)
{
    copy(next, size, cancelled);
}

void TrackerArchiveCopy::copy(const std::function<QByteArray()>& next, qint64 size, const std::atomic_bool* cancelled)
{
    require(size > 0 && size <= MAX_TRACKER_ARCHIVE_BYTES);
    QFile output(path());
    if (!m_Directory.isValid() || !output.open(QIODevice::WriteOnly | QIODevice::NewOnly))
    {
        throw TemporaryFileError();
    }
    QCryptographicHash digest(QCryptographicHash::Sha256);
    qint64 copied = 0;
    for (;;)
    {
        require(!cancelled || !*cancelled);
        const auto bytes = next();
        require(bytes.size() <= size - copied);
        if (bytes.isEmpty())
        {
            break;
        }
        writeTemporary(output, bytes.constData(), bytes.size());
        digest.addData(bytes);
        copied += bytes.size();
    }
    require(copied == size);
    flushTemporary(output);
    m_Digest = digest.result();
}

QString TrackerArchiveCopy::path() const
{
    return m_Directory.filePath("source.trz");
}

const QByteArray& TrackerArchiveCopy::digest() const
{
    return m_Digest;
}

ExtractionRoom TrackerArchiveCopy::announced(qint64 mostPaths, const std::atomic_bool* cancelled) const
{
    MemberReader reader(path(), cancelled);
    qint64 bytes = 0;
    qint64 pathCount = 0;
    ExtractedPaths paths;
    QStringList names;
    bool hasProject = false;
    while (const auto member = reader.next())
    {
        if (!member->folder)
        {
            // Those that are never extracted are still read.
            const auto size = reader.size();
            require(size >= 0);
            bytes += (std::min)(size, (std::numeric_limits<qint64>::max)() - bytes);
        }
        if (member->safe)
        {
            names.append(member->folder ? member->name + '/' : member->name);
            if (pathCount <= mostPaths)
            {
                pathCount += paths.add(member->name, member->folder, mostPaths - pathCount + 1);
            }
        }
        hasProject = hasProject || (member->safe && !member->folder && member->name.endsWith(".trk", Qt::CaseInsensitive) &&
                                    !appleDouble(member->name, {}));
    }
    require(!collide(std::move(names)));
    if (!hasProject)
    {
        refuseWithoutProject();
    }
    return {.bytes = bytes, .paths = pathCount};
}

bool isTrackerArchivePath(const QString& path)
{
    return path.endsWith(".trz", Qt::CaseInsensitive) || isTrackerZipPath(path);
}

bool isTrackerZipPath(const QString& path)
{
    return path.endsWith(".zip", Qt::CaseInsensitive);
}

std::optional<QSet<QString>> trackerArchiveProjectNames(const QString& path)
{
    const QFileInfo info(path);
    if (!info.isFile() || info.size() <= 0 || info.size() > MAX_TRACKER_ARCHIVE_BYTES)
        return std::nullopt;
    const ScopedUtf8ThreadLocale utf8Names;
    const auto reader = openZipReader(path);
    if (!reader)
        return std::nullopt;
    std::optional<std::vector<StoredMember>> stored;
    try
    {
        stored = storedMembers(path);
    }
    catch (const NonUtf8MemberName&)
    {
        return std::nullopt;
    }
    std::size_t next = 0;
    QSet<QString> names;
    int members = 0;
    archive_entry* entry = nullptr;
    // Headers only: libarchive skips each member's data when the next header is read.
    for (auto status = archive_read_next_header(reader.get(), &entry); status != ARCHIVE_EOF;
         status = archive_read_next_header(reader.get(), &entry))
    {
        // As TrackerArchive::open, any header problem (a name that is not UTF-8 among them) refuses the archive.
        if (status != ARCHIVE_OK || ++members > MAX_MEMBERS || !entry)
            return std::nullopt;
        // As TrackerArchive::open, with the name that Tracker reads (#378).
        const auto* record = stored && next < stored->size() ? &(*stored)[next] : nullptr;
        ++next;
        if (record && archive_entry_size_is_set(entry) && std::cmp_not_equal(archive_entry_size(entry), record->size))
            record = nullptr;
        const auto type = archive_entry_filetype(entry);
        if (type != AE_IFREG)
            continue;
        const auto member = trackerName(memberIdentity(entry), type, record);
        if (member.endsWith(".trk", Qt::CaseInsensitive) && !appleDouble(member, {}))
            names.insert(member);
    }
    return names;
}

TrackerArchive TrackerArchive::open(const QString& path, const std::atomic_bool* cancelled)
{
    ExtractionRoom room{.bytes = MAX_TRACKER_EXTRACTED_BYTES, .paths = std::nullopt};
    return open(std::make_shared<const TrackerArchiveCopy>(path, cancelled), room, cancelled);
}

TrackerArchive TrackerArchive::open(std::shared_ptr<const TrackerArchiveCopy> copy, ExtractionRoom& room, const std::atomic_bool* cancelled)
{
    TrackerArchive result;
    result.m_Source = std::move(copy);
    result.m_CanonicalRoot = QFileInfo(result.m_Directory.path()).canonicalFilePath();
    if (!result.m_Directory.isValid() || result.m_CanonicalRoot.isEmpty())
    {
        throw TemporaryFileError();
    }
    MemberReader reader(result.sourcePath(), cancelled);
    const QDir destination(result.m_Directory.path());
    ExtractedPaths paths;
    std::array<char, READ_BLOCK_BYTES> buffer{};
    qint64 remaining = MAX_TRACKER_EXTRACTED_BYTES;
    const auto requireRoom = [&](qint64 size)
    {
        require(size >= 0 && size <= remaining);
        if (size > room.bytes)
        {
            throw ExtractedTotalError(ExtractedTotal::Bytes);
        }
    };
    const auto takePaths = [&](const QString& member, bool folder)
    {
        if (!room.paths)
        {
            return;
        }
        const auto count = paths.add(member, folder, *room.paths + 1);
        if (count > *room.paths)
        {
            throw ExtractedTotalError(ExtractedTotal::Paths);
        }
        *room.paths -= count;
    };
    QByteArray head;
    // Bounded, cancellable read of the current member: SHA-256, first bytes, and an optional copy.
    const auto readMember = [&](QFile* output)
    {
        requireRoom(reader.size());
        QCryptographicHash digest(QCryptographicHash::Sha256);
        head.clear();
        for (;;)
        {
            require(!cancelled || !*cancelled);
            const auto read = archive_read_data(reader.handle(), buffer.data(), buffer.size());
            if (read == 0)
            {
                return digest.result();
            }
            requireRoom(read);
            if (output)
            {
                writeTemporary(*output, buffer.data(), read);
            }
            digest.addData(QByteArrayView(buffer.data(), read));
            if (head.size() < 4)
            {
                head.append(buffer.data(), std::min<qsizetype>(4 - head.size(), read));
            }
            remaining -= read;
            room.bytes -= read;
        }
    };
    std::vector<std::pair<QString, QByteArray>> skippedFiles;
    while (const auto found = reader.next())
    {
        const auto& member = found->name;
        if (!found->safe)
        {
            // Never extracted, opened or followed. Only its digest is read, to recognize redundant copies.
            result.m_SkippedMembers.append(member);
            result.m_SkippedKeys.insert(found->key);
            if (!found->folder)
            {
                skippedFiles.emplace_back(member, readMember(nullptr));
            }
            continue;
        }
        takePaths(member, found->folder);
        if (found->folder)
        {
            if (!destination.mkpath(member))
            {
                refuseExtractedPath(destination.path(), member + '/');
            }
            continue;
        }
        QFile file(destination.absoluteFilePath(member));
        if (!destination.mkpath(QFileInfo(member).path()) || !file.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        {
            refuseExtractedPath(destination.path(), member);
        }
        result.m_MemberDigests.insert(member, readMember(&file));
        flushTemporary(file);
        if (member.endsWith(".trk", Qt::CaseInsensitive) && !appleDouble(member, head))
        {
            result.m_Projects.append(member);
        }
    }
    if (result.m_Projects.isEmpty())
    {
        refuseWithoutProject();
    }
    // Standard saves drop only skipped members that duplicate an extracted member with the same file name
    // (the OSP JarTool absolute copies). Every other skipped member, Finder icons included, is kept.
    QSet<std::pair<QString, QByteArray>> extracted;
    for (auto member = result.m_MemberDigests.cbegin(); member != result.m_MemberDigests.cend(); ++member)
    {
        extracted.insert({fileName(member.key()), member.value()});
    }
    for (const auto& member : std::as_const(result.m_SkippedMembers))
    {
        const auto file = std::ranges::find(skippedFiles, member, &std::pair<QString, QByteArray>::first);
        if (file != skippedFiles.end() && extracted.contains({fileName(member), file->second}))
        {
            result.m_OmittedOnSave.append(member);
        }
    }
    result.m_Projects.sort();
    return result;
}

const QStringList& TrackerArchive::projects() const
{
    return m_Projects;
}

QString TrackerArchive::projectPath(const QString& member) const
{
    const auto key = archiveMemberKey(member);
    require(m_Projects.contains(key));
    return m_Directory.filePath(key);
}

QString TrackerArchive::root() const
{
    return m_Directory.path();
}

QString TrackerArchive::sourcePath() const
{
    return m_Source->path();
}

FileContents TrackerArchive::sourceContents() const
{
    return {.size = QFileInfo(sourcePath()).size(), .sha256 = sourceDigest()};
}

ExtractionRoom TrackerArchive::announced(qint64 mostPaths, const std::atomic_bool* cancelled) const
{
    return m_Source->announced(mostPaths, cancelled);
}

const QByteArray& TrackerArchive::sourceDigest() const
{
    return m_Source->digest();
}

const QStringList& TrackerArchive::skippedMembers() const
{
    return m_SkippedMembers;
}

const QStringList& TrackerArchive::omittedOnSave() const
{
    return m_OmittedOnSave;
}

const QHash<QString, QByteArray>& TrackerArchive::memberDigests() const
{
    return m_MemberDigests;
}

bool TrackerArchive::memberMatchesSource(const QString& member, const std::atomic_bool* cancelled) const
{
    require(!cancelled || !*cancelled);
    const auto key = archiveMemberKey(member);
    const auto expected = m_MemberDigests.constFind(key);
    if (expected == m_MemberDigests.cend())
        return false;
    QFile input(m_Directory.filePath(key));
    const QFileInfo info(input);
    if (!info.isFile() || !info.canonicalFilePath().startsWith(m_CanonicalRoot + '/') || !input.open(QIODevice::ReadOnly) ||
        input.size() > MAX_TRACKER_EXTRACTED_BYTES)
        return false;
    QCryptographicHash digest(QCryptographicHash::Sha256);
    std::array<char, READ_BLOCK_BYTES> buffer{};
    qint64 remaining = MAX_TRACKER_EXTRACTED_BYTES;
    for (;;)
    {
        require(!cancelled || !*cancelled);
        const auto count = input.read(buffer.data(), static_cast<qint64>(buffer.size()));
        if (count < 0 || count > remaining)
            return false;
        if (count == 0)
            return digest.result() == *expected;
        digest.addData(QByteArrayView(buffer.data(), count));
        remaining -= count;
    }
}

void TrackerArchive::resolveMedia(LegacyProject& project, const QString& projectMember) const
{
    project.clip.mediaReferences = resolvedMedia(project.clip.mediaReferences, projectMember);
}

void TrackerArchive::resolveMedia(model::TrackerDocument& document, const QString& projectMember) const
{
    auto references = resolvedMedia(document.media().references, projectMember);
    document = model::resolveArchiveMedia(std::move(document), std::move(references));
}

std::vector<std::string> TrackerArchive::resolvedMedia(const std::vector<std::string>& references, const QString& projectMember) const
{
    const auto parent = projectMember.isEmpty() ? QString(".") : QFileInfo(projectMember).path();
    auto resolved = references;
    for (auto& reference : resolved)
    {
        if (reference.empty())
        {
            continue; // Media that an import did not find. It names no member, also not a skipped `./`.
        }
        if (projectMember.isEmpty())
        {
            // A saved reference is already the name of a member. A folder's name can end in `!`, which is no separator here.
            if (const auto saved = archiveMemberKey(QString::fromStdString(reference)); m_MemberDigests.contains(saved))
            {
                reference = saved.toStdString();
                continue;
            }
        }
        auto value = QString::fromStdString(reference).replace('\\', '/');
        const auto separator = value.lastIndexOf("!/");
        // Local and URL paths are never opened; such a path can only match a skipped member below.
        const bool external = separator < 0 && (value.startsWith('/') || value.contains(':'));
        if (separator >= 0)
        {
            value = value.mid(separator + 2);
        }
        else if (!external)
        {
            value = parent + '/' + value;
        }
        const auto member = archiveMemberKey(QDir::cleanPath(value));
        if (m_SkippedKeys.contains(memberKey(value)))
        {
            throw ProjectError(QCoreApplication::translate(
                                   "TrackerArchive",
                                   "This Tracker project refers to an archive member with an unsafe name, which MoTrack does not extract.")
                                   .toStdString());
        }
        reference = !external && m_MemberDigests.contains(member) ? member.toStdString() : std::string{};
    }
    return resolved;
}

} // namespace motrack
