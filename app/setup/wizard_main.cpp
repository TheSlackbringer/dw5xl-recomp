// dw5xl_setup — builds the game from your own disc (issue 011).
// In a release package (a BUILD_ID file next to app/) it is the launcher the player starts every time (v5):
//   - the game is built for this release and the disc is installed -> start the game, close;
//   - both PAL and US are installed, or the game's Discs window asked for it -> choose the version first;
//   - otherwise the wizard: disc image -> check, copy, translate, VU1, compile -> start the game.
//   Everything goes to the player data folder (%LOCALAPPDATA%\DW5XL, ~/.local/share/dw5xl, DW5XL_DATA_DIR): PAL
//   directly in it, US in its "us" folder.
// In the developer tree it builds into the project as before.
//   dw5xl_setup                         the window
//   dw5xl_setup --iso <DW5XL.iso> [--dw5-iso <DW5.iso>] [--root <dir>] --no-window
//                                       the same run without a window (prints the steps, exit code 0 = done)
//   dw5xl_setup --rebuild               release: build again even if the game is up to date
//   dw5xl_setup --version PAL|US        release: this version, without asking
//   dw5xl_setup --choose                release: ask for the version, also with one installed (to add the other)
#include "codegen.h"
#include "cpu_level.h"
#include "install_state.h"
#include "run_process.h"
#include "setup_layout.h"
#include "setup_cache.h"
#include "wizard_ui.h"

#include <cstdio>
#include <fstream>
#include <string>

void attachParentConsole(); // wizard_console.cpp

using namespace dw5xl::setup;
namespace fs = std::filesystem;

namespace {
#ifdef _WIN32
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif

struct Args
{
    fs::path xlIso, dw5Iso, root;
    std::string version;
    bool choose = false;
    bool noWindow = false;
    bool rebuild = false;
    bool checkReady=false;
};

std::string firstLine(const fs::path &path)
{
    std::ifstream in(path);
    std::string line;
    std::getline(in, line);
    return line;
}

Args parseArgs(int argc, char **argv)
{
    Args a;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        const bool hasValue = i + 1 < argc;
        if (arg == "--iso" && hasValue)
            a.xlIso = fromUtf8(argv[++i]);
        else if (arg == "--dw5-iso" && hasValue)
            a.dw5Iso = fromUtf8(argv[++i]);
        else if (arg == "--root" && hasValue)
            a.root = fromUtf8(argv[++i]);
        else if (arg == "--version" && hasValue)
            a.version = argv[++i];
        else if (arg == "--choose")
            a.choose = true;
        else if (arg == "--no-window")
            a.noWindow = true;
        else if(arg=="--check-ready") a.checkReady=true;
        else if (arg == "--rebuild")
            a.rebuild = true;
    }
    return a;
}
} // namespace

int main(int argc, char **argv)
{
    const Args args = parseArgs(argc, argv);
    if (args.noWindow)
        attachParentConsole();
    std::error_code ec;
    fs::path root = args.root;
    if (root.empty())
        root = findRoot(argc > 0 ? fs::absolute(fromUtf8(argv[0]), ec).parent_path() : fs::current_path(ec));
    if (root.empty())
        root = findRoot(fs::current_path(ec));

    SetupOptions options;
    std::string layoutError;
    SetupLayout layout;
    if (root.empty())
        layoutError = "cannot find the project folder (app/ and recomp/) next to this program";
    else if (findLayout(root, kWindows, layout, layoutError))
    {
        options.recompiler = layout.recompiler;
        options.tools = layout.tools;
    }
    options.root = root;
    // Issue 056: the CPU decides what the game is compiled for, or that it cannot run here at all. Said before the
    // disc is looked at and before the long compile.
    const CpuChoice cpu = thisPcsCpu();
    options.cpuLevel = cpu.level;
    options.cpuNote = cpu.note;

    // Release package: the launcher.
    const std::string release = root.empty() ? std::string() : firstLine(root / "BUILD_ID");
    fs::path playerDir;
    if (!release.empty())
    {
        playerDir = playerDataDir();
        if (playerDir.empty())
            layoutError = "no player data folder (LOCALAPPDATA / HOME not set)";
        options.playerDir = playerDir;
        options.releaseId=release;
        options.usePersistentBuilder=true;
        options.reuseGenerated=true;
        options.forceGenerate=args.rebuild;
    }
    // The installed versions, and the one this start is about: the one asked for, else the first installed one.
    const GameVersion *version = nullptr;
    int installedCount = 0;
    const auto installed = [&](const GameVersion *v) { return v && !playerDir.empty() && versionInstalled(playerDir, *v); };
    for (const auto &v : kGameVersions)
    {
        installedCount += installed(&v);
        if (args.version.empty() ? !version && installed(&v) : args.version == v.name)
            version = &v;
    }
    if (!args.version.empty() && !version)
    {
        std::fprintf(stderr, "dw5xl_setup: --version is PAL or US\n");
        return 2;
    }
    const auto folder = [&](const GameVersion &v) { return versionDataDir(playerDir, v); };
    const auto gameOf = [&](const GameVersion &v) { return folder(v) / "build" / (kWindows ? "dw5xl.exe" : "dw5xl"); };
    const auto startGame = [&](const GameVersion &v) {
        const fs::path game = gameOf(v), data = folder(v);
#ifndef _WIN32
        // Keep the AppImage mount alive while the game uses its bundled libraries.
        const ProcessResult result = runProcess(game, {}, data, data / "logs" / "game.log");
        if (result.started)
            return result.exitCode;
        std::fprintf(stderr, "dw5xl_setup: %s\n", result.error.c_str());
        return 1;
#else
        std::string error;
        if (!launchDetached(game, {}, data, error))
        {
            std::fprintf(stderr, "dw5xl_setup: %s\n", error.c_str());
            return 1;
        }
        return 0;
#endif
    };
    const auto readyToPlay = [&](const GameVersion *v) {
        std::string readyError;
        return !release.empty() && layoutError.empty() && cpu.problem.empty() && !args.rebuild && installed(v) &&
               fs::exists(gameOf(*v)) && buildReady(root, folder(*v) / "build", release, readyError, cpu.level);
    };
    if (args.checkReady)
    {
        const bool ready = readyToPlay(version);
        std::printf("%s\n", ready ? "ready" : "setup required");
        return ready ? 0 : 3;
    }
    if (!release.empty() && layoutError.empty() && cpu.problem.empty() && !args.noWindow && args.xlIso.empty() &&
        args.version.empty())
    {
        const bool asked = takeVersionChoiceRequest(playerDir) || args.choose;
        if (installedCount > 1 || (asked && installedCount == 1))
        {
            const VersionChoice choice = runVersionWindow(playerDir);
            if (!choice.version)
                return 0; // closed
            version = choice.add ? nullptr : choice.version;
        }
    }
    if (!args.noWindow && args.xlIso.empty() && readyToPlay(version))
        return startGame(*version);

    if (args.noWindow)
    {
        if (!layoutError.empty())
        {
            std::fprintf(stderr, "dw5xl_setup: %s\n", layoutError.c_str());
            return 2;
        }
        if (!cpu.problem.empty())
        {
            std::fprintf(stderr, "%s\n", cpu.problem.c_str());
            return 2;
        }
        if (args.xlIso.empty() && installedCount > 1 && args.version.empty())
        {
            std::fprintf(stderr, "dw5xl_setup: PAL and US are both installed: add --version PAL or --version US\n");
            return 2;
        }
        if (args.xlIso.empty() && !(!release.empty() && installed(version)))
        {
            std::fprintf(stderr, "usage: dw5xl_setup --iso <DW5XL.iso> [--dw5-iso <DW5.iso>] [--root <dir>] --no-window\n");
            return 2;
        }
        options.xlIso = args.xlIso;
        options.dw5Iso = args.dw5Iso;
        if (version)
            options.version = version;
        const int rc = runWizardConsole(options);
        return rc;
    }
    WizardConfig config{options, layoutError, args.xlIso, args.dw5Iso};
    config.cpuProblem = cpu.problem;
    if (release.empty())
        config.installed = installedVersion(root);
    else
    {
        config.installed = version;
        config.discInstalled = installed(version);
        config.dw5Installed = version && installState(folder(*version), version->discs[1]) == InstallState::Installed;
        config.closeWhenFinished = true;
    }
    if (const GameVersion *finished = runWizardWindow(config); finished && !release.empty())
        return startGame(*finished);
    return 0;
}
