#include "session_files.hpp"

#include "filesystem_path.hpp"
#include "local_media_path.hpp"
#include "protected_originals.hpp"

#include <QFileInfo>

#include <algorithm>
#include <array>
#include <filesystem>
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

SessionFile compareOriginal(const QString& place,
                            const KnownTarget& file,
                            const std::optional<LocalFileStamp>& written,
                            const std::atomic_bool* cancelled)
{
    const ProtectedOriginal original{.physicalPath = file.place.isEmpty() ? detail::filePlace(file.path) : file.place,
                                     .contents =
                                         file.state.kind == TargetState::Kind::File ? std::optional(file.state.contents) : std::nullopt,
                                     .native = std::nullopt,
                                     .isNative = false,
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

OpeningFile::OpeningFile(std::shared_ptr<SessionFiles> files, const QString& path) : m_Files(std::move(files))
{
    auto place = detail::filePlace(path);
    const std::unique_lock waitForReplacements(m_Files->m_Replacements);
    const std::scoped_lock lock(m_Files->m_Mutex);
    m_Files->m_Openings.push_back({.owner = this, .place = std::move(place)});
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

void SessionFiles::openedForSession(const QString& path)
{
    const auto name = QFileInfo(path).absoluteFilePath();
    const std::scoped_lock lock(m_Mutex);
    if (!m_OriginalNames.contains(name) && std::ranges::none_of(m_Originals, [&](const auto& known) { return known.place == name; }))
    {
        m_OriginalNames.append(name);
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
    const auto [sources, originals, names, openings] = [&]
    {
        const std::scoped_lock lock(m_Mutex);
        return std::tuple(m_Sources, m_Originals, m_OriginalNames, m_Openings);
    }();
    // Nothing is known about the contents of these, so only their places count.
    if (std::ranges::any_of(openings, [&](const auto& opening) { return isOneFile(place, opening.place); }) ||
        std::ranges::any_of(names, [&](const auto& name) { return isOneFile(place, detail::filePlace(name)); }))
    {
        return SessionFile::Original;
    }
    const auto own = m_Written.files(model::SaveTarget::Tracker);
    const auto ownFile = std::ranges::find_if(own, [&](const auto& file) { return isOneFile(place, file.place); });
    const auto written = ownFile == own.end() ? std::nullopt : ownFile->stamp;
    auto result = SessionFile::None;
    for (const auto& file : originals)
    {
        result = (std::max)(result, compareOriginal(place, file, written, cancelled));
    }
    for (const auto& source : sources)
    {
        for (const auto& file : source.originals)
        {
            result = (std::max)(result, compareOriginal(place, file, written, cancelled)); // In order of importance.
        }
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

std::size_t SessionFiles::closedOriginals() const
{
    const std::scoped_lock lock(m_Mutex);
    return m_Originals.size();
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
