#pragma once

#include "native_set_input.hpp"
#include "save_state.hpp"
#include "workspace_session.hpp"

#include <QString>
#include <QUuid>

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace motrack
{

struct OpenedSet
{
    QUuid set;
    std::vector<WorkspaceSession::OpenedSource> sources;
};

/// What would be lost if a set were closed now. The window asks once about all of it.
struct SetChanges
{
    std::vector<QUuid> documents; ///< Experiments with edits that are not saved, also hidden ones.
    bool membership = false;      ///< A source was added or removed since the last save, or a member of a group.
    /// The last save is in doubt: the drive could not confirm it, or nobody can say what is in the file now.
    bool unconfirmed = false;
    /// What these answers are about. After another edit, also one that is undone, the changes are no longer equal.
    std::uint64_t membershipRevision = 0;
    std::vector<std::pair<QUuid, std::uint64_t>> revisions;

    [[nodiscard]] bool any() const noexcept
    {
        return !documents.empty() || membership || unconfirmed;
    }
    bool operator==(const SetChanges&) const = default;
};

/// The sets of a workspace session (docs/workspace-sessions.md, "Several experiments in one .motrack"). **A set is the
/// sources of one version-8 file, which are always saved together.** Each source keeps its own records and histories, as
/// any other one. The set has the target, the save ID, the membership and its revision. It is up to date only if all of its
/// sources are. Owner thread only, and nothing here asks the file system. Unknown IDs throw ProjectError.
class WorkspaceSets
{
  public:
    /// `WorkspaceSession` makes the only one.
    explicit WorkspaceSets(WorkspaceSession& session) noexcept : m_Session(session)
    {}

    /// Takes over all sources of a file, or throws and takes none. Its tabs get the stored order. If no shown experiment
    /// could be opened, the first other one is shown.
    [[nodiscard]] OpenedSet adopt(PreparedSet& incoming, WorkspaceActivation activation = WorkspaceActivation::SelectNew);

    [[nodiscard]] std::vector<QUuid> sets() const;
    /// The set of a source, or nothing if it has a file of its own.
    [[nodiscard]] std::optional<QUuid> setOf(QUuid source) const;
    /// In the order of the file, and then the added ones.
    [[nodiscard]] std::vector<QUuid> sources(QUuid set) const;
    /// The file that the set was opened from.
    [[nodiscard]] const QString& sourcePath(QUuid set) const;
    /// Where it saves to. Empty if its file is damaged, until it was saved to another one.
    [[nodiscard]] const QString& savePath(QUuid set) const;
    /// The save ID of the file that the set was opened from or last saved to. It can show that the file changed, but never
    /// that two files are the same.
    [[nodiscard]] QUuid saveId(QUuid set) const;
    /// The sources that could not be opened. They are only in the file that the set was opened from.
    [[nodiscard]] const std::vector<StoppedSource>& stopped(QUuid set) const;

    /// Moves an open source with its histories into the set. Its own file stays as it is, and the source does not save there
    /// any more. False if it cannot join now: a save or recovery of it is pending or an interrupted save is unfinished, it
    /// is in a set already, or the set is full.
    [[nodiscard]] bool add(QUuid set, QUuid source);
    /// Removes a source with all of its experiments from the set and closes it. The file changes only with the next save.
    /// All views must be hidden and destroyed. False if there is one, if the source has changes and `discard` does not
    /// confirm that, if it is the last one of the set, or while something other than a save of the set uses it.
    [[nodiscard]] bool remove(QUuid source, WorkspaceDiscard discard = WorkspaceDiscard::RejectModified);

    [[nodiscard]] bool isModified(QUuid set) const;
    [[nodiscard]] SetChanges changes(QUuid set) const;
    /// Whether hiding this document leaves its set without a view. That is when the window asks about `changes`. Hiding
    /// removes nothing from the set.
    [[nodiscard]] bool isLastView(QUuid document) const;
    /// Closes the set. All views must be hidden and destroyed. False if there is one, while a save is pending, or if there
    /// are changes other than `agreed`, which the user wants to lose. So an edit after the question is never lost.
    [[nodiscard]] bool release(QUuid set, const std::optional<SetChanges>& agreed = {});

  private:
    friend class WorkspaceSession;
    using Source = WorkspaceSession::Source;
    using Entry = WorkspaceSession::Entry;
    struct Set
    {
        QUuid id;
        SaveState state;
        QUuid saveId;
        std::uint64_t membership = 0;
        std::optional<std::uint64_t> savedMembership = 0;
        std::vector<StoppedSource> stopped;
        std::shared_ptr<const ProtectedOriginal> original; ///< Also if its sources are gone.
        QUuid selected;                                    ///< The document that was last selected.
    };

    [[nodiscard]] Set& find(QUuid set);
    [[nodiscard]] const Set& find(QUuid set) const;
    [[nodiscard]] std::vector<const Entry*> entries(QUuid set) const;
    [[nodiscard]] bool isShown(QUuid document) const;
    [[nodiscard]] bool usesOperation(QUuid set) const;
    void erase(QUuid source);
    /// The session tells which document was selected.
    void selected(QUuid document);

    WorkspaceSession& m_Session;
    std::vector<std::unique_ptr<Set>> m_Sets;
};

} // namespace motrack
