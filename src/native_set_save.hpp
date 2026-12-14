#pragma once

#include "native_replacement.hpp"
#include "workspace_sets.hpp"

#include <QString>

#include <functional>

namespace motrack
{

// Writes what `WorkspaceSets` captured into a version-8 file. Run both functions on the save worker. They work only on the
// request, so the session can change or end meanwhile. No command uses them yet.
//
// **They also take care of everything in this process that reads stored media.** If the drive does not replace an open file,
// they close it before the replacement, and open it again after the save, also after a failed one. Then the readers of the
// old file go on in the new one, and so do those of the saved experiments (stored_media.hpp).

struct SetWriteOptions
{
    std::function<void(qint64 done, qint64 total)> progress = {}; ///< As in NativeWriteOptions.
};

/// Saves the set to `path`. Its media stays as it was: linked media stays linked, and stored media is copied from the files
/// that have it. Give the result to `WorkspaceSets::completeSave`, also if it is no success. It throws only what `progress`
/// threw and errors such as too little memory. Then nothing was replaced, and the save must be completed with an empty report.
/// It refuses a file that another project of this session saves to, or that is just being opened (`NativeSaveRefusal::SessionFile`
/// with `user`), before any work and again directly before the replacement.
[[nodiscard]] NativeSaveReport writeNativeSet(const SetSaveRequest& request, const QString& path, const SetWriteOptions& options = {});

/// The same for a copy. It also refuses a file that a project of this session was opened from or saves to
/// (`NativeSaveRefusal::SessionFile`), before any work and again directly before the replacement.
[[nodiscard]] NativeSaveReport writeNativeSetCopy(const SetCopyRequest& request, const QString& path, const SetWriteOptions& options = {});

namespace detail
{
/// With other calls of the system, for tests.
[[nodiscard]] NativeSaveReport
writeNativeSet(const SetSaveRequest& request, const QString& path, const SetWriteOptions& options, ReplacementCalls& calls);
[[nodiscard]] NativeSaveReport
writeNativeSetCopy(const SetCopyRequest& request, const QString& path, const SetWriteOptions& options, ReplacementCalls& calls);
} // namespace detail

} // namespace motrack
