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

async function settings(game = {}, savedControls = {}) {
  globalThis.window = {};
  let edits = [], keys;
  globalThis.command = async (name, args) => {
    if (name === 'read_settings') return { game, controls: savedControls, controls_exists: true };
    if (name === 'write_settings') edits = args.edits;
    if (name === 'upscaler_files') return null;
    return {};
  };
  const controls = {}, tabs = [];
  const el = {
    querySelector: () => null,
    querySelectorAll(selector) {
      if (selector === '[data-tab]') return [...this.innerHTML.matchAll(/data-tab="(\d+)"/g)].map(([, tab]) =>
        tabs[tab] = { dataset: { tab }, addEventListener(_, fn) { this.click = fn; } });
      if (selector !== '[data-f]') return [];
      return [...this.innerHTML.matchAll(/<select data-f="([^"]+)"([^>]*)>(.*?)<\/select>/gs)].map(([, f, attrs, html]) =>
        controls[f] = { dataset: { f }, html, disabled: attrs.includes('disabled'),
          addEventListener(_, fn) { this.change = async value => { this.value = value; await fn(); }; } });
    },
  };
  await render(el, { keys: k => keys = k, guard() {}, help() {}, go() {} });
  return { controls, el, tabs, save: async () => { await keys[1].run(); return Object.fromEntries(edits.map(e => [e.section + '.' + e.key, e.value])); } };
}

test('the game clock shows Auto by default and can return to Auto from either override', async () => {
  for (const [saved, expected] of [[undefined, 'auto'], ['auto', 'auto'], ['1', '1'], ['0', '0'], ['true', '1'], ['off', '0']]) {
    const { controls, tabs, save } = await settings({ 'fefw.fps60': '1', 'fefw.smooth_step': saved });
    tabs[2].click();
    try {
      assert.ok(controls.smooth_step?.html.includes(`value="${expected}" selected`), String(saved));
      const next = expected === 'auto' ? '0' : 'auto';
      await controls.smooth_step.change(next);
      assert.deepEqual(await save(), { 'fefw.smooth_step': next });
    } finally {
      tabs[0].click();
    }
  }
});

test('a partial controls file keeps the game display defaults and the older frame cap', async () => {
  for (const [saved, cap] of [[{}, '60'], [{ 'display.fps_cap': '90' }, '90'], [{ 'display.fps_limit': '120' }, '120']]) {
    const { el, tabs } = await settings({}, saved);
    tabs[3].click();
    try {
      assert.doesNotMatch(el.innerHTML, /data-f="vsync"[^>]*checked/);
      assert.doesNotMatch(el.innerHTML, /data-part="auto"[^>]*checked/);
      assert.ok(el.innerHTML.match(/data-part="num"[^>]+/)[0].includes(`value="${cap}"`));
    } finally {
      tabs[0].click();
    }
  }
});

test('the file-only 240 fps override is visible until the player selects a normal rate', async () => {
  const { controls, tabs, save } = await settings({ 'fefw.fps240': '1' });
  tabs[2].click();
  try {
    assert.match(controls.fps_target.html, /value="240" selected disabled/);
    await controls.fps_target.change('30');
    assert.deepEqual(await save(), { 'fefw.fps60': '0', 'fefw.fps120': '0', 'fefw.fps240': '0' });
  } finally {
    tabs[0].click();
  }
});
