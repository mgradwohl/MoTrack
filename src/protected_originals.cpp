#include "protected_originals.hpp"

#include "local_media_path.hpp"

#include <QFileInfo>

#include <algorithm>
#include <mutex>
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
    static Registry instance;
    return instance;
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

bool present(const QString& path)
{
    const QFileInfo info(path);
    return info.exists() || info.isSymLink();
}

/// Whether two names of files that do not exist could be one place. The file system cannot be asked about them, so a
/// difference in case only counts as the same name.
bool couldBeOnePlace(const QString& first, const QString& second)
{
    return first.normalized(QString::NormalizationForm_C).compare(second.normalized(QString::NormalizationForm_C), Qt::CaseInsensitive) ==
           0;
}

DestinationCheck
checkAgainst(const ProtectedOriginal& original, const QString& destination, bool exists, const std::optional<QString>& identity)
{
    detail::DestinationFacts facts{.samePlace = destination == original.physicalPath,
                                   .exists = exists,
                                   .originalInPlace = present(original.physicalPath),
                                   .couldBeSamePlace = couldBeOnePlace(destination, original.physicalPath)};
    if (identity && original.identity)
    {
        facts.sameIdentity = *identity == *original.identity;
    }
    if (!facts.samePlace && exists && facts.originalInPlace)
    {
        facts.sameAsInPlace = equivalentLocalFiles(destination, original.physicalPath);
    }
    return detail::checkDestination(facts);
}

} // namespace

std::shared_ptr<const ProtectedOriginal> protectOriginal(const QString& path)
{
    const auto physical = physicalLocalFilePath(path);
    if (physical.isEmpty() || !QFileInfo(physical).isFile())
    {
        throw ProjectError("The damaged project file could not be found again.");
    }
    auto original =
        std::make_shared<const ProtectedOriginal>(ProtectedOriginal{.physicalPath = physical, .identity = localFileIdentity(physical)});
    auto& [mutex, originals] = registry();
    const std::scoped_lock lock(mutex);
    std::erase_if(originals, [](const auto& known) { return known.expired(); });
    originals.push_back(original);
    return original;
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
    if (facts.sameIdentity == std::optional(true))
    {
        return DestinationCheck::Protected;
    }
    if (facts.originalInPlace)
    {
        if (!facts.sameAsInPlace)
        {
            return DestinationCheck::Unknown;
        }
        // Without identities, the file in the original's place is taken to be the original.
        return *facts.sameAsInPlace ? DestinationCheck::Protected : DestinationCheck::Different;
    }
    // The original was moved, and only the identity can find it.
    return facts.sameIdentity ? DestinationCheck::Different : DestinationCheck::Unknown;
}

DestinationCheck checkDestination(const QString& path)
{
    const auto originals = protectedNow();
    if (originals.empty())
    {
        return DestinationCheck::Different; // The usual case asks the file system nothing.
    }
    const auto destination = physicalLocalFilePath(path);
    if (destination.isEmpty())
    {
        return DestinationCheck::Unknown;
    }
    const bool exists = present(destination);
    const auto identity = exists ? localFileIdentity(destination) : std::nullopt;
    auto result = DestinationCheck::Different;
    for (const auto& original : originals)
    {
        const auto check = checkAgainst(*original, destination, exists, identity);
        if (check == DestinationCheck::Protected)
        {
            return check;
        }
        result = std::max(result, check); // Unknown is the larger one.
    }
    return result;
}

ProtectedDestinationError::ProtectedDestinationError(DestinationCheck reason)
    : ProjectError(reason == DestinationCheck::Protected
                       ? "This file is the original of a damaged project that is open. Choose another name or folder."
                       : "This file could be the original of a damaged project that is open. Choose another name or folder."),
      m_Reason(reason)
{}

void requireUnprotectedDestination(const QString& path)
{
    if (const auto check = checkDestination(path); check != DestinationCheck::Different)
    {
        throw ProtectedDestinationError(check);
    }
}

} // namespace motrack
