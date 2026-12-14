#pragma once

#include "media_failure.hpp"
#include "native_contents.hpp"
#include "native_envelope.hpp"

#include <QByteArray>
#include <QHash>
#include <QIODevice>
#include <QString>
#include <QUuid>

#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

class QFile;

namespace motrack
{

// Media inside a version-8 project file (docs/native-format.md, "Reading media"). A reader gets either the QFile of a
// whole media file or a StoredMedia.
//
// **A save replaces the project file, and the readers go on in the new one** ("The readers during a save"). They need not
// be opened again, and their owners do nothing. `writeNativeSet` does it on the save worker, with `StoredMediaPause` and
// `switchStoredMedia`. All open stored media of this process is known here for that.

namespace detail
{
struct StoredMediaFile;
}

/// How many checked blocks one open file keeps, for all of its media together.
inline constexpr std::size_t MAX_KEPT_MEDIA_BLOCKS = 4;

/// Damage that was found while media was opened or read. `WorkspaceSets::mediaDamaged` needs it to protect the file.
struct StoredMediaDamage
{
    QString projectFile; ///< Where the file is (`detail::filePlace`).
    QUuid saveId;        ///< Of the version that is damaged.
    /// If this is another version than the reader expected: what it holds.
    std::optional<NativeContents> newContents = {};
    /// The damaged media, and the name that the document gives it. Nothing and empty if the file itself is damaged.
    std::optional<MediaRecord> media = {};
    QString name = {};
    /// The damaged block of the media, from 0. Nothing if the damage was found without reading a block.
    std::optional<qint64> block = {};
};

enum class DamagedBlocks : std::uint8_t
{
    Refuse,
    Give
};

/// One media file inside a project file, as a device of its own. Its position 0 is the first byte of the media, and it
/// ends with the media. No other byte of the project file can be read.
///
/// Each block is checked before any of its bytes are returned. **The first failure is final:** every later read fails
/// too, so it never looks like the end of the media. As in a file, a seek behind the end is allowed, and finds only the
/// end.
///
/// The media from one `openStoredMedia` share one open file, so use them all in one thread at a time. Another thread can
/// switch them to a new version of the file at any time, also in the middle of a movie. Each block is checked against
/// the record, so the bytes are the same.
class StoredMedia final : public QIODevice
{
  public:
    /// Use `openStoredMedia`. `slot` is the number of the media in this open file.
    StoredMedia(std::shared_ptr<detail::StoredMediaFile> file, MediaRecord record, std::size_t slot, QString name);
    /// Media that cannot be read at all, with the reason.
    StoredMedia(qint64 size, QString name, MediaFailure failure, std::optional<StoredMediaDamage> damage = {});

    /// The length of the media.
    [[nodiscard]] qint64 size() const override;
    /// The original file name. It is a hint for the format, and is never a path.
    [[nodiscard]] const QString& name() const noexcept;
    /// Its record in the project file. Without digest and blocks if the media could not be read from the start.
    [[nodiscard]] const MediaRecord& record() const noexcept;
    /// Why reading failed. Check it after a decoder has finished, because a decoder can hide a failed read.
    [[nodiscard]] MediaFailure failure() const noexcept;
    /// The damage, if that is the failure. It outlives this object, so take it before a decoder gets the media.
    [[nodiscard]] std::shared_ptr<const std::optional<StoredMediaDamage>> damage() const noexcept;

    /// While a save has closed the file, a read waits until it is open again. With this flag, it only waits as long as the
    /// flag is not set, and then fails with `Paused`. The caller keeps the flag alive until it sets another one or null.
    void setCancelled(const std::atomic_bool* cancelled) noexcept;
    /// Lets the next read try again after `Paused`, `Unreadable` or `Changed`. If there was no file after a pause, or another
    /// project was there, that read opens the file again. Damaged and missing media keep their failure.
    void retry() noexcept;
    struct Block
    {
        QByteArray bytes;
        bool damaged = false; ///< Never with `DamagedBlocks::Refuse`.
    };
    /// A whole block. `Give` is only for a copy that the user has agreed to: then a block that does not match its checksum is no
    /// failure, and has the bytes that are in its place in the project file. `damage` tells the first such block. Nothing for every
    /// other failure, and also if the record of the media or the place where it begins is damaged: then nobody knows which bytes
    /// are its own.
    [[nodiscard]] std::optional<Block> block(qint64 index, DamagedBlocks damaged);
    /// Whether it is read from this version of this project file now.
    [[nodiscard]] bool isIn(const QString& projectFile, const QUuid& saveId) const;

  protected:
    qint64 readData(char* data, qint64 maximum) override;
    qint64 writeData(const char* data, qint64 size) override;

  private:
    std::shared_ptr<detail::StoredMediaFile> m_File;
    MediaRecord m_Record;
    std::size_t m_Slot = 0;
    QString m_Name;
    MediaFailure m_Failure = MediaFailure::None;
    std::shared_ptr<std::optional<StoredMediaDamage>> m_Damage;
    const std::atomic_bool* m_Cancelled = nullptr;
};

/// The media that a reader wants.
struct ExpectedMedia
{
    /// The whole record from the project's envelope, so that its `damage` comes with it. Media with a damaged record is
    /// never looked up: its digest can be wrong, and can then be the one of other media. Do not ask for media that is
    /// `missing`.
    MediaRecord record;
    /// From the document's reference.
    QString name;
};

enum class StoredMediaState : std::uint8_t
{
    SameVersion, ///< The file has the expected save ID and all of the media.
    NewVersion,  ///< Another save ID, but all of the media is in the new version too.
    Changed,     ///< The file has other media now, changed while it was opened, or is another kind of file. There are no
                 ///< sources, and nothing should continue by itself.
    Damaged,     ///< The whole file, and then there are no sources, or some of the media.
    InUse,       ///< Another program has the file open in a way that does not allow reading it safely. Only on Windows.
    Unreadable   ///< The system could not open or read the file, and then there are no sources, or some of the media. It
                 ///< does not show damage, and another try can succeed.
};

struct OpenedStoredMedia
{
    StoredMediaState state = StoredMediaState::Unreadable;
    /// The save ID that the file has now, or nil if it could not be read or the file is no version-8 project. `Damaged`
    /// and `Unreadable` do not say whether it is another version, but this does.
    QUuid saveId;
    /// Only if the file is another version than the expected one: what `protectNativeFile` needs if its media is damaged.
    /// For the same version, use the contents from the opening of the project.
    std::optional<NativeContents> newContents;
    /// The first damage that was found, also if it is the whole file. Nothing if the damaged record was expected, because that
    /// was known when the project was opened.
    std::optional<StoredMediaDamage> damage;
    /// Why the project file was refused, in the words of its reader. Empty for other states.
    std::string refusal;
    /// Empty, or one for each expected media file, in order. One that is damaged or unreadable has that failure from the
    /// start, so the others can still be used. If there are both, the state is `Damaged`.
    std::vector<std::unique_ptr<StoredMedia>> media;
};

/// Where the media of one experiment is, if it is inside a project file. It never changes: after a save, the experiment
/// gets another one (`WorkspaceSession::storedMedia`). Open readers are already in the new file then.
struct StoredDocumentMedia
{
    struct Reference
    {
        int index = 0; ///< In the list of media of that file. Two references with the same one share their media.
        ExpectedMedia media;
    };
    QString projectFile; ///< The file itself, without links (`detail::filePlace`).
    QUuid saveId;
    std::vector<Reference> references; ///< One for each of the document's references, in order.

    /// A place for `WorkspaceDocument::mediaLocations` where no file can be. Without it, a file that has the same name and
    /// is beside the project would be taken for the stored media.
    [[nodiscard]] QHash<QString, QString> locations() const;
};

/// Opens the project file once, and checks through this handle its directory, its envelope, the save ID and the media
/// records. The positions come only from this handle. It does not read the media. A wrong checksum of the envelope does
/// not matter here, because the media has its own. Throws ProjectError only when cancelled.
///
/// Run it on a worker. It waits while a save keeps the file closed. `document` is the one that the media is for: if a save
/// moves that document to another file, its readers move too.
[[nodiscard]] OpenedStoredMedia openStoredMedia(const QString& path,
                                                const QUuid& saveId,
                                                std::span<const ExpectedMedia> expected,
                                                const std::atomic_bool* cancelled = nullptr,
                                                const QUuid& document = {});
/// The same for all media of a document, one for each reference. Media that was left out has the failure `Missing`.
[[nodiscard]] OpenedStoredMedia
openStoredMedia(const StoredDocumentMedia& stored, const QUuid& document, const std::atomic_bool* cancelled = nullptr);

/// Closes a project file in every open `StoredMedia` of this process, so that it can be replaced. This is needed where the
/// system does not replace an open file (Windows without its POSIX rename). It waits for reads that are running, which is
/// one block for each reader, and for `openStoredMedia` of this file.
///
/// At the end, it opens the file that is in this place then: the new one after a save, and the old one if the save failed.
/// Readers that waited go on at the same byte. If the file cannot be opened or does not have their media any more, they
/// fail. Their owners can open the media again, or use `StoredMedia::retry` if it was not readable. Use it on the save worker, and **not
/// with a `ReplacementPermit`.** It must end after the writer has closed the new file, which no reader can open before that on Windows.
class [[nodiscard]] StoredMediaPause
{
  public:
    explicit StoredMediaPause(const QString& projectFile);
    ~StoredMediaPause();
    StoredMediaPause(const StoredMediaPause&) = delete;
    StoredMediaPause& operator=(const StoredMediaPause&) = delete;
    StoredMediaPause(StoredMediaPause&&) = delete;
    StoredMediaPause& operator=(StoredMediaPause&&) = delete;

  private:
    QString m_Place;
};

/// Lets open media go on in the file that a save has just written, and closes the old one: the readers of the replaced file,
/// and those of `documents`, which belong to the new file now, wherever they read before. They are not stopped meanwhile. A
/// reader whose media is not in the new file, or for which that cannot be opened, stays where it is, with the right bytes.
/// Run it on the save worker, and after the `StoredMediaPause`.
void switchStoredMedia(const QString& projectFile, const QUuid& saveId, std::span<const QUuid> documents) noexcept;

namespace detail
{
/// Opens a project file for reading, without a buffer. On Windows, others can then read, move, replace and delete the
/// file, but not write to it, which QFile cannot ask for. There is no second try with more sharing. Elsewhere, nothing can
/// prevent that others write. The error is `InUse` or `Unreadable`.
[[nodiscard]] std::expected<std::unique_ptr<QFile>, StoredMediaState> openProjectFile(const QString& path);

using OpenProjectFile = std::function<std::expected<std::unique_ptr<QFile>, StoredMediaState>(const QString& path)>;

/// `openStoredMedia` for a file that is already open, for example one whose reads fail in a test. `path` leads to it. It
/// never waits, so a writer can use it for its own file during a `StoredMediaPause`. `open` opens the file again later.
[[nodiscard]] OpenedStoredMedia openStoredMedia(std::unique_ptr<QFile> file,
                                                const QString& path,
                                                const QUuid& saveId,
                                                std::span<const ExpectedMedia> expected,
                                                const std::atomic_bool* cancelled = nullptr,
                                                const QUuid& document = {},
                                                const OpenProjectFile& open = openProjectFile);

/// For tests: how many reads and openings wait for the end of a pause now.
[[nodiscard]] int waitingForStoredMedia() noexcept;
} // namespace detail

} // namespace motrack
