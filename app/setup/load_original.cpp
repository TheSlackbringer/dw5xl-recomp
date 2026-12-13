#include "load_original.h"
#include "setup_cache.h"
#include "iso9660.h"
#include "sha256.h"

#include <cctype>
#include <cstdlib>

#include <algorithm>
#include <chrono>
#include <string_view>

namespace dw5xl::setup {
namespace fs = std::filesystem;

OriginalReadiness checkOriginal(const fs::path &data, const DiscSpec &disc, const char *executable)
{
    OriginalReadiness result;
    const auto start = std::chrono::steady_clock::now();
    try {
        result.installed = installState(data, disc);
        if (result.installed == InstallState::Installed) {
            const auto file = std::find_if(disc.files.begin(), disc.files.end(),
                                           [&](const DiscFile &f) { return std::string_view(f.path) == executable; });
            const bool matches = file != disc.files.end() &&
                                 sha256File(discFolder(data, disc) / executable) == file->sha256;
            result.check = matches ? OriginalCheck::valid : OriginalCheck::unsupported;
        }
    } catch (const std::exception &) {
        result.check = OriginalCheck::unsupported;
    }
    result.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    return result;
}
UsOriginal checkUsOriginalImage(const fs::path &image)
{
    UsOriginal r;
    r.image = image;
    const auto start = std::chrono::steady_clock::now();
    const auto done = [&](OriginalCheck check, std::string note) {
        r.readiness.check = check;
        r.readiness.installed = check == OriginalCheck::valid ? InstallState::Installed : InstallState::Missing;
        r.note = std::move(note);
        r.readiness.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        return r;
    };
    try {
        IsoImage iso;
        std::string error;
        if (!iso.open(image, error)) return done(OriginalCheck::unsupported, "not a readable disc image: " + error);
        const IsoFile *cnf = iso.find("SYSTEM.CNF");
        if (!cnf || cnf->size > 4096) return done(OriginalCheck::unsupported, "no SYSTEM.CNF");
        std::string text;
        if (!iso.read(*cnf, [&](const uint8_t *d, size_t n) { text.append(reinterpret_cast<const char *>(d), n); return true; }, error))
            return done(OriginalCheck::unsupported, "SYSTEM.CNF unreadable: " + error);
        // BOOT2 = cdrom0:\SLUS_211.53;1  (spaces and case vary between discs)
        std::string boot;
        for (size_t pos = 0; pos < text.size();) {
            size_t end = text.find_first_of("\r\n", pos);
            if (end == std::string::npos) end = text.size();
            std::string line;
            for (char ch : text.substr(pos, end - pos))
                if (!std::isspace(static_cast<unsigned char>(ch))) line += char(std::toupper(static_cast<unsigned char>(ch)));
            if (line.rfind("BOOT2=", 0) == 0) boot = line.substr(6);
            pos = end + 1;
        }
        if (boot != std::string("CDROM0:\\") + kUsOriginalExecutable + ";1")
            return done(OriginalCheck::unsupported, "not the US Dynasty Warriors 5 disc (boots " + (boot.empty() ? std::string("nothing") : boot) + ")");
        const IsoFile *exe = iso.find(kUsOriginalExecutable);
        if (!exe || exe->size < 0x1000) return done(OriginalCheck::unsupported, std::string(kUsOriginalExecutable) + " missing");
        Sha256 sha;
        bool elf = false, first = true;
        if (!iso.read(*exe, [&](const uint8_t *d, size_t n) {
                if (first) { elf = n >= 4 && d[0] == 0x7F && d[1] == 'E' && d[2] == 'L' && d[3] == 'F'; first = false; }
                sha.update(d, n);
                return true;
            }, error))
            return done(OriginalCheck::unsupported, std::string(kUsOriginalExecutable) + " unreadable: " + error);
        r.executableSha256 = sha.hex();
        if (!elf) return done(OriginalCheck::unsupported, std::string(kUsOriginalExecutable) + " is not a PS2 executable");
        if (*kUsOriginalSha256 && r.executableSha256 != kUsOriginalSha256)
            return done(OriginalCheck::unsupported, "a different SLUS_211.53 than the supported one");
        return done(OriginalCheck::valid, {});
    } catch (const std::exception &e) {
        return done(OriginalCheck::unsupported, e.what());
    }
}

UsOriginal checkUsOriginal(const fs::path &gameFolder)
{
    std::vector<fs::path> candidates;
    std::error_code ec;
    if (const char *env = std::getenv("PS2X_DW5_ISO"); env && *env) candidates.emplace_back(env);
    for (const fs::path &dir : {gameFolder, gameFolder.parent_path(), gameFolder.parent_path() / "dw5"}) {
        if (dir.empty() || !fs::is_directory(dir, ec)) continue;
        std::vector<fs::path> found;
        for (const auto &entry : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
            std::string ext = entry.path().extension().string();
            for (char &ch : ext) ch = char(std::tolower(static_cast<unsigned char>(ch)));
            if (ext == ".iso" && entry.is_regular_file(ec)) found.push_back(entry.path());
        }
        std::sort(found.begin(), found.end());
        candidates.insert(candidates.end(), found.begin(), found.end());
    }
    UsOriginal last;
    for (const fs::path &image : candidates) {
        UsOriginal r = checkUsOriginalImage(image);
        if (r.readiness.allowed()) return r;
        last = r;
    }
    if (candidates.empty()) last.note = "no .iso next to the game (or PS2X_DW5_ISO)";
    return last;
}
} // namespace dw5xl::setup
