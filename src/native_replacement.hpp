#pragma once

#include "native_file_writer.hpp"
#include "native_leftovers.hpp"
#include "protected_originals.hpp"
#include "save_targets.hpp"
#include "session_files.hpp"
#include "stored_media.hpp"

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <vector>

class QFile;

namespace motrack
{

// Saves a version-8 file: writes it next to its target and then replaces the target (docs/native-format.md, "Saving",
// steps 1 to 8). No command uses it yet.

enum class NativeSaveOutcome : std::uint8_t
{
    Saved, ///< The new file is in place. Also if the drive has no way to confirm it (`SaveConfirmation`).
    /// Only for a copy of media: as `Saved`, but **it is not all of the media, or not its right bytes** (`loss`). Say so.
    SavedWithLoss,
    /// The new file is in place, but the drive reported an error when it was asked to confirm that. The project stays marked
    /// as changed.
    SavedNotConfirmed,
    /// The replacement worked, but afterwards the target or the temporary name is not as it must be. Another program may have
    /// changed a file. Nothing was deleted.
    SavedNotAsExpected,
    /// A rename reported an error, but the temporary name is gone and the target could not be recognised. **Nobody can say
    /// whether the old file was replaced** (`problem`). The project stays marked as changed. The session knows both files
    /// then, so the next save asks only about another one.
    Unclear,
    Conflict,  ///< The target is not what the session knows (`conflict`). Nothing was replaced.
    Cancelled, ///< Nothing was replaced.
    Refused,   ///< For the reason in `refusal`. Nothing was replaced.
    Failed     ///< Nothing was replaced (`problem`).
};

enum class SaveConfirmation : std::uint8_t
{
    Confirmed,
    NotSupported, ///< The system or the drive cannot do it. This counts as saved.
    /// The user may save in the folder, but not open it, so nobody could ask the drive. This is no error of the drive, and
    /// counts as saved.
    NotPossible,
    Failed
};

enum class NativeSaveRefusal : std::uint8_t
{
    InvalidTarget,   ///< Its folder does not exist, or its name is not possible.
    Busy,            ///< Another save to this target is running, or the record of leftovers is in use, also after a wait of half a second.
    PendingRecovery, ///< An interrupted paired save must be finished first.
    Protected,       ///< It is, or could be, the original of a damaged project that is open (`check`).
    ReadOnly,
    InUse,       ///< Another program has it open for writing. Only on Windows.
    Unopenable,  ///< It exists, but cannot be opened, or is no file.
    SessionFile, ///< A project of this session was, or could have been, opened from it, or saves to it (`mayReplace`).
    Leftovers,   ///< The record of leftovers cannot be read, or is full (`leftoverRecord`). It is never replaced then.
    Exists,      ///< Only for a folder of pictures: there is a file, or a folder that is not empty.
    Project      ///< The project itself cannot be written like this (`NativeWriteFailure::Refused`).
};

enum class NativeSaveStep : std::uint8_t
{
    Target,  ///< Its lock, and the first look at it.
    Drive,   ///< Finding out what the drive can do, with small files.
    Record,  ///< Recording the temporary file, so that it can be found after a crash.
    Create,  ///< Creating the temporary file.
    Write,   ///< Writing and checking its content.
    Sync,    ///< Writing it to the drive.
    Compare, ///< The last look at the target.
    Replace,
    Check, ///< The check after the replacement.
    Confirm
};

/// The first error of a save, from when it happened.
struct NativeSaveProblem
{
    NativeSaveStep step = NativeSaveStep::Target;
    std::string message;
    QString cause; ///< What the system said. Empty if it said nothing.
    int error = 0; ///< errno, or GetLastError. 0 if there is none.
    /// Only for `Write`, with the index in `NativeSave::media`.
    std::optional<NativeWriteFailure> writing = {};
    std::optional<int> media = {};
};

/// What a copy of damaged media (media_export.hpp) does not have, or would not have.
struct MediaLoss
{
    enum class Kind : std::uint8_t
    {
        MissingPictures, ///< Every picture of the copy is right, but some are not there. The others keep their names.
        /// A single file with the bytes as the project file has them now. Some of them are wrong, so it may not play, or may show
        /// wrong pictures. But a program for repairs can perhaps get something out of it.
        WrongBytes
    };
    struct Picture
    {
        int reference = 0; ///< The first one that shows it.
        QString name;
        MediaFailure reason = MediaFailure::Damaged; ///< Or `Unreadable`, or `Missing`.
        QByteArray digest;                           ///< Which picture it is (MediaRecord::digest). Empty if its record is damaged.
        /// Only without a digest: the document and the version of the project file, where `reference` says which one it is.
        QUuid document = {};
        QUuid saveId = {};
    };
    Kind kind = Kind::MissingPictures;
    std::vector<Picture> missing = {};
    int copied = 0;                         ///< How many pictures the copy has.
    std::vector<qint64> damagedBlocks = {}; ///< For `WrongBytes`: all of them, from 0.
    QByteArray digest = {};                 ///< For `WrongBytes`: which video it is (MediaRecord::digest).

    /// The system could not read a picture. That is no damage, so **offer another try first.**
    [[nodiscard]] bool mayBeTemporary() const
    {
        return std::ranges::contains(missing, MediaFailure::Unreadable, &Picture::reason);
    }
};

struct NativeSaveReport
{
    NativeSaveOutcome outcome = NativeSaveOutcome::Failed;
    bool inPlace = false;                  ///< The replacement worked.
    QString path;                          ///< The file that was, or would have been, replaced. Links are followed.
    std::optional<CheckedNativeFile> file; ///< What was saved. Only then, and only for a project.
    SaveConfirmation confirmation = SaveConfirmation::NotSupported;
    std::uint64_t observation = 0; ///< As in `NativeSaveResult`, if the replacement worked.
    std::optional<TargetConflict> conflict;
    std::optional<NativeSaveRefusal> refusal;
    /// For `Leftovers`: why `leftoverRecord` is in the way. The student can move that file to another folder.
    std::optional<LeftoverRecordProblem> recordProblem;
    std::optional<DestinationCheck> check; ///< Why the target is protected.
    std::optional<FileUser> user;          ///< Only for `SessionFile` from `writeNativeSet`: the other project that uses the target.
    /// Empty for a conflict, a cancelled save and a good one. With `SavedNotConfirmed` and `SavedNotAsExpected`, it says what
    /// went wrong after the replacement.
    std::optional<NativeSaveProblem> problem;

    /// The temporary file, if it is still there. It can be several GB.
    QString temporaryFile;
    /// It is a whole project with everything that was to be saved. Otherwise it is of no use, or `temporaryUnchecked`.
    bool temporaryComplete = false;
    /// The file could be there, but could not be checked: it could not be read, or its content is another one now. It can
    /// still be the only copy of the changes.
    bool temporaryUnchecked = false;
    /// Only from `exportMedia` and `exportPictures`, if damage stopped them: what can be copied nevertheless. Show it, and pass it as
    /// `MediaExportOptions::agreed` if the student wants that. Nothing if there is no such copy.
    std::optional<MediaLoss> possible;
    /// The copy is in its place, or could be, and this is what it does not have. The outcome is never `Saved` then.
    std::optional<MediaLoss> loss;
    /// Only from `exportPictures` into a folder that was there, if it failed: files in that folder that this copy may have put
    /// there. Some can be the student's own by now, so MoTrack left them. Never offer to delete them.
    QStringList uncertainFiles;
    /// Only from `writeNativeSet`, after a save that left out unreadable sources: protects the file that still has them.
    std::shared_ptr<const ProtectedOriginal> original;
    /// Only from `writeNativeSet` and `writeNativeSetCopy`, if damaged stored media stopped the save: for
    /// `WorkspaceSets::mediaDamaged`.
    std::optional<StoredMediaDamage> damage;
    /// The record of leftovers next to the target, if there is one after the save (`findLeftovers`). It can also be about
    /// earlier saves.
    QString leftoverRecord;
    /// An empty file was left in the target's place, because nobody can say that it is still the one of this save.
    bool emptyFileLeft = false;

    [[nodiscard]] bool replaced() const noexcept
    {
        return inPlace;
    }
};

struct NativeSaveOptions
{
    /// `readMediaBack` is also turned on here if the save could replace the only file with its stored media.
    NativeWriteOptions writing;
    /// What the target may be. As for today's saves, with one difference: **an existing file that the session does not know
    /// is only replaced with `nameChosen` or with consent,** and only if it stays the same during the save.
    SaveExpectation expectation;
    /// Closes all of this process that has the target open, and returns when it is closed, or throws. It is called at most
    /// once, on this thread, and only if the replacement needs it (on Windows). No permit is held meanwhile, so it
    /// can wait for a reader that is protecting a file. `save` is not used any more then.
    std::function<void()> closeReaders;
    /// Called once the new file is in its place and the writer has closed it, so readers can open it again. The rest, which
    /// can read all media, does not need them closed. It is not called if nothing was replaced, or if that is unclear: then the
    /// readers can open the file when the save returns.
    std::function<void()> readersMayOpen = {};
    /// Asked before each last look at the target, with the file that would be replaced: `save.destination` can be a link that
    /// leads elsewhere by now. Without an answer, nothing is replaced. The lock is taken before the permit, as by all writers,
    /// and kept until the target was replaced and checked, or until another try.
    std::function<std::optional<std::shared_lock<std::shared_mutex>>(const QString& target)> mayReplace;
    /// Whether the session surely still has the unsaved changes. Asked after a save that replaced nothing, also a cancelled
    /// one, before a complete temporary file is deleted. Without it, or with "no", the file stays.
    std::function<bool()> sessionHasChanges;
};

/// Writes the project next to `save.destination`, checks it, and then replaces that file with it. Run it on the save
/// worker. **At every moment, the old file or the new one is complete.** It never asks anything: to repeat the save after a
/// conflict, pass the conflict as consent.
///
/// `cancelled` counts until the new file is complete, checked and on the drive. The replacement is not cancelled. Only if it
/// needs another try and the new file is closed by then, the file must be compared again, and that can be cancelled.
///
/// It only throws what `checkLocal` or `progress` threw, if that is no ProjectError of the writer, and errors such as too
/// little memory. Nothing was replaced then.
///
/// **What stays open.** Between the last look at the target and its replacement, another program can still change it, and
/// nothing can prevent that. If the process is killed, Linux and macOS keep the temporary file, and Windows does if the
/// drive cannot delete it on close or if that was just turned off. `findLeftovers` finds it.
[[nodiscard]] NativeSaveReport
saveNativeFile(NativeSave save, const NativeSaveOptions& options = {}, const std::atomic_bool* cancelled = nullptr);

namespace detail
{
class ReplacementCalls;

/// What a new file will hold. `replaceFile` does everything else, and is the only code that replaces a file for a student.
class ReplacementContent
{
  public:
    struct Writing
    {
        QString path;                   ///< The file that will be replaced.
        QUuid id;                       ///< The one in the record of leftovers. A project gets it as its save ID.
        bool replacesKnownFile = false; ///< There is a file, or the session had one there.
    };

    ReplacementContent() = default;
    virtual ~ReplacementContent() = default;
    ReplacementContent(const ReplacementContent&) = delete;
    ReplacementContent& operator=(const ReplacementContent&) = delete;
    ReplacementContent(ReplacementContent&&) = delete;
    ReplacementContent& operator=(ReplacementContent&&) = delete;

    [[nodiscard]] virtual std::string what() const = 0; ///< For messages, as "project file".
    [[nodiscard]] virtual bool canBeCalled(const QString& path) const = 0;
    /// Writes everything into an empty file and checks it. Throws NativeWriteError. Nothing may keep the target open then.
    virtual void write(QFile& output, const Writing& to, const std::atomic_bool* cancelled) = 0;
    /// Only after `write`. Whether this is the written file. False also if it cannot be read, or if it was cancelled.
    [[nodiscard]] virtual bool isIn(const QString& path, const std::atomic_bool* cancelled) const = 0;
    /// Also every byte that `isIn` did not read, for a file that nobody had open for a moment. Only asked after a good `isIn`.
    [[nodiscard]] virtual bool isWholeIn(const QString& path) const = 0;
    /// What the session knows of the target then. Nothing for a file that no project saves to.
    [[nodiscard]] virtual std::optional<motrack::NativeContents> native() const
    {
        return std::nullopt;
    }
};

/// The steps of `saveNativeFile` for any content. `options.writing` is not used.
[[nodiscard]] NativeSaveReport replaceFile(ReplacementContent& content,
                                           const QString& destination,
                                           const NativeSaveOptions& options,
                                           ReplacementCalls& calls,
                                           const std::atomic_bool* cancelled = nullptr);

/// With other calls of the system, for tests.
[[nodiscard]] NativeSaveReport saveNativeFile(NativeSave save,
                                              const NativeSaveOptions& options,
                                              const NativeWriting& writing,
                                              ReplacementCalls& calls,
                                              const std::atomic_bool* cancelled = nullptr);
} // namespace detail

} // namespace motrack
