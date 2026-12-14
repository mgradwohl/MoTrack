#pragma once

#include <QString>

namespace motrack
{

/// The name that a save dialog offers for a project that was opened from `source`, with `suffix` (without a dot): in the
/// folder of the source, with its name, and " (2)", " (3)" and so on if that name is taken. Accepting it never replaces a
/// file (#407). A name is taken if any project file has it, because a Tracker file and a `.motrack` with one name belong
/// together (nativeCompanion, #469). The source itself does not take its own name for another suffix.
/// It returns only the folder if no such name is free, and an empty text without a source.
[[nodiscard]] QString suggestedSavePath(const QString& source, const QString& suffix);

} // namespace motrack
