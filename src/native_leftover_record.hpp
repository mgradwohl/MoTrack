#pragma once

#include "native_leftovers.hpp"
#include "native_replacement_calls.hpp"

#include <QByteArray>
#include <QString>
#include <QUuid>

#include <atomic>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace motrack::detail
{

// The record of temporary files that a crash can leave behind (docs/native-format.md, "Leftovers"). Only
// native_replacement.cpp and native_leftovers.cpp use it.

/// So many files can be recorded for one target. A save that needs one more is refused.
inline constexpr int MAX_LEFTOVERS = 64;
inline constexpr qint64 MAX_LEFTOVER_RECORD_BYTES = qint64{64} * 1024;

/// A leftover as it was when the student decided to keep it.
struct KeptLeftover
{
    qint64 size = 0;
    QByteArray sha256; ///< Of the whole file.
    /// In milliseconds since 1970, or 0 if unknown. If the size and this time are the same, the file is not read again.
    qint64 modified = 0;

    bool operator==(const KeptLeftover&) const = default;
};

struct LeftoverEntry
{
    QString name; ///< In the folder of the target. Always from `randomTemporaryName`, so it is never a path.
    QUuid saveId;
    std::optional<KeptLeftover> kept = {};

    bool operator==(const LeftoverEntry&) const = default;
};
using LeftoverEntries = std::vector<LeftoverEntry>;

struct LeftoverRecord
{
    QString target; ///< The name that the target had when the record was written. Never a path.
    LeftoverEntries files;
};

/// Only plain letters and digits, and nothing of the project's name. No device has such a long name.
[[nodiscard]] QString randomTemporaryName();

/// The record of a target. `target` is the physical path, as `physicalLocalFilePath` gives it.
[[nodiscard]] QString leftoverRecordPath(const QString& target);

struct LeftoverRecordError
{
    /// There is something with the name of the record that is none, cannot be read, or has no more room. **It is never
    /// replaced.** Otherwise the record itself could not be written, and the old one is unchanged.
    std::optional<LeftoverRecordProblem> unusable;
    /// Somebody has the record open, also after a wait. Nothing is wrong with it, so never say that it should be moved.
    bool busy = false;
    std::string message; ///< With the name of the record, and what the student can do if it is unusable.
    CallAnswer answer = {};
};

// A record that is in use is tried again for up to half a second, or until `cancelled`. That happens only on Windows, while
// another MoTrack replaces or reads it.

/// The record of a target. Without a file, it has no entries.
[[nodiscard]] std::expected<LeftoverRecord, LeftoverRecordError>
readLeftoverRecord(ReplacementCalls& calls, const QString& target, const std::atomic_bool* cancelled = nullptr);

/// Reads the record, changes its entries, and replaces it safely. The new one is on the drive then, as far as the drive can
/// say it. It has the target's name of today. Without entries, the record is deleted. **The caller holds the target's lock.**
/// If another program changes the record meanwhile, it starts anew with what is there, so `change` can run more than once.
[[nodiscard]] std::expected<void, LeftoverRecordError> changeLeftoverRecord(ReplacementCalls& calls,
                                                                            const QString& target,
                                                                            const std::function<void(LeftoverEntries&)>& change,
                                                                            const std::atomic_bool* cancelled = nullptr);

/// Removes one entry, whose file is gone. Tries it again after an error.
[[nodiscard]] std::expected<void, LeftoverRecordError> forgetLeftover(ReplacementCalls& calls, const QString& target, const QString& name);

} // namespace motrack::detail
