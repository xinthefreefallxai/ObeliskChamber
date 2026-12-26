// SPDX-License-Identifier: GPL-3.0-or-later
// Player output processing on the final mix, after the game's own DSP and the master volume: night mode (less dynamic range), headphone
// crossfeed, left/right balance, speaker levels and the speaker test. Every option is off by default, and with all of them off the
// output is not touched (post_active() is false and the sinks skip the call), so the game's mix stays exact.
//
// The XAudio2 sink calls apply_post_s16 on its 16-bit frames (before Mono Audio); the spatial sink calls apply_post on its float objects
// (the game's channels and the positional bus together). Settings come from [audio] keys (docs/config/audio.md) and change live:
// post_reload() reads them again (Recomp Options calls it after each change).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace nxrt::audio {

// What a channel plays, for balance, levels and the speaker test.
enum class Speaker : uint8_t { FL, FR, FC, LFE, BL, BR, SL, SR, TFL, TFR, TBL, TBR, Count };

// The roles of the 16-bit layouts the sinks play: 2 = FL FR; 6 = FL FR FC LFE BL BR (the game's 5.1).
const Speaker* roles_for(uint32_t channels);
const char* speaker_name(Speaker s);   // "Front Left" ...

struct PostSettings {
    int night = 0;            // [audio] night_mode: 0 off, 1 reduced, 2 night
    int crossfeed = 0;        // [audio] crossfeed: 0 off, 1 light, 2 strong (stereo output only)
    float balance = 0.0f;     // [audio] balance: -1 (left only) .. 1 (right only)
    float level_db[4] = {};   // [audio] level_center, level_surround, level_lfe, level_height: 0 .. -12 dB
    int test = -1;            // the speaker test (Recomp Options only, never saved): a Speaker, or -1 off
};

void post_reload();                  // reads the [audio] keys above again
void set_post_test(int speaker);     // -1 off
PostSettings post_settings();
bool post_active();                  // anything above is on

// Per sink: filter, detector and noise state. Reset when the sink opens.
struct PostState {
    float env_db = -120.0f;           // night mode detector
    float limit = 1.0f;               // night mode output limiter gain
    bool virtualized = false;         // set by the spatial sink: Windows renders for headphones itself (no crossfeed)
    uint32_t gen = 0;                 // the settings generation this state was built for
    float xf_lp[2] = {};              // crossfeed: the delayed lows of each side
    float xf_own[2] = {};             // crossfeed: each side's own lows
    float xf_delay[2][32] = {};       // crossfeed delay lines
    uint32_t xf_pos = 0;
    uint32_t noise = 0x12345678u;     // speaker test noise
    float pink[7] = {};
};

// `x`: `frames` interleaved frames of `channels` floats in 16-bit scale with the given roles.
void apply_post(float* x, uint32_t frames, uint32_t channels, const Speaker* roles, uint32_t rate, PostState& st);
// The same on 16-bit frames (2 or 6 channels); saturates on the way back.
void apply_post_s16(int16_t* pcm, uint32_t frames, uint32_t channels, uint32_t rate, PostState& st);

// The speakers the open output has (sinks set them when they open), for the speaker test's list.
void set_output_roles(const Speaker* roles, uint32_t channels);
std::vector<Speaker> output_roles();

// What the output plays now, for Recomp Options and the overlay (sinks set it when they open or change route).
void set_output_status(const std::string& s);
std::string output_status();

}  // namespace nxrt::audio
