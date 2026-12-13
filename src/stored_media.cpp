#include "stored_media.hpp"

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

} // namespace

/// This is the only code here that depends on the platform.
std::expected<std::unique_ptr<QFile>, StoredMediaState> detail::openProjectFile(const QString& path)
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

/// The one open project file of some stored media.
struct detail::StoredMediaFile
{
    StoredMediaFile(std::unique_ptr<QFile> opened, const QString& filePath, FileLook before)
        : file(std::move(opened)), path(QFileInfo(filePath).absoluteFilePath()), look(std::move(before))
    {}

    struct Block
    {
        qint64 position = 0; ///< In the project file.
        QByteArray bytes;
    };

    std::unique_ptr<QFile> file;
    QString path;
    FileLook look; ///< From before the opening.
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
        QByteArray bytes;
        try
        {
            bytes = readPart(*file, position, (std::min)(MEDIA_BLOCK_BYTES, record.size - (index * MEDIA_BLOCK_BYTES)));
        }
        catch (const ContainerReadError&)
        {
            return std::unexpected(MediaFailure::Unreadable);
        }
        if (!matchesMediaBlock(record, index, bytes))
        {
            return std::unexpected(hasChanged() ? MediaFailure::Changed : MediaFailure::Damaged);
        }
        if (blocks.size() == MAX_KEPT_MEDIA_BLOCKS)
        {
            blocks.pop_back();
        }
        blocks.insert(blocks.begin(), {.position = position, .bytes = bytes});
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
            return !directory.saveId.isNull() && readContainerSaveId(*file, directory) != directory.saveId;
        }
        catch (const ContainerReadError&)
        {
            return false;
        }
        catch (const ProjectError&)
        {
            // It was right when the file was opened, so its bytes have changed.
            return true;
        }
    }
};

StoredMedia::StoredMedia(std::shared_ptr<detail::StoredMediaFile> file, MediaRecord record, qint64 position, QString name)
    : m_File(std::move(file)), m_Record(std::move(record)), m_Position(position), m_Name(std::move(name))
{
    // The file keeps whole blocks, so a second buffer is of no use.
    QIODevice::open(QIODevice::ReadOnly | QIODevice::Unbuffered);
}

StoredMedia::StoredMedia(qint64 size, QString name, MediaFailure failure)
    : m_Record{.size = size, .digest = {}, .blocks = {}}, m_Name(std::move(name)), m_Failure(failure)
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

const MediaRecord& StoredMedia::record() const noexcept
{
    return m_Record;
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
    const auto count = (std::min)(maximum, m_Record.size - from);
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
        const auto part = (std::min)(count - done, block->size() - offset);
        std::memcpy(data + done, block->constData() + offset, static_cast<std::size_t>(part));
        done += part;
    }
    return done;
}

qint64 StoredMedia::writeData(const char* /*data*/, qint64 /*size*/)
{
    return -1;
}

namespace
{

/// The state of a file that its reader refuses, without an error from the system.
StoredMediaState refusedState(detail::StoredMediaFile& opened, const QUuid& saveId, const std::atomic_bool* cancelled)
{
    const auto& found = opened.directory.saveId;
    if ((!found.isNull() && found != saveId) || opened.hasChanged())
    {
        return StoredMediaState::Changed;
    }
    // A file of another kind, for example of version 7, has replaced the project. It is not damaged.
    return !found.isNull() || isContainer(*opened.file, cancelled) ? StoredMediaState::Damaged : StoredMediaState::Changed;
}

OpenedStoredMedia openMedia(std::unique_ptr<QFile> file,
                            const QString& path,
                            FileLook before,
                            const QUuid& saveId,
                            std::span<const ExpectedMedia> expected,
                            const std::atomic_bool* cancelled)
{
    OpenedStoredMedia result;
    auto opened = std::make_shared<detail::StoredMediaFile>(std::move(file), path, std::move(before));
    auto& input = *opened->file;
    NativeEnvelope envelope;
    try
    {
        try
        {
            opened->directory = readContainerDirectory(input, cancelled);
            result.saveId = opened->directory.saveId;
            const auto json = readContainerProject(input, opened->directory, cancelled);
            envelope = readNativeEnvelope(json, opened->directory, cancelled).envelope;
            if (result.saveId != saveId)
            {
                result.newContents = describeNativeContents(opened->directory, input.size(), detail::digestOf(json, cancelled));
            }
        }
        catch (const ContainerReadError&)
        {
            throw;
        }
        catch (const ProjectError& error)
        {
            if (cancelled != nullptr && cancelled->load())
            {
                throw;
            }
            result.refusal = error.what();
            result.state = refusedState(*opened, saveId, cancelled);
            return result;
        }
    }
    catch (const ContainerReadError& error)
    {
        result.refusal = error.what();
        result.state = StoredMediaState::Unreadable;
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
    const auto changed = [&result]
    {
        result.state = StoredMediaState::Changed;
        result.media.clear();
        result.newContents.reset();
        return std::move(result);
    };
    bool damaged = false;
    bool unreadable = false;
    for (const auto& [wanted, name] : expected)
    {
        const bool lookedUp = wanted.damage != MediaDamage::Record;
        const auto found = lookedUp ? records.constFind({wanted.size, wanted.digest}) : records.cend();
        if (found != records.cend())
        {
            const auto entry = std::ranges::lower_bound(opened->directory.media, *found, {}, &ContainerEntry::index);
            // The envelope has compared its records with the directory, so the entry is there.
            if (entry->dataPosition)
            {
                result.media.push_back(
                    std::make_unique<StoredMedia>(opened, envelope.media.at(static_cast<std::size_t>(*found)), *entry->dataPosition, name));
                continue;
            }
            if (entry->unreadable)
            {
                unreadable = true;
                result.media.push_back(std::make_unique<StoredMedia>(wanted.size, name, MediaFailure::Unreadable));
                continue;
            }
        }
        else if (lookedUp)
        {
            // In the same version, a damaged record of this size is the only other explanation.
            const bool explained =
                sameVersion && std::ranges::any_of(envelope.media,
                                                   [size = wanted.size](const MediaRecord& record)
                                                   { return record.damage == MediaDamage::Record && record.size == size; });
            if (!explained)
            {
                return changed();
            }
        }
        damaged = true;
        result.media.push_back(std::make_unique<StoredMedia>(wanted.size, name, MediaFailure::Damaged));
    }
    if (damaged && opened->hasChanged())
    {
        return changed();
    }
    result.state = damaged       ? StoredMediaState::Damaged
                   : unreadable  ? StoredMediaState::Unreadable
                   : sameVersion ? StoredMediaState::SameVersion
                                 : StoredMediaState::NewVersion;
    return result;
}

} // namespace

OpenedStoredMedia detail::openStoredMedia(std::unique_ptr<QFile> file,
                                          const QString& path,
                                          const QUuid& saveId,
                                          std::span<const ExpectedMedia> expected,
                                          const std::atomic_bool* cancelled)
{
    return openMedia(std::move(file), path, FileLook(path), saveId, expected, cancelled);
}

OpenedStoredMedia
openStoredMedia(const QString& path, const QUuid& saveId, std::span<const ExpectedMedia> expected, const std::atomic_bool* cancelled)
{
    FileLook before(path);
    auto file = detail::openProjectFile(path);
    if (!file)
    {
        OpenedStoredMedia result;
        result.state = file.error();
        return result;
    }
    return openMedia(std::move(*file), path, std::move(before), saveId, expected, cancelled);
}

} // namespace motrack
