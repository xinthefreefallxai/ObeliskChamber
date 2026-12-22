// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: save slots ([fefw] save_slots, default on; the slot in use is [fefw] save_slot).
//
// The game has one save: every path it builds is "000/<file>" (Auto, Global, Chapter_*, Route_*; 33 places in main), under the account
// save data. Here the save folder holds several such folders, "000", "001", ..., and the runtime's save path hook (services.h) hands the
// game the one in use whenever it asks for "000". The game's save and load code is untouched.
//
// The slot is chosen in the game's own entries (main of update 131072, 1.2.0's in ObeliskChamber_build.h; names after the community decompilation's, addresses 131072's):
//   title: Continue      vtable 0x20c2d78, ACall 0x16d4ae0 (asks, then loads "000/Auto")      left / right: the slot in use
//   title: New Game      vtable 0x20c2b08, ACall 0x16d4810                                    starts in the next free folder
//                        The title menu's builder (0x16d2d60) makes New Game selectable only without a save (item+0x51 = !exists,
//                        read through slot 6 alone) and Continue only with one. With slots a new game overwrites nothing, so
//                        New Game's slot 6 answers yes always. The menu's cursor then starts on New Game (the first selectable entry),
//                        so the first time a title menu draws Continue, the cursor is put on Continue ([fefw] title_continue).
//   title: Delete Save   vtable 0x20c41e8, ACall 0x16d6910 (Extra)                            left / right: the slot in use
//   + menu: Save         vtables 0x212ab80, 0x20144e8 (hub), 0x214c8c0; ACall 0x188b880 (the save prompt, 0x16da940(root))
//                        A opens a list (ObeliskChamber_optmenu.cpp's pick list) with a Save tab (New Slot, then the slots: A on a row
//                        brings the game's own save prompt, and the save goes to that row's slot) and a Load tab (the slots: A on
//                        a row brings the game's own Continue prompt for that slot's save, and Yes loads it)
// The title's menus are single-column: left / right reach the current item's slots 39 / 40 (BasicMenuItem: (item, wrap) -> changed), and
// slot 55 redraws its text from slot 2 (GetText). The + menu is a grid (left / right move its cursor), hence the list there.
//
// Each row shows what the save's own header says (below): the chapter and the play time.
// Notes (#277): Y on a row with a save opens the on-screen keyboard (services_api.h swkbdui, the one the game's own keyboard requests use)
// for a name or note of that slot, kept as "note.txt" in the slot's folder (the game ignores it; a save to another slot starts that slot without a note). The
// row's label and help line show it. [fefw] save_notes = false: no notes.
//
// Picking a slot for Save copies nothing: the change waits for the game's first write to a file of the save other than Global (the save
// it then makes), so a prompt that is cancelled changes nothing. Saving to another slot copies the folder in use over it (the old
// contents are kept as "<slot>.bak"), with what the game wrote of this save before the
// move. New Game moves to an empty folder at once: each slot is a playthrough of its own (#292).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <initializer_list>
#include <mutex>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "ObeliskChamber_game.h"
#include "ObeliskChamber_build.h"

#include <zstd.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/services.h"
#include "nxrt/services_api.h"

namespace nxrt::games::ObeliskChamber {
bool save_idle();   // below: no save or load of the game is running
namespace {
namespace stdfs = std::filesystem;
using Clock = std::chrono::steady_clock;
constexpr const char* kTag = "fefw.saveslot";
const auto& kVtContinue = g_build.saveslot.kVtContinue;
const auto& kVtNewGame = g_build.saveslot.kVtNewGame;
const auto& kVtDelete = g_build.saveslot.kVtDelete;
const auto& kVtContinueNew = g_build.saveslot.kVtContinueNew;
const auto& kVtSave = g_build.saveslot.kVtSave;
const auto& kGetText = g_build.saveslot.kGetText;
const auto& kContinueA = g_build.saveslot.kContinueA;
const auto& kNewGameA = g_build.saveslot.kNewGameA;
const auto& kDeleteA = g_build.saveslot.kDeleteA;
const auto& kSaveA = g_build.saveslot.kSaveA;
const auto& kContinueNewA = g_build.saveslot.kContinueNewA;
const auto& kBaseNext = g_build.saveslot.kBaseNext;
const auto& kBasePrev = g_build.saveslot.kBasePrev;
const auto& kBaseDecidable = g_build.saveslot.kBaseDecidable;
constexpr int kSlotText = 2, kSlotDecidable = 6, kSlotACall = 25, kSlotNext = 39, kSlotPrev = 40, kSlotRedraw = 55;
constexpr uint32_t kOpened = 9;                       // what an entry answers when it opened a screen
constexpr auto kPrompt = std::chrono::minutes(30);    // and, once it was, for the save behind the game's prompt
enum Kind { kNone, kContinue, kNewGame, kDelete, kSave };
enum Pending { kPendNone, kPendSave };

uint64_t g_base = 0;
bool g_on = true, g_hooked = false, g_failed = false;
bool g_tc_ok = false;   // [fefw] title_continue: SetCurrent is where it was expected
bool g_global_ok = false;        // [fefw] reread_global, and the game's Global read is where it was expected
std::atomic<bool> g_global_stale{false};   // the slot in use changed to another playthrough: Global is read again (global_frame)
bool g_notes = true;             // [fefw] save_notes
std::atomic<bool> g_note_open{false};   // a note's keyboard question is open (one at a time)
constexpr size_t kNoteMax = 40;  // characters

std::mutex g_mu;                 // everything below: the game's threads (the path hook) and its main thread (the menus)
std::string g_root;              // the account save's host folder (UTF-8), known from the first path the game asks for
std::string g_active = "000";    // the folder the game's "000" means
std::string g_before_new;        // the slot in use before New Game moved to an empty one (Continue goes back to it)
bool g_had_save = false;         // the slot in use was seen with a save: when it has none any more, it was deleted
Pending g_pending = kPendNone;   // what the game's next write to the save does first
std::string g_target;
Clock::time_point g_deadline;
Clock::time_point g_pick_at{};          // when a slot was picked for Save ([fefw] save_prompt_files)
bool g_prompt_armed = false;            // the next read of 000/Auto is the prompt box's (one read per Save or Load pick)
std::string g_box_slot;                 // the slot that box is to show
bool g_close_list = false;              // a save to another slot is done: the list closes (rows_close); rows refuse A meanwhile
std::string g_new_row;                  // the Save tab's New Slot folder when the list was opened
bool g_prompt_made = false;             // "<root>/prompt" may exist (prompt_drop removes it)
Clock::time_point g_written_at{};       // the game's last write to the save
std::string g_load_slot;               // the slot whose save the game's Continue prompt is showing for the Load list
std::atomic<uint64_t> g_writes{0};     // the game's writes to its save so far (saveslot_writes)
std::vector<std::string> g_cache;      // the slots, for the labels
Clock::time_point g_cache_at;
bool g_cache_ok = false;

template <class T> bool rd(uint64_t a, T* out) {
    if (!a || !mem::is_mapped(a, sizeof(T))) return false;
    std::memcpy(out, reinterpret_cast<const void*>(a), sizeof(T));
    return true;
}
template <class T> void wr(uint64_t a, T v) { std::memcpy(reinterpret_cast<void*>(a), &v, sizeof(T)); }
uint64_t call(::Ctx* c, uint64_t fn, std::initializer_list<uint64_t> args) {
    const ::Ctx saved = *c;
    int i = 0;
    for (uint64_t a : args) c->x[i++] = a;
    dispatch_call(c, fn);
    const uint64_t r = c->x[0];
    *c = saved;
    return r;
}
void pass(::Ctx* c, uint64_t fn) {
    const uint64_t lr = c->x[30], self = c->fn;
    dispatch_call(c, fn);
    c->x[30] = lr;
    c->fn = self;
}

std::string describe_by_files(const std::string& slot);

// ---- the folders (g_mu held) -------------------------------------------------------------------------------------------------------------
bool slot_name(const std::string& s) { return s.size() == 3 && std::all_of(s.begin(), s.end(), [](char ch) { return ch >= '0' && ch <= '9'; }); }
stdfs::path root_path() { return stdfs::path(std::u8string(g_root.begin(), g_root.end())); }      // g_root is UTF-8
stdfs::path dir_of(const std::string& slot) { return root_path() / slot; }
bool has_save(const std::string& slot) {
    std::error_code ec;
    return stdfs::is_regular_file(dir_of(slot) / "Auto", ec);
}
// The folders that hold a save (an Auto file), in order.
std::vector<std::string> scan() {
    std::vector<std::string> out;
    if (g_root.empty()) return out;
    std::error_code ec;
    for (stdfs::directory_iterator it(root_path(), ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec)) continue;
        const std::string name = it->path().filename().string();
        if (slot_name(name) && has_save(name)) out.push_back(name);
    }
    std::sort(out.begin(), out.end());
    return out;
}
const std::vector<std::string>& slots() {
    const Clock::time_point now = Clock::now();
    if (!g_cache_ok || now - g_cache_at > std::chrono::milliseconds(500)) {
        g_cache = scan();
        g_cache_at = now;
        g_cache_ok = true;
    }
    return g_cache;
}
// The lowest folder number that holds no save, other than the ones in `skip`.
std::string next_free(std::initializer_list<std::string_view> skip = {}) {
    for (int i = 0; i < 1000; ++i) {
        char b[8];
        std::snprintf(b, sizeof b, "%03d", i);
        if (std::find(skip.begin(), skip.end(), std::string_view(b)) != skip.end()) continue;
        if (!has_save(b)) return b;
    }
    return std::string();   // every folder holds a save
}
void set_active(const std::string& slot) {
    if (slot == g_active) return;
    g_active = slot;
    g_global_stale = true;      // another playthrough's Global is in memory (a save moved to another slot clears this: apply_pending)
    g_had_save = !g_root.empty() && has_save(slot);
    g_cache_ok = false;
    std::string err;
    if (!config_write("fefw", "save_slot", slot, &err)) NXLOG_W(kTag, "cannot write [fefw] save_slot: %s", err.c_str());
}
// ---- notes (#277) ---------------------------------------------------------------------------------------------------------------------
constexpr const char* kNoteFile = "note.txt";
constexpr const char* kHeroFile = "hero.txt";   // the name the player gave the hero in this slot's playthrough (keep_hero_name)
// UTF-8 cut to at most n bytes without splitting a character.
std::string utf8_cut(std::string s, size_t n) {
    if (s.size() <= n) return s;
    size_t k = n;
    while (k > 0 && (static_cast<unsigned char>(s[k]) & 0xC0) == 0x80) --k;
    s.resize(k);
    return s;
}
// Writes (or, for "", removes) the slot's note. g_mu held.
void write_note(const std::string& slot, const std::string& text) {
    std::error_code ec;
    const stdfs::path at = dir_of(slot) / kNoteFile;
    if (text.empty()) {
        stdfs::remove(at, ec);
        NXLOG_I(kTag, "note of slot %s removed", slot.c_str());
        return;
    }
    std::ofstream f(at, std::ios::binary | std::ios::trunc);
    f << text << "\n";
    if (!f) NXLOG_W(kTag, "cannot write the note of slot %s", slot.c_str());
    else NXLOG_I(kTag, "note of slot %s: %s", slot.c_str(), text.c_str());
}
// The note as the keyboard gave it: one line, no control characters, at most kNoteMax characters.
std::string clean_note(const std::string& in) {
    std::string out;
    size_t chars = 0;
    if (in.size() >= 2 && ((static_cast<unsigned char>(in[0]) == 0xFF && static_cast<unsigned char>(in[1]) == 0xFE) ||
                           (static_cast<unsigned char>(in[0]) == 0xFE && static_cast<unsigned char>(in[1]) == 0xFF)))
        return out;   // a UTF-16 file (Notepad's "Unicode"): not read
    for (size_t i = 0; i < in.size() && chars < kNoteMax;) {
        const unsigned char ch = static_cast<unsigned char>(in[i]);
        size_t len = ch < 0x80 ? 1 : (ch >> 5) == 6 ? 2 : (ch >> 4) == 14 ? 3 : (ch >> 3) == 30 ? 4 : 0;
        for (size_t k = 1; len && k < len; ++k)   // every continuation byte there
            if (i + k >= in.size() || (static_cast<unsigned char>(in[i + k]) & 0xC0) != 0x80) len = 0;
        if (len == 0) {      // not UTF-8 (an ANSI file's "é"): a question mark
            out += '?';
            ++i;
        } else if (ch < 0x20 || ch == 0x7f) {
            out += ' ';
            ++i;
        } else {
            out.append(in, i, len);
            i += len;
        }
        ++chars;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    return out;
}
// The slot's note, one line ("" for none), cleaned as the keyboard's is (it may be written by hand). g_mu held.
std::string read_note(const std::string& slot) {
    if (!g_notes || g_root.empty()) return {};
    std::ifstream f(dir_of(slot) / kNoteFile, std::ios::binary);
    if (!f) return {};
    std::string line;
    std::getline(f, line);
    if (line.size() >= 3 && line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3);   // a BOM from a text editor
    return clean_note(utf8_cut(line, 160));
}

// A save file's header (not compressed; the same in Auto, Chapter_* and Route_*, read from the user's files): the magic 0xCDEFBCDD at 0,
// then at 0x28 the route's number, the part and the chapter (Chapter_Kai_1_6: 1, 1, 6; Chapter_Ism_0_2: 9, 0, 2), at 0x54 the play time
// (hours as 16 bits, minutes, seconds) and at 0x58 when it was saved (year as 16 bits, month, day, hour, minute, second).
struct SaveInfo {
    bool ok = false;
    int route = 0, part = 0, chapter = 0, hours = 0, minutes = 0, seconds = 0, year = 0, month = 0, day = 0, hour = 0, minute = 0;
};
SaveInfo read_info(const stdfs::path& file) {
    SaveInfo v;
    uint8_t b[0x60] = {};
#ifdef _WIN32
    // Shared for delete too: the journalled save's commit renames files in this folder on the game's threads while the list reads them
    // (fs_volume.cpp opens the same way); _wfopen's share mode would make that rename fail.
    const HANDLE h = CreateFileW(file.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return v;
    DWORD got = 0;
    const bool read_ok = ReadFile(h, b, sizeof b, &got, nullptr) != 0;
    CloseHandle(h);
    const size_t n = read_ok ? got : 0;
#else
    FILE* f = std::fopen(file.string().c_str(), "rb");
    if (!f) return v;
    const size_t n = std::fread(b, 1, sizeof b, f);
    std::fclose(f);
#endif
    if (n != sizeof b || b[0] != 0xdd || b[1] != 0xbc || b[2] != 0xef || b[3] != 0xcd) return v;
    v.route = b[0x28], v.part = b[0x29], v.chapter = b[0x2a];
    v.hours = b[0x54] | b[0x55] << 8, v.minutes = b[0x56], v.seconds = b[0x57];
    v.year = b[0x58] | b[0x59] << 8, v.month = b[0x5a], v.day = b[0x5b], v.hour = b[0x5c], v.minute = b[0x5d];
    v.ok = v.minutes < 60 && v.seconds < 60 && v.month >= 1 && v.month <= 12 && v.day >= 1 && v.day <= 31 && v.hour < 24 && v.minute < 60;
    return v;
}
// ---- the routes' names ---------------------------------------------------------------------------------------------------------------------
// The save's files name a route by a short code ("Chapter_Dit_1_4"); the game's name for its lord is the message MPID_<name> of
// Msg/<language>/Person.msbt.zst (MsgStdBn), read from the RomFS the game sees, so it follows the game's language and no text of the
// game is kept here. A code with no known label, or a file that does not read, keeps the code.
struct RouteLabel {
    const char* code;
    const char* label;
};
constexpr RouteLabel kRouteLabels[] = {{"Ism", "MPID_Ishmal"},   {"Kai", "MPID_Kai"},    {"Dit", "MPID_Ditlih"},
                                       {"Led", "MPID_Leda"},     {"Seo", "MPID_Seodola"}, {"Anh", "MPID_Anhatolyah"},
                                       {"Bel", "MPID_Beltran"},  {"Orh", "MPID_Orhel"},  {"Tal", "MPID_Talimun"}};
// The game's message folder for the console language ([system] language).
const char* msg_folder() {
    using L = services::Language;
    switch (services::profile().language) {
        case L::Japanese: return "JPja";
        case L::French: return "EUfr";
        case L::German: return "EUde";
        case L::Italian: return "EUit";
        case L::Spanish: return "EUes";
        case L::Chinese: case L::SimplifiedChinese: return "CNzh";
        case L::Korean: return "KRko";
        case L::Taiwanese: case L::TraditionalChinese: return "TWzh";
        case L::BritishEnglish: return "EUen";
        case L::CanadianFrench: return "USfr";
        case L::LatinAmericanSpanish: return "USes";
        default: return "USen";
    }
}
void put_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) out += static_cast<char>(cp);
    else if (cp < 0x800) out += static_cast<char>(0xC0 | cp >> 6), out += static_cast<char>(0x80 | (cp & 0x3F));
    else if (cp < 0x10000) out += static_cast<char>(0xE0 | cp >> 12), out += static_cast<char>(0x80 | (cp >> 6 & 0x3F)), out += static_cast<char>(0x80 | (cp & 0x3F));
    else out += static_cast<char>(0xF0 | cp >> 18), out += static_cast<char>(0x80 | (cp >> 12 & 0x3F)), out += static_cast<char>(0x80 | (cp >> 6 & 0x3F)),
         out += static_cast<char>(0x80 | (cp & 0x3F));
}
// The messages of an MsgStdBn file whose labels are wanted, as UTF-8 with the control tags left out. Empty on anything unexpected.
std::map<std::string, std::string> msbt_texts(const std::vector<uint8_t>& b, const std::vector<std::string>& wanted) {
    std::map<std::string, std::string> out;
    if (b.size() < 0x20 || std::memcmp(b.data(), "MsgStdBn", 8) != 0) return out;
    const bool be = b[8] == 0xFE && b[9] == 0xFF;
    const int enc = b[0xC];   // 0 UTF-8, 1 UTF-16
    auto u16 = [&](size_t at) -> uint32_t { return at + 2 > b.size() ? 0 : be ? (b[at] << 8 | b[at + 1]) : (b[at + 1] << 8 | b[at]); };
    auto u32 = [&](size_t at) -> uint32_t {
        return at + 4 > b.size() ? 0 : be ? (uint32_t(b[at]) << 24 | b[at + 1] << 16 | b[at + 2] << 8 | b[at + 3])
                                         : (uint32_t(b[at + 3]) << 24 | b[at + 2] << 16 | b[at + 1] << 8 | b[at]);
    };
    size_t lbl = 0, txt = 0, lbl_n = 0, txt_n = 0;
    size_t at = 0x20;
    for (uint32_t i = 0, n = u16(0xE); i < n && at + 0x10 <= b.size(); ++i) {
        const uint32_t size = u32(at + 4);
        if (std::memcmp(&b[at], "LBL1", 4) == 0) lbl = at + 0x10, lbl_n = size;
        if (std::memcmp(&b[at], "TXT2", 4) == 0) txt = at + 0x10, txt_n = size;
        at = (at + 0x10 + size + 15) & ~size_t{15};
    }
    if (!lbl || !txt || lbl + lbl_n > b.size() || txt + txt_n > b.size()) return out;
    const uint32_t groups = u32(lbl), msgs = u32(txt);
    for (uint32_t g = 0; g < groups && g < 4096; ++g) {
        uint32_t count = u32(lbl + 4 + 8 * g), p = u32(lbl + 8 + 8 * g);
        for (uint32_t k = 0; k < count && lbl + p < lbl + lbl_n; ++k) {
            const size_t len = b[lbl + p];
            if (lbl + p + 1 + len + 4 > lbl + lbl_n) break;
            const std::string name(reinterpret_cast<const char*>(&b[lbl + p + 1]), len);
            const uint32_t idx = u32(lbl + p + 1 + len);
            p += static_cast<uint32_t>(1 + len + 4);
            if (idx >= msgs || std::find(wanted.begin(), wanted.end(), name) == wanted.end()) continue;
            const size_t from = txt + u32(txt + 4 + 4 * idx), to = idx + 1 < msgs ? txt + u32(txt + 8 + 4 * idx) : txt + txt_n;
            if (from > to || to > txt + txt_n) continue;
            std::string text;
            if (enc == 1) {
                for (size_t q = from; q + 1 < to;) {
                    uint32_t ch = u16(q);
                    q += 2;
                    if (ch == 0) break;
                    if (ch == 0x0E) {          // a tag: group, type, parameter size, parameters
                        const uint32_t psize = u16(q + 4);
                        q += 6 + psize;
                        continue;
                    }
                    if (ch == 0x0F) {          // a tag's end: group, type
                        q += 4;
                        continue;
                    }
                    if (ch >= 0xD800 && ch < 0xE000) {     // a surrogate: a pair makes one character, anything else is dropped
                        const uint32_t lo = q + 1 < to ? u16(q) : 0;
                        if (ch >= 0xDC00 || lo < 0xDC00 || lo >= 0xE000) continue;
                        ch = 0x10000 + ((ch - 0xD800) << 10) + (lo - 0xDC00), q += 2;
                    }
                    put_utf8(text, ch);
                }
            } else if (enc == 0) {
                for (size_t q = from; q < to && b[q] != 0; ++q) text += static_cast<char>(b[q]);
            }
            if (!text.empty()) out[name] = text;
        }
    }
    return out;
}
// The route code's name in the game's language (the message of its label); the code itself when there is none. Any thread (it locks itself).
std::string route_name(const std::string& code) {
    static std::mutex mu;
    static bool loaded = false;
    static std::map<std::string, std::string> names;   // code -> name
    std::lock_guard<std::mutex> lk(mu);
    if (!loaded) {
        loaded = true;
        std::vector<std::string> wanted;
        for (const RouteLabel& r : kRouteLabels) wanted.push_back(r.label);
        std::map<std::string, std::string> texts;
        for (const char* folder : {msg_folder(), "USen"}) {
            std::vector<uint8_t> z;
            if (!services::read_romfs_file(std::string("/Msg/") + folder + "/Person.msbt.zst", z, 16ull << 20)) continue;
            const unsigned long long n = ZSTD_getFrameContentSize(z.data(), z.size());
            if (n == ZSTD_CONTENTSIZE_ERROR || n == ZSTD_CONTENTSIZE_UNKNOWN || n > (16ull << 20)) continue;
            std::vector<uint8_t> raw(static_cast<size_t>(n));
            if (ZSTD_isError(ZSTD_decompress(raw.data(), raw.size(), z.data(), z.size()))) continue;
            texts = msbt_texts(raw, wanted);
            if (!texts.empty()) break;
        }
        for (const RouteLabel& r : kRouteLabels)
            if (auto it = texts.find(r.label); it != texts.end()) names[r.code] = clean_note(it->second);
        NXLOG_I(kTag, "route names from the game's Person messages (%s): %zu of %zu", msg_folder(), names.size(), std::size(kRouteLabels));
    }
    for (const auto& [k, v] : names)
        if (k.size() == code.size() && std::equal(k.begin(), k.end(), code.begin(), [](char a, char c) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(c)); })) return v;
    return code;
}

// The hero's route ("Ism") reads the name the player gave him in this slot's playthrough, once there is one (hero.txt); before the naming
// scene, and in a slot from before this was kept, the game's default name.
std::string slot_route_name(const std::string& slot, const std::string& code) {
    if (code.size() == 3 && std::tolower(static_cast<unsigned char>(code[0])) == 'i' && std::tolower(static_cast<unsigned char>(code[1])) == 's' &&
        std::tolower(static_cast<unsigned char>(code[2])) == 'm') {
        std::ifstream f(dir_of(slot) / kHeroFile, std::ios::binary);
        std::string line;
        if (f && std::getline(f, line)) {
            const std::string name = clean_note(line);
            if (!name.empty()) return name;
        }
    }
    return route_name(code);
}
// "<name> 1-6": the route is the one in the slot's chapter file for that part and chapter ("Chapter_Kai_1_6"), named as the game names it;
// without such a file, "Ch. 1-6". Two routes can be at the same part and chapter (Chapter_Kai_1_6 and Chapter_Dit_1_6): the file whose
// header names the same route as Auto's is the one played last (#329). A file whose header reads with another route is never the label;
// among files whose header doesn't read, the newest; with none, "Ch. 1-6".
std::string chapter_name(const std::string& slot, const SaveInfo& v) {
    char want[24], buf[64];
    std::snprintf(want, sizeof want, "_%d_%d", v.part, v.chapter);
    std::string pick, newest;
    stdfs::file_time_type newest_t{};
    std::error_code ec;
    for (stdfs::directory_iterator it(dir_of(slot), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.rfind("Chapter_", 0) != 0 || name.size() <= 8 + std::strlen(want) || name.compare(name.size() - std::strlen(want), std::string::npos, want) != 0)
            continue;
        const std::string who = name.substr(8, name.size() - 8 - std::strlen(want));
        if (who.empty() || who.find('_') != std::string::npos) continue;
        const SaveInfo c = read_info(it->path());
        if (c.ok && c.route == v.route) {
            pick = who;
            break;
        }
        if (c.ok) continue;
        std::error_code tec;
        const stdfs::file_time_type t = it->last_write_time(tec);
        if (!tec && (newest.empty() || t > newest_t)) newest = who, newest_t = t;
        else if (newest.empty()) newest = who;
    }
    if (pick.empty()) pick = newest;
    if (!pick.empty()) {
        std::snprintf(buf, sizeof buf, "%s %d-%d", utf8_cut(slot_route_name(slot, pick), 24).c_str(), v.part, v.chapter);
        return buf;
    }
    std::snprintf(buf, sizeof buf, "Ch. %d-%d", v.part, v.chapter);
    return buf;
}
// A row's value, "Kai 1-6  10:19:23" (chapter, play time), and for the help line when it was saved, "2026-11-11 18:18".
std::string describe(const std::string& slot, std::string* saved = nullptr) {
    const SaveInfo v = read_info(dir_of(slot) / "Auto");
    if (v.ok) {
        char buf[96];
        std::snprintf(buf, sizeof buf, "%s  %d:%02d:%02d", chapter_name(slot, v).c_str(), v.hours, v.minutes, v.seconds);
        if (saved) {
            char when[40];
            std::snprintf(when, sizeof when, "%04d-%02d-%02d %02d:%02d", v.year, v.month, v.day, v.hour, v.minute);
            *saved = when;
        }
        return buf;
    }
    return describe_by_files(slot);
}
// The same from the files' names and times, for a save whose header does not read as expected.
std::string describe_by_files(const std::string& slot) {
    std::error_code ec;
    std::string chapter;
    stdfs::file_time_type best{};
    for (stdfs::directory_iterator it(dir_of(slot), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.rfind("Chapter_", 0) != 0) continue;
        std::error_code tec;      // the loop's own ec would end the scan at a file whose time doesn't read
        const stdfs::file_time_type t = it->last_write_time(tec);
        if (!chapter.empty() && t <= best) continue;
        best = t;
        char who[24] = {};
        int a = 0, b = 0;
        if (std::sscanf(name.c_str(), "Chapter_%23[A-Za-z]_%d_%d", who, &a, &b) == 3) {
            char buf[64];
            std::snprintf(buf, sizeof buf, "%s %d-%d", utf8_cut(slot_route_name(slot, who), 24).c_str(), a, b);
            chapter = buf;
        } else chapter = name.substr(8);
    }
    std::string out = chapter.empty() ? std::string("Saved") : chapter;
    const stdfs::file_time_type ft = stdfs::last_write_time(dir_of(slot) / "Auto", ec);
    if (!ec) {
        const auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(ft - stdfs::file_time_type::clock::now() + std::chrono::system_clock::now());
        const std::time_t tt = std::chrono::system_clock::to_time_t(sys);
        std::tm tmv{};
#ifdef _WIN32
        localtime_s(&tmv, &tt);
#else
        localtime_r(&tt, &tmv);
#endif
        char buf[32];
        std::snprintf(buf, sizeof buf, "  %d/%d %02d:%02d", tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min);
        out += buf;
    }
    return out;
}

// A slot without a save cannot be continued or deleted: after a New Game that was backed out of, the slot before it is in use again.
void back_to_saved() {
    if (g_root.empty() || has_save(g_active)) return;
    if (!g_before_new.empty() && has_save(g_before_new)) set_active(g_before_new);
    else if (const std::vector<std::string> all = scan(); !all.empty()) set_active(all.front());
}
// The slot Continue and Delete Save stand for.
std::string loadable() {
    if (has_save(g_active)) return g_active;
    if (!g_before_new.empty() && has_save(g_before_new)) return g_before_new;
    const std::vector<std::string>& all = slots();
    return all.empty() ? g_active : all.front();
}

// What a slot picked for Save waits for: the game is about to write its save.
// The save goes to the picked slot. When that fails (the slot's folder held by another program, the disk full, the pending writes not
// movable), it goes to a new empty slot instead, so the slot in use, which the player chose to keep, is not saved over; only when that
// fails too does it stay in the slot in use. The pick lapses after kPrompt only once no prompt or step is over the list (a prompt left
// up for an hour and then answered Yes still saves to the picked slot).
bool move_save_to(const std::string& target) {
    const stdfs::path src = dir_of(g_active), dst = dir_of(target);
    const stdfs::path bak = root_path() / (target + ".bak");
    bool had_old = false;
    std::error_code ec;
    // On a failure below the slot gets back what it held.
    auto undo = [&] {
        std::error_code e;
        stdfs::remove_all(dst, e);
        if (had_old) stdfs::rename(bak, dst, e);
        if (e) NXLOG_W(kTag, "slot %s could not be put back (%s): its old contents are in %s", target.c_str(), e.message().c_str(), bak.string().c_str());
    };
    if (stdfs::exists(dst, ec)) {      // the slot saved over: its old contents stay beside it
        stdfs::remove_all(bak, ec);
        ec.clear();
        stdfs::rename(dst, bak, ec);
        if (ec) {
            NXLOG_W(kTag, "cannot set aside the old slot %s (%s)", target.c_str(), ec.message().c_str());
            return false;
        }
        had_old = true;
    }
    ec.clear();
    if (stdfs::exists(src, ec)) stdfs::copy(src, dst, stdfs::copy_options::recursive, ec);
    else stdfs::create_directories(dst, ec);
    if (ec) {
        NXLOG_W(kTag, "cannot copy slot %s to %s (%s)", g_active.c_str(), target.c_str(), ec.message().c_str());
        undo();
        return false;
    }
    // The copy above holds the slot's last committed save. What the game has written since (often Global, just before the file that
    // brought us here) is still pending in the save's journal under the slot left: it moves with the save, so the new slot gets the
    // game's new files and the slot left keeps its own save as it was (#292). Without this the commit would land the new Global in the
    // slot left, beside its older Auto / Chapter_* / Route_* files, and the new slot would keep the old one.
    // (A Global the game already committed is in the copy, and in the slot left: see [fefw] save_log and the fs commit lines.)
    const int moved = services::save_move_pending(g_root, "/" + g_active, "/" + target);
    if (moved < 0) {   // nothing moved: slot `target` holds only a copy of the last commit
        NXLOG_W(kTag, "Save: the game's pending writes cannot move from slot %s to %s", g_active.c_str(), target.c_str());
        undo();
        return false;
    }
    // A note names one save (Kai, Dec 3): the slot in use keeps its note, the new copy starts without one (the old one of the slot saved
    // over stays in its .bak folder). The hero's name (hero.txt) goes along: it is the same playthrough.
    stdfs::remove(dst / kNoteFile, ec);
    ec.clear();
    NXLOG_I(kTag, "saving to slot %s (a copy of slot %s, %d pending change(s) moved with it): %s", target.c_str(), g_active.c_str(), moved, dst.string().c_str());
    const bool stale_before = g_global_stale.load();
    set_active(target);
    g_global_stale = stale_before;     // the save in memory moved with its Global: this switch needs no read (an earlier one still may)
    // The list's "(in use)" mark is on the old slot, and after a save to the New Slot row that row holds this save: the rows are fixed
    // while the list is open, so it closes once the save's prompt and steps are gone (rows_close), and opens again right.
    g_close_list = true;
    return true;
}
void apply_pending() {
    const std::string target = g_target;
    g_pending = kPendNone;
    // A prompt still up keeps the pick past kPrompt, for at most a few hours (the list's prompt state can stay set if the menu went
    // away some other way).
    const auto now = Clock::now();
    if (now > g_deadline && (!optmenu_prompt_up() || now > g_deadline + std::chrono::hours(3))) {
        NXLOG_I(kTag, "the slot picked for Save (%s) was not used in time: this save stays in %s", target.c_str(), g_active.c_str());
        return;
    }
    if (!slot_name(target) || target == g_active || g_root.empty()) return;
    if (move_save_to(target)) return;
    // The slot picked was often the New Slot row, the lowest free folder, which still looks free after the failed move: it is skipped,
    // or the save stayed in the slot in use, saving over it (outside review, Dec 2026).
    const std::string kept = g_active, spare = next_free({target, g_active});
    if (!spare.empty() && move_save_to(spare)) {
        NXLOG_W(kTag, "Save: slot %s could not take this save: it went to the new slot %s instead, and slot %s is as it was", target.c_str(),
                spare.c_str(), kept.c_str());
        return;
    }
    NXLOG_W(kTag, "Save: neither slot %s nor a new slot could take this save: it stays in slot %s", target.c_str(), g_active.c_str());
}

// The name the player gave the hero, as the game holds it: one std::string (libc++) at main + 0x2243348, filled by the naming scene
// (0x7100c12480, after the game's keyboard; an empty answer gives the default name, MPID_Ishmal) and loaded back with a save. Empty
// before the naming scene. Read when the game writes its save and kept beside it as hero.txt (one line), so that slot's rows on his route
// show it; a save from before the naming scene writes none. g_mu held.
// After New Game the string may still hold the playthrough played before it (the game may clear it only at its naming scene): it is
// trusted again once a save sees it empty or different from what it held at New Game, or after a Continue / Load.
const auto& kHeroName = g_build.saveslot.kHeroName;
bool g_hero_trusted = true;
std::string g_hero_at_new_game;
std::string hero_in_memory() {
    const uint64_t at = g_base + kHeroName;
    uint8_t b0 = 0;
    if (!g_base || !rd(at, &b0)) return {};
    std::string name;
    if (b0 & 1) {      // long form: capacity | 1, size, data
        uint64_t size = 0, data = 0;
        if (!rd(at + 8, &size) || !rd(at + 16, &data) || size == 0 || size > 256 || !mem::is_mapped(data, size)) return {};
        name.assign(reinterpret_cast<const char*>(data), static_cast<size_t>(size));
    } else {           // short form: size * 2, then the characters in place
        const size_t size = b0 >> 1;
        if (size == 0 || size > 22) return {};
        name.assign(reinterpret_cast<const char*>(at + 1), size);
    }
    return clean_note(name);
}
void keep_hero_name() {
    if (!g_base || g_root.empty()) return;
    const std::string name = hero_in_memory();
    if (!g_hero_trusted) {
        if (!name.empty() && name == g_hero_at_new_game) return;   // still the playthrough before New Game's: this slot shows the default
        g_hero_trusted = true;
        NXLOG_I(kTag, "the hero's name is this playthrough's from here on (slot %s)", g_active.c_str());
    }
    if (name.empty()) return;          // before the naming scene; a slot keeps a name it already has
    const stdfs::path f = dir_of(g_active) / kHeroFile;
    {
        std::ifstream in(f, std::ios::binary);
        std::string line;
        if (in && std::getline(in, line) && clean_note(line) == name) return;   // unchanged
    }
    std::error_code ec;
    stdfs::create_directories(dir_of(g_active), ec);
    std::ofstream out(f, std::ios::binary | std::ios::trunc);
    out << name << "\n";
    if (out) NXLOG_I(kTag, "the hero's name in slot %s: \"%s\"", g_active.c_str(), name.c_str());
}

// ---- the Save prompt's box ([fefw] save_prompt_files) --------------------------------------------------------------------------------------
constexpr const char* kPromptDir = "prompt";   // not a slot name: scan() and the slot copies never see it
constexpr size_t kPlayIdAt = 0x67;              // the playthrough id in every save file's header (ReportInfo compares it): stream byte 67,
                                                // the stream starting at 0x24 after the magic and its own header
// The playthrough id the box compares with: u32 at +8 of the game-state object [0x220ab10] (written by New Game's reset, 0x719360, and by
// the full load of Auto, 0x71d100; not by Global's read, nor by the prompt's own header read). Read from main of update 131072 (Dec 6).
constexpr uint64_t kGameStateId = 8;
const auto& kGameState = g_build.saveslot.kGameState;
bool play_id_in_memory(uint32_t* out) {
    uint64_t gs = 0;
    return g_base && rd(g_base + kGameState, &gs) && gs && rd(gs + kGameStateId, out);
}
// Writes "<root>/prompt/Auto": slot `from`'s Auto with playthrough id `id`, through a temporary file renamed into place, so a reader never
// sees half a file. g_mu held. kCopyMade; kCopySameId: the file already carries `id` (no copy: the box can read it as it is); kCopyFailed:
// the file is unreadable or the copy could not be written.
enum CopyResult { kCopyFailed, kCopySameId, kCopyMade };
CopyResult prompt_copy(const std::string& from, uint32_t id) {
    auto load = [](const stdfs::path& p, std::string* out) {
        std::ifstream f(p, std::ios::binary);
        if (!f) return false;
        out->assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        return out->size() >= kPlayIdAt + 4 && static_cast<uint8_t>((*out)[0]) == 0xdd && static_cast<uint8_t>((*out)[1]) == 0xbc &&
               static_cast<uint8_t>((*out)[2]) == 0xef && static_cast<uint8_t>((*out)[3]) == 0xcd;
    };
    std::string data;
    if (!load(dir_of(from) / "Auto", &data)) return kCopyFailed;
    uint32_t had = 0;
    std::memcpy(&had, &data[kPlayIdAt], 4);
    if (had == id) return kCopySameId;
    std::memcpy(&data[kPlayIdAt], &id, 4);
    std::error_code ec;
    const stdfs::path dir = root_path() / kPromptDir;
    stdfs::create_directories(dir, ec);
    g_prompt_made = true;
    {
        std::ofstream f(dir / "Auto.tmp", std::ios::binary | std::ios::trunc);
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
        f.close();
        if (!f) return kCopyFailed;
    }
    stdfs::rename(dir / "Auto.tmp", dir / "Auto", ec);
    return ec ? kCopyFailed : kCopyMade;
}
// The copy is removed once its one read is past: at the next pick, B, or the game's save. g_mu held.
void prompt_drop() {
    g_prompt_armed = false;
    if (!g_prompt_made || g_root.empty()) return;
    g_prompt_made = false;
    std::error_code ec;
    stdfs::remove_all(root_path() / kPromptDir, ec);
}

// services::SavePathHook: "/000/..." is the slot in use. Any guest thread.
void path_hook(const std::string& host_root, std::string* path, bool write) {
    std::lock_guard<std::mutex> lk(g_mu);
    static const bool log = config_get_bool("fefw", "save_log", false);   // [fefw] save_log (CONFIG_DEV.md)
    if (log) NXLOG_I(kTag, "save %s %s (slot %s in use)", write ? "write" : "read", path->c_str(), g_active.c_str());
    if (g_root.empty()) {
        g_root = host_root;
        // the slot of the last run, when it still holds a save; else the first that does
        if (!has_save(g_active)) {
            const std::vector<std::string> all = scan();
            if (!all.empty()) set_active(all.front());
            else if (g_active != "000") set_active("000");
        }
        g_had_save = has_save(g_active);
        g_prompt_made = true;      // a box copy a crashed run left behind
        prompt_drop();
        NXLOG_I(kTag, "save slots: %zu in %s, slot %s in use", scan().size(), g_root.c_str(), g_active.c_str());
    }
    // "/vNNN/...": slot NNN itself, whatever slot is in use (the Load list asks the game to show another slot's save)
    if (path->size() >= 5 && (*path)[1] == 'v' && slot_name(path->substr(2, 3)) && (path->size() == 5 || (*path)[5] == '/')) {
        path->erase(1, 1);
        return;
    }
    if (path->size() < 4 || path->compare(0, 4, "/000") != 0 || (path->size() > 4 && (*path)[4] != '/')) return;
    // [fefw] save_prompt_files (on; false: the box shows the save in use, as the game does): the box above the Save list's prompt and
    // the Continue prompt (title and Load list; game::menu::ReportInfo, setup 0x16db6a0) reads "000/Auto"'s header for its picture, chapter
    // and play time, but draws nothing unless the header's playthrough id (4 bytes at kPlayIdAt, the same in every file of one playthrough)
    // matches the game's in memory (play_id_in_memory: the last Auto loaded, or New Game's). (The Continue prompt reads "vNNN/Auto" for the
    // load's header first, then "000/Auto" for the box: the slot in use.) So for 2 minutes after a pick, and only until the game writes
    // anything (a save starts with Global, then checks whether Auto exists: that check must see the slot in use), the box's read goes to a
    // copy of the picked slot's Auto carrying the id in memory (prompt_copy), when its own id differs. The copy is
    // only read: the box reads the header into its own stack, and a save is written from the game's memory. Only the first such read
    // after a pick goes there (one read per pick in Kai's Dec 3 runs), and the Continue prompt's Yes and No drop it before the game's own
    // answer runs, so no later read of Auto, such as the load after Yes, gets the copy. Kai's runs (Dec 3) showed the right box on both tabs.
    static const bool save_files = config_get_bool("fefw", "save_prompt_files", true);
    if (write && (g_prompt_armed || g_prompt_made)) prompt_drop();
    if (save_files && g_prompt_armed && !write && *path == "/000/Auto") {
        g_prompt_armed = false;
        uint32_t id = 0;
        // id 0: the game-state object is not there yet (the box then compares with 0): the box reads as the game's own does
        if (Clock::now() - g_pick_at <= std::chrono::minutes(2) && g_written_at < g_pick_at && has_save(g_box_slot) && play_id_in_memory(&id) && id) {
            const CopyResult r = prompt_copy(g_box_slot, id);
            if (r == kCopyMade) {
                if (log) NXLOG_I(kTag, "save read %s goes to slot %s's copy (the prompt's box)", path->c_str(), g_box_slot.c_str());
                *path = std::string("/") + kPromptDir + "/Auto";
                return;
            }
            if (r == kCopySameId && g_box_slot != g_active) {      // the same playthrough as in memory: the picked slot's own file
                if (log) NXLOG_I(kTag, "save read %s goes to slot %s (the prompt's box)", path->c_str(), g_box_slot.c_str());
                *path = "/" + g_box_slot + "/Auto";
                return;
            }
        }
    }
    if (write && path->size() > 4 && path->compare(4, std::string::npos, "/Global") != 0) {      // the game is writing its save
        if (g_pending != kPendNone) apply_pending();
        g_before_new.clear();        // the slot in use is the one to stay with
        keep_hero_name();
    }
    if (write) {
        g_cache_ok = false;
        g_written_at = Clock::now();      // the list's rows follow (rows_dirty)
        g_writes.fetch_add(1, std::memory_order_relaxed);   // achievements look at the files again (ObeliskChamber_achieve.cpp)
    }
    // The game asks for its save (does it exist, open it). When the slot in use had one and has none now, Delete Save removed it: after
    // that the game goes back into its title sequence and, finding no save, starts a new game. Another slot with a save takes over, so the
    // title comes up with Continue. (A slot New Game just moved to never had a save: it stays in use.)
    if (!write && *path == "/000/Auto") {
        if (has_save(g_active)) g_had_save = true;
        else if (g_had_save) {
            std::error_code ec;
            stdfs::remove(dir_of(g_active) / kNoteFile, ec);   // the note goes with the save
            stdfs::remove(dir_of(g_active) / kHeroFile, ec);   // and so does the hero's name
            g_had_save = false;
            const std::vector<std::string> all = scan();
            if (!all.empty()) {
                NXLOG_I(kTag, "slot %s was deleted: slot %s in use", g_active.c_str(), all.front().c_str());
                g_pending = kPendNone;
                g_before_new.clear();
                set_active(all.front());
            } else NXLOG_I(kTag, "slot %s was deleted and no other slot holds a save", g_active.c_str());
        }
    }
    if (g_active != "000") path->replace(1, 3, g_active);
}

// ---- the game's entries -------------------------------------------------------------------------------------------------------------------
Kind kind_of(uint64_t item) {
    uint64_t vt = 0;
    if (!rd(item, &vt)) return kNone;
    if (vt == g_base + kVtContinue) return kContinue;
    if (vt == g_base + kVtNewGame) return kNewGame;
    if (vt == g_base + kVtDelete) return kDelete;
    for (uint64_t v : kVtSave)
        if (vt == g_base + v) return kSave;
    return kNone;
}
void redraw(::Ctx* c, uint64_t item) {
    uint64_t vt = 0, fn = 0;
    if (rd(item, &vt) && rd(vt + kSlotRedraw * 8, &fn) && fn_lookup(fn)) call(c, fn, {item});
}

// ---- the title's cursor starts on Continue ([fefw] title_continue, default on) ------------------------------------------------------------
// Without slots the game makes New Game unselectable when a save exists, so the menu's cursor starts on Continue, the first selectable
// entry. With slots New Game is selectable too (above), and the cursor started on it. The first time a title menu draws its Continue entry
// (get_text), the menu and the entry are noted; at the next frame boundary (saveslot_frame, the game thread between updates, not inside a
// draw) the cursor moves to Continue with the menu's own SetCurrent (0x1713340: (menu, item, 1, 1, 0), as the game's own callers set an
// initial entry), but only while it is still on New Game, so a player's own move is never undone. Each menu gets it once.
const auto& kSetCurrent = g_build.saveslot.kSetCurrent;
const auto& kMenuCurrent = g_build.menu.kMenuCurrent;   // BasicMenu: the current item
uint64_t g_tc_menu = 0, g_tc_item = 0;        // noted by get_text, applied by saveslot_frame (both on the game thread)
uint64_t g_tc_done_menu = 0, g_tc_done_item = 0;
int g_tc_idle = 0;                            // frames since a Continue entry was drawn: a title menu made again at the same address counts as new
bool title_continue_on() {
    static const bool on = config_get_bool("fefw", "title_continue", true);
    return on;
}
void title_continue_note(uint64_t item) {
    uint64_t menu = 0;
    g_tc_idle = 0;
    if (!rd(item + 8, &menu) || !menu || (menu == g_tc_done_menu && item == g_tc_done_item)) return;   // +8: its menu (BasicMenu::AddItem)
    g_tc_menu = menu;
    g_tc_item = item;
}
void title_continue_frame() {
    if (++g_tc_idle > 30) g_tc_done_menu = g_tc_done_item = 0;
    if (!g_tc_menu) return;
    const uint64_t menu = g_tc_menu, item = g_tc_item;
    g_tc_menu = g_tc_item = 0;
    g_tc_done_menu = menu;
    g_tc_done_item = item;
    uint64_t cur = 0;
    uint8_t selectable = 0;
    if (!rd(menu + kMenuCurrent, &cur) || kind_of(cur) != kNewGame || kind_of(item) != kContinue) return;
    if (!rd(item + 0x51, &selectable) || !selectable) return;       // Continue selectable: the Auto save exists
    ::Ctx* c = kernel::current_ctx();
    if (!c) return;
    call(c, g_base + kSetCurrent, {menu, item, 1, 1, 0});
    static int told = 0;
    if (told++ < 3) NXLOG_I(kTag, "title: the cursor starts on Continue ([fefw] title_continue)");
}

// slot 2: the game's label, with the slot it stands for
char g_text[5][160];
void get_text(::Ctx* c) {
    const uint64_t item = c->x[0];
    const uint64_t text = call(c, g_base + kGetText, {item});
    const Kind k = kind_of(item);
    if (k == kContinue && g_tc_ok && title_continue_on()) title_continue_note(item);
    c->x[0] = text;
    if (!text || k == kNone || !mem::is_mapped(text, 1)) return;
    const char* own = reinterpret_cast<const char*>(text);
    // The game's text is used as the start of the label only when it is plain: a message may begin with a control sequence (its bytes
    // can include zeros, which would end the copy early and leave the slot alone on the label). Then the entry's plain name stands in.
    static const char* const kPlain[] = {"", "Continue", "New Game", "Delete Save", "Save"};
    static bool shown[5] = {};
    bool plain = own[0] != 0;
    for (size_t i = 0; plain && i < 100 && mem::is_mapped(text + i, 1) && own[i]; ++i) plain = static_cast<unsigned char>(own[i]) >= 0x20;
    if (!shown[k]) {
        shown[k] = true;
        char hex[3 * 32 + 1] = {};
        for (size_t i = 0; i < 32 && mem::is_mapped(text + i, 1); ++i) std::snprintf(hex + 3 * i, 4, "%02x ", static_cast<unsigned char>(own[i]));
        NXLOG_I(kTag, "%s: the game's label text is %s; first bytes: %s", kPlain[k], plain ? "plain" : "not plain (the plain name is used)", hex);
    }
    if (!plain) own = kPlain[k];
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_root.empty()) return;
    const size_t n = slots().size();
    char* out = g_text[k];
    static size_t told[5] = {~size_t{0}, ~size_t{0}, ~size_t{0}, ~size_t{0}, ~size_t{0}};
    if (told[k] != n) {      // once per entry and slot count: shows that the entry draws through here and what it saw
        told[k] = n;
        static const char* const names[] = {"", "Continue", "New Game", "Delete Save", "Save"};
        NXLOG_I(kTag, "%s drawn: %zu slot(s) with a save, slot %s in use", names[k], n, g_active.c_str());
    }
    if ((k == kContinue || k == kDelete) && n >= 2) std::snprintf(out, sizeof g_text[0], "%.100s [Slot %s]", own, loadable().c_str());
    else if (k == kNewGame && n >= 1) std::snprintf(out, sizeof g_text[0], "%.100s [Slot %s]", own, next_free().c_str());
    else if (k == kSave && g_pending == kPendSave && Clock::now() <= g_deadline)
        std::snprintf(out, sizeof g_text[0], "%.100s [%sSlot %s]", own, has_save(g_target) ? "" : "New ", g_target.c_str());
    else return;
    c->x[0] = reinterpret_cast<uint64_t>(out);
}

// slots 39 / 40 of Continue and Delete Save: the next / previous slot becomes the one in use
void step(::Ctx* c, int dir) {
    const uint64_t item = c->x[0];
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        const std::vector<std::string> all = scan();
        if (all.size() < 2) NXLOG_I(kTag, "left / right on a slot entry: %zu slot(s) with a save in %s, nothing to change to", all.size(), g_root.c_str());
        if (kind_of(item) != kNone && all.size() >= 2) {
            back_to_saved();
            const auto it = std::find(all.begin(), all.end(), g_active);
            const size_t n = all.size(), at = it == all.end() ? 0 : static_cast<size_t>(it - all.begin());
            g_pending = kPendNone;
            prompt_drop();      // a box read armed for the slot before (a title prompt that showed no box) is not this slot's
            set_active(all[(at + n + (dir > 0 ? 1 : n - 1)) % n]);
            changed = true;
            NXLOG_I(kTag, "slot %s in use", g_active.c_str());
        }
    }
    if (changed) redraw(c, item);
    c->x[0] = changed ? 1 : 0;
}
void step_next(::Ctx* c) { step(c, 1); }
void step_prev(::Ctx* c) { step(c, -1); }

void on_saved_slot() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_hero_trusted = true;              // Continue / Delete: the name comes back from the slot's own save
    g_pending = kPendNone;
    g_load_slot.clear();
    back_to_saved();
}
bool title_prompt(::Ctx* c, uint64_t item);
void continue_acall(::Ctx* c) {
    on_saved_slot();
    if (title_prompt(c, c->x[0])) return;
    pass(c, g_base + kContinueA);
}
void continue_new_acall(::Ctx* c) {
    on_saved_slot();
    pass(c, g_base + kContinueNewA);
}
void delete_acall(::Ctx* c) {
    on_saved_slot();
    pass(c, g_base + kDeleteA);
}
// New Game: the next free folder is in use from here on. Backing out leaves an empty folder that the next New Game takes again; Continue
// goes back to the slot before it. The folder starts empty, as the console's save does after Delete Save: each slot is a playthrough of its
// own. Up to 0.3.4 it got a copy of the Global file of the slot in use, which says which routes are done and that Part 2 is open, but none of
// the Route_* files: Part 2 then started with no route data and went back to the Strife Obelisk, and Part 1 showed no characters (#292).
// [fefw] new_game_global = true keeps that copy. Files left in the folder without a save are set aside first (<slot>.old-N).
void newgame_acall(::Ctx* c) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_pending = kPendNone;
        g_load_slot.clear();
        const std::string target = g_root.empty() ? g_active : next_free();
        if (target.empty()) {      // 000 to 999 all hold a save: New Game would play over one
            NXLOG_W(kTag, "New Game: every slot from 000 to 999 holds a save; delete one first");
            c->x[0] = 0;
            return;
        }
        g_hero_trusted = false;                          // the name in memory is the last playthrough's until shown otherwise
        g_hero_at_new_game = hero_in_memory();
        if (!g_root.empty()) {
            const stdfs::path src = dir_of(g_active), dst = dir_of(target);
            std::error_code ec;
            // Files left in a folder without a save (an earlier New Game backed out of, a save deleted by hand: Global, Chapter_*, Route_*,
            // note.txt, hero.txt) are not this game's: the folder is set aside whole as <slot>.old-N, and the new game starts empty.
            bool leftovers = false;
            for (stdfs::directory_iterator it(dst, ec), end; !ec && it != end; it.increment(ec)) leftovers = true;
            ec.clear();
            if (leftovers) {
                stdfs::path aside;
                for (int n = 1; n < 1000; ++n) {
                    aside = root_path() / (target + ".old-" + std::to_string(n));
                    if (!stdfs::exists(aside, ec)) break;
                }
                stdfs::rename(dst, aside, ec);
                if (ec) NXLOG_W(kTag, "New Game: slot %s holds files of an earlier game that cannot be set aside (%s)", target.c_str(), ec.message().c_str());
                else NXLOG_I(kTag, "New Game: slot %s held files of an earlier game, set aside as %s", target.c_str(), aside.filename().string().c_str());
                ec.clear();
            }
            stdfs::create_directories(dst, ec);
            if (ec) NXLOG_W(kTag, "cannot make slot %s (%s): the new game uses slot %s", target.c_str(), ec.message().c_str(), g_active.c_str());
            else if (target != g_active) {
                static const bool copy_global = config_get_bool("fefw", "new_game_global", false);
                if (copy_global && stdfs::exists(src / "Global", ec) && !stdfs::exists(dst / "Global", ec)) stdfs::copy_file(src / "Global", dst / "Global", ec);
                if (has_save(g_active)) g_before_new = g_active;
                set_active(target);
                NXLOG_I(kTag, "New Game: slot %s in use", target.c_str());
            }
            g_global_stale = true;      // a new game starts from the boot state, also in the slot already in use (after Delete Save)
        }
    }
    pass(c, g_base + kNewGameA);
}

// slot 6 of New Game: selectable with a save too (it goes to a folder of its own)
void newgame_decidable(::Ctx* c) {
    const uint64_t item = c->x[0];
    if (kind_of(item) == kNewGame && mem::is_mapped(item + 0x51, 1)) wr<uint8_t>(item + 0x51, 1);
    c->x[0] = 1;
}

// Save: a list first (ObeliskChamber_optmenu.cpp's pick list), with a Save tab and a Load tab.
//
// Save tab: the first free folder ("New Slot") and the slots. A on a row makes it where the next save goes and calls the game's own
// Save entry (0x188b880), whose prompt (game::menu::ReportDialog, 0x16da940(root)) comes up over the list. Yes saves there; No leaves
// everything as it was, and B on the list forgets the row.
//
// Load tab: the slots. A on a row calls what the title's Continue calls, 0x881540(root, &path, &function), with that slot's Auto file as
// the path ("vNNN/Auto", which the path hook reads as slot NNN whatever slot is in use) and the game's own function object (vtable
// 0x20c30e8, no state; its invoke makes the Continue prompt, 0x16daea0). The prompt's Yes and No are std::function objects with the
// vtables 0x20c7050 and 0x20c70d0: slot 6 of both (the invoke) points at a thunk here, so Yes first makes the slot the one in use and
// then runs the game's own Yes (0x16dd880: the pending load becomes the Auto file, 0x87e7e0(2, -1, 0); the menu ends, 0x65a7a0; the
// main sequence loads), and No only forgets the slot. The title's own Continue goes through the same two thunks with no slot set.
// When this build's prompt is not the one expected, a row loads on a second A instead, as before (load_direct).
const auto& kPendingLoad = g_build.saveslot.kPendingLoad;
const auto& kProcEnd = g_build.saveslot.kProcEnd;
const auto& kMainSeq = g_build.saveslot.kMainSeq;
const auto& kContinuePrompt = g_build.saveslot.kContinuePrompt;
const auto& kVtContinueFn = g_build.saveslot.kVtContinueFn;
const auto& kContinueFnInvoke = g_build.saveslot.kContinueFnInvoke;
const auto& kVtPromptYes = g_build.saveslot.kVtPromptYes;
const auto& kVtPromptNo = g_build.saveslot.kVtPromptNo;
const auto& kPromptYes = g_build.saveslot.kPromptYes;
// The + menu Save prompt's No, which is also its B (one function object for both: 0x878e20(root, "MID_Save_Save_Confirm", yes, no,
// cancel) gets the same one twice). It closes the report window and saves nothing.
const auto& kVtSaveNo = g_build.saveslot.kVtSaveNo;
const auto& kSaveNo = g_build.saveslot.kSaveNo;
constexpr int kFnInvoke = 6;
constexpr uint32_t kSeqLoad = 32, kPickRefused = 1, kPickDialog = 12, kPickRedraw = 13, kPickNothing = 0;
constexpr auto kLoadConfirm = std::chrono::seconds(6);
std::vector<std::string> g_rows;     // the Save tab's rows when the list was opened (main thread): the first free folder, then the slots
int g_load_rows = 0;                 // the Load tab's: the slots (g_rows without its first)
std::string g_row_active;
uint64_t g_save_item = 0;
int g_load_armed = -1;               // load_direct: the Load row that was pressed once
Clock::time_point g_load_armed_at;
bool g_load_ok = false;              // the functions a load needs are there
bool g_prompt_ok = false;            // and the game's Continue prompt can be used for it
uint64_t g_prompt_no = 0;            // the game's own "No"

int save_rows() { return static_cast<int>(g_rows.size()); }
bool is_load_row(int i) { return i >= save_rows(); }
// The slot behind a row: empty for a row that is not there.
std::string row_slot(int i) {
    const int at = is_load_row(i) ? i - save_rows() + 1 : i;      // the Load tab has no row for the free folder
    return at >= 0 && at < save_rows() && i < save_rows() + g_load_rows ? g_rows[static_cast<size_t>(at)] : std::string();
}
int row_page(int i) { return is_load_row(i) ? 1 : 0; }
void row_label(int i, char* out, size_t n) {
    const std::string slot = row_slot(i);
    if (slot.empty()) return;
    bool saved = true;
    if (i == 0) {
        std::lock_guard<std::mutex> lk(g_mu);
        saved = has_save(slot);
    }
    if (!saved) {
        std::snprintf(out, n, "New Slot");
        return;
    }
    std::string note;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        note = read_note(slot);
    }
    if (note.empty()) std::snprintf(out, n, "Slot %s%s", slot.c_str(), slot == g_row_active ? " (in use)" : "");
    else std::snprintf(out, n, "Slot %s%s: %s", slot.c_str(), slot == g_row_active ? "*" : "", utf8_cut(note, 28).c_str());
}
void row_value(int i, char* out, size_t n) {
    const std::string slot = row_slot(i);
    if (slot.empty()) return;
    if (is_load_row(i) && i == g_load_armed && Clock::now() - g_load_armed_at <= kLoadConfirm) {
        std::snprintf(out, n, "Press A again to load");
        return;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    if (has_save(slot)) std::snprintf(out, n, "%s", describe(slot).c_str());
    else std::snprintf(out, n, "Slot %s", slot.c_str());
}
void row_help(int i, char* out, size_t n) {
    const std::string slot = row_slot(i);
    if (slot.empty()) return;
    std::string when, note;
    bool saved = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        saved = has_save(slot);
        if (saved) describe(slot, &when), note = read_note(slot);
    }
    // One line each (Kai, Dec 3): the slot's note and date, what A does, and what it costs.
    std::string at = when.empty() ? std::string() : "Saved " + when + ".";
    if (saved && g_notes && services::swkbdui::prompt_enabled()) at = (note.empty() ? std::string() : "\"" + utf8_cut(note, 40) + "\"  ") + at + "  \xEE\x83\xA3 Note";
    if (!at.empty()) at += "\n";
    if (is_load_row(i)) std::snprintf(out, n, "%sLoads this slot.\nProgress since your last save is lost.", at.c_str());
    else if (!saved) std::snprintf(out, n, "Saves to a new slot.\nThe slot in use stays as it is.");
    else if (slot == g_row_active) std::snprintf(out, n, "%sSaves to the slot in use.", at.c_str());
    else std::snprintf(out, n, "%sSaves over this slot.\nIts old contents are kept in a .bak folder.", at.c_str());
}
// Y on a row with a save: the on-screen keyboard asks for the slot's note on its own thread (the game keeps running; the keyboard holds
// the input while it is open). OK writes it ("" removes it), cancel leaves it; the rows are drawn again.
void row_y(int i) {
    const std::string slot = row_slot(i);
    std::string initial;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (slot.empty() || !has_save(slot)) return;
        initial = read_note(slot);
    }
    if (!services::swkbdui::prompt_enabled()) {
        NXLOG_W(kTag, "note: there is no on-screen keyboard in this run; write %s/%s by hand", slot.c_str(), kNoteFile);
        return;
    }
    if (g_note_open.exchange(true)) return;
    services::swkbdui::Request r;
    r.title = "Fortune's Weave";
    r.header = "Note for slot " + slot;
    r.guide = "A name or note for this save";
    r.ok_text = "OK";
    r.initial = initial;
    r.max_len = static_cast<uint32_t>(kNoteMax);
    NXLOG_I(kTag, "note: the keyboard for slot %s", slot.c_str());
    std::thread([slot, r] {
        std::string text;
        const bool ok = services::swkbdui::ask(r, &text);
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (ok) {
                write_note(slot, clean_note(text));
                g_written_at = Clock::now();      // the rows are drawn again (rows_dirty)
            } else NXLOG_I(kTag, "note: cancelled, slot %s keeps its note", slot.c_str());
        }
        g_note_open = false;
    }).detach();
}

// The rows' values are read from the files: they are drawn again for a moment after the game wrote to the save.
bool rows_dirty() {
    std::lock_guard<std::mutex> lk(g_mu);
    return Clock::now() - g_written_at < std::chrono::seconds(3);
}
// The list closes after a save to another slot (apply_pending), once nothing is over it and the save's writes are 0.3 s past. Once.
bool rows_close() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_close_list || Clock::now() - g_written_at < std::chrono::milliseconds(300)) return false;
    g_close_list = false;
    NXLOG_I(kTag, "Save: saved to slot %s, the list closes (it opens again with its rows as they are now)", g_active.c_str());
    return true;
}
// B on the list, or on a prompt over it: a row picked for Load is forgotten, and one picked for Save unless the game is already saving
// (a B mashed while it saves, before its first file: the save would have gone to the slot in use). A Save prompt's No / B forgets the
// pick itself (save_no).
void rows_back() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_pending == kPendSave) {
        if (g_written_at >= g_pick_at || !save_idle()) {
            NXLOG_I(kTag, "Save: B while the game saves: slot %s stays picked", g_target.c_str());
        } else {
            NXLOG_I(kTag, "Save: cancelled, slot %s is not saved to", g_target.c_str());
            g_pending = kPendNone;
        }
    }
    g_load_slot.clear();
    prompt_drop();
}

// The + menu's root (the process the game's prompts are made under) from its Save entry.
uint64_t save_root() {
    uint64_t item_menu = 0, root = 0;
    if (!rd(g_save_item + 0x8, &item_menu) || !item_menu) return 0;
    return rd(item_menu + 0x98, &root) && root ? root : item_menu;
}
// The slot becomes the one in use and the game is asked to load its Auto file (what the Continue prompt's Yes does).
void load_now(::Ctx* c, const std::string& slot, uint64_t root, uint64_t seq) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_pending = kPendNone;
        g_before_new.clear();
        set_active(slot);
        NXLOG_I(kTag, "Load: slot %s in use, asking the main sequence for a load", slot.c_str());
    }
    call(c, g_base + kPendingLoad, {2, 0xffffffffull, 0});
    call(c, g_base + kProcEnd, {root});
    wr<uint32_t>(seq + 0x98, kSeqLoad);
}
// A on a Load row without the game's prompt: once to arm it, again within a few seconds to load.
uint32_t load_direct(::Ctx* c, int i, const std::string& slot) {
    const uint64_t root = save_root();
    uint64_t seq = 0;
    if (!root) return kPickRefused;
    if (g_load_armed != i || Clock::now() - g_load_armed_at > kLoadConfirm) {
        g_load_armed = i;
        g_load_armed_at = Clock::now();
        return kPickRedraw;
    }
    g_load_armed = -1;
    if (!rd(g_base + kMainSeq, &seq) || !seq || !mem::is_mapped(seq + 0x98, 4)) return kPickRefused;
    optmenu_release_help();
    load_now(c, slot, root, seq);
    return kPickNothing;
}
// A on a Load row: the game's Continue prompt for that slot's save.
uint32_t load_pick(::Ctx* c, int i) {
    const std::string slot = row_slot(i);
    if (slot.empty() || !g_load_ok) return kPickRefused;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_close_list || !has_save(slot)) return kPickRefused;
    }
    if (!g_prompt_ok) return load_direct(c, i, slot);
    const uint64_t root = save_root();
    if (!root) return kPickRefused;
    static char path[16];                 // static: the prompt may keep the pointers past this call
    static uint64_t view[2], fn[6];
    std::snprintf(path, sizeof path, "v%s/Auto", slot.c_str());
    view[0] = reinterpret_cast<uint64_t>(path), view[1] = std::strlen(path);
    fn[0] = g_base + kVtContinueFn, fn[4] = reinterpret_cast<uint64_t>(fn);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_pending = kPendNone;
        g_load_slot = slot;
        g_pick_at = Clock::now();
        prompt_drop();
        g_box_slot = slot;
        g_prompt_armed = slot != g_active;
        NXLOG_I(kTag, "Load: the game's Continue prompt for slot %s", slot.c_str());
    }
    call(c, g_base + kContinuePrompt, {root, reinterpret_cast<uint64_t>(view), reinterpret_cast<uint64_t>(fn)});
    return kPickDialog;
}
// A on the title's Continue: what the game's own ACall (0x16d4ae0) does, the Continue prompt for "000/Auto" (0x881540(root, &path, &fn),
// root = [item+8]'s +0x98 or [item+8] itself, the same function object, answer 12), but with the path "vNNN/Auto" (NNN the slot in use, so
// the same file) as the Load list does, so that the next "000/Auto" read is the box's and can get the copy. After left / right the slot in
// use is another playthrough than the one in memory, and the box came up empty (Kai, Dec 6). Yes and No are the game's own (no slot set:
// prompt_yes leaves the slot in use, prompt_no only drops the copy). False: not available, the game's own ACall runs.
bool title_prompt(::Ctx* c, uint64_t item) {
    static const bool save_files = config_get_bool("fefw", "save_prompt_files", true);
    if (!save_files || !g_prompt_ok || kind_of(item) != kContinue) return false;
    uint64_t item_menu = 0, root = 0;
    if (!rd(item + 0x8, &item_menu) || !item_menu) return false;
    if (!rd(item_menu + 0x98, &root) || !root) root = item_menu;
    static char path[16];                 // static: the prompt may keep the pointers past this call
    static uint64_t view[2], fn[6];
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_root.empty() || !has_save(g_active)) return false;
        std::snprintf(path, sizeof path, "v%s/Auto", g_active.c_str());
        g_pick_at = Clock::now();
        prompt_drop();
        g_box_slot = g_active;
        g_prompt_armed = true;
    }
    view[0] = reinterpret_cast<uint64_t>(path), view[1] = std::strlen(path);
    fn[0] = g_base + kVtContinueFn, fn[4] = reinterpret_cast<uint64_t>(fn);
    call(c, g_base + kContinuePrompt, {root, reinterpret_cast<uint64_t>(view), reinterpret_cast<uint64_t>(fn)});
    c->x[0] = kPickDialog;
    return true;
}
// Slot 6 of the Continue prompt's Yes: the slot the Load list asked about becomes the one in use, then the game's own Yes loads it.
void prompt_yes(::Ctx* c) {
    bool from_list = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        prompt_drop();
        if (!g_load_slot.empty() && has_save(g_load_slot)) {
            from_list = true;
            g_pending = kPendNone;
            g_before_new.clear();
            set_active(g_load_slot);
            g_hero_trusted = true;      // the name comes back from that slot's save
            NXLOG_I(kTag, "Load: yes, slot %s in use", g_load_slot.c_str());
        }
        g_load_slot.clear();
    }
    pass(c, g_base + kPromptYes);
    // On the world map the load the game just asked for waited until the slot list was closed by hand (seen on a PC): close it here.
    if (from_list) {
        const uint64_t answer = c->x[0];
        optmenu_release_help();
        optmenu_close_list(c);
        c->x[0] = answer;
    }
}
// No or B on the game's Save prompt: the save is cancelled, so the picked slot is forgotten. Without this the pick stayed armed (only
// B on the list itself cleared it), and an autosave or chapter save in the next half hour copied this playthrough over that slot.
void save_no(::Ctx* c) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_pending == kPendSave) NXLOG_I(kTag, "Save: no, slot %s is not saved to", g_target.c_str());
        g_pending = kPendNone;
        prompt_drop();
    }
    pass(c, g_base + kSaveNo);
}
void prompt_no(::Ctx* c) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        prompt_drop();
        if (!g_load_slot.empty()) NXLOG_I(kTag, "Load: no, slot %s stays as it is", g_load_slot.c_str());
        g_load_slot.clear();
    }
    pass(c, g_prompt_no);
}
// A on a Save row: the next save goes to that slot, and the game's own Save entry brings its prompt.
uint32_t row_pick(::Ctx* c, int i) {
    if (is_load_row(i)) return load_pick(c, i);
    const std::string slot = row_slot(i);
    if (slot.empty() || !g_save_item || kind_of(g_save_item) != kSave) return kPickRefused;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_close_list) return kPickRefused;      // the rows are out of date until the list opens again
        g_load_slot.clear();
        g_target = slot;
        g_pending = kPendSave;
        g_deadline = Clock::now() + kPrompt;      // the game's prompt may stay up for a while
        g_pick_at = Clock::now();
        prompt_drop();
        g_box_slot = g_target;
        g_prompt_armed = g_target != g_active;
        NXLOG_I(kTag, "Save: slot %s picked, the game's save prompt follows", g_target.c_str());
    }
    const uint32_t answer = static_cast<uint32_t>(call(c, g_base + kSaveA, {g_save_item}));
    if (answer != kPickDialog) {      // the game did not ask (it answered something else): nothing is armed
        std::lock_guard<std::mutex> lk(g_mu);
        g_pending = kPendNone;
        prompt_drop();
        NXLOG_I(kTag, "Save: the game's Save entry answered %u, no prompt", answer);
    }
    return answer;
}
void save_acall(::Ctx* c) {
    const uint64_t item = c->x[0];
    uint8_t ready = 0;
    bool known = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        known = !g_root.empty();
        g_pending = kPendNone;
        g_load_slot.clear();
        if (known) {
            g_rows = scan();
            g_load_rows = static_cast<int>(g_rows.size());
            g_rows.insert(g_rows.begin(), next_free());
            g_row_active = g_active;
            g_new_row = g_rows.front();
            g_close_list = false;
        }
    }
    if (known && rd(item + 0x52, &ready) && ready == 1) {
        OptList list;
        list.pages = g_load_ok && g_load_rows > 0 ? 2 : 1;
        list.titles[0] = "Save";
        list.titles[1] = "Load";
        list.count = save_rows() + (list.pages == 2 ? g_load_rows : 0);
        if (list.pages == 1) g_load_rows = 0;
        list.page = row_page;
        list.label = row_label;
        list.value = row_value;
        list.help = row_help;
        list.pick = row_pick;
        list.back = rows_back;
        list.dirty = rows_dirty;
        list.close = rows_close;
        if (g_notes) list.y = row_y;
        g_save_item = item;
        g_load_armed = -1;
        if (optmenu_open_list(c, item, list)) {
            c->x[0] = kOpened;
            return;
        }
    }
    pass(c, g_base + kSaveA);
}

bool slot_is(uint64_t vt, int slot, uint64_t fn) {
    uint64_t v = 0;
    return rd(g_base + vt + static_cast<uint64_t>(slot) * 8, &v) && v == g_base + fn;
}
void patch(uint64_t vt, int slot, uint64_t thunk) {
    const uint64_t at = g_base + vt + static_cast<uint64_t>(slot) * 8;
    mem::protect(at & ~0xfffull, 0x1000, mem::Prot::RW);
    wr<uint64_t>(at, thunk);
}
}  // namespace

bool saveslot_dir(std::string* out) {
    // never waits: the path hook can hold the lock for a while (a save to another slot copies a whole folder under it)
    std::unique_lock<std::mutex> lk(g_mu, std::try_to_lock);
    if (!lk.owns_lock()) return false;
    out->clear();
    if (!g_on || g_root.empty()) return true;
    const std::u8string u = dir_of(g_active).u8string();
    out->assign(u.begin(), u.end());
    return true;
}
std::string saveslot_route_name(const std::string& code) { return route_name(code); }
uint64_t saveslot_writes() { return g_writes.load(std::memory_order_relaxed); }
std::string saveslot_save_to_for_tests(const std::string& root, const std::string& active, const std::string& target) {
    if (!config_file_path().empty()) return {};   // set_active writes [fefw] save_slot: never into an ini a test left loaded
    std::lock_guard<std::mutex> lk(g_mu);
    const Pending pending0 = g_pending;
    const std::string root0 = g_root, active0 = g_active, target0 = g_target;
    const Clock::time_point deadline0 = g_deadline;
    const bool close0 = g_close_list, stale0 = g_global_stale.load(), had0 = g_had_save;
    g_root = root;
    g_active = active;
    g_target = target;
    g_pending = kPendSave;
    g_deadline = Clock::now() + std::chrono::minutes(1);
    apply_pending();
    const std::string landed = g_active;
    g_root = root0, g_active = active0, g_target = target0, g_deadline = deadline0, g_pending = pending0;
    g_close_list = close0, g_global_stale = stale0, g_had_save = had0, g_cache_ok = false;
    return landed;
}
bool saveslot_header(const std::string& file, SaveHeader* out) {
    const SaveInfo v = read_info(stdfs::path(std::u8string(file.begin(), file.end())));
    if (!v.ok) return false;
    out->route = v.route, out->part = v.part, out->chapter = v.chapter, out->hours = v.hours, out->minutes = v.minutes;
    return true;
}

void saveslot_install(uint64_t base) {
    g_base = base;
    g_on = config_get_bool("fefw", "save_slots", true);
    if (!g_on) return;
    const std::string slot = config_get_str("fefw", "save_slot", "000");
    if (slot_name(slot)) g_active = slot;
    g_notes = config_get_bool("fefw", "save_notes", true);
    services::set_save_path_hook(&path_hook);      // before the game mounts its save data
}

// ---- Global follows the slot ([fefw] reread_global) --------------------------------------------------------------------------------------
// The game reads its Global file (the Extra option and flags, what Continue loads) into memory once, at boot (the main sequence's first
// step, 0x664a00, the only caller of the save process's reload step 0x882940); Continue, Load, New Game and Return to Title don't read it
// again. With slots, the boot slot's Global then stayed in memory after a switch and went into the next save of another playthrough, so
// one slot's Extra settings carried into another (Kai, Dec 6: Extra settings are per slot, like a save of their own).
// After the slot in use changes to another playthrough, Global is read again from it as that reload step does: the save read (0x87f800,
// "000/Global" into GameSaveData+0x1d0; it queues to the SAVE_Worker thread and yields until the queue is empty, so it runs on main,
// never on the worker or in the path hook), then the stream begin, the Global reader and the stream end. Without a Global file the boot
// state is put back: the Extra option's default (0x9264c0, as boot and character creation do), the pending-load kind 0 and the flags
// {0, valid, 0}. Only while no save or load runs: the mount count [0x21a68e0] and the save queue's pending count are both 0 (the read
// shares GameSaveData+0x1d0 with every save). Addresses read from main of update 131072 (Dec 6).
const auto& kSaveMounts = g_build.saveslot.kSaveMounts;
const auto& kSaveTaskVar = g_build.saveslot.kSaveTaskVar;
const auto& kGameSaveData = g_build.saveslot.kGameSaveData;
const auto& kGlobalObj = g_build.saveslot.kGlobalObj;
const auto& kSaveReadFile = g_build.saveslot.kSaveReadFile;
const auto& kStreamBegin = g_build.saveslot.kStreamBegin;
const auto& kGlobalRead = g_build.saveslot.kGlobalRead;
const auto& kStreamEnd = g_build.saveslot.kStreamEnd;
const auto& kExtraDefaults = g_build.saveslot.kExtraDefaults;
constexpr uint64_t kTaskPending = 0x324, kGsdGlobalBuf = 0x1d0;
bool save_idle() {
    uint32_t mounts = 1, pending = 1;
    uint64_t o = 0, task = 0;
    return rd(g_base + kSaveMounts, &mounts) && mounts == 0 && rd(g_base + kSaveTaskVar, &o) && rd(o, &task) && rd(task + kTaskPending, &pending) &&
           pending == 0;
}
void global_frame() {
    if (!g_global_stale || !save_idle()) return;      // nothing to read, or next frame
    ::Ctx* c = kernel::current_ctx();
    uint64_t gsd = 0, obj = 0;
    if (!c || !rd(g_base + kGameSaveData, &gsd) || !gsd || !rd(g_base + kGlobalObj, &obj) || !obj || !mem::is_mapped(obj, 8)) return;
    if (!g_global_stale.exchange(false)) return;
    std::string slot;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        slot = g_active;
    }
    static char kPath[] = "000/Global";     // writable, as load_pick's path
    static uint64_t view[2];
    static uint32_t zero = 0;
    view[0] = reinterpret_cast<uint64_t>(kPath), view[1] = sizeof kPath - 1;
    const uint64_t buf = gsd + kGsdGlobalBuf;
    if (call(c, g_base + kSaveReadFile, {reinterpret_cast<uint64_t>(view), buf}) & 1) {
        zero = 0;
        call(c, g_base + kStreamBegin, {buf, reinterpret_cast<uint64_t>(&zero)});
        call(c, g_base + kGlobalRead, {buf});
        call(c, g_base + kStreamEnd, {buf, 0});
        NXLOG_I(kTag, "Global of slot %s read into the game", slot.c_str());
    } else {
        call(c, g_base + kExtraDefaults, {});
        wr<uint8_t>(gsd + 0, 0), wr<uint32_t>(gsd + 4, 0);      // +0 is a byte (the game's strb)
        wr<uint8_t>(obj + 0, 0), wr<uint8_t>(obj + 1, 1), wr<uint32_t>(obj + 4, 0);
        NXLOG_I(kTag, "slot %s has no Global: the game's Global is back to its boot state", slot.c_str());
    }
}

// Main thread, once per frame: hooks the entries once the game's data is there and is the build the addresses are for.
void saveslot_frame() {
    if (g_hooked && g_tc_ok) title_continue_frame();
    if (g_hooked && g_global_ok) global_frame();
    if (g_hooked || g_failed || !g_on || !g_base) return;
    uint64_t probe = 0;
    if (!rd(g_base + kVtContinue + kSlotACall * 8, &probe) || !probe) return;
    bool ok = slot_is(kVtContinue, kSlotACall, kContinueA) && slot_is(kVtNewGame, kSlotACall, kNewGameA) && slot_is(kVtDelete, kSlotACall, kDeleteA) &&
              slot_is(kVtContinueNew, kSlotACall, kContinueNewA) && slot_is(kVtNewGame, kSlotDecidable, kBaseDecidable);
    for (uint64_t vt : {kVtContinue, kVtDelete}) ok = ok && slot_is(vt, kSlotNext, kBaseNext) && slot_is(vt, kSlotPrev, kBasePrev);
    for (uint64_t vt : {kVtContinue, kVtNewGame, kVtDelete, kVtSave[0], kVtSave[1], kVtSave[2]}) {
        uint64_t redraw_fn = 0;
        ok = ok && slot_is(vt, kSlotText, kGetText) && rd(g_base + vt + kSlotRedraw * 8, &redraw_fn) && fn_lookup(redraw_fn);
    }
    for (uint64_t vt : kVtSave) ok = ok && slot_is(vt, kSlotACall, kSaveA);
    for (uint64_t f : {kGetText, kContinueA, kNewGameA, kDeleteA, kSaveA, kContinueNewA}) ok = ok && fn_lookup(g_base + f);
    if (!ok) {
        g_failed = true;
        NXLOG_W(kTag, "this build's title and Save entries are not the ones this was written for: the slot is [fefw] save_slot only");
        return;
    }
    const uint64_t text = hle_register("fefw.saveslot.text", get_text);
    for (uint64_t vt : {kVtContinue, kVtNewGame, kVtDelete, kVtSave[0], kVtSave[1], kVtSave[2]}) patch(vt, kSlotText, text);
    const uint64_t next = hle_register("fefw.saveslot.next", step_next), prev = hle_register("fefw.saveslot.prev", step_prev);
    for (uint64_t vt : {kVtContinue, kVtDelete}) {
        patch(vt, kSlotNext, next);
        patch(vt, kSlotPrev, prev);
    }
    patch(kVtContinue, kSlotACall, hle_register("fefw.saveslot.continue", continue_acall));
    patch(kVtNewGame, kSlotACall, hle_register("fefw.saveslot.newgame", newgame_acall));
    patch(kVtNewGame, kSlotDecidable, hle_register("fefw.saveslot.newgame_decidable", newgame_decidable));
    patch(kVtDelete, kSlotACall, hle_register("fefw.saveslot.delete", delete_acall));
    patch(kVtContinueNew, kSlotACall, hle_register("fefw.saveslot.continue_new", continue_new_acall));
    const uint64_t save = hle_register("fefw.saveslot.save", save_acall);
    for (uint64_t vt : kVtSave) patch(vt, kSlotACall, save);
    uint64_t seq_slot = 0;
    g_load_ok = fn_lookup(g_base + kPendingLoad) && fn_lookup(g_base + kProcEnd) && rd(g_base + kMainSeq, &seq_slot);
    if (!g_load_ok) NXLOG_W(kTag, "the functions a load needs are not where they were expected: the Save list has no Load tab");
    // the game's Continue prompt for the Load tab: its Yes and No go through here
    g_prompt_ok = g_load_ok && fn_lookup(g_base + kContinuePrompt) && slot_is(kVtContinueFn, kFnInvoke, kContinueFnInvoke) &&
                  slot_is(kVtPromptYes, kFnInvoke, kPromptYes) && rd(g_base + kVtPromptNo + kFnInvoke * 8, &g_prompt_no) && fn_lookup(g_prompt_no);
    if (g_prompt_ok) {
        patch(kVtPromptYes, kFnInvoke, hle_register("fefw.saveslot.prompt_yes", prompt_yes));
        patch(kVtPromptNo, kFnInvoke, hle_register("fefw.saveslot.prompt_no", prompt_no));
    } else if (g_load_ok) NXLOG_W(kTag, "the game's Continue prompt is not where it was expected: a Load row loads on a second A");
    if (slot_is(kVtSaveNo, kFnInvoke, kSaveNo) && fn_lookup(g_base + kSaveNo))
        patch(kVtSaveNo, kFnInvoke, hle_register("fefw.saveslot.save_no", save_no));
    else
        NXLOG_W(kTag, "the Save prompt's No is not where it was expected: a slot picked for Save stays picked after No until B on the list");
    g_global_ok = config_get_bool("fefw", "reread_global", true);
    for (uint64_t f : {kSaveReadFile, kStreamBegin, kGlobalRead, kStreamEnd, kExtraDefaults}) g_global_ok = g_global_ok && fn_lookup(g_base + f);
    if (!g_global_ok) NXLOG_I(kTag, "Global is not read again when the slot changes ([fefw] reread_global off, or the reader is not where expected)");
    g_tc_ok = fn_lookup(g_base + kSetCurrent);
    if (!g_tc_ok) NXLOG_W(kTag, "the menu's SetCurrent is not where it was expected: the title's cursor starts on the first entry");
    g_hooked = true;
    NXLOG_I(kTag, "save slots hooked: Continue, New Game, Delete Save and Save choose the folder ([fefw] save_slots)");
}
}  // namespace nxrt::games::ObeliskChamber
