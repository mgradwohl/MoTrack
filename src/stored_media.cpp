#include "stored_media.hpp"

#include "legacy_project.hpp"
#include "local_media_path.hpp"
#include "native_container.hpp"

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QHash>

#include <algorithm>
#include <cstring>
#include <expected>
#include <optional>
#include <utility>

#ifdef Q_OS_WIN
#include "filesystem_path.hpp"

#include <QDir>

#include <cstdint>

#include <fcntl.h>
#include <io.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace motrack
{
namespace
{

/// What the path leads to. It only decides which message a failure gets.
struct FileLook
{
    qint64 size = 0;
    QDateTime modified;
    std::optional<QString> identity;

    explicit FileLook(const QString& path) : identity(localFileIdentity(path))
    {
        const QFileInfo info(path);
        size = info.size();
        modified = info.lastModified();
    }
    bool operator==(const FileLook&) const = default;
};

/// Opens a project file for reading. This is the only code here that depends on the platform. On Windows, others can then
/// read, move, replace and delete the file, but not write to it, which QFile cannot ask for. There is no second try with
/// more sharing. Elsewhere, nothing can prevent that others write.
std::expected<std::unique_ptr<QFile>, StoredMediaState> openShared(const QString& path)
{
    auto file = std::make_unique<QFile>(path);
    constexpr auto MODE = QIODevice::ReadOnly | QIODevice::Unbuffered;
    if (!QFileInfo(path).isFile())
    {
        return std::unexpected(StoredMediaState::Unreadable);
    }
#ifdef Q_OS_WIN
    // As in localFileIdentity(): an extended path can be longer than MAX_PATH.
    auto native = QDir::toNativeSeparators(QFileInfo(path).canonicalFilePath());
    if (!native.startsWith(R"(\\?\)"))
    {
        native = native.startsWith(R"(\\)") ? R"(\\?\UNC\)" + native.mid(2) : R"(\\?\)" + native;
    }
    const auto name = toFilesystemPath(native);
    const auto handle = CreateFileW(
        name.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
    {
        return std::unexpected(GetLastError() == ERROR_SHARING_VIOLATION ? StoredMediaState::InUse : StoredMediaState::Unreadable);
    }
    // The descriptor owns the handle, and then the QFile owns the descriptor.
    const int descriptor = _open_osfhandle(reinterpret_cast<std::intptr_t>(handle), _O_RDONLY | _O_BINARY);
    if (descriptor < 0)
    {
        CloseHandle(handle);
        return std::unexpected(StoredMediaState::Unreadable);
    }
    if (!file->open(descriptor, MODE, QFileDevice::AutoCloseHandle))
    {
        _close(descriptor);
        return std::unexpected(StoredMediaState::Unreadable);
    }
#else
    if (!file->open(MODE))
    {
        return std::unexpected(StoredMediaState::Unreadable);
    }
#endif
    return file;
}

} // namespace

/// The one open project file of some stored media.
struct detail::StoredMediaFile
{
    StoredMediaFile(std::unique_ptr<QFile> opened, const QString& filePath)
        : file(std::move(opened)), path(QFileInfo(filePath).absoluteFilePath()), look(path)
    {}

    struct Block
    {
        qint64 position = 0; ///< In the project file.
        QByteArray bytes;
    };

    std::unique_ptr<QFile> file;
    QString path;
    FileLook look; ///< From the opening.
    ContainerDirectory directory;
    std::vector<Block> blocks; ///< All checked. The one that was used last comes first.

    /// A whole checked block. `start` is the position of the media.
    std::expected<QByteArray, MediaFailure> block(const MediaRecord& record, qint64 start, qint64 index)
    {
        const auto position = start + (index * MEDIA_BLOCK_BYTES);
        const auto kept = std::ranges::find(blocks, position, &Block::position);
        if (kept != blocks.end())
        {
            std::rotate(blocks.begin(), kept, kept + 1);
            return blocks.front().bytes;
        }
        auto bytes = read(position, std::min(MEDIA_BLOCK_BYTES, record.size - (index * MEDIA_BLOCK_BYTES)));
        if (!bytes)
        {
            return std::unexpected(MediaFailure::Unreadable);
        }
        if (!matchesMediaBlock(record, index, *bytes))
        {
            return std::unexpected(hasChanged() ? MediaFailure::Changed : MediaFailure::Damaged);
        }
        if (blocks.size() == MAX_KEPT_MEDIA_BLOCKS)
        {
            blocks.pop_back();
        }
        blocks.insert(blocks.begin(), {.position = position, .bytes = *bytes});
        return std::move(*bytes);
    }

  private:
    /// Nothing if the system reports an error. Fewer bytes if the file is shorter than it was.
    std::optional<QByteArray> read(qint64 position, qint64 count)
    {
        if (!file->seek(position)) // This also clears an error from other media.
        {
            return std::nullopt;
        }
        QByteArray bytes(count, Qt::Uninitialized);
        qint64 done = 0;
        while (done < count)
        {
            const auto got = file->read(bytes.data() + done, count - done);
            // As in detail::readBytes(): Qt can return the bytes of a read that failed, with the error set.
            if (got < 0 || file->error() != QFileDevice::NoError)
            {
                return std::nullopt;
            }
            if (got == 0)
            {
                break;
            }
            done += got;
        }
        bytes.truncate(done);
        return bytes;
    }

    /// Looks again at the file after a failed check.
    bool hasChanged()
    {
        if (FileLook(path) != look)
        {
            return true;
        }
        try
        {
            return readContainerSaveId(*file, directory) != directory.saveId;
        }
        catch (const ProjectError&)
        {
            // It was right when the file was opened. Without an error from the system, its bytes have changed.
            return file->error() == QFileDevice::NoError;
        }
    }
};

StoredMedia::StoredMedia(std::shared_ptr<detail::StoredMediaFile> file, MediaRecord record, qint64 position, QString name)
    : m_File(std::move(file)), m_Record(std::move(record)), m_Position(position), m_Name(std::move(name))
{
    // The file keeps whole blocks, so a second buffer is of no use.
    QIODevice::open(QIODevice::ReadOnly | QIODevice::Unbuffered);
}

StoredMedia::StoredMedia(qint64 size, QString name)
    : m_Record{.size = size, .digest = {}, .blocks = {}}, m_Name(std::move(name)), m_Failure(MediaFailure::Damaged)
{
    QIODevice::open(QIODevice::ReadOnly | QIODevice::Unbuffered);
}

qint64 StoredMedia::size() const
{
    return m_Record.size;
}

const QString& StoredMedia::name() const noexcept
{
    return m_Name;
}

MediaFailure StoredMedia::failure() const noexcept
{
    return m_Failure;
}

qint64 StoredMedia::readData(char* data, qint64 maximum)
{
    if (m_Failure != MediaFailure::None)
    {
        return -1;
    }
    const auto from = pos();
    const auto count = std::min(maximum, m_Record.size - from);
    qint64 done = 0;
    while (done < count)
    {
        const auto at = from + done;
        const auto block = m_File->block(m_Record, m_Position, at / MEDIA_BLOCK_BYTES);
        if (!block)
        {
            // Not even the bytes before it are returned, so nobody can take the failure for an end.
            m_Failure = block.error();
            return -1;
        }
        const auto offset = at % MEDIA_BLOCK_BYTES;
        const auto part = std::min(count - done, block->size() - offset);
        std::memcpy(data + done, block->constData() + offset, static_cast<std::size_t>(part));
        done += part;
    }
    return done;
}

qint64 StoredMedia::writeData(const char* /*data*/, qint64 /*size*/)
{
    return -1;
}

OpenedStoredMedia detail::openStoredMedia(std::unique_ptr<QFile> file,
                                          const QString& path,
                                          const QUuid& saveId,
                                          std::span<const ExpectedMedia> expected,
                                          const std::atomic_bool* cancelled)
{
    OpenedStoredMedia result;
    auto opened = std::make_shared<StoredMediaFile>(std::move(file), path);
    auto& input = *opened->file;
    NativeEnvelope envelope;
    try
    {
        opened->directory = readContainerDirectory(input, cancelled);
        result.saveId = opened->directory.saveId;
        envelope = readNativeEnvelope(readContainerProject(input, opened->directory, cancelled), opened->directory, cancelled).envelope;
    }
    catch (const ProjectError& error)
    {
        if (cancelled != nullptr && cancelled->load())
        {
            throw;
        }
        const bool otherVersion = !result.saveId.isNull() && result.saveId != saveId;
        result.state = input.error() != QFileDevice::NoError ? StoredMediaState::Unreadable
                       : otherVersion                        ? StoredMediaState::Changed
                                                             : StoredMediaState::Damaged;
        result.refusal = error.what();
        return result;
    }

    // Two undamaged records never have the same size and digest.
    QHash<std::pair<qint64, QByteArray>, int> records;
    for (int index = 0; const auto& record : envelope.media)
    {
        if (!record.missing && record.damage != MediaDamage::Record)
        {
            records.insert({record.size, record.digest}, index);
        }
        ++index;
    }
    const bool sameVersion = result.saveId == saveId;
    result.state = sameVersion ? StoredMediaState::SameVersion : StoredMediaState::NewVersion;
    const auto addDamaged = [&result](const ExpectedMedia& wanted)
    {
        result.state = StoredMediaState::Damaged;
        result.media.push_back(std::make_unique<StoredMedia>(wanted.size, wanted.name));
    };
    for (const auto& wanted : expected)
    {
        const auto found = records.constFind({wanted.size, wanted.digest});
        if (found != records.cend())
        {
            const auto entry = std::ranges::lower_bound(opened->directory.media, *found, {}, &ContainerEntry::index);
            // The envelope has compared its records with the directory, so the entry is there.
            if (entry->dataPosition)
            {
                result.media.push_back(std::make_unique<StoredMedia>(
                    opened, envelope.media.at(static_cast<std::size_t>(*found)), *entry->dataPosition, wanted.name));
            }
            else
            {
                addDamaged(wanted);
            }
            continue;
        }
        // In the same version, a damaged record of this size is the only other explanation.
        const bool damaged =
            sameVersion && std::ranges::any_of(envelope.media,
                                               [&wanted](const MediaRecord& record)
                                               { return record.damage == MediaDamage::Record && record.size == wanted.size; });
        if (!damaged)
        {
            result.state = StoredMediaState::Changed;
            result.media.clear();
            return result;
        }
        addDamaged(wanted);
    }
    return result;
}

OpenedStoredMedia
openStoredMedia(const QString& path, const QUuid& saveId, std::span<const ExpectedMedia> expected, const std::atomic_bool* cancelled)
{
    auto file = openShared(path);
    if (!file)
    {
        OpenedStoredMedia result;
        result.state = file.error();
        return result;
    }
    return detail::openStoredMedia(std::move(*file), path, saveId, expected, cancelled);
}

} // namespace motrack
