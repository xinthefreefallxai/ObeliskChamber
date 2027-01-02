// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: the game's addresses in main (offsets from its base), and the field offsets and vtable slots that moved, for
// each supported build of main: 131072 (build DB93B012...) and 1.2.0 (build BDE67CF4...). The game files read them through g_build
// (`const auto& kX = g_build.<file>.kX;`), which build_select() fills at play-mode start from the build ID the boot code read from main's
// header (nxrt::game::main_build_id); on another build it stays zero and the features that need it are not installed (ObeliskChamber_game.cpp).
// Field offsets and slots that are the same in every build stay constants in their own file. The 1.2.0 values were found by matching the
// two builds' code and checked against the same tests the files make when they install (vtable slots, strings, instruction words).
#pragma once
#include <cstdint>
#include <string_view>

namespace nxrt::games::ObeliskChamber {

// Offsets from main for our renderer. Select once before installing hooks or starting readers.
struct Own {
    bool draws_water_reflections() const;
    enum Pass : uint32_t {
#define OC_PASS(symbol, name, old_pc, new_pc) symbol,
#include "ObeliskChamber_graphpasses.inc"
#undef OC_PASS
        PassCount
    };
    uint32_t pass[PassCount];
    uint32_t kEmitter;
    uint32_t kFocalLength;
    uint32_t kEnter;
    uint32_t kBefore;
    uint32_t kAfter;
    uint32_t kLeave;
    uint32_t kDepthListReady;
    uint32_t kEffectFirst;
    uint32_t kEffectSecond;
    uint32_t kDepthReturn;
    uint32_t kSightBody;
    uint32_t kListReady;
    uint32_t kCurve;
    uint32_t kTransparentOutline;
    uint32_t kMapMask;
    uint32_t kMask;
    uint32_t kOutline;
    uint32_t kSpeeds;
    uint32_t kPrimitiveModes;
    uint32_t kColorBuffer;
    uint32_t kSystemTable;
    uint32_t kMeshTable;
    uint32_t kViewTable;
    uint32_t kDecalObject;
    uint32_t kDecalCallback;
    uint32_t kAO;
    uint32_t kWorldAO;
    uint32_t kCharaSetting;
    uint32_t kCharaSceneSetting;
    uint32_t kSilhouette;
    uint32_t kShadowColor;
    uint32_t kContact;
    uint32_t kWaterReflection;
    uint32_t kProbeTask;
    uint32_t kDisplayUnits;
    uint32_t kShadowCamera;
    uint32_t kOutlineClosure;
    uint32_t kOutlineTable;
    uint32_t kCharaDepthClosure;
    uint32_t kCharaDepthTable;
    uint32_t kColorClosure;
    uint32_t kColorTable;
    uint32_t kTransparentClosure;
    uint32_t kTransparentTable;
    uint32_t kTransparentOutlineClosure;
    uint32_t kDepthClosure;
    uint32_t kDepthTable;
    uint32_t kSkyNode;
    uint32_t kBufferHolder;
    uint32_t kForwardNode;
    uint32_t kSpotNode;
    uint32_t kExposureNode;
    uint32_t kFogNode;
    uint32_t kHeightFogNode;
    uint32_t kSkyBlurNode;
    uint32_t kSightClosure;
    uint32_t kSightNode;
    uint32_t kBloomGenerateNode;
    uint32_t kBloomCompositeNode;
    uint32_t kLutNode;
    uint32_t kCapsuleClosure;
    uint32_t kCapsuleNode;
    uint32_t kDeferredClosure;
    uint32_t kDeferredNode;
    uint32_t kShadowClosure;
    uint32_t kShadowNode;
    uint32_t kShadowClearClosure;
    uint32_t kShadowClearNode;
    uint32_t kLocalShadowClosure;
    uint32_t kLocalShadowNode;
    uint32_t kCharaShadowClosure;
    uint32_t kCharaShadowNode;
    uint32_t kSelfShadowClosure;
    uint32_t kSelfShadowNode;
    uint32_t kCrowdTable;
    uint32_t kGrassNear;
    uint32_t kGrassFar;
    uint32_t kScreenArea;
    uint32_t kScreenAreaType;
    uint32_t kPropsTable;
    uint32_t kWorldSlot;
    uint32_t kBattleSlot;
    uint32_t kDisplayBase;
    uint32_t kDisplayStandard;
    uint32_t kDisplayPeak;
    uint32_t kDisplayWhite;
    uint32_t kGraphics;
    uint32_t kTasks;
    uint32_t kViewKind;
    uint32_t kLayerNames;
    uint32_t kClock;
    uint32_t kManager;
    uint32_t kStepClock;
    uint32_t kNameLookup;             // finds a parameter of a material by its name (ObeliskChamber_own_guard.h)
};

struct BuildTable {
    const Own* own = nullptr;
    const char* version = nullptr;    // the update, as players see it
    const char* build_id = nullptr;   // main's build ID: the first 20 bytes, upper-case hex
    struct Play {   // ObeliskChamber_play.cpp (main offsets)
        uint64_t kGraphics;
        uint64_t kGameplayTargetStore;
        uint64_t kTimeManager;
        uint64_t kStepChoice;
        uint64_t kCursorStepX;
        uint64_t kCursorStepY;
        uint64_t kMovieSelect;
        uint64_t kMovieCount;
    } play;
    struct Frame {   // ObeliskChamber_frame.cpp (main offsets)
        uint32_t kMovkOffs[34];
        uint32_t kClothPhase;
        uint32_t kClothBlend;
        uint32_t kClothDamp;
        uint32_t kClothWind;
        uint32_t kClothPull;
        uint32_t kQuakeStart;
        uint32_t kQuakeEnd;
        uint32_t kTextStep;
        uint32_t kIllusion;
        uint32_t kLookAt;
        uint32_t kMapAngle;
        uint32_t kMapHeight;
        uint32_t kMapTimer;
        uint32_t kSubsteps;
        uint32_t kMarqueeSpeed;
        uint32_t kMarqueeDelay;
        uint32_t kMarqueeLerp;
        uint32_t kTurnRelease[4];
        uint32_t kTurnAngle[4];
        uint32_t kStoreGameplay;
        uint32_t kStoreMenuA;
        uint32_t kStoreMenuB;
        uint32_t kDieCb;
        uint32_t kVoiceBusy;
        uint32_t kUnitTableGot;
        uint32_t kSpineManager;
        uint32_t kSpinePose;
    } frame;
    struct Realstep {   // ObeliskChamber_realstep.cpp (main offsets)
        uint64_t kTimeManager;
        uint32_t kSiteOffs[60];
    } realstep;
    struct Wide {   // ObeliskChamber_wide.cpp (main offsets)
        uint64_t kCameraUpdate;
        uint64_t kProjSet;
        uint64_t kPictureCalc;
        uint64_t kWindowCalc;
        uint64_t kScissor;
        uint64_t kMarkersS1[12];
        uint64_t kMarkerS2;
        uint64_t kEdgeMarker;
        uint64_t kSpotCull;
        uint64_t kSpotCull2;
        uint64_t kRouteXTests[14];
        uint64_t kRouteBounds;
        uint64_t kFxOrtho;
        uint64_t kFxScissor1;
        uint64_t kFxScissor2;
        uint64_t kFxEnd;
        uint64_t kFxWorldRet;        // the return address of 0xb76680's call from gfxa::MainPassEffect::Setup3DPass (effects drawn with the 3D scene)
        uint64_t kStatGraph;
        uint64_t kDotsStart;
        uint64_t kDotsEnd;
        uint64_t kLinesStart;
        uint64_t kLinesEnd;
        uint64_t kMovieTarget;
        uint64_t kMovieDraw;
        uint64_t kRegionGetRtti;
        uint64_t kSetupRttiRet;
        uint64_t kFrameRttiRet;
        uint64_t kWrapperVt;
        uint64_t kTalkCallbackVt;
        uint64_t kCaptureInfoVt;
        // found by the Dec 2026 audit; 0 where a build has no mapping (that hook group is then left out, with a log line)
        uint64_t kMinimapNdc[6];
        uint64_t kGmapFxTests[5];
        uint64_t kGmapFxRestore;
        uint64_t kUnitInfoGate;
        uint64_t kCullArea[3];
        uint64_t kPopupBox;          // battle popups: s13 = 1920 just loaded
        uint64_t kSpotInfoBounds[2]; // world map spot info: x against -300, against 2220
        uint64_t kSpotInfoFade;      // ... its fade: `fdiv s0, s0, s1` with s1 = 960
        uint64_t kHudSetup;          // [fefw] ultrawide_hud: layout setup, layout built, layout Calculate, layout destructor
        uint64_t kHudBuilt;
        uint64_t kHudCalc;
        uint64_t kHudLayoutDtor;
        uint64_t kHelpBalloon[4];    // left test, left push, right test, right push
        uint64_t kHelpCursor;
        uint64_t kMouseClamp[2];     // the game pointer's x clamp in 0x19c6ea0: before the add, after the store
        uint64_t kSliceCalcEnd;      // [fefw] ultrawide_images: Picture::Calculate's end (x19 = the pane, x20 = the draw info)
        uint64_t kSliceDraw;         // ... Pane::Draw's `blr` to DrawSelf (x0 = the pane, x1 = the draw info, x2 = the command buffer, x8 = DrawSelf)
    } wide;
    struct Res {   // ObeliskChamber_res.cpp (main offsets)
        uint64_t kConfigs;
        uint64_t kSettingsChanged;
        uint64_t kGraphicsGot;
    } res;
    struct Crowd {   // ObeliskChamber_crowd.cpp (main offsets)
        uint64_t kHubRadius;
        uint64_t kCrowdBudget[3];
        uint64_t kModelLimit;
    } crowd;
    struct Camera {   // ObeliskChamber_camera.cpp (main offsets)
        uint64_t kSpeedFn;
        uint64_t kAtPad;
        uint64_t kAtMouse;
        uint64_t kAtReturn;
        uint64_t kMouseTop;
    } camera;
    struct Shake {   // ObeliskChamber_shake.cpp (main offsets)
        uint64_t kCombat;
        uint64_t kShared[3];
        uint64_t kDemo;
    } shake;
    struct Filecache {   // ObeliskChamber_filecache.cpp (main offsets)
        uint64_t kFileBudget;
        uint64_t kFileUsed;
        uint64_t kBudgetStore;
        uint64_t kUsedAdd;
    } filecache;
    struct Mouse {   // ObeliskChamber_mouse.cpp (main offsets)
        uint64_t kInputGot;
        uint64_t kMouseSystem;
    } mouse;
    struct Atkprobe {   // ObeliskChamber_atkprobe.cpp (main offsets)
        uint64_t kSetOutputReceiver;
        uint64_t kVoiceStart;
    } atkprobe;
    struct Twprobe {   // ObeliskChamber_twprobe.cpp (main offsets)
        uint64_t kTextBoxVt;
        uint64_t kTextBoxExVt;
        uint64_t kPrintA;
        uint64_t kPrintB;
        uint64_t kTextBoxUpdate;
    } twprobe;
    struct Menu {   // the menu class (BasicMenu) shared by sysmenu, optmenu and saveslot: field offsets and vtable slots
        int kMenuSlots;
        int kMSlotOnInit;
        int kMSlotHelp;
        int kMSlotMinus;
        int kMSlotBuild;
        int kMSlotKeyHelp;
        uint64_t kMenuCurrent;
        uint64_t kMenuTab;
        uint64_t kMenuCursorA;
        uint64_t kMenuCursorB;
        uint64_t kMenuLayout;
        uint64_t kMenuCount;
        uint64_t kMenuTop;
        uint64_t kMenuLines;
        uint64_t kMenuState;
        int kMSlotClose;
        uint64_t kMenuItems;
        uint64_t kMenuItems2;
    } menu;
    struct Sysmenu {   // ObeliskChamber_sysmenu.cpp (main offsets)
        uint64_t kSystemACall;
        uint64_t kAllocate;
        uint64_t kAddItem;
        uint64_t kHeapGot;
        uint64_t kVtSystem;
        uint64_t kVtMouseGuide;
        uint64_t kVtExitTitle;
    } sysmenu;
    struct Optmenu {   // ObeliskChamber_optmenu.cpp (main offsets)
        uint64_t kCreate;
        uint64_t kBuild;
        uint64_t kOnInit;
        uint64_t kHelp;
        uint64_t kMinus;
        uint64_t kKeyHelp;
        uint64_t kAllocate;
        uint64_t kAddItem;
        uint64_t kVecAppend;
        uint64_t kGetPart;
        uint64_t kSetupText;
        uint64_t kReleaseWeak;
        uint64_t kSetText;
        uint64_t kFindAlign;
        uint64_t kAlignUpdate;
        uint64_t kArrow;
        uint64_t kArrowsShow;
        uint64_t kMapNotify;
        uint64_t kItemNext;
        uint64_t kItemPrev;
        uint64_t kItemValue;
        uint64_t kTabInvoke;
        uint64_t kHeapGot;
        uint64_t kVtMenu;
        uint64_t kVtList;
        uint64_t kVtTabFn;
        uint64_t kMapInfo;
        uint64_t kUiCount;
        uint64_t kStrTxt;
        uint64_t kStrInfoTxt;
        uint64_t kStrInfo;
        uint64_t kStrPageTab;
        uint64_t kStrResetMid;
        uint64_t kBaseNext;
        uint64_t kBasePrev;
        uint64_t kPrompt;
        uint64_t kVtResetYes;
        uint64_t kVtResetNo;
        uint64_t kStrResetAsk;
        uint64_t kReportWindow;
        uint64_t kReportClose;
        uint64_t kReportStores[2];
        uint64_t kMenuHandle;
        uint64_t kVtPromptChoice;
        uint64_t kVtExitTitle;
        uint64_t kOptionKey;
        uint64_t kFindOption;
        uint64_t kGetUiBrightness;
        uint64_t kSetUiBrightness;
    } optmenu;
    struct Saveslot {   // ObeliskChamber_saveslot.cpp (main offsets)
        uint64_t kVtContinue;
        uint64_t kVtNewGame;
        uint64_t kVtDelete;
        uint64_t kVtContinueNew;
        uint64_t kVtSave[3];
        uint64_t kGetText;
        uint64_t kContinueA;
        uint64_t kNewGameA;
        uint64_t kDeleteA;
        uint64_t kVtDeleteYes;
        uint64_t kDeleteYes;
        uint64_t kSaveA;
        uint64_t kContinueNewA;
        uint64_t kBaseNext;
        uint64_t kBasePrev;
        uint64_t kBaseDecidable;
        uint64_t kHeroName;
        uint64_t kGameState;
        uint64_t kSetCurrent;
        uint64_t kPendingLoad;
        uint64_t kProcEnd;
        uint64_t kMainSeq;
        uint64_t kContinuePrompt;
        uint64_t kVtContinueFn;
        uint64_t kContinueFnInvoke;
        uint64_t kVtPromptYes;
        uint64_t kVtPromptNo;
        uint64_t kPromptYes;
        uint64_t kReadReport;
        uint64_t kSetMessage;
        uint64_t kFillReport;
        uint64_t kShowPane;
        uint64_t kVtSaveYes;
        uint64_t kSaveYes;
        uint64_t kVtSaveNo;
        uint64_t kSaveNo;
        uint64_t kSaveMounts;
        uint64_t kSaveTaskVar;
        uint64_t kGameSaveData;
        uint64_t kGlobalObj;
        uint64_t kSaveReadFile;
        uint64_t kStreamBegin;
        uint64_t kGlobalRead;
        uint64_t kStreamEnd;
        uint64_t kExtraDefaults;
    } saveslot;
    struct Modmenu {   // ObeliskChamber_modmenu.cpp (main offsets)
        uint64_t kVtShop;
        uint64_t kGetText;
        uint64_t kShopA;
    } modmenu;
    struct Achieve {   // ObeliskChamber_achieve.cpp (main offsets)
        uint64_t kUnitPool;   // the unit pool object: its unit array at +0x38 (250 units, 0x8b0 bytes each)
    } achieve;
};

constexpr int kMenuSlotsMax = 144;   // the most menu.kMenuSlots of any build: ObeliskChamber_optmenu.cpp sizes its vtable copies by it

extern BuildTable g_build;   // the running build's table; all zero until build_select() finds the build

// Picks the table of the build in nxrt::game::main_build_id() and copies it into g_build. False (and g_build zero) for a build of main this
// module has no table for.
bool build_select(uint64_t base);
// Existing snapshots record the depth hook PC, with no separate build ID.
const Own* own_snapshot_table(uint64_t pc);
// Also used by tools and tests with an explicit build. An unknown ID or base has no renderer addresses.
const Own* own_table(std::string_view id, uint64_t base);
inline const Own& own_addresses() { return *g_build.own; }

}  // namespace nxrt::games::ObeliskChamber
