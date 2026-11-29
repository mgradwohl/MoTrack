#pragma once

#include "legacy_project.hpp"

#include <QString>

#include <cstdint>
#include <memory>
#include <optional>

namespace motrack
{

/// A damaged native file that an open project came from, as it was when it was opened. MoTrack must not replace it.
/// Runtime only: never serialized, because its path can hold personal names. Create it with `protectOriginal`.
struct ProtectedOriginal
{
    QString physicalPath;
    /// `localFileIdentity` when the file was opened. Empty where the file system has no identity for it.
    std::optional<QString> identity;
};

/// Protects a file until the last copy of the result is gone. Every document, snapshot and group that came from the file
/// keeps a copy, so the protection lasts as long as its project is open, also after it was saved to another file, and
/// ends when it is closed. Several projects can protect one file. Any thread may call this.
///
/// The list is shared by the whole process because most writers do not know the damaged project: another open project
/// can write to its file, and paired-save recovery has no document at all. Other programs, and another running copy of
/// MoTrack, do not see it.
///
/// Throws ProjectError for a path that does not name an existing file.
[[nodiscard]] std::shared_ptr<const ProtectedOriginal> protectOriginal(const QString& path);

enum class DestinationCheck : std::uint8_t
{
    Different, ///< Writing here replaces no protected file.
    Protected, ///< This is a protected file, or its place.
    Unknown    ///< An existing file that could be a protected one, or a path that cannot be resolved.
};

/// Whether writing to `path` could replace a protected file. Both its place and its identity count: another program can
/// replace the file, which changes its identity, or rename it while it is open, which changes its place. Aliases are
/// followed first, since Qt's atomic replacement writes to their target. A hard link counts as the file itself.
[[nodiscard]] DestinationCheck checkDestination(const QString& path);

namespace detail
{

/// What is known about one protected file and a destination. Empty answers mean that the file system cannot tell.
struct DestinationFacts
{
    bool samePlace = false;              ///< The destination is the original's place.
    bool exists = false;                 ///< There is a file at the destination.
    bool originalInPlace = false;        ///< There is a file in the original's place, which may be another one by now.
    bool couldBeSamePlace = false;       ///< The names are the same apart from case and Unicode normalization.
    std::optional<bool> sameIdentity{};  ///< The destination has the identity that the original had when it was opened.
    std::optional<bool> sameAsInPlace{}; ///< The destination is the file that is in the original's place now.
};

/// The decision of `checkDestination` for one protected file. It is separate so that tests can use answers of file
/// systems that the test machine does not have, such as network drives without file identities.
[[nodiscard]] DestinationCheck checkDestination(const DestinationFacts& facts) noexcept;

} // namespace detail

/// Why a write was refused, so that the window can show a translated message that suggests another name or folder.
class ProtectedDestinationError final : public ProjectError
{
  public:
    explicit ProtectedDestinationError(DestinationCheck reason);
    /// `Protected` or `Unknown`.
    [[nodiscard]] DestinationCheck reason() const noexcept
    {
        return m_Reason;
    }

  private:
    DestinationCheck m_Reason;
};

/// Throws ProtectedDestinationError unless `path` is `Different`. A writer calls it before it starts, and again just
/// before it replaces the file. Another program can still change the file between that check and the replacement.
void requireUnprotectedDestination(const QString& path);

} // namespace motrack
