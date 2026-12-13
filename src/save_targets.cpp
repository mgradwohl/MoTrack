#include "save_targets.hpp"

#include "filesystem_path.hpp"
#include "local_media_path.hpp"

#include <QFileInfo>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <system_error>
#include <utility>

namespace motrack
{

TargetState readTargetState(const QString& path, const std::atomic_bool* cancelled)
{
    if (auto contents = readFileContents(path, cancelled))
    {
        return {.kind = TargetState::Kind::File, .contents = *std::move(contents)};
    }
    // Qt also says that a file does not exist if its drive or folder cannot be read. Only a clear answer means absent.
    const QFileInfo info(path);
    std::error_code error;
    const bool absent = !info.exists() && !info.isSymLink() &&
                        std::filesystem::status(toFilesystemPath(path), error).type() == std::filesystem::file_type::not_found;
    return {.kind = absent ? TargetState::Kind::Absent : TargetState::Kind::Unchecked};
}

KnownTarget readSourceTarget(const QString& path, const QString& physical, const std::atomic_bool* cancelled)
{
    return {
        .path = QFileInfo(path).absoluteFilePath(), .place = detail::filePlace(physical), .state = readTargetState(physical, cancelled)};
}

KnownTarget sourceTarget(const QString& path, const QString& physical, FileContents read)
{
    return {.path = QFileInfo(path).absoluteFilePath(),
            .place = detail::filePlace(physical),
            .state = {.kind = TargetState::Kind::File, .contents = std::move(read)}};
}

SaveTargets::Entries SaveTargets::entries() const
{
    const std::scoped_lock lock(m_Mutex);
    return m_Entries;
}

std::vector<TargetState> SaveTargets::known(model::SaveTarget target, const QString& path, const QString& place) const
{
    std::vector<TargetState> result;
    // The file system is asked without the lock, because a network drive can take long to answer.
    const auto all = entries();
    for (const auto& entry : all.at(static_cast<std::size_t>(target)))
    {
        // The name counts too: a link that leads somewhere else now still is the session's own path.
        if (entry.path == path || entry.place == place || sameLocalFile(entry.place, place))
        {
            result.push_back(entry.state);
        }
    }
    return result;
}

void SaveTargets::add(model::SaveTarget target, KnownTarget known)
{
    const std::scoped_lock lock(m_Mutex);
    m_Entries.at(static_cast<std::size_t>(target)).push_back(std::move(known));
}

void SaveTargets::saved(model::SaveTarget target, KnownTarget written)
{
    std::vector<KnownTarget> only;
    only.push_back(std::move(written));
    const std::scoped_lock lock(m_Mutex);
    m_Entries.at(static_cast<std::size_t>(target)) = std::move(only);
}

void SaveTargets::adopt(const SaveTargets& other)
{
    const auto incoming = other.entries();
    const std::scoped_lock lock(m_Mutex);
    for (std::size_t i = 0; i < m_Entries.size(); ++i)
    {
        auto& own = m_Entries.at(i);
        const auto count = static_cast<std::ptrdiff_t>(own.size());
        for (const auto& entry : incoming.at(i))
        {
            if (std::any_of(own.begin(), own.begin() + count, [&](const auto& known) { return known.place == entry.place; }))
            {
                own.push_back(entry);
            }
        }
    }
}

std::optional<TargetConflict>
targetConflict(model::SaveTarget target, const QString& path, const std::vector<TargetState>& known, const TargetState& found)
{
    using enum TargetState::Kind;
    if (found.kind != Unchecked && std::ranges::find(known, found) != known.end())
    {
        return std::nullopt;
    }
    const bool comparable = std::ranges::any_of(known, [](const auto& state) { return state.kind != Unchecked; });
    const auto change = found.kind == Absent                     ? TargetChange::Deleted
                        : found.kind == Unchecked || !comparable ? TargetChange::Unchecked
                                                                 : TargetChange::Changed;
    return TargetConflict{.target = target, .path = path, .change = change, .found = found};
}

bool consented(const std::vector<TargetConflict>& conflicts, const std::vector<TargetConflict>& consent)
{
    return std::ranges::all_of(conflicts,
                               [&](const auto& conflict)
                               {
                                   return conflict.found.kind != TargetState::Kind::Unchecked &&
                                          std::ranges::any_of(consent,
                                                              [&](const auto& agreed)
                                                              {
                                                                  return agreed.target == conflict.target && agreed.path == conflict.path &&
                                                                         agreed.found == conflict.found;
                                                              });
                               });
}

} // namespace motrack
