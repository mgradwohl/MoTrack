#pragma once

#include "save_targets.hpp"

#include <QString>
#include <QStringList>
#include <QUuid>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <vector>

namespace motrack
{

/// What a file is for one workspace session.
enum class SessionFile : std::uint8_t
{
    None,
    PossiblyOriginal, ///< Nobody can say that it is not a file that was opened.
    SaveTarget,       ///< An open project saves to it, or did.
    Original          ///< It was opened in this session, also if its project is closed now.
};

class SessionFiles;

/// A file that is being read to open it. Until this is destroyed, the file in its place is an original.
class OpeningFile
{
  public:
    OpeningFile(std::shared_ptr<SessionFiles> files, const QString& path);
    ~OpeningFile();
    OpeningFile(const OpeningFile&) = delete;
    OpeningFile& operator=(const OpeningFile&) = delete;
    OpeningFile(OpeningFile&&) = delete;
    OpeningFile& operator=(OpeningFile&&) = delete;

  private:
    std::shared_ptr<SessionFiles> m_Files;
};

/// The files of all projects in one workspace session, and the Tracker files that the session wrote beside them (#469).
/// The session and its requests share it, so a writer also sees a project that was opened after its request. It ends
/// with the session. Any thread may call it. `check`, `written` and `saved` ask the file system, and
/// OpeningFile also waits for a replacement. The others do neither, so the GUI thread can call them.
class SessionFiles
{
  public:
    /// A source joined the session, or a document joined this source. `files`: all of its SaveState::openedFiles. A file
    /// that the session wrote before and that is now opened is an original, so `written` forgets it.
    void opened(const QUuid& source, std::vector<KnownTarget> files, std::shared_ptr<SaveTargets> targets);
    /// Where the source saves to now. `targets` above also knows the files of saves that have not been completed yet.
    void savesTo(const QUuid& source, const QStringList& paths);
    /// The source saves nowhere any more. Its files stay originals until the session ends.
    void closed(const QUuid& source);
    /// Files that were opened but belong to no source, as a tabset. They are originals until the session ends.
    void openedForSession(const std::vector<KnownTarget>& files);
    /// The same if only the name is known. Then only the file in this place counts, and not one that was moved away. It
    /// adds nothing if a state of the file in this place is known already.
    void openedForSession(const QString& path);

    /// How many states of files are kept that no open source has. For tests.
    [[nodiscard]] std::size_t closedOriginals() const;

    /// With `cancelled` set, the answer says nothing.
    [[nodiscard]] SessionFile check(const QString& path, const std::atomic_bool* cancelled = nullptr) const;
    /// Another number than before if `check` could have another answer because of the session itself.
    [[nodiscard]] std::uint64_t generation() const;
    /// A writer keeps this from its last `generation` until it has replaced the file. Meanwhile, no worker begins to read a
    /// file to open it (OpeningFile). So an open reads the file either before the writer looks, and then the file is
    /// refused, or after the replacement.
    [[nodiscard]] std::shared_lock<std::shared_mutex> replacing();

    /// The states in which the session left this file, as SaveTargets::known. Empty if it did not write it.
    [[nodiscard]] std::vector<TargetState> written(const QString& path, const QString& place) const;
    void saved(KnownTarget file);

  private:
    friend class OpeningFile;
    struct Opening
    {
        const OpeningFile* owner;
        QString place;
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
    QStringList m_OriginalNames;          ///< The same, if only the name is known.
    std::vector<Opening> m_Openings;
    std::shared_mutex m_Replacements; ///< Taken before m_Mutex.
    std::uint64_t m_Generation = 0;
    SaveTargets m_Written; ///< It has a lock of its own.
};

} // namespace motrack
