// SPDX-License-Identifier: GPL-3.0-or-later
// Run with node --test tests/settings.mjs in launcher/. Exercise the settings page without starting Tauri.
import assert from 'node:assert/strict';
import { registerHooks } from 'node:module';
import test from 'node:test';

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
hooks.deregister();

async function settings(game = {}, savedControls = {}, { confirm, error } = {}) {
  globalThis.window = {};
  let edits = [], keys, config;
  globalThis.command = async (name, args) => {
    if (name === 'get_config') return { game_dir: 'old', repo_dir: '' };
    if (name === 'save_config') config = args.config;
    if (name === 'read_settings' && error) throw error;
    if (name === 'read_settings') return { game, controls: savedControls, controls_exists: true };
    if (name === 'write_settings') edits = args.edits;
    if (name === 'upscaler_files') return null;
    return {};
  };
  const controls = {}, tabs = {};
  const el = {
    querySelector: () => null,
    querySelectorAll(selector) {
      if (selector === '[data-tab]') return [...this.innerHTML.matchAll(/data-tab="(\w+)"/g)].map(([, tab]) =>
        tabs[tab] = { dataset: { tab }, addEventListener(_, fn) { this.click = fn; } });
      if (selector !== '[data-f]') return [];
      return [...this.innerHTML.matchAll(/<(?:input type="(text|number)"|select) data-f="([^"]+)"([^>]*)>(?:((?:<opt(?:ion|group)[\s\S]*?))<\/select>)?/g)]
        .map(([, type, f, attrs, html]) => {
          const part = attrs.match(/data-part="(\w+)"/)?.[1];
          return controls[part === 'num' ? f + '_num' : f] = { dataset: { f, part }, type, html, disabled: attrs.includes('disabled'),
          addEventListener(_, fn) { this.change = async value => { this.value = value; await fn(); }; } };
        });
    },
  };
  await render(el, { tab: 'display', confirm, keys: k => keys = k, guard() {}, help() {}, go() {} });
  return { controls, el, tabs, config: () => config, save: async () => { await keys[1].run(); return Object.fromEntries(edits.map(e => [e.section + '.' + e.key, e.value])); } };
}

test('the game clock shows Auto by default and can return to Auto from either override', async () => {
  for (const [saved, expected] of [[undefined, 'auto'], ['auto', 'auto'], ['1', '1'], ['0', '0'], ['true', '1'], ['off', '0']]) {
    const { controls, tabs, save } = await settings({ 'fefw.fps60': '1', 'fefw.smooth_step': saved });
    tabs.performance.click();
    try {
      assert.ok(controls.smooth_step?.html.includes(`value="${expected}" selected`), String(saved));
      const next = expected === 'auto' ? '0' : 'auto';
      await controls.smooth_step.change(next);
      assert.deepEqual(await save(), { 'fefw.smooth_step': next });
    } finally {
      tabs.display.click();
    }
  }
});

test('a partial controls file keeps the game display defaults and the older frame cap', async () => {
  for (const [saved, cap] of [[{}, '60'], [{ 'display.fps_cap': '90' }, '90'], [{ 'display.fps_limit': '120' }, '120']]) {
    const { el, tabs } = await settings({}, saved);
    tabs.display.click();
    try {
      assert.doesNotMatch(el.innerHTML, /data-f="vsync"[^>]*checked/);
      tabs.performance.click();
      assert.match(el.innerHTML, /value="custom" selected/);
      assert.ok(el.innerHTML.match(/data-part="num"[^>]+/)[0].includes(`value="${cap}"`));
    } finally {
      tabs.display.click();
    }
  }
});

test('the file-only 240 fps override is visible until the player selects a normal rate', async () => {
  const { controls, tabs, save } = await settings({ 'fefw.fps240': '1' });
  tabs.performance.click();
  try {
    assert.match(controls.fps_target.html, /value="240" selected disabled/);
    await controls.fps_target.change('30');
    assert.deepEqual(await save(), { 'fefw.fps60': '0', 'fefw.fps120': '0', 'fefw.fps240': '0' });
  } finally {
    tabs.display.click();
  }
});

test('unlimited FPS saves zero and reloads as Unlimited', async () => {
  const page = await settings();
  page.tabs.performance.click();
  await page.controls.fps_limit.change('unlimited');
  assert.deepEqual(await page.save(), { 'display.fps_limit': '0' });
  const reopened = await settings({}, { 'display.fps_limit': '0' });
  reopened.tabs.performance.click();
  assert.match(reopened.controls.fps_limit.html, /value="unlimited" selected/);
  reopened.tabs.display.click();
});

test('one scale selector includes intermediate tiers and preserves custom values', async () => {
  const page = await settings({ 'fefw.render_ratio': '0.63' });
  page.tabs.graphics.click();
  assert.match(page.controls.render_ratio.html, /value="0.63" selected/);
  assert.match(page.controls.render_ratio.html, /value="0.59"/);
  assert.equal(page.controls.sr_tier, undefined);
  await page.controls.render_ratio.change('0.67');
  assert.deepEqual(await page.save(), { 'fefw.render_ratio': '0.67' });
  page.tabs.display.click();
});

test('typing a numeric zero also writes an unlimited frame cap', async () => {
  const page = await settings();
  page.tabs.performance.click();
  await page.controls.fps_limit_num.change('0');
  assert.deepEqual(await page.save(), { 'display.fps_limit': '0' });
});

test('mixing run folder and game edits requires a decision before writing anything', async () => {
  let proceed = false;
  const page = await settings({}, {}, { confirm: async () => proceed });
  await page.controls.window_mode.change('borderless');
  page.tabs.launcher.click();
  await page.controls.game_dir.change('new');
  assert.deepEqual(await page.save(), {});
  assert.equal(page.config(), undefined);
  proceed = true;
  assert.deepEqual(await page.save(), { 'display.window_mode': 'borderless' });
  assert.equal(page.config(), undefined);
});

test('a failed read still lets the player correct the launcher paths without editing default game values', async () => {
  const page = await settings({}, {}, { error: 'read failed' });
  assert.match(page.el.innerHTML, /read failed/);
  assert.deepEqual(Object.keys(page.tabs), ['launcher']);
  assert.ok(page.controls.repo_dir);
  assert.equal(page.controls.window_mode, undefined);
});

test('category names and the translation template cover launcher settings', async () => {
  const { readFileSync } = await import('node:fs');
  const { en } = await import('../src/locales/en.js');
  const { zh } = await import('../src/locales/zh.js');
  const template = JSON.parse(readFileSync(new URL('../locales/template.json', import.meta.url))).strings;
  for (const key of Object.keys(en.strings).filter(k => k.startsWith('settings.'))) assert.ok(key in template, key);
  const { tabs } = await settings();
  for (const id of Object.keys(tabs)) {
    for (const pack of [en, zh]) assert.ok(pack.strings['settings.category.' + id], id);
  }
});
