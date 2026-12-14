#include "save_names.hpp"

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QSet>

#include <algorithm>
#include <array>

namespace motrack
{

QString suggestedSavePath(const QString& source, const QString& suffix)
{
    if (source.isEmpty())
        return {};
    const QFileInfo file(source);
    const auto folder = file.absoluteDir();
    const auto base = file.completeBaseName();
    const auto named = [&folder](const QString& name, const QString& ending)
    {
        return folder.filePath(name + '.' + ending);
    };
    const std::array<QString, 4> endings{"motrack", "trk", "trz", "zip"};
    // Project files open with an extension in any letter case. Where names respect case, only the folder shows Lab.TRK.
    QSet<QString> projects;
    QDirIterator names(folder.path(), QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    while (names.hasNext())
    {
        names.next();
        const auto found = names.fileInfo();
        const auto name = found.completeBaseName();
        if (const auto ending = found.suffix().toLower(); name.startsWith(base) && std::ranges::contains(endings, ending) && found != file)
            projects.insert(name + '.' + ending);
    }
    const auto taken = [&](const QString& name)
    {
        return QFileInfo::exists(named(name, suffix)) ||
               std::ranges::any_of(endings,
                                   [&](const QString& ending)
                                   {
                                       const auto other = named(name, ending);
                                       // Case counts for little here: a name too many is only a number more.
                                       const bool own = name == base && ending.compare(file.suffix(), Qt::CaseInsensitive) == 0;
                                       return projects.contains(name + '.' + ending) || (!own && QFileInfo::exists(other));
                                   });
    };
    if (!taken(base))
        return named(base, suffix);
    constexpr int LAST = 999;
    for (int copy = 2; copy <= LAST; ++copy)
        // Joined, not through arg(): a file name can contain "%1".
        if (const auto name = base + " (" + QString::number(copy) + ')'; !taken(name))
            return named(name, suffix);
    return folder.path();
}

} // namespace motrack
