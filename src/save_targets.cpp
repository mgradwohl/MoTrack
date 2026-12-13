#include "save_targets.hpp"

#include "filesystem_path.hpp"
#include "local_media_path.hpp"
#include "save_observation.hpp"

#include <QFileInfo>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <iterator>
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
    auto reading = readTarget(physical, cancelled);
    return {.path = QFileInfo(path).absoluteFilePath(),
            .place = detail::filePlace(physical),
            .state = std::move(reading.state),
            .stamp = std::move(reading.stamp)};
}

KnownTarget sourceTarget(const QString& path, const QString& physical, FileContents read)
{
    return {.path = QFileInfo(path).absoluteFilePath(),
            .place = detail::filePlace(physical),
            .state = {.kind = TargetState::Kind::File, .contents = std::move(read)},
            .stamp = localFileStamp(physical)};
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
    written.written = nextSaveObservation();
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
    auto incoming = other.entries();
    const auto all = entries();
    for (std::size_t i = 0; i < all.size(); ++i)
    {
        for (auto& entry : incoming.at(i))
        {
            // One spelling for one file. Asked without the lock, as above.
            const auto same = std::ranges::find_if(all.at(i), [&](const auto& known) { return sameLocalFile(known.place, entry.place); });
            if (same != all.at(i).end())
            {
                entry.place = same->place;
            }
        }
    }
    const auto lastWrite = [](const std::vector<KnownTarget>& from, const QString& place)
    {
        std::uint64_t last = 0;
        for (const auto& entry : from)
        {
            last = entry.place == place ? std::max(last, entry.written) : last;
        }
        return last;
    };
    const std::scoped_lock lock(m_Mutex);
    for (std::size_t i = 0; i < m_Entries.size(); ++i)
    {
        auto& own = m_Entries.at(i);
        const auto before = own;
        const auto& added = incoming.at(i);
        std::erase_if(own, [&](const auto& entry) { return lastWrite(added, entry.place) > lastWrite(before, entry.place); });
        std::ranges::copy_if(added,
                             std::back_inserter(own),
                             [&](const auto& entry) { return lastWrite(added, entry.place) >= lastWrite(before, entry.place); });
    }
}

std::optional<LocalFileStamp> SaveTargets::stamp(model::SaveTarget target, const QString& place) const
{
    const auto all = entries();
    const auto& own = all.at(static_cast<std::size_t>(target));
    const auto found =
        std::ranges::find_if(own, [&](const auto& entry) { return entry.place == place || sameLocalFile(entry.place, place); });
    return found == own.end() ? std::nullopt : found->stamp;
}

void SaveTargets::forget(model::SaveTarget target, const KnownTarget& file)
{
    const std::scoped_lock lock(m_Mutex);
    std::erase_if(m_Entries.at(static_cast<std::size_t>(target)),
                  [&](const auto& entry)
                  {
                      return entry.path == file.path || entry.place == file.place ||
                             (entry.stamp && file.stamp && entry.stamp->identity == file.stamp->identity);
                  });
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
