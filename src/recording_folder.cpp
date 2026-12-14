#include "recording_folder.hpp"

#include "native_replacement_calls.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QStorageInfo>

#include <algorithm>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
// clang-format off
#include <qt_windows.h>
#include <aclapi.h>
// clang-format on
#include <cstddef>
#include <optional>
#include <span>
#else
#include <cerrno>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace motrack
{
namespace
{

constexpr int TRIES = 8;
// Qt writes less than this. A longer lock file is not one.
constexpr qint64 MAX_LOCK_FILE = qint64{16} * 1024;
constexpr qint64 DAY_SECONDS = qint64{24} * 60 * 60;
constexpr QLatin1StringView RECORDING("motrack-recording-");
constexpr QLatin1StringView TEMPORARY_ROOT("motrack-recordings-");

QString childPath(const QString& folder, const QString& name)
{
    return folder.endsWith('/') ? folder + name : folder + '/' + name;
}

QString randomName(QLatin1StringView start)
{
    const auto random = QRandomGenerator::system()->generate64() & 0xFFFF'FFFF'FFFFU;
    return start + QString::number(random, 16).rightJustified(12, '0');
}

bool isOwnName(const QString& name, QLatin1StringView start)
{
    static const QRegularExpression random(QStringLiteral("\\A[0-9a-f]{12}\\z"));
    return name.startsWith(start) && random.match(name.sliced(start.size())).hasMatch();
}

/// Whether the system clearly says that nothing has this name. Qt also says "no" if the system could not say it.
bool isMissing(const QString& path)
{
#ifdef Q_OS_WIN
    return GetFileAttributesW(qUtf16Printable(QDir::toNativeSeparators(path))) == INVALID_FILE_ATTRIBUTES &&
           GetLastError() == ERROR_FILE_NOT_FOUND;
#else
    struct stat status{};
    return ::lstat(QFile::encodeName(path).constData(), &status) != 0 && errno == ENOENT;
#endif
}

enum class LockFileState : std::uint8_t
{
    Missing,
    Complete,
    Damaged,
    Unreadable
};

struct LockFileText
{
    LockFileState state = LockFileState::Unreadable;
    QByteArray text;
};

/// Qt can take over a lock file that was cut short, although its owner may still run. So its process, program and computer
/// must be there.
bool isComplete(const QByteArray& text)
{
    const auto lines = text.split('\n');
    return text.size() <= MAX_LOCK_FILE && lines.size() > 3 && lines.at(0).toLongLong() > 0 && !lines.at(1).trimmed().isEmpty() &&
           !lines.at(2).trimmed().isEmpty();
}

LockFileText readLockFile(const QString& path)
{
    if (isMissing(path))
        return {.state = LockFileState::Missing, .text = {}};
    const QFileInfo info(path);
    QFile file(path);
    if (info.isSymLink() || info.isJunction() || !info.isFile() || !file.open(QIODevice::ReadOnly))
        return {};
    auto text = file.read(MAX_LOCK_FILE + 1);
    if (file.error() != QFileDevice::NoError)
        return {};
    return {.state = isComplete(text) ? LockFileState::Complete : LockFileState::Damaged, .text = std::move(text)};
}

#ifdef Q_OS_WIN

HANDLE native(std::intptr_t handle)
{
    return reinterpret_cast<HANDLE>(handle); // NOLINT(performance-no-int-to-ptr): a handle is one.
}

FolderProblem problem(DWORD error)
{
    switch (error)
    {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
        return FolderProblem::Missing;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:
        return FolderProblem::Exists;
    default:
        return FolderProblem::Failed;
    }
}

using Sid = std::vector<std::byte>;

Sid copyOf(PSID sid)
{
    const auto bytes = std::span(static_cast<const std::byte*>(sid), GetLengthSid(sid));
    return {bytes.begin(), bytes.end()};
}

/// Empty if the system does not know it.
Sid knownSid(WELL_KNOWN_SID_TYPE type)
{
    Sid sid(SECURITY_MAX_SID_SIZE);
    auto size = static_cast<DWORD>(sid.size());
    if (!CreateWellKnownSid(type, nullptr, sid.data(), &size))
        return {};
    sid.resize(size);
    return sid;
}

/// Empty if the system does not say it.
Sid currentUser()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return {};
    alignas(TOKEN_USER) std::array<std::byte, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> user{};
    DWORD size = 0;
    const bool known = GetTokenInformation(token, TokenUser, user.data(), static_cast<DWORD>(user.size()), &size) != 0;
    CloseHandle(token);
    return known ? copyOf(reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid) : Sid{};
}

struct Access
{
    Sid owner;
    std::vector<Sid> writers; ///< Everybody with an entry that allows any change.
};

std::optional<Access> accessOf(HANDLE folder)
{
    PSID owner = nullptr;
    PACL list = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (GetSecurityInfo(
            folder, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &list, nullptr, &descriptor) !=
        ERROR_SUCCESS)
        return std::nullopt;
    const std::unique_ptr<void, decltype(&LocalFree)> freeing(descriptor, &LocalFree);
    if (!owner || !list) // Without a list, everybody may do everything.
        return std::nullopt;
    Access access{.owner = copyOf(owner), .writers = {}};
    constexpr DWORD CHANGES =
        FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL;
    for (DWORD index = 0; index < list->AceCount; ++index)
    {
        void* entry = nullptr;
        if (!GetAce(list, index, &entry))
            return std::nullopt;
        const auto type = static_cast<const ACE_HEADER*>(entry)->AceType;
        if (type == ACCESS_DENIED_ACE_TYPE)
            continue;
        if (type != ACCESS_ALLOWED_ACE_TYPE) // One with conditions. Nobody can say what it allows.
            return std::nullopt;
        auto* allowed = static_cast<ACCESS_ALLOWED_ACE*>(entry);
        if ((allowed->Mask & CHANGES) != 0)
            access.writers.push_back(copyOf(&allowed->SidStart));
    }
    return access;
}

#else

int native(std::intptr_t handle)
{
    return static_cast<int>(handle);
}

FolderProblem problem(int error)
{
    switch (error)
    {
    case ENOENT:
        return FolderProblem::Missing;
    case EEXIST:
        return FolderProblem::Exists;
    case ENOTDIR: // Also for a link to a folder, on Linux and macOS.
    case ELOOP:
        return FolderProblem::Unsafe;
    default:
        return FolderProblem::Failed;
    }
}

#endif

bool isUnchanged(const QFileInfo& info, const QDateTime& now)
{
    const auto modified = info.lastModified();
    const auto changed = info.metadataChangeTime();
    return modified.isValid() && modified.secsTo(now) >= DAY_SECONDS && (!changed.isValid() || changed.secsTo(now) >= DAY_SECONDS);
}

/// Whether the damaged lock file of this folder is certainly gone now. Nobody may be using it: an owner that is still writing it has
/// it open, and its folder is new.
bool removeDamagedLock(const QString& folder, const QDateTime& now)
{
    const auto path = folder + QStringLiteral(".lock");
#ifdef Q_OS_WIN
    // The folder itself cannot be locked here, so a second lock file keeps two programs apart. That one is never repaired.
    const auto secondPath = folder + QStringLiteral(".repair.lock");
    const auto second = readLockFile(secondPath).state;
    if (second != LockFileState::Missing && second != LockFileState::Complete)
        return false;
    QLockFile repair(secondPath);
    repair.setStaleLockTime(0);
    if (!repair.tryLock(0))
        return false;
#endif
    auto& calls = detail::systemReplacementCalls();
    auto file = calls.openOwn(path, detail::OwnAccess::Alone);
    if (!file)
        return false;
    const auto text = (*file)->read(MAX_LOCK_FILE + 1);
    if ((*file)->error() != QFileDevice::NoError || isComplete(text))
        return false;
    if (!isUnchanged(QFileInfo(path), now) || !isUnchangedForADay(folder, now))
        return false;
    const auto removed = calls.remove(**file, path);
    file->reset(); // On Windows, it is only gone now.
    return removed.done() && isMissing(path);
}

} // namespace

OpenFolder::OpenFolder(std::intptr_t handle, QString path) noexcept : m_Handle(handle), m_Path(std::move(path))
{}

OpenFolder::OpenFolder(OpenFolder&& other) noexcept : m_Handle(std::exchange(other.m_Handle, -1)), m_Path(std::move(other.m_Path))
{}

OpenFolder& OpenFolder::operator=(OpenFolder&& other) noexcept
{
    if (this != &other)
    {
        close();
        m_Handle = std::exchange(other.m_Handle, -1);
        m_Path = std::move(other.m_Path);
    }
    return *this;
}

OpenFolder::~OpenFolder()
{
    close();
}

std::expected<OpenFolder, FolderProblem> OpenFolder::base(const QString& path)
{
    // Otherwise it would depend on the folder in which the program was started.
    const auto real = QDir::isAbsolutePath(path) ? QFileInfo(path).canonicalFilePath() : QString();
    if (real.isEmpty())
        return std::unexpected(FolderProblem::Failed);
    return open(nullptr, {}, real);
}

std::expected<OpenFolder, FolderProblem> OpenFolder::child(const QString& name) const
{
    return open(this, name, childPath(m_Path, name));
}

#ifdef Q_OS_WIN

void OpenFolder::close() noexcept
{
    if (m_Handle != -1)
        CloseHandle(native(std::exchange(m_Handle, -1)));
}

std::expected<OpenFolder, FolderProblem> OpenFolder::open(const OpenFolder* /*parent*/, const QString& /*name*/, const QString& path)
{
    // Without sharing deletion, nobody can move or delete this folder, so the paths below it stay valid too. A right to read
    // is needed for that: Windows does not check sharing for attributes alone.
    auto* handle = CreateFileW(qUtf16Printable(QDir::toNativeSeparators(path)),
                               FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | READ_CONTROL,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr,
                               OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                               nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return std::unexpected(problem(GetLastError()));
    OpenFolder folder(reinterpret_cast<std::intptr_t>(handle), path);
    FILE_ATTRIBUTE_TAG_INFO info{};
    if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &info, sizeof(info)))
        return std::unexpected(FolderProblem::Failed);
    if ((info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 || (info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
        return std::unexpected(FolderProblem::Unsafe);
    return folder;
}

std::expected<OpenFolder, FolderProblem> OpenFolder::makeChild(const QString& name) const
{
    if (!CreateDirectoryW(qUtf16Printable(QDir::toNativeSeparators(childPath(m_Path, name))), nullptr))
        return std::unexpected(problem(GetLastError()));
    return child(name);
}

bool OpenFolder::isPrivate(const OpenFolder& base) const
{
    const auto user = currentUser();
    const auto administrators = knownSid(WinBuiltinAdministratorsSid);
    const auto here = accessOf(native(m_Handle));
    const auto there = accessOf(native(base.m_Handle));
    if (user.empty() || administrators.empty() || !here || !there)
        return false;
    // A program that runs as administrator makes folders that belong to the group of administrators.
    if (here->owner != user && here->owner != administrators)
        return false;
    const std::array trusted{user, administrators, knownSid(WinLocalSystemSid), knownSid(WinCreatorOwnerSid)};
    return std::ranges::all_of(here->writers,
                               [&](const Sid& writer)
                               { return std::ranges::contains(trusted, writer) || std::ranges::contains(there->writers, writer); });
}

OpenFolder::Identity OpenFolder::identity() const
{
    FILE_ID_INFO info{};
    if (!GetFileInformationByHandleEx(native(m_Handle), FileIdInfo, &info, sizeof(info)))
        return {};
    Identity identity{info.VolumeSerialNumber};
    std::ranges::copy(std::as_bytes(std::span(info.FileId.Identifier)),
                      std::as_writable_bytes(std::span(identity)).subspan<sizeof(std::uint64_t)>().begin());
    return identity;
}

OpenFolder::Lock OpenFolder::lock() // NOLINT(readability-convert-member-functions-to-static): it is not static elsewhere.
{
    return Lock::Taken;
}

#else

void OpenFolder::close() noexcept
{
    if (m_Handle != -1)
        ::close(native(std::exchange(m_Handle, -1)));
}

std::expected<OpenFolder, FolderProblem> OpenFolder::open(const OpenFolder* parent, const QString& name, const QString& path)
{
    const auto where = QFile::encodeName(parent ? name : path);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): the system's own function.
    const int handle =
        ::openat(parent ? native(parent->m_Handle) : AT_FDCWD, where.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (handle < 0)
        return std::unexpected(problem(errno));
    return OpenFolder(handle, path);
}

std::expected<OpenFolder, FolderProblem> OpenFolder::makeChild(const QString& name) const
{
    if (::mkdirat(native(m_Handle), QFile::encodeName(name).constData(), S_IRWXU) != 0)
        return std::unexpected(problem(errno));
    return child(name);
}

bool OpenFolder::isPrivate(const OpenFolder& /*base*/) const
{
    struct stat status{};
    return ::fstat(native(m_Handle), &status) == 0 && status.st_uid == ::geteuid() && (status.st_mode & (S_IWGRP | S_IWOTH)) == 0;
}

OpenFolder::Identity OpenFolder::identity() const
{
    struct stat status{};
    if (::fstat(native(m_Handle), &status) != 0)
        return {};
    return {static_cast<std::uint64_t>(status.st_dev), static_cast<std::uint64_t>(status.st_ino), 1};
}

OpenFolder::Lock OpenFolder::lock()
{
    int status = 0;
    do
        status = ::flock(native(m_Handle), LOCK_EX | LOCK_NB);
    while (status != 0 && errno == EINTR);
    if (status == 0)
        return Lock::Taken;
    if (errno == EWOULDBLOCK)
        return Lock::Busy;
    const bool notSupported = errno == ENOTSUP || errno == EOPNOTSUPP || errno == ENOSYS; // NOLINT(misc-redundant-expression)
    return notSupported ? Lock::NotSupported : Lock::Failed;
}

#endif

bool OpenFolder::removeEmpty()
{
    if (!stillNamed())
        return false;
#ifdef Q_OS_WIN
    close(); // Windows does not delete it while it is open like this. The system only deletes an empty one.
    return RemoveDirectoryW(qUtf16Printable(QDir::toNativeSeparators(m_Path))) != 0;
#else
    return ::rmdir(QFile::encodeName(m_Path).constData()) == 0;
#endif
}

bool OpenFolder::stillNamed() const
{
    const auto now = open(nullptr, {}, m_Path);
    const auto here = identity();
    return now && here != Identity{} && now->identity() == here;
}

std::expected<RecordingRoot, FolderProblem> ownRecordingRoot(const QString& dataFolder)
{
    const auto base = OpenFolder::base(dataFolder);
    if (!base)
        return std::unexpected(base.error());
    const auto step = [&base](const OpenFolder& parent, const QString& name) -> std::expected<OpenFolder, FolderProblem>
    {
        auto folder = parent.makeChild(name);
        if (!folder && folder.error() == FolderProblem::Exists)
            folder = parent.child(name);
        if (folder && !folder->isPrivate(*base))
            return std::unexpected(FolderProblem::Unsafe);
        return folder;
    };
    const auto product = step(*base, QStringLiteral("MoTrack"));
    if (!product)
        return std::unexpected(product.error());
    auto recordings = step(*product, QStringLiteral("recordings"));
    if (!recordings)
        return std::unexpected(recordings.error());
    return RecordingRoot{.folder = std::move(*recordings), .place = RecordingPlace::Own};
}

namespace
{

std::vector<RecordingRoot> temporaryRoots(const OpenFolder& base)
{
    std::vector<RecordingRoot> found;
    for (const auto& name :
         QDir(base.path()).entryList({TEMPORARY_ROOT + QStringLiteral("*")}, QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name))
    {
        if (!isOwnName(name, TEMPORARY_ROOT))
            continue;
        if (auto folder = base.child(name); folder && folder->isPrivate(base))
            found.push_back({.folder = std::move(*folder), .place = RecordingPlace::Temporary});
    }
    return found;
}

} // namespace

std::expected<RecordingRoot, FolderProblem> temporaryRecordingRoot(const QString& temporaryFolder)
{
    const auto base = OpenFolder::base(temporaryFolder);
    if (!base)
        return std::unexpected(base.error());
    if (auto found = temporaryRoots(*base); !found.empty())
        return std::move(found.front());
    auto problem = FolderProblem::Exists;
    for (int attempt = 0; attempt < TRIES && problem == FolderProblem::Exists; ++attempt)
    {
        auto made = base->makeChild(randomName(TEMPORARY_ROOT));
        if (made && made->isPrivate(*base))
            return RecordingRoot{.folder = std::move(*made), .place = RecordingPlace::Temporary};
        problem = made ? FolderProblem::Unsafe : made.error();
    }
    return std::unexpected(problem);
}

qint64 freeSpaceOf(const QString& folder)
{
    const QStorageInfo drive(folder);
    // Some drives answer with 0 for everything, because they do not know it.
    return drive.isValid() && drive.isReady() && drive.bytesTotal() > 0 ? drive.bytesAvailable() : -1;
}

RecordingBases standardRecordingBases()
{
    const auto data = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (QDir::isAbsolutePath(data))
        QDir().mkpath(data); // A new account on Linux does not have it yet.
    return {.data = data, .temporary = QDir::tempPath()};
}

std::expected<RecordingRoot, FolderProblem> recordingRoot(const RecordingBases& bases)
{
    auto own = ownRecordingRoot(bases.data);
    return own ? std::move(own) : temporaryRecordingRoot(bases.temporary);
}

std::vector<RecordingRoot> existingRecordingRoots(const RecordingBases& bases)
{
    std::vector<RecordingRoot> roots;
    if (const auto temporary = OpenFolder::base(bases.temporary))
        roots = temporaryRoots(*temporary);
    const auto data = OpenFolder::base(bases.data);
    const auto product = data ? data->child(QStringLiteral("MoTrack")) : std::unexpected(data.error());
    auto own =
        product && product->isPrivate(*data) ? product->child(QStringLiteral("recordings")) : std::unexpected(FolderProblem::Missing);
    if (own && own->isPrivate(*data))
        roots.insert(roots.begin(), {.folder = std::move(*own), .place = RecordingPlace::Own});
    return roots;
}

LockedRecording::LockedRecording(
    OpenFolder folder, std::unique_ptr<QLockFile> lockFile, QByteArray lockText, bool folderLocked, bool hadLockFile)
    : m_Folder(std::move(folder)), m_LockFile(std::move(lockFile)), m_LockText(std::move(lockText)), m_FolderLocked(folderLocked),
      m_HadLockFile(hadLockFile)
{}

std::expected<LockedRecording, FolderProblem> LockedRecording::lock(OpenFolder folder, bool isNew, const QDateTime& now)
{
    const auto locked = folder.lock();
    if (locked == OpenFolder::Lock::Busy)
        return std::unexpected(FolderProblem::Busy);
    if (locked == OpenFolder::Lock::Failed || !folder.stillNamed())
        return std::unexpected(FolderProblem::Failed);
    const auto path = folder.path() + QStringLiteral(".lock");
    const auto before = readLockFile(path);
    const bool damaged = before.state == LockFileState::Damaged;
    if (damaged && (isNew || locked != OpenFolder::Lock::Taken || !removeDamagedLock(folder.path(), now)))
        return std::unexpected(FolderProblem::Damaged);
    if (before.state == LockFileState::Unreadable)
        return std::unexpected(FolderProblem::Failed);
    if (isNew && before.state != LockFileState::Missing)
        return std::unexpected(FolderProblem::Busy);
    auto file = std::make_unique<QLockFile>(path);
    file->setStaleLockTime(0); // Its age alone never frees it, only the certain end of its process.
    if (!file->tryLock(0))
        return std::unexpected(file->error() == QLockFile::LockFailedError ? FolderProblem::Busy : FolderProblem::Failed);
    auto after = readLockFile(path);
    if (after.state != LockFileState::Complete)
        return std::unexpected(FolderProblem::Failed);
    LockedRecording result(std::move(folder),
                           std::move(file),
                           std::move(after.text),
                           locked == OpenFolder::Lock::Taken,
                           before.state == LockFileState::Complete);
    result.m_WasRepaired = damaged;
    return result;
}

bool canMakeFolders(const RecordingRoot& root)
{
    auto folder = root.folder.makeChild(randomName(RECORDING));
    if (folder)
        static_cast<void>(folder->removeEmpty()); // Otherwise, a search removes it after a day.
    return folder.has_value();
}

std::expected<LockedRecording, FolderProblem> LockedRecording::create(const RecordingRoot& root)
{
    auto problem = FolderProblem::Failed;
    for (int attempt = 0, failures = 0; attempt < TRIES && failures < 2; ++attempt)
    {
        auto folder = root.folder.makeChild(randomName(RECORDING));
        if (!folder && folder.error() != FolderProblem::Exists)
            return std::unexpected(folder.error());
        if (!folder)
            continue;
        auto locked = lock(std::move(*folder), true, {});
        if (locked)
            return locked;
        // The empty folder stays. Without its locks, it could be another program's by now.
        problem = locked.error();
        if (problem != FolderProblem::Busy)
            ++failures;
    }
    return std::unexpected(problem);
}

std::expected<LockedRecording, FolderProblem>
LockedRecording::leftover(const RecordingRoot& root, const QString& name, const QDateTime& now)
{
    if (!isRecordingFolderName(name))
        return std::unexpected(FolderProblem::Unsafe);
    auto folder = root.folder.child(name);
    if (!folder)
        return std::unexpected(folder.error());
    if (!folder->isPrivate(root.folder))
        return std::unexpected(FolderProblem::Unsafe);
    return lock(std::move(*folder), false, now);
}

bool LockedRecording::isInUse(const RecordingRoot& root, const QString& name)
{
#ifdef Q_OS_WIN
    // The folder itself cannot be locked here, but its owner has the lock file open.
    const auto file = detail::systemReplacementCalls().openOwn(root.folder.path() + QLatin1Char('/') + name + QStringLiteral(".lock"),
                                                               detail::OwnAccess::Alone);
    return !file && file.error().result == detail::CallResult::Blocked;
#else
    auto folder = root.folder.child(name);
    return folder && folder->lock() == OpenFolder::Lock::Busy;
#endif
}

bool LockedRecording::stillOurs() const
{
    if (!m_LockFile || !m_LockFile->isLocked() || !m_Folder.stillNamed())
        return false;
    const auto now = readLockFile(m_Folder.path() + QStringLiteral(".lock"));
    return now.state == LockFileState::Complete && now.text == m_LockText;
}

bool LockedRecording::removeEmptyFolder()
{
    return stillOurs() && m_Folder.removeEmpty();
}

bool isUnchangedForADay(const QString& folder, const QDateTime& now)
{
    return isUnchanged(QFileInfo(folder), now) &&
           std::ranges::all_of(QDir(folder).entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot),
                               [&now](const QFileInfo& entry) { return isUnchanged(entry, now); });
}

bool isRecordingFolderName(const QString& name)
{
    return isOwnName(name, RECORDING);
}

} // namespace motrack
