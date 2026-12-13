#pragma once

#include <cstdint>

namespace motrack
{

/// Why media could not be read. Only media inside a project file can be found to be damaged or changed by its checksums
/// (docs/native-format.md, "Damaged media").
enum class MediaFailure : std::uint8_t
{
    None,
    Unreadable, ///< The system could not read the file.
    Damaged,    ///< The bytes do not match their checksum, and nothing shows that the file changed.
    Changed     ///< The file changed while it was read.
};

} // namespace motrack
