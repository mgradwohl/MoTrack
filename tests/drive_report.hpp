#pragma once

#include <QString>

namespace motrack::test
{

/// Tries on the drive of `folder` every call that replaces a project file, and whole saves, and prints what the system
/// answered, with its error numbers (docs/native-format.md, "Drives without these calls"). It writes only into a new
/// folder in `folder`, removes that at the end, and prints no path. Returns the exit code: 0 if it got to the end,
/// whatever the drive can do.
[[nodiscard]] int reportDrive(const QString& folder);

} // namespace motrack::test
