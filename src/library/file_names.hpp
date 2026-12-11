#pragma once

#include "library/content_kind.hpp"

#include <cstddef>
#include <string>
#include <string_view>

/// The names MoTrack gives files it saves from the Library Browser (slice I6.4 of docs/library-browser.md, §4
/// "Downloads and archives"). Nothing from the network chooses a directory or makes a file arrive as a program. The
/// rule is structural and Qt-free: the service normalizes the proposed name to NFC with Qt first (the library has no
/// Unicode tables), and this rule then checks and repairs its structure.
namespace motrack::library
{
/// The most characters (code points) a file name has, its extension included.
inline constexpr std::size_t MAX_FILE_NAME_CHARACTERS = 150;
/// The most bytes of UTF-8 a file name has, its extension included: Linux file systems allow 255 bytes in a name, and
/// 255 bytes of UTF-8 are never more than the 255 UTF-16 units that NTFS and macOS allow.
inline constexpr std::size_t MAX_FILE_NAME_BYTES = 255;
/// The name used when nothing usable is left of the proposed one.
inline constexpr std::string_view FALLBACK_FILE_BASE = "download";
/// Appended to a name whose extension is not inert, for content MoTrack does not recognize.
inline constexpr std::string_view UNRECOGNIZED_EXTENSION = ".download";

/// Whether an extension (with or without its dot, in any ASCII case) is on the list of inert types that a copy of
/// unrecognized content may keep: `.txt`, `.csv`, `.xml`, `.pdf`, the picture types (`.png`, `.jpg`, `.jpeg`, `.gif`,
/// `.bmp`), the movie containers the reader opens (`.mp4`, `.m4v`, `.mov`, `.3gp`, `.mkv`, `.webm`, `.avi`, `.wmv`,
/// `.asf`, `.flv`, `.mpg`, `.mpeg`, `.ts`, `.ogv`, `.ogg`, `.rm`, `.mxf`, `.y4m`) and the Tracker types (`.trk`,
/// `.trz`, `.trp`).
[[nodiscard]] bool isInertExtension(std::string_view extension) noexcept;

/// The name a file is saved under, from a proposed name (`download_filename`, `Content-Disposition`, the last
/// segment of the URL path or the resource's name), already in NFC:
/// - Only the base name is kept: anything up to the last '/' or '\'.
/// - Invalid UTF-8 becomes U+FFFD. Control characters (U+0000-U+001F, U+007F-U+009F) and the invisible format
///   characters that change how a name is shown (bidirectional marks, embeddings, overrides and isolates,
///   zero-width characters and U+FEFF) are removed, and the
///   characters Windows does not allow in names (`<`, `>`, `:`, `"`, `|`, `?`, `*`) become '_', so no stream or
///   device can be named.
/// - Leading spaces and dots, and trailing ones, are removed, so the name is neither hidden nor read as a directory.
/// - The extension is the sniffed content's (`SniffedContent::extension`, which the caller sets to ".trz" for a
///   verified experiment archive). The name's own extension stays when it is another spelling of the same kind
///   (`.jpeg` for ".jpg", `.mov`, `.m4v` or `.3gp` for ".mp4", `.mpeg` for ".mpg", `.ogg` for ".ogv", `.htm` for
///   ".html", `.asf` for ".wmv"); otherwise it is replaced. For unrecognized content (Unknown), the name keeps its own extension
///   when that is inert, and otherwise `.download` is appended, so a download never arrives as a program, script or
///   shortcut.
/// - A base that Windows reads as a device (CON, NUL, COM1, ...; see `isWindowsDeviceName`) gets a leading '_'.
/// - At most MAX_FILE_NAME_CHARACTERS characters and MAX_FILE_NAME_BYTES bytes, the extension kept: the base is cut at
///   a character boundary.
/// - An empty base becomes FALLBACK_FILE_BASE.
[[nodiscard]] std::string fileNameFor(std::string_view proposed, const SniffedContent& content);
} // namespace motrack::library
