// Issue 074: the last five game logs are kept, so that starting the game again after a crash does not wipe the
// crashed session's log. Synthetic files only.
#include "kept_logs.h"
#include "test_scratch.h"

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace {
int g_checks = 0, g_failed = 0;

void check(bool ok, const std::string &what)
{
    ++g_checks;
    if (ok)
        return;
    ++g_failed;
    std::cerr << "FAIL " << what << "\n";
}

void write(const fs::path &file, const std::string &text) { std::ofstream(file, std::ios::binary | std::ios::trunc) << text; }

std::string read(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return in ? text.str() : "(none)";
}

int files(const fs::path &dir)
{
    int count = 0;
    for ([[maybe_unused]] const auto &entry : fs::directory_iterator(dir))
        ++count;
    return count;
}

// What a start of the game does: keep the old logs, then open the log anew.
void start(const fs::path &dir, const std::string &session)
{
    dw5xl::setup::keepOldLogs(dir / "game.log");
    write(dir / "game.log", session);
}
} // namespace

int main()
{
    const fs::path root = fs::temp_directory_path() / scratchName("dw5xl kept logs \xc3\xa9");
    fs::remove_all(root);

    // Criterion 1 and 4: seven starts, five logs, newest first; a file that is not ours stays.
    const fs::path many = root / "many";
    fs::create_directories(many);
    write(many / "build.log", "setup");
    for (int i = 1; i <= 7; ++i)
        start(many, "session " + std::to_string(i));
    check(read(many / "game.log") == "session 7", "game.log is the newest session: " + read(many / "game.log"));
    for (int i = 1; i <= 4; ++i)
    {
        const std::string name = "game-" + std::to_string(i) + ".log", want = "session " + std::to_string(7 - i);
        check(read(many / name) == want, name + " is " + want + ": " + read(many / name));
    }
    check(files(many) == 6, "five logs and the other file, nothing else: " + std::to_string(files(many)));
    check(read(many / "build.log") == "setup", "another file is not touched");

    // A folder without a log, and a folder that is not there: nothing happens.
    const fs::path fresh = root / "fresh";
    fs::create_directories(fresh);
    dw5xl::setup::keepOldLogs(fresh / "game.log");
    check(files(fresh) == 0, "the first start makes no old log");
    dw5xl::setup::keepOldLogs(root / "missing" / "game.log");
    check(!fs::exists(root / "missing"), "a missing folder is left alone");

    // Criterion 2: an empty log pushes nothing out.
    const fs::path empty = root / "empty";
    fs::create_directories(empty);
    start(empty, "crashed");
    start(empty, "");
    start(empty, "now");
    check(read(empty / "game-1.log") == "crashed", "an empty log is not kept: " + read(empty / "game-1.log"));
    check(!fs::exists(empty / "game-2.log"), "nothing was pushed further");

    // Criterion 3: a log that can't be renamed leaves the older ones in place.
    const fs::path busy = root / "busy";
    fs::create_directories(busy);
    start(busy, "older");
    start(busy, "running");
#ifdef _WIN32
    // As the C library opens it in a running copy of the game: others may read and write, not rename.
    const HANDLE open = CreateFileW((busy / "game.log").wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    check(open != INVALID_HANDLE_VALUE, "the busy log was opened");
    dw5xl::setup::keepOldLogs(busy / "game.log");
    check(read(busy / "game.log") == "running", "a busy log stays where it is: " + read(busy / "game.log"));
    check(read(busy / "game-1.log") == "older", "the older log stays: " + read(busy / "game-1.log"));
    check(files(busy) == 2, "no other file was made: " + std::to_string(files(busy)));
    CloseHandle(open);
#endif
    dw5xl::setup::keepOldLogs(busy / "game.log");
    check(read(busy / "game-1.log") == "running" && read(busy / "game-2.log") == "older", "free again, both are kept");

    fs::remove_all(root);
    std::cout << "kept_logs: " << g_checks - g_failed << " of " << g_checks << " checks passed\n";
    return g_failed ? 1 : 0;
}
