#pragma once

#include "missing_data.hpp"

#include <QCoreApplication>
#include <QString>
#include <QStringList>

#include <span>

namespace motrack
{

/// Translated text about data that a native project lost (docs/native-format.md, "Missing data"). Lost data cannot be
/// restored in MoTrack, so nothing here offers to.
class LostDataText
{
    Q_DECLARE_TR_FUNCTIONS(LostDataText)

  public:
    /// What a kind of lost field held, as a short noun phrase.
    [[nodiscard]] static QString kind(MissingKind kind);
    /// One line per record: whose data it was, then what it lost. The archive member comes first in a group's error.
    [[nodiscard]] static QStringList lines(std::span<const MissingData> missing);
    /// Why a project that lost data it cannot be opened without did not open, and that its file was not changed.
    [[nodiscard]] static QString refusedOpen();
};

} // namespace motrack
