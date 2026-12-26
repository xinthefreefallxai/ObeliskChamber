// SPDX-License-Identifier: GPL-3.0-or-later
// The optional NXP v1 host interfaces this runtime answers through get_interface
// (NxModApi 7): nxp.host, nxp.input, nxp.capture, nxp.render, nxp.notice and
// nxp.graphics (Trinity issue #2; docs/MOD_INTERFACES.md).
//
// The layouts below are the NXP v1 contract; Trinity's include/nxp/nxp.h is the
// authoritative definition. They are mirrored instead of included so the runtime
// does not depend on a sibling checkout. The static asserts pin the documented
// byte layout, and tests/test_mod_nxp.cpp pins the behaviour.
//
// nxp.input: the host lends player input to one plugin at a time. The gate is
// consulted by Overlay::blocks_game(), the same check the menu uses, so a hold
// stops input at every existing play-layer gate rather than adding a second one.
//
// nxp.capture: the host writes the presented frame to a PNG, asynchronously. The
// request id and status live here; the pixels come from the renderer's existing
// screenshot path (Renderer::request_screenshot) and its new completion hook.
// Ported from EmblemWeave (github.com/XiONDiGiTaL/EmblemWeave, commit 2edf96c, GPL-3.0-or-later) by XiØN; adapted to this runtime.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace nxrt::nxmod::nxp {

inline constexpr const char* kInputName = "nxp.input";
inline constexpr const char* kCaptureName = "nxp.capture";
inline constexpr const char* kRenderName = "nxp.render";
inline constexpr const char* kNoticeName = "nxp.notice";
inline constexpr const char* kGraphicsName = "nxp.graphics";
inline constexpr const char* kHostName = "nxp.host";
inline constexpr uint32_t kVersion = 1;

// ---- nxp.input, version 1 ---------------------------------------------------

struct InputTable {
    uint32_t size;
    uint32_t version;
    int (*hold)(const char* plugin_id);
    void (*release)(const char* plugin_id);
    void (*mouse_delta)(float* dx, float* dy);
    int (*pad)(uint32_t* buttons, int16_t axes[6]);
    int (*key_down)(uint32_t sdl_scancode);
};

constexpr uint32_t kInputCoreSize = 24;   // size, version, hold, release
constexpr uint32_t kInputSize = 48;
static_assert(sizeof(InputTable) == kInputSize, "nxp.input v1 is 48 bytes");
static_assert(offsetof(InputTable, hold) == 8, "nxp.input hold follows size and version");
static_assert(offsetof(InputTable, release) == 16, "nxp.input release is second");
static_assert(offsetof(InputTable, key_down) == 40, "nxp.input optional readers are appended");

// ---- nxp.capture, version 1 -------------------------------------------------

struct CaptureTable {
    uint32_t size;
    uint32_t version;
    uint32_t (*request_png)(const char* utf8_path);
    int (*status)(uint32_t id);
};
static_assert(sizeof(CaptureTable) == 24, "nxp.capture v1 is 24 bytes");
static_assert(offsetof(CaptureTable, request_png) == 8, "nxp.capture request follows size and version");

// ---- nxp.render, version 1 --------------------------------------------------
// Host-owned frame effects (Trinity issue #2, direction C). A plugin sets
// parameters; this runtime owns the pass. The layout mirrors include/nxp/nxp.h
// and the static asserts below pin the documented byte layout.

struct RenderFrameInfo {
    uint32_t size;
    uint32_t version;
    uint32_t width;
    uint32_t height;
    uint32_t color_format;
    uint32_t depth_format;
    uint32_t samples;
};
static_assert(sizeof(RenderFrameInfo) == 28, "the render frame info is 28 bytes");

constexpr uint32_t kRenderColorBgra8Srgb = 1;
constexpr uint32_t kRenderColorRgba16f = 2;
constexpr uint32_t kRenderDepthNone = 0;
constexpr uint32_t kRenderDepthD24s8 = 1;
constexpr uint32_t kRenderDepthD32s8 = 2;

struct RenderGrade {
    uint32_t size;
    uint32_t version;
    float exposure;
    float contrast;
    float saturation;
    float shadows;
    float highlights;
    // Appended without a version bump: only read them when size reaches the
    // full size, and only write them when the caller set that size.
    float gamma;
    float black;
    int enabled;
};
constexpr uint32_t kRenderGradeShortSize = 28;   // through highlights
constexpr uint32_t kRenderGradeSize = 40;        // the appended controls too
static_assert(sizeof(RenderGrade) == kRenderGradeSize, "nxp.render grade is 40 bytes");
static_assert(offsetof(RenderGrade, gamma) == kRenderGradeShortSize, "the appended controls follow the original set");
static_assert(offsetof(RenderGrade, exposure) == 8, "the grade parameters follow size and version");

struct RenderTable {
    uint32_t size;
    uint32_t version;
    uint32_t (*capabilities)();
    int (*frame_info)(RenderFrameInfo* out);
    int (*set_grade)(const RenderGrade* grade);
    void (*clear_grade)();
};
constexpr uint32_t kRenderSize = 40;
static_assert(sizeof(RenderTable) == kRenderSize, "nxp.render v1 is 40 bytes");
static_assert(offsetof(RenderTable, set_grade) == 24, "set_grade follows capabilities and frame_info");

constexpr uint32_t kRenderCapGrade = 1u << 0;
constexpr uint32_t kRenderCapPicture = 1u << 1;
constexpr uint32_t kRenderCapDepth = 1u << 2;
constexpr uint32_t kRenderCapDepthOfField = 1u << 3;

// ---- nxp.graphics, version 1 ------------------------------------------------
// Read-only graphics capability, presentation state and frame timing. Mirrors
// NxpGraphicsApi in Trinity's include/nxp/nxp.h; no backend handle crosses it.

struct GraphicsInfo {
    uint32_t size;
    uint32_t version;
    uint32_t capabilities;
    uint32_t flags;
    uint32_t output;
    uint32_t depth_format;
    uint32_t width;
    uint32_t height;
    uint32_t samples;
    float paper_white_nits;
    float peak_nits;
    char renderer[24];
    char upscaler[24];
    char frame_generation[24];
    char postfx_effect[24];
};
constexpr uint32_t kGraphicsInfoSize = 140;
static_assert(sizeof(GraphicsInfo) == kGraphicsInfoSize, "nxp.graphics info is 140 bytes");
static_assert(offsetof(GraphicsInfo, renderer) == 44, "the fixed strings follow the numeric fields");

struct GraphicsStats {
    uint32_t size;
    uint32_t version;
    uint32_t valid;
    uint32_t reserved;
    uint64_t frames;
    double avg_ms;
    double max_ms;
    double fps;
    double low1_fps;
    double gpu_ms;
};
constexpr uint32_t kGraphicsStatsSize = 64;
static_assert(sizeof(GraphicsStats) == kGraphicsStatsSize, "nxp.graphics stats is 64 bytes");

struct GraphicsTable {
    uint32_t size;
    uint32_t version;
    uint32_t (*capabilities)();
    int (*info)(GraphicsInfo* out);
    int (*stats)(GraphicsStats* out);
};
constexpr uint32_t kGraphicsSize = 32;
static_assert(sizeof(GraphicsTable) == kGraphicsSize, "nxp.graphics v1 is 32 bytes");
static_assert(offsetof(GraphicsTable, stats) == 24, "stats is the last entry");

constexpr uint32_t kGraphicsCapPostfx = 1u << 0;
constexpr uint32_t kGraphicsCapSharpen = 1u << 1;
constexpr uint32_t kGraphicsCapUpscaleSpatial = 1u << 2;
constexpr uint32_t kGraphicsCapUpscaleTemporal = 1u << 3;
constexpr uint32_t kGraphicsCapFramegen = 1u << 4;
constexpr uint32_t kGraphicsCapHdr = 1u << 5;
constexpr uint32_t kGraphicsCapDepthInfo = 1u << 6;
constexpr uint32_t kGraphicsCapMotionVectors = 1u << 7;
constexpr uint32_t kGraphicsCapProfiles = 1u << 8;
constexpr uint32_t kGraphicsCapDiagnostics = 1u << 9;
constexpr uint32_t kGraphicsCapFrameStats = 1u << 10;
constexpr uint32_t kGraphicsCapGpuMetrics = 1u << 11;

constexpr uint32_t kGraphicsFlagPostfxActive = 1u << 0;
constexpr uint32_t kGraphicsFlagSharpenActive = 1u << 1;
constexpr uint32_t kGraphicsFlagFramegenActive = 1u << 2;
constexpr uint32_t kGraphicsFlagHdrScene = 1u << 3;
constexpr uint32_t kGraphicsFlagHdrOutput = 1u << 4;
constexpr uint32_t kGraphicsFlagEffectActive = 1u << 5;

constexpr uint32_t kGraphicsOutputUnknown = 0xffu;
constexpr uint32_t kGraphicsOutputSdr8 = 0u;
constexpr uint32_t kGraphicsOutputHdr10 = 1u;
constexpr uint32_t kGraphicsOutputScrgb = 2u;
constexpr uint32_t kGraphicsDepthUnknown = 0xffu;

// The renderer reports its current frame extent and output kind through a
// binding, so info() can fill width/height/output without exposing a handle.
struct GraphicsFrame {
    uint32_t width;
    uint32_t height;
    uint32_t output;
    bool known;
};
using GraphicsFrameSink = std::function<GraphicsFrame()>;

// Values of status(). Never change these: they are the public contract.
constexpr int kCaptureUnknown = 0;
constexpr int kCapturePending = 1;
constexpr int kCaptureWritten = 2;
constexpr int kCaptureFailed = 3;

// ---- nxp.notice, version 1 --------------------------------------------------
// Host-rendered player notifications. The layout mirrors NxpNoticeApi in
// include/nxp/nxp.h. Levels are NXP_LOG_ERROR..NXP_LOG_DEBUG plus 4 (success).
struct NoticeTable {
    uint32_t size;
    uint32_t version;
    void (*post)(int level, const char* text);
};
constexpr uint32_t kNoticeSize = 16;
static_assert(sizeof(NoticeTable) == kNoticeSize, "nxp.notice v1 is 16 bytes");
static_assert(offsetof(NoticeTable, post) == 8, "nxp.notice post follows size and version");

// ---- input ------------------------------------------------------------------

// The plugin id rule from the NXP contract: 1..96 bytes of [A-Za-z0-9._-].
bool input_valid_id(const char* plugin_id);

// Grants input unless another plugin owns it. A repeat hold by the owner is
// granted; one release ends it. False when refused or the id is invalid.
bool input_hold(const char* plugin_id);
void input_release(const char* plugin_id);

// Host shutdown and failed plugin init: never leave input captured.
void input_release_all();

// The gate: true while a plugin holds input. Safe and cheap on the input path.
bool input_captured();
std::string input_owner();

const InputTable* input_table();

// ---- nxp.host, version 1 ----------------------------------------------------------------------------------------------------
// Trinity's shared host description (include/nxp/nxp.h, NXP_INTERFACE_HOST): the same identity a launcher-side plugin reads
// from the root table, offered as a versioned interface so a code mod discovers it through get_interface like every other
// optional feature instead of inferring it from the API version. api_version is the NxModApi version this runtime serves;
// abi_version is the NXP ABI (1).
//
// game_language is Trinity's appended member, a BCP-47 tag ("en-US", "ja-JP", ...) naming the language the game is
// configured to use, not the operating system locale. The runtime publishes the long table (kHostInfoSize) with the tag and
// NXP_CAP_GAME_LANGUAGE set whenever the profile names a language; a host that cannot tell publishes the short table and
// leaves the bit clear, and the plugin then uses its own default. The string is host-owned and valid for the run.
struct HostInfo {
    uint32_t size;
    uint32_t version;
    uint32_t api_version;
    uint32_t abi_version;
    const char* host_id;
    const char* host_name;
    const char* host_version;
    uint32_t capabilities;
    const char* game_language;
};
constexpr uint32_t kHostInfoShortSize = 44;   // through capabilities
constexpr uint32_t kHostInfoSize = 56;        // with the appended game_language
static_assert(sizeof(HostInfo) == kHostInfoSize, "nxp.host v1 is 56 bytes");
static_assert(offsetof(HostInfo, capabilities) == 40, "capabilities follow the three strings");
static_assert(offsetof(HostInfo, game_language) == 48, "game_language is appended");

// Capability bits (NXP_CAP_*, Trinity's include/nxp/nxp.h). get_interface stays authoritative for every one of them: a
// bit says the host has the feature, the interface says how. Only the bits this runtime can answer for are set.
constexpr uint32_t kCapHostInfo = 1u << 0;
constexpr uint32_t kCapLog = 1u << 1;
constexpr uint32_t kCapUiPanel = 1u << 2;
constexpr uint32_t kCapUiWidgets = 1u << 3;
constexpr uint32_t kCapSettings = 1u << 4;
constexpr uint32_t kCapFiles = 1u << 5;
constexpr uint32_t kCapFrame = 1u << 6;
constexpr uint32_t kCapRegistry = 1u << 7;
constexpr uint32_t kCapNxmod = 1u << 8;
constexpr uint32_t kCapInput = 1u << 9;
constexpr uint32_t kCapCapture = 1u << 10;
constexpr uint32_t kCapGameLanguage = 1u << 11;
constexpr uint32_t kCapRender = 1u << 12;
constexpr uint32_t kCapNotice = 1u << 13;
constexpr uint32_t kCapGraphics = 1u << 14;

// Trinity's canonical tags (NXP_LANGUAGE_*, include/nxp/nxp.h), in nn::settings Language order (include/nxrt/services.h).
// A host maps its own language setting to one of these instead of inventing a spelling; they compare case-insensitively.
inline constexpr const char* kLanguageJaJp = "ja-JP";
inline constexpr const char* kLanguageEnUs = "en-US";
inline constexpr const char* kLanguageFrFr = "fr-FR";
inline constexpr const char* kLanguageDeDe = "de-DE";
inline constexpr const char* kLanguageItIt = "it-IT";
inline constexpr const char* kLanguageEsEs = "es-ES";
inline constexpr const char* kLanguageZhCn = "zh-CN";
inline constexpr const char* kLanguageKoKr = "ko-KR";
inline constexpr const char* kLanguageNlNl = "nl-NL";
inline constexpr const char* kLanguagePtPt = "pt-PT";
inline constexpr const char* kLanguageRuRu = "ru-RU";
inline constexpr const char* kLanguageZhTw = "zh-TW";
inline constexpr const char* kLanguageEnGb = "en-GB";
inline constexpr const char* kLanguageFrCa = "fr-CA";
inline constexpr const char* kLanguageEs419 = "es-419";
inline constexpr const char* kLanguageZhHans = "zh-Hans";
inline constexpr const char* kLanguageZhHant = "zh-Hant";
inline constexpr const char* kLanguagePtBr = "pt-BR";

// The NXP tag for an nn::settings Language value (0 = Japanese ... 17 = BrazilianPortuguese), or nullptr for a value NXP has
// no tag for. Declared so a test can check every value, not only the configured one.
const char* language_tag(uint32_t language);

// The host description table, filled on first use (src/services/mod_nxp_host.cpp).
const HostInfo* host_table();

// ---- capture ----------------------------------------------------------------

// The host's PNG writer: takes the next presented frame and calls done(ok) when
// the file exists or the write failed. Returning false means the sink cannot
// take a request right now (for example the renderer is already capturing).
using CaptureDone = std::function<void(bool ok)>;
using CaptureSink = std::function<bool(const std::string& path, CaptureDone done)>;

// Binds the renderer-backed sink. Requests are served one at a time: a request
// made while another is in flight waits for it instead of overwriting the
// renderer's single screenshot slot.
void capture_bind(CaptureSink sink);
void capture_unbind();                   // fails anything still pending
const CaptureTable* capture_table();     // NULL while unbound: no capability advertised
uint32_t capture_request(const char* utf8_path);
int capture_status(uint32_t id);
std::string capture_error(uint32_t id);
bool capture_valid_path(const char* utf8_path);
void capture_reset_for_tests();

// ---- render -----------------------------------------------------------------

// The capabilities this host serves: picture only (contrast, saturation, black,
// gamma through the present step's picture pass). This runtime has no scene grade,
// depth or depth of field pass for a plugin, so those bits are not advertised.
uint32_t render_capabilities();

// 0 while the host has no frame to describe; never fills a smaller struct
// partially. EmblemWeave answers 0 until a renderer is bound.
int render_frame_info(RenderFrameInfo* out);

// Copies and applies the grade. 0 rejects the whole call (bad size, version,
// range or unknown effect) and changes nothing. Contrast, saturation, black and
// gamma replace the player's picture controls while the grade is active
// (extras::set_mod_picture); exposure, shadows and highlights are validated but
// have no pass here. The picture pass runs before the screenshot copy, so an
// accepted grade changes the pixels a capture reads back.
int render_set_grade(const RenderGrade* grade);
void render_clear_grade();

// An optional listener (tests): an accepted grade is pushed to it as soon as it
// changes (and once when binding). An empty sink unbinds. This runtime's
// renderer binds none; it reads extras::picture_live().
using GradeSink = std::function<void(bool active, const RenderGrade& grade)>;
void render_bind(GradeSink sink);

const RenderTable* render_table();
void render_reset_for_tests();

// ---- notice -----------------------------------------------------------------

// Always present: the runtime owns the notification queue even without a
// graphics overlay (notices simply wait until a renderer polls them).
const NoticeTable* notice_table();

// ---- graphics ---------------------------------------------------------------

// The capabilities this runtime serves through nxp.graphics. It reports the
// live post-processing/upscaling/HDR state and frame timing; it does not expose
// depth or motion-vector resources and does not manage profiles.
uint32_t graphics_capabilities();
int graphics_info(GraphicsInfo* out);
int graphics_stats(GraphicsStats* out);
void graphics_bind(GraphicsFrameSink sink);
const GraphicsTable* graphics_table();
void graphics_reset_for_tests();

}  // namespace nxrt::nxmod::nxp
