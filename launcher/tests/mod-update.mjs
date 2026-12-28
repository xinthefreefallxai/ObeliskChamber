// SPDX-License-Identifier: GPL-3.0-or-later
// Run with node --test tests/mod-update.mjs in launcher/. No network or installed mods needed.
import assert from 'node:assert/strict';
import { registerHooks } from 'node:module';
import test from 'node:test';

const hooks = registerHooks({
  load(url, context, next) {
    if (url === new URL('../src/util.js', import.meta.url).href)
      return { format: 'module', shortCircuit: true, source:
        'export const api = (...args) => globalThis.command(...args), esc = String, icon = () => "", refreshIcons = () => {}, toast = () => {}, errText = String;' };
    if (url === new URL('../src/i18n.js', import.meta.url).href)
      return { format: 'module', shortCircuit: true, source: 'export const t = key => key;' };
    return next(url, context);
  },
});
const { render } = await import('../src/pages/mods.js');
hooks.deregister();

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

test('only a single replacement file goes directly to the install preview', async () => {
  const { html, downloads } = await update([variant]);
  assert.deepEqual(downloads, [variant.id]);
  assert.match(html, /value="01-Example"/);
  assert.match(html, /id="install-go"/);
});

test('no newer file keeps the installed list open', async () => {
  for (const files of [[], [installed], [installed, older]]) {
    const { html, downloads } = await update(files);
    assert.deepEqual(downloads, []);
    assert.doesNotMatch(html, /data-file=|id="install-go"/);
  }
});
