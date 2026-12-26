// SPDX-License-Identifier: GPL-3.0-or-later
// nxp.host version 1: this runtime's identity as a versioned interface (NxModApi get_interface). Trinity's
// include/nxp/nxp.h defines the contract (NXP_INTERFACE_HOST, NxpHostInfoApi); include/nxrt/mod_nxp.h mirrors it with the
// byte layout pinned by static asserts.
//
// The table is built once, on first use, and never changes: the strings are static, and the capabilities describe what a
// code mod can reach through this host. They are advisory only - get_interface stays authoritative, e.g. nxp.capture
// answers NULL while no renderer is bound even though NXP_CAP_CAPTURE is set here.
// Ported from EmblemWeave (github.com/XiONDiGiTaL/EmblemWeave, commit 2edf96c, GPL-3.0-or-later) by XiØN; adapted to this runtime.
#include "nxrt/mod_nxp.h"

#include "nxrt/mod_api.h"
#include "nxrt/mod_notice.h"
#include "nxrt/log.h"
#include "nxrt/services.h"

namespace nxrt::nxmod::nxp {
namespace {

// The build's identity (NXRT_BUILD_COMMIT, when a build defines it). Without it the string is empty rather than an
// invented version.
constexpr const char* kBuildIdentity =
#ifdef NXRT_BUILD_COMMIT
    NXRT_BUILD_COMMIT;
#else
    "";
#endif

// The host's id and name: the ones Trinity's catalog and host detection use for this runtime ("obelisk-chamber",
// shared/catalog.json). A build may override them (NXRT_HOST_ID / NXRT_HOST_NAME).
#if defined(NXRT_HOST_ID)
constexpr const char* kProductId = NXRT_HOST_ID;
#else
constexpr const char* kProductId = "obelisk-chamber";
#endif
#if defined(NXRT_HOST_NAME)
constexpr const char* kProductName = NXRT_HOST_NAME;
#else
constexpr const char* kProductName = "ObeliskChamber";
#endif

}  // namespace

// nn::settings Language -> Trinity's canonical tag. The runtime's own language codes ("en-US", "ja", "fr") are the 8-byte
// strings the settings services return, not BCP-47, so they cannot be published as they are: the tag comes from this table.
const char* language_tag(uint32_t language) {
    using L = ::nxrt::services::Language;
    switch (static_cast<L>(language)) {
    case L::Japanese: return kLanguageJaJp;
    case L::AmericanEnglish: return kLanguageEnUs;
    case L::French: return kLanguageFrFr;
    case L::German: return kLanguageDeDe;
    case L::Italian: return kLanguageItIt;
    case L::Spanish: return kLanguageEsEs;
    case L::Chinese: return kLanguageZhCn;
    case L::Korean: return kLanguageKoKr;
    case L::Dutch: return kLanguageNlNl;
    case L::Portuguese: return kLanguagePtPt;
    case L::Russian: return kLanguageRuRu;
    case L::Taiwanese: return kLanguageZhTw;
    case L::BritishEnglish: return kLanguageEnGb;
    case L::CanadianFrench: return kLanguageFrCa;
    case L::LatinAmericanSpanish: return kLanguageEs419;
    case L::SimplifiedChinese: return kLanguageZhHans;
    case L::TraditionalChinese: return kLanguageZhHant;
    case L::BrazilianPortuguese: return kLanguagePtBr;
    case L::Count: break;
    }
    return nullptr;
}

const HostInfo* host_table() {
    // First use, not process start: the profile (including [system] language) is read from the config on its own first use,
    // and a mod asks for this interface once its DLL is loaded, long after. The table is immutable afterwards, as the
    // contract requires.
    static const HostInfo table = [] {
        HostInfo t{};
        const char* tag = language_tag(static_cast<uint32_t>(::nxrt::services::profile().language));
        t.size = tag ? kHostInfoSize : kHostInfoShortSize;   // the short table says "no language", per the contract
        t.version = kVersion;
        t.api_version = NXMOD_API_VERSION;
        t.abi_version = 1;             // NXP_ABI_VERSION
        t.host_id = kProductId;
        t.host_name = kProductName;
        t.host_version = kBuildIdentity;
        t.capabilities = kCapHostInfo | kCapLog | kCapUiPanel | kCapFrame | kCapNxmod | kCapInput | kCapCapture |
                         kCapRender | kCapNotice | kCapGraphics | (tag ? kCapGameLanguage : 0u);
        t.game_language = tag;
        if (tag) NXLOG_D("mods", "nxp.host: game language %s (%s)", tag, ::nxrt::services::language_code(
                                                                          ::nxrt::services::profile().language));
        return t;
    }();
    return &table;
}

void notice_post_nxp(int level, const char* text) { ::nxrt::modnotice::post("nxp", level, text); }

const NoticeTable* notice_table() {
    static const NoticeTable table = {sizeof(NoticeTable), kVersion, &notice_post_nxp};
    return &table;
}

}  // namespace nxrt::nxmod::nxp
