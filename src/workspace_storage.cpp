#include "workspace_storage.hpp"

#include "legacy_project.hpp"
#include "local_media_path.hpp"
#include "native_document.hpp"
#include "protected_originals.hpp"
#include "tracker_archive.hpp"
#include "utf8_thread_locale.hpp"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QSaveFile>
#include <QTemporaryDir>

#include <array>
#include <cstdio>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <archive.h>
#include <archive_entry.h>

namespace motrack
{
namespace
{

constexpr std::size_t BLOCK_BYTES = std::size_t{64} * 1024;
constexpr qint64 MAX_BUNDLE_BYTES = MAX_WORKSPACE_JSON_BYTES + MAX_TRACKER_ARCHIVE_BYTES + qint64{8} * 1024 * 1024;

[[noreturn]] void refuseDepth()
{
    throw ProjectError("This MoTrack project's data is nested too deeply.");
}

void require(bool valid)
{
    if (!valid)
    {
        throw ProjectError("Invalid or unavailable MoTrack project storage.");
    }
}

QString externalArchiveDestination(const QString& path, const TrackerArchive& source)
{
    const auto physical = physicalLocalFilePath(path);
    require(!physical.isEmpty());
    const auto parent = QFileInfo(QFileInfo(physical).absolutePath()).canonicalFilePath();
    require(!parent.isEmpty());
    for (const auto& owned : {source.root(), QFileInfo(source.sourcePath()).absolutePath()})
    {
        const auto root = QFileInfo(owned).canonicalFilePath();
        require(!root.isEmpty());
        // Compare directory identities so aliases and filesystem case rules cannot make
        // an owner-managed temporary directory appear to be a permanent save location.
        for (auto ancestor = parent;;)
        {
            if (sameLocalFile(ancestor, root))
                throw ProjectError("Choose a save location outside the imported archive's temporary directories.");
            const auto next = QFileInfo(ancestor).absolutePath();
            if (next == ancestor)
                break;
            ancestor = next;
        }
    }
    return physical;
}

struct BundleContents
{
    QByteArray json;
    QByteArray archiveDigest; ///< As `TrackerArchive::sourceDigest`. Empty when the archive was copied.
};

/// Reads a bundle and checks its members. Its archive is copied to `archivePath`, or only hashed when that is empty,
/// which needs no temporary space.
BundleContents readBundleMembers(const QString& path, const QString& archivePath, const std::atomic_bool* cancelled)
{
    const ScopedUtf8ThreadLocale utf8Names; // libarchive converts names through the thread's LC_CTYPE on POSIX
    const std::unique_ptr<archive, decltype(&archive_read_free)> reader(archive_read_new(), &archive_read_free);
    require(reader && archive_read_support_format_zip_seekable(reader.get()) == ARCHIVE_OK);
#ifdef _WIN32
    require(archive_read_open_filename_w(reader.get(), QDir::toNativeSeparators(path).toStdWString().c_str(), BLOCK_BYTES) == ARCHIVE_OK);
#else
    require(archive_read_open_filename(reader.get(), QFile::encodeName(path).constData(), BLOCK_BYTES) == ARCHIVE_OK);
#endif
    BundleContents result;
    QCryptographicHash digest(QCryptographicHash::Sha256);
    const bool copy = !archivePath.isEmpty();
    bool hasJson = false;
    bool hasArchive = false;
    std::array<char, BLOCK_BYTES> buffer{};
    archive_entry* entry = nullptr;
    for (auto status = archive_read_next_header(reader.get(), &entry); status != ARCHIVE_EOF;
         status = archive_read_next_header(reader.get(), &entry))
    {
        require((!cancelled || !*cancelled) && status == ARCHIVE_OK && entry && archive_entry_filetype(entry) == AE_IFREG &&
                archive_entry_is_encrypted(entry) == 0 && !archive_entry_hardlink(entry) && !archive_entry_symlink(entry));
        const auto* name = archive_entry_pathname_utf8(entry);
        require(name != nullptr);
        const auto member = QString::fromUtf8(name);
        const bool json = member == "project.json";
        require((json && !hasJson) || (member == "tracker/source.trz" && !hasArchive));
        const auto expected = archive_entry_size(entry);
        require(expected >= 0 && expected <= (json ? MAX_WORKSPACE_JSON_BYTES : MAX_TRACKER_ARCHIVE_BYTES));
        QFile output(archivePath);
        if (!json && copy)
        {
            require(output.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        }
        qint64 copied = 0;
        for (;;)
        {
            require(!cancelled || !*cancelled);
            const auto count = archive_read_data(reader.get(), buffer.data(), buffer.size());
            require(count >= 0 && count <= expected - copied);
            if (count == 0)
            {
                break;
            }
            if (json)
            {
                result.json.append(buffer.data(), static_cast<qsizetype>(count));
            }
            else if (copy)
            {
                require(output.write(buffer.data(), count) == count);
            }
            else
            {
                digest.addData(QByteArrayView(buffer.data(), count));
            }
            copied += count;
        }
        require(copied == expected && (json || !copy || output.flush()));
        hasJson = hasJson || json;
        hasArchive = hasArchive || !json;
    }
    require(hasJson && hasArchive && archive_read_close(reader.get()) == ARCHIVE_OK);
    if (!copy)
    {
        result.archiveDigest = digest.result();
    }
    return result;
}

/// Bounds for `newerBundleError`, which looks at files that this build cannot read. They leave room for newer versions.
constexpr int MAX_NEWER_ENTRIES = 65536;
constexpr qint64 MAX_NEWER_DIRECTORY_BYTES = qint64{16} * 1024 * 1024;
/// Compressed data can be longer than its content, without end: deflate allows any number of empty blocks.
constexpr qint64 MAX_NEWER_JSON_INPUT_BYTES = MAX_WORKSPACE_JSON_BYTES + (qint64{16} * 1024 * 1024);

/// A file for libarchive, which loads a ZIP's whole directory into memory before it returns the first entry. `remaining`
/// bounds what it can read until then, and so the memory, and later what it can read for project.json.
struct BoundedInput
{
    QFile file;
    std::optional<qint64> remaining;
    const std::atomic_bool* cancelled = nullptr;
    std::array<char, 4096> buffer{};
};

la_ssize_t readBounded(archive*, void* context, const void** data)
{
    auto& input = *static_cast<BoundedInput*>(context);
    const auto count = input.file.read(input.buffer.data(), static_cast<qint64>(input.buffer.size()));
    if (count < 0 || (input.cancelled && *input.cancelled))
    {
        return -1;
    }
    if (input.remaining)
    {
        *input.remaining -= count;
        if (*input.remaining < 0)
        {
            return -1;
        }
    }
    *data = input.buffer.data();
    return static_cast<la_ssize_t>(count);
}

la_int64_t seekBounded(archive*, void* context, la_int64_t offset, int whence)
{
    auto& input = *static_cast<BoundedInput*>(context);
    const auto base = whence == SEEK_SET ? qint64{0} : whence == SEEK_CUR ? input.file.pos() : input.file.size();
    if (offset > (std::numeric_limits<qint64>::max)() - base || base + offset < 0 || !input.file.seek(base + offset))
    {
        return ARCHIVE_FATAL;
    }
    return base + offset;
}

/// The bytes of the only project.json of a ZIP, whatever its other entries are. Those are not read, only their names.
std::optional<QByteArray> projectJsonOf(const QString& path, const std::atomic_bool* cancelled)
{
    const ScopedUtf8ThreadLocale utf8Names;
    BoundedInput input{.file = QFile(path), .remaining = MAX_NEWER_DIRECTORY_BYTES, .cancelled = cancelled};
    const std::unique_ptr<archive, decltype(&archive_read_free)> reader(archive_read_new(), &archive_read_free);
    if (!input.file.open(QIODevice::ReadOnly) || !reader || archive_read_support_format_zip_seekable(reader.get()) != ARCHIVE_OK ||
        // By default on macOS, libarchive would unpack Finder metadata for each entry, without any of the limits here.
        archive_read_set_options(reader.get(), "zip:!mac-ext,zip:hdrcharset=UTF-8") != ARCHIVE_OK ||
        archive_read_set_seek_callback(reader.get(), &seekBounded) != ARCHIVE_OK ||
        archive_read_open(reader.get(), &input, nullptr, &readBounded, nullptr) != ARCHIVE_OK)
    {
        return std::nullopt;
    }
    std::optional<QByteArray> json;
    archive_entry* entry = nullptr;
    for (int count = 0;; ++count)
    {
        const auto status = archive_read_next_header(reader.get(), &entry);
        input.remaining.reset();
        if (status == ARCHIVE_EOF)
        {
            return json;
        }
        const auto* name = status == ARCHIVE_OK ? archive_entry_pathname_utf8(entry) : nullptr;
        if (name == nullptr || count >= MAX_NEWER_ENTRIES || (cancelled && *cancelled))
        {
            return std::nullopt;
        }
        if (std::string_view(name) != "project.json")
        {
            continue;
        }
        const auto size = archive_entry_size(entry);
        if (json || archive_entry_filetype(entry) != AE_IFREG || archive_entry_is_encrypted(entry) != 0 || archive_entry_hardlink(entry) ||
            archive_entry_symlink(entry) || size < 0 || size > MAX_WORKSPACE_JSON_BYTES)
        {
            return std::nullopt;
        }
        json.emplace();
        input.remaining = MAX_NEWER_JSON_INPUT_BYTES;
        std::array<char, BLOCK_BYTES> buffer{};
        for (;;)
        {
            const auto read = archive_read_data(reader.get(), buffer.data(), buffer.size());
            if (read < 0 || read > size - json->size() || (cancelled && *cancelled))
            {
                return std::nullopt;
            }
            if (read == 0)
            {
                break;
            }
            json->append(buffer.data(), static_cast<qsizetype>(read));
        }
        if (json->size() != size)
        {
            return std::nullopt;
        }
    }
}

/// For a ZIP that was refused: the refusal that names a newer MoTrack, if its project.json says that one saved it (#481).
/// Damage can look like that too. So this only chooses the message, and nothing of the file is used or changed.
std::optional<ProjectError> newerBundleError(const QString& path, const std::atomic_bool* cancelled)
{
    const auto json = projectJsonOf(path, cancelled);
    if (!json || (cancelled && *cancelled))
    {
        return std::nullopt;
    }
    QJsonObject object;
    try
    {
        object = parseWorkspaceJson(*json);
    }
    catch (const ProjectError&)
    {
        return std::nullopt; // Nested too deeply, so its version cannot be read.
    }
    if (object.value("format") != "MoTrack")
    {
        return std::nullopt;
    }
    const auto version = object.value("version").toInt();
    if (version > detail::NATIVE_DOCUMENT_VERSION)
    {
        return newerVersionError(version);
    }
    const auto feature = object.value("requires").toArray().first();
    if (version == detail::NATIVE_DOCUMENT_VERSION && feature.isString())
    {
        return missingFeatureError(feature.toString().toStdString());
    }
    return std::nullopt;
}

WorkspaceStorage readBundle(const QString& path, const std::atomic_bool* cancelled)
{
    QTemporaryDir payload;
    require(payload.isValid());
    const auto sourcePath = payload.filePath("source.trz");
    auto contents = readBundleMembers(path, sourcePath, cancelled);
    // The archive takes its own bounded snapshot before this temporary extraction is removed.
    return {.json = std::move(contents.json), .archive = std::make_shared<TrackerArchive>(TrackerArchive::open(sourcePath, cancelled))};
}

/// Whether a file still holds `storage`. It extracts nothing.
bool holdsStorage(const QString& path, const WorkspaceStorage& storage, const std::atomic_bool* cancelled)
{
    if (storage.archive)
    {
        const auto contents = readBundleMembers(path, {}, cancelled);
        return contents.json == storage.json && contents.archiveDigest == storage.archive->sourceDigest();
    }
    QFile input(path);
    // One byte more than expected, so that a longer file differs.
    return input.open(QIODevice::ReadOnly) && input.read(storage.json.size() + 1) == storage.json;
}

/// The new file, and the checksum of what was written to it. libarchive writes a stored ZIP from front to back.
struct HashedOutput
{
    QSaveFile& file;
    QCryptographicHash hash{QCryptographicHash::Sha256};
    qint64 size = 0;
};

la_ssize_t writeBlock(archive*, void* context, const void* data, std::size_t size)
{
    if (!std::in_range<qint64>(size))
    {
        return -1;
    }
    auto& output = *static_cast<HashedOutput*>(context);
    const auto written = output.file.write(static_cast<const char*>(data), static_cast<qint64>(size));
    if (written > 0)
    {
        output.hash.addData(QByteArrayView(static_cast<const char*>(data), written));
        output.size += written;
    }
    return static_cast<la_ssize_t>(written);
}

void writeMember(archive* writer,
                 const char* name,
                 QIODevice& input,
                 qint64 size,
                 const std::atomic_bool* cancelled,
                 const std::function<void(WorkspaceWriteProgress)>& progress,
                 const QByteArray& expectedDigest = {})
{
    const std::unique_ptr<archive_entry, decltype(&archive_entry_free)> entry(archive_entry_new(), &archive_entry_free);
    require(static_cast<bool>(entry));
    archive_entry_set_pathname_utf8(entry.get(), name);
    archive_entry_set_filetype(entry.get(), AE_IFREG);
    archive_entry_set_perm(entry.get(), 0600);
    archive_entry_set_size(entry.get(), size);
    require(archive_write_header(writer, entry.get()) == ARCHIVE_OK);
    std::array<char, BLOCK_BYTES> buffer{};
    QCryptographicHash digest(QCryptographicHash::Sha256);
    qint64 copied = 0;
    for (;;)
    {
        require(!cancelled || !*cancelled);
        const auto count = input.read(buffer.data(), static_cast<qint64>(buffer.size()));
        require(count >= 0 && count <= size - copied);
        if (count == 0)
        {
            break;
        }
        require(archive_write_data(writer, buffer.data(), static_cast<std::size_t>(count)) == count);
        digest.addData(QByteArrayView(buffer.data(), count));
        copied += count;
        if (progress)
            progress(WorkspaceWriteProgress::ArchiveChunkWritten);
    }
    require(expectedDigest.isEmpty() || digest.result() == expectedDigest);
    require(copied == size && archive_write_finish_entry(writer) == ARCHIVE_OK);
}

} // namespace

ProjectError newerVersionError(int version)
{
    ProjectError error("This project was saved by a newer MoTrack (format version " + std::to_string(version) +
                       "). Open it with that version.");
    return error;
}

ProjectError missingFeatureError(const std::string& feature)
{
    ProjectError error("This project needs a newer MoTrack: it requires the feature \"" + feature + "\". Open it with that version.");
    return error;
}

QJsonObject parseWorkspaceJson(const QByteArray& json)
{
    int depth = 0;
    bool inString = false;
    bool escaped = false;
    for (const char character : json)
    {
        if (inString)
        {
            if (escaped)
                escaped = false;
            else if (character == '\\')
                escaped = true;
            else if (character == '"')
                inString = false;
        }
        else if (character == '"')
            inString = true;
        else if (character == '{' || character == '[')
        {
            if (++depth > MAX_WORKSPACE_JSON_DEPTH)
                refuseDepth();
        }
        else if (character == '}' || character == ']')
            --depth;
    }
    return QJsonDocument::fromJson(json).object();
}

void requireWorkspaceJsonDepth(const QJsonObject& object)
{
    std::vector<std::pair<QJsonValue, int>> pending;
    pending.emplace_back(object, 1);
    while (!pending.empty())
    {
        const auto [container, depth] = std::move(pending.back());
        pending.pop_back();
        if (depth > MAX_WORKSPACE_JSON_DEPTH)
            refuseDepth();
        const auto visit = [&pending, depth](const QJsonValue& value)
        {
            if (value.isObject() || value.isArray())
                pending.emplace_back(value, depth + 1);
        };
        if (container.isObject())
        {
            const auto values = container.toObject();
            for (auto item = values.constBegin(); item != values.constEnd(); ++item)
                visit(item.value());
        }
        else
        {
            const auto values = container.toArray();
            for (const auto& value : values)
                visit(value);
        }
    }
}

WorkspaceStorage readWorkspaceStorage(const QString& path, const std::atomic_bool* cancelled)
{
    require(!cancelled || !*cancelled);
    QFile input(path);
    require(input.open(QIODevice::ReadOnly));
    if (input.peek(2) == "PK")
    {
        const auto size = input.size();
        input.close();
        try
        {
            require(size <= MAX_BUNDLE_BYTES);
            return readBundle(path, cancelled);
        }
        catch (const ProjectError&)
        {
            if (const auto newer = newerBundleError(path, cancelled))
            {
                throw ProjectError(*newer);
            }
            throw;
        }
    }
    require(input.size() <= MAX_WORKSPACE_JSON_BYTES);
    auto json = input.read(MAX_WORKSPACE_JSON_BYTES + 1);
    require(input.error() == QFileDevice::NoError && json.size() <= MAX_WORKSPACE_JSON_BYTES && (!cancelled || !*cancelled));
    return {.json = std::move(json), .archive = {}};
}

std::shared_ptr<const ProtectedOriginal>
protectWorkspaceStorage(const QString& path, const WorkspaceStorage& storage, const std::atomic_bool* cancelled)
{
    auto original = protectOriginal(path, cancelled);
    // The protected file itself: `path` can go through a link that changed since.
    const bool holds = holdsStorage(original->physicalPath, storage, cancelled);
    // The contents are read once more: if the file changed while it was protected and then changed back, `original` has
    // the contents of the changed file. No test can change the file back at the right moment, so none needs this.
    const bool same = holds && readFileContents(original->physicalPath, cancelled) == original->contents;
    if (cancelled != nullptr && cancelled->load())
    {
        throw DestinationCheckCancelled();
    }
    if (!same)
    {
        throw ProjectError("This project file changed while it was opened. Open it again.");
    }
    return original;
}

std::function<void(WorkspaceWriteProgress)> beforeCommit(std::function<void()> beforeReplacement)
{
    if (!beforeReplacement)
        return {};
    return [call = std::move(beforeReplacement)](WorkspaceWriteProgress progress)
    {
        if (progress == WorkspaceWriteProgress::ReadyToCommit)
            call();
    };
}

FileContents writeWorkspaceStorage(const QString& path,
                                   const QByteArray& json,
                                   const std::shared_ptr<const TrackerArchive>& source,
                                   const std::atomic_bool* cancelled,
                                   const std::function<void(WorkspaceWriteProgress)>& progress)
{
    require((!cancelled || !*cancelled) && json.size() <= MAX_WORKSPACE_JSON_BYTES);
    const auto destination = source ? externalArchiveDestination(path, *source) : path;
    requireUnprotectedDestination(destination, cancelled);
    QSaveFile output(destination);
    if (!source)
    {
        require(output.open(QIODevice::WriteOnly) && output.write(json) == json.size());
        if (progress)
            progress(WorkspaceWriteProgress::ReadyToCommit);
        const ReplacementPermit permit(destination, cancelled);
        require((!cancelled || !*cancelled) && output.commit());
        return {.size = json.size(), .sha256 = QCryptographicHash::hash(json, QCryptographicHash::Sha256)};
    }
    require(!QFileInfo(source->sourcePath()).isSymLink());
    QFile payload(source->sourcePath());
    require(payload.open(QIODevice::ReadOnly) && payload.size() > 0 && payload.size() <= MAX_TRACKER_ARCHIVE_BYTES);
    const auto payloadSize = payload.size();
    QBuffer metadata;
    metadata.setData(json);
    require(metadata.open(QIODevice::ReadOnly) && output.open(QIODevice::WriteOnly));
    // hdrcharset needs a UTF-8 thread LC_CTYPE on POSIX (MoTrack's libarchive has no iconv); on Windows it is
    // what sets the UTF-8 flag. The locale scope outlives the writer.
    const ScopedUtf8ThreadLocale utf8Names;
    HashedOutput hashed{.file = output};
    std::unique_ptr<archive, decltype(&archive_write_free)> writer(archive_write_new(), &archive_write_free);
    require(writer && archive_write_set_format_zip(writer.get()) == ARCHIVE_OK &&
            archive_write_set_options(writer.get(), "zip:compression=store,zip:hdrcharset=UTF-8") == ARCHIVE_OK &&
            archive_write_open(writer.get(), &hashed, nullptr, &writeBlock, nullptr) == ARCHIVE_OK);
    writeMember(writer.get(), "project.json", metadata, json.size(), cancelled, progress);
    writeMember(writer.get(), "tracker/source.trz", payload, payloadSize, cancelled, progress, source->sourceDigest());
    require(archive_write_close(writer.get()) == ARCHIVE_OK);
    writer.reset();
    if (progress)
        progress(WorkspaceWriteProgress::ReadyToCommit);
    const ReplacementPermit permit(destination, cancelled);
    require((!cancelled || !*cancelled) && output.commit());
    return {.size = hashed.size, .sha256 = hashed.hash.result()};
}

} // namespace motrack
