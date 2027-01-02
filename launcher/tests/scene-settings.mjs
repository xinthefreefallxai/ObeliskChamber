// SPDX-License-Identifier: GPL-3.0-or-later
// Run with npm test in launcher/. Exercise the settings page without starting Tauri.
import assert from 'node:assert/strict';
import { registerHooks } from 'node:module';
import test from 'node:test';
import { readdirSync, readFileSync } from 'node:fs';
import { en } from '../src/locales/en.js';
import { zh } from '../src/locales/zh.js';

const stubs = {
  '../util.js': 'export const api = (...args) => globalThis.command(...args), esc = String, icon = () => "", refreshIcons = () => {}, toast = () => {}, errText = String;',
  '../i18n.js': 'export const t = (key, args) => args?.name ? key + " " + args.name : key, getLang = () => "en", listLangs = () => [], setLang = () => {};',
  '../rusttext.js': 'export const fileDetail = String;',
  '../experimental.js': 'export const FEATURES = [], valueOf = String, valueOn = Boolean, isOn = Boolean, textOf = String;',
};
const hooks = registerHooks({
  load(url, context, next) {
    for (const [path, source] of Object.entries(stubs))
      if (url === new URL(path, new URL('../src/pages/settings.js', import.meta.url)).href)
        return { format: 'module', source, shortCircuit: true };
    return next(url, context);
  },
});
const { render } = await import('../src/pages/settings.js');
// The query bypasses the settings page's rusttext stub, keeping the key-returning i18n stub.
const { buildReason } = await import('../src/rusttext.js?reasons');
hooks.deregister();

test('Set up translates the builder reasons with both executable names', () => {
  const reasons = {
    notBuilt: 'is not built yet',
    changedExe: 'does not match the last completed build',
    noRecord: 'has no finished build record',
    olderRelease: 'was built by an older release',
    needCompat: 'was built for processors with FMA3; this one needs the compatible build',
    canFma: 'is the compatible build; this processor runs the faster FMA3 build',
  };
  for (const game of ['ObeliskChamber', 'ObeliskChamber.exe']) {
    for (const [reason, suffix] of Object.entries(reasons)) {
      const key = 'setup.reason.' + reason;
      assert.equal(buildReason(game + ' ' + suffix), key);
      assert.ok(zh.strings[key]);
    }
    const unknown = game + ' has a new message';
    assert.equal(buildReason(unknown), unknown);
  }
  for (const [reason, text] of Object.entries({
    patches: 'the exefs patches in mods changed (Set up applies them)',
    sites: 'the hook sites of mods changed (Set up lifts the game with them)',
    modSwap: 'the code of the installed mods is missing or damaged (mod_swap)',
    options: 'build_options.json changed (Set up builds with it)',
    translator: 'this release changes the shader translator (shaders are translated again)',
    release: 'this release changes lifter, sdk',
  })) assert.equal(buildReason(text), 'setup.reason.' + reason);
});

async function picture(game = {}, game_version = '131072', scene_env = {}, native_hooks = null) {
  globalThis.window = {};
  let edits = [], keys;
  globalThis.command = async (name, args) => {
    if (name === 'read_settings') return { game, game_version, scene_env, native_hooks, controls: {}, controls_exists: true };
    if (name === 'write_settings') edits = args.edits;
    if (name === 'upscaler_files') return null;
    return {};
  };
  const controls = {};
  const el = {
    querySelector: () => null,
    querySelectorAll(selector) {
      if (selector !== '[data-f]') return [];
      return [...this.innerHTML.matchAll(/<select data-f="([^"]+)"([^>]*)>(.*?)<\/select>/gs)].map(([, f, attrs, html]) =>
        controls[f] = { dataset: { f }, html, disabled: attrs.includes('disabled'),
          addEventListener(_, fn) { this.change = async value => { this.value = value; await fn(); }; } });
    },
  };
  let guard;
  const navigation = [];
  await render(el, { tab: 'graphics', keys: k => keys = k, guard(fn) { guard = fn; }, help() {}, go(page) { navigation.push([page, guard]); } });
  return { controls, el, navigation, save: async () => { await keys[1].run(); return Object.fromEntries(edits.map(e => [e.section + '.' + e.key, e.value])); } };
}

test('Game is the default and Native presets also save Game reflections', async () => {
  const { controls, save } = await picture({ 'fefw.reflections': 'off' });
  assert.match(controls.own_renderer.html, /value="0" selected/);
  assert.equal(controls.own_glow_width.disabled, true);
  await controls.own_renderer.change('1');
  assert.equal(controls.reflections.disabled, true);
  assert.equal(controls.own_glow_width.disabled, false);
  assert.match(controls.own_glow_width.html, /value="console" selected/);
  await controls.own_glow_width.change('picture');
  await controls.preset.change('low');
  assert.match(controls.preset.html, /value="low" selected/);
  const edits = await save();
  assert.equal(edits['gfx.own_renderer'], '1');
  assert.equal(edits['gfx.own_glow_width'], 'picture');
  assert.equal(edits['gfx.own_renderer_uncalled'], undefined);
  assert.equal(edits['fefw.reflections'], 'reduced');
});

test('Native on update 131072 ignores reflections for matching and Low still matches after switching back', async () => {
  const { controls } = await picture({ 'gfx.own_renderer': '1', 'fefw.reflections': 'off' });
  assert.match(controls.preset.html, /value="medium" selected/);
  await controls.preset.change('low');
  await controls.own_renderer.change('0');
  assert.match(controls.preset.html, /value="low" selected/);
});

test('a manual Game reflections edit survives selecting Native before saving', async () => {
  const { controls, save } = await picture();
  await controls.reflections.change('off');
  await controls.own_renderer.change('1');
  assert.equal(controls.reflections.disabled, true);
  assert.deepEqual(await save(), { 'gfx.own_renderer': '1', 'fefw.reflections': 'off' });
});

test('a Native preset leaves environment-controlled reflections alone', async () => {
  const { controls, el, save } = await picture({}, '131072', { reflections: 'off' });
  assert.equal(controls.reflections.disabled, true);
  assert.match(el.innerHTML, /data-status="note-reflections">settings.renderer.env NXRT_FEFW_REFLECTIONS</);
  await controls.own_renderer.change('1');
  await controls.preset.change('low');
  assert.match(controls.reflections.html, /value="off" selected/);
  assert.equal((await save())['fefw.reflections'], undefined);
});

test('switching to Game keeps a pending glow edit in the save', async () => {
  const { controls, save } = await picture({ 'gfx.own_renderer': 'yes' });
  await controls.own_glow_width.change('picture');
  await controls.own_renderer.change('0');
  await controls.preset.change('low');
  const edits = await save();
  assert.equal(edits['gfx.own_renderer'], '0');
  assert.equal(edits['gfx.own_glow_width'], 'picture');
  assert.equal(edits['fefw.reflections'], 'reduced');
});

test('glow can be the only pending edit on Game, unless the environment sets it', async () => {
  for (const locked of [false, true]) {
    const { controls, save } = await picture({}, '131072', locked ? { own_glow_width: 'console' } : {});
    await controls.own_renderer.change('1');
    await controls.own_glow_width.change('picture');
    await controls.own_renderer.change('0');
    assert.equal(controls.own_glow_width.disabled, true);
    assert.deepEqual(await save(), locked ? {} : { 'gfx.own_glow_width': 'picture' });
  }
});

test('handwritten renderer and glow settings ignore case', async () => {
  for (const [value, expected] of [['OFF', '0'], ['On', '1']]) {
    const { controls } = await picture({ 'gfx.own_renderer': value, 'gfx.own_glow_width': 'Picture' });
    assert.ok(controls.own_renderer.html.includes('value="' + expected + '" selected'));
    assert.match(controls.own_glow_width.html, /value="picture" selected/);
  }
});

test('the preset explains a fixed render size without changing it', async () => {
  assert.doesNotMatch((await picture()).el.innerHTML, /data-status="note-preset"/);
  for (const env of [false, true]) {
    const { el, controls, save } = await picture(env ? {} : { 'fefw.render': '1920x1080' }, '131072', env ? { render: '1920x1080' } : {});
    await controls.preset.change('ultra');
    assert.match(el.innerHTML, /data-status="note-preset">settings.preset.fixed/);
    assert.match(controls.preset.html, /value="ultra" selected/);
    assert.equal((await save())['fefw.render'], undefined);
  }
  for (const pack of [en, zh]) {
    assert.match(pack.strings['settings.preset.fixed'], /F1/);
    assert.match(pack.strings['settings.preset.fixed'], /Game/);
  }
});

test('both supported game updates offer Native controls', async () => {
  for (const version of ['131072', '1.2.0']) {
    const { controls, el } = await picture({ 'gfx.own_renderer': '1' }, version);
    assert.equal(controls.own_glow_width.disabled, false);
    assert.equal(controls.reflections.disabled, version === '131072');
    assert.doesNotMatch(el.innerHTML, /settings.renderer.fallback/);
  }
});

test('Native counts editable reflections on 1.2.0 and before the version is known', async () => {
  for (const version of ['1.2.0', null]) {
    const { controls, save } = await picture({ 'gfx.own_renderer': '1', 'fefw.reflections': 'off' }, version);
    assert.equal(controls.reflections.disabled, false);
    assert.match(controls.preset.html, /settings.preset.custom/);
    await controls.reflections.change('full');
    assert.match(controls.preset.html, /value="medium" selected/);
    await controls.own_renderer.change('0');
    assert.equal(controls.reflections.disabled, false);
    assert.equal((await save())['fefw.reflections'], 'full');
  }
});

test('an unsupported game update keeps Game controls and explains the fallback', async () => {
  const { controls, el } = await picture({ 'gfx.own_renderer': '1' }, '');
  assert.equal(controls.reflections.disabled, false);
  assert.equal(controls.own_glow_width.disabled, true);
  assert.match(el.innerHTML, /data-status="note-own_renderer"><span class="status-warn">settings.renderer.fallback</);
  assert.match(el.innerHTML, /data-status="note-own_glow_width">settings.renderer.fallback</);
  assert.doesNotMatch(el.innerHTML, /settings.glow.game/);
});

test('unavailable picture settings put the reason in a visible status line', async () => {
  const { controls, el } = await picture();
  assert.match(el.innerHTML, /data-status="note-own_glow_width">settings.glow.game</);
  await controls.own_renderer.change('1');
  assert.match(el.innerHTML, /data-status="note-reflections">settings.reflections.native</);
  assert.doesNotMatch(el.innerHTML, /data-status="note-own_glow_width"/);
});

test('environment overrides are shown without saving them', async () => {
  const { controls, save, el } = await picture({}, '131072', { own_renderer: 'true', own_glow_width: 'picture' });
  assert.match(el.innerHTML, /data-status="note-own_renderer">settings.renderer.env NXRT_GFX_OWN_RENDERER</);
  assert.match(el.innerHTML, /data-status="note-own_glow_width">settings.renderer.env NXRT_GFX_OWN_GLOW_WIDTH</);
  assert.equal(controls.own_renderer.disabled, true);
  assert.equal(controls.own_glow_width.disabled, true);
  assert.match(controls.own_glow_width.html, /value="picture" selected/);
  await controls.own_renderer.change('0');
  assert.deepEqual(await save(), {});
});

const hookMessages = {
  noRecord: 'Using Game. This program has no record of {renderer} scene hooks. Run Set up again.',
  wrongRecordSize: 'Using Game. The {renderer} hook record has the wrong size. Run Set up again.',
  changedCode: 'Using Game. Modified code blocks {renderer} scene hooks. Check the Set up log, disable the conflicting patch and run Set up again.',
  modHook: 'Using Game. A mod conflicts with a {renderer} scene hook. Check the setup log, move that mod out temporarily and run Set up again.',
  unverified: 'Using Game. This build could not verify {renderer} scene hooks. Check the Set up log and run Set up again.',
};

test('a verified hook problem explains Game in both languages', async () => {
  for (const reason of Object.keys(hookMessages)) {
    const { el, controls } = await picture({ 'gfx.own_renderer': '1' }, '1.2.0', {}, reason);
    const key = 'settings.renderer.' + reason;
    assert.ok(el.innerHTML.includes(key) && en.strings[key] && zh.strings[key]);
    assert.equal(controls.own_glow_width.disabled, true);
    assert.equal(controls.reflections.disabled, false);
    await controls.own_renderer.change('0');
    assert.ok(!el.innerHTML.includes(key));
  }
});

test('RecompLauncher declares direct play through the headless launcher for both platforms', () => {
  const { start, prepare } = JSON.parse(readFileSync(new URL('../../recomplauncher.json', import.meta.url), 'utf8'));
  assert.equal(start.opens, 'game');
  assert.deepEqual(start.args, ['--play']);
  assert.deepEqual(start.program, ['ObeliskChamber-launcher.exe', 'ObeliskChamber-launcher.AppImage']);
  assert.deepEqual(prepare.args, ['--prepare', '--game={input:game}']);
});

test('RecompLauncher describes the same water reflections as the settings page', () => {
  const config = JSON.parse(readFileSync(new URL('../../recomplauncher.json', import.meta.url), 'utf8'));
  assert.equal(config.settings.find(s => s.id === 'reflections').help, en.strings['settings.reflections.hint']);
});

test('the Chinese F1 table covers the shared launcher choices and startup notices', () => {
  const ini = readFileSync(new URL('../../locales/zh.ini', import.meta.url), 'utf8');
  const rows = new Map(ini.split(/\r?\n/).map(line => line.split(' = ')));
  for (const key of ['renderer.label', 'renderer.game', 'renderer.native', 'renderer.hint', 'renderer.fallback',
    'glow.label', 'glow.wide', 'glow.narrow', 'glow.hint', 'reflections.native', 'reflections.reduced', 'reflections.hint']) {
    const label = en.strings['settings.' + key];
    assert.ok(rows.get(label), label);
  }
  for (const [reason, label] of Object.entries(hookMessages)) {
    const key = 'settings.renderer.' + reason;
    assert.equal(en.strings[key], label);
    assert.ok(rows.get(label), label);
    assert.equal(rows.get(label), zh.strings[key]);
  }
  for (const label of ['Using Game. {renderer} could not start. Check the log for details.',
    'Using Game. {renderer} ran out of memory and will retry.',
    '{renderer} could not draw this scene. The driver refused a shader pipeline.'])
    assert.ok(rows.get(label), label);
});

test('Set up can repair absent or incompatible hook records', () => {
  for (const pack of [en, zh]) {
    assert.ok(pack.strings['setup.reason.changedExe']);
    for (const key of Object.keys(hookMessages)) {
      const message = pack.strings['settings.renderer.' + key];
      assert.ok(message);
      assert.equal(/Run Set up again|重新运行安装设置/.test(message), ['noRecord', 'wrongRecordSize'].includes(key));
    }
  }
});

test('both built-in languages have the scene and glow choices', () => {
  for (const pack of [en, zh])
    for (const key of ['renderer.label', 'renderer.game', 'renderer.native', 'renderer.fallback', 'glow.label', 'glow.wide', 'glow.narrow', 'glow.game', 'reflections.native'])
      assert.ok(pack.strings['settings.' + key]);
});

// Follow the F1 translation calls, including the labels and help passed through the menu helpers.
// Device names, paths, numbers and user-supplied values are only known at run time.
function menuStrings() {
  const read = path => readFileSync(new URL('../../' + path, import.meta.url), 'utf8');
  const game = 'runtime/games/ObeliskChamber/ObeliskChamber_';
  const menu = read(game + 'menu.cpp').replace(/\/\/[^\n]*/g, '').replace(/"\s*\r?\n\s*"/g, '');
  const presets = read(game + 'presets.h');
  const keys = new Set();
  const literal = /"(?:\\.|[^"\\])*"/g;
  const strings = text => Array.from(text.matchAll(literal), m => JSON.parse(m[0]));
  const add = value => { if (value && /[a-z]/i.test(value) && !/^\d+ x \d+$/.test(value)) keys.add(value.trim()); };
  function row(label, description) {
    add(label);
    add(description);
  }
  for (const [, value] of menu.matchAll(/\b(?:tr|section|add)\(\s*("(?:\\.|[^"\\])*")/g)) add(JSON.parse(value));
  for (const [, value] of menu.matchAll(/\bImGui::(?:Text(?:Wrapped|Disabled|Unformatted)?|Button|TableSetupColumn)\("([a-z][^"]*)"/gi)) add(value);
  for (const [, what, args] of menu.matchAll(/\b(row|button|ini_combo_row|ini_percent_row)\(m,\s*((?:"(?:\\.|[^"\\])*"|[^";])*)[;]/g)) {
    const params = args.replace(/\*ini_key\([^)]+\),\s*/, '');
    const values = strings(params.split('std::array')[0]);
    if (what === 'ini_percent_row') values.shift();
    if (args.includes('When::') && !args.startsWith('"')) {
      if (values.length === 1) add(values[0]);
      continue;
    }
    if (what === 'button' && !params.startsWith('"' + values[0] + '",')) values.length = 1;
    row(values[0], values[1]);
    if (what === 'ini_combo_row' && args.includes('std::array')) strings(params.split('}.data()')[0]).forEach(add);
  }
  for (const [, value] of menu.matchAll(/std::vector<const char\*> names = \{"([^"]+)"/g)) add(value);
  for (const [, value] of menu.matchAll(/constexpr const char\* k(?:HdrHelp|AutoHdr|ShadowHelp|Native\w+|SharedUiBrightness) = "([^"]+)"/g)) add(value);
  for (const [, name, body] of (menu + presets).matchAll(/const char\* (k\w+)\[[^\]]*\] = \{([\s\S]*?)\};/g))
    if (name !== 'kPresetDefaults' && !name.endsWith('Keys') && !name.endsWith('Vals')) strings(body).forEach(add);
  for (const [, label, description] of menu.matchAll(/\{"([^"]+)", "##\w+", &c\.[^}]*?, "([^"]+)"\}/g)) row(label, description);
  for (const [, text] of menu.matchAll(/(?:\breturn |\bconst char\* (?:hint|rate) = |const char\* other = )([^;]+);/g))
    if (text.startsWith('"') || text.startsWith('ck.fps240')) strings(text).forEach(add);
  for (const [, text] of menu.matchAll(/(?:combo|ini_combo_row)\(m, [^;]+?, (?:\d+|static_cast<int>\(names.size\(\)\)), "([^"]+)"/g)) add(text);
  for (const [, body] of menu.matchAll(/(?:kKeyRows|kPhases)\[\] = \{([\s\S]*?)\};/g)) strings(body).forEach(add);
  for (const [, label] of menu.matchAll(/\{"(?:speed|picture|amd_intel)", "([^"]+)"\}/g)) add(label);
  for (const [, name] of presets.match(/kGraphicsPresets\[\] = \{([\s\S]*?)\};/)[1].matchAll(/\{"([^"]+)"/g)) add(name);
  for (const [, text] of read('runtime/src/gfx/render_status.cpp').matchAll(/return "([^"]+)";/g)) add(text);
  // Four long catalogue entries use shorter descriptions in the fixed-height footer.
  const summaries = new Map([...menu.matchAll(/key == "(\w+)"\) return tr\("([^"]+)"\)/g)].map(([, key, text]) => [key, text]));
  for (const entry of JSON.parse(read('runtime/docs/experimental.json')).entries) {
    const { title, help: description, tested } = entry.text.en;
    add(title);
    const short = summaries.get(entry.key);
    if (short) row(title, short);
    else {
      add(description);
      add(tested);
    }
  }
  // The restart list uses every restart label. A failed preset save can also name a live setting.
  const presetKeys = strings(presets.match(/kPresetKeys\[\d*\] = \{([^}]+)\}/)[1]);
  for (const [, key, restart, label] of menu.matchAll(/\{"\w+", "(\w+)", "[^"]*", Norm::\w+, (true|false), "([^"]+)"/g))
    if (restart === 'true' || presetKeys.includes(key)) add(label);
  for (const [, label] of menu.matchAll(/(?:combo\(m,|ini_combo_row\(m,)[^;]*?, "((?:Custom|Other|Not connected)[^"]*)"\)/g)) add(label);
  for (const [, a, b] of menu.matchAll(/\btr\([^"()]*\? "([^"]+)" : "([^"]+)"\)/g)) { add(a); add(b); }
  for (const [, body] of presets.matchAll(/const char\* scene_(?:view_note|setting_reason)\([^{]+\{([\s\S]*?)\n\}/g))
    strings(body).filter(s => s.includes(' ')).forEach(add);
  for (const [, line] of presets.match(/kOutputChoices\[\] = \{([\s\S]*?)\};/)[1].matchAll(/\{([^}]+)\}/g))
    strings(line).slice(2).forEach(add);
  const haptic = read('runtime/src/gfx/haptic.cpp');
  for (const [, label] of haptic.match(/const char\* backend_name\([^}]+/)[0].matchAll(/return "([^"]+)"/g)) add(label);
  for (const [, text] of haptic.matchAll(/\b(?:note|drop_to_rumble)\("([^"]+)"/g))
    if (text !== '%s') add(text); // note("%s", why) passes through the drop_to_rumble message.
  for (const [, label] of read('runtime/src/gfx/overlay.cpp').matchAll(/\btr\("([^"]+)"/g)) add(label);
  const zh = new Map();
  for (const line of read('locales/zh.ini').split(/\r?\n/)) {
    if (!line.trim() || /^\s*[#;]/.test(line)) continue;
    const split = line.indexOf(line.includes('\t') ? '\t' : '=');
    if (split > 0) zh.set(line.slice(0, split).trim(), line.slice(split + 1).trim());
  }
  return { keys, zh };
}

test('F1 offers one live HDR path and explains when Auto enables it', () => {
  const { keys, zh } = menuStrings();
  const menu = readFileSync(new URL('../../runtime/games/ObeliskChamber/ObeliskChamber_menu.cpp', import.meta.url), 'utf8');
  assert.match(menu, /kHdrModeNames\[\] = \{"Off", "On", "Auto"\}/);
  const help = [...keys].find(key => key.startsWith("On requests the game's HDR picture."));
  assert.match(help, /Auto.*operating system.*HDR enabled/);
  assert.match(zh.get(help), /自动.*系统.*HDR/);
  assert.ok(keys.has("1 keeps the original highlights. 2 brightens them."));
  assert.ok(keys.has("Off limits highlights to paper white"));
  assert.doesNotMatch(menu, /gt_tonemap|Restart for brighter highlights/);
});

test('HDR UI brightness uses the game slider across both menus', () => {
  const { keys, zh } = menuStrings();
  const help = "Shared with the game's Brightness menu";
  assert.ok(keys.has(help));
  assert.match(zh.get(help), /亮度菜单同步/);
  const guide = readFileSync(new URL('../../docs/SETTINGS_GUIDE.md', import.meta.url), 'utf8');
  assert.match(guide, /UI brightness.*Recomp Options and F1.*0–10.*Brightness/);
  assert.match(guide, /gt_tonemap.*ui_nits.*no effect/);
});

test('F1 preset help leaves the version restriction to the reflections row in both languages', () => {
  const { keys, zh } = menuStrings();
  const help = [...keys].find(key => key.startsWith('Sets render scale, shadows and quality now.'));
  assert.match(help, /Restart for reflections,/);
  assert.match(zh.get(help), /反射、/);
  assert.ok([...keys].some(key => key.includes('nearby reflections in water from 1.2.0')));
  assert.ok([...keys].some(key => key.includes('room reflections on this update')));
});

test('the Chinese F1 table covers menu labels, choices and help with matching format arguments', () => {
  const { keys, zh } = menuStrings();
  assert.ok(keys.size > 500, 'F1 text extraction missed the menu');
  const formats = s => s.replaceAll('%%', '').match(/%[-+#0]*\d*(?:\.\d+)?(?:hh|ll|[hlz])?[diouxXeEfFgGaAcspn]/g) ?? [];
  const missing = [...keys].filter(key => !zh.get(key));
  assert.deepEqual(missing, []);
  for (const key of keys) assert.deepEqual(formats(zh.get(key)), formats(key), key);
});

test('the launcher template includes the settings and setup keys added with the 3D renderer', () => {
  const template = JSON.parse(readFileSync(new URL('../locales/template.json', import.meta.url), 'utf8'));
  const added = ['setup.reason.changedExe', 'settings.reflections.native'];
  for (const key of Object.keys(en.strings).filter(key => /^settings\.(renderer|glow)\./.test(key) || added.includes(key)))
    assert.equal(template.strings[key], '', key);
});

test('the launcher uses the shared 3D renderer name in both languages', async () => {
  const read = path => readFileSync(new URL('../../' + path, import.meta.url), 'utf8');
  const names = JSON.parse(read('runtime/docs/renderer.json'));
  const tauri = registerHooks({
    resolve(specifier, context, next) {
      return specifier === '@tauri-apps/api/core'
        ? { shortCircuit: true, url: 'data:text/javascript,export const invoke = async () => ({});' }
        : next(specifier, context);
    },
  });
  try {
    const { t, setLang } = await import('../src/i18n.js?real-translator');
    globalThis.document = { documentElement: { classList: { toggle() {} } } };
    for (const pack of [en, zh]) {
      await setLang(pack.code);
      assert.equal(t('settings.renderer.label'), pack === en ? '3D Renderer' : '3D 渲染器');
      assert.equal(t('settings.renderer.game'), 'Game');
      assert.equal(t('settings.renderer.native'), names[pack.code]);
      assert.ok(t('settings.renderer.hint').includes(names[pack.code]));
      assert.match(t('settings.renderer.hint'), /experimental|实验性/);
      assert.match(t('settings.renderer.hint'), /3D shaders|3D 着色器/);
      assert.match(t('settings.renderer.hint'), /mods.*may have no effect|模组可能不会生效/i);
      for (const [key, text] of Object.entries(pack.strings)) {
        assert.ok(!text.includes(names[pack.code]), key);
        assert.doesNotMatch(t(key), /\{renderer\}/, key);
        if (/^settings\.(renderer|glow|reflections)\./.test(key)) assert.doesNotMatch(text, /\bNative\b|Scene renderer|原生渲染器|场景渲染器/, key);
      }
    }
  } finally {
    tauri.deregister();
    delete globalThis.document;
  }
});

test('the lighting shader tip identifies Game and the comparison shortcut', () => {
  const guide = readFileSync(new URL('../../docs/SETTINGS_GUIDE.md', import.meta.url), 'utf8');
  const tip = guide.split('**Lighting shader edit')[1].split('Linux:')[0];
  assert.match(tip, /edited_shaders = false/);
  assert.match(tip, /\bGame\b/);
  assert.match(tip, /\bF7\b/);
});

test('the game menus and notices keep renderer names out of translated text', () => {
  const read = path => readFileSync(new URL('../../' + path, import.meta.url), 'utf8');
  const names = JSON.parse(read('runtime/docs/renderer.json'));
  const game = 'runtime/games/ObeliskChamber/ObeliskChamber_';
  const gfx = 'runtime/src/gfx/';
  const sources = ['locales/zh.ini', 'recomplauncher.json', game + 'menu.cpp', game + 'presets.h', game + 'optmenu.cpp',
    gfx + 'overlay.cpp', gfx + 'own/own_scene.cpp', gfx + 'nvn/nvn_own.cpp', gfx + 'render_status.cpp'];
  for (const source of sources) {
    const text = read(source);
    for (const name of Object.values(names)) assert.ok(!text.includes(name), source);
    const playerText = source.endsWith('.ini') ? text.split(/\r?\n/) : [...text.matchAll(/"([^"\n]+)"/g)].map(m => m[1]);
    for (const s of playerText)
      if (!s.includes('HDR') && s !== 'Native' && !s.startsWith('Native = ')) assert.doesNotMatch(s, /\bNative\b|Scene renderer|原生渲染器|场景渲染器/, source);
  }
  const guides = ['README.md', 'docs/FEATURES.md', 'docs/SETTINGS_GUIDE.md', 'runtime/docs/config/render-thread.md'];
  for (const file of [...guides, 'docs/MODDING.md', 'docs/PLAYING.md']) {
    const doc = read(file);
    assert.ok(doc.includes(names.en), file);
    if (guides.includes(file)) assert.ok(doc.includes('3D Renderer'), file);
    assert.doesNotMatch(doc, /\bNative\b(?! versions of)|Scene renderer/, file);
  }
  const config = new URL('../../runtime/docs/config/', import.meta.url);
  for (const file of readdirSync(config).filter(name => name.endsWith('.md'))) {
    // Native code and the native CPU routines listed in env-vars.md are unrelated to rendering.
    const doc = readFileSync(new URL(file, config), 'utf8');
    assert.doesNotMatch(doc, /Scene renderer|\bNative (?:renderer|scene|hooks|3D)\b|\b(?:Game (?:or|and|\/) |block )Native\b/, file);
  }
});

test('successful settings save reopens the page without asking to discard changes', async () => {
  const page = await picture();
  await page.controls.own_renderer.change('1');
  await page.save();
  assert.deepEqual(page.navigation, [['settings', null]]);
});
