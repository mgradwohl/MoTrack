#include "tracker_tabset.hpp"

#include "legacy_project.hpp"
#include "local_media_path.hpp"
#include "model/tracker_loaders.hpp"
#include "osp/value.hpp"
#include "tracker_archive.hpp"
#include "tracker_import.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>

#include <algorithm>
#include <map>
#include <ranges>
#include <set>
#include <utility>

namespace motrack
{
static_assert(TRACKER_TABSET_CLASS == tracker::TFRAME_CLASS);

namespace
{

/// The bytes OSP's readInput examines for the root: the first ten lines, which in a Tracker file are short.
constexpr qint64 MAX_ROOT_PROBE_BYTES = qint64{64} * 1024;
constexpr int ROOT_SEARCH_LINES = 10;

/// XMLControlElement.readInput (OSP line 1581): the root is the first of the first ten lines containing
/// `<object class=`; getClassName takes the text after `class="` up to the next quote, or "" without one.
[[nodiscard]] std::optional<std::string> rootClass(std::string_view head)
{
    std::size_t position = 0;
    for (int line = 0; line < ROOT_SEARCH_LINES && position <= head.size(); ++line)
    {
        // BufferedReader.readLine ends a line at "\n", "\r\n" or a lone "\r".
        const auto end = head.find_first_of("\r\n", position);
        const auto text = head.substr(position, end == std::string_view::npos ? std::string_view::npos : end - position);
        if (text.contains("<object class="))
        {
            constexpr std::string_view ATTRIBUTE = "class=\"";
            const auto start = text.find(ATTRIBUTE);
            const auto close = start == std::string_view::npos ? start : text.find('"', start + ATTRIBUTE.size());
            if (close == std::string_view::npos)
                return std::string{};
            return osp::effectiveClassName(text.substr(start + ATTRIBUTE.size(), close - start - ATTRIBUTE.size()));
        }
        if (end == std::string_view::npos)
            break;
        position = end + (head.substr(end, 2) == "\r\n" ? 2 : 1);
    }
    return std::nullopt;
}

/// OSP names array elements "[n]" (read with Integer.parseInt); refuse signs, padding and other spellings it
/// would not write, as MoTrack's import policy.
[[nodiscard]] std::optional<std::size_t> strictIndex(const osp::Source& source, const tracker::ArrayElement& element)
{
    const auto& name = source.node(element.property).name;
    if (!name || name->size() < 3 || !name->starts_with('[') || !name->ends_with(']') || !element.index)
        return std::nullopt;
    const auto digits = std::string_view(*name).substr(1, name->size() - 2);
    if ((digits.size() > 1 && digits.front() == '0') || !std::ranges::all_of(digits, [](char c) { return c >= '0' && c <= '9'; }))
        return std::nullopt;
    return static_cast<std::size_t>(*element.index);
}

[[nodiscard]] std::expected<TabsetEntry, std::string> parseEntry(const osp::Source& source, const tracker::TabsetTabLoad& tab)
{
    if (tab.type != osp::PropertyType::Array || tab.className != tracker::STRING_ARRAY_CLASS)
        return std::unexpected("Each tabset entry must be a string array.");
    std::optional<std::string> absolute;
    std::optional<std::string> relative;
    for (const auto& path : tab.paths)
    {
        const auto index = strictIndex(source, path.element);
        if (!index || *index > 1)
            return std::unexpected("A tabset entry has an unexpected element.");
        auto& slot = *index == 0 ? absolute : relative;
        if (slot)
            return std::unexpected("A tabset entry repeats a path.");
        if (source.node(path.element.property).type != osp::PropertyType::String || !path.value)
            return std::unexpected("Tabset path entries must be strings.");
        slot = *path.value;
    }
    // TFrame.Loader dereferences the relative path unconditionally; only the absolute path may be absent.
    if (!relative || relative->empty())
        return std::unexpected("A tabset entry has no relative path.");
    return TabsetEntry{.absolute = std::move(absolute), .relative = std::move(*relative)};
}

[[nodiscard]] std::expected<std::string, std::string> readBounded(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.isSequential())
        return std::unexpected("Could not open the tabset.");
    const auto length = file.size();
    if (length < 0 || std::cmp_greater(length, MAX_TRACKER_XML_BYTES))
        return std::unexpected("The tabset is too large.");
    auto bytes = file.read(length + 1);
    if (file.error() != QFileDevice::NoError || bytes.size() != length || !file.atEnd())
        return std::unexpected("Could not read the tabset.");
    return bytes.toStdString();
}

[[nodiscard]] std::optional<QString> existingFile(const QString& candidate)
{
    const QFileInfo info(candidate);
    if (!info.isFile())
        return std::nullopt;
    auto canonical = info.canonicalFilePath();
    return canonical.isEmpty() ? std::nullopt : std::optional{std::move(canonical)};
}

[[nodiscard]] bool isTrackerXmlFile(const QString& path)
{
    return path.endsWith(".trk", Qt::CaseInsensitive);
}

/// The `.trk` member names of each archive one operation looks at, read once per archive.
class ArchiveMembers
{
  public:
    explicit ArchiveMembers(std::function<void(const QString&)> reading = {}) : m_Reading(std::move(reading))
    {}

    [[nodiscard]] bool contains(const QString& archive, const QString& member)
    {
        auto found = m_Names.find(archive);
        if (found == m_Names.end())
        {
            if (m_Reading)
                m_Reading(archive);
            found = m_Names.emplace(archive, trackerArchiveProjectNames(archive)).first;
        }
        return found->second && found->second->contains(archiveMemberKey(member));
    }

  private:
    std::function<void(const QString&)> m_Reading;
    std::map<QString, std::optional<QSet<QString>>> m_Names;
};

/// The existing target that `slot` names, joined to `base` unless that is empty. ResourceLoader never reads a path
/// with an archive marker as a plain file, so a slot naming an archive member names that member or nothing.
[[nodiscard]] std::optional<TabsetTarget> existingTarget(const QString& slot, const QString& base, ArchiveMembers& members)
{
    const auto joined = [&](const QString& path)
    {
        return base.isEmpty() ? path : QDir(base).filePath(path);
    };
    if (const auto named = tabsetArchiveMember(slot.toStdString()))
    {
        const auto archive = existingFile(joined(QString::fromStdString(named->archive)));
        auto member = QString::fromStdString(named->member);
        if (!archive || !members.contains(*archive, member))
            return std::nullopt;
        return TabsetTarget{.file = *archive, .member = std::move(member)};
    }
    return existingFile(joined(slot)).transform([](QString file) { return TabsetTarget{.file = std::move(file)}; });
}

[[nodiscard]] std::optional<TabsetTarget>
resolveTarget(const TabsetEntry& entry, const QString& tabsetDirectory, const QString& workingDirectory, ArchiveMembers& members)
{
    const auto relative = QString::fromStdString(entry.relative);
    if (!relative.isEmpty() && QDir::isRelativePath(QDir::fromNativeSeparators(relative)))
    {
        // java.io.File(parent, child) joins even an absolute child, so only relative slots use these bases.
        for (const auto& base : {tabsetDirectory, workingDirectory})
            if (!base.isEmpty())
                if (auto found = existingTarget(relative, base, members))
                    return found;
    }
    return entry.absolute.and_then([&](const std::string& absolute)
                                   { return existingTarget(QString::fromStdString(absolute), {}, members); });
}

class Expansion
{
  public:
    Expansion(QString workingDirectory, const std::atomic_bool* cancelled, const TabsetFiles& files)
        : m_WorkingDirectory(std::move(workingDirectory)), m_Cancelled(cancelled), m_Files(files), m_Members(files.reading)
    {}

    void expand(const QString& tabsetPath, const TrackerTabset& tabset, int depth)
    {
        m_Stack.push_back(tabsetIdentityKey(tabsetPath));
        const auto base = tabsetBase(tabset, tabsetPath);
        for (const auto& entry : tabset.entries)
        {
            checkCancellation();
            if (m_Full)
                break;
            if (m_Items.size() >= MAX_TABSET_ENTRIES)
            {
                // Report the bound once; enclosing tabsets stop at the same point.
                append(entry, tabsetPath, TabsetItemStatus::TooMany);
                m_Full = true;
                break;
            }
            const auto target = resolveTarget(entry, base, m_WorkingDirectory, m_Members);
            if (!target)
            {
                append(entry, tabsetPath, TabsetItemStatus::Missing);
                continue;
            }
            const auto* file = &target->file;
            // Canonical keys keep large sets linear; hard-linked aliases may still open separately.
            const auto key = tabsetIdentityKey(*file);
            if (!target->member.isEmpty())
            {
                // A member opens once, and not after its whole archive, which shows every member.
                if (m_Seen.contains(key) || !m_Seen.insert(tabsetTargetKey(*file, target->member)).second)
                    append(entry, tabsetPath, TabsetItemStatus::Duplicate);
                else
                    append(entry, tabsetPath, TabsetItemStatus::Resolved, *file, {}, target->member);
                continue;
            }
            if (std::ranges::find(m_Stack, key) != m_Stack.end())
            {
                append(entry, tabsetPath, TabsetItemStatus::Cycle);
                continue;
            }
            if (!m_Seen.insert(key).second)
            {
                append(entry, tabsetPath, TabsetItemStatus::Duplicate);
                continue;
            }
            if (m_Files.reading)
                m_Files.reading(*file);
            // Only a TFrame root needs a full parse; experiments are parsed once, when they are opened.
            if (!isTrackerXmlFile(*file) || !isTrackerTabsetFile(*file))
            {
                append(entry, tabsetPath, TabsetItemStatus::Resolved, *file);
                continue;
            }
            if (m_Files.tabset)
                m_Files.tabset(*file);
            if (depth + 1 >= MAX_TABSET_DEPTH)
            {
                append(entry, tabsetPath, TabsetItemStatus::TooDeep, *file);
                continue;
            }
            auto nested = readTrackerTabset(*file);
            if (!nested)
            {
                append(entry, tabsetPath, TabsetItemStatus::Unreadable, *file, std::move(nested).error());
                continue;
            }
            expand(*file, *nested, depth + 1);
        }
        m_Stack.pop_back();
    }

    void markSeen(const QString& file)
    {
        m_Seen.insert(tabsetIdentityKey(file));
    }

    [[nodiscard]] std::vector<TabsetItem> take() &&
    {
        return std::move(m_Items);
    }

  private:
    void checkCancellation() const
    {
        if (m_Cancelled && m_Cancelled->load())
            throw ProjectError("Workspace opening canceled.");
    }

    void append(const TabsetEntry& entry,
                const QString& tabset,
                TabsetItemStatus status,
                QString file = {},
                std::string diagnostic = {},
                QString member = {})
    {
        m_Items.push_back({.entry = entry,
                           .tabset = tabset,
                           .file = std::move(file),
                           .member = std::move(member),
                           .status = status,
                           .diagnostic = std::move(diagnostic)});
    }

    QString m_WorkingDirectory;
    const std::atomic_bool* m_Cancelled;
    const TabsetFiles& m_Files;
    ArchiveMembers m_Members;
    std::vector<QString> m_Stack;
    std::set<QString> m_Seen;
    std::vector<TabsetItem> m_Items;
    bool m_Full = false;
};

} // namespace

QString tabsetIdentityKey(const QString& canonical)
{
    // The file system's own identity, as sameLocalFile compares files: case variants, hard links and short names
    // of one file agree on every volume. A missing file keys by its name.
    if (auto identity = localFileIdentity(canonical))
        return *std::move(identity);
    // NTFS compares names case-insensitively by default; macOS volumes may be case-sensitive, where folding would
    // silently drop a distinct file, so only Windows folds.
#ifdef Q_OS_WIN
    return canonical.toCaseFolded();
#else
    return canonical;
#endif
}

bool isTrackerTabset(std::string_view xml)
{
    return rootClass(xml.substr(0, static_cast<std::size_t>(MAX_ROOT_PROBE_BYTES))) == TRACKER_TABSET_CLASS;
}

bool isTrackerTabsetFile(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.isSequential())
        return false;
    // The root line decides; stop there instead of reading an experiment of up to 32 MiB.
    const auto head = file.read(MAX_ROOT_PROBE_BYTES);
    return isTrackerTabset(std::string_view(head.constData(), static_cast<std::size_t>(head.size())));
}

std::expected<TrackerTabset, std::string> parseTrackerTabset(std::string_view xml)
{
    if (xml.size() > MAX_TRACKER_XML_BYTES)
        return std::unexpected("The tabset is too large.");
    std::shared_ptr<const osp::Source> source;
    try
    {
        // Tracker import's reader and diagnostics (line numbers, the Windows-1252 hint).
        source = detail::parseTrackerXml(xml);
    }
    catch (const ProjectError& error)
    {
        return std::unexpected(error.what());
    }
    const auto load = tracker::loadTabset(*source);
    if (load.className != tracker::TFRAME_CLASS)
        return std::unexpected("Expected a Tracker tabset.");
    // Tracker reads the last of repeated properties; which one a writer meant is unknown, so MoTrack refuses.
    if (load.tabsProperties > 1)
        return std::unexpected("The tabset repeats its tabs property.");
    TrackerTabset result{.entries = {}, .basepath = load.basepath ? std::optional{*load.basepath} : std::nullopt};
    if (!load.tabs)
        return result; // TFrame.Loader reads only "tabs"; unknown properties are ignored as in Tracker.
    if (const auto& tabs = source->node(*load.tabs);
        tabs.type != osp::PropertyType::Array || tabs.className != tracker::STRING_MATRIX_CLASS)
        return std::unexpected("The tabset's tabs property must be a string matrix.");
    if (load.tabElements.size() > MAX_TABSET_ENTRIES)
        return std::unexpected("The tabset lists too many files.");
    std::vector<std::pair<std::size_t, TabsetEntry>> indexed;
    for (const auto& tab : load.tabElements)
    {
        const auto index = strictIndex(*source, tab.element);
        if (!index)
            return std::unexpected("The tabset's tabs property has an unexpected element.");
        auto entry = parseEntry(*source, tab);
        if (!entry)
            return std::unexpected(std::move(entry).error());
        indexed.emplace_back(*index, std::move(*entry));
    }
    // Deliberately lenient: OSP sizes an array from its last element, so Tracker cannot load out-of-order indices,
    // but MoTrack accepts any unique dense order.
    std::ranges::stable_sort(indexed, {}, &std::pair<std::size_t, TabsetEntry>::first);
    if (std::ranges::adjacent_find(indexed, {}, &std::pair<std::size_t, TabsetEntry>::first) != indexed.end())
        return std::unexpected("The tabset repeats an entry index.");
    // A null String[] element is simply absent from OSP output; Tracker would fail on it, so it is not skipped here.
    if (!indexed.empty() && indexed.back().first + 1 != indexed.size())
        return std::unexpected("The tabset has a missing entry.");
    for (auto& entry : indexed | std::views::values)
    {
        result.entries.push_back(std::move(entry));
    }
    return result;
}

std::expected<TrackerTabset, std::string> readTrackerTabset(const QString& path)
{
    auto bytes = readBounded(path);
    if (!bytes)
        return std::unexpected(std::move(bytes).error());
    return parseTrackerTabset(*bytes);
}

std::optional<TabsetArchiveMember> tabsetArchiveMember(std::string_view path)
{
    // ResourceLoader.isZipEntry: the first "!/" after an archive extension. Tracker writes forward slashes.
    constexpr std::string_view MARKER = "!/";
    constexpr std::string_view EXTENSION = ".trz";
    const auto marker = path.find(MARKER);
    if (marker == std::string_view::npos || marker < EXTENSION.size() || marker + MARKER.size() == path.size())
        return std::nullopt;
    const auto archive = path.substr(0, marker);
    const auto lower = [](char character)
    {
        return character >= 'A' && character <= 'Z' ? static_cast<char>(character - 'A' + 'a') : character;
    };
    if (!std::ranges::equal(archive.substr(archive.size() - EXTENSION.size()), EXTENSION, {}, lower))
        return std::nullopt;
    return TabsetArchiveMember{.archive = std::string(archive), .member = std::string(path.substr(marker + MARKER.size()))};
}

std::optional<TabsetTarget> resolveTabsetTarget(const TabsetEntry& entry, const QString& tabsetDirectory, const QString& workingDirectory)
{
    ArchiveMembers members;
    return resolveTarget(entry, tabsetDirectory, workingDirectory, members);
}

std::optional<QString> resolveTabsetEntry(const TabsetEntry& entry, const QString& tabsetDirectory, const QString& workingDirectory)
{
    return resolveTabsetTarget(entry, tabsetDirectory, workingDirectory)
        .transform([](TabsetTarget&& target) { return std::move(target.file); });
}

QString tabsetTargetKey(const QString& canonical, const QString& member)
{
    const auto key = tabsetIdentityKey(canonical);
    return member.isEmpty() ? key : key + "!/" + archiveMemberKey(member);
}

QString tabsetBase(const TrackerTabset& tabset, const QString& tabsetPath)
{
    return tabset.basepath ? QString::fromStdString(*tabset.basepath) : QFileInfo(tabsetPath).absolutePath();
}

std::vector<TabsetItem>
expandTrackerTabset(const QString& path, const QString& workingDirectory, const std::atomic_bool* cancelled, const TabsetFiles& files)
{
    if (cancelled && cancelled->load())
        throw ProjectError("Workspace opening canceled.");
    const auto physical = existingFile(path);
    if (!physical)
        throw ProjectError("The tabset file is unavailable.");
    auto tabset = readTrackerTabset(*physical);
    if (!tabset)
        throw ProjectError(tabset.error());
    Expansion expansion(workingDirectory, cancelled, files);
    expansion.markSeen(*physical);
    expansion.expand(*physical, *tabset, 0);
    return std::move(expansion).take();
}

} // namespace motrack
