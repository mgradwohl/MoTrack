#pragma once

#include "local_media_path.hpp"

#include <QString>

#include <chrono>
#include <thread>

namespace motrack::test
{

/// Calls `write`, which changes the file but not its size, until the stamp of the file is another one. Windows often gives two
/// writes directly after each other the same time. False if that does not help. Without stamps, it writes once.
template <typename Write> [[nodiscard]] bool changeWithNewStamp(const QString& path, const Write& write)
{
    constexpr int MOST_TRIES = 500;
    const auto before = localFileStamp(path);
    for (int tries = 0; tries < MOST_TRIES; ++tries)
    {
        write();
        if (!before || localFileStamp(path) != before)
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

} // namespace motrack::test
