#pragma once

#include "local_media_path.hpp"

#include <QDateTime>
#include <QString>
#include <QUuid>

#include <atomic>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class QFile;

namespace motrack
{

// The temporary files that an interrupted version-8 save has left (docs/native-format.md, "Leftovers"). No window uses
// this yet. Run everything here on a worker: it can read several GB.

enum class LeftoverState : std::uint8_t
{
    Gone,       ///< Nothing has this name. The entry goes with the next save, or with `deleteLeftover`.
    Incomplete, ///< MoTrack's file, but its list of contents is missing or damaged. It cannot be opened.
    /// A whole valid project. **The content of its media was not read.** Opening it as a copy finds damaged blocks.
    Complete,
    Kept,     ///< The student has kept it, and it has not changed since. Nothing else was looked at.
    InUse,    ///< A save is writing it, or a MoTrack has it open. Say nothing about it.
    Uncertain ///< Everything else, for example a file of somebody else, a link, or one that cannot be read. Never delete it.
};

/// One file of the record, as it was found.
struct LeftoverFile
{
    QString path;
    QUuid saveId; ///< As recorded.
    LeftoverState state = LeftoverState::Uncertain;
    /// Only for `Incomplete`, `Complete` and `Kept`.
    qint64 size = 0;
    QDateTime modified;
    std::optional<LocalFileStamp> stamp; ///< Nothing if the drive does not give it.
};

/// Why a record cannot be used. No save replaces such a record, so every save to its target stops. The student can move it to
/// another folder: it only lists temporary files, and they stay where they are. But then nothing finds them any more.
enum class LeftoverRecordProblem : std::uint8_t
{
    Unreadable, ///< The system could not read it, or it is a folder or a link.
    Damaged,    ///< It is empty, or not what MoTrack writes.
    Newer,      ///< That MoTrack can still use it.
    Full        ///< It is good, but has no room for another file. Only for a save. Deleting leftovers helps too.
};

struct Leftovers
{
    QString record; ///< The path of the record, also if there is none.
    /// Another program is using the record, such as a save in another MoTrack. Say nothing to the student, and look again later.
    bool busy = false;
    std::optional<LeftoverRecordProblem> unusable;
    std::string problem;             ///< The same in words, with the name of the record and what to do. Otherwise empty.
    std::vector<LeftoverFile> files; ///< In the order of the record.
};

/// What the record of the project at `target` names. That file itself need not exist. It looks for nothing else, and
/// changes neither the record nor a file. It does not get in the way of a save: only if the lock file of a save is there, it
/// tries to take that lock for a moment, because the save can have been killed. If it cannot be taken in a folder where the
/// user may not write, the files are `Uncertain`. So they are when cancelled.
[[nodiscard]] Leftovers findLeftovers(const QString& target, const std::atomic_bool* cancelled = nullptr);

enum class LeftoverFailure : std::uint8_t
{
    Busy,      ///< A save to the target is running, or the record is in use. Try it again later.
    InUse,     ///< Somebody has the file open.
    Changed,   ///< The file or its entry is not what `findLeftovers` found. Look again.
    Uncertain, ///< Nobody can say whether it is MoTrack's file, or whether it is in use.
    Record,    ///< The record cannot be used.
    Failed,    ///< The system reported an error.
    Cancelled
};

struct LeftoverError
{
    LeftoverFailure failure = LeftoverFailure::Failed;
    std::string message;
    QString cause = {};                               ///< What the system said. Empty if it said nothing.
    std::optional<LeftoverRecordProblem> record = {}; ///< For `Record`.
};

// Each function gets a file as `findLeftovers` returned it, and finds it again only through the record of `target`.

/// The record remembers the size and the checksum of the file, which is read for that. Until it changes, it is `Kept`.
[[nodiscard]] std::expected<void, LeftoverError>
keepLeftover(const QString& target, const LeftoverFile& found, const std::atomic_bool* cancelled = nullptr);

/// Deletes the file and its entry, or only the entry if the file is `Gone`. Ask the student first. The file is opened so
/// that no other MoTrack can use it, checked again completely, and only deleted if it is still the one that was found. On
/// Windows, the checked file itself is deleted. Elsewhere, another program can still change the name in the last moment.
/// After an error, the file is still there, except for `Failed`, where the message says what happened.
[[nodiscard]] std::expected<void, LeftoverError>
deleteLeftover(const QString& target, const LeftoverFile& found, const std::atomic_bool* cancelled = nullptr);

/// A leftover that is open as a copy. Until it is destroyed, no MoTrack deletes the file. On Linux and macOS, other programs
/// can.
class HeldLeftover
{
  public:
    HeldLeftover(QString path, std::unique_ptr<QFile> file);
    ~HeldLeftover();
    HeldLeftover(const HeldLeftover&) = delete;
    HeldLeftover& operator=(const HeldLeftover&) = delete;
    HeldLeftover(HeldLeftover&&) = delete;
    HeldLeftover& operator=(HeldLeftover&&) = delete;

    [[nodiscard]] const QString& path() const noexcept
    {
        return m_Path;
    }

  private:
    QString m_Path;
    std::unique_ptr<QFile> m_File;
};

/// For "Open as a copy": only a `Complete` file. Open the project at its path **as a new unsaved one, never to be saved to
/// this path,** and keep the result until that copy is saved, because the file can have the only copy of its media. The entry
/// stays. Afterwards, close every reader of the file, destroy the result, and call `deleteLeftover`.
[[nodiscard]] std::expected<std::shared_ptr<const HeldLeftover>, LeftoverError> holdLeftover(const QString& target,
                                                                                             const LeftoverFile& found);

namespace detail
{
class ReplacementCalls;

// With other calls of the system, for tests.
[[nodiscard]] Leftovers findLeftovers(ReplacementCalls& calls, const QString& target, const std::atomic_bool* cancelled = nullptr);
[[nodiscard]] std::expected<void, LeftoverError>
keepLeftover(ReplacementCalls& calls, const QString& target, const LeftoverFile& found, const std::atomic_bool* cancelled = nullptr);
[[nodiscard]] std::expected<void, LeftoverError>
deleteLeftover(ReplacementCalls& calls, const QString& target, const LeftoverFile& found, const std::atomic_bool* cancelled = nullptr);
[[nodiscard]] std::expected<std::shared_ptr<const HeldLeftover>, LeftoverError>
holdLeftover(ReplacementCalls& calls, const QString& target, const LeftoverFile& found);
} // namespace detail

} // namespace motrack
