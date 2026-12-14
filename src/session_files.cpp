#include "session_files.hpp"

#include "filesystem_path.hpp"
#include "local_media_path.hpp"
#include "protected_originals.hpp"

#include <QFileInfo>

#include <algorithm>
#include <array>
#include <filesystem>
#include <iterator>
#include <optional>
#include <system_error>
#include <tuple>
#include <utility>

namespace motrack
{
namespace
{

/// Nothing if the drive does not say it clearly: Qt also says that a file is missing if its folder cannot be read.
std::optional<bool> exists(const QString& path)
{
    const QFileInfo info(path);
    if (info.exists() || info.isSymLink())
    {
        return true;
    }
    std::error_code error;
    const auto type = std::filesystem::symlink_status(toFilesystemPath(path), error).type();
    return type == std::filesystem::file_type::not_found ? std::optional(false) : std::nullopt;
}

/// Whether there is a file at `path` and none at `other`, so that the drive takes the names for different ones. The
/// second look at `path` is for a file that is removed between the two questions.
bool existsAlone(const QString& path, const QString& other)
{
    return exists(path) == std::optional(true) && exists(other) == std::optional(false) && exists(path) == std::optional(true);
}

/// Whether two places are one file. Names that only differ in case or Unicode normalization count as one if both files
/// are missing, or if the drive cannot say it: some network drives take all files for the same one.
bool isOneFile(const QString& first, const QString& second)
{
    if (first == second)
    {
        return true;
    }
    if (const auto same = equivalentLocalFiles(first, second))
    {
        return *same;
    }
    return detail::couldBeOnePlace(first, second) && !existsAlone(first, second) && !existsAlone(second, first);
}

SessionFile compareUnread(const QString& place, const UnreadFile& file, const std::optional<LocalFileStamp>& written)
{
    if (isOneFile(place, detail::filePlace(file.place)))
    {
        return SessionFile::Original;
    }
    const auto found = file.stamp ? localFileStamp(place) : std::nullopt;
    if (!found || found->identity != file.stamp->identity || found == written)
    {
        return SessionFile::None;
    }
    // Renaming can change the third time. With other values, it can be changed, or a new file with the id of a deleted one.
    return found->size == file.stamp->size && found->modified == file.stamp->modified ? SessionFile::Original
                                                                                      : SessionFile::PossiblyOriginal;
}

ProtectedOriginal asOriginal(const KnownTarget& file)
{
    const bool onlyNative = file.state.native && file.state.contents.sha256.isEmpty(); // As of a version-8 file.
    return {.physicalPath = file.place.isEmpty() ? detail::filePlace(file.path) : file.place,
            .contents = file.state.kind == TargetState::Kind::File && !onlyNative ? std::optional(file.state.contents) : std::nullopt,
            .native = file.state.native,
            .isNative = file.state.native.has_value(),
            .archivesCanBeUnread = file.state.native.has_value(),
            .identity = file.stamp ? std::optional(file.stamp->identity) : std::nullopt};
}

SessionFile compareOriginals(const QString& place,
                             const std::vector<ProtectedOriginal>& originals,
                             const std::optional<LocalFileStamp>& written,
                             const std::atomic_bool* cancelled)
{
    switch (checkOpenedFiles(place, originals, written, cancelled))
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

UnreadFile unreadFile(const QString& path)
{
    return {.place = detail::filePlace(path), .stamp = localFileStamp(path)};
}

OpeningFile::OpeningFile(std::shared_ptr<SessionFiles> files, const QString& path) : m_Files(std::move(files))
{
    const std::unique_lock waitForReplacements(m_Files->m_Replacements);
    auto file = unreadFile(path); // With the lock, so that it is not the file before a replacement.
    const std::scoped_lock lock(m_Files->m_Mutex);
    m_Files->m_Openings.push_back({.owner = this, .file = std::move(file), .read = std::nullopt});
    ++m_Files->m_Generation;
}

void OpeningFile::read(const KnownTarget& file)
{
    if (file.state.kind != TargetState::Kind::File)
    {
        return; // Otherwise it could be any file, so nothing could be saved meanwhile.
    }
    const std::scoped_lock lock(m_Files->m_Mutex);
    std::ranges::find(m_Files->m_Openings, this, &SessionFiles::Opening::owner)->read = file;
    ++m_Files->m_Generation;
}

OpeningFile::~OpeningFile()
{
    const std::scoped_lock lock(m_Files->m_Mutex);
    std::erase_if(m_Files->m_Openings, [this](const auto& opening) { return opening.owner == this; });
}

void SessionFiles::openedForSession(const std::vector<KnownTarget>& files)
{
    const std::scoped_lock lock(m_Mutex);
    for (const auto& file : files)
    {
        m_Written.forget(model::SaveTarget::Tracker, file);
    }
    keepOriginals(files);
    ++m_Generation;
}

void SessionFiles::openedForSession(const UnreadFile& file)
{
    const auto adds = [&file](const QString& place, const std::optional<LocalFileStamp>& stamp)
    {
        return place != file.place || (file.stamp && stamp != file.stamp);
    };
    const std::scoped_lock lock(m_Mutex);
    m_Written.forget(model::SaveTarget::Tracker, {.path = file.place, .place = file.place, .state = {}, .stamp = file.stamp});
    if (std::ranges::all_of(m_Unread, [&](const auto& known) { return adds(known.place, known.stamp); }) &&
        std::ranges::all_of(m_Originals, [&](const auto& known) { return adds(known.place, known.stamp); }))
    {
        m_Unread.push_back(file);
        ++m_Generation;
    }
}

void SessionFiles::keepOriginals(const std::vector<KnownTarget>& files)
{
    for (const auto& file : files)
    {
        // The same file can be opened often.
        if (std::ranges::none_of(m_Originals,
                                 [&](const auto& known)
                                 { return known.place == file.place && known.state == file.state && known.stamp == file.stamp; }))
        {
            m_Originals.push_back(file);
        }
    }
}

std::shared_lock<std::shared_mutex> SessionFiles::replacing()
{
    return std::shared_lock(m_Replacements);
}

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
    if (const auto found = std::ranges::find(m_Sources, source, &Source::id); found != m_Sources.end())
    {
        keepOriginals(found->originals);
        m_Sources.erase(found);
    }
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
    const auto [sources, originals, unread, openings] = [&]
    {
        const std::scoped_lock lock(m_Mutex);
        return std::tuple(m_Sources, m_Originals, m_Unread, m_Openings);
    }();
    const auto own = m_Written.files(model::SaveTarget::Tracker);
    const auto ownFile = std::ranges::find_if(own, [&](const auto& file) { return isOneFile(place, file.place); });
    const auto written = ownFile == own.end() ? std::nullopt : ownFile->stamp;
    // First what needs no reading.
    auto result = SessionFile::None;
    for (const auto& file : unread)
    {
        result = (std::max)(result, compareUnread(place, file, written)); // In order of importance.
    }
    std::vector<ProtectedOriginal> known;
    for (const auto& opening : openings)
    {
        result = (std::max)(result, compareUnread(place, opening.file, std::nullopt)); // Also a file that the session wrote.
        if (opening.read)
        {
            known.push_back(asOriginal(*opening.read));
        }
    }
    if (result == SessionFile::Original)
    {
        return result;
    }
    std::ranges::transform(originals, std::back_inserter(known), asOriginal);
    for (const auto& source : sources)
    {
        std::ranges::transform(source.originals, std::back_inserter(known), asOriginal);
    }
    result = (std::max)(result, compareOriginals(place, known, written, cancelled));
    if (result == SessionFile::Original)
    {
        return result;
    }
    for (const auto& source : sources)
    {
        const bool saves =
            std::ranges::any_of(source.saves, [&](const auto& save) { return isOneFile(place, detail::filePlace(save)); }) ||
            std::ranges::any_of(std::array{model::SaveTarget::Native, model::SaveTarget::Tracker},
                                [&](auto target)
                                {
                                    return std::ranges::any_of(source.targets->files(target),
                                                               [&](const auto& file) { return isOneFile(place, file.place); });
                                });
        if (saves)
        {
            result = (std::max)(result, SessionFile::SaveTarget);
        }
    }
    return result;
}

std::optional<FileUser> SessionFiles::otherUser(const QString& path, const QUuid& source) const
{
    const auto place = detail::filePlace(path);
    if (place.isEmpty())
    {
        return std::nullopt; // Nobody can say which file it is, and then the save fails anyway.
    }
    // Without the lock, as in `check`. Both at once, because an opened file moves from one to the other.
    const auto [sources, openings] = [&]
    {
        const std::scoped_lock lock(m_Mutex);
        return std::pair(m_Sources, m_Openings);
    }();
    std::optional<FileUser> result;
    for (const auto& entry : sources)
    {
        if (std::ranges::any_of(entry.saves, [&](const auto& save) { return isOneFile(place, detail::filePlace(save)); }))
        {
            if (entry.id == source)
            {
                return std::nullopt;
            }
            result = FileUser{.source = entry.id};
        }
    }
    const auto isOpening = [&](const auto& opening)
    {
        return isOneFile(place, detail::filePlace(opening.file.place));
    };
    if (!result && std::ranges::any_of(openings, isOpening))
    {
        result = FileUser{};
    }
    return result;
}

std::size_t SessionFiles::closedOriginals() const
{
    const std::scoped_lock lock(m_Mutex);
    return m_Originals.size() + m_Unread.size();
}

std::uint64_t SessionFiles::generation() const
{
    const std::scoped_lock lock(m_Mutex);
    return m_Generation;
}

std::vector<TargetState> SessionFiles::written(const QString& path, const QString& place) const
{
    std::vector<TargetState> result;
    for (auto& file : m_Written.files(model::SaveTarget::Tracker))
    {
        if (file.path == path || isOneFile(place, file.place))
        {
            result.push_back(std::move(file.state));
        }
    }
    return result;
}

void SessionFiles::saved(KnownTarget file)
{
    m_Written.saved(model::SaveTarget::Tracker, std::move(file));
}

} // namespace motrack
