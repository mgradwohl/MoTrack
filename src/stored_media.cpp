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
#include <tuple>
#include <utility>

#ifdef Q_OS_LINUX
#include <fcntl.h>
#endif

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

/// Where a version of a project file has some media.
struct MediaPlace
{
    std::optional<int> record;      ///< In the list of media. Nothing if it is not there, or if its record is damaged.
    std::optional<qint64> position; ///< In the file.
    /// Why there is no position: `Damaged`, `Unreadable`, or `Changed` if this version does not have the media.
    MediaFailure failure = MediaFailure::None;
};

/// `media` is the list of that version, and `found` is `mediaByContent` of it. `sameVersion` says whether this was the
/// version in which somebody saw the wanted media.
MediaPlace placeOf(const ContainerDirectory& directory,
                   const std::vector<MediaRecord>& media,
                   const QHash<std::pair<qint64, QByteArray>, int>& found,
                   const std::pair<qint64, QByteArray>& wanted,
                   bool sameVersion)
{
    const auto index = found.constFind(wanted);
    if (index == found.cend())
    {
        // In the same version, a damaged record of this size is the only other explanation.
        const bool damaged =
            sameVersion && std::ranges::any_of(media,
                                               [&wanted](const MediaRecord& other)
                                               { return other.damage == MediaDamage::Record && other.size == wanted.first; });
        return {.record = {}, .position = {}, .failure = damaged ? MediaFailure::Damaged : MediaFailure::Changed};
    }
    const auto& entry = mediaEntry(directory, *index);
    return {.record = *index,
            .position = entry.dataPosition,
            .failure = entry.dataPosition ? MediaFailure::None
                       : entry.unreadable ? MediaFailure::Unreadable
                                          : MediaFailure::Damaged};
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

/// Linux then asks the drive again. Elsewhere, a second read can get the same bytes from the system's memory.
void forgetCached([[maybe_unused]] const QFile& file, [[maybe_unused]] qint64 offset, [[maybe_unused]] qint64 size)
{
#ifdef Q_OS_LINUX
    // The system only forgets whole pages, so the ones at both ends are included.
    constexpr qint64 LARGEST_PAGE = 65536;
    const auto from = offset - (offset % LARGEST_PAGE);
    std::ignore = posix_fadvise(file.handle(), from, offset + size + LARGEST_PAGE - from, POSIX_FADV_DONTNEED);
#endif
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
        std::optional<qint64> position; ///< In the project file.
        /// Why this version has no position for it (`MediaPlace`).
        MediaFailure failure = MediaFailure::None;
        QUuid version; ///< The last one that surely had it. Another project can be in the place meanwhile.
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
        QByteArray stored = {}; ///< Only for a block that does not match its checksum: what is there.
    };

    /// Why another version comes in the place of this one.
    enum class Reason : std::uint8_t
    {
        Saved,   ///< A save wrote it.
        Resumed, ///< The pause is over.
        Lost     ///< Somebody wants to read media that this reader does not have.
    };
    struct Change
    {
        Reason reason = Reason::Saved;
        std::optional<std::size_t> lost = {}; ///< That media, only for `Lost`.
        /// The change is only for a reader that is still in this place. Nothing if it may come from anywhere.
        std::optional<QString> from = {};
    };

    StoredMediaFile(FileVersion opened, const QUuid& owner, OpenProjectFile opener)
        : document(owner), open(std::move(opener)), m_Version(std::move(opened))
    {}
    ~StoredMediaFile();
    StoredMediaFile(const StoredMediaFile&) = delete;
    StoredMediaFile& operator=(const StoredMediaFile&) = delete;
    StoredMediaFile(StoredMediaFile&&) = delete;
    StoredMediaFile& operator=(StoredMediaFile&&) = delete;

    const QUuid document;
    const OpenProjectFile open;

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
        m_Slots.push_back({.size = record.size,
                           .digest = record.digest,
                           .position = position,
                           .failure = MediaFailure::None,
                           .version = m_Version.directory.saveId});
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
        const auto& [size, digest, start, failure, version] = m_Slots.at(slot);
        if (!start)
        {
            Refusal refusal{.failure = failure};
            if (failure == MediaFailure::Damaged)
            {
                refusal.damage = m_Version.damage();
                refusal.damage->media = record;
            }
            return std::unexpected(std::move(refusal));
        }
        const auto offset = index * MEDIA_BLOCK_BYTES;
        const auto count = (std::min)(MEDIA_BLOCK_BYTES, record.size - offset);
        QByteArray bytes;
        bool isGood = false;
        // A bad cable or memory can give wrong bytes without an error. Only a block that is wrong twice is called damaged.
        for (int tries = 0; tries < 2 && !isGood; ++tries)
        {
            try
            {
                if (tries > 0)
                {
                    forgetCached(*m_Version.file, *start + offset, count);
                }
                bytes = readPart(*m_Version.file, *start + offset, count);
            }
            catch (const ContainerReadError&)
            {
                return std::unexpected(Refusal{.failure = MediaFailure::Unreadable});
            }
            isGood = matchesMediaBlock(record, index, bytes);
        }
        if (!isGood)
        {
            if (m_Version.hasChanged())
            {
                return std::unexpected(Refusal{.failure = MediaFailure::Changed});
            }
            auto damage = m_Version.damage();
            damage.media = record;
            damage.block = index;
            return std::unexpected(Refusal{.failure = MediaFailure::Damaged, .damage = std::move(damage), .stored = std::move(bytes)});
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

    /// Returns when the file is closed, and nobody reads from it any more. Does nothing if the reader has left this place.
    void pause(const QString& place)
    {
        const std::scoped_lock lock(m_Mutex);
        if (m_Version.place != place)
        {
            return;
        }
        m_Paused = m_Paused || m_Version.file;
        m_Version.file.reset();
    }

    /// There was no file after a pause, or one without this media, or the system could not read where it is. Damage is final.
    [[nodiscard]] bool isLost(std::size_t slot)
    {
        const std::scoped_lock lock(m_Mutex);
        const auto& wanted = m_Slots.at(slot);
        return !m_Paused && (!m_Version.file || (!wanted.position && wanted.failure != MediaFailure::Damaged));
    }

    /// Ends the pause of this place without a file. Does nothing if the reader has left the place.
    void giveUp(const QString& place)
    {
        {
            const std::scoped_lock lock(m_Mutex);
            if (m_Version.place != place)
            {
                return;
            }
            m_Paused = false;
        }
        m_Opened.notify_all();
    }

    /// Goes on in this version, and tells `OpenFiles` the new place in the same moment. So a pause finds each reader in
    /// exactly one place. The caller has an `OpeningProject` for the place of `next`.
    ///
    /// False, without any change, if the reader is not in `Change::from` any more or has got its file from somebody else, or
    /// if it has a file that is better for some of its media. A reader that another save has paused has one too: it gets it
    /// back at the end of that pause.
    bool use(FileVersion next, const std::vector<MediaRecord>& media, const Change& change);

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
    /// Only `StoredMediaFile::use` calls it, under the lock of the file. So nothing here may take that lock under this one.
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
            file->pause(place); // It can have moved away since then, and then its old file is closed already.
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

using Reason = detail::StoredMediaFile::Reason;

/// Opens the file in this place for media that somebody reads already. The caller has an `OpeningProject` for the place.
/// False if the reader stays as it was.
bool openAgain(detail::StoredMediaFile& file, const QString& place, const detail::StoredMediaFile::Change& change)
{
    try
    {
        FileVersion next{.file = {}, .path = place, .place = place, .look = FileLook(place), .directory = {}, .newContents = {}};
        auto opened = file.open(place);
        if (!opened)
        {
            return false;
        }
        next.file = std::move(*opened);
        const auto media = next.read(file.saveId(), nullptr);
        return file.use(std::move(next), media, change);
    }
    catch (const std::exception&)
    {
        return false;
    }
}

/// Tries again to open a file that was not there after a pause, that could not be read completely, or that was another one.
/// False if it must wait for another pause, and is cancelled.
bool openLost(detail::StoredMediaFile& file, std::size_t slot, const std::atomic_bool* cancelled)
{
    const auto place = file.place();
    try
    {
        const OpeningProject opening(place, cancelled);
        openAgain(file, place, {.reason = Reason::Lost, .lost = slot, .from = place});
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

bool detail::StoredMediaFile::use(FileVersion next, const std::vector<MediaRecord>& media, const Change& change)
{
    const auto found = mediaByContent(media);
    std::vector<MediaPlace> places;
    {
        const std::scoped_lock lock(m_Mutex);
        places.reserve(m_Slots.size());
        for (const auto& slot : m_Slots)
        {
            places.push_back(placeOf(next.directory, media, found, {slot.size, slot.digest}, slot.version == next.directory.saveId));
        }
    }
    if (std::ranges::contains(places, MediaFailure::Damaged, &MediaPlace::failure) && next.hasChanged())
    {
        return false; // It is being replaced or written. Nothing here says anything about damage.
    }
    {
        const std::scoped_lock lock(m_Mutex);
        if (change.from && m_Version.place != *change.from)
        {
            return false;
        }
        if (change.reason == Reason::Resumed ? !m_Paused : change.reason == Reason::Lost && m_Paused)
        {
            return false;
        }
        if (m_Version.file || (m_Paused && change.reason != Reason::Resumed))
        {
            const bool isWorse = !std::ranges::equal(
                m_Slots, places, [](const Slot& now, const MediaPlace& then) { return !now.position || then.position; });
            const bool isUseless =
                change.lost && (m_Slots.at(*change.lost).position ||
                                (!places.at(*change.lost).position && places.at(*change.lost).failure != MediaFailure::Damaged));
            if (isWorse || isUseless)
            {
                return false;
            }
        }
        for (std::size_t i = 0; i < m_Slots.size(); ++i)
        {
            m_Slots[i].position = places[i].position;
            m_Slots[i].failure = places[i].failure;
            m_Slots[i].version = places[i].position ? next.directory.saveId : m_Slots[i].version;
        }
        if (next.directory.saveId == m_Version.directory.saveId)
        {
            next.newContents = std::move(m_Version.newContents); // Nothing new, but maybe still unknown to the session.
        }
        std::swap(m_Version, next);
        next.file.reset(); // Before a pause of the old place can think that nobody has it open.
        OpenFiles::instance().moved(this, m_Version.place);
        m_Paused = false;
    }
    m_Opened.notify_all();
    return true;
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
        if (file->isPaused() && !openAgain(*file, m_Place, {.reason = Reason::Resumed, .lost = {}, .from = m_Place}))
        {
            file->giveUp(m_Place);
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
            if (!file->isIn(place, saveId))
            {
                const bool isOwn = std::ranges::contains(documents, file->document);
                openAgain(*file, place, {.reason = Reason::Saved, .lost = {}, .from = isOwn ? std::nullopt : std::optional(place)});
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
    if (m_File && (m_Failure == MediaFailure::Paused || m_Failure == MediaFailure::Unreadable || m_Failure == MediaFailure::Changed))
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
    const auto from = pos();
    const auto count = (std::min)(maximum, m_Record.size - from);
    qint64 done = 0;
    while (done < count)
    {
        const auto at = from + done;
        const auto found = block(at / MEDIA_BLOCK_BYTES, DamagedBlocks::Refuse);
        if (!found)
        {
            return -1; // Not even the bytes before it are returned, so nobody can take the failure for an end.
        }
        const auto offset = at % MEDIA_BLOCK_BYTES;
        const auto part = (std::min)(count - done, found->bytes.size() - offset);
        std::memcpy(data + done, found->bytes.constData() + offset, static_cast<std::size_t>(part));
        done += part;
    }
    return done;
}

std::optional<StoredMedia::Block> StoredMedia::block(qint64 index, DamagedBlocks damaged)
{
    if (m_Failure != MediaFailure::None)
    {
        return std::nullopt;
    }
    if (m_File->isLost(m_Slot) && !openLost(*m_File, m_Slot, m_Cancelled))
    {
        m_Failure = MediaFailure::Paused;
        return std::nullopt;
    }
    auto found = m_File->block(m_Record, m_Slot, index, m_Cancelled);
    if (found)
    {
        return Block{.bytes = *std::move(found)};
    }
    auto& refusal = found.error();
    if (refusal.damage && !*m_Damage)
    {
        *m_Damage = std::move(refusal.damage);
        (*m_Damage)->name = m_Name;
    }
    if (damaged == DamagedBlocks::Give && !refusal.stored.isEmpty())
    {
        return Block{.bytes = std::move(refusal.stored), .damaged = true};
    }
    m_Failure = refusal.failure;
    return std::nullopt;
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
                            const QUuid& document,
                            const detail::OpenProjectFile& open)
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
    const auto file = std::make_shared<detail::StoredMediaFile>(std::move(version), document, open);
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
        const auto place = placeOf(opened.directory, records, found, {record.size, record.digest}, sameVersion);
        if (place.record && place.position)
        {
            const auto& own = records.at(static_cast<std::size_t>(*place.record));
            result.media.push_back(std::make_unique<StoredMedia>(file, own, file->addSlot(own, *place.position), wanted.name));
        }
        else if (place.failure == MediaFailure::Changed)
        {
            return changed();
        }
        else if (place.failure == MediaFailure::Unreadable)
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
            .newContents = {}};
}

} // namespace

OpenedStoredMedia detail::openStoredMedia(std::unique_ptr<QFile> file,
                                          const QString& path,
                                          const QUuid& saveId,
                                          std::span<const ExpectedMedia> expected,
                                          const std::atomic_bool* cancelled,
                                          const QUuid& document,
                                          const OpenProjectFile& open)
{
    auto version = versionAt(path);
    version.file = std::move(file);
    return openMedia(std::move(version), saveId, expected, cancelled, document, open);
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
    return openMedia(std::move(version), saveId, expected, cancelled, document, detail::openProjectFile);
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
