#pragma once
// Issue 074: a start of the game used to empty the last session's log, so a player who started the game again after
// a crash had wiped the only record of it.
#include <filesystem>
#include <string>
#include <system_error>

namespace dw5xl::setup {

// Called before `log` (logs/game.log) is opened anew: game.log becomes game-1.log, game-1.log becomes game-2.log, up
// to game-4.log; the oldest goes. An empty log is not kept (it would push out a real one). Where the log can't be
// renamed (another copy of the game is writing it) nothing is moved. Never an error: the game starts either way.
inline void keepOldLogs(const std::filesystem::path &log)
{
    namespace fs = std::filesystem;
    constexpr int kOlder = 4; // with the running session's five
    std::error_code ec;
    const auto size = fs::file_size(log, ec);
    if (ec || size == 0)
        return;
    const auto older = [&](int i) {
        fs::path name = log.stem();
        name += "-" + std::to_string(i);
        name += log.extension();
        return log.parent_path() / name;
    };
    // The session's log first, to a place of its own: when that fails the older ones have not moved.
    const fs::path aside = older(0);
    fs::rename(log, aside, ec);
    if (ec)
        return;
    fs::remove(older(kOlder), ec);
    for (int i = kOlder - 1; i >= 0; --i)
        if (std::error_code none; fs::exists(older(i), none))
            fs::rename(older(i), older(i + 1), ec);
}

} // namespace dw5xl::setup
