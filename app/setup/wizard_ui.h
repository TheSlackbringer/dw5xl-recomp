#pragma once
// The setup wizard's window and its no-window run (issue 011), shared by dw5xl_setup (developer path: build from
// your own disc) and the game itself (player path, v4: install the game files from your own disc on first start).
#include "setup_pipeline.h"

#include <filesystem>
#include <memory>
#include <string>

namespace dw5xl::setup {

std::string utf8(const std::filesystem::path &path);
std::filesystem::path fromUtf8(const std::string &text);

struct WizardConfig
{
    SetupOptions base;       // base.installOnly: the player install (check + extract), else the developer build
    std::string layoutError; // shown instead of allowing a start (incomplete package)
    std::filesystem::path xlIso, dw5Iso; // prefilled fields
    const GameVersion *installed = nullptr; // the version whose XL files are in the data folder, complete or not
    bool discInstalled = false;     // the XL files are already in the data folder: Start works without an image
    bool dw5Installed = false;      // the DW5 files (Load Original) are already in the data folder
    bool closeWhenFinished = false; // the release launcher: close the window when done (the game starts next)
    std::string cpuProblem; // shown instead of allowing a start: the game cannot run on this CPU (issue 056)
};

// Runs the wizard in its own window until the player closes it. Returns the version a finished run set up, else
// nullptr; in install mode the window then closes by itself so the game can start.
const GameVersion *runWizardWindow(const WizardConfig &config);

// The release launcher's question which version to play. The answer is a version, installed or (add) not yet;
// no version when the player closed the window.
struct VersionChoice
{
    const GameVersion *version = nullptr;
    bool add = false;
};
VersionChoice runVersionWindow(const std::filesystem::path &playerDir);

// The same run without a window, printing the steps; returns 0 when it finished.
int runWizardConsole(const SetupOptions &options);

// "Insert disc" panel drawn inside an imgui frame that already exists (the running game, issue 011 M7): one disc
// image field (typed, Browse, or a file dropped on the window), Install (check + copy + marker into the player data
// folder), progress and errors.
class DiscInstallPanel
{
public:
    DiscInstallPanel(std::filesystem::path dataDir, const DiscSpec &disc);
    ~DiscInstallPanel();
    // Draws the panel's contents (the caller owns the imgui window). Returns true once the disc is installed.
    bool draw();
    void dropped(const std::filesystem::path &image);
    bool running() const;

private:
    struct State;
    std::unique_ptr<State> m;
};

} // namespace dw5xl::setup
