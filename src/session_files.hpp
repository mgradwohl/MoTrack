#pragma once

#include "local_media_path.hpp"
#include "save_targets.hpp"

#include <QString>
#include <QStringList>
#include <QUuid>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <vector>

namespace motrack
{

/// What a file is for one workspace session.
enum class SessionFile : std::uint8_t
{
    None,
    PossiblyOriginal, ///< Nobody can say that it is not a file that was opened.
    SaveTarget,       ///< An open project saves to it, or did, or is about to.
    Original          ///< It was opened in this session, also if its project is closed now.
};

class SessionFiles;

/// A file that was found to open it, but whose contents are not known. Both its place and the file itself count: a renamed
/// file keeps its identity, size and time. Without a stamp, it is only found in its place.
struct UnreadFile
{
    QString place;
    std::optional<LocalFileStamp> stamp{};

    bool operator==(const UnreadFile&) const = default;
};
/// This asks the file system.
[[nodiscard]] UnreadFile unreadFile(const QString& path);

/// A file that is being read to open it. Until this is destroyed, it is an original, also under a new name.
class OpeningFile
{
  public:
    OpeningFile(std::shared_ptr<SessionFiles> files, const QString& path);
    ~OpeningFile();
    OpeningFile(const OpeningFile&) = delete;
    OpeningFile& operator=(const OpeningFile&) = delete;
    OpeningFile(OpeningFile&&) = delete;
    OpeningFile& operator=(OpeningFile&&) = delete;
    /// What was read from it. Then its contents count too, as for an opened file.
    void read(const KnownTarget& file);

  private:
    std::shared_ptr<SessionFiles> m_Files;
};

/// The file that a save is about to write, from before its first byte until its project knows the result. So another project does
/// not replace a file that was written a moment ago. A request has one, and it ends with the request at the latest.
class SaveClaim
{
  public:
    SaveClaim(std::shared_ptr<SessionFiles> files, const QUuid& source);
    ~SaveClaim();
    SaveClaim(const SaveClaim&) = delete;
    SaveClaim& operator=(const SaveClaim&) = delete;
    SaveClaim(SaveClaim&&) = delete;
    SaveClaim& operator=(SaveClaim&&) = delete;
    /// Call it before `SessionFiles::otherUser`. It asks nothing, and replaces what this claim had before.
    void take(const QString& path);
    /// The save wrote nothing, or its project knows the file now.
    void release();

  private:
    std::shared_ptr<SessionFiles> m_Files;
    QUuid m_Source;
};

/// Who uses a file that another project wants to replace.
struct FileUser
{
    std::optional<QUuid> source; ///< Nothing while the file is still being opened.
};

/// The files of all projects in one workspace session. The session and its requests share it, so a writer also sees a
/// project that was opened after its request. It ends with the session. Any thread may call it. `check` and `otherUser`
/// ask the file system, and OpeningFile also waits for a replacement. The others do neither, so the GUI thread can call them.
class SessionFiles
{
  public:
    /// A source joined the session, or a document joined this source. `files`: all of its SaveState::openedFiles.
    void opened(const QUuid& source, std::vector<KnownTarget> files, std::shared_ptr<SaveTargets> targets);
    /// Where the source saves to now. `targets` above also knows the files of saves that have not been completed yet.
    void savesTo(const QUuid& source, const QStringList& paths);
    /// The source saves nowhere any more. Its files stay originals until the session ends.
    void closed(const QUuid& source);
    /// Files that were opened but belong to no source, as a tabset. They are originals until the session ends.
    void openedForSession(const std::vector<KnownTarget>& files);
    /// The same if its contents are not known. Without a stamp, it adds nothing if more is known of the file in this place.
    void openedForSession(const UnreadFile& file);

    /// How many files are kept that no open source has: each known state of a file, and those without known contents. For tests.
    [[nodiscard]] std::size_t closedOriginals() const;

    /// With `cancelled` set, the answer says nothing.
    [[nodiscard]] SessionFile check(const QString& path, const std::atomic_bool* cancelled = nullptr) const;
    /// Who would lose saved work if `source` replaced this file: another project that saves to it now or has a claim on it, or
    /// one that is just being opened from it. With the `own` claim of the save, only claims that were taken before it count. So if
    /// two saves want the same file, exactly the first one gets it. Another spelling of the name or a link to the file counts too. A file
    /// that a project was only opened from does not, and neither does one that `source` itself saves to. To keep the answer true, call
    /// `replacing` before and hold it until the file is replaced.
    [[nodiscard]] std::optional<FileUser> otherUser(const QString& path, const QUuid& source, const SaveClaim* own = nullptr) const;
    /// A writer keeps this from before its last `check` or `otherUser` until it has replaced the file. Meanwhile, no worker
    /// begins to read a file to open it (OpeningFile). So an open reads the file either before the writer looks, and then
    /// the file is refused, or after the replacement.
    [[nodiscard]] std::shared_lock<std::shared_mutex> replacing();

  private:
    friend class OpeningFile;
    friend class SaveClaim;
    struct Opening
    {
        const OpeningFile* owner;
        UnreadFile file;
        std::optional<KnownTarget> read;
    };
    struct Claim
    {
        const SaveClaim* owner;
        QUuid source;
        QString path;
    };
    struct Source
    {
        QUuid id;
        std::vector<KnownTarget> originals;
        QStringList saves;
        std::shared_ptr<SaveTargets> targets;
    };

    /// With m_Mutex locked.
    void keepOriginals(const std::vector<KnownTarget>& files);

    mutable std::mutex m_Mutex;
    std::vector<Source> m_Sources;
    std::vector<KnownTarget> m_Originals; ///< Of no open source. Each state of a file is there once.
    std::vector<UnreadFile> m_Unread;     ///< The same, if the contents are not known.
    std::vector<Opening> m_Openings;
    std::vector<Claim> m_Claims; ///< In the order in which they were taken.
    /// Taken before the other locks, and before a ReplacementPermit: a copy of media does not run on the thread for saves. Only a
    /// worker waits for it, because only OpeningFile takes it alone. Nobody may take it twice: if another thread waits for it
    /// alone, the second time can wait for ever.
    std::shared_mutex m_Replacements;
};

} // namespace motrack
