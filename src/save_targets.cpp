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
    return readTarget(path, cancelled).state;
}

TargetReading readTarget(const QString& path, const std::atomic_bool* cancelled)
{
    TargetReading result;
    if (auto contents = readFileContents(path, cancelled, &result.stamp))
    {
        result.state = {.kind = TargetState::Kind::File, .contents = *std::move(contents)};
        return result;
    }
    // Qt also says that a file does not exist if its drive or folder cannot be read. Only a clear answer means absent.
    const QFileInfo info(path);
    std::error_code error;
    const bool absent = !info.exists() && !info.isSymLink() &&
                        std::filesystem::status(toFilesystemPath(path), error).type() == std::filesystem::file_type::not_found;
    return {.state = {.kind = absent ? TargetState::Kind::Absent : TargetState::Kind::Unchecked}};
}

TargetReading currentReading(const QString& path, TargetReading earlier, const std::atomic_bool* cancelled)
{
    constexpr int ATTEMPTS = 3;
    for (int attempt = 0; attempt < ATTEMPTS; ++attempt)
    {
        const auto before = localFileStamp(path);
        if (before && before == earlier.stamp)
        {
            return earlier;
        }
        earlier = readTarget(path, cancelled);
        // Another file can take the place while this one is read.
        if (earlier.state.kind != TargetState::Kind::File || !before || localFileStamp(path) == before)
        {
            return earlier;
        }
    }
    return {}; // It changes all the time, so nobody can say what would be replaced.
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

namespace
{
/// Whether there is a state of the file in `place`, and none from opening or saving it.
bool hasOnlySeen(const std::vector<KnownTarget>& entries, const QString& place)
{
    const auto here = [&](const auto& entry)
    {
        return entry.place == place;
    };
    return std::ranges::any_of(entries, here) &&
           std::ranges::none_of(entries, [&](const auto& entry) { return here(entry) && entry.seenAt.isEmpty(); });
}
} // namespace

std::optional<QString> SaveTargets::onlySeen(const QString& recoveryPath) const
{
    const auto all = entries();
    const auto& tracker = all.at(static_cast<std::size_t>(model::SaveTarget::Tracker));
    for (const auto& entry : tracker)
    {
        if (entry.seenAt == recoveryPath && hasOnlySeen(tracker, entry.place))
        {
            return entry.place;
        }
    }
    return std::nullopt;
}

std::vector<TargetConflict> SaveTargets::recoveryConsent(std::vector<TargetConflict> recovered) const
{
    const auto all = entries();
    const auto opened = [&](const TargetConflict& file)
    {
        return !hasOnlySeen(all.at(static_cast<std::size_t>(file.target)), file.path);
    };
    if (std::ranges::any_of(recovered, [&](const auto& file) { return file.target == model::SaveTarget::Tracker && opened(file); }))
    {
        return {};
    }
    std::erase_if(recovered, opened);
    return recovered;
}

void SaveTargets::add(model::SaveTarget target, KnownTarget known)
{
    const std::scoped_lock lock(m_Mutex);
    m_Entries.at(static_cast<std::size_t>(target)).push_back(std::move(known));
}

void SaveTargets::saved(model::SaveTarget target, KnownTarget written)
{
    // Another spelling of the same file. It exists now, so the file system can tell. Asked without the lock, as above.
    std::vector<QString> places{written.place};
    for (const auto& entry : entries().at(static_cast<std::size_t>(target)))
    {
        if (sameLocalFile(entry.place, written.place))
        {
            places.push_back(entry.place);
        }
    }
    const std::scoped_lock lock(m_Mutex);
    auto& own = m_Entries.at(static_cast<std::size_t>(target));
    std::erase_if(own, [&](const auto& entry) { return std::ranges::find(places, entry.place) != places.end(); });
    for (auto& entry : own)
    {
        // A link that leads somewhere else now: the state stays with the file that it was taken from.
        if (entry.path == written.path)
        {
            entry.path = entry.place;
        }
    }
    own.push_back(std::move(written));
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

bool consented(const std::vector<TargetConflict>& conflicts, const SaveExpectation& expectation)
{
    return std::ranges::all_of(conflicts,
                               [&](const auto& conflict)
                               {
                                   if (expectation.nameChosen && conflict.found.kind == TargetState::Kind::Absent)
                                       return true;
                                   return conflict.found.kind != TargetState::Kind::Unchecked &&
                                          std::ranges::any_of(expectation.consent,
                                                              [&](const auto& agreed)
                                                              {
                                                                  return agreed.target == conflict.target && agreed.path == conflict.path &&
                                                                         agreed.found == conflict.found;
                                                              });
                               });
}

} // namespace motrack
