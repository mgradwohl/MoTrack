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
    throw TemporaryFileError();
}

} // namespace

// The text for people is the same as for every other failure to open an archive.
TemporaryFileError::TemporaryFileError() : ProjectError("Invalid or unsupported Tracker archive.")
{}

ExtractedTotalError::ExtractedTotalError() : ProjectError("These Tracker archives are too large together.")
{}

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
        if (output.write(bytes) != bytes.size())
        {
            throw TemporaryFileError();
        }
        digest.addData(bytes);
        copied += bytes.size();
    }
    require(copied == size);
    if (!output.flush())
    {
        throw TemporaryFileError();
    }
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

qint64 TrackerArchiveCopy::announcedBytes(const std::atomic_bool* cancelled) const
{
    const ScopedUtf8ThreadLocale utf8Names;
    const auto reader = openZipReader(path());
    qint64 total = 0;
    archive_entry* entry = nullptr;
    for (int members = 0; reader && members < MAX_MEMBERS; ++members)
    {
        require(!cancelled || !*cancelled);
        // A name that is not valid is only a warning here. Opening the archive refuses it.
        const auto status = archive_read_next_header(reader.get(), &entry);
        if (status != ARCHIVE_OK && status != ARCHIVE_WARN)
        {
            break;
        }
        // A size that is not valid is refused when the archive is opened.
        const auto size = archive_entry_filetype(entry) == AE_IFREG ? std::max<qint64>(archive_entry_size(entry), 0) : 0;
        total += std::min(size, (std::numeric_limits<qint64>::max)() - total);
    }
    return total;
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
    auto total = MAX_TRACKER_EXTRACTED_BYTES;
    return open(std::make_shared<const TrackerArchiveCopy>(path, cancelled), total, cancelled);
}

TrackerArchive TrackerArchive::open(std::shared_ptr<const TrackerArchiveCopy> copy, qint64& total, const std::atomic_bool* cancelled)
{
    TrackerArchive result;
    result.m_Source = std::move(copy);
    result.m_CanonicalRoot = QFileInfo(result.m_Directory.path()).canonicalFilePath();
    if (!result.m_Directory.isValid() || result.m_CanonicalRoot.isEmpty())
    {
        throw TemporaryFileError();
    }
    // libarchive converts names through the thread's LC_CTYPE on POSIX; outlives the reader below.
    const ScopedUtf8ThreadLocale utf8Names;
    const auto reader = openZipReader(result.sourcePath());
    require(reader != nullptr);
    std::optional<std::vector<StoredMember>> stored;
    try
    {
        stored = storedMembers(result.sourcePath());
    }
    catch (const NonUtf8MemberName&)
    {
        refuseNonUtf8Name();
    }
    std::size_t next = 0;
    // The record of the member that libarchive returned, if it reads it as libarchive does.
    const auto storedFor = [&](archive_entry* member) -> const StoredMember*
    {
        const auto* record = stored && next < stored->size() ? &(*stored)[next] : nullptr;
        ++next;
        return record && (!archive_entry_size_is_set(member) || std::cmp_equal(archive_entry_size(member), record->size)) ? record
                                                                                                                          : nullptr;
    };
    const QDir destination(result.m_Directory.path());
    QSet<QString> seen;
    std::array<char, READ_BLOCK_BYTES> buffer{};
    qint64 remaining = MAX_TRACKER_EXTRACTED_BYTES;
    const auto requireRoom = [&](qint64 size)
    {
        require(size >= 0 && size <= remaining);
        if (size > total)
        {
            throw ExtractedTotalError();
        }
    };
    int members = 0;
    archive_entry* entry = nullptr;
    QByteArray head;
    // Bounded, cancellable read of the current member: SHA-256, first bytes, and an optional copy.
    const auto readMember = [&](QFile* output)
    {
        requireRoom(archive_entry_size(entry));
        QCryptographicHash digest(QCryptographicHash::Sha256);
        head.clear();
        for (;;)
        {
            require(!cancelled || !*cancelled);
            const auto read = archive_read_data(reader.get(), buffer.data(), buffer.size());
            if (read == 0)
            {
                return digest.result();
            }
            requireRoom(read);
            if (output && output->write(buffer.data(), read) != read)
            {
                throw TemporaryFileError();
            }
            digest.addData(QByteArrayView(buffer.data(), read));
            if (head.size() < 4)
            {
                head.append(buffer.data(), std::min<qsizetype>(4 - head.size(), read));
            }
            remaining -= read;
            total -= read;
        }
    };
    std::vector<std::pair<QString, QByteArray>> skippedFiles;
    for (auto status = archive_read_next_header(reader.get(), &entry); status != ARCHIVE_EOF;
         status = archive_read_next_header(reader.get(), &entry))
    {
        if (nonUtf8Name(reader.get(), status))
        {
            refuseNonUtf8Name();
        }
        if (status != ARCHIVE_OK)
        {
            const auto* error = archive_error_string(reader.get());
            throw ProjectError(std::string("Could not read Tracker archive member: ") + (error ? error : "unknown archive error"));
        }
        require((!cancelled || !*cancelled) && ++members <= MAX_MEMBERS && entry && archive_entry_is_encrypted(entry) == 0 &&
                !archive_entry_hardlink(entry));
        const auto type = archive_entry_filetype(entry);
        require(type == AE_IFREG || type == AE_IFDIR);
        // From here on the member is known by its identity, so every platform lists, extracts and looks up the same
        // names (#308). Names that differ only in normalization share an identity and are refused as duplicates
        // below. A name holding U+FFFD is valid UTF-8 and unsafe: safeMember() rejects it like any other.
        auto member = trackerName(memberIdentity(entry), type, storedFor(entry));
        if (type == AE_IFDIR && member.endsWith('/'))
        {
            member.chop(1);
        }
        // Every name, extracted or not, takes part in duplicate detection: an unsafe spelling of a safe
        // member's name (such as "videos\a.mp4" or "./videos/a.mp4") would leave the archive ambiguous.
        const auto key = memberKey(member);
        require(!seen.contains(key));
        seen.insert(key);
        if (!safeMember(member))
        {
            // Tracker would list an unsafe .trk as a tab; MoTrack refuses instead of extracting it by that name.
            if (type == AE_IFREG && member.endsWith(".trk", Qt::CaseInsensitive))
            {
                throw ProjectError(
                    QCoreApplication::translate(
                        "TrackerArchive",
                        "This Tracker archive contains a project with an unsafe member name, which MoTrack does not extract.")
                        .toStdString());
            }
            // Never extracted, opened or followed. Only its digest is read, to recognize redundant copies.
            result.m_SkippedMembers.append(member);
            result.m_SkippedKeys.insert(key);
            if (type == AE_IFREG)
            {
                skippedFiles.emplace_back(member, readMember(nullptr));
            }
            continue;
        }
        if (type == AE_IFDIR)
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
        if (!file.flush())
        {
            throw TemporaryFileError();
        }
        if (member.endsWith(".trk", Qt::CaseInsensitive) && !appleDouble(member, head))
        {
            result.m_Projects.append(member);
        }
    }
    if (result.m_Projects.isEmpty())
    {
        // Tracker warns "Not a Tracker file" for a ZIP or TRZ without a .trk member and opens nothing (#224).
        throw ProjectError(QCoreApplication::translate("TrackerArchive",
                                                       "This archive contains no Tracker project (.trk file), so it is not a Tracker "
                                                       "experiment.")
                               .toStdString());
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
