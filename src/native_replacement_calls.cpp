#include "native_replacement_calls.hpp"

#include "filesystem_path.hpp"
#include "local_media_path.hpp"

#include <QFile>
#include <QThread>
#include <QtLogging>

#include <algorithm>
#include <array>
#include <cstddef>

#ifdef Q_OS_WIN
#include <QDir>

#include <bit>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <vector>

#include <fcntl.h>
#include <io.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstdio>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace motrack::detail
{
namespace
{

constexpr auto NEW_FILE_MODE = QIODevice::ReadWrite | QIODevice::Unbuffered;
constexpr auto TARGET_MODE = QIODevice::ReadOnly | QIODevice::Unbuffered;

template <std::size_t Count, typename Number> bool isOneOf(const std::array<Number, Count>& errors, int error)
{
    return std::ranges::find(errors, static_cast<Number>(error)) != errors.end();
}

CallAnswer answer(CallResult result, int error)
{
    return {.result = result, .error = error, .cause = result == CallResult::Done ? QString() : qt_error_string(error)};
}

CallAnswer notThisSystem()
{
    return {.result = CallResult::NotSupported, .error = 0, .cause = {}};
}

/// Whether `path` leads to the open file. False if the system cannot say it.
bool leadsTo(const QString& path, const QFile& open)
{
    const auto expected = localFileIdentity(open);
    return expected && localFileIdentity(path) == expected;
}

#ifdef Q_OS_WIN

// Their names need a newer SDK target than the one that Qt chooses. The values are fixed.
constexpr auto DISPOSITION_INFO_EX = static_cast<FILE_INFO_BY_HANDLE_CLASS>(21);
constexpr auto RENAME_INFO_EX = static_cast<FILE_INFO_BY_HANDLE_CLASS>(22);
constexpr DWORD DISPOSITION_ON_CLOSE = 8;
constexpr DWORD RENAME_REPLACE = 1;
constexpr DWORD RENAME_POSIX = 2;

/// ERROR_INVALID_FUNCTION, ERROR_NOT_SUPPORTED and ERROR_INVALID_PARAMETER. They are what other programs take for "not
/// supported" here. **An assumption:** no drive without these calls was measured yet (exFAT, FAT, network).
constexpr std::array<DWORD, 3> NOT_SUPPORTED{1, 50, 87};
/// Error 5 was measured for `MoveFileEx` onto an open file, and 32 for both renames. 33 and 1224 are the same for a locked
/// part and for a file that is mapped.
constexpr std::array<DWORD, 4> BLOCKED{5, 32, 33, 1224};
constexpr std::array<DWORD, 2> EXISTS{80, 183};
constexpr std::array<DWORD, 2> MISSING{2, 3};

CallAnswer lastError()
{
    const auto error = static_cast<int>(GetLastError());
    return answer(isOneOf(NOT_SUPPORTED, error) ? CallResult::NotSupported
                  : isOneOf(EXISTS, error)      ? CallResult::Exists
                  : isOneOf(MISSING, error)     ? CallResult::Missing
                  : isOneOf(BLOCKED, error)     ? CallResult::Blocked
                                                : CallResult::Failed,
                  error);
}

CallAnswer answerOf(BOOL worked)
{
    return worked != 0 ? CallAnswer{} : lastError();
}

/// Reaches also names beyond MAX_PATH. The path must be absolute and without "." parts.
std::filesystem::path extended(const QString& path)
{
    auto native = QDir::toNativeSeparators(path);
    if (!native.startsWith(R"(\\?\)"))
        native = native.startsWith(R"(\\)") ? R"(\\?\UNC\)" + native.mid(2) : R"(\\?\)" + native;
    return toFilesystemPath(native);
}

/// Whether the last part of the path is a link to another file. `open` is what it led to.
bool isLink(const QString& path, HANDLE open)
{
    constexpr DWORD LINK_TAG = 0x20000000; // IsReparseTagNameSurrogate. Files of OneDrive have other tags and are no links.
    BY_HANDLE_FILE_INFORMATION found{};
    const auto itself = CreateFileW(extended(path).c_str(),
                                    FILE_READ_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr,
                                    OPEN_EXISTING,
                                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
                                    nullptr);
    if (itself == INVALID_HANDLE_VALUE || GetFileType(open) != FILE_TYPE_DISK)
    {
        if (itself != INVALID_HANDLE_VALUE)
        {
            CloseHandle(itself);
        }
        return true; // Nobody can say it.
    }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    bool link = false;
    if (GetFileInformationByHandleEx(itself, FileAttributeTagInfo, &tag, sizeof(tag)) != 0)
    {
        link = (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && (tag.ReparseTag & LINK_TAG) != 0;
    }
    else
    {
        link = GetFileInformationByHandle(itself, &found) == 0 || (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    }
    CloseHandle(itself);
    return link;
}

HANDLE handleOf(const QFile& file)
{
    const auto descriptor = file.handle();
    // The handle belongs to the open file.
    return descriptor == -1 ? INVALID_HANDLE_VALUE : std::bit_cast<HANDLE>(_get_osfhandle(descriptor));
}

OpenedFile opened(const QString& path, HANDLE handle, int flags, QIODevice::OpenMode mode)
{
    if (handle == INVALID_HANDLE_VALUE)
    {
        return std::unexpected(lastError());
    }
    // The descriptor owns the handle, and then the QFile owns the descriptor.
    const int descriptor = _open_osfhandle(std::bit_cast<std::intptr_t>(handle), flags | _O_BINARY);
    if (descriptor < 0)
    {
        CloseHandle(handle);
        return std::unexpected(answer(CallResult::Failed, ERROR_TOO_MANY_OPEN_FILES));
    }
    auto file = std::make_unique<QFile>(path);
    if (!file->open(descriptor, mode, QFileDevice::AutoCloseHandle))
    {
        _close(descriptor);
        return std::unexpected(answer(CallResult::Failed, ERROR_INVALID_HANDLE));
    }
    return file;
}

/// Both renames through a handle use the same structure. The flags of the older one are only "replace".
CallAnswer renameHandle(const QFile& file, const QString& to, FILE_INFO_BY_HANDLE_CLASS kind, DWORD flags)
{
    struct Information
    {
        DWORD flags = 0;
        HANDLE folder = nullptr;
        DWORD nameBytes = 0;
        wchar_t name = 0;
    };
    static_assert(offsetof(Information, name) == offsetof(FILE_RENAME_INFO, FileName) && sizeof(Information) == sizeof(FILE_RENAME_INFO));
    const auto name = extended(to).native();
    const auto nameBytes = name.size() * sizeof(wchar_t);
    const Information start{.flags = flags, .folder = nullptr, .nameBytes = static_cast<DWORD>(nameBytes)};
    // With the zero at its end, which is not counted. In units that are aligned for the structure.
    const auto bytes = sizeof(Information) + nameBytes;
    std::vector<std::uint64_t> buffer((bytes / sizeof(std::uint64_t)) + 1);
    std::memcpy(buffer.data(), &start, sizeof(start));
    std::memcpy(reinterpret_cast<std::byte*>(buffer.data()) + offsetof(Information, name), name.data(), nameBytes);
    return answerOf(SetFileInformationByHandle(handleOf(file), kind, buffer.data(), static_cast<DWORD>(bytes)));
}

class SystemCalls final : public ReplacementCalls
{
  public:
    OpenedFile create(const QString& path, NewFile kind) override
    {
        const auto handle = CreateFileW(extended(path).c_str(),
                                        GENERIC_READ | GENERIC_WRITE | DELETE,
                                        0,
                                        nullptr,
                                        CREATE_NEW,
                                        kind.deletedOnClose ? FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE : FILE_ATTRIBUTE_NORMAL,
                                        nullptr);
        auto file = opened(path, handle, _O_RDWR, NEW_FILE_MODE);
        if (!file && file.error().result == CallResult::Blocked)
        {
            file.error().result = CallResult::Failed; // Nobody has a file open that did not exist.
        }
        return file;
    }
    CallAnswer claim(QFile& /*file*/) override
    {
        return {}; // `create` shares it with nobody.
    }
    OpenedFile openOwn(const QString& path, OwnAccess access) override
    {
        const bool alone = access == OwnAccess::Alone;
        const DWORD shared = access == OwnAccess::Fixed ? FILE_SHARE_READ : FILE_SHARE_READ | FILE_SHARE_DELETE;
        const auto handle = CreateFileW(extended(path).c_str(),
                                        alone ? GENERIC_READ | DELETE : GENERIC_READ,
                                        alone ? 0 : shared,
                                        nullptr,
                                        OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL,
                                        nullptr);
        if (handle != INVALID_HANDLE_VALUE && isLink(path, handle))
        {
            CloseHandle(handle);
            return std::unexpected(answer(CallResult::Failed, ERROR_CANT_ACCESS_FILE));
        }
        auto file = opened(path, handle, _O_RDONLY, TARGET_MODE);
        if (!file && file.error().error == ERROR_ACCESS_DENIED)
        {
            file.error().result = CallResult::Failed;
        }
        return file;
    }
    CallAnswer keep(QFile& file) override
    {
        auto flags = DISPOSITION_ON_CLOSE; // Without the flag to delete: not on close any more.
        return answerOf(SetFileInformationByHandle(handleOf(file), DISPOSITION_INFO_EX, &flags, sizeof(flags)));
    }
    OpenedFile openTarget(const QString& path) override
    {
        const auto handle = CreateFileW(extended(path).c_str(),
                                        GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_DELETE,
                                        nullptr,
                                        OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL,
                                        nullptr);
        auto file = opened(path, handle, _O_RDONLY, TARGET_MODE);
        if (!file && file.error().error == ERROR_ACCESS_DENIED)
        {
            file.error().result = CallResult::Failed; // The user has no right to read it, or it is a folder.
        }
        return file;
    }
    bool readOnly(const QString& /*path*/, QFile& open) override
    {
        FILE_BASIC_INFO basic{};
        return GetFileInformationByHandleEx(handleOf(open), FileBasicInfo, &basic, sizeof(basic)) != 0 &&
               (basic.FileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
    }
    void takeRights(QFile& /*file*/, QFile& /*old*/) override
    {
        // As with today's saves, the new file has the rights that it got from the folder.
    }
    CallAnswer sync(QFile& file) override
    {
        return answerOf(FlushFileBuffers(handleOf(file)));
    }
    CallAnswer rename(QFile& file, const QString& /*from*/, const QString& to, IfExists exists) override
    {
        return renameHandle(file, to, RENAME_INFO_EX, exists == IfExists::Replace ? RENAME_POSIX | RENAME_REPLACE : RENAME_POSIX);
    }
    [[nodiscard]] bool hasOlderWays() const override
    {
        return true;
    }
    CallAnswer plainRename(QFile& file, const QString& /*from*/, const QString& to, IfExists exists) override
    {
        return renameHandle(file, to, FileRenameInfo, exists == IfExists::Replace ? RENAME_REPLACE : 0);
    }
    CallAnswer renameByName(const QString& from, const QString& to, IfExists exists) override
    {
        const DWORD flags = exists == IfExists::Replace ? MOVEFILE_WRITE_THROUGH | MOVEFILE_REPLACE_EXISTING : MOVEFILE_WRITE_THROUGH;
        return answerOf(MoveFileExW(extended(from).c_str(), extended(to).c_str(), flags));
    }
    std::optional<int> links(QFile& open) override
    {
        FILE_STANDARD_INFO standard{};
        if (GetFileInformationByHandleEx(handleOf(open), FileStandardInfo, &standard, sizeof(standard)) == 0)
        {
            return std::nullopt;
        }
        return static_cast<int>(standard.NumberOfLinks);
    }
    CallAnswer remove(QFile& file, const QString& path) override
    {
        if (!leadsTo(path, file))
        {
            return answer(CallResult::Failed, ERROR_FILE_NOT_FOUND);
        }
        FILE_DISPOSITION_INFO disposition{};
        disposition.DeleteFile = TRUE;
        return answerOf(SetFileInformationByHandle(handleOf(file), FileDispositionInfo, &disposition, sizeof(disposition)));
    }
    CallAnswer removeByName(const QString& path) override
    {
        return answerOf(DeleteFileW(extended(path).c_str()));
    }
    std::optional<bool> present(const QString& path) override
    {
        if (GetFileAttributesW(extended(path).c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            return true;
        }
        return isOneOf(MISSING, static_cast<int>(GetLastError())) ? std::optional(false) : std::nullopt;
    }
    void pause(int milliseconds) override
    {
        QThread::msleep(static_cast<unsigned long>(milliseconds));
    }
    CallAnswer createFolder(const QString& path) override
    {
        return answerOf(CreateDirectoryW(extended(path).c_str(), nullptr));
    }
    CallAnswer renameFolder(const QString& from, const QString& to) override
    {
        return answerOf(MoveFileExW(extended(from).c_str(), extended(to).c_str(), MOVEFILE_WRITE_THROUGH));
    }
    CallAnswer moveFile(const QString& from, const QString& to) override
    {
        return answerOf(MoveFileExW(extended(from).c_str(), extended(to).c_str(), MOVEFILE_WRITE_THROUGH));
    }
    CallAnswer removeFolder(const QString& path) override
    {
        return answerOf(RemoveDirectoryW(extended(path).c_str()));
    }
    CallAnswer syncFolder(const QString& /*path*/) override
    {
        // No call for this was measured on Windows. So MoTrack does not try one, and does not say that it did.
        return notThisSystem();
    }
};

#else

/// The man pages of fsync and renameat2 name EINVAL for a file or a drive that does not have the call. Measured on Linux:
/// fsync gives it for files in /proc.
constexpr std::array NOT_SUPPORTED{EINVAL, ENOSYS, ENOTSUP, EOPNOTSUPP};
/// Why a file that can perhaps be read cannot be opened for writing.
constexpr std::array NO_WRITING{EACCES, EPERM, EROFS, ETXTBSY};
/// No folder name is in the way here, so EINVAL can only be about the flag.
#ifdef Q_OS_DARWIN
constexpr std::array NO_FLAG{ENOTSUP, EOPNOTSUPP};
/// **An assumption,** from what other programs do: no drive without F_FULLFSYNC was measured.
constexpr std::array NO_FULL_SYNC{EINVAL, ENOTSUP, EOPNOTSUPP, ENOTTY};
#else
constexpr std::array NO_FLAG = NOT_SUPPORTED;
#endif

CallAnswer lastError()
{
    const auto error = errno;
    return answer(error == EEXIST ? CallResult::Exists : error == ENOENT ? CallResult::Missing : CallResult::Failed, error);
}

CallAnswer answerOf(int status)
{
    return status == 0 ? CallAnswer{} : lastError();
}

OpenedFile opened(const QString& path, int descriptor, QIODevice::OpenMode mode)
{
    if (descriptor < 0)
    {
        return std::unexpected(lastError());
    }
    auto file = std::make_unique<QFile>(path);
    if (!file->open(descriptor, mode, QFileDevice::AutoCloseHandle))
    {
        ::close(descriptor);
        return std::unexpected(answer(CallResult::Failed, EIO));
    }
    return file;
}

CallAnswer syncDescriptor(int descriptor)
{
    const auto repeated = [](const auto& call)
    {
        int status = call();
        while (status == -1 && errno == EINTR)
        {
            status = call();
        }
        return status;
    };
#ifdef Q_OS_DARWIN
    if (repeated([descriptor] { return ::fcntl(descriptor, F_FULLFSYNC); }) != -1)
    {
        return {};
    }
    if (!isOneOf(NO_FULL_SYNC, errno))
    {
        return lastError();
    }
#endif
    if (repeated([descriptor] { return ::fsync(descriptor); }) == 0)
    {
        return {};
    }
    return isOneOf(NOT_SUPPORTED, errno) ? answer(CallResult::NotSupported, errno) : lastError();
}

/// Never follows a link in the last part. The result is only for reading, whatever `access` is.
OpenedFile openRegular(const QString& path, int access)
{
    // Without O_NONBLOCK, opening a pipe would wait for a writer.
    const int descriptor = ::open(toFilesystemPath(path).c_str(), access | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    struct stat status{};
    if (descriptor >= 0 && (::fstat(descriptor, &status) != 0 || !S_ISREG(status.st_mode)))
    {
        ::close(descriptor);
        return std::unexpected(answer(CallResult::Failed, S_ISDIR(status.st_mode) ? EISDIR : EINVAL));
    }
    return opened(path, descriptor, TARGET_MODE);
}

/// The lock belongs to the open file and not to the process. The system ends it when the file is closed. Every error but
/// "somebody has it" means that nobody can say it.
CallAnswer lock(int descriptor, int kind)
{
    int status = ::flock(descriptor, kind | LOCK_NB);
    while (status != 0 && errno == EINTR)
    {
        status = ::flock(descriptor, kind | LOCK_NB);
    }
    return status == 0 ? CallAnswer{} : answer(errno == EWOULDBLOCK ? CallResult::Blocked : CallResult::NotSupported, errno);
}

class SystemCalls final : public ReplacementCalls
{
  public:
    OpenedFile create(const QString& path, NewFile kind) override
    {
        if (kind.deletedOnClose)
        {
            return std::unexpected(notThisSystem());
        }
        constexpr int FLAGS = O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC;
        return opened(path, ::open(toFilesystemPath(path).c_str(), FLAGS, kind.privately ? 0600 : 0666), NEW_FILE_MODE);
    }
    CallAnswer claim(QFile& file) override
    {
        return lock(file.handle(), LOCK_EX);
    }
    OpenedFile openOwn(const QString& path, OwnAccess access) override
    {
        // NFS gives a lock against everybody only to a file that is open for writing. Nothing is written with it, so also its
        // times stay. A file that the user may only read is opened like that.
        auto file = access == OwnAccess::Alone ? openRegular(path, O_RDWR) : openTarget(path);
        if (!file && access == OwnAccess::Alone && isOneOf(NO_WRITING, file.error().error))
        {
            file = openTarget(path);
        }
        if (file && (access == OwnAccess::Share || access == OwnAccess::Alone))
        {
            if (const auto locked = lock((*file)->handle(), access == OwnAccess::Share ? LOCK_SH : LOCK_EX); !locked.done())
            {
                return std::unexpected(locked);
            }
        }
        return file;
    }
    CallAnswer keep(QFile& /*file*/) override
    {
        return notThisSystem();
    }
    OpenedFile openTarget(const QString& path) override
    {
        return openRegular(path, O_RDONLY);
    }
    bool readOnly(const QString& path, QFile& /*open*/) override
    {
        return ::faccessat(AT_FDCWD, toFilesystemPath(path).c_str(), W_OK, AT_EACCESS) != 0 &&
               (errno == EACCES || errno == EROFS || errno == EPERM);
    }
    void takeRights(QFile& file, QFile& old) override
    {
        struct stat status{};
        if (::fstat(old.handle(), &status) == 0)
        {
            constexpr mode_t RIGHTS = 0777;
            // FAT can only keep some of them.
            static_cast<void>(::fchmod(file.handle(), status.st_mode & RIGHTS));
        }
    }
    CallAnswer sync(QFile& file) override
    {
        return syncDescriptor(file.handle());
    }
    CallAnswer rename(QFile& /*file*/, const QString& from, const QString& to, IfExists exists) override
    {
        return exists == IfExists::Replace ? answerOf(::rename(toFilesystemPath(from).c_str(), toFilesystemPath(to).c_str()))
                                           : renameToNew(from, to);
    }
    /// Refuses a name that is in use, or says that the drive cannot do that.
    static CallAnswer renameToNew(const QString& from, const QString& to)
    {
        const auto source = toFilesystemPath(from);
        const auto target = toFilesystemPath(to);
#ifdef Q_OS_DARWIN
        const int status = ::renamex_np(source.c_str(), target.c_str(), RENAME_EXCL);
#else
        const int status = ::renameat2(AT_FDCWD, source.c_str(), AT_FDCWD, target.c_str(), RENAME_NOREPLACE);
#endif
        return status != 0 && isOneOf(NO_FLAG, errno) ? answer(CallResult::NotSupported, errno) : answerOf(status);
    }
    [[nodiscard]] bool hasOlderWays() const override
    {
        return false;
    }
    CallAnswer plainRename(QFile& /*file*/, const QString& /*from*/, const QString& /*to*/, IfExists /*exists*/) override
    {
        return notThisSystem();
    }
    CallAnswer renameByName(const QString& /*from*/, const QString& /*to*/, IfExists /*exists*/) override
    {
        return notThisSystem();
    }
    std::optional<int> links(QFile& /*open*/) override
    {
        return std::nullopt; // On NFS, a file that is open keeps its link when it is replaced.
    }
    CallAnswer remove(QFile& file, const QString& path) override
    {
        // Another program can still change the name between this check and the deletion.
        return leadsTo(path, file) ? removeByName(path) : answer(CallResult::Failed, ENOENT);
    }
    CallAnswer removeByName(const QString& path) override
    {
        return answerOf(::unlink(toFilesystemPath(path).c_str()));
    }
    std::optional<bool> present(const QString& path) override
    {
        struct stat status{};
        if (::lstat(toFilesystemPath(path).c_str(), &status) == 0)
        {
            return true;
        }
        return errno == ENOENT || errno == ENOTDIR ? std::optional(false) : std::nullopt;
    }
    void pause(int milliseconds) override
    {
        QThread::msleep(static_cast<unsigned long>(milliseconds));
    }
    CallAnswer createFolder(const QString& path) override
    {
        return answerOf(::mkdir(toFilesystemPath(path).c_str(), 0777)); // The umask takes the usual rights away.
    }
    CallAnswer renameFolder(const QString& from, const QString& to) override
    {
        auto refusing = renameToNew(from, to);
        if (refusing.result != CallResult::NotSupported)
        {
            return refusing;
        }
        if (present(to) != std::optional(false))
        {
            return answer(CallResult::Exists, EEXIST);
        }
        // For a folder, this call itself refuses everything but an empty one, also a link.
        const int status = ::rename(toFilesystemPath(from).c_str(), toFilesystemPath(to).c_str());
        return status != 0 && (errno == ENOTEMPTY || errno == ENOTDIR || errno == EEXIST) ? answer(CallResult::Exists, errno)
                                                                                          : answerOf(status);
    }
    CallAnswer moveFile(const QString& from, const QString& to) override
    {
        return renameToNew(from, to);
    }
    CallAnswer removeFolder(const QString& path) override
    {
        return answerOf(::rmdir(toFilesystemPath(path).c_str()));
    }
    CallAnswer syncFolder(const QString& path) override
    {
        const int descriptor = ::open(toFilesystemPath(path).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (descriptor < 0)
        {
            return errno == EACCES || errno == EPERM ? answer(CallResult::NotAllowed, errno) : lastError();
        }
        auto result = syncDescriptor(descriptor);
        ::close(descriptor);
        return result;
    }
};

#endif

} // namespace

ReplacementCalls& systemReplacementCalls()
{
    static SystemCalls instance;
    return instance;
}

} // namespace motrack::detail
