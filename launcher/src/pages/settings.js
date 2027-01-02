import { nativeLinux } from '../target.js';
import { api, esc, icon, refreshIcons, toast, errText } from '../util.js';
import { setNintendoButtons } from '../menu.js';
import { t, getLang, listLangs, setLang } from '../i18n.js';
import { fileDetail } from '../rusttext.js';
import { FEATURES, valueOf, valueOn, isOn, textOf } from '../experimental.js';

/*
 * Settings schema. Every key is described in runtime/docs/CONFIG.md.
 *   file: "game" (ObeliskChamber.ini), "controls" (controls.ini, written by the game on its first start) or "config" (the launcher's own options);
 *   a field may give its own `file`, which wins over its section's
 * Types: select, toggle, size, autonum, range (0 to `max`, default 1, shown as a percentage), path, text, number, language, exp. A toggle with `on` / `off` writes those words
 * instead of 1 / 0 (`off`, 0, false or no read as off, anything else as on). An `exp` field is an experimental feature (src/experimental.js): ticked, it writes the
 * entry's `on` value; unticked, it takes the key out of ObeliskChamber.ini, so the key's default applies again.
 * Text is a key into src/locales: `label` and `hint` are always translated, and an option name that contains a dot is a key
 * too (a plain name such as "720p" or "DLAA" is shown as it is).
 */
// The WebKitGTK launcher on Linux (the Windows one is WebView2)
const IS_LINUX = /Linux/.test(navigator.userAgent) && !/Android/.test(navigator.userAgent);

const SECTIONS = [
  {
    id: 'display', file: 'controls',
    fields: [
      { id: 'window_mode', type: 'select', label: 'settings.windowMode.label', sec: 'display', key: 'window_mode', def: 'windowed',
        options: [['windowed', 'settings.windowMode.windowed'], ['borderless', 'settings.windowMode.borderless'], ['exclusive', 'settings.windowMode.exclusive']],
        hint: 'settings.windowMode.hint' },
      { id: 'size', type: 'size', label: 'settings.windowSize.label', sec: 'display', keys: ['width', 'height'], def: ['1280', '720'] },
      // grouped by shape ('--' starts a group): an ultrawide monitor needs a 21:9 or 32:9 size here, not a wide window
      { id: 'output', file: 'game', type: 'select', label: 'settings.output.label', sec: 'fefw', key: 'output', def: 'console', note: 'output',
        options: [['screen', 'settings.output.screen'], ['--', 'settings.output.group169'], ['720p', '1280 x 720'], ['1080p', '1920 x 1080'], ['1440p', '2560 x 1440'], ['2160p', '3840 x 2160 (4K)'],
          ['--', 'settings.output.group219'], ['2560x1080', '2560 x 1080'], ['3440x1440', '3440 x 1440'], ['3840x1600', '3840 x 1600'],
          ['5120x2160', 'settings.output.uw5120x2160'],
          ['--', 'settings.output.group329'], ['3840x1080', '3840 x 1080'], ['5120x1440', 'settings.output.uw5120'],
          ['--', 'settings.output.groupOther'], ['console', 'settings.output.console'], ['window', 'settings.output.window']],
        hint: 'settings.output.hint' },
      { id: 'ultrawide', file: 'game', type: 'toggle', label: 'settings.ultrawide.label', sec: 'fefw', key: 'ultrawide', def: 'auto', on: 'auto', off: 'off',
        onLabel: 'settings.ultrawide.auto', offLabel: 'settings.ultrawide.off', hint: 'settings.ultrawide.hint', note: 'ultrawide' },
      { id: 'vsync', type: 'toggle', label: 'settings.vsync.label', sec: 'display', key: 'vsync', def: '0' },
    ],
  },
  {
    id: 'graphics', file: 'game',
    fields: [
      // Low / Handheld / Medium / High / Ultra: render scale, shadow map size, quality and the four detail keys together (PRESETS below). Not a key of its
      // own: it shows the preset those seven hold, Custom when they hold anything else, as the F1 menu and Recomp Options do (games/ObeliskChamber/ObeliskChamber_presets.h).
      { id: 'preset', type: 'preset', label: 'settings.preset.label', hint: 'settings.preset.hint', note: 'preset' },
      { id: 'own_renderer', type: 'select', label: 'settings.renderer.label', sec: 'gfx', key: 'own_renderer', def: '0',
        options: [['0', 'settings.renderer.game'], ['1', 'settings.renderer.native']], hint: 'settings.renderer.hint' },
      { id: 'upscaler', type: 'select', label: 'settings.upscaler.label', sec: 'dlss', key: 'upscaler', def: 'taau',
        options: [['taau', 'settings.upscaler.taau'], ['dlss', 'settings.upscaler.dlss'], ['fsr3', 'settings.upscaler.fsr3'],
          ['xess', 'settings.upscaler.xess'], ['bilinear', 'settings.upscaler.bilinear'], ['auto', 'settings.upscaler.auto']],
        hint: 'settings.upscaler.hint' },
      { id: 'render_ratio', type: 'select', label: 'settings.renderRatio.label', sec: 'fefw', key: 'render_ratio', def: '0',
        options: [['0', 'settings.renderRatio.game'], ['0.33', 'settings.srTier.ultraPerformance'], ['0.5', 'settings.srTier.performance'],
          ['0.59', 'settings.srTier.balanced'], ['0.67', 'settings.srTier.quality'], ['0.75', 'settings.srTier.ultraQuality'],
          ['0.85', 'settings.srTier.highQuality'], ['0.98', 'settings.srTier.nearNative'], ['1.0', 'settings.srTier.dlaa'],
          ['handheld', 'settings.renderRatio.handheld']],
        hint: 'settings.renderRatio.hint' },
      { id: 'quality', type: 'select', label: 'settings.quality.label', sec: 'fefw', key: 'quality', def: 'console',
        options: [['console', 'settings.quality.console'], ['docked', 'settings.quality.docked'], ['handheld', 'settings.quality.handheld']] },
      { id: 'own_glow_width', type: 'select', label: 'settings.glow.label', sec: 'gfx', key: 'own_glow_width', def: 'console',
        options: [['console', 'settings.glow.wide'], ['picture', 'settings.glow.narrow']], hint: 'settings.glow.hint' },
      { id: 'shadow_size', type: 'select', label: 'settings.shadowSize.label', sec: 'fefw', key: 'shadow_size', def: '0',
        options: [['0', 'settings.shadowSize.game'], ['1024', '1024'], ['1536', '1536'], ['2048', '2048'], ['3072', '3072'], ['4096', '4096'],
          ['6144', '6144'], ['8192', '8192']] },
      // the game's own graphics data, edited as it loads (games/ObeliskChamber/ObeliskChamber_detail.cpp): applies at the next start
      { id: 'reflections', type: 'select', label: 'settings.reflections.label', sec: 'fefw', key: 'reflections', def: 'full',
        options: [['full', 'settings.detail.full'], ['reduced', 'settings.reflections.reduced'], ['off', 'settings.detail.off']], hint: 'settings.reflections.hint' },
      { id: 'ambient_occlusion', type: 'select', label: 'settings.ao.label', sec: 'fefw', key: 'ambient_occlusion', def: '1',
        options: [['1', 'settings.detail.on'], ['0', 'settings.detail.off']], hint: 'settings.ao.hint' },
      { id: 'crowd_detail', type: 'select', label: 'settings.crowdDetail.label', sec: 'fefw', key: 'crowd_detail', def: 'full',
        options: [['full', 'settings.detail.full'], ['reduced', 'settings.detail.reduced']], hint: 'settings.crowdDetail.hint' },
      { id: 'scenery_detail', type: 'select', label: 'settings.sceneryDetail.label', sec: 'fefw', key: 'scenery_detail', def: 'full',
        options: [['full', 'settings.detail.full'], ['reduced', 'settings.detail.reduced']], hint: 'settings.sceneryDetail.hint' },
      { id: 'texture_detail', type: 'select', label: 'settings.textureDetail.label', sec: 'gfx', key: 'texture_detail', def: 'auto',
        options: [['auto', 'settings.textureDetail.auto'], ['full', 'settings.textureDetail.full'], ['half', 'settings.textureDetail.half']],
        hint: 'settings.textureDetail.hint' },
      // [display] anisotropy of controls.ini (runtime/src/gfx/nvn/nvn_gpu_texture.cpp tuned_sampler): a minimum on every filtered texture; the
      // F1 menu and Recomp Options change it while the game runs
      { id: 'anisotropy', type: 'select', file: 'controls', label: 'settings.anisotropy.label', sec: 'display', key: 'anisotropy', def: '0',
        options: [['0', 'settings.anisotropy.game'], ['2', '2x'], ['4', '4x'], ['8', '8x'], ['16', '16x']], hint: 'settings.anisotropy.hint' },
      // [gfx] astc_bc (runtime/src/gfx/nvn/nvn_texdata.h): opaque ASTC textures as BC1, half the video memory of BC7
      { id: 'astc_bc', type: 'select', label: 'settings.astcBc.label', sec: 'gfx', key: 'astc_bc', def: 'auto',
        options: [['auto', 'settings.astcBc.auto'], ['off', 'settings.astcBc.off'], ['bc1', 'settings.astcBc.bc1']],
        hint: 'settings.astcBc.hint' },
      { id: 'fsr_dll', type: 'path', label: 'settings.fsrDll.label', sec: 'upscale', key: 'fsr_dll', def: '', placeholder: 'settings.fsrDll.placeholder', status: 'fsr',
        hint: 'settings.fsrDll.hint' },
      { id: 'dlss_dll', type: 'path', label: 'settings.dlssDll.label', sec: 'upscale', key: 'dlss_dll', def: '', placeholder: 'settings.dlssDll.placeholder', status: 'dlss',
        hint: 'settings.dlssDll.hint' },
      { id: 'xess_dll', type: 'path', label: 'settings.xessDll.label', sec: 'upscale', key: 'xess_dll', def: '', placeholder: 'settings.xessDll.placeholder', status: 'xess',
        hint: 'settings.xessDll.hint' },
    ],
  },
  {
    id: 'performance', file: 'game',
    fields: [
      // one choice over the game's two switches ([fefw] fps60 and fps120; 120 wins when both are on), as in the game's Recomp Options
      { id: 'fps_target', type: 'rate', label: 'settings.fpsTarget.label', sec: 'fefw', keys: ['fps60', 'fps120'],
        options: [['30', 'settings.fpsTarget.30'], ['60', 'settings.fpsTarget.60'], ['120', 'settings.fpsTarget.120']],
        hint: 'settings.fpsTarget.hint' },
      { id: 'fps_limit', file: 'controls', type: 'autonum', label: 'settings.fpsLimit.label', sec: 'display', key: 'fps_limit', def: '60',
        min: 0, max: 1000, numDefault: 60, unit: 'settings.fpsLimit.unit', autoLabel: 'settings.fpsLimit.auto', hint: 'settings.fpsLimit.hint' },
      { id: 'frame_gen', type: 'select', label: 'settings.frameGen.label', sec: 'dlss', key: 'frame_gen', def: '0',
        options: [['0', 'settings.frameGen.off'], ['dlss', 'settings.frameGen.dlss'], ['fsr3', 'settings.frameGen.fsr3']],
        hint: 'settings.frameGen.hint' },
      { id: 'smooth_step', type: 'select', label: 'settings.smoothStep.label', sec: 'fefw', key: 'smooth_step', def: 'auto',
        options: [['auto', 'settings.smoothStep.auto'], ['1', 'common.on'], ['0', 'common.off']], hint: 'settings.smoothStep.hint' },
    ],
  },
  {
    id: 'audio', file: 'controls',
    fields: [
      { id: 'volume', type: 'range', label: 'settings.volume.label', sec: 'audio', key: 'volume', def: '1.0', max: 2, unit: 'settings.volume.unit' },
      // [audio] channels of controls.ini: the game's mix, stereo or 5.1 (runtime/gfx/play/play.cpp maps it to the audio services at start).
      { id: 'audio_channels', type: 'select', label: 'settings.audioChannels.label', sec: 'audio', key: 'channels', def: '2',
        options: [['2', 'settings.audioChannels.stereo'], ['6', 'settings.audioChannels.surround']],
        hint: 'settings.audioChannels.hint' },
      { id: 'mute_unfocused', type: 'toggle', label: 'settings.muteUnfocused.label', sec: 'audio', key: 'mute_unfocused', def: '0' },
    ],
  },
  {
    id: 'controls', file: 'controls',
    fields: [
      { id: 'prompt_style', type: 'select', label: 'settings.promptStyle.label', sec: 'prompts', key: 'style', def: 'auto',
        options: [['auto', 'settings.promptStyle.auto'], ['switch', 'settings.promptStyle.switch'], ['xbox', 'settings.promptStyle.xbox'],
          ['playstation', 'settings.promptStyle.playstation'], ['keyboard', 'settings.promptStyle.keyboard']],
        hint: 'settings.promptStyle.hint' },
      // [pad] label_abxy: which physical button the Switch's A is mapped from. The button prompts follow it (runtime/gfx/play/prompt_resolve.cpp).
      { id: 'face_buttons', type: 'select', label: 'settings.faceButtons.label', sec: 'pad', key: 'label_abxy', def: '1',
        options: [['1', 'settings.faceButtons.label_'], ['0', 'settings.faceButtons.position']],
        hint: 'settings.faceButtons.hint' },
      { id: 'jc2_mouse', file: 'game', type: 'select', label: 'settings.jc2Mouse.label', sec: 'input', key: 'jc2_mouse', def: 'auto',
        options: [['auto', 'settings.jc2Mouse.auto'], ['on', 'settings.jc2Mouse.on'], ['off', 'settings.jc2Mouse.off']], hint: 'settings.jc2Mouse.hint' },
      // [pad] haptic: how the game's HD Rumble value reaches the pad (runtime/gfx/haptic.cpp). The launcher only writes the
      // setting; the game reads it when it starts, so a change lands on the next run.
      { id: 'haptic', type: 'select', label: 'settings.haptic.label', sec: 'pad', key: 'haptic', def: 'auto',
        options: [['auto', 'settings.haptic.auto'], ['off', 'settings.haptic.off'], ['rumble', 'settings.haptic.rumble'],
          ['dualsense', 'settings.haptic.dualsense']],
        hint: 'settings.haptic.hint' },
      // [pad] haptic_strength: 0..100 percent for the haptic backends, or -1 to keep using the rumble strength above.
      { id: 'haptic_strength', type: 'number', label: 'settings.hapticStrength.label', sec: 'pad', key: 'haptic_strength',
        def: '-1', min: -1, max: 100, hint: 'settings.hapticStrength.hint' },
    ],
  },
  {
    id: 'language', file: 'controls',
    fields: [
      { id: 'language', type: 'select', label: 'settings.gameLang.label', sec: 'tweaks', key: 'language', def: 'auto',
        options: [
          ['auto', 'settings.gameLang.auto'],
          ['AmericanEnglish', 'settings.gameLang.americanEnglish'], ['BritishEnglish', 'settings.gameLang.britishEnglish'],
          ['Japanese', 'settings.gameLang.japanese'], ['French', 'settings.gameLang.french'],
          ['CanadianFrench', 'settings.gameLang.canadianFrench'], ['German', 'settings.gameLang.german'],
          ['Italian', 'settings.gameLang.italian'], ['Spanish', 'settings.gameLang.spanish'],
          ['LatinAmericanSpanish', 'settings.gameLang.latinSpanish'], ['Korean', 'settings.gameLang.korean'],
          ['SimplifiedChinese', 'settings.gameLang.simplifiedChinese'], ['TraditionalChinese', 'settings.gameLang.traditionalChinese'],
        ],
        hint: 'settings.gameLang.hint' },
      // The launcher's own interface language: kept in launcher.json, applied at once, no file patching involved.
      { id: 'lang', file: 'config', type: 'language', label: 'settings.lang.label', hint: 'settings.lang.hint' },
    ],
  },
  {
    id: 'files', file: 'game',
    fields: [
      { id: 'save_dir', type: 'path', label: 'settings.saveDir.label', sec: 'fs', key: 'save_dir', def: '', placeholder: 'settings.saveDir.placeholder' },
      // A copy of the saves in save-backups/ before Play when one is due (launcher/src-tauri/src/saves.rs). On unless unticked (launcher.json no_save_backups).
      { id: 'save_backups', file: 'config', type: 'toggle', label: 'settings.saveBackups.label', sec: '', key: 'save_backups', def: '1', hint: 'settings.saveBackups.hint' },
      { id: 'log_level', type: 'select', label: 'settings.logLevel.label', sec: 'log', key: 'level', def: 'info',
        options: [['error', 'settings.logLevel.error'], ['warn', 'settings.logLevel.warn'], ['info', 'settings.logLevel.info'], ['debug', 'settings.logLevel.debug']] },
    ],
  },
  {
    id: 'launcher', file: 'config',
    fields: [
      // The launcher drawn with the game's own menu art, read from the dump at start (src/gameart.js). Read once, when the launcher starts.
      { id: 'game_art', type: 'toggle', label: 'settings.gameArt.label', sec: '', key: 'game_art', def: '0', hint: 'settings.gameArt.hint' },
      { id: 'minimize_on_play', type: 'toggle', label: 'settings.minimizeOnPlay.label', sec: '', key: 'minimize_on_play', def: '0' },
      { id: 'nintendo_buttons', type: 'toggle', label: 'settings.nintendoButtons.label', sec: '', key: 'nintendo_buttons', def: '0', hint: 'settings.nintendoButtons.hint' },
      { id: 'repo_dir', type: 'path', label: 'settings.repoDir.label', sec: '', key: 'repo_dir', def: '', placeholder: 'settings.repoDir.placeholder', hint: 'settings.repoDir.hint' },
      { id: 'game_dir', type: 'path', label: 'settings.gameDir.label', sec: '', key: 'game_dir', def: '', placeholder: 'settings.gameDir.placeholder', hint: 'settings.gameDir.hint' },
      { id: 'jobs', type: 'number', label: 'settings.jobs.label', sec: '', key: 'jobs', def: '0', min: 0, max: 256, hint: 'settings.jobs.hint' },
      // S1: Play first runs ObeliskChamber.exe --build-pipelines when a build is due (launcher/src-tauri/src/pipelines.rs). Off unless ticked.
      { id: 'build_pipelines', type: 'toggle', label: 'settings.buildPipelines.label', sec: '', key: 'build_pipelines', def: '0', hint: 'settings.buildPipelines.hint' },
      // The Mods page's Browse tab (pages/mods.js, src-tauri/src/mod_browse.rs): off unless ticked; the featured list is the player's own choice.
      { id: 'mods_browse', type: 'toggle', label: 'settings.modsBrowse.label', sec: '', key: 'mods_browse', def: '0', hint: 'settings.modsBrowse.hint' },
      { id: 'mods_registry', type: 'text', label: 'settings.modsRegistry.label', sec: '', key: 'mods_registry', def: '', placeholder: 'settings.modsRegistry.placeholder', hint: 'settings.modsRegistry.hint' },
      // Linux only: ObeliskChamber.exe runs through Wine/Proton (launcher/src-tauri/src/play.rs runner())
      ...(IS_LINUX ? [{ id: 'runner', type: 'text', label: 'settings.runner.label', sec: '', key: 'runner', def: '', placeholder: 'settings.runner.placeholder', hint: 'settings.runner.hint' }] : []),
    ],
  },
  {
    id: 'experimental', file: 'game', experimental: true,
    fields: FEATURES.map((e) => ({ id: `exp.${e.section}.${e.key}`, type: 'exp', sec: e.section, key: e.key, exp: e })),
  },
];
if (nativeLinux) {
  const hidden = new Set(['runner', 'game_dir', 'fsr_dll', 'dlss_dll', 'xess_dll', 'frame_gen']);
  for (const section of SECTIONS) {
    section.fields = section.fields.filter(f => !hidden.has(f.id));
    const scaler = section.fields.find(f => f.id === 'upscaler');
    if (scaler) scaler.options = scaler.options.filter(([value]) => ['taau', 'bilinear'].includes(value));
  }
}
const EXP_GROUPS = [['speed', 'settings.exp.group.speed'], ['picture', 'settings.exp.group.picture'], ['amd_intel', 'settings.exp.group.amdIntel']];
const VENDOR_NAMES = { nvidia: 'NVIDIA', amd: 'AMD', intel: 'Intel' };

// The graphics presets: the same table as runtime/games/ObeliskChamber/ObeliskChamber_presets.h (and runtime/docs/CONFIG.md). A preset sets
// the Graphics fields together.
const DETAIL_FULL = { reflections: 'full', ambient_occlusion: '1', crowd_detail: 'full', scenery_detail: 'full' };
const PRESETS = [
  ['low', 'settings.preset.low', { render_ratio: '0.5', shadow_size: '1024', quality: 'handheld',
    reflections: 'reduced', ambient_occlusion: '0', crowd_detail: 'reduced', scenery_detail: 'reduced' }],
  // render_ratio = handheld: 540 lines, at least half the output (handheld_render_ratio in ObeliskChamber_presets.h)
  ['handheld', 'settings.preset.handheld', { render_ratio: 'handheld', shadow_size: '0', quality: 'handheld',
    reflections: 'reduced', ambient_occlusion: '0', crowd_detail: 'full', scenery_detail: 'reduced' }],
  ['medium', 'settings.preset.medium', { render_ratio: '0', shadow_size: '0', quality: 'console', ...DETAIL_FULL }],
  ['high', 'settings.preset.high', { render_ratio: '0.67', shadow_size: '2048', quality: 'docked', ...DETAIL_FULL }],
  ['ultra', 'settings.preset.ultra', { render_ratio: '1.0', shadow_size: '2048', quality: 'docked', ...DETAIL_FULL }],
];
const DETAIL_KEYS = ['reflections', 'crowd_detail', 'scenery_detail'];
const aoOn = (x) => !['0', 'false', 'off', 'no'].includes(String(x).trim().toLowerCase());
const sameNum = (a, b) => Number(a) === Number(b);
const sameRatio = (a, b) => String(a).trim().toLowerCase() === b || sameNum(a, b);   // a number, or the word handheld
/** The preset the Picture fields hold now ('' = Custom). */
const presetOf = (m, skipReflections) => {
  const hit = PRESETS.find(([, , v]) => sameRatio(m.render_ratio, v.render_ratio) && sameNum(m.shadow_size, v.shadow_size)
    && String(m.quality).trim().toLowerCase() === v.quality
    && DETAIL_KEYS.every((k) => (skipReflections && k === 'reflections') || String(m[k]).trim().toLowerCase() === v[k]) && aoOn(m.ambient_occlusion) === (v.ambient_occlusion === '1'));
  return hit ? hit[0] : '';
};

/** An [fefw] output value as a size (screen: this monitor; console: the docked 1440p; window: unknown until the game starts). */
function outputSize(v) {
  const o = String(v).trim().toLowerCase();
  const named = { console: [2560, 1440], '720p': [1280, 720], '1080p': [1920, 1080], '1440p': [2560, 1440], '2160p': [3840, 2160], '4k': [3840, 2160] };
  if (o === 'screen') return monitorSize();
  if (named[o]) return named[o];
  const m = /^(\d+)\s*x\s*(\d+)$/.exec(o);
  return m ? [parseInt(m[1], 10), parseInt(m[2], 10)] : null;
}
const isWide = (w, h) => w * 9 > h * 16 * 1.01;
/** A size's shape as the menus name it: 16:9, 16:10, 21:9 (2.2 to 2.5), 32:9 (3.4 and up), else W.WW:1. */
function shapeOf(w, h) {
  const a = w / h;
  if (a > 1.76 && a < 1.8) return '16:9';
  if (a > 1.58 && a < 1.62) return '16:10';
  if (a >= 2.2 && a < 2.5) return '21:9';
  if (a >= 3.4 && a < 3.7) return '32:9';
  return `${a.toFixed(2)}:1`;
}
/** The monitor the launcher is on, in pixels (the game's window usually opens on the same one). */
function monitorSize() {
  const r = window.devicePixelRatio || 1;
  const w = Math.round((window.screen?.width || 0) * r) & ~1;
  const h = Math.round((window.screen?.height || 0) * r) & ~1;
  return w > 0 && h > 0 ? [w, h] : null;
}

// the tab that was open, kept while the launcher runs (the page is rendered anew after a save)
let openTab = 'display';

const truthy = (v) => ['1', 'true', 'yes', 'on'].includes(String(v).trim().toLowerCase());
const clamp = (n, lo, hi) => Math.min(hi, Math.max(lo, n));
const fwd = (s) => String(s).trim().replace(/\\/g, '/');

/** An option label: a dotted name is a key, anything else ("720p", "DLAA") is shown as written. */
const optName = (label) => (String(label).includes('.') ? t(label) : label);

export async function render(el, ctx) {
  const [cfg, status, gpu] = await Promise.all([api('get_config'), api('game_status'), api('gpu_status').catch(() => null)]);
  if (SECTIONS.some(s => s.id === ctx.tab)) openTab = ctx.tab;
  let showAll = false;   // rows meant for another GPU vendor can be ticked too
  let readError = '';
  const data = await api('read_settings').catch(error => {
    readError = errText(error);
    openTab = 'launcher';
    return { game_dir: cfg.game_dir, game: {}, controls: {}, controls_exists: false };
  });
  const files = { game: data.game, controls: data.controls, config: { repo_dir: cfg.repo_dir, game_dir: cfg.game_dir, jobs: String(cfg.jobs || 0), minimize_on_play: cfg.minimize_on_play ? '1' : '0', build_pipelines: cfg.build_pipelines ? '1' : '0', nintendo_buttons: cfg.nintendo_buttons ? '1' : '0', game_art: cfg.game_art ? '1' : '0', runner: cfg.runner || '', mods_browse: cfg.mods_browse ? '1' : '0', mods_registry: cfg.mods_registry || '', save_backups: cfg.no_save_backups ? '0' : '1' } };
  const exists = { game: !readError, controls: data.controls_exists, config: true };
  const keyOf = (f, k) => (f.file === 'config' ? k : `${f.sec}.${k}`);
  const get = (f, k, def) => files[f.file][keyOf(f, k)] ?? def;

  // ----- model: one UI value per field -----
  const READ = {
    select: (f) => {
      const v = data.scene_env?.[f.id] ?? get(f, f.key, f.def);
      if (f.id === 'own_renderer') return truthy(v) ? '1' : '0';
      if (f.id === 'own_glow_width') return String(v).toLowerCase() === 'picture' ? 'picture' : 'console';
      if (f.id === 'smooth_step') {
        const mode = String(v).trim().toLowerCase();
        return !mode || mode === 'auto' ? 'auto' : truthy(mode) ? '1' : '0';
      }
      return v;
    },
    toggle: (f) => (f.off !== undefined ? ![f.off, '0', 'false', 'no'].includes(String(get(f, f.key, f.def)).trim().toLowerCase()) : truthy(get(f, f.key, f.def))),
    size: (f) => ({ w: get(f, f.keys[0], f.def[0]), h: get(f, f.keys[1], f.def[1]) }),
    rate: (f) => truthy(get(f, 'fps240', '0')) ? '240' : truthy(get(f, f.keys[1], '0')) ? '120' : truthy(get(f, f.keys[0], '0')) ? '60' : '30',
    autonum: (f) => {
      const v = String(get(f, f.key, get(f, 'fps_cap', f.def)));
      return { mode: v.toLowerCase() === 'auto' ? 'auto' : Number(v) === 0 ? 'unlimited' : 'custom', num: Number(v) > 0 ? v : String(f.numDefault) };
    },
    range: (f) => Math.round(clamp(parseFloat(get(f, f.key, f.def)) || 0, 0, f.max ?? 1) * 100),
    path: (f) => get(f, f.key, f.def),
    text: (f) => get(f, f.key, f.def),
    number: (f) => String(get(f, f.key, f.def)),
    language: () => getLang(),
    preset: () => '',   // shown from the fields it sets (presetOf), never stored
    exp: (f) => isOn(f.exp, files.game),
  };
  const WRITE = {
    select: (f, x) => [[f.sec, f.key, x]],
    // The file-only fps240 override wins over both. A choice made here turns it off.
    rate: (f, x) => [[f.sec, f.keys[0], x === '60' ? '1' : '0'], [f.sec, f.keys[1], x === '120' ? '1' : '0'], [f.sec, 'fps240', '0']],
    toggle: (f, x) => [[f.sec, f.key, x ? (f.on ?? '1') : (f.off ?? '0')]],
    size: (f, x) => [
      [f.sec, f.keys[0], String(clamp(parseInt(x.w, 10) || 1280, 320, 16384))],
      [f.sec, f.keys[1], String(clamp(parseInt(x.h, 10) || 720, 320, 16384))],
    ],
    autonum: (f, x) => [[f.sec, f.key, x.mode === 'auto' ? 'auto' : x.mode === 'unlimited' ? '0' : String(clamp(x.num.trim() ? Math.round(Number(x.num)) : f.numDefault, f.min, f.max))]],
    range: (f, x) => [[f.sec, f.key, (x / 100).toFixed(2)]],
    path: (f, x) => [[f.sec, f.key, fwd(x)]],
    text: (f, x) => [[f.sec, f.key, String(x).trim()]],
    number: (f, x) => [[f.sec, f.key, String(clamp(parseInt(x, 10) || 0, f.min, f.max))]],
    language: () => [],
    preset: () => [],
    exp: (f, x) => [[f.sec, f.key, x ? f.exp.on : null]],   // null: take the key out
  };

  const all = SECTIONS.flatMap((s) => s.fields.map((f) => ({ file: s.file, ...f })));   // a field may name a file of its own
  const model = {};
  const orig = {};
  for (const f of all) {
    model[f.id] = READ[f.type](f);
    orig[f.id] = JSON.stringify(model[f.id]);
  }
  const native = () => model.own_renderer === '1' && !data.native_hooks && (data.game_version == null || ['131072', '1.2.0'].includes(data.game_version));
  const roomOnly = () => native() && data.game_version === '131072';
  const nativeReason = () => t('settings.renderer.' + (data.native_hooks || 'fallback'));
  const blocked = (f) => {
    if (data.scene_env?.[f.id]) return t('settings.renderer.env', { name: ('NXRT_' + f.sec + '_' + f.key).toUpperCase() });
    if (f.id === 'own_glow_width' && !native()) return model.own_renderer === '1' ? nativeReason() : t('settings.glow.game');
    if (f.id === 'reflections' && roomOnly()) return t('settings.reflections.native');
    return '';
  };
  // Switching renderers can disable Glow or Reflections after an edit. Only an environment override prevents saving it.
  const dirtyFields = () => all.filter((f) => f.type !== 'preset' && !data.scene_env?.[f.id]
    && JSON.stringify(model[f.id]) !== orig[f.id]);
  let monitor = monitorSize();

  // ----- markup -----
  const dis = (f) => (exists[f.file] && !blocked(f) ? '' : 'disabled');
  const CONTROL = {
    // ['--', label] starts an option group. The output list also offers the monitor the launcher is on: marked on the entry of its size,
    // or added to the last group when the list has no such size.
    select: (f, x) => {
      let opts = f.options;
      const mark = {};
      if (f.id === 'output' && monitor) {
        const v = `${monitor[0]}x${monitor[1]}`;
        const label = t('settings.output.monitor', { size: `${monitor[0]} x ${monitor[1]}`, shape: shapeOf(monitor[0], monitor[1]) });
        const same = opts.find(([o]) => o !== '--' && String(outputSize(o)) === String(monitor) && o !== 'console' && o !== 'screen');
        if (same) mark[same[0]] = t('settings.output.thisMonitor');
        else opts = [...opts, [v, label]];
      }
      if (f.type === 'rate' && x === '240') opts = [[x, 'settings.fpsTarget.240', true], ...opts];
      if (!opts.some(([v]) => v !== '--' && String(v) === String(x))) opts = [...opts, [x, x]];
      let open = false;
      const html = opts.map(([v, l, disabled]) => {
        if (v === '--') {
          const start = `${open ? '</optgroup>' : ''}<optgroup label="${esc(optName(l))}">`;
          open = true;
          return start;
        }
        const percent = f.id === 'render_ratio' && Number(v) > 0 && !optName(l).includes('%') ? ` (${Math.round(100 * Number(v))}%)` : '';
        const name = optName(l) + percent + (mark[v] ? ` \u2014 ${mark[v]}` : '');
        return `<option value="${esc(v)}" ${String(v) === String(x) ? 'selected' : ''}${disabled ? ' disabled' : ''}>${esc(name)}</option>`;
      }).join('') + (open ? '</optgroup>' : '');
      return `<select data-f="${f.id}" ${dis(f)}>${html}</select>`;
    },
    preset: (f) => {
      const cur = presetOf(model, roomOnly());
      const opts = PRESETS.map(([v, l]) => `<option value="${v}" ${v === cur ? 'selected' : ''}>${esc(t(l))}</option>`).join('');
      const custom = cur ? '' : `<option value="" selected disabled>${esc(t('settings.preset.custom'))}</option>`;
      return `<select data-f="${f.id}" ${dis(f)}>${custom}${opts}</select>`;
    },
    rate: (f, x) => CONTROL.select(f, x),
    toggle: (f, x) => `<label class="switch"><input type="checkbox" data-f="${f.id}" ${x ? 'checked' : ''} ${dis(f)}>${esc(t(x ? f.onLabel || 'common.on' : f.offLabel || 'common.off'))}</label>`,
    size: (f, x) => `<input type="number" data-f="${f.id}" data-part="w" min="320" max="16384" value="${esc(x.w)}" ${dis(f)}><span class="unit">x</span><input type="number" data-f="${f.id}" data-part="h" min="320" max="16384" value="${esc(x.h)}" ${dis(f)}>`,
    autonum: (f, x) => `<select data-f="${f.id}" data-part="mode" ${dis(f)}>${['auto','unlimited','custom'].map(mode =>
      `<option value="${mode}" ${mode === x.mode ? 'selected' : ''}>${esc(t('settings.fpsLimit.' + mode))}</option>`).join('')}</select>
      ${x.mode === 'custom' ? `<input type="number" data-f="${f.id}" data-part="num" min="${f.min}" max="${f.max}" value="${esc(x.num)}" ${dis(f)}><span class="unit">${esc(optName(f.unit))}</span>` : ''}`,
    range: (f, x) => `<input type="range" data-f="${f.id}" min="0" max="${Math.round((f.max ?? 1) * 100)}" step="1" value="${x}" ${dis(f)}><span class="unit" data-readout="${f.id}" style="min-width: 4.5ch; text-align: right">${x}${esc(optName(f.unit || '%'))}</span>`,
    text: (f, x) => `<input type="text" data-f="${f.id}" spellcheck="false" placeholder="${esc(f.placeholder ? optName(f.placeholder) : '')}" value="${esc(x)}" ${dis(f)}>`,
    number: (f, x) => `<input type="number" data-f="${f.id}" min="${f.min}" max="${f.max}" value="${esc(x)}" ${dis(f)}>`,
    path: (f, x) => `<input type="text" data-f="${f.id}" spellcheck="false" placeholder="${esc(f.placeholder ? optName(f.placeholder) : '')}" value="${esc(x)}" ${dis(f)}><button class="btn" data-browse="${f.id}" ${dis(f)}>${icon('folder-open')}${esc(t('common.browse'))}</button>`,
    language: (f, x) => `<select data-f="${f.id}">${listLangs().map((l) => `<option value="${esc(l.code)}" ${l.code === x ? 'selected' : ''}>${esc(l.name)}</option>`).join('')}</select>`,
  };

  // Keep category identity independent of its position in the list.
  let tab = openTab;
  const step = (dir) => `<button class="step" tabindex="-1" data-step="${dir}" aria-hidden="true">${dir < 0 ? '\u00AB' : '\u00BB'}</button>`;
  const stepped = (f) => exists[f.file] && !blocked(f) && ['select', 'rate', 'toggle', 'language', 'preset', 'exp'].includes(f.type);

  // A line under a field that says what the chosen values mean together (warn: shown as a warning).
  const NOTES = {
    preset: () => (data.scene_env?.render ?? data.game['fefw.render']) ? { text: t('settings.preset.fixed') } : null,
    output: () => {
      const v = String(model.output).trim().toLowerCase();
      if (v === 'window') return { text: t('settings.note.window') };
      if (v === 'screen' && !model.ultrawide) return null; // fitted to 16:9 then, not stretched
      const size = outputSize(v);
      if (!size) return null;
      const [w, h] = size;
      const shape = shapeOf(w, h);
      if (isWide(w, h)) {
        if (!model.ultrawide) return { text: t('settings.note.wideOff', { shape }), warn: true };
        const drawn = w > 3840 || h > 2160 ? Math.min(3840 / w, 2160 / h) : 1;
        const at = drawn < 1 ? t('settings.note.drawnAt', { size: `${Math.round(w * drawn / 2) * 2} x ${Math.round(h * drawn / 2) * 2}` }) : '';
        return { text: `${t('settings.note.wideOn', { shape })}${at}` };
      }
      if (monitor && isWide(monitor[0], monitor[1]))
        return { text: t('settings.note.monitorWide', { size: `${monitor[0]} x ${monitor[1]}`, shape: shapeOf(monitor[0], monitor[1]) }), warn: true };
      return null;
    },
    ultrawide: () => {
      const size = outputSize(model.output);
      if (model.ultrawide || String(model.output).trim().toLowerCase() === 'screen' || !size || !isWide(size[0], size[1])) return null;
      return { text: t('settings.note.wideOff', { shape: shapeOf(size[0], size[1]) }), warn: true };
    },
  };
  const noteHtml = (f) => {
    const reason = blocked(f);
    const fallback = f.id === 'own_renderer' && model.own_renderer === '1' && !native();
    const n = reason || fallback
      ? { text: [reason, fallback && nativeReason()].filter(Boolean).join(' '), warn: fallback }
      : NOTES[f.note]?.();
    // shown under the name as the file checks are (data-status); a warning in the warning colour
    return n ? `<span class="hint" data-status="note-${f.id}">${n.warn ? `<span class="status-warn">${esc(n.text)}</span>` : esc(n.text)}</span>` : '';
  };
  const fieldHtml = (f) => `
    <div class="field" data-help="${esc(f.hint ? t(f.hint) : '')}">
      <label class="name" id="name-${f.id}">${esc(t(f.label))}${f.hint ? `<span class="hint">${esc(t(f.hint))}</span>` : ''}${['repo_dir','game_dir'].includes(f.id) ? `<span class="hint" data-status="folder">${esc(t('settings.folderNote'))}</span>` : ''}${noteHtml(f)}${f.status ? `<span class="hint" data-status="${f.status}">${esc(t('settings.files.checking'))}</span>` : ''}</label>
      <div class="control">${stepped(f) ? step(-1) : ''}${CONTROL[f.type](f, model[f.id])}${stepped(f) ? step(1) : ''}</div>
    </div>`;

  // ----- the Experimental tab -----
  /** A row meant for other GPUs than the one the game last ran on (<exe>_gpu.json); unknown before the first run. */
  const otherVendor = (e) => !!(gpu && gpu.vendor && e.vendors.length && !e.vendors.includes(gpu.vendor));
  const expFieldHtml = (f) => {
    const e = f.exp;
    const tx = textOf(e, getLang());
    const now = valueOf(e, files.game);
    const notes = [];
    if (e.vendors.length) {
      const names = e.vendors.map((v) => VENDOR_NAMES[v] || v).join(' / ');
      notes.push(otherVendor(e) ? `<span class="status-warn">${esc(t('settings.exp.otherVendor', { vendors: names, gpu: gpu.name }))}</span>`
        : gpu && gpu.vendor ? esc(t('settings.exp.forVendor', { vendors: names })) : esc(t('settings.exp.gpuUnknown', { vendors: names })));
    }
    if (now !== undefined && valueOn(e, now) && e.compare !== 'bool' && String(now).trim().toLowerCase() !== String(e.on).toLowerCase())
      notes.push(esc(t('settings.exp.byHand', { value: now })));
    if (e.setup) notes.push(`<span class="status-warn">${esc(t('settings.exp.needsSetup'))}</span>`);
    const locked = (otherVendor(e) && !showAll) ? 'disabled' : '';
    const x = model[f.id];
    return `
    <div class="field" data-help="${esc(tx.help)}">
      <label class="name" id="name-${f.id}">${esc(tx.title)}<span class="hint">${esc(tx.help)}</span>${notes.map(n => `<span class="hint" data-status="compatibility">${n}</span>`).join('')}</label>
      <div class="control">${step(-1)}<label class="switch"><input type="checkbox" data-f="${f.id}" ${x ? 'checked' : ''} ${locked}>${esc(t(x ? 'common.on' : 'common.off'))}</label>${step(1)}</div>
      <details class="tested"><summary id="tested-${f.id}">${esc(t('settings.testing'))}</summary>${esc(t('settings.exp.tested', { text: tx.tested }))}</details>
    </div>`;
  };
  const expHtml = (sec) => {
    const anyOn = sec.fields.some((f) => model[f.id]);
    const anyOther = sec.fields.some((f) => otherVendor(f.exp));
    const groups = EXP_GROUPS.map(([g, label]) => {
      const rows = sec.fields.filter((f) => f.exp.group === g);
      return rows.length ? `<h3 class="exp-group">${esc(t(label))}</h3>${rows.map(expFieldHtml).join('')}` : '';
    }).join('');
    return `
      <div class="banner warn">${icon('flask-conical')}<div>${esc(t('settings.exp.banner'))}</div></div>
      <div class="row wrap">
        <button class="btn" id="exp-all-off" ${anyOn ? '' : 'disabled'}>${icon('power-off')}${esc(t('settings.exp.allOff'))}</button>
        ${anyOther ? `<label class="switch"><input type="checkbox" id="exp-show-all" ${showAll ? 'checked' : ''}>${esc(t('settings.exp.showAll'))}</label>` : ''}
      </div>
      <div class="fields">${groups}</div>`;
  };

  const barText = (n) => (n ? (n > 1 ? t('common.unsavedMany', { count: n }) : t('common.unsavedOne')) : t('common.noChanges'));

  const categories = readError ? SECTIONS.filter(s => s.id === 'launcher') : SECTIONS;
  const positions = new Map();
  const categoryName = id => t('settings.category.' + id);
  const advanced = new Set(['quality', 'smooth_step', 'repo_dir']);
  const expanded = new Set();
  function rows(sec) {
    const split = sec.fields.findIndex(f => advanced.has(f.id));
    const fields = sec.fields.map(f => fieldHtml({ file: sec.file, ...f }));
    if (split < 0) return fields.join('');
    return fields.slice(0, split).join('') + `
      <details id="advanced" ${expanded.has(tab) || readError ? 'open' : ''}>
        <summary id="show-advanced">${esc(t('settings.advanced'))}</summary>
        <div class="fields">${fields.slice(split).join('')}</div>
      </details>`;
  }

  function draw() {
    const previous = el.querySelector('.settings-scroll');
    if (previous) {
      positions.set(previous.dataset.section, previous.scrollTop);
      if (el.querySelector('#advanced')?.open) expanded.add(previous.dataset.section);
      else expanded.delete(previous.dataset.section);
    }
    const sec = categories.find(s => s.id === tab);
    const controlsNeeded = sec.fields.some(f => (f.file || sec.file) === 'controls');
    const name = esc(categoryName(tab));
    const nav = categories.map(s => `<button class="category" data-tab="${s.id}" aria-current="${s.id === tab}" aria-controls="settings-rows">${esc(categoryName(s.id))}</button>`).join('');
    const turn = (dir, kbd, pad) => `<button class="turn" data-turn="${dir}" aria-label="${esc(t(dir < 0 ? 'settings.previous' : 'settings.next'))}">
      <span class="key kbd">${kbd}</span><span class="key pad">${pad}</span></button>`;
    el.innerHTML = `
      <div class="page settings-page">
        <nav class="categories" aria-label="${esc(t('settings.category'))}">${nav}</nav>
        <div class="settings-body">
          <div class="category-heading">
            <h2>${name}</h2>
            <select id="category-picker" aria-label="${esc(t('settings.category'))}">${categories.map(s =>
              `<option value="${s.id}" ${s.id === tab ? 'selected' : ''}>${esc(categoryName(s.id))}</option>`).join('')}</select>
            ${categories.length > 1 ? `<div class="tabs">${turn(-1,'Q','L')}<span>${esc(t('settings.category'))}</span>${turn(1,'E','R')}</div>` : ''}
          </div>
          <section id="settings-rows" class="settings-scroll fields" tabindex="-1" data-section="${tab}" aria-label="${name}">
            ${readError ? `<div class="banner danger" role="alert"><div>${esc(readError)}</div><button class="btn" id="read-retry">${esc(t('settings.retry'))}</button></div>` : ''}
            ${status.state === 'running' ? `<div class="banner warn">${icon('triangle-alert')}<div>${esc(t('settings.gameRunning'))}</div></div>` : ''}
            ${!data.controls_exists && controlsNeeded ? `<div class="banner info">${icon('info')}<div>${esc(t('settings.noControlsBefore'))}<code>${esc(data.game_dir)}</code>${esc(t('settings.noControlsAfter'))}</div></div>` : ''}
            ${sec.experimental ? expHtml(sec) : rows(sec)}
          </section>
        </div>
      </div>`;
    refreshIcons();
    bind();
    updateBar();
    const scroll = el.querySelector('.settings-scroll');
    if (scroll) scroll.scrollTop = positions.get(tab) || 0;
    el.querySelector('.category[aria-current=true]')?.scrollIntoView({ block: 'nearest' });
    if (tab === 'graphics' || tab === 'performance') checkFiles();
  }

  function changeCategory(id, origin) {
    tab = openTab = id;
    draw();
    if (origin === 'shortcut') {
      const scroll = el.querySelector('.settings-scroll');
      if (!scroll) return;
      const bounds = scroll.getBoundingClientRect();
      const first = [...scroll.querySelectorAll('[data-f]:enabled, summary, .btn:enabled')].find(control => {
        const rect = control.getBoundingClientRect();
        return rect.height && rect.top >= bounds.top && rect.bottom <= bounds.bottom;
      });
      (first || scroll).focus({ preventScroll: true });
    } else {
      el.querySelector(origin === 'picker' ? '#category-picker' : '.category[aria-current=true]')?.focus({ preventScroll: true });
    }
  }

  // Only the launcher language is applied immediately. draw() uses the existing in-memory draft.
  async function liveLang(code) {
    if (code === getLang()) return;
    try {
      await api('save_config', { config: { ...cfg, lang: code } });
    } catch (e) {
      model.lang = getLang();
      draw();
      toast(errText(e), 'error');
      return;
    }
    cfg.lang = code;
    // Keep the in-game F1 menu in step: it reads [gfx] ui_language from ObeliskChamber.ini.
    // zh maps to the zh pack; any other launcher language falls back to English there.
    try {
      await api('write_settings', { edits: [{ file: 'game', section: 'gfx', key: 'ui_language', value: code === 'zh' ? 'zh' : 'auto' }] });
    } catch (e) { /* ObeliskChamber.ini may not exist yet; the menu keeps its current language */ }
    await setLang(code, () => {
      // The switch was saved above, so it is not a pending edit: the picker shows the new language and the
      // save bar does not count it. Everything else keeps the value it had before the switch.
      model.lang = code;
      orig.lang = JSON.stringify(code);
      draw();
      ctx.help(t('settings.intro'));
      ctx.shell(); // navigation labels and the window title; the page keeps the edits above
    });
  }

  // The upscaler files the game will find with the folders as typed (found only when every file a feature needs is in one folder).
  let checkSeq = 0;
  async function checkFiles() {
    if (nativeLinux) return;
    const seq = ++checkSeq;
    const r = await api('upscaler_files', { fsrDir: fwd(model.fsr_dll || ''), dlssDir: fwd(model.dlss_dll || ''), xessDir: fwd(model.xess_dll || ''), frameGenDlss: model.frame_gen === 'dlss' })
      .catch(() => null);
    if (seq !== checkSeq || !r) return;
    const line = (name, x) => `${t(name)}: ${x.found ? t('settings.files.found', { detail: x.detail }) : t('settings.files.notFound', { detail: fileDetail(x.detail) })}`;
    // `warn`: a sentence appended in red and bold (the files of the Streamline folder the game does not use)
    const put = (which, text, warn) =>
      el.querySelectorAll(`[data-status="${which}"]`).forEach((n) => {
        n.textContent = text;
        if (warn) {
          const w = document.createElement('span');
          w.className = 'status-warn';
          w.textContent = ` ${warn}`;
          n.appendChild(w);
        }
      });
    put('fsr', `${line('settings.files.upscaling', r.fsr_upscaling)}. ${line('settings.files.frameGen', r.fsr_framegen)}.`);
    // With DLSS chosen (upscaling or frame generation), a folder that holds the rest of the Streamline SDK gets a note about the files this game does not use.
    const dlssOn = model.upscaler === 'dlss' || model.frame_gen === 'dlss';
    const unused = dlssOn && r.dlss.found && Array.isArray(r.dlss_unused) ? r.dlss_unused : [];
    put('dlss', `${line('settings.files.dlss', r.dlss)}. ${line('settings.files.dlssFrameGen', r.dlss_framegen)}.`,
      unused.length ? t('settings.files.dlssUnused', { files: unused.join(', ') }) : '');
    if (r.xess) put('xess', `${line('settings.files.xess', r.xess)}.`);
  }
  let checkTimer = 0;

  function bind() {
    const byId = Object.fromEntries(all.map((f) => [f.id, f]));
    el.querySelectorAll('[data-f]').forEach((input) => {
      const f = byId[input.dataset.f];
      const part = input.dataset.part;
      const name = input.closest?.('.field')?.querySelector('.name');
      if (name) {
        const partName = part ? ' · ' + t('settings.part.' + part) : '';
        input.setAttribute('aria-label', (f.exp ? textOf(f.exp, getLang()).title : t(f.label)) + partName);
        input.setAttribute('aria-describedby', name.id);
        if (!part || ['w','mode'].includes(part)) {
          input.id = 'setting-' + f.id;
          name.htmlFor = input.id;
        }
      }
      const onChange = async () => {
        if (blocked(f)) return;
        const v = input.type === 'checkbox' ? input.checked : input.value;
        // The first experimental feature a player ever turns on asks first (launcher.json experimental_ack).
        if (f.type === 'exp' && v && !cfg.experimental_ack) {
          if (!(await ctx.confirm(t('settings.exp.confirm'), t('settings.exp.confirmYes'), t('common.no')))) {
            input.checked = false;
            return;
          }
          try {
            await api('save_config', { config: { ...cfg, experimental_ack: true } });
            cfg.experimental_ack = true;
          } catch (e) {
            toast(errText(e), 'error');
          }
        }
        if (part) model[f.id] = { ...model[f.id], [part]: v };
        else model[f.id] = f.type === 'range' ? parseInt(v, 10) : v;
        if (f.type === 'language') {
          liveLang(v);
          return;
        }
        if (f.type === 'preset') {
          const p = PRESETS.find(([id]) => id === v);
          if (p) {
            model.render_ratio = p[2].render_ratio;
            model.shadow_size = p[2].shadow_size;
            model.quality = p[2].quality;
            for (const k of [...DETAIL_KEYS, 'ambient_occlusion']) if (!data.scene_env?.[k]) model[k] = p[2][k];
          }
          draw();
          return;
        }
        if (f.type === 'range') {
          el.querySelector(`[data-readout="${f.id}"]`).textContent = `${model[f.id]}${optName(f.unit || '%')}`;
          updateBar();
        } else if (input.type === 'text' || input.type === 'number') {
          updateBar();
          if (f.status) {
            clearTimeout(checkTimer);
            checkTimer = setTimeout(checkFiles, 300);
          }
        } else {
          draw(); // toggles and selects change dependent markup (labels, disabled inputs)
        }
      };
      input.addEventListener(input.type === 'range' || input.type === 'text' || input.type === 'number' ? 'input' : 'change', onChange);
    });
    el.querySelector('#exp-all-off')?.addEventListener('click', () => {
      for (const f of all) if (f.type === 'exp') model[f.id] = false;
      draw();
    });
    el.querySelector('#exp-show-all')?.addEventListener('change', (ev) => {
      showAll = ev.target.checked;
      draw();
    });
    el.querySelectorAll('[data-browse]').forEach((b) =>
      b.addEventListener('click', async () => {
        const f = byId[b.dataset.browse];
        const picked = await api('pick_folder', { title: t('common.choose', { label: t(f.label) }), start: model[f.id] || null });
        if (picked) {
          model[f.id] = picked;
          draw();
        }
      }),
    );
    el.querySelector('#read-retry')?.addEventListener('click', () => ctx.go('settings'));
    el.querySelectorAll('[data-tab]').forEach(b =>
      b.addEventListener('click', () => changeCategory(b.dataset.tab, 'list')));
    el.querySelector('#category-picker')?.addEventListener('change', e => changeCategory(e.target.value, 'picker'));
    el.querySelectorAll('[data-turn]').forEach(b => b.addEventListener('click', () => {
      const i = categories.findIndex(s => s.id === tab);
      changeCategory(categories[(i + Number(b.dataset.turn) + categories.length) % categories.length].id, 'shortcut');
    }));
    // the arrows beside a value: the previous or next choice, as left / right do
    el.querySelectorAll('[data-step]').forEach((b) =>
      b.addEventListener('click', () => {
        const input = b.parentElement.querySelector('[data-f]');
        if (!input || input.disabled) return;
        if (input.tagName === 'SELECT') {
          const n = input.options.length;
          let i = input.selectedIndex;
          do i = (i + Number(b.dataset.step) + n) % n; while (input.options[i].disabled && i !== input.selectedIndex);
          input.selectedIndex = i;
          input.dispatchEvent(new Event('change', { bubbles: true }));
        } else {
          input.click();
        }
      }),
    );
  }

  const revert = async () => {
    if (!(await ctx.confirm(t('settings.resetAsk'), t('common.revert'), t('common.cancel')))) return;
    for (const f of all) model[f.id] = JSON.parse(orig[f.id]);
    draw();
  };

  /** Save and Revert are key help at the bottom right; the count of unsaved changes rides on Save. */
  function updateBar() {
    const n = dirtyFields().length;
    ctx.keys([
      { kbd: 'R', pad: 'Y', label: t('common.revert'), run: revert, disabled: !n },
      { kbd: 'S', pad: 'X', label: t('common.save'), run: save, disabled: !n, note: n ? barText(n) : '' },
    ]);
  }

  let saving = false;
  async function save(leaving = false) {
    if (saving) return false;
    const pending = dirtyFields();
    const folders = pending.filter(f => ['game_dir', 'repo_dir'].includes(f.id));
    if (folders.length && pending.some(f => f.file !== 'config')) {
      // Never apply the current page's INI edits to a different installation.
      if (!(await ctx.confirm(t('settings.mixed'), t('settings.keepFolder'), t('common.cancel')))) return false;
      for (const f of folders) model[f.id] = JSON.parse(orig[f.id]);
      draw();
    }
    const edits = [];
    const cfgNew = { ...cfg };
    for (const f of dirtyFields()) {
      for (const [sec, key, value] of WRITE[f.type](f, model[f.id])) {
        if (f.file === 'config' && key === 'save_backups') {
          cfgNew.no_save_backups = value !== '1'; // stored inverted, so a launcher.json without it makes backups
        } else if (f.file === 'config') {
          cfgNew[key] = key === 'minimize_on_play' || key === 'nintendo_buttons' || key === 'game_art' || key === 'build_pipelines' || key === 'mods_browse' ? value === '1' : key === 'jobs' ? parseInt(value, 10) || 0 : key === 'runner' || key === 'mods_registry' ? String(value).trim() : fwd(value);
        } else if (value === null) {
          edits.push({ file: f.file, section: sec, key, value: '', remove: true });   // an experimental feature turned off
        } else {
          edits.push({ file: f.file, section: sec, key, value });
        }
      }
    }
    try {
      saving = true;
      if (edits.length) await api('write_settings', { edits });
      if (JSON.stringify(cfgNew) !== JSON.stringify(cfg)) await api('save_config', { config: cfgNew });
      setNintendoButtons(cfgNew.nintendo_buttons);
      toast(t('common.settingsSaved'), 'ok');
      ctx.guard(null);
      if (!leaving) ctx.go('settings');
      return true;
    } catch (e) {
      toast(errText(e), 'error');
      return false;
    } finally {
      saving = false;
    }
  }

  ctx.guard(async () => {
    if (saving) return false;
    if (!dirtyFields().length) return true;
    const choice = await ctx.confirm(t('settings.leave'), t('common.save'), t('settings.stay'), t('settings.drop'));
    return choice === 'discard' || (choice && await save(true));
  });
  ctx.help(t('settings.intro'));
  draw();
  // Moving between displays need not resize the webview. Keep drafts and focus on a monitor change.
  ctx.onDisplayChange?.(() => {
    const current = monitorSize();
    if (String(monitor) === String(current)) return;
    monitor = current;
    if (tab === 'display') draw();
  });
}
