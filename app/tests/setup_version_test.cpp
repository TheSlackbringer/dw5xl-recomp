// The setup and the versions of the game, PAL and US (issue 068): the disc decides the version, and versions are never
// mixed. The images hold only the discs' file names and sizes from disc_manifest.h, no game data.
#include "build_game.h"
#include "install_state.h"
#include "setup_pipeline.h"
#include "synthetic_iso.h"
#include "test_scratch.h"

#include <algorithm>
#include <iostream>
#include <stdexcept>

using namespace dw5xl::setup;
using namespace dw5xl::setup::test;
namespace fs = std::filesystem;

namespace {
void require(bool ok, const std::string &what)
{
    if (!ok)
        throw std::runtime_error(what);
}

bool contains(const std::string &text, const std::string &part) { return text.find(part) != std::string::npos; }

// An image with the directory of `disc` and no file contents. `changed`: this file gets another size.
std::vector<uint8_t> indexImage(const DiscSpec &disc, const std::string &changed = {})
{
    constexpr uint32_t S = kSector;
    std::vector<uint8_t> img(20 * S, 0);
    img[16 * S] = 1;
    std::memcpy(&img[16 * S + 1], "CD001", 5);
    record(img, 16 * S + 156, std::string(1, '\0'), 18, S, true);
    img[17 * S] = 255;
    std::memcpy(&img[17 * S + 1], "CD001", 5);
    size_t root = 18 * S, modules = 19 * S;
    root += record(img, root, "MODULES", 19, S, true);
    for (const auto &file : disc.files)
    {
        const std::string path = file.path;
        const uint32_t size = uint32_t(file.size) + (path == changed ? 1u : 0u);
        if (path.rfind("MODULES/", 0) == 0)
            modules += record(img, modules, path.substr(8) + ";1", 20, size, false);
        else
            root += record(img, root, path + ";1", 20, size, false);
    }
    require(root <= 19 * S && modules <= 20 * S, "the directories fit their sectors");
    return img;
}

SetupStatus run(SetupOptions o, SetupSteps steps)
{
    SetupRun r(std::move(o), std::move(steps));
    r.start();
    r.wait();
    return r.status();
}
} // namespace

int main()
{
    try
    {
        const fs::path dir = fs::temp_directory_path() / scratchName("dw5xl_setup_version_test");
        fs::remove_all(dir);
        fs::create_directories(dir);

        // Each of the four discs is recognised as itself; one file of another size is refused.
        for (const auto &version : kGameVersions)
            for (const auto &disc : version.discs)
            {
                const fs::path image = dir / (std::string(version.name) + "-" + disc.folder + ".iso");
                write(image, indexImage(disc));
                IsoImage iso;
                std::string error;
                require(iso.open(image, error), "open the image of " + std::string(disc.name) + ": " + error);
                require(identifyAnyDisc(iso, error) == &disc, std::string(disc.name) + " recognised");
                require(versionOf(&disc) == &version, std::string(disc.name) + " belongs to its version");
                iso.close();
                write(dir / "changed.iso", indexImage(disc, "LINKDATA.BIN"));
                require(iso.open(dir / "changed.iso", error) && !identifyAnyDisc(iso, error),
                        std::string(disc.name) + " with a changed file refused");
            }
        const fs::path palXl = dir / "PAL-dw5xl.iso", palDw5 = dir / "PAL-dw5.iso";
        const fs::path usXl = dir / "US-dw5xl.iso", usDw5 = dir / "US-dw5.iso";

        SetupSteps never;
        never.generate = never.liftVu1 = [](const SetupOptions &, StepContext &, std::string &) -> bool {
            throw std::runtime_error("must not generate");
        };
        never.build = [](const SetupOptions &, StepContext &, fs::path &, std::string &) -> bool {
            throw std::runtime_error("must not build");
        };
        int count = 0;
        const auto attempt = [&](const fs::path &xl, const fs::path &dw5, const char *installed = nullptr,
                                 std::span<const GameVersion> versions = kGameVersions) {
            SetupOptions o;
            o.root = dir / ("run" + std::to_string(count++));
            o.xlIso = xl;
            o.dw5Iso = dw5;
            o.versions = versions;
            if (installed)
            {
                fs::create_directories(o.root / "game");
                std::ofstream(o.root / "game" / "dw5xl.verified")
                    << "dw5xl install 1\nDynasty Warriors 5 Xtreme Legends (" << installed << ")\n";
            }
            return run(o, never);
        };
        const auto refused = [&](const SetupStatus &st, const char *reason, const char *what) {
            require(st.failed && st.step == Step::Check && contains(st.error, reason),
                    std::string(what) + ": " + st.error);
            require(!fs::exists(dir / ("run" + std::to_string(count - 1)) / "game" / "dw5xl"),
                    std::string(what) + ": nothing copied");
        };

        // The disc decides the version. The images have no contents, so the run gets as far as copying.
        auto st = attempt(palXl, palDw5);
        require(st.version == &kPalVersion && st.step == Step::Extract, "PAL discs set up PAL: " + st.error);
        st = attempt(usXl, usDw5);
        require(st.version == &kUsVersion && st.step == Step::Extract, "US discs set up US: " + st.error);

        // Never mixed.
        refused(attempt(usXl, palDw5), "same version", "US XL with PAL DW5");
        refused(attempt(palXl, usDw5), "same version", "PAL XL with US DW5");
        refused(attempt(usXl, {}, "PAL"), "Each version needs its own folder", "US disc into a PAL install");
        refused(attempt(palXl, {}, "US"), "Each version needs its own folder", "PAL disc into a US install");
        st = attempt(usXl, {}, "US");
        require(st.version == &kUsVersion && st.step == Step::Extract, "US disc repairs a US install: " + st.error);
        refused(attempt(usDw5, {}), "Dynasty Warriors 5 (US", "the DW5 disc as the XL disc is named");
        refused(attempt(dir / "changed.iso", {}), "not", "a changed disc");

        // A built game takes only the discs of its own version.
        const std::span<const GameVersion> onlyUs(&kUsVersion, 1);
        refused(attempt(palXl, {}, nullptr, onlyUs), "built for the US version", "PAL disc in a US game");
        st = attempt(usXl, {}, nullptr, onlyUs);
        require(st.version == &kUsVersion && st.step == Step::Extract, "US disc in a US game: " + st.error);

        // The later steps get the version, also when a new release rebuilds without the disc.
        {
            static constexpr DiscFile other[] = {{"A.BIN", 1u, "00"}};
            static constexpr DiscSpec firstDiscs[] = {{"first", "x", other}, {"first original", "y", other}};
            static constexpr DiscSpec secondDiscs[] = {{"second", "x", kTestFiles}, {"second original", "y", kTestFiles}};
            static constexpr CodegenProfile firstCode[] = {{"main", "c", "game/x/FIRST", "m", "o"}};
            static constexpr CodegenProfile secondCode[] = {{"main", "c", "game/x/SECOND", "m", "o"}};
            static constexpr GameVersion versions[] = {{"first", firstDiscs, firstCode, "recomp/first", ""},
                                                       {"second", secondDiscs, secondCode, "recomp/second", "second"}};
            write(dir / "second.iso", buildImage());
            std::vector<std::string> seen;
            SetupSteps steps;
            steps.generate = steps.liftVu1 = [&](const SetupOptions &o, StepContext &, std::string &) {
                seen.push_back(o.version->name);
                return true;
            };
            steps.build = [&](const SetupOptions &o, StepContext &, fs::path &exe, std::string &) {
                seen.push_back(o.version->name);
                exe = o.root / "game.exe";
                return true;
            };
            SetupOptions o;
            o.root = dir / "whole";
            o.versions = versions;
            o.xlIso = dir / "second.iso";
            st = run(o, steps);
            require(st.finished && st.version == &versions[1] && seen == std::vector<std::string>(3, "second"),
                    "every step gets the disc's version: " + st.error);
            o.xlIso.clear();
            seen.clear();
            st = run(o, steps);
            require(st.finished && seen == std::vector<std::string>(3, "second"),
                    "without the disc, the installed files decide: " + st.error);
        }

        // Side by side in one player data folder: PAL where it always was, US in its own folder.
        {
            const fs::path player = dir / "player";
            require(versionDataDir(player, kPalVersion) == player && versionDataDir(player, kUsVersion) == player / "us",
                    "the folders of the two versions");
            static constexpr DiscSpec first[] = {{"first", "x", kTestFiles}, {"first original", "y", kTestFiles}};
            static constexpr DiscFile secondFiles[] = {kTestFiles[0]};
            static constexpr DiscFile strict[] = {{"A.BIN", 1u, "00"}};
            static constexpr DiscSpec second[] = {{"second", "x", secondFiles}, {"second original", "y", strict}};
            static constexpr CodegenProfile code[] = {{"main", "c", "game/x/MAIN", "m", "o"}};
            static constexpr GameVersion both[] = {{"first", first, code, "recomp/first", ""},
                                                   {"second", second, code, "recomp/second", "second"}};
            std::vector<fs::path> builds;
            SetupSteps steps;
            steps.generate = steps.liftVu1 = [](const SetupOptions &, StepContext &, std::string &) { return true; };
            steps.build = [&](const SetupOptions &o, StepContext &, fs::path &exe, std::string &) {
                builds.push_back(o.effectiveBuildDir());
                exe = o.effectiveBuildDir() / "game";
                return true;
            };
            SetupOptions o;
            o.root = dir / "package";
            o.playerDir = player;
            o.releaseId = "side-by-side";
            o.xlIso = dir / "second.iso";
            // The same image serves as either version's disc here, so each run may set up one of the two.
            o.versions = std::span<const GameVersion>(both, 1);
            require(run(o, steps).finished && builds.back() == player / "build", "the first version in the folder itself");
            const std::vector<uint8_t> card = {'c', 'a', 'r', 'd'};
            fs::create_directories(player / "game/x/mc0");
            write(player / "game/x/mc0/save", card);
            const auto stamp = slurp(player / "build/built-from.txt");
            o.versions = std::span<const GameVersion>(both + 1, 1);
            st = run(o, steps);
            require(st.finished && st.version == &both[1] && builds.back() == player / "second/build" &&
                        st.logDir.string().rfind((player / "second").string(), 0) == 0,
                    "the second version in its own folder: " + st.error);
            require(versionInstalled(player, both[0]) && versionInstalled(player, both[1]), "both installed");
            require(slurp(player / "game/x/mc0/save") == card && !stamp.empty() &&
                        slurp(player / "build/built-from.txt") == stamp && !fs::exists(player / "second/game/x/mc0"),
                    "the first version's saves and finished build are untouched");
            // A new release: each is built again without its disc, the one the launcher names.
            o.xlIso.clear();
            o.versions = both;
            for (const auto &version : both)
            {
                o.version = &version;
                st = run(o, steps);
                require(st.finished && st.version == &version &&
                            builds.back() == versionDataDir(player, version) / "build",
                        std::string("rebuild of ") + version.name + ": " + st.error);
            }
            // A refused disc leaves the finished builds alone.
            o.versions = kGameVersions;
            o.version = &kPalVersion;
            o.xlIso = dir / "US-dw5xl.iso";
            o.dw5Iso = dir / "PAL-dw5.iso";
            st = run(o, steps);
            require(st.failed && contains(st.error, "same version") && slurp(player / "build/built-from.txt") == stamp,
                    "mixed discs are refused before anything is marked unfinished: " + st.error);
            require(!takeVersionChoiceRequest(player) && requestVersionChoice(player) && takeVersionChoiceRequest(player) &&
                        !takeVersionChoiceRequest(player),
                    "the game's request for the version window counts once");
        }

        // Code and build of each version stay apart.
        require(std::size(kCodegenProfiles) == std::size(kCodegenProfilesUs), "the same code parts");
        for (size_t i = 0; i < std::size(kCodegenProfiles); ++i)
        {
            const auto &pal = kCodegenProfiles[i], &us = kCodegenProfilesUs[i];
            require(std::string(pal.name) == us.name, "the same order");
            for (const char *path : {us.config, us.ghidraCsv, us.output})
                require(std::string(path).rfind("recomp/dw5xl_us/", 0) == 0, "US code in its own folder");
            for (const char *path : {pal.config, pal.ghidraCsv, pal.output})
                require(std::string(path).rfind("recomp/dw5xl/", 0) == 0, "PAL code in its own folder");
        }
        const auto has = [](const std::vector<std::string> &args, const char *arg) {
            return std::find(args.begin(), args.end(), arg) != args.end();
        };
        require(has(gameConfigureArgs("r", "b", {}), "-DDW5XL_RELEASE=PAL"), "PAL unless told otherwise");
        require(has(gameConfigureArgs("r", "b", {}, {}, "US"), "-DDW5XL_RELEASE=US"), "a US build is configured as US");

        fs::remove_all(dir);
        std::cout << "setup version tests passed\n";
        return 0;
    }
    catch (const std::exception &e)
    {
        std::cerr << "FAIL: " << e.what() << "\n";
        return 1;
    }
}
