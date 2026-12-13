#pragma once

#include "local_media_path.hpp"
#include "model/document_history.hpp"
#include "protected_originals.hpp"

#include <QString>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace motrack
{

/// What is in the place of a save target (#255).
struct TargetState
{
    enum class Kind : std::uint8_t
    {
        Unchecked, ///< It could not be read, so nothing is known about it.
        Absent,
        File
    };
    Kind kind = Kind::Unchecked;
    FileContents contents = {}; ///< Only for a file.

    bool operator==(const TargetState&) const = default;
};

/// Reads and hashes the whole file, so never call it on the GUI thread. With `cancelled` set, the answer is Unchecked.
[[nodiscard]] TargetState readTargetState(const QString& path, const std::atomic_bool* cancelled = nullptr);

/// A state, and the stamp of the file that was read for it. Without a stamp, the file can only be compared by reading it.
struct TargetReading
{
    TargetState state;
    std::optional<LocalFileStamp> stamp = {};
};

[[nodiscard]] TargetReading readTarget(const QString& path, const std::atomic_bool* cancelled = nullptr);

/// What is at `path` now, for the last comparison before a replacement. It reads the file again only if its stamp is not
/// the one of `earlier`, or if the drive gives no complete stamp. So it normally takes no time, also for large files.
///
/// Equal stamps miss a change that keeps the size and comes so soon after the last one that the times stay the same:
/// within some milliseconds on most drives, and up to two seconds on FAT. They also miss one through a program that
/// sets back the change time, or whose writes the drive has not reported yet (network drives, memory-mapped files).
/// And nothing notices a change between this answer and the replacement, which is one rename. Where a drive gives no
/// stamp, that time also includes reading the file.
[[nodiscard]] TargetReading currentReading(const QString& path, TargetReading earlier, const std::atomic_bool* cancelled = nullptr);

/// A state that a session knows, and where.
struct KnownTarget
{
    QString path;  ///< Absolute, as the session names it. It can go through links.
    QString place; ///< Where it led when the state was taken (`detail::filePlace`).
    TargetState state = {};
    /// The recovery record of somebody else's interrupted save, if the session only saw this file when that save stopped
    /// it there. Empty for a file that the session opened or saved.
    QString seenAt = {};
};

/// The state of a source, before it is read. Take it before reading and not after: then it never describes content that
/// is newer than what was read. `physical` is the file that will be read, and `path` the name that the session gets.
[[nodiscard]] KnownTarget readSourceTarget(const QString& path, const QString& physical, const std::atomic_bool* cancelled = nullptr);

/// The same for a source whose content was hashed while it was read, so it is not read once more.
[[nodiscard]] KnownTarget sourceTarget(const QString& path, const QString& physical, FileContents read);

enum class TargetChange : std::uint8_t
{
    Changed,  ///< There is other content than the session opened or last saved, or a file where there was none.
    Deleted,  ///< Nothing is there any more. The file could also have been moved.
    Unchecked ///< It cannot be read now, or could not be read when the source was opened.
};

/// A save target that is not as the session knows it. The save wrote nothing.
struct TargetConflict
{
    model::SaveTarget target = model::SaveTarget::Native;
    QString path; ///< The file that would have been replaced.
    TargetChange change = TargetChange::Changed;
    /// What was found. A save that is repeated with this conflict as its consent may replace exactly this and nothing
    /// else. An unchecked state is no consent: nobody can say what would be lost.
    TargetState found;
};

/// What one session knows about the files that it saves to. The session and its save requests share it, and the writer
/// updates it under the destination lock. So a save that was requested before another one of the same session ended
/// still compares with what that one wrote. Any thread may call it.
class SaveTargets
{
  public:
    explicit SaveTargets(std::optional<KnownTarget> opened = std::nullopt) : m_Opened(std::move(opened))
    {}
    /// The state of the source when it was opened, also if the session saves somewhere else now.
    [[nodiscard]] const std::optional<KnownTarget>& opened() const noexcept
    {
        return m_Opened;
    }
    /// The states in which this session may replace a file. Empty if the session knows nothing about it, as for
    /// Save As to another file. `place` is where `path` leads now. This can ask the file system whether two names are
    /// one file.
    [[nodiscard]] std::vector<TargetState> known(model::SaveTarget target, const QString& path, const QString& place) const;
    /// The Tracker file of the interrupted save with this recovery record, if the session has only seen it. Then that save
    /// is the work of another window or of an earlier session. It asks no file system.
    [[nodiscard]] std::optional<QString> onlySeen(const QString& recoveryPath) const;
    /// The consent that the user gave by agreeing to finish such a save and then to save over it: `recovered` is what that
    /// recovery put in place (PairedSaveResult::recovered). Empty if the session opened or saved the Tracker file, and
    /// without a native file that it opened or saved, because the user was not asked about those.
    [[nodiscard]] std::vector<TargetConflict> recoveryConsent(std::vector<TargetConflict> recovered) const;
    /// One more state that the target can have without a change by somebody else.
    void add(model::SaveTarget target, KnownTarget known);
    /// The session wrote this. It replaces what was known about this file. Other files that the session opened or saved
    /// keep their states, so that a later Save As back to one of them does not replace work of somebody else.
    void saved(model::SaveTarget target, KnownTarget written);
    /// Adds what another session knows about the same files, when its document joins this session.
    void adopt(const SaveTargets& other);

  private:
    using Entries = std::array<std::vector<KnownTarget>, 2>;
    [[nodiscard]] Entries entries() const;

    std::optional<KnownTarget> m_Opened;
    mutable std::mutex m_Mutex;
    Entries m_Entries;
};

/// What a writer compares its targets with. Without `targets`, it compares and records nothing.
struct SaveExpectation
{
    std::shared_ptr<SaveTargets> targets = {};
    /// The conflicts of a refused save, if the user agreed to replace what was found.
    std::vector<TargetConflict> consent = {};
    /// The user has just chosen the name in a file dialog. Then a file that is gone refuses nothing, because nothing can
    /// be lost. A file that changed still does: the dialog asks whether to replace it, but not whose work it holds.
    bool nameChosen = false;
};

/// The conflict of a target in state `found`, if that is none of the `known` states. An unchecked state is never known.
[[nodiscard]] std::optional<TargetConflict>
targetConflict(model::SaveTarget target, const QString& path, const std::vector<TargetState>& known, const TargetState& found);
/// Whether the user agreed to replace every one of these files as it is now.
[[nodiscard]] bool consented(const std::vector<TargetConflict>& conflicts, const SaveExpectation& expectation);

} // namespace motrack
