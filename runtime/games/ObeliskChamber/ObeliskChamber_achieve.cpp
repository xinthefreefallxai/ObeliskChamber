// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: achievements in RecompLauncher ([fefw] achievements, default on).
//
// Uses Recomp Achievements by Ripalda (github.com/elripalda/RecompAchievements, runtime/third_party/recomp_achievements; its own license,
// which lets open-source games use it under their own licence; rcheevos and cJSON inside it are MIT). The library talks to RecompLauncher
// over the pipe named in RL_SESSION, which RecompLauncher sets when it starts the game (through our launcher's --play). Started any other
// way, every call returns at once and nothing is sent. RL_ACH_TEST=<list.json> runs the library's Test Mode instead: every event is written
// to rl_achievements_test.log with its achievement's title.
//
// The runtime only sends event names; the list on RecompLauncher's side maps them to achievements, points and titles. This file sends the
// story events read from the save's own files (the slot in use, ObeliskChamber_saveslot.cpp), and (below) events from the game's variables:
//   Chapter_<route>_<part>_<chapter>    the game writes one per chapter it saves in (Chapter_Kai_1_6: Cai's path, Part 1, chapter 6)
//   part1_start                         a Part 1 chapter file of any of the four lords' routes
//   part1_clear_<lord>                  a chapter file of that lord's route in Part 2 or later (the first one marks the end of their Part 1)
//   part2_start, part3_start            a chapter file of Part 2 / Part 3
//   all_paths                           part1_clear_ of all four lords
//   hours_100                           Auto's header says 100 hours or more
// Route codes (the game's own short names, as the save's file names use them): Kai = Cai, Dit = Dietrich, Seo = Theodora, Led = Leda.
// Ism (the hero) is the prologue's. The now-playing line comes from the newest chapter file (the route named as the game names it, read from
// its RomFS by ObeliskChamber_saveslot.cpp, so no text of the game is kept here) and Auto's play time.
//
// Only when RecompLauncher started the game (RL_SESSION) or Test Mode is on (RL_ACH_TEST): otherwise nothing here runs, not even a look at
// the save folder. When the slot in use changes (left / right on the title, a Load, New Game), what that slot holds is noted, not sent: a
// slot only looked at on the title is not a load. At the game's first write to the slot after that (the player is playing it), what it held
// is sent as "earlier" after rl_ach_save_loaded (RecompLauncher keeps those, never as Ranked), and a chapter file that was not in it is sent
// live. The files are looked at a few seconds after each write, when the journalled save has committed them, and again later; never every
// frame. Needs [fefw] save_slots (default on): without it the save folder is not known here and only the library itself runs.
//
// The rest come from the game's own variables, read once a second from the game state (g_build.saveslot.kGameState, main offset per build):
// the game keeps its flags and Notable Deeds counters in a table of named variables, a libc++ unordered_map<u64, variable*> keyed by the
// 64-bit FNV-1 hash of the name. Only those hashes are kept here, with our own labels (no text of the game); the lookup reads the map the way
// the game's own find does and never calls the game. Read from main of update 131072, the same layout and offsets in 1.2.0 (Dec 20 2026):
//   part1_clear_<lord>          the game's Part 1 clear flag for that lord (as it turns on; the save-file rule above stays for old saves)
//   beat_game                   the Part 3 (final) clear flag
//   beat_game_hard / _classic / _hard_classic: read as the final clear flag turns on: the lowest difficulty used since the part began
//                               (min of the current difficulty and the part's starting one: what the game's own clear record stores, so a
//                               run lowered to Normal partway counts as Normal) and the mode chosen at New Game (1 = Classic). Not when the
//                               game's Part 2 skip flag is set (the game keeps no clear record then). Already in a loaded save: the game's
//                               clear record (best difficulty of the Part 3 route) and the mode.
//   paralogue_<hero>, _all      the game's per-paralogue clear flags
//   <deed>_<n>                  Notable Deeds counters crossing our thresholds (kDeeds); rewind_first from the rewind record
//   salvation_25                the in-battle support counter (the one the game's support salvation deed counts)
//   repair_region               a Part 3 region's repair counter reaching its number of places (kRegions)
//   skill_s                     any unit in the player's army (or resting) with a skill level at S or above (unit skill bytes)
//   deeds_50, deeds_all         Notable Deed tiers earned (each tier's status variable; kDeedTiers), looked at every 10 s
//   recruit_all_<lord>          in that lord's Part 1, everyone in kCompanies for the route has joined (in the army, resting, or fallen)
//   chapter_no_loss             a chapter of Part 1 or later watched from its start in which none of the player's units fell (a rewind
//                               past the fall takes it back); cleared = the chapter number going up on the route, or the part
//   chapter_no_rewind_hard      a Part 3 chapter watched the same way, the rewind record unchanged, on Hard or Lunatic
//   part1_hard_no_rewind        Part 1 ending (part 1 -> 2) on Hard or Lunatic with the rewind record what it was when Part 1 began (kept
//                               beside the slot folders in rl_achievements_part1.txt, per playthrough id), or still 0
// Boards (seconds / score, as the list says): 1-4 a lord's Part 1 time (play time, whole minutes, in their first Part 2 chapter file's header,
// when that file first appears in play), 5 the foes counter at each chapter cleared in play.
// A counter changed on a map can go back with a rewind; an event once sent stays sent. When the game state's variable table or playthrough
// id changes (a load, New Game, Global re-read for another slot), what is already true is sent as earlier (after rl_ach_save_loaded); only
// what becomes true after that is sent live. More than kBurst new at once also counts as a load.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "ObeliskChamber_game.h"

#include "ObeliskChamber_build.h"

#include "nxrt/config.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"

#include "rl_achievements.h"

namespace nxrt::games::ObeliskChamber {

namespace {
namespace stdfs = std::filesystem;
using Clock = std::chrono::steady_clock;
constexpr const char* kTag = "fefw.achieve";
constexpr auto kLookAfter = std::chrono::seconds(3);      // after a write: the commit renames the files into the folder
constexpr auto kLookAgain = std::chrono::seconds(20);     // and once more, for a commit that came late

struct Lord {
    const char* code;   // in the save's file names
    const char* key;    // in the event names
};
constexpr Lord kLords[] = {{"Kai", "cai"}, {"Dit", "dietrich"}, {"Seo", "theodora"}, {"Led", "leda"}};

bool g_on = false;
bool g_noted_no_dir = false;
std::string g_dir;                       // the slot folder in use
std::set<std::string> g_held;            // the events that folder showed when it came into use (sent as earlier once it is played)
bool g_held_sent = false;
std::set<std::string> g_earlier, g_live;  // sent this session
uint64_t g_writes_seen = 0;
Clock::time_point g_dir_at{}, g_look_at{}, g_look_again_at{};
bool g_look = false, g_look_again = false;

struct Chapter {
    std::string code;
    int part = 0, chapter = 0;
    stdfs::file_time_type when{};
};

// "Chapter_Kai_1_6" -> Kai, 1, 6
bool parse_chapter(const std::string& name, Chapter* out) {
    char code[16] = {};
    int part = 0, chapter = 0;
    char tail = 0;
    if (std::sscanf(name.c_str(), "Chapter_%15[A-Za-z]_%d_%d%c", code, &part, &chapter, &tail) != 3) return false;
    out->code = code, out->part = part, out->chapter = chapter;
    return true;
}

const Lord* lord_of(const std::string& code) {
    for (const Lord& l : kLords)
        if (code == l.code) return &l;
    return nullptr;
}

std::string utf8(const stdfs::path& p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

// The events a slot's files show, and the now-playing line.
std::set<std::string> events_of(const std::string& dir, std::string* presence) {
    std::set<std::string> ev;
    std::error_code ec;
    const stdfs::path root(std::u8string(dir.begin(), dir.end()));
    std::vector<Chapter> chapters;
    for (stdfs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = utf8(it->path().filename());
        Chapter c;
        if (!parse_chapter(name, &c)) continue;
        c.when = it->last_write_time(ec);
        chapters.push_back(c);
    }
    bool cleared[4] = {};
    for (const Chapter& c : chapters) {
        const Lord* l = lord_of(c.code);
        if (c.part == 2) ev.insert("part2_start");
        if (c.part == 3) ev.insert("part3_start");
        if (!l) continue;
        if (c.part == 1) ev.insert("part1_start");
        if (c.part >= 2) {
            ev.insert(std::string("part1_clear_") + l->key);
            cleared[l - kLords] = true;
        }
    }
    if (std::all_of(std::begin(cleared), std::end(cleared), [](bool b) { return b; })) ev.insert("all_paths");

    SaveHeader auto_h;
    const bool have_auto = saveslot_header(utf8(root / "Auto"), &auto_h);
    if (have_auto && auto_h.hours >= 100) ev.insert("hours_100");

    if (presence) {
        presence->clear();
        const auto newest = std::max_element(chapters.begin(), chapters.end(), [](const Chapter& a, const Chapter& b) { return a.when < b.when; });
        if (newest != chapters.end()) {
            char buf[96];
            const Lord* l = lord_of(newest->code);
            if (newest->part == 0) std::snprintf(buf, sizeof buf, "Prologue");
            else if (l) std::snprintf(buf, sizeof buf, "%s, Part %d chapter %d", saveslot_route_name(newest->code).c_str(), newest->part, newest->chapter);
            else std::snprintf(buf, sizeof buf, "Part %d chapter %d", newest->part, newest->chapter);
            *presence = buf;
            if (have_auto) {
                std::snprintf(buf, sizeof buf, ", %d:%02d played", auto_h.hours, auto_h.minutes);
                *presence += buf;
            }
        }
    }
    return ev;
}

void send(const std::string& name, bool earlier) {
    // an event sent as earlier can still go live later (the library: "firing it again live later moves it up"), never the other way
    if (!(earlier ? g_earlier : g_live).insert(name).second || (earlier && g_live.count(name))) return;
    if (earlier) rl_ach_event_earlier(name.c_str());
    else rl_ach_event(name.c_str());
    NXLOG_I(kTag, "achievement event %s%s", name.c_str(), earlier ? " (already in the save)" : "");
}

// After a write to the slot in use: what it held goes out as earlier (once), anything new goes out live.
// The play time (seconds) in the header of a lord's first Part 2 chapter file: when their Part 1 ended. -1: none.
int part1_seconds(const std::string& dir, const Lord& l) {
    std::error_code ec;
    const stdfs::path root(std::u8string(dir.begin(), dir.end()));
    int best = -1;
    stdfs::path file;
    for (stdfs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        Chapter c;
        if (!parse_chapter(utf8(it->path().filename()), &c) || c.code != l.code || c.part != 2) continue;
        if (best < 0 || c.chapter < best) best = c.chapter, file = it->path();
    }
    SaveHeader h;
    if (best < 0 || !saveslot_header(utf8(file), &h)) return -1;
    return h.hours * 3600 + h.minutes * 60;
}

std::set<std::string> g_boarded;   // Part 1 times sent this session

// After a write to the slot in use: what it held goes out as earlier (once), anything new goes out live. A lord's Part 1 that ends in
// play (not already in the slot) also posts its time to that lord's board (boards 1-4, kLords order; minutes, as the header keeps them).
void look() {
    if (!g_held_sent) {
        g_held_sent = true;
        rl_ach_save_loaded();
        for (const std::string& e : g_held) send(e, true);
    }
    std::string presence;
    for (const std::string& e : events_of(g_dir, &presence)) {
        if (g_held.count(e)) continue;
        send(e, false);
        for (size_t i = 0; i < 4; ++i) {
            if (e != std::string("part1_clear_") + kLords[i].key || g_boarded.count(e)) continue;
            const int secs = part1_seconds(g_dir, kLords[i]);
            if (secs > 0) {
                g_boarded.insert(e);
                rl_ach_lboard(static_cast<uint32_t>(i + 1), secs);
                NXLOG_I(kTag, "leaderboard %zu: Part 1 time %d s", i + 1, secs);
            }
        }
    }
    if (!presence.empty()) rl_ach_presence(presence.c_str());
}

// ---- the game's variables -----------------------------------------------------------------------------------------------------------------
uint64_t g_base = 0;
constexpr auto kMemEvery = std::chrono::seconds(1);
constexpr size_t kBurst = 4;          // more new events than this in one look: a load, not play
// Game state fields (same in 131072 and 1.2.0)
constexpr uint64_t kGsPlayId = 0x08;      // u32 playthrough id
constexpr uint64_t kGsMode = 0x0c;        // u8: 0 Casual, 1 Classic
constexpr uint64_t kGsDiff = 0x0d;        // u8: 0 Normal, 1 Hard, 2 Lunatic
constexpr uint64_t kGsDiffStart = 0x0e;   // u8: difficulty when the part began
constexpr uint64_t kGsRoute = 0x0f;       // u8: the route being played
constexpr uint64_t kGsPart = 0x3c;        // s32
constexpr uint64_t kGsChapter = 0x40;     // s32
constexpr uint64_t kGsVars = 0x30;        // variable table
constexpr uint64_t kGsRecords = 0xb0;     // clear records
// Clear records: one entry per route, 0xd8 apart; best difficulty of a cleared part other than Part 2 (3 = none). The final clear's record
// is taken to be route 9's (inferred from the record code; only used for a save that already had the final clear when loaded).
constexpr uint64_t kRecStride = 0xd8, kRecBest = 0x1b8, kRecFinalRoute = 9;
constexpr uint8_t kRecNone = 3;
// The variable map (libc++ unordered_map): buckets, bucket count, size; node: next, cached hash, key, variable*; variable: s32 value.
constexpr uint64_t kMapBuckets = 0x08, kMapCount = 0x10, kMapSize = 0x20;
constexpr uint64_t kNodeNext = 0x00, kNodeHash = 0x08, kNodeKey = 0x10, kNodeVar = 0x18, kVarValue = 0x20;

template <class T> bool rd(uint64_t a, T* out) {
    if (!a || !mem::is_mapped(a, sizeof(T))) return false;
    std::memcpy(out, reinterpret_cast<const void*>(a), sizeof(T));
    return true;
}

// Variable hashes: FNV-1 64 (multiply, then xor) of the name's UTF-8 bytes, as the game's lookup uses. Labels are ours.
constexpr uint64_t kPart1Clear[4] = {0x33f552ae23e2b012, 0xad024be995d9ab10, 0x40de8cee2e7a5e76, 0xb93b88b6aa2d1b0b};   // kLords order
constexpr uint64_t kPart3Clear = 0xe59acf3f155de609;
constexpr uint64_t kPart2Skip = 0x37bd5d2512b70449;
constexpr uint64_t kRewinds = 0x627ecba7f37fa16c;   // the rewind record (Fortuna's Blessing uses)
constexpr uint64_t kFoes = 0x98e4bd2050126cb8;      // foes defeated (also board 5)
// The unit pool (g_build.achieve.kUnitPool): units at +0x38, 250 of 0x8b0 bytes; a unit's person (0: empty slot), flags (bit 3: fallen) and
// force node (its force type at +0x10, 0 = the player's; the nodes sit in the pool object at +0x87be0, 10 of 24 bytes).
constexpr uint64_t kPoolUnits = 0x38, kPoolForces = 0x87be0;
constexpr size_t kUnits = 250, kUnitSize = 0x8b0, kForces = 10, kForceSize = 24;
constexpr uint64_t kUnitPerson = 0x188, kUnitFlags = 0x1a0, kUnitForce = 0x1b8, kForceType = 0x10;
constexpr uint8_t kUnitFallen = 0x08;
struct Flag {
    uint64_t hash;
    const char* event;
};
constexpr Flag kParalogues[] = {
    {0x935a0df04caad4f5, "paralogue_cai"},      {0xe8be90424f7c0997, "paralogue_dietrich"}, {0xdfc142531a1458c9, "paralogue_theodora"},
    {0x4b3a77760a3798e2, "paralogue_leda"},     {0x8d030298234bbfc8, "paralogue_bertrand"}, {0x2013c3752ebb5e79, "paralogue_talimun"},
    {0xa8328e8c57ca9c29, "paralogue_orchel"},   {0x59f32fbcf58ae278, "paralogue_anatolia"},
    {0x146f166995648c59, "paralogue_anna"},     // the ninth hero's paralogue, which our list files as Anna's
};
struct Deed {
    uint64_t hash;
    int32_t at_least;
    const char* event;
};
constexpr Deed kDeeds[] = {
    {0x98e4bd2050126cb8, 100, "foes_100"},     {0x98e4bd2050126cb8, 1000, "foes_1000"},  {0xf9e9b0c81be28238, 100, "undead_100"},
    {0xae2de25d9bd7c8ca, 50, "beasts_50"},     {0x0d602c8de997585d, 100, "crits_100"},   {0x911feb106614ae03, 200, "avoid_200"},
    {0x2b7481e2f222c6fe, 100, "links_100"},    {0x7af74daad423a64f, 50, "blaze_50"},     {0x93b195c9444e1de9, 25, "gambit_25"},
    {0x4d29460ac989a067, 25, "skirmish_25"},   {0x49406f41c449c893, 25, "clash_25"},     {0x7ad0be656e05ea11, 10, "support_c_10"},
    {0x27328bd201aca43b, 1, "support_a_1"},    {0x27328bd201aca43b, 10, "support_a_10"}, {0xa6e562d523a7a96e, 50, "gifts_50"},
    {0x8749a7c6a0b99107, 100, "searches_100"}, {0x042cf71216f518a2, 25, "rare_25"},      {0xff66e516c2f3210d, 200, "ore_200"},
    {0xeab44f27730acddc, 10, "feasts_10"},     {0x6b85a3f7e7d753ab, 20, "perform_20"},   {0x75cf93712f6582a3, 10, "exams_10"},
    {0xe0b74c36cf31971f, 10, "dungeons_10"},   {0x627ecba7f37fa16c, 1, "rewind_first"},  {0xe63a21e08a922825, 25, "salvation_25"},
};

// Part 3 repairs: each region's repair counter and how many places it has (the game's own deed target for it). repair_region: any one
// region complete.
struct Region {
    uint64_t hash;
    int32_t places;
};
constexpr Region kRegions[] = {
    {0x5130966f58c434de, 3}, {0x43839855c452ba0c, 4}, {0xdeef8e6358f4877f, 3}, {0xb3e2f27e198d15a5, 4}, {0x9946aba02fda91cd, 5},
    {0x45d2494172176b4f, 6}, {0x426b0b96e111d5c7, 1}, {0xbdaef69ea6cf52bf, 4}, {0x58e12fd6920322ce, 4}, {0xb0dee2caf69a3c85, 3},
    {0x825ed85c08f4fec3, 5}, {0x796a62ac7abd16ba, 3}, {0xdd7d237f505f1c4a, 1}, {0x574eebbc8686b65a, 1},
};

// Notable Deeds: every tier of every deed has its own status variable (0 not earned, 1 earned, 2 claimed), 418 in the base game's deed
// list (read from its RomFS; an update that adds deeds isn't covered: only tiers found in the table count, and deeds_all needs them all).
constexpr uint64_t kDeedTiers[] = {
    0xc3699182ccc4bad6, 0x9de8820eb2da48d6, 0x9de8820eb2da48d5, 0x9de8820eb2da48d4, 0x9de8820eb2da48d3, 0x9de8820eb2da48d2,
    0x9de8820eb2da48d1, 0x9de8820eb2da48d0, 0x9de8820eb2da48df, 0x98442e21cb038130, 0x1d204f74a17dab8c, 0x1d204f74a17dab8f,
    0x1d204f74a17dab8e, 0x1d204f74a17dab89, 0x1d204f74a17dab88, 0x1d204f74a17dab8b, 0x1d204f74a17dab8a, 0x1d204f74a17dab85,
    0x1d204f74a17dab84, 0x6664c50c5ed7a67b, 0x2abca3c3b61f588b, 0x2abca3c3b61f5888, 0x2abca3c3b61f5889, 0x2abca3c3b61f588e,
    0x2abca3c3b61f588f, 0x2abca3c3b61f588c, 0x2abca3c3b61f588d, 0x2abca3c3b61f5882, 0x2abca3c3b61f5883, 0x7205467488516f72,
    0x3df84d2ce9c145da, 0x3df84d2ce9c145d9, 0x3df84d2ce9c145d8, 0x3df84d2ce9c145df, 0x3df84d2ce9c145de, 0x3df84d2ce9c145dd,
    0x3df84d2ce9c145dc, 0x3df84d2ce9c145d3, 0x3df84d2ce9c145d2, 0x99d6e610e0de8be2, 0x4ceff0d671725a0a, 0x4ceff0d671725a09,
    0x4ceff0d671725a08, 0x4ceff0d671725a0f, 0x4ceff0d671725a0e, 0x4ceff0d671725a0d, 0x4ceff0d671725a0c, 0x4ceff0d671725a03,
    0x4ceff0d671725a02, 0x2e104662c54efece, 0x2e104662c54efecf, 0x2e104662c54efecc, 0x2e104662c54efecd, 0xdb0971115a567e79,
    0x3137082df53498f6, 0xd397f3cb4db9cfb7, 0xe37a1bbcc09f41a9, 0x5e355d9f5a79e76c, 0xde708b09aaa8f14b, 0x99a0aec05fbbd1cc,
    0xc3c53a60835ccb35, 0x752b9ac4ad3f6a95, 0x899633b0da8ad7f2, 0x7a266d31cd9c825a, 0x7a266d31cd9c8259, 0x42e14a073ef2cbd6,
    0x2f8164dff74e01d6, 0x2f8164dff74e01d5, 0xc49d45f32cfbd766, 0x5c218dcd33207c26, 0x5c218dcd33207c25, 0x5c218dcd33207c24,
    0xf76c21fd8b35ccc5, 0x9c55f97799bab291, 0x9c55f97799bab292, 0x9c55f97799bab293, 0x9c55f97799bab294, 0x8bbca52aebeff8a6,
    0xbd45e163d2fb6968, 0xdab1af03dd6e13ca, 0xd0e2645a04993a11, 0xd4d31a46aa1b7328, 0xc402d15e7bd15ff4, 0xc402d15e7bd15ff7,
    0xc402d15e7bd15ff6, 0xc402d15e7bd15ff1, 0xd5f53d1adbb579a7, 0xef18b08a0e3d479f, 0xef18b08a0e3d479c, 0xef18b08a0e3d479d,
    0xef18b08a0e3d479a, 0xef18b08a0e3d479b, 0xef18b08a0e3d4798, 0x4169e09ecf73f59c, 0x320fc94af7940740, 0x320fc94af7940743,
    0x320fc94af7940742, 0x320fc94af7940745, 0x17cd02d8b9659b47, 0xecc0b2e6008463ff, 0xecc0b2e6008463fc, 0xecc0b2e6008463fd,
    0xecc0b2e6008463fa, 0x83de73b842a71131, 0x0b19cfeaf361f1a5, 0x0b19cfeaf361f1a6, 0x0b19cfeaf361f1a7, 0x0b19cfeaf361f1a0,
    0xd5bab9e2a4373d66, 0xfc296457c315d226, 0xfc296457c315d225, 0xfc296457c315d224, 0xfc296457c315d223, 0xfc296457c315d222,
    0xfc296457c315d221, 0xd3ed0a1932bab6a9, 0xbddffa7a1d31982d, 0xbddffa7a1d31982e, 0xbddffa7a1d31982f, 0xbddffa7a1d319828,
    0xbddffa7a1d319829, 0xbddffa7a1d31982a, 0x7c6acd01101c9db0, 0x7ac945ae2fc8bc0c, 0x7ac945ae2fc8bc0f, 0x7ac945ae2fc8bc0e,
    0x7ac945ae2fc8bc09, 0x79ae530f23c044f6, 0x210c60a0c0ddc836, 0x210c60a0c0ddc835, 0x210c60a0c0ddc834, 0x210c60a0c0ddc833,
    0x210c60a0c0ddc832, 0x210c60a0c0ddc831, 0x9a59f5f31d27e65e, 0x0248d019d965882e, 0x0248d019d965882d, 0x0248d019d965882c,
    0x0248d019d965882b, 0x0248d019d965882a, 0x0248d019d9658829, 0x947cb94ee0f46bda, 0x796f00039a7b2c72, 0x796f00039a7b2c71,
    0x796f00039a7b2c70, 0x796f00039a7b2c77, 0x12283c07eab37f7f, 0x1105d6c8bfcaa427, 0x1105d6c8bfcaa424, 0x1105d6c8bfcaa425,
    0x1105d6c8bfcaa422, 0x848f26c4dd0a314c, 0x1b601e9bd2f0dd30, 0x1b601e9bd2f0dd33, 0x1b601e9bd2f0dd32, 0x1b601e9bd2f0dd35,
    0x10793b9a2888f541, 0x0bf32db3d9e971f5, 0x0bf32db3d9e971f6, 0x0bf32db3d9e971f7, 0x0bf32db3d9e971f0, 0x68d66a513cfcfda4,
    0x853b291114b583d8, 0x853b291114b583db, 0x853b291114b583da, 0x853b291114b583dd, 0x853b291114b583dc, 0x3dceb4b215491583,
    0xf8d462f761cde743, 0xf8d462f761cde740, 0xf8d462f761cde741, 0xf8d462f761cde746, 0xf8d462f761cde747, 0xf8d462f761cde744,
    0xf8d462f761cde745, 0xf8d462f761cde74a, 0xf8d462f761cde74b, 0x9ecb6d5b30dff6e9, 0x9ecb6d5b30dff6e8, 0x9ecb6d5b30dff6eb,
    0x9ecb6d5b30dff6ea, 0x9ecb6d5b30dff6ed, 0x9ecb6d5b30dff6ec, 0x9ecb6d5b30dff6ef, 0x9ecb6d5b30dff6ee, 0x9ecb6d5b30dff6e1,
    0x9ecb6d5b30dff6e0, 0x20fb02749cf47dbf, 0xc3a164c2ea26f5e7, 0xc3a164c2ea26f5e4, 0xc3a164c2ea26f5e5, 0xc3a164c2ea26f5e2,
    0xc3a164c2ea26f5e3, 0xc3a164c2ea26f5e0, 0xc3a164c2ea26f5e1, 0xc3a164c2ea26f5ee, 0xc3a164c2ea26f5ef, 0x92341e33e033d7b5,
    0x92341e33e033d7b4, 0x92341e33e033d7b7, 0x92341e33e033d7b6, 0x92341e33e033d7b1, 0x097defd7e2c74c19, 0x5d243c38a296c71d,
    0x5d243c38a296c71e, 0x5d243c38a296c71f, 0x5d243c38a296c718, 0x5d243c38a296c719, 0x5d243c38a296c71a, 0x5d243c38a296c71b,
    0x5d243c38a296c714, 0xe35b975bf04d71d5, 0x007343690c00af21, 0x007343690c00af22, 0x007343690c00af23, 0x007343690c00af24,
    0x007343690c00af25, 0x007343690c00af26, 0x007343690c00af27, 0x007343690c00af28, 0x8186366cc5f6ea38, 0x4d9555e37aabb104,
    0x4d9555e37aabb107, 0x4d9555e37aabb106, 0x4d9555e37aabb101, 0x4d9555e37aabb100, 0x4d9555e37aabb103, 0x4d9555e37aabb102,
    0x4d9555e37aabb10d, 0x4509918be97babe4, 0xf7d7d16866015298, 0xf7d7d1686601529b, 0xf7d7d1686601529a, 0xf7d7d1686601529d,
    0xf7d7d1686601529c, 0xf7d7d1686601529f, 0xf7d7d1686601529e, 0xf7d7d16866015291, 0xe98b48a7e91290c7, 0x920ff7b4ebe8357f,
    0x920ff7b4ebe8357c, 0x920ff7b4ebe8357d, 0x920ff7b4ebe8357a, 0x920ff7b4ebe8357b, 0x920ff7b4ebe83578, 0x920ff7b4ebe83579,
    0x920ff7b4ebe83576, 0x920ff7b4ebe83577, 0x1957676cdb92e6fd, 0x76086ae252306e85, 0xcb7c1080f8cb00d1, 0xcb7c1080f8cb00d2,
    0xcb7c1080f8cb00d3, 0xcb7c1080f8cb00d4, 0xcb7c1080f8cb00d5, 0xcb7c1080f8cb00d6, 0xcb7c1080f8cb00d7, 0xcb7c1080f8cb00d8,
    0xcb7c1080f8cb00d9, 0x8ed0dc26c0f26313, 0x19eec9f8362bf7ad, 0xe3fb7c2199028b49, 0xe3fb7c2199028b4a, 0xe3fb7c2199028b4b,
    0xe3fb7c2199028b4c, 0xe3fb7c2199028b4d, 0xe3fb7c2199028b4e, 0xe3fb7c2199028b4f, 0xe3fb7c2199028b40, 0xe3fb7c2199028b41,
    0x66df3616ff52ad3b, 0x3bfdc235854d6c27, 0x40d0f960d89a9e1f, 0x40d0f960d89a9e1c, 0x40d0f960d89a9e1d, 0x40d0f960d89a9e1a,
    0x40d0f960d89a9e1b, 0x40d0f960d89a9e18, 0x40d0f960d89a9e19, 0x40d0f960d89a9e16, 0x40d0f960d89a9e17, 0xbdb5de900ebaae9d,
    0x639d9ee49e78dad1, 0xad8f07144104f585, 0xad8f07144104f586, 0xad8f07144104f587, 0xad8f07144104f580, 0xad8f07144104f581,
    0xad8f07144104f582, 0xad8f07144104f583, 0xad8f07144104f58c, 0xad8f07144104f58d, 0xeefe8c6a7b6d30cf, 0x6d934388a536f229,
    0x6380e4d012d99fad, 0x6380e4d012d99fae, 0x6380e4d012d99faf, 0x6380e4d012d99fa8, 0x6380e4d012d99fa9, 0x6380e4d012d99faa,
    0x6380e4d012d99fab, 0x6380e4d012d99fa4, 0xc470b37838fb4b5e, 0xce4269be8acfb52e, 0xce4269be8acfb52d, 0xce4269be8acfb52c,
    0xce4269be8acfb52b, 0xce4269be8acfb52a, 0xce4269be8acfb529, 0xce4269be8acfb528, 0xce4269be8acfb527, 0xce4269be8acfb526,
    0x1a00ac94b00c5b56, 0x1ab37b03dda47d56, 0x1ab37b03dda47d55, 0x1ab37b03dda47d54, 0x1ab37b03dda47d53, 0x1ab37b03dda47d52,
    0x1ab37b03dda47d51, 0x5e98411545568214, 0xa8527290d459f9c8, 0xa8527290d459f9cb, 0xa8527290d459f9ca, 0xa8527290d459f9cd,
    0xa8527290d459f9cc, 0xa8527290d459f9cf, 0x48d50e9d62cd7e14, 0x0dc74a6c05dc55c8, 0x0dc74a6c05dc55cb, 0x0dc74a6c05dc55ca,
    0x0dc74a6c05dc55cd, 0x0dc74a6c05dc55cc, 0x0dc74a6c05dc55cf, 0x771e16705e2d5158, 0xf10956dbe7139564, 0xf10956dbe7139567,
    0xf10956dbe7139566, 0xf10956dbe7139561, 0xf10956dbe7139560, 0xf10956dbe7139563, 0xaa2ed56245bf7ad8, 0x2ef53b14eb48bae4,
    0x2ef53b14eb48bae7, 0x2ef53b14eb48bae6, 0x2ef53b14eb48bae1, 0x2ef53b14eb48bae0, 0x4145b931b94ad607, 0x0d20d1d9b4d2333f,
    0x0d20d1d9b4d2333c, 0x0d20d1d9b4d2333d, 0x0d20d1d9b4d2333a, 0x0d20d1d9b4d2333b, 0x0d20d1d9b4d23338, 0x0d20d1d9b4d23339,
    0x0d20d1d9b4d23336, 0x569678ac1f0dadf1, 0xb9939035765025e5, 0xb9939035765025e6, 0xb9939035765025e7, 0xb9939035765025e0,
    0xb9939035765025e1, 0xb9939035765025e2, 0xb9939035765025e3, 0xb9939035765025ec, 0x44f3d4fdfdf654fa, 0x0fafafcbc3c0e252,
    0x0fafafcbc3c0e251, 0x0fafafcbc3c0e250, 0x0fafafcbc3c0e257, 0x0fafafcbc3c0e256, 0x0fafafcbc3c0e255, 0x0fafafcbc3c0e254,
    0x0fafafcbc3c0e25b, 0x72f7fb9082de5d4d, 0xf5fcd2ecdcf1b229, 0xf5fcd2ecdcf1b22a, 0xf5fcd2ecdcf1b22b, 0xf5fcd2ecdcf1b22c,
    0xf5fcd2ecdcf1b22d, 0xf5fcd2ecdcf1b22e, 0xf5fcd2ecdcf1b22f, 0xf5fcd2ecdcf1b220, 0x67a1fae6d5aa44cd, 0xd609e8c2bce045a9,
    0xd609e8c2bce045aa, 0xd609e8c2bce045ab, 0xd609e8c2bce045ac, 0xd609e8c2bce045ad, 0xd609e8c2bce045ae, 0x4a4fcc5692c88cd7,
    0xd048029670aeb3cf, 0xd048029670aeb3cc, 0xd048029670aeb3cd, 0x44dc51dfdffc2716, 0xf476ff6fc4368596, 0xf476ff6fc4368595,
    0xf476ff6fc4368594, 0xb410f9014ae773da, 0x48c15fad0be08450, 0xb827686abace313b, 0x1dd87289d7a8f639, 0x1f7f51c02bbb10c9,
    0xb54be9e4b50c867b, 0x2cbe0ad77310a7e3, 0xffc1a40391050113, 0x7172bef15725be22, 0xe632a8a25e15a5c9, 0xdc279e4b53c4d05f,
    0xa56522013b0a5846, 0xb019c0911db14746, 0x6dd97c688b12e37e, 0x8d27e79b9d75970a, 0x6c45ee76aad670a2, 0x6c45ee76aad670a1,
    0x6c45ee76aad670a0, 0x6c45ee76aad670a7, 0x6c45ee76aad670a6, 0x6c45ee76aad670a5,
};
constexpr int kDeedsSome = 50;
constexpr auto kDeedsEvery = std::chrono::seconds(10);   // 418 lookups: not every second

// Recruitment: everyone who can join during each lord's Part 1 (the lord included), by the person's id (the serial byte at +0x30 of their
// person row). From the owner's per-route recruitment chart (41 / 44 / 44 / 42 of Part 1's 50 people), names matched to ids with the game's
// scout conditions (Dec 20 2026).
constexpr uint64_t kPersonId = 0x30;
struct Company {
    uint8_t route;   // the game's route number (1-4: Cai, Dietrich, Theodora, Leda; kLords order)
    std::vector<uint8_t> ids;
};
const Company kCompanies[] = {
    {1, {1, 2, 3, 4, 7, 8, 9, 12, 13, 15, 16, 17, 18, 22, 23, 25, 26, 27, 28, 31, 32, 33, 35, 37, 38, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60,
         61, 62, 63, 64, 71}},
    {2, {2, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 15, 16, 18, 22, 23, 25, 26, 27, 28, 30, 31, 32, 33, 35, 36, 37, 38, 50, 51, 52, 53, 54, 55, 56, 57,
         58, 59, 60, 61, 62, 63, 64, 71}},
    {3, {2, 3, 4, 7, 8, 9, 12, 13, 15, 16, 17, 18, 19, 20, 21, 22, 23, 25, 26, 27, 28, 30, 31, 32, 33, 35, 37, 38, 50, 51, 52, 53, 54, 55, 56, 57,
         58, 59, 60, 61, 62, 63, 64, 71}},
    {4, {2, 3, 4, 7, 8, 9, 11, 12, 13, 15, 16, 17, 18, 22, 23, 26, 27, 28, 29, 30, 31, 32, 33, 35, 36, 37, 38, 50, 51, 52, 54, 55, 56, 57, 58, 59,
         60, 61, 62, 63, 64, 71}},
};

uint64_t game_state() {
    uint64_t gs = 0;
    const uint64_t at = g_build.saveslot.kGameState;
    return at && g_base && rd(g_base + at, &gs) ? gs : 0;
}

uint64_t reduce(uint64_t h, uint64_t count) { return (count & (count - 1)) == 0 ? h & (count - 1) : h % count; }

// The variable with this hash: true and its value, or false when it isn't in the table (or the table can't be read).
struct VarMap {
    uint64_t buckets = 0, count = 0;
};
bool read_map(uint64_t table, VarMap* m) {
    uint64_t size = 0;
    return rd(table + kMapBuckets, &m->buckets) && rd(table + kMapCount, &m->count) && rd(table + kMapSize, &size) && m->count && size &&
           m->count <= (1u << 24);
}
bool find_in(const VarMap& m, uint64_t key, int32_t* out) {
    const uint64_t buckets = m.buckets, count = m.count;
    const uint64_t idx = reduce(key, count);
    uint64_t p = 0;
    if (!rd(buckets + idx * 8, &p) || !p || !rd(p + kNodeNext, &p)) return false;   // the bucket holds the node before its first one
    for (int steps = 0; p && steps < 256; ++steps) {
        uint64_t h = 0, k = 0, v = 0;
        if (!rd(p + kNodeHash, &h)) return false;
        if (h == key) {
            if (rd(p + kNodeKey, &k) && k == key && rd(p + kNodeVar, &v) && rd(v + kVarValue, out)) return true;
        } else if (reduce(h, count) != idx) return false;
        if (!rd(p + kNodeNext, &p)) return false;
    }
    return false;
}
bool find_var(uint64_t table, uint64_t key, int32_t* out) {
    VarMap m;
    return read_map(table, &m) && find_in(m, key, out);
}
// Its value; missing: 0.
int32_t var(uint64_t table, uint64_t key) {
    int32_t v = 0;
    return find_var(table, key, &v) ? v : 0;
}

uint64_t g_mem_table = 0;
uint32_t g_mem_id = 0;
std::string g_mem_dir;
uint64_t g_mem_writes = 0;           // the game's save writes at the last look
bool g_mem_based = false;
std::set<std::string> g_mem_true;    // what the variables showed (sticky)
std::set<std::string> g_mem_pending; // new at the last look: sent if the next look still shows them
int g_mem_grace = 0;                 // looks after a re-base in which anything new still counts as the load's (units fill in after it)
constexpr int kGrace = 5;
Clock::time_point g_mem_at{};

bool any_skill_s();                      // below, with the unit pool
std::set<uint8_t> joined_ids();          // the same

// Deed tiers earned and found, looked at every kDeedsEvery (or now, `fresh`).
int g_deeds_earned = 0, g_deeds_found = 0, g_deeds_prev = 0;   // earned at this count and the one before
Clock::time_point g_deeds_at{};
void deeds_count(uint64_t table, bool fresh) {
    const Clock::time_point now = Clock::now();
    if (!fresh && now < g_deeds_at) return;
    g_deeds_at = now + kDeedsEvery;
    int earned = 0, found = 0;
    VarMap m;
    if (!read_map(table, &m)) return;
    for (uint64_t h : kDeedTiers) {
        int32_t v = 0;
        if (!find_in(m, h, &v)) continue;
        ++found;
        if (v >= 1) ++earned;
    }
    if (found != g_deeds_found)
        NXLOG_I(kTag, "achievements: %d of %zu deed tiers found in the game's variables", found, std::size(kDeedTiers));
    g_deeds_prev = fresh ? earned : g_deeds_earned;
    g_deeds_earned = earned, g_deeds_found = found;
}

// What the variables show now. `live_final`: if the final clear flag is on, read the difficulty as it is now (a clear happening in play)
// rather than from the clear record (a loaded save).
// `fresh_deeds`: count the deed tiers now (a re-base) rather than at their 10 s pace.
std::set<std::string> mem_events(uint64_t gs, uint64_t table, bool live_final, bool fresh_deeds = false) {
    std::set<std::string> ev;
    for (size_t i = 0; i < 4; ++i)
        if (var(table, kPart1Clear[i]) != 0) ev.insert(std::string("part1_clear_") + kLords[i].key);
    for (const Flag& f : kParalogues)
        if (var(table, f.hash) != 0) ev.insert(f.event);
    if (std::all_of(std::begin(kParalogues), std::end(kParalogues), [&](const Flag& f) { return ev.count(f.event) != 0; }))
        ev.insert("paralogue_all");
    for (const Deed& d : kDeeds)
        if (var(table, d.hash) >= d.at_least) ev.insert(d.event);
    for (const Region& r : kRegions)
        if (var(table, r.hash) >= r.places) ev.insert("repair_region");
    if (any_skill_s()) ev.insert("skill_s");
    deeds_count(table, fresh_deeds);
    // two counts 10 s apart must agree (the one-second two-look check would see one cached count twice)
    const int earned = std::min(g_deeds_earned, g_deeds_prev);
    if (earned >= kDeedsSome) ev.insert("deeds_50");
    if (g_deeds_found == static_cast<int>(std::size(kDeedTiers)) && earned == g_deeds_found) ev.insert("deeds_all");
    uint8_t route = 0;
    int32_t part = 0;
    if (rd(gs + kGsRoute, &route) && rd(gs + kGsPart, &part) && part == 1) {
        for (const Company& c : kCompanies) {
            if (c.route != route || c.route < 1 || c.route > 4) continue;
            const std::set<uint8_t> joined = joined_ids();
            if (std::all_of(c.ids.begin(), c.ids.end(), [&](uint8_t id) { return joined.count(id) != 0; }))
                ev.insert(std::string("recruit_all_") + kLords[c.route - 1].key);
        }
    }
    if (var(table, kPart3Clear) != 0) {
        ev.insert("beat_game");
        uint8_t mode = 0, best = kRecNone;
        rd(gs + kGsMode, &mode);
        if (live_final) {
            uint8_t d = 0, d0 = 0;
            if (rd(gs + kGsDiff, &d) && rd(gs + kGsDiffStart, &d0)) best = std::min(d, d0);
        } else {
            uint64_t rec = 0;
            if (rd(gs + kGsRecords, &rec) && rec) rd(rec + kRecStride * kRecFinalRoute + kRecBest, &best);
        }
        if (var(table, kPart2Skip) == 0) {
            const bool hard = best == 1 || best == 2, classic = mode == 1;
            if (hard) ev.insert("beat_game_hard");
            if (classic) ev.insert("beat_game_classic");
            if (hard && classic) ev.insert("beat_game_hard_classic");
        }
    }
    return ev;
}

// Each unit in the pool with a person: fn(unit bytes, person row, force type). False when the pool can't be read.
template <class Fn> bool each_unit(Fn&& fn) {
    uint64_t pool = 0, units = 0;
    const uint64_t at = g_build.achieve.kUnitPool;
    if (!at || !rd(g_base + at, &pool) || !pool || !rd(pool + kPoolUnits, &units) || !units || !mem::is_mapped(units, kUnits * kUnitSize) ||
        !mem::is_mapped(pool + kPoolForces, kForces * kForceSize))
        return false;
    const auto* u = reinterpret_cast<const uint8_t*>(units);
    const uint64_t forces = pool + kPoolForces;
    for (size_t i = 0; i < kUnits; ++i, u += kUnitSize) {
        uint64_t person = 0, force = 0;
        std::memcpy(&person, u + kUnitPerson, 8);
        std::memcpy(&force, u + kUnitForce, 8);
        if (!person || force < forces || force >= forces + kForces * kForceSize) continue;
        fn(u, person, reinterpret_cast<const uint8_t*>(force)[kForceType]);
    }
    return true;
}
constexpr uint8_t kForcePlayer = 0, kForceAbsent = 4, kForceDead = 5;   // the game's force types (1-3 enemy / third / ally, 6 away)
constexpr uint64_t kUnitSkills = 0x21c;   // 13 skill levels: 7 weapon / magic, an unused slot (7), 5 more; 11 = S, 12 = S+
constexpr size_t kSkillCount = 13, kSkillUnused = 7;
constexpr uint8_t kSkillS = 11;

// Any unit in the player's army (or resting) with a skill at S or above.
bool any_skill_s() {
    bool found = false;
    each_unit([&](const uint8_t* u, uint64_t, uint8_t force) {
        if (force != kForcePlayer && force != kForceAbsent) return;
        for (size_t k = 0; k < kSkillCount; ++k)
            if (k != kSkillUnused && u[kUnitSkills + k] >= kSkillS) found = true;
    });
    return found;
}

// The people who have joined the player's army: in it, resting, or fallen after joining.
std::set<uint8_t> joined_ids() {
    std::set<uint8_t> out;
    each_unit([&](const uint8_t*, uint64_t person, uint8_t force) {
        uint8_t id = 0;
        if ((force == kForcePlayer || force == kForceAbsent || force == kForceDead) && rd(person + kPersonId, &id)) out.insert(id);
    });
    return out;
}

// The player's units: person -> fallen. Empty when the pool can't be read or holds none of the player's units (then nothing is judged).
std::map<uint64_t, bool> player_units() {
    std::map<uint64_t, bool> out;
    each_unit([&](const uint8_t* u, uint64_t person, uint8_t force) {
        if (force == kForcePlayer) out[person] = (u[kUnitFlags] & kUnitFallen) != 0;
    });
    return out;
}

// One chapter watched from its start in this session: the allies seen to fall (alive at one look, fallen at the next, same person), each
// with the rewind record at the time (a later rewind that leaves them standing takes the fall back), and the rewind record when it began.
// A chapter counts as cleared when the chapter number goes up on the same route (or the part goes up): the game has no single clear call.
// A chapter in which the pool never showed a player's unit is not judged.
struct Watch {
    bool on = false;
    int route = -1, part = -1, chapter = -1;
    int32_t rewinds0 = 0;
    std::map<uint64_t, bool> last;          // the player's units at the last look
    std::map<uint64_t, int32_t> fell;       // person -> rewind record when seen falling
    bool saw_units = false;
};
Watch g_watch;

// Part 1 on Hard without a rewind: the rewind record when Part 1 began, per playthrough id, kept beside the slot folders (Part 1 takes
// many sessions; a file inside a slot would count as a leftover at the next New Game there). One line per playthrough: "<id> <rewinds>".
constexpr const char* kPart1File = "rl_achievements_part1.txt";
stdfs::path part1_file(const std::string& dir) { return stdfs::path(std::u8string(dir.begin(), dir.end())).parent_path() / kPart1File; }
std::map<uint32_t, int32_t> part1_read(const std::string& dir) {
    std::map<uint32_t, int32_t> m;
    std::ifstream f(part1_file(dir));
    uint32_t id = 0;
    int32_t r = 0;
    while (f >> id >> r) m[id] = r;
    return m;
}
void part1_note(const std::string& dir, uint32_t id, int32_t rewinds) {
    if (dir.empty()) return;
    std::map<uint32_t, int32_t> m = part1_read(dir);
    if (!m.emplace(id, rewinds).second) return;   // the first time Part 1 began counts (a title round-trip can show 0 -> 1 again)
    const stdfs::path p = part1_file(dir), tmp = p.string() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        for (const auto& [i, r] : m) f << i << ' ' << r << '\n';
        if (!f) return;
    }
    std::error_code ec;
    stdfs::rename(tmp, p, ec);
    if (ec) NXLOG_W(kTag, "achievements: could not write %s", utf8(p).c_str());
}
bool part1_start_rewinds(const std::string& dir, uint32_t id, int32_t* out) {
    if (dir.empty()) return false;
    const std::map<uint32_t, int32_t> m = part1_read(dir);
    const auto it = m.find(id);
    if (it == m.end()) return false;
    *out = it->second;
    return true;
}

void watch_look(uint64_t gs, uint64_t table, uint32_t id, const std::string& dir, bool fresh_load) {
    uint8_t route = 0, d = 0, d0 = 0;
    int32_t part = 0, chapter = 0;
    if (!rd(gs + kGsRoute, &route) || !rd(gs + kGsPart, &part) || !rd(gs + kGsChapter, &chapter) || !rd(gs + kGsDiff, &d) ||
        !rd(gs + kGsDiffStart, &d0))
        return;
    const int32_t rewinds = var(table, kRewinds);
    const bool hard = std::min(d, d0) >= 1;
    Watch& w = g_watch;
    if (fresh_load) {   // a load: the chapter in progress was not watched from its start
        w = Watch{};
        w.route = route, w.part = part, w.chapter = chapter;
        return;
    }
    if (route != w.route || part != w.part || chapter != w.chapter) {
        const bool forward = part > w.part || (part == w.part && route == w.route && chapter > w.chapter);
        if (w.on && forward && w.part >= 1 && w.saw_units) {
            if (w.fell.empty()) send("chapter_no_loss", false);
            if (w.part == 3 && hard && rewinds == w.rewinds0) send("chapter_no_rewind_hard", false);
        }
        if (w.on && w.part == 0 && part == 1) part1_note(dir, id, rewinds);   // Part 1 began in play
        if (w.on && w.part == 1 && part == 2 && hard) {
            int32_t r0 = 0;
            // the rewind record as Part 1 began, or (Part 1 begun before RecompLauncher saw it) never a rewind in this playthrough
            if ((part1_start_rewinds(dir, id, &r0) && rewinds == r0) || rewinds == 0) send("part1_hard_no_rewind", false);
        }
        if (w.on && forward && w.part >= 1) {   // board 5: the foes counter, once per chapter
            const int32_t foes = var(table, kFoes);
            if (foes > 0) rl_ach_lboard(5, foes);
        }
        w.on = w.part >= 0;   // a change seen in play: the new chapter is watched from its start
        w.route = route, w.part = part, w.chapter = chapter;
        w.rewinds0 = rewinds;
        w.last = player_units();
        w.fell.clear();
        w.saw_units = !w.last.empty();
        return;
    }
    if (!w.on) return;
    const std::map<uint64_t, bool> now = player_units();
    if (now.empty()) return;
    w.saw_units = true;
    for (const auto& [person, down] : now) {
        const auto was = w.last.find(person);
        if (down && was != w.last.end() && !was->second) w.fell.emplace(person, rewinds);
    }
    for (auto it = w.fell.begin(); it != w.fell.end();) {   // standing again after a rewind since the fall: taken back
        const auto n = now.find(it->first);
        if (n != now.end() && !n->second && rewinds != it->second) it = w.fell.erase(it);
        else ++it;
    }
    w.last = now;
}

void mem_look(const std::string& dir) {
    const uint64_t gs = game_state();
    uint64_t table = 0;
    uint32_t id = 0;
    if (!save_idle() || !gs || !rd(gs + kGsVars, &table) || !table) return;   // never while a load may be rebuilding the table
    rd(gs + kGsPlayId, &id);
    const uint64_t writes = saveslot_writes();
    const bool wrote = writes != g_mem_writes;
    g_mem_writes = writes;
    if (g_mem_based && table == g_mem_table && id == g_mem_id && dir != g_mem_dir && wrote) {
        // the slot folder moved with a save (a save into another slot): the same playthrough in memory, nothing was loaded. Without a
        // write (browsing slots on the title re-reads that slot's Global) it counts as a load below.
        g_mem_dir = dir;
    } else if (!g_mem_based || table != g_mem_table || id != g_mem_id || dir != g_mem_dir) {
        // a load (or the first look): what is already true was earned before
        g_mem_table = table, g_mem_id = id, g_mem_dir = dir, g_mem_based = true;
        g_mem_true = mem_events(gs, table, false, true);
        g_mem_pending.clear();
        g_mem_grace = kGrace;
        watch_look(gs, table, id, dir, true);
        if (!g_mem_true.empty()) {
            rl_ach_save_loaded();
            for (const std::string& e : g_mem_true) send(e, true);
        }
        return;
    }
    watch_look(gs, table, id, dir, false);
    const bool final_was = g_mem_true.count("beat_game") != 0;
    std::set<std::string> now = mem_events(gs, table, !final_was);
    std::set<std::string> fresh;
    for (const std::string& e : now)
        if (!g_mem_true.count(e)) fresh.insert(e);
    if (g_mem_grace > 0) {   // just after a re-base: what shows up now came with the load
        --g_mem_grace;
        for (const std::string& e : fresh) {
            send(e, true);
            g_mem_true.insert(e);
        }
        g_mem_pending.clear();
        return;
    }
    // Two looks in a row (a second apart) before anything is sent, so a value read half-way through a change never counts.
    std::vector<std::string> ready;
    for (const std::string& e : fresh)
        if (g_mem_pending.count(e)) ready.push_back(e);
    g_mem_pending = std::move(fresh);
    if (ready.empty()) return;
    // the final clear and its difficulty / mode events come together: they don't count towards a burst
    const size_t counted = std::count_if(ready.begin(), ready.end(), [](const std::string& e) { return e.rfind("beat_game", 0) != 0; });
    const bool burst = counted > kBurst;
    if (burst) rl_ach_save_loaded();
    for (const std::string& e : ready) {
        send(e, burst);
        g_mem_true.insert(e);   // sticky: a rewind that takes a counter back doesn't send it again
        g_mem_pending.erase(e);
    }
}

bool env_set(const char* name) {
    const char* v = std::getenv(name);
    return v && *v;
}
}  // namespace

void achieve_install(uint64_t base) {
    g_base = base;
    if (!config_get_bool("fefw", "achievements", true)) return;
    if (!env_set("RL_SESSION") && !env_set("RL_ACH_TEST")) {
        NXLOG_I(kTag, "achievements: RecompLauncher did not start this game, nothing to send");
        return;
    }
    g_on = true;
    rl_ach_set_info("obeliskchamber", nullptr);
    const int connected = rl_ach_init("", nullptr, nullptr);
    NXLOG_I(kTag, "achievements: %s ([fefw] achievements)", connected ? "connected to RecompLauncher" : "not connected yet (the library keeps trying)");
}

void achieve_frame() {
    if (!g_on) return;
    rl_ach_frame();
    const Clock::time_point now = Clock::now();
    if (now >= g_mem_at) {           // the game's variables, once a second
        g_mem_at = now + kMemEvery;
        mem_look(g_dir);
    }
    if (now < g_dir_at) return;      // the slot in use, four times a second
    g_dir_at = now + std::chrono::milliseconds(250);
    std::string dir;
    if (!saveslot_dir(&dir)) return;  // the save is busy: next time
    if (dir.empty()) {
        if (!g_noted_no_dir && !config_get_bool("fefw", "save_slots", true)) {
            g_noted_no_dir = true;
            NXLOG_I(kTag, "achievements: story events need [fefw] save_slots");
        }
        return;
    }
    const uint64_t w = saveslot_writes();
    if (dir != g_dir) {
        // A save to another slot can move the slot in use and write the new save before this sees it: then what the old slot held, and
        // what was sent since, is what the playthrough had before.
        std::set<std::string> held;
        if (w != g_writes_seen && !g_dir.empty()) {
            held = g_held;
            held.insert(g_live.begin(), g_live.end());
        } else held = events_of(dir, nullptr);
        g_dir = dir;
        g_held = std::move(held);
        g_held_sent = false;
        g_look = g_look_again = false;
        if (w == g_writes_seen) return;
    }
    if (w != g_writes_seen) {
        g_writes_seen = w;
        g_look = g_look_again = true;
        g_look_at = now + kLookAfter, g_look_again_at = now + kLookAgain;
    }
    if (g_look && now >= g_look_at) {
        g_look = false;
        look();
    }
    if (g_look_again && now >= g_look_again_at) {
        g_look_again = false;
        look();
    }
}

void achieve_remove() {
    if (!g_on) return;
    rl_ach_shutdown();
    g_on = false;
}

}  // namespace nxrt::games::ObeliskChamber
