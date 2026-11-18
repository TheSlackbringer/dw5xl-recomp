// Issue 023 step 3S: PC SETTINGS in DW5XL's own Options menu (owner-approved design, notes 023 spec 3S).
// The Options list's 4th entry, SCREEN ADJUST (a TV tool: picture position and brightness bars), becomes PC SETTINGS:
// - its word picture in the list and its screen title are rewritten in the game's own RAM copy of the menu pictures
//   (LINKDATA entry 41, unpacked by the game; pointer at 0x35B568) with "PC SETTINGS" built from the game's letters;
// - the game's own SCREEN ADJUST routine (0x2C86F0) still runs the screen (title, button bar, one frame per loop,
//   Back), but while PC SETTINGS is open its picture-position calls become menu navigation and its own drawing is
//   skipped; the rows are drawn over the game by the overlay.
// During play, Esc or the pad's Back held 0.75 s opens the same screen on its own: the game is paused (EE held, IOP
// clock and audio stopped) and darkened, its input blocked, and the window thread runs the screen, with the title and
// button bar drawn from the game's pictures (all pictures are read from the disc, LINKDATA entries 0 and 41).
// Only functions that never wait are replaced (a waiting EE thread unwinds the host stack to the dispatcher).
#include "game_overrides.h"
#include "ps2_runtime.h"
#include "dw5xl_menu_assets.h"
#include "ipu_idec.h"
#include "dw5xl_pc_settings.h"
#include "dw5xl_frame_rate.h"
#include "dw5xl_widescreen.h"
#include "dw5xl_main_menu.h"
#include "imgui.h"
#include "raylib.h"
#include "runtime/ee_scheduler.h"
#include "runtime/host_input.h"
#include "runtime/host_devices.h"
#include "runtime/host_window.h"
#include "runtime/ps2_settings.h"
#include "runtime/gs/gs_aa_choice.h"
#include "ps2x/iop/spu2_sound.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <ctime>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <string>

namespace dw5xl::pcsettings { bool trace(); }   // PS2X_PCSETTINGS_TRACE (below)

namespace {
using namespace dw5xl::menu;
using MImage = dw5xl::menu::Image;

constexpr uint32_t kMenuContainerPtr = 0x0035B568u;   // the unpacked Options menu file (gp - 0x7408)
constexpr uint32_t kListOpen = 0x002CB3A0u;           // Options list fade in (1) / out (0)
constexpr uint32_t kTitle = 0x002CBB10u;              // screen title in/out: (slot, 1 = in)
constexpr uint32_t kOffsetX = 0x001AD530u, kOffsetY = 0x001AD510u;   // SCREEN ADJUST: picture position get
constexpr uint32_t kOffsetSet = 0x001AD470u, kOffsetApply = 0x001AD430u;
constexpr uint32_t kAdjustDraw = 0x002C8FA0u;         // SCREEN ADJUST screen drawing (per frame)
constexpr uint32_t kAdjustGuides = 0x002C90C0u;       // SCREEN ADJUST picture-position guides (per frame)
constexpr uint32_t kButtonBar = 0x00264020u;          // button bar text (id, ...)
constexpr uint32_t kBarStep = 0x00263DF0u;            // button bar, per frame: only while a menu screen is up
constexpr uint32_t kMenuSound = 0x00149900u;          // menu sound (0, id): 0 cursor, 1 value changed, 3 confirm, 4 back
constexpr uint32_t kAdjustSlot = 3u;                  // SCREEN ADJUST's title slot argument
constexpr uint32_t kAdjustBar = 0x27u, kSettingsBar = 5u;   // "Default / Adjust / Back" -> "Select / Change / Back"
constexpr int kWordRow = 3;                           // SCREEN ADJUST's row in the word strip (sub-file 12)
constexpr double kBackHoldSeconds = 0.75;             // the pad's Back held this long opens the screen during play

PS2Runtime::RecompiledFunction g_original[11] = {};
enum Slot { ListOpen, Title, OffsetX, OffsetY, OffsetSet, OffsetApply, AdjustDraw, ButtonBar, AdjustGuides, BarStep, MenuSound };
// From the title's entrance until the Options list opens again: SCREEN ADJUST's own drawing stays off, also while
// the routine fades out after Back (the rows close with the title).
std::atomic<bool> g_adjustHidden{false};

uint8_t *ptr(uint8_t *ram, uint32_t address) { return ram + (address & 0x01FFFFFFu); }
uint32_t rd32(uint8_t *ram, uint32_t address) { uint32_t v; std::memcpy(&v, ptr(ram, address), 4); return v; }
void ret(R5900Context *ctx, int32_t value) { setReturnS32(ctx, value); ctx->pc = getRegU32(ctx, 31); }

// Sub-file n of a container: u32 count, count sizes (16-byte units), then the sub-files (16-byte aligned).
bool subFile(uint8_t *ram, uint32_t container, uint32_t n, uint32_t &address, uint32_t &size)
{
    const uint32_t count = rd32(ram, container);
    if (count == 0u || count > 4096u || n >= count) return false;
    address = container + ((count + 4u) >> 2) * 16u;
    for (uint32_t i = 0; i < n; ++i) address += rd32(ram, container + 4u + 4u * i) * 16u;
    size = rd32(ram, container + 4u + 4u * n) * 16u;
    return size != 0u && (address & 0x01FFFFFFu) + size <= 0x02000000u;
}
const Tim2Picture *tim(uint8_t *ram, uint32_t address, uint32_t size, std::vector<Tim2Picture> &store)
{
    store = findTim2(ptr(ram, address), size);
    return store.empty() ? nullptr : &store.front();
}

// Letters of the word strip (sub-file 12) by character: (row, text) of the game's words.
const std::array<std::pair<int, const char *>, 4> kLetterRows{{{0, "SETTINGS"}, {1, "CONTROLS"}, {6, "OPENING"}, {3, "SCREEN ADJUST"}}};

// "PC SETTINGS" into row 3 of the word strip, in the game's own palette indices.
bool patchListWord(uint8_t *ram, uint32_t container)
{
    uint32_t a, n; std::vector<Tim2Picture> store;
    if (!subFile(ram, container, 12, a, n)) return false;
    const Tim2Picture *t = tim(ram, a, n, store);
    if (!t || t->w != 208 || t->h != 768 || t->imageType != 4) return false;
    const uint8_t *data = ptr(ram, a);
    const MImage strip = decodeTim2(data, n, *t, 0);
    const std::vector<uint8_t> idx = tim2Indices(data, n, *t);
    if (strip.w == 0 || idx.empty()) return false;
    std::vector<Letter> letters[kLetterRows.size()];
    auto find = [&](char c, size_t skip = 0) -> const Letter * {
        for (size_t r = 0; r < kLetterRows.size(); ++r) {
            const char *text = kLetterRows[r].second;
            for (size_t i = 0, k = 0; text[i]; ++i) {
                if (text[i] == ' ') continue;
                if (text[i] == c && k < letters[r].size() && skip-- == 0) return &letters[r][k];
                ++k;
            }
        }
        return nullptr;
    };
    for (size_t r = 0; r < kLetterRows.size(); ++r) {
        const int y0 = kLetterRows[r].first * 24;
        const MImage row = crop(strip, 0, y0, 208, 24);
        std::vector<uint8_t> rowIdx(size_t(208) * 24);
        for (int y = 0; y < 24; ++y) std::memcpy(&rowIdx[size_t(y) * 208], &idx[size_t(y0 + y) * 208], 208);
        size_t count = 0; for (const char *p = kLetterRows[r].second; *p; ++p) count += *p != ' ';
        letters[r] = splitLetters(row, count, &rowIdx);
    }
    // P from OPENING, C from CONTROLS, SETTINGS from SETTINGS (row 0: the letters in order)
    const Letter *P = find('P'), *C = find('C');
    if (!P || !C || letters[0].size() != 8) return false;
    std::vector<const Letter *> word{P, C, nullptr};
    for (const Letter &l : letters[0]) word.push_back(&l);
    std::vector<uint8_t> wordIdx;
    const MImage built = buildWord(word, 9, 2, 4, &wordIdx);
    if (built.w > 208) return false;
    // write: clear the row to index 0 (transparent), then the word's indices
    uint8_t *pix = ptr(ram, a) + t->pixels;
    for (int y = 0; y < 24; ++y)
        for (int x = 0; x < 208; ++x) {
            const size_t k = size_t(kWordRow * 24 + y) * 208 + x;
            uint8_t v = 0;
            if (x < built.w && wordIdx[size_t(y) * built.w + x] != 255) v = wordIdx[size_t(y) * built.w + x];
            pix[k / 2] = uint8_t((k & 1) ? ((pix[k / 2] & 0x0F) | (v << 4)) : ((pix[k / 2] & 0xF0) | v));
        }
    return true;
}

// Core column runs of a title (its solid letters, left to right).
std::vector<std::pair<int, int>> coreRuns(const MImage &img)
{
    std::vector<std::pair<int, int>> out; bool in = false; int start = 0;
    for (int x = 0; x <= img.w; ++x) {
        bool core = false;
        for (int y = 0; x < img.w && y < img.h && !core; ++y) core = img.at(x, y)[3] >= kCore;
        if (core && !in) { in = true; start = x; }
        if (!core && in) { in = false; out.push_back({start, x}); }
    }
    return out;
}

// Issue 027 v4: the solid letters of a title of `count` letters. Some letters' cores touch (SAVE / LOAD's A and V,
// SETTINGS' two T): specks are dropped, then the widest run is split at its thinnest column (in its middle 40 %)
// until there are as many runs as letters.
std::vector<std::pair<int, int>> letterRuns(const MImage &img, size_t count)
{
    std::vector<int> core(size_t(img.w), 0);
    for (int x = 0; x < img.w; ++x) for (int y = 0; y < img.h; ++y) core[size_t(x)] += img.at(x, y)[3] >= kCore;
    std::vector<std::pair<int, int>> runs;
    for (const auto &r : coreRuns(img)) if (r.second - r.first >= 3) runs.push_back(r);
    while (!runs.empty() && runs.size() < count) {
        const auto widest = std::max_element(runs.begin(), runs.end(),
                                             [](const auto &a, const auto &b) { return a.second - a.first < b.second - b.first; });
        const int a = widest->first, b = widest->second, lo = a + (b - a) * 3 / 10, hi = a + (b - a) * 7 / 10;
        if (hi <= lo) break;
        int cut = lo;
        for (int x = lo; x < hi; ++x) if (core[size_t(x)] < core[size_t(cut)]) cut = x;
        *widest = {a, cut};
        runs.insert(widest + 1, {cut + 1, b});
    }
    return runs;
}

// "PC SETTINGS" title into the SCREEN ADJUST title picture (sub-file 7): solid letters from the OPTIONS (3),
// CONTROLS (5) and SETTINGS (4) titles, the game's glow regenerated, fitted to the picture's palette.
bool patchTitle(uint8_t *ram, uint32_t container)
{
    std::vector<Tim2Picture> s3, s4, s5, s7;
    uint32_t a[4], n[4]; const uint32_t files[4] = {3, 4, 5, 7};
    for (int i = 0; i < 4; ++i) if (!subFile(ram, container, files[i], a[i], n[i])) return false;
    const Tim2Picture *t3 = tim(ram, a[0], n[0], s3), *t4 = tim(ram, a[1], n[1], s4), *t5 = tim(ram, a[2], n[2], s5),
                      *t7 = tim(ram, a[3], n[3], s7);
    if (!t3 || !t4 || !t5 || !t7 || t7->w != 280 || t7->h != 40 || t7->imageType != 5) return false;
    const MImage options = decodeTim2(ptr(ram, a[0]), n[0], *t3), settings = decodeTim2(ptr(ram, a[1]), n[1], *t4),
                controls = decodeTim2(ptr(ram, a[2]), n[2], *t5);
    const auto ro = coreRuns(options), rc = coreRuns(controls), rs = coreRuns(settings);
    if (ro.size() < 2 || rc.empty() || rs.empty()) return false;
    const MImage P = crop(cores(options), ro[1].first, 0, ro[1].second - ro[1].first, 40);
    const MImage C = crop(cores(controls), rc[0].first, 0, rc[0].second - rc[0].first, 40);
    const MImage S = crop(cores(settings), rs.front().first, 0, rs.back().second - rs.front().first, 40);
    MImage word(8 + P.w + 2 + C.w + 15 + S.w + 10, 40);
    auto paste = [&](const MImage &src, int x0) { for (int y = 0; y < 40; ++y) std::memcpy(word.at(x0, y), src.at(0, y), size_t(src.w) * 4); };
    paste(P, 8); paste(C, 8 + P.w + 2); paste(S, 8 + P.w + 2 + C.w + 15);
    const MImage glowed = applyGlow(word, learnGlow(settings));
    if (glowed.w > 280) return false;
    MImage full(280, 40);
    for (int y = 0; y < 40; ++y) std::memcpy(full.at(0, y), glowed.at(0, y), size_t(glowed.w) * 4);
    const std::vector<uint8_t> q = quantize(full, ptr(ram, a[3]), *t7);
    if (q.size() != size_t(280) * 40) return false;
    std::memcpy(ptr(ram, a[3]) + t7->pixels, q.data(), q.size());
    return true;
}

// Issue 027 v4: a title of the title font (MENU, SAVE STATE, LOAD STATE): solid letters cut from the Options screens'
// titles (sub-files 3-10, letterRuns), 2 columns apart and 15 between words as in PC SETTINGS, the game's glow
// regenerated around them.
MImage titleWord(uint8_t *ram, uint32_t container, const char *text)
{
    static const std::array<std::pair<uint32_t, const char *>, 8> kTitles{{{3, "OPTIONS"}, {4, "SETTINGS"},
        {5, "CONTROLS"}, {6, "SOUND"}, {7, "SCREENADJUST"}, {8, "SAVE/LOAD"}, {9, "MOVIES"}, {10, "OPENING"}}};
    std::vector<std::pair<char, MImage>> letters;
    MImage settings;
    for (const auto &[file, word] : kTitles) {
        uint32_t a, n; std::vector<Tim2Picture> pics;
        if (!subFile(ram, container, file, a, n)) return {};
        const Tim2Picture *t = tim(ram, a, n, pics);
        if (!t) return {};
        const MImage img = decodeTim2(ptr(ram, a), n, *t);
        if (file == 4) settings = img;
        const auto runs = letterRuns(img, std::strlen(word));
        if (runs.size() != std::strlen(word)) continue;
        const MImage solid = cores(img);
        for (size_t i = 0; i < runs.size(); ++i)
            letters.push_back({word[i], crop(solid, runs[i].first, 0, runs[i].second - runs[i].first, 40)});
    }
    std::vector<std::pair<const MImage *, int>> placed;
    int pen = 8;
    for (const char *c = text; *c; ++c) {
        if (*c == ' ') { pen += 13; continue; }
        const auto it = std::find_if(letters.begin(), letters.end(), [&](const auto &l) { return l.first == *c; });
        if (it == letters.end() || !settings.w) return {};
        placed.push_back({&it->second, pen});
        pen += it->second.w + 2;
    }
    MImage word(pen + 8, 40);
    for (const auto &[letter, x0] : placed)
        for (int y = 0; y < 40; ++y) std::memcpy(word.at(x0, y), letter->at(0, y), size_t(letter->w) * 4);
    return applyGlow(word, learnGlow(settings));
}

// Issue 027 v4: the K of the label font, which English discs do not have (their Q is in the SOUND TEST track
// names). Three strokes of our own - a stem and two arms at about 45 degrees, placed like the K of the German disc's
// label font, which was the model - shaded the way this font shades its strokes: the fill by coverage (8x8 samples
// per pixel), then a dark rim and a soft shadow by distance from the fill. palette: the label strip's 16 colours
// (1-5 shadow, 6 rim, 7-15 fill).
Letter drawnK(const uint8_t *palette)
{
    constexpr int W = 19, H = 24, S = 8;
    struct Stroke { float x0, y0, x1, y1, half; };
    constexpr Stroke kStrokes[3] = {{4.0f, 3.0f, 4.0f, 23.0f, 1.55f}, {14.4f, 4.0f, 3.9f, 14.5f, 1.25f},
                                    {5.9f, 12.0f, 14.9f, 21.6f, 1.25f}};
    auto inside = [&](float x, float y) {
        if (y < 5.0f || y >= 21.0f) return false;     // fill rows 5-20, as every label letter
        for (const Stroke &st : kStrokes) {
            const float vx = st.x1 - st.x0, vy = st.y1 - st.y0;
            const float t = std::clamp(((x - st.x0) * vx + (y - st.y0) * vy) / (vx * vx + vy * vy), 0.0f, 1.0f);
            if (std::hypot(x - (st.x0 + t * vx), y - (st.y0 + t * vy)) <= st.half) return true;
        }
        return false;
    };
    std::array<uint8_t, W * H> idx{};
    std::vector<std::pair<int, int>> fill;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            int hits = 0;
            for (int sy = 0; sy < S; ++sy)
                for (int sx = 0; sx < S; ++sx) hits += inside(x + (sx + 0.5f) / S, y + (sy + 0.5f) / S);
            const float cover = float(hits) / (S * S);
            if (cover < 0.3f) continue;
            idx[size_t(y) * W + x] = cover >= 0.92f ? 15 : cover >= 0.8f ? 14 : cover >= 0.65f ? 11 : cover >= 0.5f ? 9 : 8;
            fill.push_back({x, y});
        }
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            if (idx[size_t(y) * W + x]) continue;
            float d = 1e9f;
            for (const auto &[fx, fy] : fill) d = std::min(d, std::hypot(float(fx - x), float(fy - y)));
            idx[size_t(y) * W + x] = d <= 1.0f ? 6 : d <= 1.5f ? 4 : d <= 2.3f ? 2 : d <= 2.9f ? 1 : 0;
        }
    Letter k;
    k.img = MImage(W, H);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const uint8_t *c = palette + size_t(idx[size_t(y) * W + x]) * 4;
            uint8_t *o = k.img.at(x, y);
            o[0] = c[0]; o[1] = c[1]; o[2] = c[2]; o[3] = uint8_t(std::min(255, c[3] * 2));
        }
    k.fill0 = W; k.fill1 = -1;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            if (isFill(k.img.at(x, y))) { k.fill0 = std::min(k.fill0, x); k.fill1 = std::max(k.fill1, x); }
    return k;
}

std::vector<uint8_t> readFile(const std::filesystem::path &p, uint64_t offset = 0, uint64_t size = 0)
{
    std::ifstream f(p, std::ios::binary); if (!f) return {};
    if (!size) { f.seekg(0, std::ios::end); size = uint64_t(f.tellg()) - offset; }
    std::vector<uint8_t> out(size); f.seekg(std::streamoff(offset)); f.read(reinterpret_cast<char *>(out.data()), std::streamsize(size));
    return f ? out : std::vector<uint8_t>{};
}

// A container read from the disc: every sub-file inside the buffer.
bool containerFits(const std::vector<uint8_t> &c)
{
    if (c.size() < 16) return false;
    const uint32_t count = le32(c.data());
    if (count == 0u || count > 4096u) return false;
    uint64_t end = uint64_t((count + 4u) >> 2) * 16u;
    if (4u + 4u * uint64_t(count) > c.size()) return false;
    for (uint32_t i = 0; i < count; ++i) end += uint64_t(le32(c.data() + 4 + 4 * i)) * 16u;
    return end <= c.size();
}

// The Options menu file (LINKDATA entry 41, LZP2) from the disc, unpacked: the file the game unpacks into its RAM.
// Empty if it cannot be read. `index` gets the LINKDATA index.
std::vector<uint8_t> readMenuFile(std::vector<LinkEntry> *index = nullptr)
{
    const auto dir = PS2Runtime::getIoPaths().elfDirectory;
    const auto idxFile = readFile(dir / "LINKDATA.IDX");
    const auto idx = parseLinkIndex(idxFile.data(), idxFile.size());
    if (index) *index = idx;
    if (idx.size() <= 41) return {};
    const auto packed = readFile(dir / "LINKDATA.BIN", idx[41].offset(), idx[41].size);
    std::vector<uint8_t> menuFile;
    if (!unpackLzp2(packed.data(), packed.size(), menuFile) || !containerFits(menuFile)) return {};
    return menuFile;
}

// Issue 023 (vsync, criterion 3): building the list entry and the title takes ~180 ms (the title's glow and palette
// fitting), and the game's thread waits for listOpen, so the PS2's fields stopped meanwhile. Both are built once when
// the game starts, on a thread of their own, from the disc's copy of the menu file (the helpers address it like the
// game's RAM copy, at address 0). listOpen copies the finished sub-files when the game's copies of the sub-files they
// are made from are the disc's, byte for byte; otherwise it builds them in place, as before.
constexpr std::array<uint32_t, 5> kPatchedFrom{3, 4, 5, 7, 12};   // titles OPTIONS, SETTINGS, CONTROLS, SCREEN ADJUST; word strip
struct Prebuilt
{
    bool word = false, title = false;               // what patchListWord / patchTitle returned
    std::array<std::vector<uint8_t>, 5> original;   // kPatchedFrom as on the disc
    std::vector<uint8_t> titlePicture, strip;       // sub-files 7 and 12 after the patch
};
Prebuilt prebuild()
{
    const auto t0 = std::chrono::steady_clock::now();
    Prebuilt p;
    std::vector<uint8_t> file = readMenuFile();
    uint32_t a[5], n[5];
    for (size_t i = 0; i < kPatchedFrom.size(); ++i) {
        if (file.empty() || !subFile(file.data(), 0u, kPatchedFrom[i], a[i], n[i])) {
            std::fprintf(stderr, "[dw5xl:pc-settings] menu pictures not prebuilt: menu file not read from the disc\n");
            return {};
        }
        p.original[i].assign(file.data() + a[i], file.data() + a[i] + n[i]);
    }
    p.word = patchListWord(file.data(), 0u);
    p.title = p.word && patchTitle(file.data(), 0u);
    p.titlePicture.assign(file.data() + a[3], file.data() + a[3] + n[3]);
    p.strip.assign(file.data() + a[4], file.data() + a[4] + n[4]);
    std::fprintf(stderr, "[dw5xl:pc-settings] menu pictures prebuilt from the disc in %.1f ms: list entry %s, title %s\n",
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(),
                 p.word ? "PC SETTINGS" : "unchanged", p.title ? "PC SETTINGS" : "unchanged");
    return p;
}
std::future<Prebuilt> g_prebuilding;   // started by install()

// The game's copy of the patched sub-files gets the prebuilt bytes if every sub-file they are made from is the disc's.
bool copyPrebuilt(uint8_t *ram, uint32_t container, bool &word, bool &title)
{
    static std::optional<Prebuilt> s_prebuilt;   // the game's thread only; waits once if the build is still running
    if (!s_prebuilt) {
        if (!g_prebuilding.valid()) return false;
        s_prebuilt = g_prebuilding.get();
    }
    const Prebuilt &p = *s_prebuilt;
    if (!p.word) return false;
    uint32_t a[5], n[5];
    for (size_t i = 0; i < kPatchedFrom.size(); ++i)
        if (!subFile(ram, container, kPatchedFrom[i], a[i], n[i]) || n[i] != p.original[i].size() ||
            std::memcmp(ptr(ram, a[i]), p.original[i].data(), n[i]) != 0)
            return false;
    std::memcpy(ptr(ram, a[3]), p.titlePicture.data(), n[3]);
    std::memcpy(ptr(ram, a[4]), p.strip.data(), n[4]);
    word = p.word;
    title = p.title;
    return true;
}

// FNV-1a of a sub-file, for the log: the same pictures give the same number whichever way they were made.
uint32_t subFileHash(uint8_t *ram, uint32_t container, uint32_t file)
{
    uint32_t a = 0, n = 0, h = 2166136261u;
    if (subFile(ram, container, file, a, n))
        for (uint32_t i = 0; i < n; ++i) h = (h ^ ptr(ram, a)[i]) * 16777619u;
    return h;
}

// Patched once per loaded menu file; the marker is the patched row's first bytes.
uint32_t g_patchedContainer = 0;
std::array<uint8_t, 16> g_patchedMark{};
void listOpen(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (getRegU32(ctx, 4) == 1u) {
        g_adjustHidden.store(false, std::memory_order_relaxed);
        const uint32_t container = rd32(ram, kMenuContainerPtr);
        uint32_t a = 0, n = 0; std::vector<Tim2Picture> store;
        const Tim2Picture *t = subFile(ram, container, 12, a, n) ? tim(ram, a, n, store) : nullptr;
        uint8_t *row = t ? ptr(ram, a) + t->pixels + size_t(kWordRow * 24 + 8) * 104 : nullptr;
        if (row && (container != g_patchedContainer || std::memcmp(row, g_patchedMark.data(), 16) != 0)) {
            // The game's thread waits for this (its fields stop meanwhile): the time shows what it costs.
            // DW5XL-DEBUG: PS2X_PCSETTINGS_INPLACE=1 builds the pictures here, as before the prebuild (to compare).
            static const bool s_inPlace = [] { const char *v = std::getenv("PS2X_PCSETTINGS_INPLACE"); return v && *v == '1'; }();
            const auto t0 = std::chrono::steady_clock::now();
            bool word = false, title = false;
            const bool prebuilt = !s_inPlace && copyPrebuilt(ram, container, word, title);
            if (!prebuilt) {
                word = patchListWord(ram, container);
                title = word && patchTitle(ram, container);
            }
            std::fprintf(stderr, "[dw5xl:pc-settings] menu pictures at 0x%08x: list entry %s, title %s (%s, %.2f ms; "
                         "title %08x, strip %08x)\n", container, word ? "PC SETTINGS" : "unchanged",
                         title ? "PC SETTINGS" : "unchanged", prebuilt ? "prebuilt" : "built here",
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(),
                         subFileHash(ram, container, 7), subFileHash(ram, container, 12));
            g_patchedContainer = container;
            std::memcpy(g_patchedMark.data(), row, 16);
        }
    }
    g_original[ListOpen](ram, ctx, runtime);
}

// --- the screen: the game's SCREEN ADJUST routine runs it --------------------------------------------------------
void title(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (getRegU32(ctx, 4) == kAdjustSlot) {
        dw5xl::pcsettings::setOpen(getRegU32(ctx, 5) != 0u);
        if (getRegU32(ctx, 5) != 0u) g_adjustHidden.store(true, std::memory_order_relaxed);
    }
    g_original[Title](ram, ctx, runtime);
}
void offsetX(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (dw5xl::pcsettings::isOpen()) return ret(ctx, 0);
    g_original[OffsetX](ram, ctx, runtime);
}
void offsetY(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (dw5xl::pcsettings::isOpen()) return ret(ctx, 0);
    g_original[OffsetY](ram, ctx, runtime);
}
// The routine asks for (x, y) = its position +-2 per direction (position read as 0 here), (0, 0) for Start.
void offsetSet(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (!dw5xl::pcsettings::isOpen()) return g_original[OffsetSet](ram, ctx, runtime);
    const int32_t x = int32_t(getRegU32(ctx, 4)), y = int32_t(getRegU32(ctx, 5));
    using dw5xl::pcsettings::Input;
    const Input in = y < 0 ? Input::Up : y > 0 ? Input::Down : x < 0 ? Input::Left : x > 0 ? Input::Right : Input::Default;
    const bool changed = dw5xl::pcsettings::input(in);
    // The game's other Options screens sound a cursor move (0) and a changed value (1); SCREEN ADJUST itself already
    // sounds Start (3, DEFAULT) and Back (4). Continue into the game's sound call, which returns to this call's caller.
    if (changed && in != Input::Default) {
        ctx->r[4] = _mm_set_epi64x(0, 0);
        ctx->r[5] = _mm_set_epi64x(0, (in == Input::Up || in == Input::Down) ? 0 : 1);
        ctx->pc = kMenuSound;
        if (dw5xl::pcsettings::trace()) std::fprintf(stderr, "[pc-settings] menu sound %d\n", int(getRegU32(ctx, 5)));
        return;
    }
    ret(ctx, 0);
}
void offsetApply(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (dw5xl::pcsettings::isOpen()) return ret(ctx, 0);
    g_original[OffsetApply](ram, ctx, runtime);
}
void adjustDraw(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (g_adjustHidden.load(std::memory_order_relaxed)) return ret(ctx, 0);
    g_original[AdjustDraw](ram, ctx, runtime);
}
void adjustGuides(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (g_adjustHidden.load(std::memory_order_relaxed)) return ret(ctx, 0);
    g_original[AdjustGuides](ram, ctx, runtime);
}
void buttonBar(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (getRegU32(ctx, 4) == kAdjustBar && dw5xl::pcsettings::isOpen()) ctx->r[4] = _mm_set_epi64x(0, int64_t(kSettingsBar));
    g_original[ButtonBar](ram, ctx, runtime);
}

PS2Runtime *g_runtime = nullptr;
void backHeld();

// The field of the button bar's last per-frame step (+1; 0 = never). The battle's own menus (pause menu, battle log)
// step it every field from their frame step (ovl01 0x6907F0); the fighting never does (measured on the battle route).
std::atomic<uint64_t> g_barStepField{0};
void barStep(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    g_barStepField.store(runtime->eeScheduler().currentVSyncTick() + 1u, std::memory_order_relaxed);
    g_original[BarStep](ram, ctx, runtime);
}

// The game's menu sounds for the in-play screen, where the game and its sound processor are paused: learned when the
// game plays them (title, menus): the id asked of 0x149900, then the SPU2 voices keyed on within a few fields (one-shot
// samples only), replayed on their own (ps2x::iop::renderSpu2KeyOns).
constexpr size_t kSoundIds = 8;
constexpr uint64_t kSoundWindowFields = 4;
struct LearnedSound { std::vector<ps2x::iop::Spu2KeyOn> voices; uint64_t version = 0; };
std::mutex g_soundMutex;
std::array<LearnedSound, kSoundIds> g_sounds;               // guarded by g_soundMutex
std::atomic<int> g_soundRequest{-1};
std::atomic<uint64_t> g_soundRequestField{0};
std::vector<ps2x::iop::Spu2KeyOn> g_soundVoices;            // the game's thread only
void menuSound(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t id = getRegU32(ctx, 5);
    if (dw5xl::pcsettings::trace())
        std::fprintf(stderr, "[pc-settings] game sound (%u, %u) at field %llu\n", getRegU32(ctx, 4), id,
                     static_cast<unsigned long long>(runtime->eeScheduler().currentVSyncTick()));
    if (getRegU32(ctx, 4) == 0u && id < kSoundIds) {
        g_soundVoices.clear();
        g_soundRequestField.store(runtime->eeScheduler().currentVSyncTick(), std::memory_order_relaxed);
        g_soundRequest.store(int(id), std::memory_order_relaxed);
    }
    g_original[MenuSound](ram, ctx, runtime);
}
bool soundWanted()
{
    return g_soundRequest.load(std::memory_order_relaxed) >= 0 &&
           g_runtime->eeScheduler().currentVSyncTick() <= g_soundRequestField.load(std::memory_order_relaxed) + kSoundWindowFields;
}
void soundKeyOn(const ps2x::iop::Spu2KeyOn &keyOn)
{
    const int id = g_soundRequest.load(std::memory_order_relaxed);
    if (dw5xl::pcsettings::trace())
        std::fprintf(stderr, "[pc-settings] key-on core %u voice %u pitch %04x %zu bytes%s for sound %d at field %llu\n",
                     keyOn.core, keyOn.voice, keyOn.pitch, keyOn.adpcm.size(), keyOn.loops ? " (loops)" : "", id,
                     static_cast<unsigned long long>(g_runtime->eeScheduler().currentVSyncTick()));
    if (id < 0 || keyOn.loops || keyOn.adpcm.size() > 128u * 1024u || g_soundVoices.size() >= 4) return;
    g_soundVoices.push_back(keyOn);
    std::lock_guard<std::mutex> lock(g_soundMutex);
    g_sounds[size_t(id)].voices = g_soundVoices;
    ++g_sounds[size_t(id)].version;
}

void install(PS2Runtime &runtime)
{
    g_runtime = &runtime;
    struct Hook { uint32_t address; std::array<uint32_t, 3> code; PS2Runtime::RecompiledFunction fn; };
    const std::array<Hook, 11> hooks{{
        {kListOpen, {0x27bdffd0u, 0xffbf0020u, 0x7fb10010u}, &listOpen},
        {kTitle, {0x27bdffd0u, 0xffbf0020u, 0x7fb10010u}, &title},
        {kOffsetX, {0x27bdfff0u, 0xffbf0000u, 0x0c06b184u}, &offsetX},
        {kOffsetY, {0x27bdfff0u, 0xffbf0000u, 0x0c06b184u}, &offsetY},
        {kOffsetSet, {0x27bdffd0u, 0xffbf0020u, 0x7fb10010u}, &offsetSet},
        {kOffsetApply, {0x27bdffe0u, 0xffbf0010u, 0x0c06b184u}, &offsetApply},
        {kAdjustDraw, {0x27bdffb0u, 0xffbf0040u, 0x7fb30030u}, &adjustDraw},
        {kButtonBar, {0x27bdffb0u, 0x3c020032u, 0xffbf0030u}, &buttonBar},
        {kAdjustGuides, {0x27bdffb0u, 0xffbf0040u, 0x7fb30030u}, &adjustGuides},
        {kBarStep, {0x27bdffa0u, 0x3c010060u, 0xffbf0050u}, &barStep},
        {kMenuSound, {0x27bdffc0u, 0x240300cau, 0xffbf0030u}, &menuSound},
    }};
    for (const Hook &h : hooks)
        for (int i = 0; i < 3; ++i)
            if (runtime.memory().read32(h.address + 4u * i) != h.code[i] || !runtime.hasFunction(h.address)) {
                std::fprintf(stderr, "[dw5xl:pc-settings] declined: unexpected code at 0x%08x\n", h.address);
                return;
            }
    for (size_t i = 0; i < hooks.size(); ++i) {
        const auto current = runtime.lookupFunction(hooks[i].address);
        if (current != hooks[i].fn) g_original[i] = current;
        if (!g_original[i]) return;
    }
    for (const Hook &h : hooks) runtime.replaceFunction(h.address, h.fn);
    ps2_host_input::setBackHoldAction(kBackHoldSeconds, &backHeld);
    runtime.setSpu2KeyOnObserver(&soundWanted, &soundKeyOn);
    g_prebuilding = std::async(std::launch::async, &prebuild);
    std::fprintf(stderr, "[dw5xl:pc-settings] installed (Options: SCREEN ADJUST -> PC SETTINGS)\n");
}
}

namespace dw5xl::pcsettings {
namespace {
std::mutex g_mutex;
Snapshot g_state;                                  // guarded by g_mutex
std::atomic<bool> g_open{false};                   // the Options menu's screen is open
constexpr int kValueCount[kRows] = {2, 3, 5, 2, 2, 3, kFovValues, 2, 1, 0};   // FRAME RATE: the screen's row (frameRateValues)
}
// DW5XL-DEBUG issue 023 3S: PS2X_PCSETTINGS_TRACE=1 logs opening, closing and every navigation input.
bool trace() { static const bool on = [] { const char *v = std::getenv("PS2X_PCSETTINGS_TRACE"); return v && *v == '1'; }(); return on; }
namespace {
// Opens (Closed -> mode) or closes (mode -> Closed); false when the screen is in another mode.
bool switchMode(Mode from, Mode to)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_state.mode != from) return false;
    if (trace()) std::fprintf(stderr, "[pc-settings] %s %s\n", to == Mode::Closed ? "close" : "open",
                              (to == Mode::InPlay || from == Mode::InPlay) ? "in-play" : "options");
    if (to != Mode::Closed) { g_state.page = PageMenu; g_state.row = 0; g_state.needsInit = true; }
    g_state.mode = to;
    ++g_state.version;
    return true;
}
}
void setOpen(bool open)
{
    if (open ? switchMode(Mode::Closed, Mode::Options) : switchMode(Mode::Options, Mode::Closed))
        g_open.store(open, std::memory_order_release);
}
bool isOpen() { return g_open.load(std::memory_order_acquire); }
bool input(Input in)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    Snapshot &s = g_state;
    const Snapshot before = s;
    int *value[kRows] = {&s.values.vsync, &s.values.resolution, &s.values.antiAliasing, &s.values.display, &s.values.showFps, &s.values.aspect, &s.values.fov, &s.values.sharpen, &s.values.frameRate, nullptr};
    const int rows = pageRows(s.page);
    int *current = s.page == PageMenu ? nullptr : value[kPages[s.page - 1][s.row]];
    const Row onRow = s.page == PageMenu ? RowDefault : kPages[s.page - 1][s.row];
    // Issue 068: the ANTI-ALIASING row has only the values that have an effect (the window thread keeps the number).
    // Issue 049 v3.18: the FRAME RATE row has the values of the screen the window is on (the window thread keeps it).
    const int count = s.page == PageMenu ? 0 : onRow == RowAntiAliasing ? std::min(s.antiAliasingValues, kValueCount[onRow])
                    : onRow == RowFrameRate ? std::max(1, s.frameRateValues) : kValueCount[onRow];
    switch (in) {
    case Input::Up: s.row = (s.row + rows - 1) % rows; break;
    case Input::Down: s.row = (s.row + 1) % rows; break;
    case Input::Left: if (current && *current > 0) --*current, s.changed = true, s.touched |= 1u << onRow; break;
    case Input::Right: if (current && *current + 1 < count) ++*current, s.changed = true, s.touched |= 1u << onRow; break;
    case Input::Default:                                // only the page being looked at
        if (s.page != PageMenu) {
            const Values defaults;
            for (int i = 0; i < rows; ++i) {
                const Row row = kPages[s.page - 1][i];
                if (value[row]) {
                    *value[row] = row == RowVsync ? defaults.vsync : row == RowScale ? defaults.resolution : row == RowAntiAliasing ? defaults.antiAliasing
                        : row == RowDisplay ? defaults.display : row == RowShowFps ? defaults.showFps : row == RowAspect ? defaults.aspect
                        : row == RowFov ? defaults.fov : row == RowFrameRate ? defaults.frameRate : defaults.sharpen;
                    s.touched |= 1u << row;
                }
            }
            s.changed = true;
        }
        break;
    case Input::Enter: if (s.page == PageMenu) { s.page = s.row + 1; s.row = 0; } break;
    case Input::Leave: if (s.page != PageMenu) { s.row = s.page - 1; s.page = PageMenu; } break;
    }
    ++s.version;
    if (trace())
        std::fprintf(stderr, "[pc-settings] input %d -> row %d values vsync=%d res=%d aa=%d display=%d fps=%d aaValues=%d\n", int(in), s.row,
                     s.values.vsync, s.values.resolution, s.values.antiAliasing, s.values.display, s.values.showFps, s.antiAliasingValues);
    return s.row != before.row || s.page != before.page || s.changed != before.changed || std::memcmp(&s.values, &before.values, sizeof(Values)) != 0;
}
Snapshot snapshot() { std::lock_guard<std::mutex> lock(g_mutex); return g_state; }
void setValues(const Values &v) { std::lock_guard<std::mutex> lock(g_mutex); g_state.values = v; g_state.needsInit = false; ++g_state.version; }
void clearChanged() { std::lock_guard<std::mutex> lock(g_mutex); g_state.changed = false; g_state.touched = 0; }
// Issue 068. A change of the player's that is not applied yet keeps the row as they set it: it is applied in the
// next frame, and the row follows the renderer again after that.
void syncAntiAliasingRow(int values, int drawn)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    values = std::max(1, std::min(values, kValueCount[RowAntiAliasing]));
    drawn = std::max(0, std::min(drawn, values - 1));
    if (g_state.antiAliasingValues == values && (g_state.changed || g_state.values.antiAliasing == drawn)) return;
    g_state.antiAliasingValues = values;
    if (!g_state.changed) g_state.values.antiAliasing = drawn;
    ++g_state.version;
}
// Issue 049 v3.18: as the anti-aliasing row: a change not applied yet is kept; otherwise the row follows the screen.
void syncFrameRateRow(int values, int inUse)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    values = std::max(1, values);
    inUse = std::max(0, std::min(inUse, values - 1));
    if (g_state.frameRateValues == values && (g_state.changed || g_state.values.frameRate == inUse)) return;
    g_state.frameRateValues = values;
    if (!g_state.changed) g_state.values.frameRate = inUse;
    else g_state.values.frameRate = std::min(g_state.values.frameRate, values - 1);
    ++g_state.version;
}
// Issue 027 v4: PC SETTINGS opened from the in-play MENU starts at its first row, with the current settings.
void restartRows() { std::lock_guard<std::mutex> lock(g_mutex); g_state.page = PageMenu; g_state.row = 0; g_state.needsInit = true; ++g_state.version; }
}

// --- the doors during play (window thread) -------------------------------------------------------------------------
namespace {
using dw5xl::pcsettings::Input;
using dw5xl::pcsettings::Mode;
constexpr uint16_t kPadTriangle = 0x1000u;            // the game's Back in its menus
constexpr uint16_t kPadStart = 0x0008u;               // SCREEN ADJUST's reset (DEFAULT)
std::atomic<bool> g_backHeld{false};
// Opened during the fighting (the battle code overlay is loaded and none of its menus is up): the paused game
// darkened behind the screen; anywhere else (title, main menu, Options, the battle's pause menu and other menus) the
// Options menu's background replaces the game's picture.
bool g_overBattle = false;
void backHeld() { g_backHeld.store(true, std::memory_order_release); }

// A learned menu sound, rendered once per learned version and played through the host's audio device.
struct PlayableSound { Sound sound{}; uint64_t version = 0; bool loaded = false; };
std::array<PlayableSound, kSoundIds> g_playable;
void playMenuSound(int id)
{
    if (!IsAudioDeviceReady() || id < 0 || size_t(id) >= kSoundIds) return;
    std::vector<ps2x::iop::Spu2KeyOn> voices;
    uint64_t version = 0;
    {
        std::lock_guard<std::mutex> lock(g_soundMutex);
        // the Options screens' cursor (0) is learned only once Options was visited; the main menu's cursor (2) always
        // plays before a battle
        if (id == 0 && g_sounds[0].voices.empty()) id = 2;
        voices = g_sounds[size_t(id)].voices;
        version = g_sounds[size_t(id)].version;
    }
    if (voices.empty()) {
        if (dw5xl::pcsettings::trace()) std::fprintf(stderr, "[pc-settings] in-play sound %d: not learned yet\n", id);
        return;
    }
    PlayableSound &p = g_playable[size_t(id)];
    if (!p.loaded || p.version != version) {
        std::vector<int16_t> pcm = ps2x::iop::renderSpu2KeyOns(voices, 48000u * 2u);
        if (pcm.size() < 4) return;
        if (p.loaded) UnloadSound(p.sound);
        ::Wave wave{unsigned(pcm.size() / 2), 48000u, 16u, 2u, pcm.data()};
        p.sound = LoadSoundFromWave(wave);
        p.version = version;
        p.loaded = true;
        if (dw5xl::pcsettings::trace())
            std::fprintf(stderr, "[pc-settings] in-play sound %d: %zu voice(s), %zu frames\n", id, voices.size(), pcm.size() / 2);
        // DW5XL-DEBUG issue 023 3S: PS2X_PCSETTINGS_SOUND_DUMP=<dir> saves each rendered sound as menu_sound_<id>.wav
        if (const char *dir = std::getenv("PS2X_PCSETTINGS_SOUND_DUMP"); dir && *dir)
            ExportWave(wave, (std::string(dir) + "/menu_sound_" + std::to_string(id) + ".wav").c_str());
    }
    PlaySound(p.sound);
}

// --- issue 027 v4: the in-play MENU and the state lists (window thread) ---------------------------------------------
// Esc or Back held opens the MENU: RESUME, SAVE STATE, LOAD STATE, PC SETTINGS. The lists hold QUICK (F5's slot),
// SLOT 1-5 and, in LOAD STATE, UNDO LAST LOAD (the game before the last load). A save is carried out while the game
// stays paused (the scheduler holds at a quiet point and serves it there); a load closes the menu once it is done.
enum class Screen { Menu, Settings, SaveList, LoadList };
// Issue 058: MAIN MENU, the last row, through the game's own Select + Start reset: it works where the game asks for it.
constexpr int kMenuRows = 5, kMainMenuRow = 4, kSlots = 6, kUndoRow = 6;
const char *kMenuLabels[kMenuRows] = {"RESUME", "SAVE STATE", "LOAD STATE", "PC SETTINGS", "MAIN MENU"};
const char *kMenuHelp[kMenuRows] = {"Back to the game.", "Saves the game as it is now. It stays paused.",
                                    "Goes back to a saved moment.", "Graphics and display settings.",
                                    "Leaves for the game's main menu, as Select + Start held does."};
const char *kMainMenuRefused = "Not here: the game can't return to its main menu from this screen.";
const char *kMainMenuQuestion[2] = {"Return to the main menu?", "Progress since your last save will be lost."};
const char *kScreenNames[4] = {"MENU", "PC SETTINGS", "SAVE STATE", "LOAD STATE"};
struct SlotInfo { bool used = false; std::filesystem::file_time_type written{}; std::time_t time = 0; bool olderThanCard = false; uint64_t picture = 0; };
struct MenuState {
    Screen screen = Screen::Menu;
    int menuRow = 0, listRow = 0;
    bool confirm = false;                             // a used slot: the next Cross replaces it
    bool asking = false, askYes = false;              // issue 058: the MAIN MENU question, NO preselected
    std::string saving;                             // a save asked from the list, until its file is written
    std::filesystem::file_time_type savingBefore{};
    std::string picture;                              // a saved state whose picture is still to be read
    bool loading = false;                             // a load asked from the list: the menu closes once it is done
    uint64_t loadsBefore = 0, messagesBefore = 0;
    std::array<SlotInfo, kSlots + 1> slots;           // the last: UNDO LAST LOAD
    std::filesystem::file_time_type cardWritten = std::filesystem::file_time_type::min();   // the card's newest file
    std::time_t cardTime = 0;
} g_menu;

void openInPlay(bool byBackHeld)
{
    if (!dw5xl::pcsettings::switchMode(Mode::Closed, Mode::InPlay)) return;
    ps2_host_input::setGameInputBlocked(true);
    g_runtime->setHostPaused(true);
    const RecompiledModule *module = g_runtime->activeCompiledModule();
    const uint64_t field = g_runtime->eeScheduler().currentVSyncTick(), stepped = g_barStepField.load(std::memory_order_relaxed);
    const bool battleMenu = stepped != 0u && stepped + 2u >= field;   // a menu stepped in one of the last fields
    g_overBattle = module && module->identity && std::strcmp(module->identity, "dw5xl_ovl01") == 0 && !battleMenu;
    std::fprintf(stderr, "[dw5xl:pc-settings] opened during play at field %llu (overlay %s%s): game paused, %s\n",
                 static_cast<unsigned long long>(field), module && module->identity ? module->identity : "none",
                 battleMenu ? ", a menu" : "", g_overBattle ? "darkened" : "menu background");
    g_menu.screen = Screen::Menu; g_menu.menuRow = 0; g_menu.confirm = g_menu.loading = g_menu.asking = false; g_menu.saving.clear();
    std::fprintf(stderr, "[dw5xl:menu] open MENU at field %llu (%s)\n", static_cast<unsigned long long>(field),
                 byBackHeld ? "Back held" : "Esc");
}
void closeInPlay()
{
    if (!dw5xl::pcsettings::switchMode(Mode::InPlay, Mode::Closed)) return;
    g_runtime->setHostPaused(false);
    ps2_host_input::setGameInputBlocked(false);   // buttons still held stay hidden from the game until released
    std::fprintf(stderr, "[dw5xl:pc-settings] closed at field %llu: game resumed\n",
                 static_cast<unsigned long long>(g_runtime->eeScheduler().currentVSyncTick()));
    g_menu.screen = Screen::Menu; g_menu.confirm = g_menu.loading = g_menu.asking = false; g_menu.saving.clear();
}

std::string slotName(int row) { return row == 0 ? "QUICK" : row == kUndoRow ? "UNDO" : "SLOT " + std::to_string(row); }
std::filesystem::path slotPath(int row)
{
    return PS2Runtime::stateDirectory() /
           (row == 0 ? "quick.state" : row == kUndoRow ? "before-load.state" : "slot" + std::to_string(row) + ".state");
}
std::time_t wallTime(std::filesystem::file_time_type t)
{
    return std::chrono::system_clock::to_time_t(std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        t - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now()));
}
std::string timeText(std::time_t t, const char *format)
{
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char text[40] = {};
    std::strftime(text, sizeof(text), format, &tm);
    return text;
}
// The slots as they are on disk with their pictures, and which were made before the memory card's newest file.
void refreshSlots(bool log)
{
    MenuState &M = g_menu;
    M.cardWritten = std::filesystem::file_time_type::min();   // (the file clock's zero may lie in the future)
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(PS2Runtime::getIoPaths().mcRoot, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
        if (it->is_regular_file(ec)) M.cardWritten = std::max(M.cardWritten, it->last_write_time(ec));
    M.cardTime = M.cardWritten == std::filesystem::file_time_type::min() ? 0 : wallTime(M.cardWritten);
    for (int r = 0; r <= kSlots; ++r) {
        SlotInfo &slot = M.slots[size_t(r)];
        if (slot.picture) { ps2x::host::window().dropTexture(slot.picture); slot.picture = 0; }
        slot.written = std::filesystem::last_write_time(slotPath(r), ec);
        slot.used = !ec;
        slot.time = slot.used ? wallTime(slot.written) : 0;
        slot.olderThanCard = slot.used && M.cardTime && slot.written < M.cardWritten;
        std::filesystem::path png = slotPath(r);
        png.replace_extension(".png");
        if (slot.used && std::filesystem::exists(png, ec)) {
            // The picture file into main memory (raylib), then to the window that shows the game (issue 049).
            ::Image file = LoadImage(png.string().c_str());
            if (file.data) {
                ImageFormat(&file, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
                slot.picture = ps2x::host::window().makeTexture(static_cast<const uint8_t *>(file.data), file.width, file.height);
                UnloadImage(file);
            }
        }
    }
    if (!log) return;
    const bool load = M.screen == Screen::LoadList;
    std::string line;
    for (int r = 0; r < (load ? kSlots + 1 : kSlots); ++r) {
        const SlotInfo &slot = M.slots[size_t(r)];
        line += (r ? ", " : "") + slotName(r) + "=" + (slot.used ? timeText(slot.time, "%H:%M:%S") : "empty") +
                (load && slot.olderThanCard ? " older-than-card" : "");
    }
    std::fprintf(stderr, "[dw5xl:menu] list %s: %s (memory card written %s)\n", load ? "LOAD STATE" : "SAVE STATE",
                 line.c_str(), M.cardTime ? timeText(M.cardTime, "%H:%M:%S").c_str() : "never");
}
void showScreen(Screen screen)
{
    MenuState &M = g_menu;
    M.screen = screen; M.listRow = 0; M.confirm = false;
    std::fprintf(stderr, "[dw5xl:menu] screen %s\n", kScreenNames[int(screen)]);
    if (screen == Screen::Settings) dw5xl::pcsettings::restartRows();
    if (screen == Screen::SaveList || screen == Screen::LoadList) refreshSlots(true);
}
// Every frame while the screen is open: a save asked from the list is written (its row shows it, then its picture),
// a load is done (the menu closes) or was refused (its message shows, the menu stays).
void inPlayProgress()
{
    MenuState &M = g_menu;
    const bool refused = g_runtime->stateMessageCount() != M.messagesBefore &&
                         g_runtime->lastStateMessage().rfind("Can't", 0) == 0;
    std::error_code ec;
    if (!M.saving.empty()) {
        const auto written = std::filesystem::last_write_time(M.saving, ec);
        if (!ec && written != M.savingBefore) { M.picture = M.saving; M.saving.clear(); refreshSlots(true); }
        else if (refused) M.saving.clear();
    }
    if (!M.picture.empty()) {                         // the window loop writes the picture once the state is saved
        std::filesystem::path png = M.picture;
        png.replace_extension(".png");
        const auto pictureWritten = std::filesystem::last_write_time(png, ec);
        if (!ec && pictureWritten >= std::filesystem::last_write_time(M.picture, ec) && !ec) { M.picture.clear(); refreshSlots(false); }
    }
    if (M.loading) {
        if (g_runtime->stateLoadCount() != M.loadsBefore) { M.loading = false; closeInPlay(); }
        else if (refused || (g_runtime->stateMessageCount() != M.messagesBefore &&
                             g_runtime->lastStateMessage().rfind("No saved", 0) == 0)) M.loading = false;
    }
}

// DW5XL-DEBUG issue 023 3S: PS2X_PCSETTINGS_SCRIPT="<field>:esc,<frames>:<step>,..." drives the doors and the screen
// in hidden runs (the guest field stops while paused, so later steps count window frames after the previous one).
// Issue 027 v7: "@<field>:<step>" is due at that guest field (steps while the game runs), and window frames while a
// save or load asked from the screen is in progress do not count (the screen takes no input then).
// Steps: esc, hold (Back held), up, down, left, right, cross, back (Triangle), shot=<file.png>, discs (issue 049: the
// Discs window opens or closes, as on its key; taken in the frame after the step).
struct ScriptStep { uint64_t wait = 0; std::string action; bool atField = false; };
std::vector<ScriptStep> g_script;
size_t g_scriptNext = 0;
uint64_t g_scriptFrames = 0;
bool g_scriptWaitLogged = false;
void loadScript()
{
    const char *v = std::getenv("PS2X_PCSETTINGS_SCRIPT");
    if (!v || !*v) return;
    std::string all = v;
    for (size_t at = 0; at <= all.size();) {
        const size_t comma = std::min(all.find(',', at), all.size());
        const std::string step = all.substr(at, comma - at);
        const bool atField = !step.empty() && step[0] == '@';
        if (const size_t colon = step.find(':'); colon != std::string::npos)
            g_script.push_back({std::strtoull(step.c_str() + (atField ? 1 : 0), nullptr, 10), step.substr(colon + 1), atField});
        at = comma + 1;
    }
}
// The script's action for this frame, or empty.
std::string scriptAction()
{
    static std::once_flag once; std::call_once(once, loadScript);
    if (g_scriptNext >= g_script.size()) return {};
    const ScriptStep &step = g_script[g_scriptNext];
    bool due;
    if (g_scriptNext == 0 || step.atField) due = g_runtime->eeScheduler().currentVSyncTick() >= step.wait;
    else if (dw5xl::pcsettings::snapshot().mode == Mode::InPlay && (g_menu.loading || !g_menu.saving.empty())) {
        if (!g_scriptWaitLogged)
            std::fprintf(stderr, "[pc-settings] script step %zu waits for the state request\n", g_scriptNext + 1);
        g_scriptWaitLogged = true;
        return {};
    } else due = ++g_scriptFrames >= step.wait;
    if (!due) return {};
    ++g_scriptNext; g_scriptFrames = 0; g_scriptWaitLogged = false;
    std::fprintf(stderr, "[pc-settings] script step %zu: %s\n", g_scriptNext, step.action.c_str());
    return step.action;
}

// One press per frame from the keyboard or the first pad (stick pushed past half counts once until it returns).
struct Presses { bool up = false, down = false, left = false, right = false, cross = false, back = false; };
Presses readPresses()
{
    Presses p;
    if (ps2_host_input::scripted()) return p;         // a scripted run: only the screen's own script steps
    auto key = [](int k) { return ps2x::host::devices().keyPressed(k) || ps2x::host::devices().keyPressedRepeat(k); };
    p.up = key(KEY_UP) || key(KEY_W); p.down = key(KEY_DOWN) || key(KEY_S);
    p.left = key(KEY_LEFT) || key(KEY_A); p.right = key(KEY_RIGHT) || key(KEY_D);
    p.cross = ps2x::host::devices().keyPressed(KEY_X) || ps2x::host::devices().keyPressed(KEY_SPACE) || ps2x::host::devices().keyPressed(KEY_ENTER);
    p.back = ps2x::host::devices().keyPressed(KEY_V) || ps2x::host::devices().keyPressed(KEY_KP_1);
    for (int pad = 0; pad < 4; ++pad) {
        if (!ps2x::host::devices().padAvailable(pad)) continue;
        p.up |= ps2x::host::devices().padButtonPressed(pad, GAMEPAD_BUTTON_LEFT_FACE_UP);
        p.down |= ps2x::host::devices().padButtonPressed(pad, GAMEPAD_BUTTON_LEFT_FACE_DOWN);
        p.left |= ps2x::host::devices().padButtonPressed(pad, GAMEPAD_BUTTON_LEFT_FACE_LEFT);
        p.right |= ps2x::host::devices().padButtonPressed(pad, GAMEPAD_BUTTON_LEFT_FACE_RIGHT);
        p.cross |= ps2x::host::devices().padButtonPressed(pad, GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
        p.back |= ps2x::host::devices().padButtonPressed(pad, GAMEPAD_BUTTON_RIGHT_FACE_UP);
        static int s_stick = 0;                       // 0 centred, else the direction already counted
        const float x = ps2x::host::devices().padAxis(pad, GAMEPAD_AXIS_LEFT_X), y = ps2x::host::devices().padAxis(pad, GAMEPAD_AXIS_LEFT_Y);
        const int dir = y < -0.5f ? 1 : y > 0.5f ? 2 : x < -0.5f ? 3 : x > 0.5f ? 4 : 0;
        if (dir != s_stick && dir) { p.up |= dir == 1; p.down |= dir == 2; p.left |= dir == 3; p.right |= dir == 4; }
        s_stick = dir;
        break;
    }
    return p;
}

// Issue 027 v4: one frame of input on the in-play screen. back: Esc, Back held, or Back (Triangle / V).
// The game's menu sounds: 0 cursor, 1 value changed, 3 confirm, 4 back.
void inPlayInput(const Presses &p, bool back)
{
    using dw5xl::pcsettings::input;
    MenuState &M = g_menu;
    if (dw5xl::pcsettings::trace() && (p.up || p.down || p.left || p.right || p.cross || back))
        std::fprintf(stderr, "[dw5xl:menu] input%s%s%s%s%s%s on %s (menu row %d, list row %d%s)\n", p.up ? " up" : "",
                     p.down ? " down" : "", p.left ? " left" : "", p.right ? " right" : "", p.cross ? " cross" : "",
                     back ? " back" : "", kScreenNames[int(M.screen)], M.menuRow, M.listRow, M.loading ? ", loading" : "");
    if (M.loading) return;                            // the menu closes once the load is done
    if (M.screen == Screen::Menu && M.asking) {       // issue 058: YES / NO, as the game's own questions
        // NO and Back carry on with the game (spec v2, criterion 6)
        if (back) { playMenuSound(4); std::fprintf(stderr, "[dw5xl:menu] MAIN MENU: back\n"); closeInPlay(); }
        else if (p.left || p.right) { M.askYes = !M.askYes; playMenuSound(0); }
        else if (p.cross && !M.askYes) { playMenuSound(4); std::fprintf(stderr, "[dw5xl:menu] MAIN MENU: NO\n"); closeInPlay(); }
        else if (p.cross) {
            playMenuSound(3);
            std::fprintf(stderr, "[dw5xl:menu] MAIN MENU: YES\n");
            dw5xl::mainmenu::requestReturn(*g_runtime);
            closeInPlay();
        }
        return;
    }
    if (M.screen == Screen::Menu) {
        if (back) { playMenuSound(4); closeInPlay(); }
        else if (p.up || p.down) { M.menuRow = (M.menuRow + (p.down ? 1 : kMenuRows - 1)) % kMenuRows; playMenuSound(0); }
        else if (p.cross && M.menuRow == kMainMenuRow) {
            if (!dw5xl::mainmenu::gameListens()) { playMenuSound(4); std::fprintf(stderr, "[dw5xl:menu] MAIN MENU: refused, the game does not ask here\n"); }
            else { playMenuSound(3); M.asking = true; M.askYes = false; std::fprintf(stderr, "[dw5xl:menu] MAIN MENU: question\n"); }
        }
        else if (p.cross) {
            playMenuSound(3);
            if (M.menuRow == 0) { std::fprintf(stderr, "[dw5xl:menu] RESUME\n"); closeInPlay(); }
            else showScreen(M.menuRow == 1 ? Screen::SaveList : M.menuRow == 2 ? Screen::LoadList : Screen::Settings);
        }
        return;
    }
    if (M.screen == Screen::Settings) {
        const dw5xl::pcsettings::Snapshot page = dw5xl::pcsettings::snapshot();
        if (back) {
            playMenuSound(4);
            if (page.page != dw5xl::pcsettings::PageMenu) input(Input::Leave); else showScreen(Screen::Menu);
        }
        else if (p.up) { if (input(Input::Up)) playMenuSound(0); }
        else if (p.down) { if (input(Input::Down)) playMenuSound(0); }
        else if (p.left) { if (input(Input::Left)) playMenuSound(1); }
        else if (p.right) { if (input(Input::Right)) playMenuSound(1); }
        else if (p.cross && page.page == dw5xl::pcsettings::PageMenu) { input(Input::Enter); playMenuSound(3); }
        else if (p.cross && dw5xl::pcsettings::kPages[page.page - 1][page.row] == dw5xl::pcsettings::RowDefault) { input(Input::Default); playMenuSound(3); }
        return;
    }
    const bool save = M.screen == Screen::SaveList;
    const int rows = save ? kSlots : kSlots + 1;
    if (M.confirm && !p.cross && (back || p.up || p.down || p.left || p.right)) {
        M.confirm = false; playMenuSound(4);
        std::fprintf(stderr, "[dw5xl:menu] replace cancelled\n");
        return;
    }
    if (back) { playMenuSound(4); showScreen(Screen::Menu); return; }
    if (p.up || p.down) { M.listRow = (M.listRow + (p.down ? 1 : rows - 1)) % rows; playMenuSound(0); return; }
    if (!p.cross || !M.saving.empty()) return;
    const int row = M.listRow;
    const std::string path = slotPath(row).string();
    M.messagesBefore = g_runtime->stateMessageCount();
    if (save) {
        if (M.slots[size_t(row)].used && !M.confirm) {
            M.confirm = true; playMenuSound(1);
            std::fprintf(stderr, "[dw5xl:menu] %s is used: Cross again to replace it\n", slotName(row).c_str());
            return;
        }
        M.confirm = false;
        std::error_code ec;
        M.savingBefore = std::filesystem::last_write_time(path, ec);
        M.saving = path;
        g_runtime->requestStateWithPicture(true, path);
        playMenuSound(3);
    } else if (M.slots[size_t(row)].used) {
        M.loading = true; M.loadsBefore = g_runtime->stateLoadCount();
        if (row == kUndoRow) g_runtime->eeScheduler().requestState(EeScheduler::StateRequestKind::Load, path);
        else g_runtime->requestStateWithPicture(false, path, slotPath(kUndoRow).string());
        playMenuSound(3);
    }
}
}

namespace dw5xl::pcsettings {
void sizeWindowForAspect();

namespace { std::atomic<bool> g_discsStep{false}; }   // DW5XL-DEBUG issue 049: the script's step `discs`
bool takeDiscsStep() { return g_discsStep.exchange(false, std::memory_order_acq_rel); }

bool frame(bool allowOpen)
{
    if (!g_runtime) return false;
    dw5xl::framerate::noteScreen();                   // issue 049 v3.18: the screen's rate, for the game's thread too
    sizeWindowForAspect();
    const std::string script = scriptAction();
    std::string shot;
    if (script.rfind("shot=", 0) == 0) shot = script.substr(5);
    if (script == "discs") g_discsStep.store(true, std::memory_order_release);
    const bool esc = (ps2x::host::devices().keyPressed(KEY_ESCAPE) && !ps2_host_input::scripted()) || script == "esc";
    const bool held = g_backHeld.exchange(false, std::memory_order_acq_rel) || script == "hold";
    const Mode mode = snapshot().mode;
    Presses p;
    if (mode == Mode::InPlay) {
        p = readPresses();
        p.up |= script == "up"; p.down |= script == "down"; p.left |= script == "left"; p.right |= script == "right";
        p.cross |= script == "cross"; p.back |= script == "back";
    } else if (mode == Mode::Options) {               // the game's routine does not use Cross; its Back leaves the screen
        p.cross = ps2x::host::devices().keyPressed(KEY_X) || ps2x::host::devices().keyPressed(KEY_SPACE) || ps2x::host::devices().padButtonPressed(0, GAMEPAD_BUTTON_RIGHT_FACE_DOWN) || script == "cross";
        p.back = readPresses().back || script == "back";
    }
    if (mode == Mode::Closed && (esc || held) && allowOpen) openInPlay(held && !esc);
    else if (mode == Mode::Options && snapshot().page != PageMenu) {
        // On a page, Back returns to the PC SETTINGS menu: the game must not see it, or it leaves the screen.
        ps2_host_input::hideGameButtonsUntilRelease(kPadTriangle);
        if (esc || p.back) { input(Input::Leave); playMenuSound(4); }
    }
    else if (mode == Mode::Options && p.cross) { input(Input::Enter); playMenuSound(3); p.cross = false; }
    else if (mode == Mode::Options && esc) ps2_host_input::tapGameButtons(kPadTriangle);   // the game's Back
    else if (mode == Mode::InPlay) { inPlayProgress(); inPlayInput(p, esc || held || p.back); }
    // Cross on DEFAULT in the Options menu taps Start, the routine's own reset, so the game sounds it too.
    const Snapshot s = snapshot();
    if (s.mode == Mode::Options && s.page != PageMenu && kPages[s.page - 1][s.row] == RowDefault && p.cross)
        ps2_host_input::tapGameButtons(kPadStart);
    if (!shot.empty()) g_runtime->requestWindowShot(shot);
    return snapshot().mode != Mode::Closed;
}
}

// --- the rows, drawn over the game by the overlay (window thread) -----------------------------------------------
namespace {
using namespace dw5xl::menu;
using MImage = dw5xl::menu::Image;
using dw5xl::pcsettings::kRows;

// The menu font's words in the word strip (sub-file 12): row -> text, for finding letters.
const std::array<std::pair<int, const char *>, 30> kWords{{{0, "SETTINGS"}, {1, "CONTROLS"}, {2, "SOUND"}, {3, "SCREEN ADJUST"},
    {4, "SAVE/LOAD"}, {5, "MOVIES"}, {6, "OPENING"}, {8, "EVENTS"}, {9, "DEFAULT"}, {10, "1P CONTROLS"}, {11, "2P CONTROLS"},
    {12, "VIBRATION"}, {13, "BOW CONTROL"}, {14, "SETUP"}, {15, "SYSTEM"}, {16, "BGM VOLUME"}, {17, "SE VOLUME"},
    {18, "SOUND TEST"}, {19, "SAVE"}, {20, "LOAD"}, {22, "ENDING - WEI"}, {23, "ENDING - WU"}, {24, "ENDING - SHU"},
    {25, "ENDING - OTHER"}, {26, "OTHER"}, {27, "OPENING EDIT"}, {28, "VARIATIONS"}, {29, "REPEAT"}, {30, "PLAY"}, {31, "MAP EVENT"}}};
constexpr int kLabelCount = 9;                        // the rows before DEFAULT (dw5xl::pcsettings::Row)
const char *kLabels[kLabelCount] = {"VSYNC", "RENDER SCALE", "ANTI-ALIASING", "DISPLAY", "SHOW FPS", "ASPECT RATIO", "FIELD OF VIEW", "SHARPEN", "FRAME RATE"};
const char *kPageLabels[2] = {"GRAPHICS", "DISPLAY"};
const char *kPageHelp[2] = {"How the picture is drawn.", "How the picture is shown on your screen."};
const char *kHelp[kRows] = {"Waits for each display refresh: no tearing.", "How much detail the game draws.",
                            "Smooths the edges of the picture.", "Plays in a window or fullscreen.",
                            "Shows the frame rate in the top left corner (also F2).",
                            "The shape of the whole game. Choose your screen's shape; in battle you see more.", "How far you see in battle.", "Crisper edges, above 1X. Adds some grain.",
                            "Pictures a second in battles; menus and movies stay at 50.",   // issue 049 v3.18
                            "Restores this page's settings."};
constexpr uint32_t kScales[3] = {1, 2, 4};            // (anti-aliasing's values: runtime/gs/gs_aa_choice.h, issue 068)

struct Tex { uint64_t id = 0; int w = 0, h = 0; };    // id: the window's picture (ps2x::host::Window::makeTexture);
                                                      // w, h: the picture's size in its source texels
struct Assets {
    bool tried = false, ok = false;
    Tex label[kLabelCount], pageLabel[2], pageHelp[2], labelDefault, onOff[2][2];   // onOff[ON/OFF][white/yellow]
    float yellow[3] = {1.0f, 1.0f, 1.0f};             // white letters times this: the game's current-value yellow
    std::map<std::string, Tex> frameRate;             // issue 049 v3.18: FRAME RATE values in the number font, yellow
                                                      // (made when first shown: a screen's row is known only then)
    Tex aspect[dw5xl::widescreen::kAspects][2], fov[dw5xl::pcsettings::kFovValues];   // aspect: white / yellow
    Tex word[2][2];                                   // WINDOW / FULLSCREEN, white / yellow
    Tex number[2][5][2];                              // [resolution / anti-aliasing][value][white / yellow]
    Tex glow, help[kRows];
    uint8_t line[4] = {};                             // separator colour (already tinted as the game draws it)
    Tex title, icon[3], barText[3];                   // in play: the screen title and the bar (Select, Change, Back)
    Tex sky, ground, emblem;                          // in play outside battle: the Options menu's background
    Tex titleMenu, titleSave, titleLoad, menuLabel[kMenuRows], quick, slot, empty, undo;   // issue 027 v4
    Tex yesNo[2][2];                                  // issue 058: YES / NO, plain / the game's current-value yellow
    MImage digits;                                    // the number font (boot pictures), for text made later
    std::vector<uint8_t> exe;                         // the executable: its small font, for text made later
} g_assets;

Tex upload(const MImage &img)
{
    Tex t; t.w = img.w; t.h = img.h;
    // Smooth, and clamped: filtering at an edge must not reach the opposite edge (027 v4: a dark line at the ground
    // picture's top in big windows). Made by the window that shows the game (issue 049).
    t.id = ps2x::host::window().makeTexture(img.rgba.data(), img.w, img.h);
    return t;
}
MImage tinted(MImage img, const float k[3]) { for (size_t i = 0; i < img.rgba.size(); i += 4) for (int c = 0; c < 3; ++c) img.rgba[i + c] = uint8_t(std::min(255.0f, img.rgba[i + c] * k[c])); return img; }
// Text in the number font: 16x16 cells, 8 per row from ' ' (digits, A-Z, ':' and more).
MImage numberImage(const MImage &digits, const std::string &text)
{
    MImage out(int(text.size()) * 16, 16);
    for (size_t i = 0; i < text.size(); ++i) {
        const int c = text[i] - 32; const MImage cell = crop(digits, (c % 8) * 16, (c / 8) * 16, 16, 16);
        for (int y = 0; y < 16; ++y) std::memcpy(out.at(int(i) * 16, y), cell.at(0, y), 16 * 4);
    }
    return out;
}

// Text in the executable's small font (the help lines; glyphs from '!' at 0x216230, palette 0x215F90).
MImage smallImage(const std::vector<uint8_t> &exe, const std::string &text)
{
    std::vector<MImage> glyphs; std::vector<int> pens; int pen = 0;
    for (const char ch : text) {
        if (ch == ' ' || ch < 33 || ch > 126) { pen += 7; continue; }        // 5 game pixels at 0.75 per texel
        const MImage g = decodeGlyph(exe.data() + 0x216230 + size_t(ch - 33) * 160, exe.data() + 0x215F90);
        int x0 = 16, x1 = -1;
        for (int y = 0; y < 20; ++y) for (int x = 0; x < 16; ++x) if (g.at(x, y)[3] > 40) { x0 = std::min(x0, x); x1 = std::max(x1, x); }
        if (x1 < x0) { pen += 7; continue; }
        glyphs.push_back(crop(g, x0, 0, x1 - x0 + 1, 20)); pens.push_back(pen); pen += x1 - x0 + 1 + 2;
    }
    MImage line(std::max(pen, 1), 20);
    for (size_t i = 0; i < glyphs.size(); ++i)
        for (int y = 0; y < 20; ++y) for (int x = 0; x < glyphs[i].w; ++x) {
            const uint8_t *src = glyphs[i].at(x, y); uint8_t *dst = line.at(pens[i] + x, y);
            if (src[3] > dst[3]) std::memcpy(dst, src, 4);
        }
    return line;
}

void buildAssets()
{
    Assets &A = g_assets; A.tried = true;
    auto fail = [](const char *what) { std::fprintf(stderr, "[dw5xl:pc-settings] screen pictures not built: %s\n", what); };
    // the Options menu file (LINKDATA entry 41, LZP2) and the boot pictures (entry 0, not packed), from the disc
    const auto dir = PS2Runtime::getIoPaths().elfDirectory;
    std::vector<LinkEntry> idx;
    std::vector<uint8_t> menuFile = readMenuFile(&idx);
    if (menuFile.empty()) return;
    uint8_t *ram = menuFile.data();                   // the helpers address the file like the game's RAM copy
    const uint32_t container = 0u;
    uint32_t a12, n12, a13, n13; std::vector<Tim2Picture> s12, s13;
    if (!subFile(ram, container, 12, a12, n12) || !subFile(ram, container, 13, a13, n13)) return;
    const Tim2Picture *t12 = tim(ram, a12, n12, s12), *t13 = tim(ram, a13, n13, s13);
    if (!t12 || !t13 || t13->colors < 32) return;
    // letters of every word of the strip (shape-split), and the label words built from them
    const MImage strip = decodeTim2(ptr(ram, a12), n12, *t12, 0);
    std::vector<std::pair<char, Letter>> letters;
    for (const auto &[row, text] : kWords) {
        size_t count = 0; for (const char *p = text; *p; ++p) count += *p != ' ';
        const auto split = splitLetters(crop(strip, 0, row * 24, 208, 24), count);
        size_t k = 0;
        for (const char *p = text; *p && k < split.size(); ++p) if (*p != ' ') letters.push_back({*p, split[k++]});
    }
    // Issue 027 v4: Q from the SOUND TEST track names (sub-file 28, row 2: THE CONQUEROR), its shades mapped onto the
    // label strip's (shadow entries by alpha, the others by brightness); K drawn (drawnK).
    const uint8_t *labelPalette = ptr(ram, a12) + t12->clut;
    uint32_t a28, n28; std::vector<Tim2Picture> s28;
    if (!subFile(ram, container, 28, a28, n28)) return fail("no track names (sub-file 28)");
    const Tim2Picture *t28 = tim(ram, a28, n28, s28);
    if (!t28 || t28->imageType != 4 || t28->w < 208 || t28->h < 72 || t28->clutSize < 64) return fail("track names picture");
    const uint8_t *trackPalette = ptr(ram, a28) + t28->clut;
    auto lum = [](const uint8_t *c) { return (c[0] + c[1] + c[2]) / 3; };
    uint8_t remap[16] = {};
    for (int i = 1; i < 16; ++i) {
        const uint8_t *c = trackPalette + i * 4;
        const bool shadow = c[3] < 120;
        int best = shadow ? 1 : 6;
        for (int j = best; j < (shadow ? 6 : 16); ++j) {
            const uint8_t *l = labelPalette + j * 4, *b = labelPalette + best * 4;
            if (shadow ? std::abs(l[3] - c[3]) < std::abs(b[3] - c[3]) : std::abs(lum(l) - lum(c)) < std::abs(lum(b) - lum(c))) best = j;
        }
        remap[i] = uint8_t(best);
    }
    const std::vector<uint8_t> trackIdx = tim2Indices(ptr(ram, a28), n28, *t28);
    if (trackIdx.size() < size_t(t28->w) * 72) return fail("track names pixels");
    MImage conqueror(t28->w, 24);
    for (int y = 0; y < 24; ++y)
        for (int x = 0; x < t28->w; ++x) {
            const uint8_t *c = labelPalette + size_t(remap[trackIdx[size_t(y + 48) * t28->w + x] & 15]) * 4;
            uint8_t *o = conqueror.at(x, y);
            o[0] = c[0]; o[1] = c[1]; o[2] = c[2]; o[3] = uint8_t(std::min(255, c[3] * 2));
        }
    const auto conquerorLetters = splitLetters(conqueror, 12);      // T H E C O N Q U E R O R
    if (conquerorLetters.size() != 12) return fail("the letters of THE CONQUEROR");
    letters.push_back({'Q', conquerorLetters[6]});
    letters.push_back({'K', drawnK(labelPalette)});
    auto word = [&](const char *text) {
        std::vector<const Letter *> ls;
        for (const char *p = text; *p; ++p) {
            if (*p == ' ') { ls.push_back(nullptr); continue; }
            const Letter *found = nullptr;
            for (const auto &[c, l] : letters) if (c == *p) { found = &l; break; }
            if (!found) return MImage{};
            ls.push_back(found);
        }
        return buildWord(ls, 9, 2, 4);
    };
    for (int i = 0; i < kLabelCount; ++i) { const MImage w = word(kLabels[i]); if (!w.w) return fail(kLabels[i]); A.label[i] = upload(w); }
    for (int i = 0; i < 2; ++i) { const MImage w = word(kPageLabels[i]); if (!w.w) return fail(kPageLabels[i]); A.pageLabel[i] = upload(w); }
    // Issue 027 v4: the MENU's rows and the state lists' words
    for (int i = 0; i < kMenuRows; ++i) { const MImage w = word(kMenuLabels[i]); if (!w.w) return fail(kMenuLabels[i]); A.menuLabel[i] = upload(w); }
    const char *listWords[4] = {"QUICK", "SLOT", "EMPTY", "UNDO LAST LOAD"};
    Tex *listTex[4] = {&A.quick, &A.slot, &A.empty, &A.undo};
    for (int i = 0; i < 4; ++i) { const MImage w = word(listWords[i]); if (!w.w) return fail(listWords[i]); *listTex[i] = upload(w); }
    // ON / OFF in the value strip's two palettes; which palette is yellow decides "current"
    const MImage v0 = decodeTim2(ptr(ram, a13), n13, *t13, 0), v1 = decodeTim2(ptr(ram, a13), n13, *t13, 1);
    auto yellowness = [](const MImage &img) { long s = 0; for (size_t i = 0; i < img.rgba.size(); i += 4) if (img.rgba[i + 3] > 200) s += img.rgba[i] - img.rgba[i + 2]; return s; };
    const bool zeroIsYellow = yellowness(v0) > yellowness(v1);
    const MImage &white = zeroIsYellow ? v1 : v0, &yellow = zeroIsYellow ? v0 : v1;
    auto inked = [](const MImage &cell) {          // the word's ink columns, with the outline
        int x0 = cell.w, x1 = -1;
        for (int y = 0; y < cell.h; ++y) for (int x = 0; x < cell.w; ++x) if (cell.at(x, y)[3] > 10) { x0 = std::min(x0, x); x1 = std::max(x1, x); }
        return x1 < x0 ? cell : crop(cell, x0, 0, x1 - x0 + 1, cell.h);
    };
    A.labelDefault = upload(inked(crop(strip, 0, 9 * 24, 208, 24)));   // its ink starts where the other labels' ink starts
    for (int v = 0; v < 2; ++v) {
        A.onOff[v][0] = upload(inked(crop(white, 0, v * 24, 80, 24)));
        A.onOff[v][1] = upload(inked(crop(yellow, 0, v * 24, 80, 24)));
    }
    // yellow as the game shows a current value: white letters times (yellow / white) of the value strip
    double ys[3] = {}, ws[3] = {}; int yn = 0, wn = 0;
    for (size_t i = 0; i < yellow.rgba.size(); i += 4) if (yellow.rgba[i + 3] > 200) { for (int c = 0; c < 3; ++c) ys[c] += yellow.rgba[i + c]; ++yn; }
    for (size_t i = 0; i < white.rgba.size(); i += 4) if (white.rgba[i + 3] > 200) { for (int c = 0; c < 3; ++c) ws[c] += white.rgba[i + c]; ++wn; }
    float k[3]; for (int c = 0; c < 3; ++c) k[c] = float((ys[c] / std::max(yn, 1)) / std::max(1.0, ws[c] / std::max(wn, 1)));
    for (int c = 0; c < 3; ++c) A.yellow[c] = k[c];
    const char *words[2] = {"WINDOW", "FULLSCREEN"};
    for (int i = 0; i < 2; ++i) { const MImage w = word(words[i]); if (!w.w) return; A.word[i][0] = upload(w); A.word[i][1] = upload(tinted(w, k)); }
    const char *answers[2] = {"YES", "NO"};
    for (int i = 0; i < 2; ++i) { const MImage w = word(answers[i]); if (!w.w) return fail(answers[i]); A.yesNo[i][0] = upload(w); A.yesNo[i][1] = upload(tinted(w, k)); }
    // the number font, the separator line, the glow and the bar icons: the boot pictures
    const auto boot = readFile(dir / "LINKDATA.BIN", idx[0].offset(), idx[0].size);
    const auto bootPics = findTim2(boot.data(), boot.size());
    if (bootPics.empty() || bootPics[0].w != 512 || bootPics[0].h != 512) return;
    A.digits = decodeTim2(boot.data(), boot.size(), bootPics[0], 0);
    auto numberText = [&](const std::string &text) { return numberImage(A.digits, text); };
    const char *res[3] = {"1X", "2X", "4X"}, *aa[5] = {"OFF", "2X", "4X", "8X", "16X"};
    for (int v = 0; v < 3; ++v) { const MImage n = numberText(res[v]); A.number[0][v][0] = upload(n); A.number[0][v][1] = upload(tinted(n, k)); }
    for (int v = 1; v < 5; ++v) { const MImage n = numberText(aa[v]); A.number[1][v][0] = upload(n); A.number[1][v][1] = upload(tinted(n, k)); }
    const char *aspects[dw5xl::widescreen::kAspects] = {"4:3", "16:9", "21:9"};
    for (int v = 0; v < dw5xl::widescreen::kAspects; ++v) { const MImage n = numberText(aspects[v]); A.aspect[v][0] = upload(n); A.aspect[v][1] = upload(tinted(n, k)); }
    for (int v = 0; v < dw5xl::pcsettings::kFovValues; ++v) A.fov[v] = upload(tinted(numberText(std::to_string(80 + v * 5) + "%"), k));
    const MImage lines = decodeTim2(boot.data(), boot.size(), bootPics[0], 5);
    std::memcpy(A.line, lines.at(194, 305), 4);
    A.line[0] = uint8_t(A.line[0] * 112 / 128); A.line[1] = uint8_t(A.line[1] * 112 / 128); A.line[2] = uint8_t(A.line[2] * 112 / 128);
    A.line[3] = uint8_t(A.line[3] * 104 / 128);
    A.glow = upload(crop(decodeTim2(boot.data(), boot.size(), bootPics[0], 34), 480, 448, 32, 32));
    const int iconPalette[3] = {44, 43, 40}, iconX[3] = {332, 312, 252};          // Select, Change, Back (20x20)
    for (int i = 0; i < 3; ++i)
        A.icon[i] = upload(crop(decodeTim2(boot.data(), boot.size(), bootPics[0], iconPalette[i]), iconX[i], 336, 20, 20));
    // Issue 027 v4: the MENU, SAVE STATE and LOAD STATE titles (before patchTitle changes the SCREEN ADJUST title)
    const MImage titleMenu = titleWord(ram, container, "MENU"), titleSave = titleWord(ram, container, "SAVE STATE"),
                 titleLoad = titleWord(ram, container, "LOAD STATE");
    if (!titleMenu.w || !titleSave.w || !titleLoad.w) return fail("the MENU / SAVE STATE / LOAD STATE titles");
    A.titleMenu = upload(titleMenu); A.titleSave = upload(titleSave); A.titleLoad = upload(titleLoad);
    // the title: "PC SETTINGS" built as in the Options menu (patchTitle), from this copy of the menu file
    uint32_t a7, n7; std::vector<Tim2Picture> s7;
    if (!patchTitle(ram, container) || !subFile(ram, container, 7, a7, n7)) return;
    const Tim2Picture *t7 = tim(ram, a7, n7, s7);
    if (!t7) return;
    A.title = upload(decodeTim2(ram + a7, n7, *t7));
    // the Options background: the sky (sub-file 0, an ipu2 archive of IDEC pictures: +8 width, +10 height,
    // +0x10 {offset, size} per picture; its first picture), the ground (sub-file 2) and the emblem (boot pictures)
    uint32_t a0, n0, a2, n2; std::vector<Tim2Picture> s2;
    if (!subFile(ram, container, 0, a0, n0) || n0 < 0x18 || !subFile(ram, container, 2, a2, n2)) return;
    const uint8_t *archive = ptr(ram, a0);
    const int skyW = archive[8] | archive[9] << 8, skyH = archive[10] | archive[11] << 8;
    const uint32_t skyAt = le32(archive + 0x10), skySize = le32(archive + 0x14);
    if (skyW <= 0 || skyH <= 0 || skyW % 16 || skyH % 16 || skyW > 1024 || skyH > 1024 || skySize < 2 ||
        uint64_t(skyAt) + skySize > n0) return;
    const uint32_t mbs = uint32_t(skyW / 16) * uint32_t(skyH / 16);
    std::vector<uint8_t> blocks(size_t(mbs) * 1024u);
    ipu::IdecConfig idec; idec.flags = archive[skyAt]; idec.quantiserCode = 1;
    const ipu::IdecResult decoded = ipu::decodeIdec(archive + skyAt, skySize, 8u, idec, mbs, blocks.data());
    if (!decoded.error.empty() || decoded.macroblocks != mbs) return;
    MImage sky(skyW, skyH);                           // macroblocks of 16x16 RGBA in row order
    for (uint32_t i = 0; i < mbs; ++i)
        for (int y = 0; y < 16; ++y)
            std::memcpy(sky.at(int(i % uint32_t(skyW / 16)) * 16, int(i / uint32_t(skyW / 16)) * 16 + y), &blocks[size_t(i) * 1024u + size_t(y) * 64u], 64);
    for (size_t i = 3; i < sky.rgba.size(); i += 4) sky.rgba[i] = 255;
    A.sky = upload(sky);
    const Tim2Picture *t2 = tim(ram, a2, n2, s2);
    if (!t2) return;
    A.ground = upload(decodeTim2(ram + a2, n2, *t2));
    A.emblem = upload(crop(decodeTim2(boot.data(), boot.size(), bootPics[0], 69), 96, 224, 104, 72));
    // the help lines in the small font of the executable (glyphs from '!' at 0x216230, palette 0x215F90)
    A.exe = readFile(PS2Runtime::getIoPaths().elfPath);
    if (A.exe.size() < 0x216230 + 95 * 160) return;
    auto smallText = [&](const char *text) { return smallImage(A.exe, text); };
    for (int r = 0; r < kRows; ++r) A.help[r] = upload(smallText(kHelp[r]));
    for (int i = 0; i < 2; ++i) A.pageHelp[i] = upload(smallText(kPageHelp[i]));
    const char *bar[3] = {"Select", "Change", "Back"};
    for (int i = 0; i < 3; ++i) A.barText[i] = upload(smallText(bar[i]));
    A.ok = true;
    std::fprintf(stderr, "[dw5xl:pc-settings] screen pictures built\n");
}

// game picture coordinates (512 x 448) -> window
struct Map { float x, y, sx, sy; ImVec2 at(float gx, float gy) const { return ImVec2(x + gx * sx, y + gy * sy); } };
void image(ImDrawList *dl, const Map &m, const Tex &t, float gx, float gy, float gw, float gh, ImU32 tint = IM_COL32_WHITE)
{
    if (!t.id) return;
    dl->AddImage(ImTextureID(t.id), m.at(gx, gy), m.at(gx + gw, gy + gh), ImVec2(0, 0), ImVec2(1, 1), tint);
}
void separator(ImDrawList *dl, const Map &m, float gy, float fullEnd, float fadeEnd)
{
    const uint8_t *c = g_assets.line;
    const ImU32 on = IM_COL32(c[0], c[1], c[2], std::min(255, c[3] * 2)), off = IM_COL32(c[0], c[1], c[2], 0);
    dl->AddRectFilled(m.at(0, gy), m.at(fullEnd, gy + 3), on);
    dl->AddRectFilledMultiColor(m.at(fullEnd, gy), m.at(fadeEnd, gy + 3), on, off, off, on);
}

// Issue 027 v4: text made while the screen is open (times, help lines), uploaded once per text.
const Tex &smallTex(const std::string &text)
{
    static std::map<std::string, Tex> cache;
    auto it = cache.find(text);
    if (it == cache.end()) it = cache.emplace(text, upload(smallImage(g_assets.exe, text))).first;
    return it->second;
}
const Tex &numberTex(const std::string &text)
{
    static std::map<std::string, Tex> cache;
    auto it = cache.find(text);
    if (it == cache.end()) it = cache.emplace(text, upload(numberImage(g_assets.digits, text))).first;
    return it->second;
}
// The help text above the button bar, wrapped at word boundaries to the picture's width (464 game pixels; the small
// font is drawn at 0.75 per texel); a save or load message replaces it while it shows.
void helpLines(ImDrawList *dl, const Map &m, std::string text)
{
    if (std::string message = g_runtime->stateMessage(); !message.empty()) text = std::move(message);
    static std::map<std::string, std::vector<std::string>> wrapped;
    auto it = wrapped.find(text);
    if (it == wrapped.end()) {
        std::vector<std::string> lines;
        std::string line;
        size_t at = 0;
        while (at < text.size()) {
            const size_t space = std::min(text.find(' ', at), text.size());
            const std::string word = text.substr(at, space - at);
            const std::string longer = line.empty() ? word : line + " " + word;
            if (!line.empty() && float(smallImage(g_assets.exe, longer).w) * 0.75f > 464.0f) { lines.push_back(line); line = word; }
            else line = longer;
            at = space + 1;
        }
        if (!line.empty()) lines.push_back(line);
        it = wrapped.emplace(text, std::move(lines)).first;
    }
    const auto &lines = it->second;
    const float top = lines.size() <= 2 ? 372.0f - 10.0f * float(lines.size() - 1) : 405.0f - 20.0f * float(lines.size());
    for (size_t i = 0; i < lines.size(); ++i) {
        const Tex &t = smallTex(lines[i]);
        image(dl, m, t, 24, top + 20.0f * float(i), float(t.w) * 0.75f, 20);
    }
}
const ImU32 kDim = IM_COL32(160, 160, 160, 255);
// The selected row's glow: as PC SETTINGS draws it, but at least as wide as the row's label (owner 2026-11-01: on
// UNDO LAST LOAD it covered only part of the row).
void rowGlow(ImDrawList *dl, const Map &m, float y, const Tex &label)
{
    image(dl, m, g_assets.glow, 0, y - 2, std::max(144.0f, 24 - 4 + float(label.w) + 24), 32, IM_COL32(255, 208, 96, 128));
}

const ImU32 kOff = IM_COL32(85, 85, 85, 255);         // a row that can't be used here

// Issue 058: the MAIN MENU question in the look of the game's own (INTERIM SAVE's "Proceed?"): a light box with a
// dark frame, dark text, YES and NO with the chosen one in the current-value yellow on the row glow; NO preselected.
void drawQuestion(ImDrawList *dl, const Map &m)
{
    const Assets &A = g_assets; const MenuState &M = g_menu;
    dl->AddRectFilled(m.at(72, 140), m.at(440, 262), IM_COL32(204, 196, 178, 250));
    dl->AddRect(m.at(72, 140), m.at(440, 262), IM_COL32(96, 88, 74, 255), 0.0f, 0, 2.0f * m.sx);
    dl->AddRect(m.at(76, 144), m.at(436, 258), IM_COL32(150, 140, 122, 255), 0.0f, 0, 1.0f * m.sx);
    for (int i = 0; i < 2; ++i) {
        const Tex &t = smallTex(kMainMenuQuestion[i]);
        image(dl, m, t, 104, 160.0f + 20.0f * float(i), float(t.w) * 0.75f, 20, IM_COL32(48, 44, 38, 255));
    }
    const float x[2] = {180, 290}, y = 218;
    for (int i = 0; i < 2; ++i) {
        const bool chosen = (i == 0) == M.askYes;
        const Tex &w = A.yesNo[i][chosen ? 1 : 0];
        if (chosen) image(dl, m, A.glow, x[i] - 16, y - 2, float(w.w) + 32, 32, IM_COL32(255, 208, 96, 128));
        image(dl, m, w, x[i], y, float(w.w), 28, chosen ? IM_COL32_WHITE : IM_COL32(70, 64, 56, 255));
    }
    helpLines(dl, m, "YES: to the main menu. NO or Back: carry on.");
}

// The MENU: RESUME, SAVE STATE, LOAD STATE, PC SETTINGS, MAIN MENU, in the rows of the PC SETTINGS screen.
void drawMenu(ImDrawList *dl, const Map &m)
{
    const Assets &A = g_assets; const MenuState &M = g_menu;
    const bool listens = dw5xl::mainmenu::gameListens();   // issue 058: MAIN MENU is dimmed where the game does not ask
    rowGlow(dl, m, 100.0f + 34.0f * M.menuRow, A.menuLabel[M.menuRow]);
    for (int r = 0; r < kMenuRows; ++r) {
        const float y = 100.0f + 34.0f * r;
        const ImU32 tint = r == kMainMenuRow && !listens ? kOff : r == M.menuRow ? IM_COL32_WHITE : kDim;
        image(dl, m, A.menuLabel[r], 24 - 4, y, float(A.menuLabel[r].w), 28, tint);
        separator(dl, m, y + 27, 448, 496);
    }
    if (M.asking) { drawQuestion(dl, m); return; }
    helpLines(dl, m, M.menuRow == kMainMenuRow && !listens ? kMainMenuRefused : kMenuHelp[M.menuRow]);
}

// SAVE STATE / LOAD STATE: QUICK, SLOT 1-5 (and UNDO LAST LOAD) with the time each was made; the selected slot's
// picture, date and time on the right; a mark on states made before the memory card's newest save.
void drawList(ImDrawList *dl, const Map &m)
{
    const Assets &A = g_assets; const MenuState &M = g_menu;
    const bool load = M.screen == Screen::LoadList;
    auto rowY = [](int r) { return r == kUndoRow ? 312.0f : 100.0f + 34.0f * float(r); };
    rowGlow(dl, m, rowY(M.listRow), M.listRow == 0 ? A.quick : M.listRow == kUndoRow ? A.undo : A.slot);
    for (int r = 0; r < (load ? kSlots + 1 : kSlots); ++r) {
        const float y = rowY(r);
        const SlotInfo &slot = M.slots[size_t(r)];
        const ImU32 tint = r == M.listRow ? IM_COL32_WHITE : kDim;
        const Tex &label = r == 0 ? A.quick : r == kUndoRow ? A.undo : A.slot;
        image(dl, m, label, 24 - 4, y, float(label.w), 28, tint);
        if (r > 0 && r < kUndoRow) {                  // the slot's number in the number font, as the values
            const Tex &n = numberTex(std::to_string(r));
            image(dl, m, n, 24 - 4 + float(label.w) + 2, y + 4, 12.0f * float(n.w) / 16.0f, 20, tint);
        }
        const float valueX = r == kUndoRow ? 24 + float(label.w) + 4 : 150;
        if (slot.used) {
            const Tex &t = numberTex(timeText(slot.time, "%H:%M"));
            const float w = 10.0f * float(t.w) / 16.0f;
            image(dl, m, t, valueX, y + 4, w, 20, tint);
            if (load && slot.olderThanCard) {
                const Tex &mark = numberTex("!");
                image(dl, m, mark, valueX + w + 2, y + 4, 10.0f * float(mark.w) / 16.0f, 20, IM_COL32(255, 200, 80, 255));
            }
        } else {
            image(dl, m, A.empty, valueX - 4, y, float(A.empty.w), 28, IM_COL32(110, 110, 110, 255));
        }
        separator(dl, m, y + 27, 270, 290);
    }
    const SlotInfo &sel = M.slots[size_t(M.listRow)];
    dl->AddRectFilled(m.at(300, 96), m.at(500, 271), IM_COL32(0, 0, 0, 170));
    if (sel.used && sel.picture)
        dl->AddImage(ImTextureID(sel.picture), m.at(302, 98), m.at(498, 269));
    else if (sel.used) {                              // a state from before pictures were saved with states
        const Tex &none = smallTex("No picture");
        image(dl, m, none, 400 - float(none.w) * 0.375f, 174, float(none.w) * 0.75f, 20, kDim);
    }
    if (sel.used) {
        const Tex &d = smallTex(timeText(sel.time, "%d %b %Y, %H:%M:%S"));
        image(dl, m, d, 302, 276, float(d.w) * 0.75f, 20);
    }
    if (M.confirm)
        helpLines(dl, m, slotName(M.listRow) + " holds a state from " + timeText(sel.time, "%H:%M") + ". Cross again to replace it.");
    else if (!load)
        helpLines(dl, m, "Saves the game as it is now. It stays paused.");
    else if (!sel.used)
        helpLines(dl, m, "This slot is empty.");
    else if (sel.olderThanCard)
        helpLines(dl, m, "Made before your card save (" + timeText(M.cardTime, "%H:%M") +
                             "): loads the older save. Saving in the game would replace the newer one.");
    else
        helpLines(dl, m, M.listRow == kUndoRow ? "Goes back to where you were before the last load."
                                               : "Loads this state: the game goes on from there.");
}

void applyChanges(const dw5xl::pcsettings::Snapshot &s)
{
    using namespace dw5xl::pcsettings;
    GS &gs = g_runtime->gs();
    if (gs.getResolutionScale() != kScales[s.values.resolution]) ps2x::settings::setResolutionScale(gs, kScales[s.values.resolution]);
    // Issue 068: the row shows what is drawn, which changes with the render scale, so the row differing from the
    // renderer is no sign of a choice. A new choice is made only where the player changed the row (a step, or
    // DEFAULT); otherwise the choice stays as it is, in the renderer and in the settings file, and is drawn again
    // when the render scale allows it.
    if (s.touched & (1u << RowAntiAliasing)) ps2x::settings::setAntiAliasing(gs, ps2x::gs::aa::samplesOf(s.values.antiAliasing));
    const bool vsync = s.values.vsync == 0;
    ps2x::host::Window &window = ps2x::host::window();
    if (vsync != window.vsync()) window.setVsync(vsync);
    ps2x::settings::saveText("vsync", vsync ? "on" : "off");
    const bool full = s.values.display == 1, isFull = window.fullscreen();
    if (full != isFull && !window.hidden()) window.setFullscreen(full);
    ps2x::settings::saveText("display", full ? "fullscreen" : "window");
    g_runtime->setShowFps(s.values.showFps == 0);
    ps2x::settings::saveText("show_fps", s.values.showFps == 0 ? "on" : "off");
    g_runtime->setPresentSharpen(s.values.sharpen == 0);
    ps2x::settings::saveText("sharpen", s.values.sharpen == 0 ? "on" : "off");
    if (dw5xl::widescreen::aspect() != s.values.aspect) dw5xl::widescreen::setAspect(dw5xl::widescreen::Aspect(s.values.aspect));
    if (dw5xl::widescreen::fov() != 80 + s.values.fov * 5) dw5xl::widescreen::setFov(80 + s.values.fov * 5);
    // Issue 049 v3.18: what is saved changes only when the player chose a value of FRAME RATE (a step, or DEFAULT);
    // the value is the screen's, and what follows the screen is saved (dw5xl_frame_rate.h).
    if (s.touched & (1u << RowFrameRate)) {
        const std::vector<dw5xl::framerate::Value> row = dw5xl::framerate::row(dw5xl::framerate::screenHz());
        const int i = std::max(0, std::min(s.values.frameRate, int(row.size()) - 1));
        dw5xl::framerate::choose(dw5xl::framerate::choiceOf(row[size_t(i)]));
    }
    clearChanged();
}
}

namespace dw5xl::pcsettings {
// Issue 047: a window keeps the chosen shape, so the picture fills it. Fullscreen and a maximized window show it as
// large as they allow: the window manager decides their size, so it is not asked. Leaving them fits the window again,
// at the height it last had as a normal window. A new shape on a normal window does not move it: a resize alone leaves
// the place to the window manager, so the place is asked for as well.
void sizeWindowForAspect()
{
    static int sizedFor = -1, windowedHeight = 448;   // the height the window opens at
    ps2x::host::Window &window = ps2x::host::window();
    const bool full = window.fullscreen(), maximized = window.maximized();
    const int key = full ? -2 : maximized ? -3 : int(dw5xl::widescreen::aspect());
    if (key == sizedFor) { if (key >= 0) { int w = 0; window.renderSize(w, windowedHeight); } return; }
    const bool wasNormal = sizedFor >= 0;
    sizedFor = key;
    if (full || maximized || window.hidden()) return;
    const float shape = dw5xl::widescreen::shape();
    const int most = window.displayWidth();
    int height = windowedHeight, width = int(float(height) * shape + 0.5f);
    if (most > 0 && width > most) { width = most; height = int(float(width) / shape + 0.5f); }
    int placeX = 0, placeY = 0;
    window.position(placeX, placeY);
    window.setScreenSize(width, height);
    if (wasNormal) window.setPosition(placeX, placeY);
}

void drawOverlay()
{
    Snapshot s = snapshot();
    if (s.mode == Mode::Closed || !g_runtime) return;
    if (s.needsInit) {
        Values v;
        const uint32_t scale = g_runtime->gs().getResolutionScale(), samples = g_runtime->gs().getAASamples();
        v.vsync = ps2x::host::window().vsync() ? 0 : 1;
        v.resolution = scale >= 4 ? 2 : scale >= 2 ? 1 : 0;
        v.antiAliasing = ps2x::gs::aa::index(samples);   // the value that is drawn (issue 068)
        v.display = ps2x::host::window().fullscreen() ? 1 : 0;
        v.showFps = g_runtime->showFps() ? 0 : 1;
        v.aspect = dw5xl::widescreen::aspect();
        v.fov = (dw5xl::widescreen::fov() - 80) / 5;
        v.sharpen = g_runtime->presentSharpen() ? 0 : 1;
        v.frameRate = dw5xl::framerate::inUse(dw5xl::framerate::current(), dw5xl::framerate::row(dw5xl::framerate::screenHz()));
        setValues(v);
        s = snapshot();
    }
    if (s.changed) applyChanges(s);
    {
        // Issue 068: the ANTI-ALIASING row offers only the values that have an effect at the render scale as it is
        // now, and shows the one that is drawn (runtime/gs/gs_aa_choice.h).
        GS &gs = g_runtime->gs();
        syncAntiAliasingRow(ps2x::gs::aa::values(gs.getMaxAASamples()), ps2x::gs::aa::index(gs.getAASamples()));
        // Issue 049 v3.18: the FRAME RATE row of the screen the window is on now (it may have been moved)
        const std::vector<dw5xl::framerate::Value> row = dw5xl::framerate::row(dw5xl::framerate::screenHz());
        syncFrameRateRow(int(row.size()), dw5xl::framerate::inUse(dw5xl::framerate::current(), row));
        s = snapshot();
    }
    if (!g_assets.tried) buildAssets();
    if (!g_assets.ok) return;
    float rx, ry, rw, rh; g_runtime->pictureRect(rx, ry, rw, rh);
    if (rw <= 0 || rh <= 0) return;
    const Map m{rx, ry, rw / 512.0f, rh / 448.0f};
    ImDrawList *dl = ImGui::GetBackgroundDrawList();
    const Assets &A = g_assets;
    if (s.mode == Mode::InPlay) {
        // in battle the paused game darkened, elsewhere the Options background (as the game draws it: sky 512x168,
        // ground from y 140, emblem top left); the title and the button bar as the Options screens show them
        if (g_overBattle) dl->AddRectFilled(m.at(0, 0), m.at(512, 448), IM_COL32(0, 0, 0, 205));
        else {
            dl->AddRectFilled(m.at(0, 0), m.at(512, 448), IM_COL32(0, 0, 0, 255));
            image(dl, m, A.sky, 0, 0, 512, 168);
            image(dl, m, A.ground, 0, 140, 512, 308);
            image(dl, m, A.emblem, 0, 0, 104, 84);
        }
        const Screen screen = g_menu.screen;           // issue 027 v4: the MENU and the state lists
        const Tex &title = screen == Screen::Menu ? A.titleMenu : screen == Screen::SaveList ? A.titleSave
                         : screen == Screen::LoadList ? A.titleLoad : A.title;
        image(dl, m, title, 16, 20, float(title.w), 46);
        separator(dl, m, 57, 512, 512);
        // the bar: a dark band between two light lines, fading in from the left (measured on the SETTINGS screen)
        auto band = [&](float y0, float y1, ImU32 on) {
            const ImU32 off = on & ~IM_COL32_A_MASK;
            dl->AddRectFilledMultiColor(m.at(140, y0), m.at(280, y1), off, on, on, off);
            dl->AddRectFilled(m.at(280, y0), m.at(512, y1), on);
        };
        band(407, 409, IM_COL32(124, 115, 99, 255));
        band(409, 432, IM_COL32(35, 33, 32, 255));
        band(432, 434, IM_COL32(124, 115, 99, 255));
        const float iconX[3] = {299, 367, 442};
        const char *action = screen == Screen::Menu || s.page == PageMenu ? "Open" : screen == Screen::SaveList ? "Save"
                           : screen == Screen::LoadList ? "Load" : nullptr;
        for (int i = 0; i < 3; ++i) {
            const Tex &text = i == 1 && action ? smallTex(action) : A.barText[i];
            image(dl, m, A.icon[i], iconX[i], 410, 12, 20);
            image(dl, m, text, iconX[i] + 13, 410, float(text.w) * 0.75f, 20);
        }
        if (screen == Screen::Menu) { drawMenu(dl, m); return; }
        if (screen != Screen::Settings) { drawList(dl, m); return; }
    }
    const auto help = [&](const Tex &line) {
        if (s.mode == Mode::InPlay && !g_runtime->stateMessage().empty()) helpLines(dl, m, "");
        else image(dl, m, line, 24, 372, float(line.w) * 0.75f, 20);
    };
    if (s.page == PageMenu) {                          // PC SETTINGS: GRAPHICS, DISPLAY
        rowGlow(dl, m, 100.0f + 34.0f * s.row, A.pageLabel[s.row]);
        for (int r = 0; r < kMenuChoices; ++r) {
            const float y = 100.0f + 34.0f * r;
            image(dl, m, A.pageLabel[r], 24 - 4, y, float(A.pageLabel[r].w), 28, r == s.row ? IM_COL32_WHITE : IM_COL32(160, 160, 160, 255));
            separator(dl, m, y + 27, 448, 496);
        }
        help(A.pageHelp[s.row]);
        return;
    }
    const Tex &pageName = A.pageLabel[s.page - 1];     // which page, at the title's right
    image(dl, m, pageName, 490.0f - float(pageName.w), 26, float(pageName.w), 28);
    const auto &rows = kPages[s.page - 1];
    const int pageRowCount = pageRows(s.page);
    const auto screenRow = [pageRowCount](int r) { return r == pageRowCount - 1 ? r + 1 : r; };   // an empty row before DEFAULT
    image(dl, m, A.glow, 0, 100.0f + 34.0f * screenRow(s.row) - 2, 144, 32, IM_COL32(255, 208, 96, 128));
    int labelW = 0; for (const Tex &t : A.label) labelW = std::max(labelW, t.w);
    const float valueX = std::max(184.0f, 24.0f - 4.0f + float(labelW) + 14.0f);
    const int values[kLabelCount] = {s.values.vsync, s.values.resolution, s.values.antiAliasing, s.values.display, s.values.showFps, s.values.aspect, s.values.fov, s.values.sharpen, s.values.frameRate};
    // Issue 049 v3.18: a row that shows one value at a time (FIELD OF VIEW, FRAME RATE) has arrows either side of it,
    // the arrow on a side left out at the first or the last value; the value keeps its place. Drawn here (the game's
    // pictures of these pages have no arrow): the values' white with a dark edge, about the digits' height.
    const auto oneValue = [&](const Tex &t, float x, float y, bool more, bool fewer) {
        constexpr float kArrowW = 8.0f, kArrowH = 14.0f, kGap = 8.0f;
        const float cy = y + 4.0f + 10.0f;                             // the digits' middle (drawn at y + 4, 20 high)
        const auto arrow = [&](float x0, bool right) {
            const float tip = right ? x0 + kArrowW : x0, back = right ? x0 : x0 + kArrowW;
            const float px[3] = {back, back, tip}, py[3] = {cy - kArrowH / 2, cy + kArrowH / 2, cy};
            const float cx = (2.0f * back + tip) / 3.0f;               // the dark edge: the same triangle, grown about its middle
            ImVec2 edge[3], fill[3];
            for (int k = 0; k < 3; ++k) {
                edge[k] = m.at(cx + (px[k] - cx) * 1.3f, cy + (py[k] - cy) * 1.15f);
                fill[k] = m.at(px[k], py[k]);
            }
            dl->AddTriangleFilled(edge[0], edge[1], edge[2], IM_COL32(20, 20, 20, 255));
            dl->AddTriangleFilled(fill[0], fill[1], fill[2], IM_COL32(226, 226, 226, 255));
        };
        const float w = 12.0f * float(t.w) / 16.0f;
        if (fewer) arrow(x, false);
        image(dl, m, t, x + kArrowW + kGap, y + 4, w, 20);
        if (more) arrow(x + kArrowW + kGap + w + kGap, true);
    };
    for (int i = 0; i < pageRowCount; ++i) {
        const Row r = rows[i];
        const float y = 100.0f + 34.0f * screenRow(i);
        const ImU32 labelTint = i == s.row ? IM_COL32_WHITE : IM_COL32(160, 160, 160, 255);
        if (r == RowDefault) { image(dl, m, A.labelDefault, 24, y, float(A.labelDefault.w), 28, labelTint); separator(dl, m, y + 27, 136, 184); continue; }
        image(dl, m, A.label[r], 24 - 4, y, float(A.label[r].w), 28, labelTint);
        separator(dl, m, y + 27, 448, 496);
        float x = valueX;
        if (r == RowFov) {                                             // one value at a time
            oneValue(A.fov[values[r]], x, y, values[r] + 1 < kFovValues, values[r] > 0);
            continue;
        }
        if (r == RowFrameRate) {                                       // issue 049 v3.18: the screen's row, one value at a time
            const std::vector<dw5xl::framerate::Value> row = dw5xl::framerate::row(dw5xl::framerate::screenHz());
            const int at = std::max(0, std::min(values[r], int(row.size()) - 1));
            const std::string text = dw5xl::framerate::label(row[size_t(at)]);
            auto found = g_assets.frameRate.find(text);
            if (found == g_assets.frameRate.end())
                found = g_assets.frameRate.emplace(text, upload(tinted(numberImage(A.digits, text), A.yellow))).first;
            oneValue(found->second, x, y, at + 1 < int(row.size()), at > 0);
            continue;
        }
        const int count = r == RowScale || r == RowAspect ? 3 : r == RowAntiAliasing ? std::max(1, std::min(s.antiAliasingValues, 5)) : 2;
        for (int v = 0; v < count; ++v) {
            const int cur = v == values[r] ? 1 : 0;
            if (r == RowVsync || r == RowShowFps || r == RowSharpen || (r == RowAntiAliasing && v == 0)) {   // ON / OFF pictures (OFF also for anti-aliasing)
                const Tex &t = A.onOff[r == RowAntiAliasing ? 1 : v][cur];
                image(dl, m, t, x, y, float(t.w), 28); x += float(t.w) + 12;
            } else if (r == RowDisplay) {
                const Tex &t = A.word[v][cur];
                image(dl, m, t, x - 4, y, float(t.w), 28); x += float(t.w) - 8 + 12;   // built words carry a 4-texel margin
            } else if (r == RowAspect) {
                const Tex &t = A.aspect[v][cur];
                const float w = 12.0f * float(t.w) / 16.0f;
                image(dl, m, t, x, y + 4, w, 20); x += w + 12;
            } else {
                const Tex &t = A.number[r == RowScale ? 0 : 1][v][cur];
                const float w = 12.0f * float(t.w) / 16.0f;
                image(dl, m, t, x, y + 4, w, 20); x += w + 12;
            }
        }
    }
    // Issue 068: where no anti-aliasing has an effect (the render scale uses every sample the graphics card has)
    // the row shows OFF alone, and its help line says why.
    if (rows[s.row] == RowAntiAliasing && s.antiAliasingValues <= 1) help(smallTex("Not available at this render scale."));
    else help(A.help[rows[s.row]]);
}
}

PS2_REGISTER_GAME_OVERRIDE("DW5XL PC SETTINGS in the Options menu", "SLES_538.60", 0u, 0u, &install)
