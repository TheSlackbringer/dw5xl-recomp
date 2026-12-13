// US Load Original: a US Dynasty Warriors 5 disc image is recognised by its SYSTEM.CNF and executable, other images
// are not (synthetic images built here, no game data).
#include "load_original.h"
#include "test_scratch.h"
#include "synthetic_iso.h"

#include <cstdlib>
#include <iostream>
#include <stdexcept>

using namespace dw5xl::setup;
using namespace dw5xl::setup::test;
namespace fs = std::filesystem;

namespace {
void require(bool ok, const char *what)
{
    if (!ok) throw std::runtime_error(what);
}

// root: SYSTEM.CNF (sector 19) and an executable (sectors 20-21)
std::vector<uint8_t> image(const std::string &cnf, const std::string &exeName, bool elf)
{
    constexpr uint32_t S = kSector;
    std::vector<uint8_t> img(23 * S, 0);
    img[16 * S] = 1;
    std::memcpy(&img[16 * S + 1], "CD001", 5);
    record(img, 16 * S + 156, std::string(1, '\0'), 18, S, true);
    img[17 * S] = 255;
    std::memcpy(&img[17 * S + 1], "CD001", 5);
    size_t at = 18 * S;
    at += record(img, at, std::string(1, '\0'), 18, S, true);
    at += record(img, at, std::string(1, '\1'), 18, S, true);
    at += record(img, at, exeName + ";1", 20, 2 * S, false);
    record(img, at, "SYSTEM.CNF;1", 19, uint32_t(cnf.size()), false);
    std::memcpy(&img[19 * S], cnf.data(), cnf.size());
    if (elf) std::memcpy(&img[20 * S], "\x7F" "ELF", 4);
    return img;
}
} // namespace

int main()
{
    try {
        const fs::path dir = fs::temp_directory_path() / scratchName("dw5xl_us_original_test");
        fs::remove_all(dir);
        fs::create_directories(dir / "dw5xl");
        const std::string good = "BOOT2 = cdrom0:\\SLUS_211.53;1\r\nVER = 1.00\r\nVMODE = NTSC\r\n";

        write(dir / "a_other.iso", image("BOOT2 = cdrom0:\\SLES_533.39;1\r\n", "SLES_533.39", true));
        auto r = checkUsOriginal(dir / "dw5xl");
        require(!r.readiness.allowed() && r.note.find("not the US Dynasty Warriors 5") != std::string::npos,
                "a disc booting another executable is not accepted");

        write(dir / "b_noelf.iso", image(good, "SLUS_211.53", false));
        require(!checkUsOriginalImage(dir / "b_noelf.iso").readiness.allowed(), "the executable must be an ELF");

        write(dir / "dw5xl" / "dw5.iso", image(good, "SLUS_211.53", true));
        r = checkUsOriginal(dir / "dw5xl");
        require(r.readiness.allowed() && r.image.filename() == "dw5.iso" && r.executableSha256.size() == 64,
                "the US DW5 image next to the game is found, past the wrong ones");

        fs::remove(dir / "dw5xl" / "dw5.iso");
        fs::create_directories(dir / "dw5");
        write(dir / "dw5" / "Dynasty Warriors 5.ISO", image("boot2=CDROM0:\\slus_211.53;1\n", "SLUS_211.53", true));
        require(checkUsOriginal(dir / "dw5xl").readiness.allowed(), "game/dw5, upper-case extension, loose spacing/case");

        fs::remove_all(dir);
        std::cout << "us original: all checks passed\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "FAIL " << e.what() << "\n";
        return 1;
    }
}
