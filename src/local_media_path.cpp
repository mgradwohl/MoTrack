#include "local_media_path.hpp"

#include "filesystem_path.hpp"

#include <QDir>
#include <QFileDevice>
#include <QFileInfo>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <filesystem>
#include <system_error>
#include <utility>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace motrack
{
namespace
{
QString followFileAliases(const QString& path)
{
    // Resolve each ancestor before canonicalization: a dangling directory alias still has a
    // meaningful target, and some canonical-path implementations return the input for loops.
    auto remaining = toFilesystemPath(path);
    for (int depth = 0; depth < 128; ++depth)
    {
        auto prefix = remaining.root_path();
        const auto relative = remaining.relative_path();
        bool followed = false;
        for (auto part = relative.begin(); part != relative.end(); ++part)
        {
            prefix /= *part;
            std::error_code error;
            const auto status = std::filesystem::symlink_status(prefix, error);
            if (error && error != std::errc::no_such_file_or_directory)
                return {};
            if (!std::filesystem::is_symlink(status))
                continue;
#ifdef Q_OS_WIN
            // Qt resolves Windows reparse-point targets without the MSVC bitmask analyzer false positive.
            const auto targetName = QFileInfo(fromFilesystemPath(prefix)).symLinkTarget();
            if (targetName.isEmpty())
                return {};
            auto target = toFilesystemPath(targetName);
#else
            auto target = std::filesystem::read_symlink(prefix, error);
            if (error)
                return {};
#endif
            if (target.is_relative())
                target = prefix.parent_path() / target;
            while (++part != relative.end())
                target /= *part;
            remaining = std::move(target);
            followed = true;
            break;
        }
        if (!followed)
            return fromFilesystemPath(remaining);
    }
    return {};
}
} // namespace

QString localProjectPath(const QString& projectPath)
{
    const auto resolved = followFileAliases(projectPath);
    if (resolved.isEmpty())
        return {};
    const QFileInfo project(resolved);
    auto existing = project.canonicalFilePath();
    if (!existing.isEmpty())
        return existing;
    const auto parent = QFileInfo(project.path()).canonicalFilePath();
    return parent.isEmpty() ? QString{} : QDir(parent).filePath(project.fileName());
}

QString localProjectDirectory(const QString& projectPath)
{
    const auto physical = localProjectPath(projectPath);
    return physical.isEmpty() ? QString{} : QFileInfo(physical).path();
}

QString resolveLocalMediaPath(const QString& projectPath, const std::string& reference)
{
    auto path = QString::fromStdString(reference);
    if (path.isEmpty() || path.contains("!/") || path.contains("://") || path.startsWith(':'))
        return {};
    if (!QDir::isAbsolutePath(path))
    {
        const auto directory = localProjectDirectory(projectPath);
        if (directory.isEmpty())
            return {};
        path = directory + '/' + path;
    }
    return physicalLocalFilePath(std::move(path));
}

QString physicalLocalFilePath(QString path)
{
    path = followFileAliases(path);
    if (path.isEmpty())
        return {};
    auto existing = QFileInfo(path).canonicalFilePath();
    if (!existing.isEmpty())
        return existing;
    // Preserve the physical base even when a missing image is restored after its project directory
    // is removed. Resolve existing prefixes before normalizing '..', including directory aliases.
    const auto nativePath = toFilesystemPath(path);
    std::error_code error;
    static_cast<void>(std::filesystem::status(nativePath, error));
    // Some standard libraries discard a failing ancestor status in weakly_canonical. Missing files
    // are valid retained references; loops, inaccessible paths and non-directory ancestors are not.
    if (error && error != std::errc::no_such_file_or_directory)
        return {};
    error.clear();
    const auto normalized = std::filesystem::weakly_canonical(nativePath, error);
    return error ? QString{} : fromFilesystemPath(normalized);
}

namespace
{
std::atomic_bool& identitiesHidden()
{
    static std::atomic_bool instance{false};
    return instance;
}
} // namespace

void detail::hideFileIdentities(bool hide) noexcept
{
    identitiesHidden() = hide;
}

std::optional<QString> fileIdentityKey(std::uint64_t volume, std::uint64_t high, std::uint64_t low)
{
    if (volume == 0 || (high == 0 && low == 0) || identitiesHidden())
        return std::nullopt;
    return QStringLiteral("file:%1:%2%3")
        .arg(static_cast<qulonglong>(volume), 0, 16)
        .arg(static_cast<qulonglong>(high), 16, 16, QChar('0'))
        .arg(static_cast<qulonglong>(low), 16, 16, QChar('0'));
}

namespace
{
#ifdef Q_OS_WIN
std::optional<QString> handleIdentity(HANDLE handle)
{
    FILE_ID_INFO id{};
    BY_HANDLE_FILE_INFORMATION information{};
    // FileIdInfo holds ReFS's 128-bit ids; older file systems answer only the 64-bit index.
    if (GetFileInformationByHandleEx(handle, FileIdInfo, &id, sizeof(id)) != 0)
    {
        // FILE_ID_128 is a little-endian 128-bit value.
        const auto [low, high] = std::bit_cast<std::array<std::uint64_t, 2>>(id.FileId);
        return fileIdentityKey(id.VolumeSerialNumber, high, low);
    }
    if (GetFileInformationByHandle(handle, &information) != 0)
        return fileIdentityKey(
            information.dwVolumeSerialNumber, 0, (std::uint64_t{information.nFileIndexHigh} << 32U) | information.nFileIndexLow);
    return std::nullopt;
}

std::optional<LocalFileStamp> handleStamp(HANDLE handle)
{
    auto identity = handleIdentity(handle);
    FILE_BASIC_INFO basic{};
    FILE_STANDARD_INFO standard{};
    // A drive that does not keep a time gives zero for it.
    if (!identity || GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic)) == 0 ||
        GetFileInformationByHandleEx(handle, FileStandardInfo, &standard, sizeof(standard)) == 0 || standard.Directory != 0 ||
        basic.LastWriteTime.QuadPart == 0 || basic.ChangeTime.QuadPart == 0)
        return std::nullopt;
    return LocalFileStamp{.identity = *std::move(identity),
                          .size = standard.EndOfFile.QuadPart,
                          .modified = {basic.LastWriteTime.QuadPart, 0},
                          .changed = {basic.ChangeTime.QuadPart, 0}};
}

/// Asks about an existing file or directory without reading it. `canonical` must exist.
template <typename Question> auto askFile(const QString& canonical, const Question& question) -> decltype(question(HANDLE{}))
{
    // An extended path reaches names beyond MAX_PATH. Canonicalization comes first because the prefix disables
    // Win32 dot and parent normalization.
    auto native = QDir::toNativeSeparators(canonical);
    if (!native.startsWith(R"(\\?\)"))
        native = native.startsWith(R"(\\)") ? R"(\\?\UNC\)" + native.mid(2) : R"(\\?\)" + native;
    const auto file = toFilesystemPath(native);
    // No access rights are needed to read the id; backup semantics also opens a directory.
    const auto handle = CreateFileW(file.c_str(),
                                    0,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr,
                                    OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS,
                                    nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return std::nullopt;
    auto answer = question(handle);
    CloseHandle(handle);
    return answer;
}
#else
std::optional<LocalFileStamp> statusStamp(const struct stat& status)
{
    auto identity = fileIdentityKey(static_cast<std::uint64_t>(status.st_dev), 0, static_cast<std::uint64_t>(status.st_ino));
#ifdef Q_OS_DARWIN
    const std::array<qint64, 2> modified{status.st_mtimespec.tv_sec, status.st_mtimespec.tv_nsec};
    const std::array<qint64, 2> changed{status.st_ctimespec.tv_sec, status.st_ctimespec.tv_nsec};
#else
    const std::array<qint64, 2> modified{status.st_mtim.tv_sec, status.st_mtim.tv_nsec};
    const std::array<qint64, 2> changed{status.st_ctim.tv_sec, status.st_ctim.tv_nsec};
#endif
    // A drive that does not keep a time gives zero for it.
    constexpr std::array<qint64, 2> NONE{};
    if (!identity || !S_ISREG(status.st_mode) || modified == NONE || changed == NONE)
        return std::nullopt;
    return LocalFileStamp{.identity = *std::move(identity), .size = status.st_size, .modified = modified, .changed = changed};
}
#endif
} // namespace

std::optional<LocalFileStamp> localFileStamp(const QString& path)
{
#ifdef Q_OS_WIN
    const auto canonical = QFileInfo(path).canonicalFilePath();
    return canonical.isEmpty() ? std::nullopt : askFile(canonical, handleStamp);
#else
    struct stat status{};
    return ::stat(toFilesystemPath(path).c_str(), &status) == 0 ? statusStamp(status) : std::nullopt;
#endif
}

std::optional<LocalFileStamp> localFileStamp(const QFileDevice& open)
{
    const auto descriptor = open.handle();
    if (descriptor == -1)
        return std::nullopt;
#ifdef Q_OS_WIN
    // The handle belongs to the open file.
    const auto handle = std::bit_cast<HANDLE>(_get_osfhandle(descriptor));
    return handle == INVALID_HANDLE_VALUE ? std::nullopt : handleStamp(handle);
#else
    struct stat status{};
    return ::fstat(descriptor, &status) == 0 ? statusStamp(status) : std::nullopt;
#endif
}

bool isWriteError(int error)
{
#ifdef Q_OS_WIN
    constexpr std::array errors{ERROR_WRITE_FAULT,
                                ERROR_IO_DEVICE,
                                ERROR_CRC,
                                ERROR_DISK_FULL,
                                ERROR_HANDLE_DISK_FULL,
                                ERROR_DISK_QUOTA_EXCEEDED,
                                ERROR_LOST_WRITEBEHIND_DATA,
                                ERROR_UNEXP_NET_ERR,
                                ERROR_NETNAME_DELETED};
    return std::ranges::find(errors, static_cast<long>(error)) != errors.end();
#else
    return error == EIO || error == ENOSPC || error == EDQUOT;
#endif
}

bool syncLocalFile(QFileDevice& open)
{
    if (!open.flush())
        return false;
    const auto descriptor = open.handle();
    if (descriptor == -1)
        return true;
#ifdef Q_OS_WIN
    const auto handle = std::bit_cast<HANDLE>(_get_osfhandle(descriptor));
    return handle == INVALID_HANDLE_VALUE || FlushFileBuffers(handle) || !isWriteError(static_cast<int>(GetLastError()));
#else
    return ::fsync(descriptor) == 0 || !isWriteError(errno);
#endif
}

std::optional<QString> localFileIdentity(const QString& path)
{
    const auto canonical = QFileInfo(path).canonicalFilePath();
    if (canonical.isEmpty())
        return std::nullopt;
#ifdef Q_OS_WIN
    return askFile(canonical, handleIdentity);
#else
    struct stat status{};
    if (::stat(toFilesystemPath(canonical).c_str(), &status) != 0)
        return std::nullopt;
    return fileIdentityKey(static_cast<std::uint64_t>(status.st_dev), 0, static_cast<std::uint64_t>(status.st_ino));
#endif
}

std::optional<QString> localFileIdentity(const QFileDevice& open)
{
    const auto descriptor = open.handle();
    if (descriptor == -1)
        return std::nullopt;
#ifdef Q_OS_WIN
    // The handle belongs to the open file.
    const auto handle = std::bit_cast<HANDLE>(_get_osfhandle(descriptor));
    return handle == INVALID_HANDLE_VALUE ? std::nullopt : handleIdentity(handle);
#else
    struct stat status{};
    if (::fstat(descriptor, &status) != 0)
        return std::nullopt;
    return fileIdentityKey(static_cast<std::uint64_t>(status.st_dev), 0, static_cast<std::uint64_t>(status.st_ino));
#endif
}

namespace
{
/// What std::filesystem::equivalent says, or nothing for an error, as for a missing file.
std::optional<bool> fileSystemEquivalent(const QString& first, const QString& second)
{
    std::error_code error;
    bool equivalent = std::filesystem::equivalent(toFilesystemPath(first), toFilesystemPath(second), error);
#ifdef Q_OS_WIN
    if (error)
    {
        // Qt can open paths beyond MAX_PATH even when the standard-library identity query
        // needs an extended Windows path. Resolve existing paths before adding that prefix,
        // which disables ordinary Win32 dot/parent normalization.
        const auto extendedPath = [](const QString& path)
        {
            auto canonical = QDir::toNativeSeparators(QFileInfo(path).canonicalFilePath());
            if (canonical.isEmpty())
                return std::filesystem::path{};
            if (!canonical.startsWith(R"(\\?\)"))
                canonical = canonical.startsWith(R"(\\)") ? R"(\\?\UNC\)" + canonical.mid(2) : R"(\\?\)" + canonical;
            return toFilesystemPath(canonical);
        };
        const auto left = extendedPath(first);
        const auto right = extendedPath(second);
        if (!left.empty() && !right.empty())
        {
            error.clear();
            equivalent = std::filesystem::equivalent(left, right, error);
        }
    }
#endif
    return error ? std::nullopt : std::optional(equivalent || identitiesHidden());
}
} // namespace

std::optional<bool>
equivalentFiles(const std::optional<QString>& first, const std::optional<QString>& second, std::optional<bool> fileSystem)
{
    const bool identities = first && second;
    const bool match = identities && *first == *second;
    if (match || (identities && fileSystem == std::optional(true)))
        return true;
    return fileSystem == std::optional(false) ? fileSystem : std::nullopt;
}

std::optional<bool> equivalentLocalFiles(const QString& first, const QString& second)
{
    return equivalentFiles(localFileIdentity(first), localFileIdentity(second), fileSystemEquivalent(first, second));
}

bool sameLocalFile(const QString& first, const QString& second)
{
    // One identity for every comparison: Tracker tabsets key their files by it too.
    if (const auto left = localFileIdentity(first), right = localFileIdentity(second); left && right)
        return *left == *right;
    if (const auto equivalent = fileSystemEquivalent(first, second))
        return *equivalent;
    return QFileInfo(first).absoluteFilePath() == QFileInfo(second).absoluteFilePath();
}
} // namespace motrack
