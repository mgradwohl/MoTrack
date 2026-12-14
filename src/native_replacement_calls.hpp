#pragma once

#include <QString>

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>

class QFile;

namespace motrack::detail
{

// The calls of the operating system that replace a project file (docs/native-format.md, "Saving"). Only
// native_replacement.cpp uses them, in an order that never loses both files. They are an interface so that a test can let
// each one fail, or let another program act between two of them.

enum class CallResult : std::uint8_t
{
    Done,
    NotSupported, ///< The system or this drive does not have the call. Only errors that say so count, never an unknown one.
    Exists,       ///< There is a file with the new name, which must not be replaced.
    Missing,      ///< There is no file with this name.
    Blocked,    ///< Somebody has the file open in a way that does not allow this. For `openOwn` on every system, otherwise only on Windows.
    NotAllowed, ///< Only for `syncFolder`: the user may not open the folder, so the drive was not asked.
    Failed      ///< Every other error, also an unknown one.
};

/// What a call said. The text is made when it happens.
struct CallAnswer
{
    CallResult result = CallResult::Done;
    int error = 0; ///< errno, or GetLastError.
    QString cause;

    [[nodiscard]] bool done() const noexcept
    {
        return result == CallResult::Done;
    }
};

/// A file without a buffer. Closing it closes the only handle.
using OpenedFile = std::expected<std::unique_ptr<QFile>, CallAnswer>;

/// The ways to give a file the name of the target, in the order in which they are tried.
enum class ReplacementWay : std::uint8_t
{
    Rename,      ///< Linux, macOS: a rename. Windows: the POSIX rename through the file's handle. Readers can stay open.
    PlainRename, ///< Windows: the older rename through the file's handle. Nobody may have the target open.
    ByName,      ///< Windows: `MoveFileEx`. Nobody may have either file open.
    Placeholder  ///< Linux, macOS, for a new target: an empty file takes the name first, and is then replaced.
};

/// How a file of MoTrack's own is opened, that no running save needs any more: a temporary file, or the record of them.
enum class OwnAccess : std::uint8_t
{
    Read,  ///< Only for reading. Others can read, replace and delete it.
    Share, ///< The same, but nobody can open it `Alone` meanwhile. For a file that is used as a project.
    /// Others can only read it. On Windows, nobody can change, replace, move or delete it meanwhile. Elsewhere the same as `Read`.
    Fixed,
    Alone ///< `Blocked` while a save writes it, or while any MoTrack has it open with `Share`. For deleting it.
};

enum class IfExists : std::uint8_t
{
    Replace,
    Refuse ///< The call itself must refuse it. A check before the call would leave a gap.
};

class ReplacementCalls
{
  public:
    ReplacementCalls() = default;
    virtual ~ReplacementCalls() = default;
    ReplacementCalls(const ReplacementCalls&) = delete;
    ReplacementCalls& operator=(const ReplacementCalls&) = delete;
    ReplacementCalls(ReplacementCalls&&) = delete;
    ReplacementCalls& operator=(ReplacementCalls&&) = delete;

    struct NewFile
    {
        bool deletedOnClose = false; ///< The system deletes it when it is closed, also if the process is killed.
        bool privately = false;      ///< Only the user can open it. Otherwise, the usual rights of a new file.
    };
    /// Creates a file and opens it for reading and writing. `Exists` if the name is in use. On Windows, nobody else can open
    /// it.
    [[nodiscard]] virtual OpenedFile create(const QString& path, NewFile kind) = 0;
    /// Keeps a new file from being opened `Alone` by any process until it is closed. The system ends this also if the process
    /// is killed. On Windows, `create` did that already. `NotSupported` if the drive cannot do it.
    [[nodiscard]] virtual CallAnswer claim(QFile& file) = 0;
    /// Opens a regular file. It never follows a link in its last part, and never waits. With `Share` and `Alone`,
    /// `NotSupported` means that nobody can say whether the file is in use.
    [[nodiscard]] virtual OpenedFile openOwn(const QString& path, OwnAccess access) = 0;
    /// Turns the deletion on close off. It cannot be turned on again (measured on Windows).
    [[nodiscard]] virtual CallAnswer keep(QFile& file) = 0;
    /// Opens the target for reading, and never follows a link in its last part on Linux and macOS. On Windows, others can
    /// then read, move, replace and delete it, but not write to it.
    [[nodiscard]] virtual OpenedFile openTarget(const QString& path) = 0;
    /// Whether the system says that this open target must not be changed.
    [[nodiscard]] virtual bool readOnly(const QString& path, QFile& open) = 0;
    /// Gives `file` the rights of the old target, where a new file does not get them from its folder. Errors do not matter.
    virtual void takeRights(QFile& file, QFile& old) = 0;
    /// Writes the file to the drive.
    [[nodiscard]] virtual CallAnswer sync(QFile& file) = 0;
    /// `Rename`. The file stays open.
    [[nodiscard]] virtual CallAnswer rename(QFile& file, const QString& from, const QString& to, IfExists exists) = 0;
    /// Whether this system has the ways `PlainRename` and `ByName`.
    [[nodiscard]] virtual bool hasOlderWays() const = 0;
    /// `PlainRename`. The file stays open.
    [[nodiscard]] virtual CallAnswer plainRename(QFile& file, const QString& from, const QString& to, IfExists exists) = 0;
    /// `ByName`. Nobody may have the file open.
    [[nodiscard]] virtual CallAnswer renameByName(const QString& from, const QString& to, IfExists exists) = 0;
    /// How many names the open file has. Only where this shows reliably that it was replaced, so only on Windows.
    [[nodiscard]] virtual std::optional<int> links(QFile& open) = 0;
    /// Deletes the open file, which `path` must still lead to. On Windows it is gone when it is closed. `Failed` without
    /// deleting anything if the path leads to another file, or if that cannot be said.
    [[nodiscard]] virtual CallAnswer remove(QFile& file, const QString& path) = 0;
    /// Deletes a closed file. The caller has checked which one it is.
    [[nodiscard]] virtual CallAnswer removeByName(const QString& path) = 0;
    /// Whether anything has this name, also a link that leads nowhere. Nothing if the system cannot say it, which Qt takes for
    /// "no". `std::filesystem` would say "no" for a path beyond MAX_PATH on Windows.
    [[nodiscard]] virtual std::optional<bool> present(const QString& path) = 0;
    /// Waits a moment before something that was `Blocked` is tried again.
    virtual void pause(int milliseconds) = 0;
    /// Creates a folder. `Exists` if the name is in use.
    [[nodiscard]] virtual CallAnswer createFolder(const QString& path) = 0;
    /// Gives a folder a new name beside the old one. `Exists` if the name is in use, also by an empty folder. Only on a drive
    /// that cannot refuse that, an empty folder that appears in this moment can be replaced. `Blocked` if somebody has a file in
    /// it open (Windows).
    [[nodiscard]] virtual CallAnswer renameFolder(const QString& from, const QString& to) = 0;
    /// Gives a closed file a name in another folder of the same drive. It never replaces anything: `Exists`. `NotSupported` if
    /// the drive cannot promise that.
    [[nodiscard]] virtual CallAnswer moveFile(const QString& from, const QString& to) = 0;
    /// Deletes a folder only if it is empty.
    [[nodiscard]] virtual CallAnswer removeFolder(const QString& path) = 0;
    /// Writes the names in a folder to the drive.
    [[nodiscard]] virtual CallAnswer syncFolder(const QString& path) = 0;
};

/// The calls of this system. They have no state.
[[nodiscard]] ReplacementCalls& systemReplacementCalls();

} // namespace motrack::detail
