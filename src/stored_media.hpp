#pragma once

#include "media_failure.hpp"
#include "native_contents.hpp"
#include "native_envelope.hpp"

#include <QByteArray>
#include <QIODevice>
#include <QString>
#include <QUuid>

#include <atomic>
#include <cstdint>
#include <expected>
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

namespace detail
{
struct StoredMediaFile;
}

/// How many checked blocks one open file keeps, for all of its media together.
inline constexpr std::size_t MAX_KEPT_MEDIA_BLOCKS = 4;

/// One media file inside a project file, as a device of its own. Its position 0 is the first byte of the media, and it
/// ends with the media. No other byte of the project file can be read.
///
/// Each block is checked before any of its bytes are returned. **The first failure is final:** every later read fails
/// too, so it never looks like the end of the media. As in a file, a seek behind the end is allowed, and finds only the
/// end.
///
/// The media from one `openStoredMedia` share one open file, so use them all in one thread at a time.
class StoredMedia final : public QIODevice
{
  public:
    /// Use `openStoredMedia`. `position` is where the media starts in this open file.
    StoredMedia(std::shared_ptr<detail::StoredMediaFile> file, MediaRecord record, qint64 position, QString name);
    /// Media that cannot be read at all, with the reason.
    StoredMedia(qint64 size, QString name, MediaFailure failure);

    /// The length of the media.
    [[nodiscard]] qint64 size() const override;
    /// The original file name. It is a hint for the format, and is never a path.
    [[nodiscard]] const QString& name() const noexcept;
    /// Its record in the project file. Without digest and blocks if the media could not be read from the start.
    [[nodiscard]] const MediaRecord& record() const noexcept;
    /// Why reading failed. Check it after a decoder has finished, because a decoder can hide a failed read.
    [[nodiscard]] MediaFailure failure() const noexcept;

  protected:
    qint64 readData(char* data, qint64 maximum) override;
    qint64 writeData(const char* data, qint64 size) override;

  private:
    std::shared_ptr<detail::StoredMediaFile> m_File;
    MediaRecord m_Record;
    qint64 m_Position = 0;
    QString m_Name;
    MediaFailure m_Failure = MediaFailure::None;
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
    /// Why the project file was refused, in the words of its reader. Empty for other states.
    std::string refusal;
    /// Empty, or one for each expected media file, in order. One that is damaged or unreadable has that failure from the
    /// start, so the others can still be used. If there are both, the state is `Damaged`.
    std::vector<std::unique_ptr<StoredMedia>> media;
};

/// Opens the project file once, and checks through this handle its directory, its envelope, the save ID and the media
/// records. The positions come only from this handle. It does not read the media. A wrong checksum of the envelope does
/// not matter here, because the media has its own. Throws ProjectError only when cancelled.
[[nodiscard]] OpenedStoredMedia openStoredMedia(const QString& path,
                                                const QUuid& saveId,
                                                std::span<const ExpectedMedia> expected,
                                                const std::atomic_bool* cancelled = nullptr);

namespace detail
{
/// Opens a project file for reading, without a buffer. On Windows, others can then read, move, replace and delete the
/// file, but not write to it, which QFile cannot ask for. There is no second try with more sharing. Elsewhere, nothing can
/// prevent that others write. The error is `InUse` or `Unreadable`.
[[nodiscard]] std::expected<std::unique_ptr<QFile>, StoredMediaState> openProjectFile(const QString& path);

/// `openStoredMedia` for a file that is already open, for example one whose reads fail in a test. `path` leads to it.
[[nodiscard]] OpenedStoredMedia openStoredMedia(std::unique_ptr<QFile> file,
                                                const QString& path,
                                                const QUuid& saveId,
                                                std::span<const ExpectedMedia> expected,
                                                const std::atomic_bool* cancelled = nullptr);
} // namespace detail

} // namespace motrack
