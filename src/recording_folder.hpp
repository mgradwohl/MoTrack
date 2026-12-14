#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QLockFile>
#include <QString>

#include <array>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <vector>

namespace motrack
{

// Opens and locks the folders in which recordings wait until they are saved (docs/camera-capture.md, "Keeping recordings").
// Nothing here deletes a recording.

enum class FolderProblem : std::uint8_t
{
    Missing, ///< The system clearly says that it does not exist.
    Exists,
    Unsafe,  ///< A link, no folder, or somebody else owns it or can write to it. It must not be used or changed.
    Busy,    ///< Another MoTrack has it.
    Damaged, ///< Its lock file was cut short. Nobody can say whether another MoTrack has it.
    Failed   ///< Every other error, also an unknown one.
};

/// An open folder. While it is open on Windows, nobody can move or replace it. Elsewhere, `stillNamed` finds out.
class OpenFolder
{
  public:
    /// The links in this path are followed once, here. Below it, a link is `Unsafe`.
    [[nodiscard]] static std::expected<OpenFolder, FolderProblem> base(const QString& path);
    OpenFolder(OpenFolder&& other) noexcept;
    OpenFolder& operator=(OpenFolder&& other) noexcept;
    OpenFolder(const OpenFolder&) = delete;
    OpenFolder& operator=(const OpenFolder&) = delete;
    ~OpenFolder();

    [[nodiscard]] std::expected<OpenFolder, FolderProblem> child(const QString& name) const;
    /// Makes a folder that only this user can use. On Windows, it has the rights of this one.
    [[nodiscard]] std::expected<OpenFolder, FolderProblem> makeChild(const QString& name) const;
    /// Whether it belongs to this user, and nobody else can write to it. On Windows, those who can write to `base` may do so
    /// too, as in every other folder there. False if this cannot be checked.
    [[nodiscard]] bool isPrivate(const OpenFolder& base) const;
    /// Whether its path still leads to this folder. False if this cannot be checked.
    [[nodiscard]] bool stillNamed() const;
    [[nodiscard]] const QString& path() const noexcept
    {
        return m_Path;
    }

    enum class Lock : std::uint8_t
    {
        Taken,
        Busy,
        NotSupported, ///< The system clearly says that this drive cannot do it.
        Failed
    };
    /// Until it is closed. Always `Taken` on Windows, where a lock file cannot be deleted while it is held.
    [[nodiscard]] Lock lock();
    /// Deletes it if it is empty and its path still leads to it. It must not be used after that.
    [[nodiscard]] bool removeEmpty();

  private:
    using Identity = std::array<std::uint64_t, 3>;
    OpenFolder(std::intptr_t handle, QString path) noexcept;
    /// Never follows a link in the last part. With a parent, the name is looked up in that open folder where the system can.
    [[nodiscard]] static std::expected<OpenFolder, FolderProblem> open(const OpenFolder* parent, const QString& name, const QString& path);
    /// All zero if the system does not say it.
    [[nodiscard]] Identity identity() const;
    void close() noexcept;

    std::intptr_t m_Handle = -1;
    QString m_Path;
};

enum class RecordingPlace : std::uint8_t
{
    Own,      ///< `MoTrack/recordings` in the user's data folder.
    Temporary ///< The system can clear it at any time. The window says so before a recording starts.
};

/// A checked folder that contains the folders of recordings.
struct RecordingRoot
{
    OpenFolder folder;
    RecordingPlace place = RecordingPlace::Own;
};

/// Makes `MoTrack/recordings` in `dataFolder` if it is missing. It never changes a folder that fails the check.
[[nodiscard]] std::expected<RecordingRoot, FolderProblem> ownRecordingRoot(const QString& dataFolder);
/// Uses a valid `motrack-recordings-*` in `temporaryFolder` again, or makes one.
[[nodiscard]] std::expected<RecordingRoot, FolderProblem> temporaryRecordingRoot(const QString& temporaryFolder);

[[nodiscard]] qint64 freeSpaceOf(const QString& folder);

/// Where the folders for recordings are. Tests use their own.
struct RecordingBases
{
    QString data;
    QString temporary;
    /// The free space of the drive with this folder, or -1 if nobody can say it. It can wait for the drive.
    std::function<qint64(const QString&)> freeSpace = freeSpaceOf;
};
/// The user's data folder, which is made if it is missing, and the system's temporary folder.
[[nodiscard]] RecordingBases standardRecordingBases();
/// The own folder, and only if that cannot be used, the temporary one.
[[nodiscard]] std::expected<RecordingRoot, FolderProblem> recordingRoot(const RecordingBases& bases);

/// Whether a folder can be made there. It tries it, and deletes the folder again.
[[nodiscard]] bool canMakeFolders(const RecordingRoot& root);

/// Every place that exists and passes the check, also if it is not used for new recordings now.
[[nodiscard]] std::vector<RecordingRoot> existingRecordingRoots(const RecordingBases& bases);

/// The folder of one recording with its two locks: the folder itself, and the lock file next to it. Nothing in the folder may
/// be changed without this.
class LockedRecording
{
  public:
    /// A new, empty folder.
    [[nodiscard]] static std::expected<LockedRecording, FolderProblem> create(const RecordingRoot& root);
    /// One that another run of MoTrack left behind. It changes nothing except for the lock file.
    ///
    /// A power cut can leave a lock file that was cut short, and it would hide the recording forever. It is replaced if nothing was
    /// changed for a day before `now`, and nobody has it open. Otherwise, the answer is `Damaged`.
    [[nodiscard]] static std::expected<LockedRecording, FolderProblem>
    leftover(const RecordingRoot& root, const QString& name, const QDateTime& now = QDateTime::currentDateTimeUtc());
    /// Whether a running MoTrack has this recording. It writes nothing, so it also works on a full drive. False if nobody can say it.
    [[nodiscard]] static bool isInUse(const RecordingRoot& root, const QString& name);
    LockedRecording(LockedRecording&& other) noexcept = default;
    LockedRecording& operator=(LockedRecording&& other) = delete;
    LockedRecording(const LockedRecording&) = delete;
    LockedRecording& operator=(const LockedRecording&) = delete;
    ~LockedRecording() = default;

    [[nodiscard]] const OpenFolder& folder() const noexcept
    {
        return m_Folder;
    }
    /// False if the drive cannot lock folders. Then a deleted lock file can let another program in, so nothing may be deleted
    /// without a question.
    [[nodiscard]] bool isFolderLocked() const noexcept
    {
        return m_FolderLocked;
    }
    /// False for a leftover without a lock file. Its owner may be about to make one.
    [[nodiscard]] bool hadLockFile() const noexcept
    {
        return m_HadLockFile;
    }
    /// Whether its lock file was damaged, so that nobody can say who had it. Then nothing is deleted without a question.
    [[nodiscard]] bool wasRepaired() const noexcept
    {
        return m_WasRepaired;
    }
    /// Whether both locks and the folder are still this one's. To be asked before each change.
    [[nodiscard]] bool stillOurs() const;
    /// Deletes the folder if it is empty, and keeps the lock file until this is destroyed. False if the folder is still there.
    [[nodiscard]] bool removeEmptyFolder();

  private:
    LockedRecording(OpenFolder folder, std::unique_ptr<QLockFile> lockFile, QByteArray lockText, bool folderLocked, bool hadLockFile);
    [[nodiscard]] static std::expected<LockedRecording, FolderProblem> lock(OpenFolder folder, bool isNew, const QDateTime& now);

    // Destroyed in reverse order: the lock file is released first. Otherwise, Qt could delete another program's new one.
    OpenFolder m_Folder;
    std::unique_ptr<QLockFile> m_LockFile;
    QByteArray m_LockText;
    bool m_FolderLocked = false;
    bool m_HadLockFile = false;
    bool m_WasRepaired = false;
};

/// Whether nothing in the folder was changed for a day. False if nobody can say it.
[[nodiscard]] bool isUnchangedForADay(const QString& folder, const QDateTime& now);

/// `motrack-recording-` and 12 random digits. Only such a name counts as the folder of a recording.
[[nodiscard]] bool isRecordingFolderName(const QString& name);

} // namespace motrack
