#include "stored_media.hpp"

#include "local_media_path.hpp"
#include "native_container.hpp"
#include "protected_originals.hpp"

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QStringList>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <exception>
#include <expected>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>

#ifdef Q_OS_WIN
#include "filesystem_path.hpp"

#include <QDir>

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

namespace
{

/// One version of a project file, open, and what was read from it through this handle.
struct FileVersion
{
    std::unique_ptr<QFile> file;
    QString path;
    QString place; ///< `detail::filePlace` of it.
    FileLook look; ///< From before the opening.
    ContainerDirectory directory;
    std::optional<NativeContents> newContents; ///< Only if it is not the version that was expected.
    bool saved = false;                        ///< A save of this session wrote it for the document of the reader.

    /// Looks again at the file after a failed check.
    [[nodiscard]] bool hasChanged() const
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

    /// Reads the directory and the media records. Throws as their readers.
    std::vector<MediaRecord> read(const QUuid& expected, const std::atomic_bool* cancelled)
    {
        directory = readContainerDirectory(*file, cancelled);
        const auto json = readContainerProject(*file, directory, cancelled);
        auto envelope = readNativeEnvelope(json, directory, cancelled).envelope;
        if (directory.saveId != expected)
        {
            newContents = describeNativeContents(directory, file->size(), detail::digestOf(json, cancelled));
        }
        return std::move(envelope.media);
    }

    [[nodiscard]] StoredMediaDamage damage() const
    {
        return {.projectFile = place, .saveId = directory.saveId, .newContents = newContents};
    }
};

/// The media of a file by size and digest. Two undamaged records never have the same ones.
QHash<std::pair<qint64, QByteArray>, int> mediaByContent(const std::vector<MediaRecord>& media)
{
    QHash<std::pair<qint64, QByteArray>, int> result;
    for (int index = 0; const auto& record : media)
    {
        if (!record.missing && record.damage != MediaDamage::Record)
        {
            result.insert({record.size, record.digest}, index);
        }
        ++index;
    }
    return result;
}

/// The envelope was compared with the directory, so the entry is there.
const ContainerEntry& mediaEntry(const ContainerDirectory& directory, int index)
{
    return *std::ranges::lower_bound(directory.media, index, {}, &ContainerEntry::index);
}

std::atomic_int& waiting()
{
    static std::atomic_int count{0};
    return count;
}

/// Waits until `done`, or until `cancelled` is set. That flag cannot wake anybody, so it is looked at again and again.
bool waitFor(std::condition_variable& changed,
             std::unique_lock<std::mutex>& lock,
             const std::atomic_bool* cancelled,
             const std::function<bool()>& done)
{
    constexpr std::chrono::milliseconds LOOK_AGAIN{20};
    if (done())
    {
        return true;
    }
    ++waiting();
    bool result = true;
    while (!done())
    {
        if (cancelled != nullptr && cancelled->load())
        {
            result = false;
            break;
        }
        if (cancelled != nullptr)
        {
            changed.wait_for(lock, LOOK_AGAIN);
        }
        else
        {
            changed.wait(lock);
        }
    }
    --waiting();
    return result;
}

} // namespace

/// The one open project file of some stored media. One thread reads, and the save worker closes the file or puts another
/// version in its place. The lock is never held while a file is opened.
struct detail::StoredMediaFile
{
    /// Media that somebody reads, as this version of the file has it.
    struct Slot
    {
        qint64 size = 0;
        QByteArray digest;
        std::optional<qint64> position; ///< In the project file. Nothing if this version does not have it.
    };
    struct Block
    {
        std::size_t slot = 0;
        qint64 index = 0;
        QByteArray bytes;
    };
    struct Refusal
    {
        MediaFailure failure = MediaFailure::Unreadable;
        std::optional<StoredMediaDamage> damage = {};
    };

    StoredMediaFile(FileVersion opened, const QUuid& owner) : document(owner), m_Version(std::move(opened))
    {}
    ~StoredMediaFile();
    StoredMediaFile(const StoredMediaFile&) = delete;
    StoredMediaFile& operator=(const StoredMediaFile&) = delete;
    StoredMediaFile(StoredMediaFile&&) = delete;
    StoredMediaFile& operator=(StoredMediaFile&&) = delete;

    QUuid document; ///< Never changes.

    /// This and `addSlot` only while the file is opened, before another thread knows it.
    [[nodiscard]] const FileVersion& version() const noexcept
    {
        return m_Version;
    }
    std::size_t addSlot(const MediaRecord& record, qint64 position)
    {
        const auto known = std::ranges::find(m_Slots, std::optional(position), &Slot::position);
        if (known != m_Slots.end())
        {
            return static_cast<std::size_t>(known - m_Slots.begin());
        }
        m_Slots.push_back({.size = record.size, .digest = record.digest, .position = position});
        return m_Slots.size() - 1;
    }

    /// A whole checked block.
    std::expected<QByteArray, Refusal> block(const MediaRecord& record, std::size_t slot, qint64 index, const std::atomic_bool* cancelled)
    {
        std::unique_lock lock(m_Mutex);
        if (!waitFor(m_Opened, lock, cancelled, [this] { return !m_Paused; }))
        {
            return std::unexpected(Refusal{.failure = MediaFailure::Paused});
        }
        // A block that was kept is right for every version, because the media is the same.
        const auto kept = std::ranges::find_if(m_Blocks, [&](const Block& known) { return known.slot == slot && known.index == index; });
        if (kept != m_Blocks.end())
        {
            std::rotate(m_Blocks.begin(), kept, kept + 1);
            return m_Blocks.front().bytes;
        }
        if (!m_Version.file)
        {
            return std::unexpected(Refusal{.failure = MediaFailure::Unreadable});
        }
        const auto start = m_Slots.at(slot).position;
        if (!start)
        {
            return std::unexpected(Refusal{.failure = MediaFailure::Changed});
        }
        QByteArray bytes;
        try
        {
            const auto offset = index * MEDIA_BLOCK_BYTES;
            bytes = readPart(*m_Version.file, *start + offset, (std::min)(MEDIA_BLOCK_BYTES, record.size - offset));
        }
        catch (const ContainerReadError&)
        {
            return std::unexpected(Refusal{.failure = MediaFailure::Unreadable});
        }
        if (!matchesMediaBlock(record, index, bytes))
        {
            if (m_Version.hasChanged())
            {
                return std::unexpected(Refusal{.failure = MediaFailure::Changed});
            }
            auto damage = m_Version.damage();
            damage.savedFor = m_Version.saved ? document : QUuid();
            damage.media = record;
            damage.block = index;
            return std::unexpected(Refusal{.failure = MediaFailure::Damaged, .damage = std::move(damage)});
        }
        if (m_Blocks.size() == MAX_KEPT_MEDIA_BLOCKS)
        {
            m_Blocks.pop_back();
        }
        m_Blocks.insert(m_Blocks.begin(), {.slot = slot, .index = index, .bytes = bytes});
        return bytes;
    }

    [[nodiscard]] bool isIn(const QString& place, const QUuid& saveId)
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Version.file && m_Version.directory.saveId == saveId && m_Version.place == place;
    }

    /// Returns when the file is closed, and nobody reads from it any more.
    void pause()
    {
        const std::scoped_lock lock(m_Mutex);
        m_Paused = m_Paused || m_Version.file;
        m_Version.file.reset();
    }

    /// There was no file after a pause.
    [[nodiscard]] bool isLost()
    {
        const std::scoped_lock lock(m_Mutex);
        return !m_Paused && !m_Version.file;
    }

    /// Ends a pause without a file, or does nothing.
    void giveUp()
    {
        {
            const std::scoped_lock lock(m_Mutex);
            m_Paused = false;
        }
        m_Opened.notify_all();
    }

    /// Goes on in this version. False, without any change, if it does not have all of the media that is read, and there is
    /// another one. With `onlyIfLost`, also if somebody else has found a file meanwhile, or a pause has begun.
    bool use(FileVersion next, const std::vector<MediaRecord>& media, bool onlyIfLost)
    {
        const auto found = mediaByContent(media);
        {
            const std::scoped_lock lock(m_Mutex);
            if (onlyIfLost && (m_Paused || m_Version.file))
            {
                return false;
            }
            std::vector<std::optional<qint64>> positions;
            positions.reserve(m_Slots.size());
            for (const auto& slot : m_Slots)
            {
                const auto index = found.constFind({slot.size, slot.digest});
                positions.push_back(index == found.cend() ? std::nullopt : mediaEntry(next.directory, *index).dataPosition);
            }
            if (m_Version.file && std::ranges::contains(positions, std::optional<qint64>()))
            {
                return false;
            }
            for (std::size_t i = 0; i < m_Slots.size(); ++i)
            {
                m_Slots[i].position = positions[i];
            }
            if (next.directory.saveId == m_Version.directory.saveId)
            {
                next.newContents = std::move(m_Version.newContents); // Nothing new, but maybe still unknown to the session.
                next.saved = next.saved || m_Version.saved;
            }
            std::swap(m_Version, next);
            m_Paused = false;
        }
        m_Opened.notify_all();
        return true; // `next` closes the old file, without the lock.
    }

    [[nodiscard]] QUuid saveId()
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Version.directory.saveId;
    }
    [[nodiscard]] QString place()
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Version.place;
    }
    [[nodiscard]] bool isPaused()
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Paused;
    }

    /// A save of this session wrote this version for the document.
    void wasSaved(const QUuid& saveId)
    {
        const std::scoped_lock lock(m_Mutex);
        if (m_Version.directory.saveId == saveId)
        {
            m_Version.saved = true;
        }
    }

  private:
    std::mutex m_Mutex;
    std::condition_variable m_Opened;
    bool m_Paused = false;
    FileVersion m_Version; ///< Without a file during a pause, and after one if no file could be opened.
    std::vector<Slot> m_Slots;
    std::vector<Block> m_Blocks; ///< All checked. The one that was used last comes first.
};

namespace
{

/// All open project files with stored media in this process. A path is always its `detail::filePlace`.
class OpenFiles
{
  public:
    static OpenFiles& instance()
    {
        // Never destroyed: a worker can still close its last file while the program exits.
        [[clang::no_destroy]] static OpenFiles files;
        return files;
    }

    /// Before a file is opened. Nothing if cancelled. No pause of this file begins before `end` with this number.
    std::optional<std::uint64_t> begin(const QString& place, const std::atomic_bool* cancelled)
    {
        std::unique_lock lock(m_Mutex);
        if (!waitFor(m_Changed, lock, cancelled, [&] { return !m_Paused.contains(place); }))
        {
            return std::nullopt;
        }
        m_Opening.push_back({.number = ++m_Number, .place = place});
        return m_Number;
    }
    void end(std::uint64_t number)
    {
        {
            const std::scoped_lock lock(m_Mutex);
            std::erase_if(m_Opening, [number](const Opening& opening) { return opening.number == number; });
        }
        m_Changed.notify_all();
    }

    void add(const std::shared_ptr<detail::StoredMediaFile>& file, const QString& place)
    {
        const std::scoped_lock lock(m_Mutex);
        m_Files.push_back({.id = file.get(), .file = file, .document = file->document, .place = place});
    }
    void moved(const detail::StoredMediaFile* file, const QString& place)
    {
        const std::scoped_lock lock(m_Mutex);
        std::ranges::find(m_Files, file, &Known::id)->place = place;
    }
    /// After it was closed.
    void remove(const detail::StoredMediaFile* file)
    {
        {
            const std::scoped_lock lock(m_Mutex);
            std::erase_if(m_Files, [file](const Known& known) { return known.id == file; });
        }
        m_Changed.notify_all();
    }

    void pause(const QString& place)
    {
        {
            std::unique_lock lock(m_Mutex);
            m_Paused.push_back(place);
            waitFor(m_Changed, lock, nullptr, [&] { return !std::ranges::contains(m_Opening, place, &Opening::place); });
        }
        for (const auto& file : at(place, {}))
        {
            file->pause();
        }
        // The others have lost their last owner, which is closing them now.
        std::unique_lock lock(m_Mutex);
        waitFor(
            m_Changed,
            lock,
            nullptr,
            [&]
            { return std::ranges::none_of(m_Files, [&](const Known& known) { return known.place == place && known.file.expired(); }); });
    }
    /// Ends a pause. If it was the last one of the file, the caller opens that now, until `end` with this number.
    std::optional<std::uint64_t> resume(const QString& place)
    {
        const std::scoped_lock lock(m_Mutex);
        m_Paused.removeOne(place);
        if (m_Paused.contains(place))
        {
            return std::nullopt;
        }
        m_Opening.push_back({.number = ++m_Number, .place = place});
        return m_Number;
    }

    /// Those in this place, and those of these documents.
    [[nodiscard]] std::vector<std::shared_ptr<detail::StoredMediaFile>> at(const QString& place, std::span<const QUuid> documents)
    {
        std::vector<std::shared_ptr<detail::StoredMediaFile>> result; // Not under the lock if it holds the last owner.
        const std::scoped_lock lock(m_Mutex);
        result.reserve(m_Files.size());
        for (const auto& known : m_Files)
        {
            if (known.place == place || (!known.document.isNull() && std::ranges::contains(documents, known.document)))
            {
                if (auto file = known.file.lock())
                {
                    result.push_back(std::move(file));
                }
            }
        }
        return result;
    }

    /// Returns when everybody who is opening a file now has finished.
    void waitForOpenings()
    {
        std::unique_lock lock(m_Mutex);
        const auto last = m_Number;
        waitFor(m_Changed,
                lock,
                nullptr,
                [&] { return std::ranges::none_of(m_Opening, [last](const Opening& opening) { return opening.number <= last; }); });
    }

  private:
    struct Known
    {
        const detail::StoredMediaFile* id;
        std::weak_ptr<detail::StoredMediaFile> file;
        QUuid document;
        QString place;
    };
    struct Opening
    {
        std::uint64_t number;
        QString place;
    };
    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    std::vector<Known> m_Files;
    std::vector<Opening> m_Opening;
    QStringList m_Paused; ///< One for each pause.
    std::uint64_t m_Number = 0;
};

/// While it exists, no pause of the file begins.
class OpeningProject
{
  public:
    /// Throws ProjectError when cancelled.
    OpeningProject(const QString& place, const std::atomic_bool* cancelled)
        : m_Number(OpenFiles::instance().begin(place, cancelled).value_or(0))
    {
        if (m_Number == 0)
        {
            throw ProjectError("Opening the stored media was canceled.");
        }
    }
    ~OpeningProject()
    {
        OpenFiles::instance().end(m_Number);
    }
    OpeningProject(const OpeningProject&) = delete;
    OpeningProject& operator=(const OpeningProject&) = delete;
    OpeningProject(OpeningProject&&) = delete;
    OpeningProject& operator=(OpeningProject&&) = delete;

  private:
    std::uint64_t m_Number; ///< The first one is 1.
};

struct OpenAgain
{
    QUuid saved = {}; ///< The version that a save wrote for the document of the reader.
    bool onlyIfLost = false;
};

/// Opens the file in this place for media that somebody reads already. False if the reader stays as it was.
bool openAgain(detail::StoredMediaFile& file, const QString& place, const OpenAgain& how = {})
{
    try
    {
        FileVersion next{
            .file = {}, .path = place, .place = place, .look = FileLook(place), .directory = {}, .newContents = {}, .saved = false};
        auto opened = detail::openProjectFile(place);
        if (!opened)
        {
            return false;
        }
        next.file = std::move(*opened);
        const auto media = next.read(file.saveId(), nullptr);
        next.saved = !how.saved.isNull() && next.directory.saveId == how.saved;
        if (!file.use(std::move(next), media, how.onlyIfLost))
        {
            return false;
        }
        OpenFiles::instance().moved(&file, place);
        return true;
    }
    catch (const std::exception&)
    {
        return false;
    }
}

/// Tries again to open a file that was not there after a pause. False if it must wait for another pause, and is cancelled.
bool openLost(detail::StoredMediaFile& file, const std::atomic_bool* cancelled)
{
    const auto place = file.place();
    try
    {
        const OpeningProject opening(place, cancelled);
        openAgain(file, place, {.saved = {}, .onlyIfLost = true});
        return true;
    }
    catch (const ProjectError&)
    {
        return false;
    }
}

} // namespace

detail::StoredMediaFile::~StoredMediaFile()
{
    m_Version.file.reset(); // Before anybody hears that it is closed.
    OpenFiles::instance().remove(this);
}

int detail::waitingForStoredMedia() noexcept
{
    return waiting().load();
}

StoredMediaPause::StoredMediaPause(const QString& projectFile) : m_Place(detail::filePlace(projectFile))
{
    OpenFiles::instance().pause(m_Place);
}

StoredMediaPause::~StoredMediaPause()
{
    auto& files = OpenFiles::instance();
    const auto opening = files.resume(m_Place);
    if (!opening)
    {
        return; // Another save still needs it closed, and opens it at its end.
    }
    for (const auto& file : files.at(m_Place, {}))
    {
        if (file->isPaused() && !openAgain(*file, m_Place))
        {
            file->giveUp();
        }
    }
    files.end(*opening);
}

void switchStoredMedia(const QString& projectFile, const QUuid& saveId, std::span<const QUuid> documents) noexcept
{
    try
    {
        auto& files = OpenFiles::instance();
        const auto place = detail::filePlace(projectFile);
        files.waitForOpenings(); // Somebody can have opened the old file directly before it was replaced.
        const OpeningProject opening(place, nullptr);
        for (const auto& file : files.at(place, documents))
        {
            // The session hears of this version only later, and then this damage must not count for an even newer one.
            const bool saved = std::ranges::contains(documents, file->document);
            if (!file->isIn(place, saveId))
            {
                openAgain(*file, place, {.saved = saved ? saveId : QUuid(), .onlyIfLost = false});
            }
            else if (saved)
            {
                file->wasSaved(saveId);
            }
        }
    }
    catch (const std::exception&)
    {
        return; // The readers stay where they are, and their bytes are still right.
    }
}

StoredMedia::StoredMedia(std::shared_ptr<detail::StoredMediaFile> file, MediaRecord record, std::size_t slot, QString name)
    : m_File(std::move(file)), m_Record(std::move(record)), m_Slot(slot), m_Name(std::move(name)),
      m_Damage(std::make_shared<std::optional<StoredMediaDamage>>())
{
    // The file keeps whole blocks, so a second buffer is of no use.
    QIODevice::open(QIODevice::ReadOnly | QIODevice::Unbuffered);
}

StoredMedia::StoredMedia(qint64 size, QString name, MediaFailure failure, std::optional<StoredMediaDamage> damage)
    : m_Record{.size = size, .digest = {}, .blocks = {}}, m_Name(std::move(name)), m_Failure(failure),
      m_Damage(std::make_shared<std::optional<StoredMediaDamage>>(std::move(damage)))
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

std::shared_ptr<const std::optional<StoredMediaDamage>> StoredMedia::damage() const noexcept
{
    return m_Damage;
}

void StoredMedia::setCancelled(const std::atomic_bool* cancelled) noexcept
{
    m_Cancelled = cancelled;
}

void StoredMedia::retry() noexcept
{
    if (m_File && (m_Failure == MediaFailure::Paused || m_Failure == MediaFailure::Unreadable))
    {
        m_Failure = MediaFailure::None;
    }
}

bool StoredMedia::isIn(const QString& projectFile, const QUuid& saveId) const
{
    return m_File && m_File->isIn(projectFile, saveId);
}

qint64 StoredMedia::readData(char* data, qint64 maximum)
{
    if (m_Failure != MediaFailure::None)
    {
        return -1;
    }
    if (m_File->isLost() && !openLost(*m_File, m_Cancelled))
    {
        m_Failure = MediaFailure::Paused;
        return -1;
    }
    const auto from = pos();
    const auto count = (std::min)(maximum, m_Record.size - from);
    qint64 done = 0;
    while (done < count)
    {
        const auto at = from + done;
        const auto block = m_File->block(m_Record, m_Slot, at / MEDIA_BLOCK_BYTES, m_Cancelled);
        if (!block)
        {
            // Not even the bytes before it are returned, so nobody can take the failure for an end.
            m_Failure = block.error().failure;
            if (block.error().damage)
            {
                *m_Damage = block.error().damage;
                (*m_Damage)->name = m_Name;
            }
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
StoredMediaState refusedState(const FileVersion& version, const QUuid& saveId, const std::atomic_bool* cancelled)
{
    const auto& found = version.directory.saveId;
    if ((!found.isNull() && found != saveId) || version.hasChanged())
    {
        return StoredMediaState::Changed;
    }
    // A file of another kind, for example of version 7, has replaced the project. It is not damaged.
    return !found.isNull() || isContainer(*version.file, cancelled) ? StoredMediaState::Damaged : StoredMediaState::Changed;
}

OpenedStoredMedia openMedia(FileVersion version,
                            const QUuid& saveId,
                            std::span<const ExpectedMedia> expected,
                            const std::atomic_bool* cancelled,
                            const QUuid& document)
{
    OpenedStoredMedia result;
    std::vector<MediaRecord> records;
    try
    {
        try
        {
            records = version.read(saveId, cancelled);
            result.saveId = version.directory.saveId;
            result.newContents = version.newContents;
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
            result.saveId = version.directory.saveId;
            result.refusal = error.what();
            result.state = refusedState(version, saveId, cancelled);
            if (result.state == StoredMediaState::Damaged)
            {
                result.damage = StoredMediaDamage{.projectFile = version.place, .saveId = saveId};
            }
            return result;
        }
    }
    catch (const ContainerReadError& error)
    {
        result.saveId = version.directory.saveId;
        result.refusal = error.what();
        result.state = StoredMediaState::Unreadable;
        return result;
    }

    const auto found = mediaByContent(records);
    const bool sameVersion = result.saveId == saveId;
    const auto changed = [&result]
    {
        result.state = StoredMediaState::Changed;
        result.media.clear();
        result.newContents.reset();
        result.damage.reset();
        return std::move(result);
    };
    const auto file = std::make_shared<detail::StoredMediaFile>(std::move(version), document);
    const auto& opened = file->version();
    bool damaged = false;
    bool unreadable = false;
    const auto addDamaged = [&](const ExpectedMedia& wanted, bool known)
    {
        damaged = true;
        std::optional<StoredMediaDamage> damage;
        if (!known)
        {
            damage = opened.damage();
            damage->media = wanted.record;
            damage->name = wanted.name;
            result.damage = result.damage ? result.damage : damage;
        }
        result.media.push_back(std::make_unique<StoredMedia>(wanted.record.size, wanted.name, MediaFailure::Damaged, std::move(damage)));
    };
    for (const auto& wanted : expected)
    {
        const auto& record = wanted.record;
        if (record.damage == MediaDamage::Record)
        {
            addDamaged(wanted, true);
            continue;
        }
        const auto index = found.constFind({record.size, record.digest});
        if (index == found.cend())
        {
            // In the same version, a damaged record of this size is the only other explanation.
            if (!sameVersion || std::ranges::none_of(records,
                                                     [&record](const MediaRecord& other)
                                                     { return other.damage == MediaDamage::Record && other.size == record.size; }))
            {
                return changed();
            }
            addDamaged(wanted, false);
            continue;
        }
        const auto& entry = mediaEntry(opened.directory, *index);
        if (entry.dataPosition)
        {
            const auto& own = records.at(static_cast<std::size_t>(*index));
            result.media.push_back(std::make_unique<StoredMedia>(file, own, file->addSlot(own, *entry.dataPosition), wanted.name));
        }
        else if (entry.unreadable)
        {
            unreadable = true;
            result.media.push_back(std::make_unique<StoredMedia>(record.size, wanted.name, MediaFailure::Unreadable));
        }
        else
        {
            addDamaged(wanted, false);
        }
    }
    if (damaged && opened.hasChanged())
    {
        return changed();
    }
    result.state = damaged       ? StoredMediaState::Damaged
                   : unreadable  ? StoredMediaState::Unreadable
                   : sameVersion ? StoredMediaState::SameVersion
                                 : StoredMediaState::NewVersion;
    OpenFiles::instance().add(file, opened.place); // From here on, a save can close or switch it.
    return result;
}

/// Before the file is opened.
FileVersion versionAt(const QString& path)
{
    return {.file = {},
            .path = QFileInfo(path).absoluteFilePath(),
            .place = detail::filePlace(path),
            .look = FileLook(path),
            .directory = {},
            .newContents = {},
            .saved = false};
}

} // namespace

OpenedStoredMedia detail::openStoredMedia(std::unique_ptr<QFile> file,
                                          const QString& path,
                                          const QUuid& saveId,
                                          std::span<const ExpectedMedia> expected,
                                          const std::atomic_bool* cancelled,
                                          const QUuid& document)
{
    auto version = versionAt(path);
    version.file = std::move(file);
    return openMedia(std::move(version), saveId, expected, cancelled, document);
}

OpenedStoredMedia openStoredMedia(const QString& path,
                                  const QUuid& saveId,
                                  std::span<const ExpectedMedia> expected,
                                  const std::atomic_bool* cancelled,
                                  const QUuid& document)
{
    const OpeningProject opening(detail::filePlace(path), cancelled);
    auto version = versionAt(path);
    auto file = detail::openProjectFile(path);
    if (!file)
    {
        OpenedStoredMedia result;
        result.state = file.error();
        return result;
    }
    version.file = std::move(*file);
    return openMedia(std::move(version), saveId, expected, cancelled, document);
}

OpenedStoredMedia openStoredMedia(const StoredDocumentMedia& stored, const QUuid& document, const std::atomic_bool* cancelled)
{
    std::vector<ExpectedMedia> expected;
    for (const auto& reference : stored.references)
    {
        if (!reference.media.record.missing)
        {
            expected.push_back(reference.media);
        }
    }
    auto result = openStoredMedia(stored.projectFile, stored.saveId, expected, cancelled, document);
    if (result.media.size() != expected.size())
    {
        return result;
    }
    std::vector<std::unique_ptr<StoredMedia>> all;
    all.reserve(stored.references.size());
    auto next = result.media.begin();
    for (const auto& reference : stored.references)
    {
        all.push_back(reference.media.record.missing
                          ? std::make_unique<StoredMedia>(reference.media.record.size, reference.media.name, MediaFailure::Missing)
                          : std::move(*next++));
    }
    result.media = std::move(all);
    return result;
}

QHash<QString, QString> StoredDocumentMedia::locations() const
{
    QHash<QString, QString> result;
    for (const auto& reference : references)
    {
        // Nothing can be below a file.
        result.insert(reference.media.name, projectFile + "/media/" + QString::number(reference.index));
    }
    return result;
}

} // namespace motrack
