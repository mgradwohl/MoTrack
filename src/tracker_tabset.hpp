#pragma once

#include <QString>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace motrack
{

inline constexpr std::string_view TRACKER_TABSET_CLASS = "org.opensourcephysics.cabrillo.tracker.TFrame";
/// Bounds one tabset file and the complete expansion of nested tabsets.
inline constexpr std::size_t MAX_TABSET_ENTRIES = 256;
inline constexpr int MAX_TABSET_DEPTH = 8;

/// One saved Tracker tab reference: `TFrame.Loader` writes a `String[2]` of {absolute, relative} paths with
/// forward slashes. `relative` is relative to the tabset's directory, or a copy of the absolute path when no
/// common ancestor lies within five parent directories. Tracker tolerates a missing absolute path.
struct TabsetEntry
{
    std::optional<std::string> absolute;
    std::string relative;
    bool operator==(const TabsetEntry&) const = default;
};

/// A tabset as OSP's line-oriented reader reads it (`motrack_osp`, as Tracker does), with its entries in index order.
struct TrackerTabset
{
    std::vector<TabsetEntry> entries;
    /// The TFrame's `getString("basepath")`: a saved string property of that name replaces the tabset's folder as
    /// the first base for relative paths, in Tracker and here. Tracker itself never writes one.
    std::optional<std::string> basepath{};
};

/// True when OSP would read a Tracker `TFrame` (tabset) root: the first of the first ten lines that contains
/// `<object class=` names that class (XMLControlElement.readInput). Only that line is examined, so experiments are
/// not parsed twice; parseTrackerTabset then reads the whole document.
[[nodiscard]] bool isTrackerTabset(std::string_view xml);
/// isTrackerTabset for the start of a local file. Unreadable files are not tabsets.
[[nodiscard]] bool isTrackerTabsetFile(const QString& path);
/// Read a bounded `TFrame` document with `motrack_osp`. Errors describe unreadable XML (as Tracker import reports
/// it), another root or an invalid `tabs` array. A tabset without a `tabs` property is valid and empty, as in
/// Tracker. MoTrack also reads entries whose `[n]` indices are out of order, which Tracker cannot.
[[nodiscard]] std::expected<TrackerTabset, std::string> parseTrackerTabset(std::string_view xml);
/// parseTrackerTabset of a local file, bounded like Tracker import.
[[nodiscard]] std::expected<TrackerTabset, std::string> readTrackerTabset(const QString& path);
/// The key of a file at a canonical path, which duplicates, cycles and listed files compare: its identity
/// (localFileIdentity), or its name for a file without one, case-folded on Windows only.
[[nodiscard]] QString tabsetIdentityKey(const QString& canonical);

/// A tabset path that names an experiment inside an archive, in Java's zip-entry spelling `lab.trz!/run.trk`: the text
/// before the first `!/` (which must end in `.trz`, in any case) and the member name after it. OSP's ResourceLoader
/// reads such a path as that archive member (isZipEntry), and TFrame.Loader opens just that member as a tab.
struct TabsetArchiveMember
{
    std::string archive;
    std::string member;
    bool operator==(const TabsetArchiveMember&) const = default;
};
[[nodiscard]] std::optional<TabsetArchiveMember> tabsetArchiveMember(std::string_view path);

/// What an entry names: a canonical physical file, or one `.trk` member of the canonical archive `file`.
struct TabsetTarget
{
    QString file;
    QString member{}; ///< As the entry spells it; empty for the whole file.
    bool operator==(const TabsetTarget&) const = default;
};
/// Resolve an existing file in Tracker's order: relative to the tabset directory, relative to the working
/// directory, then the absolute path. A relative slot that is itself absolute only uses the absolute fallback.
/// A slot naming an archive member resolves only where that archive exists and lists the member (an exact name,
/// compared in NFC), as ResourceLoader moves on to the next path when the zip entry is missing.
[[nodiscard]] std::optional<TabsetTarget>
resolveTabsetTarget(const TabsetEntry& entry, const QString& tabsetDirectory, const QString& workingDirectory);
/// resolveTabsetTarget's file: the archive, for an entry naming one of its members.
[[nodiscard]] std::optional<QString>
resolveTabsetEntry(const TabsetEntry& entry, const QString& tabsetDirectory, const QString& workingDirectory);
/// The key that identifies a resolved entry's target among a tabset's items: the file's identity key, followed by
/// `!/` and the member's NFC name for an archive member.
[[nodiscard]] QString tabsetTargetKey(const QString& canonical, const QString& member);
/// The folder a tabset's relative paths are resolved against: its saved `basepath`, or the tabset file's folder.
[[nodiscard]] QString tabsetBase(const TrackerTabset& tabset, const QString& tabsetPath);

enum class TabsetItemStatus : std::uint8_t
{
    Resolved,
    Missing,
    Duplicate,
    Cycle,
    Unreadable,
    TooDeep,
    TooMany,
};

/// One tab reference in open order. Nested tabsets are expanded in place and do not appear themselves.
struct TabsetItem
{
    TabsetEntry entry;
    /// Physical tabset file that listed this entry.
    QString tabset;
    /// Canonical physical file when Resolved; the unreadable nested tabset when Unreadable; otherwise empty.
    QString file;
    /// The archive member a Resolved entry names (`file` is then the archive), as the entry spells it; otherwise empty.
    QString member{};
    TabsetItemStatus status = TabsetItemStatus::Missing;
    /// Parser or read diagnostic for Unreadable nested tabsets.
    std::string diagnostic{};
};

/// Read `path` and resolve every entry, expanding nested tabsets depth-first. Each physical file appears once:
/// later references are Duplicate, a tabset already being expanded is Cycle. An archive member appears once too, and
/// not after its whole archive, which opens every member. Cancellation and an unreadable top-level file throw
/// ProjectError; problems inside nested tabsets are reported as items instead.
///
/// `files` hears of the files below `path`, whatever becomes of their items.
struct TabsetFiles
{
    /// Before anything of this physical file is read: a listed file, or an archive that is searched for a member. An
    /// archive can be reported again.
    std::function<void(const QString& file)> reading{};
    /// The file just reported is a tabset, and its entries are read next. Also if that fails or it is nested too deep.
    std::function<void(const QString& file)> tabset{};
};
[[nodiscard]] std::vector<TabsetItem> expandTrackerTabset(const QString& path,
                                                          const QString& workingDirectory,
                                                          const std::atomic_bool* cancelled = nullptr,
                                                          const TabsetFiles& files = {});

} // namespace motrack
