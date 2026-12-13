#include "session_files.hpp"

#include "local_media_path.hpp"
#include "protected_originals.hpp"

#include <QFileInfo>

#include <algorithm>
#include <array>
#include <optional>
#include <utility>

namespace motrack
{
namespace
{

/// Whether a file at `path` and the one at `place` are one. The names decide only if a file is missing.
bool isOneFile(const QString& path, const QString& place)
{
    if (path == place)
    {
        return true;
    }
    return QFileInfo::exists(path) && QFileInfo::exists(place) ? sameLocalFile(path, place) : detail::couldBeOnePlace(path, place);
}

SessionFile compareOriginal(const QString& place,
                            const KnownTarget& file,
                            const std::optional<LocalFileStamp>& written,
                            const std::atomic_bool* cancelled)
{
    const ProtectedOriginal original{.physicalPath = file.place.isEmpty() ? detail::filePlace(file.path) : file.place,
                                     .contents =
                                         file.state.kind == TargetState::Kind::File ? std::optional(file.state.contents) : std::nullopt,
                                     .identity = file.stamp ? std::optional(file.stamp->identity) : std::nullopt};
    switch (checkOpenedFile(place, original, written, cancelled))
    {
    case DestinationCheck::Different:
        return SessionFile::None;
    case DestinationCheck::Protected:
        return SessionFile::Original;
    case DestinationCheck::Reading:
    case DestinationCheck::Unknown:
    case DestinationCheck::SameContents:
        break;
    }
    return SessionFile::PossiblyOriginal;
}

} // namespace

void SessionFiles::opened(const QUuid& source, std::vector<KnownTarget> files, std::shared_ptr<SaveTargets> targets)
{
    const std::scoped_lock lock(m_Mutex);
    const auto found = std::ranges::find(m_Sources, source, &Source::id);
    auto& entry = found == m_Sources.end() ? m_Sources.emplace_back() : *found;
    entry.id = source;
    entry.targets = std::move(targets);
    entry.originals = std::move(files);
    for (const auto& file : entry.originals)
    {
        m_Written.forget(model::SaveTarget::Tracker, file);
    }
    ++m_Generation;
}

void SessionFiles::savesTo(const QUuid& source, const QStringList& paths)
{
    const std::scoped_lock lock(m_Mutex);
    if (const auto found = std::ranges::find(m_Sources, source, &Source::id); found != m_Sources.end() && found->saves != paths)
    {
        found->saves = paths;
        ++m_Generation;
    }
}

void SessionFiles::closed(const QUuid& source)
{
    const std::scoped_lock lock(m_Mutex);
    std::erase_if(m_Sources, [&](const auto& entry) { return entry.id == source; });
    ++m_Generation;
}

SessionFile SessionFiles::check(const QString& path, const std::atomic_bool* cancelled) const
{
    const auto place = detail::filePlace(path);
    if (place.isEmpty())
    {
        return SessionFile::PossiblyOriginal;
    }
    // The file system is asked without the lock, because a network drive can take long to answer.
    const auto sources = [&]
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Sources;
    }();
    const auto written = m_Written.stamp(model::SaveTarget::Tracker, place);
    auto result = SessionFile::None;
    for (const auto& source : sources)
    {
        for (const auto& file : source.originals)
        {
            result = (std::max)(result, compareOriginal(place, file, written, cancelled)); // In order of importance.
        }
        const bool saves = std::ranges::any_of(source.saves, [&](const auto& save) { return isOneFile(place, detail::filePlace(save)); }) ||
                           std::ranges::any_of(std::array{model::SaveTarget::Native, model::SaveTarget::Tracker},
                                               [&](auto target) { return !source.targets->known(target, path, place).empty(); });
        if (saves)
        {
            result = (std::max)(result, SessionFile::SaveTarget);
        }
    }
    return result;
}

std::uint64_t SessionFiles::generation() const
{
    const std::scoped_lock lock(m_Mutex);
    return m_Generation;
}

std::vector<TargetState> SessionFiles::written(const QString& path, const QString& place) const
{
    return m_Written.known(model::SaveTarget::Tracker, path, place);
}

void SessionFiles::saved(KnownTarget file)
{
    m_Written.saved(model::SaveTarget::Tracker, std::move(file));
}

} // namespace motrack
