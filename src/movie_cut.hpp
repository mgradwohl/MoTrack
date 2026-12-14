#pragma once

// The end of a movie that is not whole (#415). Kept apart from the reader, which needs Qt GUI and FFmpeg, so that the
// workspace document can keep it with a movie's timeline.

#include <cstdint>

namespace motrack
{

/// How the reader knows that the end of a movie is not whole (#415).
enum class MovieCutReason : std::uint8_t
{
    /// The last packet is incomplete, or the file ends inside another part of its container or before frames that
    /// the container promises. The file was cut short, or its last packet or its container is damaged.
    FileEndsEarly,
    /// Only the decoder shows it: it could not decode all of the last frame. The file was cut short there, or
    /// that frame was damaged in another way. Used only for MPEG transport and program streams.
    LastFrameDamaged,
    /// Only the frames show it: one that comes before the last one is missing. The file was cut short there, or
    /// the missing frame was lost in another way. Used only for MPEG-1 and MPEG-2 in program and transport streams.
    FrameMissing,
};

/// What was left out at the end of a movie whose end is not whole, usually because its file was cut short
/// (#415). It says nothing about damage before the end, which the reader does not change.
struct MovieCut
{
    MovieCutReason reason = MovieCutReason::FileEndsEarly;
    /// How many frames were returned since the movie was opened or last sought. In MovieIndex::cut that is every
    /// frame of the movie, frames 0 to framesKept - 1, and equals MovieIndex::frameCount. If it is 0, the movie
    /// cannot be opened.
    int framesKept = 0;
    /// How many frames at the end FFmpeg passed on, whole or in part, and the reader left out: frames that are
    /// incomplete or damaged, that cannot be shown to be whole, or that cannot be shown to follow the frame before
    /// them. Data of one unfinished frame counts as one frame. This is not how many frames are missing: it does
    /// not count frames that are not in the file, or an incomplete frame that the container's reader does not
    /// pass on, as in Matroska. It can be 0.
    int framesDropped = 0;
};

/// What the index did with the times that the file stores (#460).
enum class StoredTimes : std::uint8_t
{
    Used,      ///< They are right as far as anything shows, or a frame has none.
    Reordered, ///< They are the times of decoding. The index gives them to the frames in the order in which those are shown.
    Refused    ///< They go back or repeat, and nothing shows the right ones. The index has no times.
};

} // namespace motrack
