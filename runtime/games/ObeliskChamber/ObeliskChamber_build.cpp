// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: the tables of ObeliskChamber_build.h, one per supported build of main, and the choice between them.
#include "ObeliskChamber_build.h"

#include <string>

#include "nxrt/game.h"

namespace nxrt::games::ObeliskChamber {
namespace {

constexpr BuildTable k131072 = {
    .version = "131072",
    .build_id = "DB93B0125F4850601D61C3EDDE012F8EB2ECFE77",
    .play =
        {
            .kGraphics = 0x21e60d8,
            .kGameplayTargetStore = 0x7bf1c0,
            .kTimeManager = 0x22a6130,
            .kStepChoice = 0x180ef44,
            .kCursorStepX = 0x7358b8,
            .kCursorStepY = 0x735934,
            .kMovieSelect = 0x1906550,
            .kMovieCount = 0x1906634,
        },
    .frame =
        {
            .kMovkOffs =
                {
                    0x107ead8, 0x1080498, 0x10804c8, 0x1084ee4, 0x1087654, 0x1089590, 0x10896a4, 0x1089844, 0x1089a60, 0x10ad644, 0x1121a5c,
                    0x1121ab0, 0x11271d8, 0x1128580, 0x1129e04, 0x113ed6c, 0x113edb4, 0xab248c, 0xda1f48, 0x14cfdbc, 0xa687e4, 0x112bfc8,
                    0x112c010, 0x11e62c0, 0x133fd18, 0x159b814, 0x16665e8, 0x17cc0e8, 0x17cea74, 0x17cee40, 0x16a8ef8, 0x16a8f40, 0x17cf378,
                    0x17cf474
                },
            .kClothPhase = 0xa686ec,
            .kClothBlend = 0xa68738,
            .kClothDamp = 0xa687f4,
            .kClothWind = 0xa68994,
            .kClothPull = 0xa68a9c,
            .kQuakeStart = 0x11ea5cc,
            .kQuakeEnd = 0x11eb084,
            .kTextStep = 0x115d330,
            .kIllusion = 0x112291c,
            .kLookAt = 0x10d7324,
            .kMapAngle = 0x133fb94,
            .kMapHeight = 0x133feb8,
            .kMapTimer = 0xf3a968,
            .kSubsteps = 0x14cf5dc,
            .kMarqueeSpeed = 0x16a8d6c,
            .kMarqueeDelay = 0x16a8d78,
            .kMarqueeLerp = 0x16a8ef8,
            .kTurnRelease = {0x17cf3fc, 0x17cf444, 0x17cf540, 0x17cf580},
            .kTurnAngle = {0x17cf418, 0x17cf498, 0x17cf55c, 0x17cf5a4},
            .kStoreGameplay = 0x7bf1c0,
            .kStoreMenuA = 0x652960,
            .kStoreMenuB = 0x66af3c,
            .kDieCb = 0x1085350,
            .kVoiceBusy = 0x100100,
            .kUnitTableGot = 0x216b488,
            .kSpineManager = 0x1940d60,
            .kSpinePose = 0x1947e20,
        },
    .realstep =
        {
            .kTimeManager = 0x22a6130,
            .kSiteOffs =
                {
                    0x658bf4, 0x735334, 0x7353f4, 0x735490, 0x735524, 0x7366f8, 0x7383f8, 0x746974, 0x770d70, 0x7734b8, 0x77606c, 0x7c37c8,
                    0x7c3910, 0x7c7a20, 0x86fef8, 0x87108c, 0x87308c, 0x873578, 0xf677a8, 0xf678b0, 0x10073ec, 0x1027018, 0x1027120, 0x10f7c40,
                    0x11126a0, 0x1153078, 0x11579ec, 0x1157be8, 0x11b21c0, 0x11e7700, 0x11f045c, 0x11f236c, 0x11f2418, 0x139c780, 0x139dc4c,
                    0x139de34, 0x13a19a0, 0x13a6cb4, 0x13a7694, 0x13a9174, 0x13aa5b0, 0x13ab74c, 0x16d48f4, 0x1773c3c, 0x1775d8c, 0x17784f4,
                    0x1779168, 0x1780fc8, 0x17aaefc, 0x17b644c, 0x17f6518, 0x17fe164, 0x17fe2b0, 0x17fe400, 0x17fe534, 0x17fed18, 0x196c718,
                    0x196c778, 0x19ef364, 0x1a4194c
                },
        },
    .wide =
        {
            .kCameraUpdate = 0xb51440,
            .kProjSet = 0x576a10,
            .kPictureCalc = 0x595784,
            .kWindowCalc = 0x5af0b8,
            .kScissor = 0x5976d4,
            .kMarkersS1 = {0xb81bfc, 0xd939cc, 0xd943c4, 0xd94528, 0xd94670, 0xd947b8, 0xd94900, 0xd94a44, 0xd94b88, 0xd94ccc, 0x1912700, 0x19131ec},
            .kMarkerS2 = 0xa7f148,
            .kEdgeMarker = 0x18f38c0,
            .kSpotCull = 0x156bf44,
            .kSpotCull2 = 0x156c0fc,
            .kRouteXTests =
                {
                    0x156df34, 0x156e674, 0x156f89c, 0x156f37c, 0x156f3b4, 0x156f3ec, 0x156f424, 0x156f45c, 0x156f494, 0x156f4cc, 0x156f504,
                    0x156ffbc, 0x1570a98, 0x1383588
                },
            .kRouteBounds = 0x156d7fc,
            .kFxOrtho = 0xb768d4,
            .kFxScissor1 = 0xb76bb0,
            .kFxScissor2 = 0xb76cfc,
            .kFxEnd = 0xb76d9c,
            .kFxWorldRet = 0xba98e4,
            .kStatGraph = 0x17d90b0,
            .kDotsStart = 0x16bbe98,
            .kDotsEnd = 0x16bcef8,
            .kLinesStart = 0x16bd704,
            .kLinesEnd = 0x16bdfbc,
            .kMovieTarget = 0x1904b5c,
            .kMovieDraw = 0x1904c20,
            .kRegionGetRtti = 0x1b450,
            .kSetupRttiRet = 0x1945218,
            .kFrameRttiRet = 0x194ad40,
            .kWrapperVt = 0x214de98,
            .kTalkCallbackVt = 0x214e580,
            .kCaptureInfoVt = 0x203f6b0,
            .kMinimapNdc = {0x178f55c, 0x178f6ac, 0x178f7b8, 0x178f908, 0x1790d44, 0x1790e7c},
            .kGmapFxTests = {0x13503c0, 0x14fcfac, 0x155587c, 0x15568d0, 0x1575610},
            .kGmapFxRestore = 0x1575628,
            .kUnitInfoGate = 0x80edb0,
            .kCullArea = {0xb96958, 0xb96a84, 0xb96bc0},
            .kPopupBox = 0x18f382c,
            .kSpotInfoBounds = {0x1692ba4, 0x1692bb8},
            .kSpotInfoFade = 0x1692cb4,
            .kHudSetup = 0x13892b8,
            .kHudBuilt = 0x1389ba8,
            .kHudCalc = 0x57c5f4,
            .kHudLayoutDtor = 0x1388fe0,
            .kHelpBalloon = {0x18d9c54, 0x18d9c60, 0x18d9c7c, 0x18d9c84},
            .kHelpCursor = 0x18e2ee4,
            .kMouseClamp = {0x19c71a0, 0x19c71bc},
            .kSliceCalcEnd = 0x595b38,
            .kSliceDraw = 0x58f4b8,
        },
    .res =
        {
            .kConfigs = 0x223e0b0,
            .kSettingsChanged = 0x22ab001,
            .kGraphicsGot = 0x216a050,
        },
    .crowd =
        {
            .kHubRadius = 0x1041c54,
            .kCrowdBudget = {0x1042680, 0x1042898, 0x1042c20},
            .kModelLimit = 0x1041b18,
        },
    .camera =
        {
            .kSpeedFn = 0xd3f5a0,
            .kAtPad = 0xd3f5b4,
            .kAtMouse = 0xd3f6b8,
            .kAtReturn = 0xd3f76c,
            .kMouseTop = 0xd3f6e0,
        },
    .shake =
        {
            .kCombat = 0x10cb498,
            .kShared = {0xd3589c, 0xe7518c, 0xe9be00},
            .kDemo = 0x11eb59c,
        },
    .filecache =
        {
            .kFileBudget = 0x21a67a8,
            .kFileUsed = 0x2206790,
            .kBudgetStore = 0x651fcc,
            .kUsedAdd = 0x657378,
        },
    .mouse =
        {
            .kInputGot = 0x216a4b0,
            .kMouseSystem = 0x22983a8,
        },
    .atkprobe =
        {
            .kSetOutputReceiver = 0x2a8b00,
            .kVoiceStart = 0x2a76b0,
        },
    .twprobe =
        {
            .kTextBoxVt = 0x1fc9990,
            .kTextBoxExVt = 0x213d4f8,
            .kPrintA = 0x568880,
            .kPrintB = 0x566e80,
            .kTextBoxUpdate = 0x59c320,
        },
    .menu =
        {
            .kMenuSlots = 143,
            .kMSlotOnInit = 84,
            .kMSlotHelp = 88,
            .kMSlotMinus = 114,
            .kMSlotBuild = 128,
            .kMSlotKeyHelp = 142,
            .kMenuCurrent = 0x150,
            .kMenuTab = 0x290,
            .kMenuCursorA = 0x310,
            .kMenuCursorB = 0x328,
            .kMenuLayout = 0x350,
            .kMenuCount = 0x430,
            .kMenuTop = 0x228,
            .kMenuLines = 0x248,
            .kMenuState = 0x160,
            .kMSlotClose = 94,
            .kMenuItems = 0xe8,
            .kMenuItems2 = 0x100,
        },
    .sysmenu =
        {
            .kSystemACall = 0x188b930,
            .kAllocate = 0x652310,
            .kAddItem = 0x1714cc0,
            .kHeapGot = 0x2169fa8,
            .kVtSystem = 0x2127818,
            .kVtMouseGuide = 0x2128ee8,
            .kVtExitTitle = 0x2129828,
        },
    .optmenu =
        {
            .kCreate = 0x16a3f80,
            .kBuild = 0x16a4a00,
            .kOnInit = 0x16a4620,
            .kHelp = 0x16a4710,
            .kMinus = 0x16a48e0,
            .kKeyHelp = 0x16a5940,
            .kAllocate = 0x652310,
            .kAddItem = 0x1714cc0,
            .kVecAppend = 0x6e7500,
            .kGetPart = 0x1592df0,
            .kSetupText = 0x171aec0,
            .kReleaseWeak = 0x1a41fb0,
            .kSetText = 0x1594ed0,
            .kFindAlign = 0x1596b80,
            .kAlignUpdate = 0x56b600,
            .kArrow = 0x15d1600,
            .kArrowsShow = 0x15a50f0,
            .kMapNotify = 0x82a660,
            .kItemNext = 0x16a6a40,
            .kItemPrev = 0x16a6b10,
            .kItemValue = 0x16a6d50,
            .kTabInvoke = 0x16a5d30,
            .kHeapGot = 0x2169fa8,
            .kVtMenu = 0x20ba658,
            .kVtList = 0x20bb2a8,
            .kVtTabFn = 0x20bac60,
            .kMapInfo = 0x220d188,
            .kUiCount = 0x2231f30,
            .kStrTxt = 0x1af52b4,
            .kStrInfoTxt = 0x1b192d8,
            .kStrInfo = 0x1b19081,
            .kStrPageTab = 0x1b083e6,
            .kStrResetMid = 0x1ac44bf,
            .kBaseNext = 0x874dc0,
            .kBasePrev = 0x874dd0,
            .kPrompt = 0x878e20,
            .kVtResetYes = 0x20bad10,
            .kVtResetNo = 0x20bad90,
            .kStrResetAsk = 0x1afac9e,
            .kReportWindow = 0x22a10c0,
            .kReportClose = 0x1618dc0,
            .kReportStores = {0x16da9f4, 0x16daf54},
            .kMenuHandle = 0x17141e0,
            .kVtPromptChoice = 0x20b0530,
            .kVtExitTitle = 0x2129828,
        },
    .saveslot =
        {
            .kVtContinue = 0x20c2d78,
            .kVtNewGame = 0x20c2b08,
            .kVtDelete = 0x20c41e8,
            .kVtContinueNew = 0x20c3168,
            .kVtSave = {0x212ab80, 0x20144e8, 0x214c8c0},
            .kGetText = 0x1718dc0,
            .kContinueA = 0x16d4ae0,
            .kNewGameA = 0x16d4810,
            .kDeleteA = 0x16d6910,
            .kSaveA = 0x188b880,
            .kContinueNewA = 0x16d4ea0,
            .kBaseNext = 0x874dc0,
            .kBasePrev = 0x874dd0,
            .kBaseDecidable = 0x875210,
            .kHeroName = 0x2243348,
            .kGameState = 0x220ab10,
            .kSetCurrent = 0x1713340,
            .kPendingLoad = 0x87e7e0,
            .kProcEnd = 0x65a7a0,
            .kMainSeq = 0x2209640,
            .kContinuePrompt = 0x881540,
            .kVtContinueFn = 0x20c30e8,
            .kContinueFnInvoke = 0x16d4e00,
            .kVtPromptYes = 0x20c7050,
            .kVtPromptNo = 0x20c70d0,
            .kPromptYes = 0x16dd880,
            .kVtSaveNo = 0x20c6dd0,
            .kSaveNo = 0x16dd210,
            .kSaveMounts = 0x21a68e0,
            .kSaveTaskVar = 0x22a60d0,
            .kGameSaveData = 0x222eb08,
            .kGlobalObj = 0x2231880,
            .kSaveReadFile = 0x87f800,
            .kStreamBegin = 0x65ec20,
            .kGlobalRead = 0x8b2490,
            .kStreamEnd = 0x65f880,
            .kExtraDefaults = 0x9264c0,
        },
    .modmenu =
        {
            .kVtShop = 0x20c46d8,
            .kGetText = 0x1718dc0,
            .kShopA = 0x16d7330,
        },
    .achieve =
        {
            .kUnitPool = 0x220a350,
        },
};

constexpr BuildTable k120 = {
    .version = "1.2.0",
    .build_id = "BDE67CF40E0FE77113188F3AA9D01DD545C6B536",
    .play =
        {
            .kGraphics = 0x22260d8,
            .kGameplayTargetStore = 0x7bf6e0,
            .kTimeManager = 0x22e6ec0,
            .kStepChoice = 0x1838a24,
            .kCursorStepX = 0x735c18,
            .kCursorStepY = 0x735c94,
            .kMovieSelect = 0x1935390,
            .kMovieCount = 0x1935474,
        },
    .frame =
        {
            .kMovkOffs =
                {
                    0x1087078, 0x1088a38, 0x1088a68, 0x108d484, 0x108fbf4, 0x1091b30, 0x1091c44, 0x1091de4, 0x1092000, 0x10b5be4, 0x112a1bc,
                    0x112a210, 0x112f938, 0x1130ce0, 0x1132564, 0x114750c, 0x1147554, 0xab846c, 0xda8ce8, 0x14e9e9c, 0xa6e7c4, 0x1134728,
                    0x1134770, 0x11eee60, 0x1348b18, 0x15b5a14, 0x16847c8, 0x17ebce8, 0x17ee674, 0x17eea40, 0x16c7598, 0x16c75e0, 0x17eef78,
                    0x17ef074
                },
            .kClothPhase = 0xa6e6cc,
            .kClothBlend = 0xa6e718,
            .kClothDamp = 0xa6e7d4,
            .kClothWind = 0xa6e974,
            .kClothPull = 0xa6ea7c,
            .kQuakeStart = 0x11f31ac,
            .kQuakeEnd = 0x11f3c64,
            .kTextStep = 0x1165ad0,
            .kIllusion = 0x112b07c,
            .kLookAt = 0x10df9c4,
            .kMapAngle = 0x1348994,
            .kMapHeight = 0x1348cb8,
            .kMapTimer = 0xf41b88,
            .kSubsteps = 0x14e96bc,
            .kMarqueeSpeed = 0x16c740c,
            .kMarqueeDelay = 0x16c7418,
            .kMarqueeLerp = 0x16c7598,
            .kTurnRelease = {0x17eeffc, 0x17ef044, 0x17ef140, 0x17ef180},
            .kTurnAngle = {0x17ef018, 0x17ef098, 0x17ef15c, 0x17ef1a4},
            .kStoreGameplay = 0x7bf6e0,
            .kStoreMenuA = 0x652960,
            .kStoreMenuB = 0x66af3c,
            .kDieCb = 0x108d8f0,
            .kVoiceBusy = 0x100100,
            .kUnitTableGot = 0x21b11b8,
            .kSpineManager = 0x196ffe0,
            .kSpinePose = 0x19770a0,
        },
    .realstep =
        {
            .kTimeManager = 0x22e6ec0,
            .kSiteOffs =
                {
                    0x658bf4, 0x735694, 0x735754, 0x7357f0, 0x735884, 0x736a58, 0x738758, 0x746db4, 0x771550, 0x773c98, 0x77684c, 0x7c3ce8,
                    0x7c3e30, 0x7c7f40, 0x870198, 0x87132c, 0x87332c, 0x873818, 0xf6ea28, 0xf6eb30, 0x100ebcc, 0x102ec78, 0x102ed80, 0x11002c0,
                    0x111ae00, 0x115b818, 0x116018c, 0x1160388, 0x11bad40, 0x11f02e0, 0x11f903c, 0x11faf4c, 0x11faff8, 0x13a62c0, 0x13a778c,
                    0x13a7974, 0x13ab500, 0x13b0814, 0x13b11f4, 0x13b2cf4, 0x13b4130, 0x13b52cc, 0x16f3094, 0x179327c, 0x17953cc, 0x1797b34,
                    0x17987a8, 0x17a0608, 0x17ca5dc, 0x17d5b2c, 0x181fff8, 0x1827c44, 0x1827d90, 0x1827ee0, 0x1828014, 0x18287f8, 0x199c018,
                    0x199c078, 0x1a1f184, 0x1a7182c
                },
        },
    .wide =
        {
            .kCameraUpdate = 0xb57800,
            .kProjSet = 0x576a10,
            .kPictureCalc = 0x595784,
            .kWindowCalc = 0x5af0b8,
            .kScissor = 0x5976d4,
            .kMarkersS1 = {0xb87fbc, 0xd9a76c, 0xd9b164, 0xd9b2c8, 0xd9b410, 0xd9b558, 0xd9b6a0, 0xd9b7e4, 0xd9b928, 0xd9ba6c, 0x1941540, 0x194202c},
            .kMarkerS2 = 0xa85128,
            .kEdgeMarker = 0x1922700,
            .kSpotCull = 0x1586144,
            .kSpotCull2 = 0x15862fc,
            .kRouteXTests =
                {
                    0x1588134, 0x1588874, 0x1589a9c, 0x158957c, 0x15895b4, 0x15895ec, 0x1589624, 0x158965c, 0x1589694, 0x15896cc, 0x1589704,
                    0x158a1bc, 0x158ac98, 0x138cc68
                },
            .kRouteBounds = 0x15879fc,
            .kFxOrtho = 0xb7cc94,
            .kFxScissor1 = 0xb7cf70,
            .kFxScissor2 = 0xb7d0bc,
            .kFxEnd = 0xb7d15c,
            .kFxWorldRet = 0xbafce4,
            .kStatGraph = 0x17f8d30,
            .kDotsStart = 0x16da538,
            .kDotsEnd = 0x16db598,
            .kLinesStart = 0x16dbda4,
            .kLinesEnd = 0x16dc65c,
            .kMovieTarget = 0x193399c,
            .kMovieDraw = 0x1933a60,
            .kRegionGetRtti = 0x1b450,
            .kSetupRttiRet = 0x1974498,
            .kFrameRttiRet = 0x1979fc0,
            .kWrapperVt = 0x2192b58,
            .kTalkCallbackVt = 0x2193240,
            .kCaptureInfoVt = 0x207eb90,
            .kMinimapNdc = {0x17aeb9c, 0x17aecec, 0x17aedf8, 0x17aef48, 0x17b0434, 0x17b056c},
            .kGmapFxTests = {0x13599a0, 0x151710c, 0x156f9dc, 0x1570a30, 0x158f810},
            .kGmapFxRestore = 0x158f828,
            .kUnitInfoGate = 0x80ec10,
            .kCullArea = {0xb9cd58, 0xb9ce84, 0xb9cfc0},
            .kPopupBox = 0x192266c,
            .kSpotInfoBounds = {0x16b1104, 0x16b1118},
            .kSpotInfoFade = 0x16b1214,
            .kHudSetup = 0x1392df8,
            .kHudBuilt = 0x13936e8,
            .kHudCalc = 0x57c5f4,
            .kHudLayoutDtor = 0x1392b20,
            .kHelpBalloon = {0x1908834, 0x1908840, 0x190885c, 0x1908864},
            .kHelpCursor = 0x1911d44,
            .kMouseClamp = {0x19f6ce0, 0x19f6cfc},
            .kSliceCalcEnd = 0x595b38,
            .kSliceDraw = 0x58f4b8,
        },
    .res =
        {
            .kConfigs = 0x227e1e8,
            .kSettingsChanged = 0x22ec001,
            .kGraphicsGot = 0x21afd78,
        },
    .crowd =
        {
            .kHubRadius = 0x10499d4,
            .kCrowdBudget = {0x104a400, 0x104a618, 0x104a9a0},
            .kModelLimit = 0x1049898,
        },
    .camera =
        {
            .kSpeedFn = 0xd461c0,
            .kAtPad = 0xd461d4,
            .kAtMouse = 0xd462d8,
            .kAtReturn = 0xd4638c,
            .kMouseTop = 0xd46300,
        },
    .shake =
        {
            .kCombat = 0x10d3b38,
            .kShared = {0xd3c4bc, 0xe7c1cc, 0xea2f20},
            .kDemo = 0x11f417c,
        },
    .filecache =
        {
            .kFileBudget = 0x21e67a8,
            .kFileUsed = 0x2246790,
            .kBudgetStore = 0x651fcc,
            .kUsedAdd = 0x657378,
        },
    .mouse =
        {
            .kInputGot = 0x21b01d8,
            .kMouseSystem = 0x22d90b8,
        },
    .atkprobe =
        {
            .kSetOutputReceiver = 0x2a8b00,
            .kVoiceStart = 0x2a76b0,
        },
    .twprobe =
        {
            .kTextBoxVt = 0x2008990,
            .kTextBoxExVt = 0x2182098,
            .kPrintA = 0x568880,
            .kPrintB = 0x566e80,
            .kTextBoxUpdate = 0x59c320,
        },
    .menu =
        {
            .kMenuSlots = 144,
            .kMSlotOnInit = 85,
            .kMSlotHelp = 89,
            .kMSlotMinus = 115,
            .kMSlotBuild = 129,
            .kMSlotKeyHelp = 143,
            .kMenuCurrent = 0x170,
            .kMenuTab = 0x2b0,
            .kMenuCursorA = 0x330,
            .kMenuCursorB = 0x348,
            .kMenuLayout = 0x370,
            .kMenuCount = 0x450,
            .kMenuTop = 0x248,
            .kMenuLines = 0x268,
            .kMenuState = 0x180,
            .kMSlotClose = 95,
            .kMenuItems = 0x100,
            .kMenuItems2 = 0x118,
        },
    .sysmenu =
        {
            .kSystemACall = 0x18b7c30,
            .kAllocate = 0x652310,
            .kAddItem = 0x17336e0,
            .kHeapGot = 0x21afcd0,
            .kVtSystem = 0x216c300,
            .kVtMouseGuide = 0x216d9d0,
            .kVtExitTitle = 0x216e310,
        },
    .optmenu =
        {
            .kCreate = 0x16c25e0,
            .kBuild = 0x16c3060,
            .kOnInit = 0x16c2c80,
            .kHelp = 0x16c2d70,
            .kMinus = 0x16c2f40,
            .kKeyHelp = 0x16c3fa0,
            .kAllocate = 0x652310,
            .kAddItem = 0x17336e0,
            .kVecAppend = 0x6e75e0,
            .kGetPart = 0x15acff0,
            .kSetupText = 0x1739960,
            .kReleaseWeak = 0x1a72820,
            .kSetText = 0x15af0d0,
            .kFindAlign = 0x15b0d80,
            .kAlignUpdate = 0x56b600,
            .kArrow = 0x15ed160,
            .kArrowsShow = 0x15bf330,
            .kMapNotify = 0x82a660,
            .kItemNext = 0x16c50a0,
            .kItemPrev = 0x16c5170,
            .kItemValue = 0x16c53b0,
            .kTabInvoke = 0x16c4390,
            .kHeapGot = 0x21afcd0,
            .kVtMenu = 0x20fbaf0,
            .kVtList = 0x20fc748,
            .kVtTabFn = 0x20fc100,
            .kMapInfo = 0x224d188,
            .kUiCount = 0x2272040,
            .kStrTxt = 0x1b26e34,
            .kStrInfoTxt = 0x1b4b1f0,
            .kStrInfo = 0x1b4af99,
            .kStrPageTab = 0x1b3a0cd,
            .kStrResetMid = 0x1af5c24,
            .kBaseNext = 0x875060,
            .kBasePrev = 0x875070,
            .kPrompt = 0x8790c0,
            .kVtResetYes = 0x20fc1b0,
            .kVtResetNo = 0x20fc230,
            .kStrResetAsk = 0x1b2c898,
            .kReportWindow = 0x22e1e50,
            .kReportClose = 0x1636840,
            .kReportStores = {0x16f9194, 0x16f96f4},
            .kMenuHandle = 0x1732c00,
            .kVtPromptChoice = 0x20f1970,
            .kVtExitTitle = 0x216e310,
        },
    .saveslot =
        {
            .kVtContinue = 0x2104270,
            .kVtNewGame = 0x2104000,
            .kVtDelete = 0x21056e0,
            .kVtContinueNew = 0x2104660,
            .kVtSave = {0x216f668, 0x2053918, 0x2191570},
            .kGetText = 0x1737850,
            .kContinueA = 0x16f3280,
            .kNewGameA = 0x16f2fb0,
            .kDeleteA = 0x16f50b0,
            .kSaveA = 0x18b7b80,
            .kContinueNewA = 0x16f3640,
            .kBaseNext = 0x875060,
            .kBasePrev = 0x875070,
            .kBaseDecidable = 0x8754b0,
            .kHeroName = 0x2283478,
            .kGameState = 0x224ab10,
            .kSetCurrent = 0x1731d60,
            .kPendingLoad = 0x87ea80,
            .kProcEnd = 0x65a7a0,
            .kMainSeq = 0x2249640,
            .kContinuePrompt = 0x8817e0,
            .kVtContinueFn = 0x21045e0,
            .kContinueFnInvoke = 0x16f35a0,
            .kVtPromptYes = 0x2108558,
            .kVtPromptNo = 0x21085d8,
            .kPromptYes = 0x16fc080,
            .kVtSaveNo = 0x21082d8,
            .kSaveNo = 0x16fba10,
            .kSaveMounts = 0x21e68e0,
            .kSaveTaskVar = 0x22e6e60,
            .kGameSaveData = 0x226ec18,
            .kGlobalObj = 0x2271990,
            .kSaveReadFile = 0x87faa0,
            .kStreamBegin = 0x65ec20,
            .kGlobalRead = 0x8b2810,
            .kStreamEnd = 0x65f880,
            .kExtraDefaults = 0x926d40,
        },
    .modmenu =
        {
            .kVtShop = 0x2105bd0,
            .kGetText = 0x1737850,
            .kShopA = 0x16f5ad0,
        },
    .achieve =
        {
            .kUnitPool = 0x224a358,
        },
};

static_assert(k131072.menu.kMenuSlots <= kMenuSlotsMax && k120.menu.kMenuSlots <= kMenuSlotsMax, "a build has more menu slots than kMenuSlotsMax");

}  // namespace

BuildTable g_build{};

bool build_select() {
    const std::string id = game::main_build_id().substr(0, 40);
    for (const BuildTable* b : {&k131072, &k120})
        if (id == b->build_id) {
            g_build = *b;
            return true;
        }
    g_build = BuildTable{};
    return false;
}

}  // namespace nxrt::games::ObeliskChamber
