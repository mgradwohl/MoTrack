#pragma once

#include "tracker_tabset.hpp"

#include <QDir>
#include <QFile>
#include <QString>

#include <cstddef>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// Tabset files for tests, as Tracker writes them. MoTrack reads tabsets and has no code to write them.
namespace motrack::test
{

/// XMLControlElement.toString of a TFrame that lists `entries`: LF line breaks and no final one. A path with an
/// XML-special character is in CDATA, since OSP decodes no entities.
inline std::string tabsetXml(const std::vector<TabsetEntry>& entries)
{
    const auto path = [](std::string_view name, const std::string& value)
    {
        const bool special = value.find_first_of("\"<>&'") != std::string::npos;
        return std::format(
                   R"(            <property name="{}" type="string">{}</property>)", name, special ? "<![CDATA[" + value + "]]>" : value) +
               '\n';
    };
    std::string xml = R"(<?xml version="1.0" encoding="UTF-8"?>
<object class="org.opensourcephysics.cabrillo.tracker.TFrame">
    <property name="tabs" type="array" class="[[Ljava.lang.String;")";
    if (entries.empty())
    {
        return xml + "/>\n</object>";
    }
    xml += ">\n";
    for (std::size_t index = 0; index < entries.size(); ++index)
    {
        const auto& entry = entries[index];
        xml += std::format(R"(        <property name="[{}]" type="array" class="[Ljava.lang.String;">)", index) + '\n';
        xml += entry.absolute ? path("[0]", *entry.absolute) : std::string{};
        xml += path("[1]", entry.relative) + "        </property>\n";
    }
    return xml + "    </property>\n</object>";
}

/// Writes that tabset, also over an existing file.
[[nodiscard]] inline bool writeTabsetFile(const QString& path, const std::vector<TabsetEntry>& entries)
{
    const auto xml = QByteArray::fromStdString(tabsetXml(entries));
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(xml) == xml.size() && file.flush();
}

/// The entry of `file` in a tabset in `folder`: its absolute path, and its path from that folder.
inline TabsetEntry tabsetEntry(const QString& file, const QString& folder)
{
    const auto absolute = QDir::cleanPath(QDir::fromNativeSeparators(file));
    return {.absolute = absolute.toStdString(), .relative = QDir(folder).relativeFilePath(absolute).toStdString()};
}

/// The entry of one member of `archive`: `!/member` after each path.
inline TabsetEntry tabsetMemberEntry(const QString& archive, const QString& member, const QString& folder)
{
    auto entry = tabsetEntry(archive, folder);
    const auto suffix = "!/" + member.toStdString();
    entry.relative += suffix;
    entry.absolute = entry.absolute.value_or(std::string{}) + suffix;
    return entry;
}

} // namespace motrack::test
