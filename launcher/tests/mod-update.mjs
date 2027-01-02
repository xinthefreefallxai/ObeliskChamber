// SPDX-License-Identifier: GPL-3.0-or-later
// Run with node --test tests/mod-update.mjs in launcher/. No network or installed mods needed.
import assert from 'node:assert/strict';
import { registerHooks } from 'node:module';
import test from 'node:test';

const hooks = registerHooks({
  load(url, context, next) {
    if (url === new URL('../src/experimental.js', import.meta.url).href)
      return { format: 'module', shortCircuit: true, source: 'export const countOn = () => 0;' };
    if (url === new URL('../src/util.js', import.meta.url).href)
      return { format: 'module', shortCircuit: true, source:
        'export const api = (...args) => globalThis.command(...args), esc = String, icon = () => "", refreshIcons = () => {}, toast = () => {}, errText = e => globalThis.translateError ? globalThis.translateError(e) : String(e);' };
    if (url === new URL('../src/i18n.js', import.meta.url).href)
      return { format: 'module', shortCircuit: true, source: 'export const t = key => key;' };
    return next(url, context);
  },
});
const { render, omitted, resultText, groupButtons, installFailure, loadReason } = await import('../src/pages/mods.js');
const { actionError, stepDetail, statusText } = await import('../src/rusttext.js');
const { render: play, showRecovery } = await import('../src/pages/play.js');
hooks.deregister();

test('launcher refusals and unfinished builds have translatable messages', async () => {
  assert.equal(stepDetail({ detail: 'The previous build did not finish.' }), 'setup.reason.unfinished');
  assert.equal(actionError('Cannot read Pack/mod.ini: denied'), 'mods.readIni');
  assert.equal(actionError('Wait until the other operation in this game folder has finished, then try again.'), 'common.busyFolder');
  assert.equal(actionError('This update needs a base game. Copy G:/base elsewhere and choose the copy under Base game files before unpacking again.'), 'setup.copyBase');
  assert.equal(actionError('Free space is unknown. Unpacking needs 1200 MiB free (1.26 GB), including room to keep the previous copy. Check these copies. Remove only ones you no longer need: G:/nup_dump.old'), 'setup.freeUnknown setup.spaceNeeded setup.keptCopies');
  assert.equal(actionError('Two mods would both be named Blue.'), 'mods.sameName');
  const { readFileSync } = await import('node:fs');
  const template = JSON.parse(readFileSync(new URL('../locales/template.json', import.meta.url))).strings;
  const { en } = await import('../src/locales/en.js');
  const { zh } = await import('../src/locales/zh.js');
  for (const key of Object.keys(en.strings).filter(k => /^(mods|play|setup|saves|common|trinity|trinityPage)\./.test(k))) {
    assert.ok(key in template && key in zh.strings, key);
  }
});

const installed = { id: '1', name: 'desktop.zip', added_at: 20 };
const variant = { id: '2', name: 'source.zip', added_at: 30 };
const older = { id: '3', name: 'other.zip', added_at: 10 };

async function update(files, choose = false, refresh) {
  const item = { source: 'gamebanana', id: '7', name: 'Example' };
  const mod = { folder: '01-Example', name: item.name, gamebanana_id: item.id, top_level: true, source_file_id: installed.id };
  const downloads = [];
  let mods = [mod];
  globalThis.command = async (name, args) => {
    if (name === 'get_config') return { mods_browse: true };
    if (name === 'mods_list') return { mods, clashes: [] };
    if (name === 'mods_browse_detail') return { item: { ...item, name: 'Renamed' }, files, screenshots: [] };
    if (name === 'mods_download') {
      downloads.push(args.file.id);
      return { candidates: [{ name: 'Renamed' }] };
    }
    return {};
  };
  let click, pick, onSetup;
  const fileButton = { dataset: { file: variant.id }, addEventListener(_, fn) { pick = fn; } };
  const button = { dataset: { act: 'update' }, addEventListener(_, fn) { click = fn; } };
  const card = { dataset: { mod: mod.folder }, querySelectorAll: () => [button] };
  const el = { querySelector: () => null, querySelectorAll: q => q === '[data-mod]' ? [card] : q === '[data-file]' ? [fileButton] : [] };
  await render(el, { onSetup(fn) { onSetup = fn; }, onStatus() {}, guard() {}, help() {} });
  await click();
  if (refresh) {
    mods = refresh(mod);
    await onSetup({ state: 'done' }); // reload the installed list while the chooser stays open
  }
  if (choose) {
    pick();
    await new Promise(resolve => setImmediate(resolve));
  }
  return { html: el.innerHTML, downloads };
}

test('one newer file among variants opens the chooser without downloading', async () => {
  for (const files of [[installed, variant], [older, installed, variant], [variant, older]]) {
    const { html, downloads } = await update(files);
    assert.deepEqual(downloads, []);
    for (const file of files) assert.ok(html.includes('data-file="' + file.id + '"'));
  }
});

test('choosing a file after the page was renamed still replaces the installed folder', async () => {
  const { html, downloads } = await update([installed, variant], true);
  assert.deepEqual(downloads, [variant.id]);
  assert.match(html, /value="01-Example"/);
  assert.match(html, /<span class="chip warn"[^>]*>mods.installReplaces/);
  assert.doesNotMatch(html, /hidden>mods.installReplaces/);
  assert.match(html, /id="install-go"/);
});

test('the chooser follows a renumbered mod and ignores a different mod in the old folder', async () => {
  const { html } = await update([installed, variant], true, mod => [
    { ...mod, folder: '02-Example' }, { ...mod, gamebanana_id: '8' }, { ...mod, folder: 'nested', top_level: false },
  ]);
  assert.match(html, /value="02-Example"/);
});

test('the chooser keeps a matching folder but leaves a missing or ambiguous replacement to the installer', async () => {
  const other = mod => ({ ...mod, folder: '02-Example' });
  const same = await update([installed, variant], true, mod => [other(mod), mod]);
  assert.match(same.html, /value="01-Example"/);
  for (const refresh of [() => [], mod => [other(mod), { ...mod, folder: '03-Example' }]]) {
    const { html } = await update([installed, variant], true, refresh);
    assert.match(html, /value="Renamed"/);
  }
});

test('when the original file disappears even a lone replacement requires a choice', async () => {
  for (const files of [[variant], [older], []]) {
    const { html, downloads } = await update(files);
    assert.deepEqual(downloads, []);
    assert.match(html, /mods.updateUnknown/);
    assert.match(html, files.length ? /data-file=/ : /mods.noFiles/);
  }
  const { html, downloads } = await update([variant], true);
  assert.deepEqual(downloads, [variant.id]);
  assert.match(html, /Renamed · source.zip/);
  assert.match(html, /value="01-Example"/);
  assert.match(html, /id="install-go"/);
});

test('the chooser labels the installed archive and explains files the launcher cannot open', async () => {
  const { html, downloads } = await update([installed, { ...variant, name: 'manual.rar' }, { ...variant, id: '4', size_bytes: 5 * 1024 ** 3 }]);
  assert.deepEqual(downloads, []);
  assert.match(html, /mods.installedFile/);
  assert.match(html, /mods.manualFile/);
  assert.match(html, /mods.tooLarge/);
  assert.match(html, /mods.sizeUnknown/);
  assert.doesNotMatch(html, /data-file="(2|4)"/);
});

test('no newer file keeps the installed list open', async () => {
  for (const files of [[installed], [installed, older]]) {
    const { html, downloads } = await update(files);
    assert.deepEqual(downloads, []);
    assert.doesNotMatch(html, /data-file=|id="install-go"/);
  }
});

test('refresh and a partial retry keep edits and never submit a completed pick twice', async () => {
  const attempts = [];
  globalThis.command = async (name, args) => {
    if (name === 'mods_list') return { target: 'here', mods: [], clashes: [] };
    if (name === 'mods_pick_folder') return 'Pack';
    if (name === 'mods_inspect') return { session: 'one', candidates: ['A', 'B', 'C'].map(rel => ({ rel, name: rel })) };
    if (name === 'mods_install_replaces') return args.picks.map(() => null);
    if (name === 'mods_install') {
      attempts.push(args);
      return attempts.length === 1 ? { names: ['Blue'], finished: ['A'], failed: 'C' } : { names: ['C'] };
    }
    return {};
  };
  const button = () => ({ addEventListener(_, fn) { this.fire = fn; } });
  const fields = { '#mods-add-folder': button(), '#install-go': button(), '#mods-refresh': button(), '#install-win': button() };
  const names = [], picks = [];
  const el = {
    querySelector: q => fields[q] || null,
    querySelectorAll: q => q === '[data-name]' ? names : q === '[data-pick]' ? picks : [],
    set innerHTML(html) {
      names.length = picks.length = 0;
      for (const [, name, value] of html.matchAll(/data-name="(\d+)" value="([^"]*)"/g))
        names.push(fields['[data-name="' + name + '"]'] = { ...button(), dataset: { name }, value });
      for (const [, pick, attrs] of html.matchAll(/data-pick="(\d+)"([^>]*)>/g))
        picks.push(fields['[data-pick="' + pick + '"]'] = { ...button(), dataset: { pick }, checked: attrs.includes('checked'), closest: () => null });
      fields['#install-win'].checked = /id="install-win"[^>]*checked/.test(html);
    },
  };
  await render(el, { onSetup() {}, onStatus() {}, guard() {}, help() {} });
  await fields['#mods-add-folder'].fire();
  names[0].value = 'Blue';
  names[0].fire();
  picks[1].checked = false;
  picks[1].fire();
  fields['#install-win'].fire({ target: { checked: true, parentElement: { lastChild: {} } } });
  await fields['#mods-refresh'].fire();
  await fields['#install-go'].fire();
  await fields['#install-go'].fire();
  assert.deepEqual(attempts.map(a => a.picks.map(p => p.name)), [['Blue', 'C'], ['C']]);
  assert.ok(attempts.every(a => a.win));
});

test('a mod library that could not be loaded without a Windows error points to the log', () => {
  assert.deepEqual([0, 126, 5].map(loadReason), ['mods.errLog', 'mods.err126', 'mods.errOther']);
});

test('build results distinguish omissions, other enabled parts and notes on applied code', () => {
  const applied = { mod: 'Blue', status: 'applied', part: 'patches', notes: ['Tessera unavailable'] };
  const skipped = { mod: 'Red', status: 'wrong_version', part: 'sites', reason: 'Other update', files_on: true, notes: [] };
  assert.deepEqual(omitted({ mod_results: [applied, skipped] }), ['Red']);
  assert.match(resultText(applied), /applied.*Tessera unavailable/);
  assert.match(resultText(skipped), /wrong_version.*Other update.*stillOn/);
  assert.doesNotMatch(resultText({ ...skipped, files_on: false }), /stillOn/);
});

test('the build reason survives removing the last patch and ignores missing shaders', async () => {
  let build = { id: 'build', state: 'todo', detail: 'The last patch was removed.' };
  globalThis.command = async name => {
    if (name === 'setup_status') return { steps: [build, { id: 'shaders', state: 'todo' }] };
    if (name === 'mods_list') return { mods: [], clashes: [] };
    return {};
  };
  const el = { querySelector: () => null, querySelectorAll: () => [] };
  let finish;
  await render(el, { onSetup(fn) { finish = fn; }, onStatus() {}, guard() {}, help() {} });
  assert.match(el.innerHTML, /The last patch was removed/);
  build = { id: 'build', state: 'done' };
  await finish({ state: 'done' });
  assert.doesNotMatch(el.innerHTML, /mods-build/);
});

test('Play becomes available when Set up ends on the open page', async () => {
  let complete = false, finish, title;
  globalThis.command = async name => {
    if (name === 'setup_status') return { complete, steps: [], progress: { state: complete ? 'done' : 'running' } };
    if (name === 'get_config') return { dump_dir: '/dump' };
    if (name === 'get_overview') return { repo_ok: true, exe_exists: complete };
    if (name === 'validate_dump') return { chosen: {} };
    if (name === 'saves_info') return null;
    return {};
  };
  const el = { querySelector: () => null, querySelectorAll: () => [] };
  await play(el, { onSetup(fn) { finish = fn; }, title(s) { title = s; }, onStatus() {}, guard() {}, help() {} });
  assert.equal(title.ready, false);
  complete = true;
  await finish({ state: 'done' });
  assert.equal(title.ready, true);
  assert.doesNotMatch(el.innerHTML, /id="play"[^>]*disabled/);
});

test('only the active DLL gets a startup warning during load or init', async () => {
  for (const step of ['load', 'init']) {
    const mods = ['A', 'B'].map(folder => ({ folder, name: folder, exefs_on: true, dlls: 1, top_level: true }));
    const active = { mod: 'B', dll: 'b.dll', step };
    const dlls = [{ mod: 'A', dll: 'a.dll', state: 'loaded' }, { mod: 'B', dll: 'b.dll', state: step === 'load' ? 'loading' : 'loaded' }];
    globalThis.command = async name => name === 'mods_list'
      ? { mods, clashes: [], last_run: { active, dlls, phase: 'loaded', missing_sites: [] } } : {};
    const el = { querySelector: () => null, querySelectorAll: () => [] };
    await render(el, { onSetup() {}, onStatus() {}, guard() {}, help() {} });
    assert.equal(el.innerHTML.split('mods.runInterrupted').length, 2);
    assert.match(el.innerHTML, /mods.runLoaded/);
    assert.doesNotMatch(el.innerHTML, /mods.runNotReached/);
  }
});

test('recovery offers off before restore when a mod was re-enabled', () => {
  const snap = { paused: true, mods: [{ has_exefs: true, exefs_on: true }] };
  assert.match(groupButtons(snap), /mods.allOff.*mods.allOn/);
  snap.mods[0].exefs_on = false;
  assert.doesNotMatch(groupButtons(snap), /mods.allOff/);
  snap.paused = false;
  assert.equal(groupButtons(snap), '');
});

test('startup advice follows this run, including active Trinity, and ends at started', () => {
  const status = { state: 'running', mods_dir: 'mods', run: 'new', player_mods: false };
  const run = { run: 'new', phase: 'loaded', dlls: [] };
  assert.equal(showRecovery(status, run), false);
  run.active = { mod: 'TrinityCore', dll: 'Trinity.dll' };
  assert.equal(showRecovery(status, { ...run, run: 'old' }), false);
  assert.equal(showRecovery(status, run), true);
  delete run.active;
  run.dlls.push({ edits_remain: true });
  assert.equal(showRecovery(status, run), true);
  status.player_mods = true;
  run.phase = 'started';
  assert.equal(showRecovery(status, run), false);
});

test('crash advice and failed switches have distinct translations', () => {
  assert.equal(statusText({ message: 'The game stopped while starting Blue (b.dll). This mod may be the cause. Switch it off and try again.' }), 'play.modStopped');
  assert.equal(actionError('Could not change mod.ini for: B, C. Check these folders and try again.'), 'mods.switchFailed');
  assert.equal(actionError('Could not create C:/mods/.launcher-mods-off: denied'), 'mods.createFile');
  assert.equal(actionError('Could not remove C:/mods/.launcher-mods-off: denied'), 'mods.removeFile');
  assert.equal(actionError('Cannot clear C:/mods/A/mod.ini.tmp: denied'), 'mods.clearFile');
});

test('partial install keeps the folder and translates its reason', () => {
  globalThis.translateError = actionError;
  try {
    assert.equal(installFailure('Blue: Cannot read C:/mods/Blue/mod.ini: denied'), 'Blue: mods.readIni');
    assert.equal(actionError('Blue was already picked or installed. Check the remaining choices.'), 'mods.alreadyPicked');
    assert.equal(actionError('That folder is for a different game.'), 'mods.foreignGame');
    assert.equal(actionError('Cannot tell which version to repair.'), 'trinity.noVersion');
  } finally {
    delete globalThis.translateError;
  }
});

test('Browse stays offline until enabled and late responses cannot repaint the next page', async () => {
  const calls = [];
  let enable, browse, leave, resolvePage;
  const page = new Promise(resolve => { resolvePage = resolve; });
  globalThis.command = async (name, args) => {
    calls.push(name);
    if (name === 'get_config') return { mods_browse: false, game_dir: 'keep' };
    if (name === 'mods_list') return { mods: [], clashes: [] };
    if (name === 'save_config') assert.deepEqual(args.config, { mods_browse: true, game_dir: 'keep' });
    if (name === 'mods_browse') return page;
    return {};
  };
  const el = {
    querySelector: selector => selector === '#enable-browse' ? { addEventListener(_, fn) { enable = fn; } } : null,
    querySelectorAll: selector => selector === '[data-tab]' ? [{ dataset: { tab: '1' }, addEventListener(_, fn) { browse = fn; } }] : [],
  };
  await render(el, { guard(fn) { leave = fn; }, onStatus() {}, onSetup() {}, help() {} });
  browse();
  assert.match(el.innerHTML, /mods.optIn/);
  assert.ok(!calls.includes('mods_browse'));
  await enable();
  assert.ok(calls.indexOf('save_config') < calls.indexOf('mods_browse'));
  assert.equal(await leave(), true);
  el.innerHTML = 'Next screen';
  resolvePage({ items: [] });
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(el.innerHTML, 'Next screen');
});

test('Browse uses the current profile and releases a preview that finishes during cancellation', async () => {
  const item = { id: '8', source: 'gamebanana', name: 'Old title' };
  const profile = { ...item, name: 'Current title' };
  const released = [];
  let resolveDownload, downloadArgs;
  globalThis.command = async (name, args) => {
    if (name === 'get_config') return { mods_browse: true };
    if (name === 'mods_list') return { target: 'here', mods: [], clashes: [] };
    if (name === 'mods_browse') return { items: [item] };
    if (name === 'mods_browse_detail') return { item: profile, files: [variant], screenshots: [] };
    if (name === 'mods_download') {
      downloadArgs = args;
      return new Promise(resolve => { resolveDownload = resolve; });
    }
    if (name === 'mods_cancel_download') resolveDownload({ session: 'late', candidates: [] });
    if (name === 'mods_cancel_install') released.push(args.session);
    return {};
  };
  const button = dataset => ({ dataset, focus() {}, closest: () => null, addEventListener(_, fn) { this.click = fn; } });
  const browse = button({ tab: '1' }), result = button({ browse: '0' }), file = button({ file: variant.id });
  const cancel = button({});
  const el = {
    querySelector: q => q === '#cancel-download' ? cancel : null,
    querySelectorAll: q => ({ '[data-tab]': [browse], '[data-browse]': [result], '[data-file]': [file] })[q] || [],
  };
  await render(el, { guard() {}, onStatus() {}, onSetup() {}, help() {} });
  browse.click();
  await new Promise(resolve => setImmediate(resolve));
  await result.click();
  const pending = file.click();
  assert.match(el.innerHTML, /id="cancel-download"/);
  await cancel.click();
  await pending;
  assert.equal(downloadArgs.item.name, profile.name);
  assert.deepEqual(released, ['late']);
  assert.doesNotMatch(el.innerHTML, /id="install-go"/);
});

test('a staged mod is kept when Back is cancelled and released on confirmed discard', async () => {
  let leave, add, confirm = false;
  const cancelled = [];
  globalThis.command = async (name, args) => {
    if (name === 'mods_list') return { mods: [], clashes: [], target: 'mods' };
    if (name === 'mods_pick_archive') return 'mod.zip';
    if (name === 'mods_inspect') return { candidates: [{ name: 'Test' }], session: 'preview' };
    if (name === 'mods_cancel_install') cancelled.push(args.session);
    return {};
  };
  const el = {
    querySelector: selector => selector === '#mods-add-archive' ? { addEventListener(_, fn) { add = fn; } } : null,
    querySelectorAll: () => [],
  };
  await render(el, { guard(fn) { leave = fn; }, onStatus() {}, onSetup() {}, help() {}, confirm: async () => confirm });
  await add();
  assert.match(el.innerHTML, /id="install-go"/);
  assert.equal(await leave(), false);
  assert.deepEqual(cancelled, []);
  confirm = true;
  assert.equal(await leave(), true);
  assert.deepEqual(cancelled, ['preview']);
});
