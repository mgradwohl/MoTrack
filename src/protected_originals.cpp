#include "protected_originals.hpp"

#include "local_media_path.hpp"
#include "native_container.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <array>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>

namespace motrack
{
namespace
{

struct Registry
{
    std::mutex mutex;
    std::vector<std::weak_ptr<const ProtectedOriginal>> originals;
};

Registry& registry()
{
    // Never destroyed: a worker can still end its last copy, or check a path, while the program exits.
    [[clang::no_destroy]] static Registry instance;
    return instance;
}

/// Shared by writers from their last check until they have replaced the file, and exclusive while a file is listed.
std::shared_mutex& replacements()
{
    [[clang::no_destroy]] static std::shared_mutex instance;
    return instance;
}

std::atomic<detail::ProtectionObserver>& observer()
{
    static std::atomic<detail::ProtectionObserver> instance{nullptr};
    return instance;
}

void observe(detail::ProtectionStep step, const QString& path)
{
    if (const auto report = observer().load())
    {
        report(step, path);
    }
}

/// Adds a file to the list. The list holds no copy of its own.
void list(const std::shared_ptr<const ProtectedOriginal>& original)
{
    auto& [mutex, originals] = registry();
    const std::scoped_lock lock(mutex);
    std::erase_if(originals, [](const auto& known) { return known.expired(); });
    originals.push_back(original);
}

/// The files that are protected now. The copies keep them protected while the caller looks at the file system, which
/// happens without the lock because a network drive can take long to answer.
std::vector<std::shared_ptr<const ProtectedOriginal>> protectedNow()
{
    auto& [mutex, originals] = registry();
    const std::scoped_lock lock(mutex);
    std::erase_if(originals, [](const auto& original) { return original.expired(); });
    std::vector<std::shared_ptr<const ProtectedOriginal>> result;
    result.reserve(originals.size());
    for (const auto& original : originals)
    {
        if (auto held = original.lock())
        {
            result.push_back(std::move(held));
        }
    }
    return result;
}

bool isCancelled(const std::atomic_bool* cancelled)
{
    return cancelled != nullptr && cancelled->load();
}

bool present(const QString& path)
{
    const QFileInfo info(path);
    return info.exists() || info.isSymLink();
}

/// A destination and what is known about it, for all protected files. Its contents are read at most once.
class Destination
{
  public:
    Destination(QString path, const std::atomic_bool* cancelled)
        : m_Path(std::move(path)), m_Cancelled(cancelled), m_Exists(present(m_Path)),
          m_Identity(m_Exists ? localFileIdentity(m_Path) : std::nullopt)
    {}

    [[nodiscard]] DestinationCheck check(const ProtectedOriginal& original)
    {
        detail::DestinationFacts facts{.samePlace = m_Path == original.physicalPath,
                                       .exists = m_Exists,
                                       .originalInPlace = present(original.physicalPath),
                                       .couldBeSamePlace = detail::couldBeOnePlace(m_Path, original.physicalPath),
                                       .sameIdentity = m_Identity && m_Identity == original.identity,
                                       .reading = !original.contents && !original.native};
        // Ask for nothing that cannot change the answer: each question can be slow.
        if (!facts.samePlace && m_Exists && !facts.sameIdentity)
        {
            if (facts.originalInPlace)
            {
                facts.sameAsInPlace = isFile(original.physicalPath, original.isNative);
            }
            if (facts.sameAsInPlace != std::optional(true))
            {
                facts.sameContents = original.contents ? holds(*original.contents)
                                     : original.native ? holds(*original.native, original.archivesCanBeUnread)
                                                       : std::nullopt;
            }
        }
        return detail::checkDestination(facts);
    }

    [[nodiscard]] DestinationCheck checkOpened(const ProtectedOriginal& opened, const std::optional<LocalFileStamp>& written)
    {
        detail::DestinationFacts facts{.samePlace = m_Path == opened.physicalPath,
                                       .exists = m_Exists,
                                       .originalInPlace = present(opened.physicalPath),
                                       .couldBeSamePlace = detail::couldBeOnePlace(m_Path, opened.physicalPath)};
        if (facts.samePlace || !m_Exists)
        {
            return detail::checkDestination(facts);
        }
        if (facts.originalInPlace)
        {
            facts.sameAsInPlace = isFile(opened.physicalPath, opened.isNative);
        }
        const bool elsewhere = !facts.originalInPlace || facts.sameAsInPlace == std::optional(false);
        if (elsewhere && written && localFileStamp(m_Path) == written)
        {
            return DestinationCheck::Different;
        }
        facts.sameContents = opened.contents ? holds(*opened.contents)
                             : opened.native ? holds(*opened.native, opened.archivesCanBeUnread)
                                             : std::nullopt;
        const bool ownFile = written && m_Identity == written->identity;
        if (elsewhere && !ownFile && m_Identity && m_Identity == opened.identity)
        {
            return facts.sameContents == std::optional(true) ? DestinationCheck::Protected : DestinationCheck::Unknown;
        }
        const auto result = detail::checkDestination(facts);
        const bool copy =
            result == DestinationCheck::SameContents && facts.sameAsInPlace == std::optional(false) &&
            (opened.native ? same(*opened.native, readNativeContents(opened.physicalPath, m_Cancelled), opened.archivesCanBeUnread) ==
                                 std::optional(true)
                           : readFileContents(opened.physicalPath, m_Cancelled) == opened.contents);
        return copy ? DestinationCheck::Different : result;
    }

  private:
    /// Whether the destination is the file at `path` now. Where the file system cannot say, different contents can. With
    /// `isNative`, the place belongs to a version-8 file, so the media is read only if neither file is one now.
    [[nodiscard]] std::optional<bool> isFile(const QString& path, bool isNative)
    {
        if (const auto same = equivalentLocalFiles(m_Path, path))
        {
            return same;
        }
        const QFileInfo here(m_Path);
        const QFileInfo there(path);
        if (!here.isFile() || !there.isFile())
        {
            return std::nullopt;
        }
        if (here.size() != there.size())
        {
            return false;
        }
        if (isNative)
        {
            const auto compared = detail::compareNative(native(), readNativeContents(path, m_Cancelled));
            if (compared != detail::NativeComparison::NoContainer)
            {
                return compared == detail::NativeComparison::Different ? std::optional(false) : std::nullopt;
            }
        }
        const auto other = readFileContents(path, m_Cancelled);
        const auto& own = contents();
        return own && other && *own != *other ? std::optional(false) : std::nullopt;
    }

    [[nodiscard]] std::optional<bool> holds(const FileContents& expected)
    {
        const QFileInfo info(m_Path);
        if (!info.isFile() || isCancelled(m_Cancelled))
        {
            return std::nullopt;
        }
        if (info.size() != expected.size)
        {
            return false;
        }
        const auto& own = contents();
        return own ? std::optional(*own == expected) : std::nullopt;
    }

    [[nodiscard]] std::optional<bool> holds(const NativeContents& expected, bool archivesCanBeUnread)
    {
        const QFileInfo info(m_Path);
        if (!info.isFile() || isCancelled(m_Cancelled))
        {
            return std::nullopt;
        }
        if (info.size() != expected.size)
        {
            return false;
        }
        return same(expected, native(), archivesCanBeUnread);
    }

    [[nodiscard]] static std::optional<bool> same(const NativeContents& expected, const NativeReading& found, bool archivesCanBeUnread)
    {
        const auto compared = detail::compareNative(expected, found);
        if (compared == detail::NativeComparison::NoAnswer)
        {
            return std::nullopt;
        }
        return compared == detail::NativeComparison::Same ||
               (archivesCanBeUnread && found && matchNativeContents(expected, *found) != NativeMatch::Different);
    }

    [[nodiscard]] const NativeReading& native()
    {
        if (!m_Native)
        {
            m_Native = readNativeContents(m_Path, m_Cancelled);
        }
        return *m_Native;
    }

    [[nodiscard]] const std::optional<FileContents>& contents()
    {
        if (!m_Read)
        {
            m_Contents = readFileContents(m_Path, m_Cancelled);
            m_Read = true;
        }
        return m_Contents;
    }

    QString m_Path;
    const std::atomic_bool* m_Cancelled;
    bool m_Exists;
    std::optional<QString> m_Identity;
    std::optional<FileContents> m_Contents;
    bool m_Read = false;
    std::optional<NativeReading> m_Native;
};

const char* refusal(DestinationCheck reason)
{
    switch (reason)
    {
    case DestinationCheck::Protected:
        return "This file is the original of a damaged project that is open. Choose another name or folder.";
    case DestinationCheck::SameContents:
        return "This file has the same contents as the original of a damaged project that is open. Choose another name or folder.";
    case DestinationCheck::Reading:
        return "MoTrack is still reading a damaged project. Try again in a moment.";
    case DestinationCheck::Unknown:
    case DestinationCheck::Different:
        break;
    }
    return "This file could be the original of a damaged project that is open. Choose another name or folder.";
}

} // namespace

std::optional<FileContents> readFileContents(const QString& path, const std::atomic_bool* cancelled, std::optional<LocalFileStamp>* stamp)
{
    constexpr qsizetype BLOCK_BYTES = qsizetype{64} * 1024;
    QFile input(path);
    // A folder or a device is no project, and reading one could never end.
    if (!QFileInfo(path).isFile() || !input.open(QIODevice::ReadOnly))
    {
        return std::nullopt;
    }
    observe(detail::ProtectionStep::Reading, path);
    const auto before = stamp ? localFileStamp(input) : std::nullopt;
    const auto size = input.size();
    QCryptographicHash hash(QCryptographicHash::Sha256);
    std::vector<char> buffer(static_cast<std::size_t>(BLOCK_BYTES));
    qint64 total = 0;
    while (!isCancelled(cancelled))
    {
        const auto count = input.read(buffer.data(), BLOCK_BYTES);
        if (count < 0 || count > size - total)
        {
            return std::nullopt;
        }
        if (count == 0)
        {
            if (stamp)
                *stamp = before == localFileStamp(input) ? before : std::nullopt;
            return total == size ? std::optional(FileContents{.size = size, .sha256 = hash.result()}) : std::nullopt;
        }
        hash.addData(QByteArrayView(buffer.data(), count));
        total += count;
    }
    return std::nullopt;
}

bool detail::couldBeOnePlace(const QString& first, const QString& second)
{
    return first.normalized(QString::NormalizationForm_C).compare(second.normalized(QString::NormalizationForm_C), Qt::CaseInsensitive) ==
           0;
}

QString detail::filePlace(const QString& path)
{
    return QDir::fromNativeSeparators(physicalLocalFilePath(path));
}

namespace
{
/// Lists the file, and then lets `read` fill in what it holds. False means that it could not be read.
std::shared_ptr<const ProtectedOriginal>
protectFile(const QString& path, bool isNative, const std::atomic_bool* cancelled, const std::function<bool(ProtectedOriginal&)>& read)
{
    const auto physical = detail::filePlace(path);
    if (physical.isEmpty() || !QFileInfo(physical).isFile())
    {
        throw ProjectError("The damaged project file could not be read again.");
    }
    // Listed before it is read. Both entries are listed when the first one ends, and it also ends with any error.
    const auto claim = std::make_shared<const ProtectedOriginal>(ProtectedOriginal{.physicalPath = physical,
                                                                                   .contents = std::nullopt,
                                                                                   .native = std::nullopt,
                                                                                   .isNative = isNative,
                                                                                   .identity = localFileIdentity(physical)});
    {
        const std::unique_lock waitForReplacements(replacements());
        list(claim);
    }
    observe(detail::ProtectionStep::Listed, physical);
    auto original = std::make_shared<ProtectedOriginal>(*claim);
    const bool known = read(*original);
    if (isCancelled(cancelled))
    {
        throw DestinationCheckCancelled();
    }
    // Another program can replace the file at any time, and its identity then usually changes.
    if (!known || localFileIdentity(physical) != claim->identity)
    {
        throw ProjectError("The damaged project file could not be read again.");
    }
    list(original);
    return original;
}
} // namespace

std::shared_ptr<const ProtectedOriginal> protectOriginal(const QString& path, const std::atomic_bool* cancelled)
{
    return protectFile(path,
                       false,
                       cancelled,
                       [&](ProtectedOriginal& original)
                       {
                           original.contents = readFileContents(original.physicalPath, cancelled);
                           return original.contents.has_value();
                       });
}

std::shared_ptr<const ProtectedOriginal>
protectNativeFile(const QString& path, const NativeContents& opened, const std::atomic_bool* cancelled)
{
    return protectFile(path,
                       true,
                       cancelled,
                       [&](ProtectedOriginal& original)
                       {
                           const auto now = readNativeContents(original.physicalPath, cancelled);
                           if (!now && now.error() == NativeContentsFailure::NoAnswer)
                           {
                               return false;
                           }
                           // An archive that was not read before says nothing. So it is no proof of a change.
                           if (!now || matchNativeContents(opened, *now) == NativeMatch::Different)
                           {
                               throw ContainerReadError("This project file changed after it was opened. Open it again.");
                           }
                           original.native = *now;
                           return true;
                       });
}

std::shared_ptr<const ProtectedOriginal> protectKnownFile(const QString& place, const NativeContents& contents)
{
    auto original = std::make_shared<const ProtectedOriginal>(ProtectedOriginal{.physicalPath = place,
                                                                                .contents = std::nullopt,
                                                                                .native = contents,
                                                                                .isNative = true,
                                                                                .archivesCanBeUnread = true,
                                                                                .identity = std::nullopt});
    const std::unique_lock waitForReplacements(replacements());
    list(original);
    return original;
}

detail::NativeComparison detail::compareNative(const NativeReading& first, const NativeReading& second)
{
    const auto unanswered = [](const NativeReading& reading)
    {
        return !reading && reading.error() == NativeContentsFailure::NoAnswer;
    };
    if (unanswered(first) || unanswered(second))
    {
        return NativeComparison::NoAnswer;
    }
    if (!first && !second)
    {
        return NativeComparison::NoContainer;
    }
    // The same bytes are always refused in the same way, so a file of another kind has other bytes.
    return first == second ? NativeComparison::Same : NativeComparison::Different;
}

DestinationCheck detail::checkDestination(const DestinationFacts& facts) noexcept
{
    if (facts.samePlace)
    {
        return DestinationCheck::Protected;
    }
    if (!facts.exists)
    {
        // Nothing is replaced, but the original's own place stays free for it.
        return !facts.originalInPlace && facts.couldBeSamePlace ? DestinationCheck::Protected : DestinationCheck::Different;
    }
    if (facts.sameIdentity || facts.sameAsInPlace == std::optional(true))
    {
        return DestinationCheck::Protected;
    }
    if (facts.sameContents == std::optional(true))
    {
        return DestinationCheck::SameContents;
    }
    // Only other contents prove that this is not the original. Another file can be in the original's place by now, with
    // other contents too, so this must not be that file either.
    const bool notOriginal = facts.sameContents == std::optional(false);
    const bool notInPlace = !facts.originalInPlace || facts.sameAsInPlace == std::optional(false);
    if (!notInPlace)
    {
        return DestinationCheck::Unknown;
    }
    if (notOriginal)
    {
        return DestinationCheck::Different;
    }
    return facts.reading ? DestinationCheck::Reading : DestinationCheck::Unknown;
}

DestinationCheck checkDestination(const QString& path, const std::atomic_bool* cancelled)
{
    const auto originals = protectedNow();
    if (originals.empty())
    {
        return DestinationCheck::Different; // The usual case asks the file system nothing.
    }
    if (isCancelled(cancelled))
    {
        return DestinationCheck::Unknown;
    }
    const auto physical = detail::filePlace(path);
    if (physical.isEmpty())
    {
        return DestinationCheck::Unknown;
    }
    Destination destination(physical, cancelled);
    auto result = DestinationCheck::Different;
    for (const auto& original : originals)
    {
        result = (std::max)(result, destination.check(*original)); // The values are in order of importance.
    }
    return result;
}

DestinationCheck checkOpenedFiles(const QString& path,
                                  std::span<const ProtectedOriginal> opened,
                                  const std::optional<LocalFileStamp>& written,
                                  const std::atomic_bool* cancelled)
{
    if (opened.empty())
    {
        return DestinationCheck::Different;
    }
    const auto physical = detail::filePlace(path);
    if (physical.isEmpty() || isCancelled(cancelled))
    {
        return DestinationCheck::Unknown;
    }
    Destination destination(physical, cancelled);
    auto result = DestinationCheck::Different;
    for (const auto& original : opened)
    {
        result = (std::max)(result, destination.checkOpened(original, written)); // The values are in order of importance.
        if (result == DestinationCheck::Protected)
        {
            break;
        }
    }
    return result;
}

DestinationCheckCancelled::DestinationCheckCancelled() : ProjectError("Checking the destination was cancelled.")
{}

ProtectedDestinationError::ProtectedDestinationError(DestinationCheck reason) : ProjectError(refusal(reason)), m_Reason(reason)
{}

namespace
{
void requireDifferent(const QString& path, const std::atomic_bool* cancelled)
{
    const auto check = checkDestination(path, cancelled);
    if (isCancelled(cancelled))
    {
        throw DestinationCheckCancelled();
    }
    if (check != DestinationCheck::Different)
    {
        throw ProtectedDestinationError(check);
    }
}

/// Reports the check first: an observer may call `protectOriginal`, which waits for permits.
std::shared_mutex& replacementsAfterReport(const QString& path)
{
    observe(detail::ProtectionStep::Checking, path);
    return replacements();
}
} // namespace

void requireUnprotectedDestination(const QString& path, const std::atomic_bool* cancelled)
{
    observe(detail::ProtectionStep::Checking, path);
    requireDifferent(path, cancelled);
}

ReplacementPermit::ReplacementPermit(const QString& path, const std::atomic_bool* cancelled) : m_Lock(replacementsAfterReport(path))
{
    requireDifferent(path, cancelled);
}

void detail::setProtectionObserver(ProtectionObserver report) noexcept
{
    observer().store(report);
}

} // namespace motrack
