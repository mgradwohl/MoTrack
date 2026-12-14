#pragma once

#include "legacy_project.hpp"
#include "model/commands.hpp"
#include "native_file_writer.hpp"
#include "native_replacement_calls.hpp"
#include "workspace_document.hpp"

#include <QFile>
#include <QFileInfo>
#include <QString>

#include <cerrno>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace motrack::test
{

enum class Call : std::uint8_t
{
    Create,
    Claim,
    OpenOwn,
    Keep,
    OpenTarget,
    ReadOnly,
    TakeRights,
    Sync,
    Rename,
    PlainRename,
    ByName,
    Links,
    Remove,
    RemoveByName,
    SyncFolder,
    CreateFolder,
    RenameFolder,
    FillFolder,
    RemoveFolder
};

struct CallEvent
{
    Call call = Call::Create;
    int number = 0; ///< From 1.
    QString path;   ///< For a rename, the new name. For `Sync`, the name with which the file was made. Otherwise empty without a path.
};

/// The calls of this system, with a hook before and after each one. `answer` can replace a call by what it would say.
///
/// With `likeWindows`, Linux and macOS have the calls of Windows too, made from their own ones: a file can be deleted on
/// close, the older renames exist, and they fail while this process has a file open that Windows would not replace then.
/// Windows uses its real calls.
class HookedCalls final : public detail::ReplacementCalls
{
  public:
    std::function<void(const CallEvent&)> before;
    std::function<std::optional<detail::CallAnswer>(const CallEvent&)> answer;
    std::function<void(const CallEvent&)> after;
    std::function<void(const QString&)> asked; ///< Before each question whether a name is in use.
    std::function<void()> paused;              ///< Instead of each wait for a file that is in use.
    int pauses = 0;
    /// What each call answered, for a report.
    std::function<void(const CallEvent&, const detail::CallAnswer&)> said;
    std::vector<CallEvent> log;
    bool likeWindows = false;
    bool keepOnlySaysSo = false; ///< The deletion on close stays on, though the call says that it worked.
    bool noRefusal = false;      ///< There is no rename that must not replace anything.
    detail::CallResult lostAnswer = detail::CallResult::Failed;
    QString loseAnswerFor;                      ///< The first rename to this name works, and says that it failed.
    bool ignoresRefusal = false;                ///< A rename replaces a file that it should not.
    int foreignReaders = 0;                     ///< They do not let the target be replaced.
    qint64 spaceInFile = -1;                    ///< So many bytes fit into each new file.
    std::function<void(const QString&)> closed; ///< With `spaceInFile`: directly after a new file was closed, with its first name.
    std::optional<int> madeUpLinks;             ///< For the next answers of `links`, and one less each time.

    detail::OpenedFile create(const QString& path, NewFile kind) override
    {
        const auto event = begin(Call::Create, path);
        if (auto error = instead(event))
        {
            return std::unexpected(*error);
        }
        auto result = emulated() ? createEmulated(path, kind) : system().create(path, kind);
        tell(event, result);
        if (result && spaceInFile >= 0)
        {
            result = limited(path, std::move(*result));
        }
        if (result)
        {
            m_CreatedAs[result->get()] = path;
        }
        end(event);
        return result;
    }
    detail::CallAnswer claim(QFile& file) override
    {
        return run(Call::Claim, {}, [&] { return system().claim(file); });
    }
    detail::OpenedFile openOwn(const QString& path, detail::OwnAccess access) override
    {
        const auto event = begin(Call::OpenOwn, path);
        if (auto error = instead(event))
        {
            return std::unexpected(*error);
        }
        auto result = system().openOwn(path, access);
        tell(event, result);
        end(event);
        return result;
    }
    detail::CallAnswer keep(QFile& file) override
    {
        return run(Call::Keep,
                   {},
                   [&]() -> detail::CallAnswer
                   {
                       if (!emulated())
                       {
                           return keepOnlySaysSo ? detail::CallAnswer{} : system().keep(file);
                       }
                       const auto found = m_New.find(&file);
                       if (found == m_New.end())
                       {
                           return {.result = detail::CallResult::Failed, .error = EBADF, .cause = "closed"};
                       }
                       found->second->deletedOnClose = found->second->deletedOnClose && keepOnlySaysSo;
                       return {};
                   });
    }
    detail::OpenedFile openTarget(const QString& path) override
    {
        const auto event = begin(Call::OpenTarget, path);
        m_Target = path;
        if (auto error = instead(event))
        {
            return std::unexpected(*error);
        }
        auto result = system().openTarget(path);
        tell(event, result);
        if (result && emulated())
        {
            auto counted = std::make_unique<CountedFile>(path, m_OpenTargets);
            // A descriptor of its own, so that closing this one closes the file.
            if (counted->QFile::open(QIODevice::ReadOnly | QIODevice::Unbuffered))
            {
                result = std::move(counted);
            }
        }
        end(event);
        return result;
    }
    bool readOnly(const QString& path, QFile& open) override
    {
        const auto event = begin(Call::ReadOnly, path);
        const bool result = system().readOnly(path, open);
        end(event);
        return result;
    }
    void takeRights(QFile& file, QFile& old) override
    {
        const auto event = begin(Call::TakeRights, {});
        system().takeRights(file, old);
        end(event);
    }
    detail::CallAnswer sync(QFile& file) override
    {
        return run(Call::Sync, m_CreatedAs[&file], [&] { return system().sync(file); });
    }
    detail::CallAnswer rename(QFile& file, const QString& from, const QString& to, detail::IfExists exists) override
    {
        return run(Call::Rename,
                   to,
                   [&]
                   {
                       if (noRefusal && exists == detail::IfExists::Refuse)
                       {
                           return failure(detail::CallResult::NotSupported);
                       }
                       auto result = system().rename(file, from, to, ignoresRefusal ? detail::IfExists::Replace : exists);
                       return moved(file, to, result);
                   });
    }
    [[nodiscard]] bool hasOlderWays() const override
    {
        return emulated() || system().hasOlderWays();
    }
    detail::CallAnswer plainRename(QFile& file, const QString& from, const QString& to, detail::IfExists exists) override
    {
        return run(Call::PlainRename,
                   to,
                   [&]
                   {
                       if (!emulated())
                       {
                           return foreignReaders > 0 ? blocked() : system().plainRename(file, from, to, exists);
                       }
                       return isOpen(to) || foreignReaders > 0 ? blocked() : moved(file, to, system().rename(file, from, to, exists));
                   });
    }
    detail::CallAnswer renameByName(const QString& from, const QString& to, detail::IfExists exists) override
    {
        return run(Call::ByName,
                   to,
                   [&]
                   {
                       if (!emulated())
                       {
                           return foreignReaders > 0 ? blocked() : system().renameByName(from, to, exists);
                       }
                       QFile closed(from);
                       return isOpen(to) || foreignReaders > 0 || !m_New.empty() ? blocked() : system().rename(closed, from, to, exists);
                   });
    }
    std::optional<int> links(QFile& open) override
    {
        const auto event = begin(Call::Links, {});
        auto result = system().links(open);
        if (madeUpLinks)
        {
            result = madeUpLinks;
            --*madeUpLinks;
        }
        end(event);
        return result;
    }
    detail::CallAnswer remove(QFile& file, const QString& path) override
    {
        return run(Call::Remove, path, [&] { return system().remove(file, path); });
    }
    detail::CallAnswer removeByName(const QString& path) override
    {
        return run(Call::RemoveByName, path, [&] { return system().removeByName(path); });
    }
    /// No event of its own, because it changes nothing.
    std::optional<bool> present(const QString& path) override
    {
        if (asked)
        {
            asked(path);
        }
        return system().present(path);
    }
    /// Without a real wait. The other side acts in `paused`.
    void pause(int /*milliseconds*/) override
    {
        ++pauses;
        if (paused)
        {
            paused();
        }
    }
    detail::CallAnswer createFolder(const QString& path) override
    {
        return run(Call::CreateFolder, path, [&] { return system().createFolder(path); });
    }
    detail::CallAnswer renameFolder(const QString& from, const QString& to) override
    {
        return run(Call::RenameFolder, to, [&] { return system().renameFolder(from, to); });
    }
    detail::CallAnswer moveFile(const QString& from, const QString& to) override
    {
        return run(Call::FillFolder, to, [&] { return system().moveFile(from, to); });
    }
    detail::CallAnswer removeFolder(const QString& path) override
    {
        return run(Call::RemoveFolder, path, [&] { return system().removeFolder(path); });
    }
    detail::CallAnswer syncFolder(const QString& path) override
    {
        return run(Call::SyncFolder, path, [&] { return system().syncFolder(path); });
    }

    [[nodiscard]] int count(Call call) const
    {
        int result = 0;
        for (const auto& event : log)
        {
            result += event.call == call ? 1 : 0;
        }
        return result;
    }

    static detail::CallAnswer failure(detail::CallResult result = detail::CallResult::Failed)
    {
        return {.result = result, .error = 4711, .cause = "The test says no."};
    }

  private:
    struct NewFileState
    {
        QString path;
        bool deletedOnClose = false;
    };
    using NewFiles = std::map<const QFile*, std::shared_ptr<NewFileState>>;

    class DeletedFile final : public QFile
    {
      public:
        DeletedFile(const QString& path, std::shared_ptr<NewFileState> state, NewFiles& files)
            : QFile(path), m_State(std::move(state)), m_Files(files)
        {}
        ~DeletedFile() override
        {
            QFile::close();
            m_Files.erase(this);
            if (m_State->deletedOnClose)
            {
                QFile::remove(m_State->path);
            }
        }
        DeletedFile(const DeletedFile&) = delete;
        DeletedFile& operator=(const DeletedFile&) = delete;
        DeletedFile(DeletedFile&&) = delete;
        DeletedFile& operator=(DeletedFile&&) = delete;

      private:
        std::shared_ptr<NewFileState> m_State;
        NewFiles& m_Files;
    };

    class CountedFile final : public QFile
    {
      public:
        CountedFile(const QString& path, std::shared_ptr<int> count) : QFile(path), m_Count(std::move(count))
        {
            ++*m_Count;
        }
        ~CountedFile() override
        {
            --*m_Count;
        }
        CountedFile(const CountedFile&) = delete;
        CountedFile& operator=(const CountedFile&) = delete;
        CountedFile(CountedFile&&) = delete;
        CountedFile& operator=(CountedFile&&) = delete;

      private:
        std::shared_ptr<int> m_Count;
    };

    /// Fails like a full drive.
    class LimitedFile final : public QFile
    {
      public:
        LimitedFile(const QString& path, std::unique_ptr<QFile> file, qint64 space, std::function<void(const QString&)> closed)
            : QFile(path), m_Path(path), m_File(std::move(file)), m_Space(space), m_Closed(std::move(closed))
        {}
        ~LimitedFile() override
        {
            QFile::close();
            m_File.reset();
            if (m_Closed)
            {
                m_Closed(m_Path);
            }
        }
        LimitedFile(const LimitedFile&) = delete;
        LimitedFile& operator=(const LimitedFile&) = delete;
        LimitedFile(LimitedFile&&) = delete;
        LimitedFile& operator=(LimitedFile&&) = delete;

      protected:
        qint64 writeData(const char* data, qint64 size) override
        {
            if (pos() + size > m_Space)
            {
                setErrorString("The test's drive is full.");
                errno = ENOSPC;
                return -1;
            }
            return QFile::writeData(data, size);
        }

      private:
        QString m_Path;
        std::unique_ptr<QFile> m_File; ///< Owns the handle.
        qint64 m_Space;
        std::function<void(const QString&)> m_Closed;
    };

    static detail::ReplacementCalls& system()
    {
        return detail::systemReplacementCalls();
    }
    [[nodiscard]] bool emulated() const
    {
#ifdef Q_OS_WIN
        return false;
#else
        return likeWindows;
#endif
    }
    [[nodiscard]] bool isOpen(const QString& target) const
    {
        return *m_OpenTargets > 0 && target == m_Target;
    }
    static detail::CallAnswer blocked()
    {
        return {.result = detail::CallResult::Blocked, .error = 32, .cause = "The file is open."};
    }

    CallEvent begin(Call call, const QString& path)
    {
        CallEvent event{.call = call, .number = static_cast<int>(log.size()) + 1, .path = path};
        log.push_back(event);
        if (before)
        {
            before(event);
        }
        return event;
    }
    std::optional<detail::CallAnswer> instead(const CallEvent& event)
    {
        auto result = answer ? answer(event) : std::nullopt;
        if (result)
        {
            end(event);
        }
        return result;
    }
    void tell(const CallEvent& event, const detail::OpenedFile& file) const
    {
        if (said)
        {
            said(event, file ? detail::CallAnswer{} : file.error());
        }
    }
    void end(const CallEvent& event)
    {
        if (after)
        {
            after(event);
        }
    }
    template <typename Work> detail::CallAnswer run(Call call, const QString& path, const Work& work)
    {
        const auto event = begin(call, path);
        if (auto result = instead(event))
        {
            return *result;
        }
        auto result = work();
        if (said)
        {
            said(event, result);
        }
        end(event);
        const bool renames = call == Call::Rename || call == Call::PlainRename || call == Call::ByName;
        if (renames && result.done() && path == loseAnswerFor)
        {
            loseAnswerFor.clear();
            return failure(lostAnswer);
        }
        return result;
    }
    detail::CallAnswer moved(QFile& file, const QString& to, detail::CallAnswer result)
    {
        if (const auto found = m_New.find(&file); found != m_New.end() && result.done())
        {
            found->second->path = to;
        }
        return result;
    }
    detail::OpenedFile createEmulated(const QString& path, NewFile kind)
    {
        auto state = std::make_shared<NewFileState>(NewFileState{.path = path, .deletedOnClose = kind.deletedOnClose});
        auto file = std::make_unique<DeletedFile>(path, state, m_New);
        if (!file->open(QIODevice::ReadWrite | QIODevice::NewOnly | QIODevice::Unbuffered))
        {
            state->deletedOnClose = false;
            return std::unexpected(failure(QFileInfo::exists(path) ? detail::CallResult::Exists : detail::CallResult::Failed));
        }
        m_New.emplace(file.get(), std::move(state));
        return file;
    }
    [[nodiscard]] detail::OpenedFile limited(const QString& path, std::unique_ptr<QFile> file) const
    {
        const int descriptor = file->handle();
        auto result = std::make_unique<LimitedFile>(path, std::move(file), spaceInFile, closed);
        if (!result->open(descriptor, QIODevice::ReadWrite | QIODevice::Unbuffered, QFileDevice::DontCloseHandle))
        {
            return std::unexpected(failure());
        }
        return result;
    }

    NewFiles m_New;
    std::map<const QFile*, QString> m_CreatedAs; ///< A file that is open by its descriptor does not know its name.
    QString m_Target;
    std::shared_ptr<int> m_OpenTargets = std::make_shared<int>(0);
};

/// One experiment with one stored picture.
inline NativeSave smallSave(const QString& project, MediaToSave picture, const QString& destination)
{
    const QUuid id(1, 0, 0x4000, 0x80, 0, 0, 0, 0, 0, 0, 1);
    auto document = importTrackerDocument(project);
    document.project = model::resolveArchiveMedia(std::move(document.project), {std::string("old.png")});
    NativeSave save;
    save.destination = destination;
    save.media.push_back(std::move(picture));
    save.sources.emplace_back(StandaloneToSave{.id = id,
                                               .document = std::move(document),
                                               .mediaProjectPath = project,
                                               .inside = std::vector<StoredReference>{{.media = 0, .name = "picture.png"}}});
    save.view.shown.push_back(id);
    return save;
}

} // namespace motrack::test
