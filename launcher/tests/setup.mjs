// SPDX-License-Identifier: GPL-3.0-or-later
import test from 'node:test';
import assert from 'node:assert/strict';
import { registerHooks } from 'node:module';

const hooks = registerHooks({
  load(url, context, next) {
    const mock = source => ({ format: 'module', shortCircuit: true, source });
    if (url.includes('/@tauri-apps/api/event.js')) return mock('export function listen() {}');
    if (url.endsWith('/src/experimental.js')) return mock('export const countOn = () => 0;');
    if (url.endsWith('/src/util.js')) return mock(
      'export const api = (...a) => globalThis.command(...a), esc = String, icon = () => "", refreshIcons = () => {}, toast = () => {}, errText = String;');
    if (url.endsWith('/src/i18n.js')) return mock(
      'export const t = (key, args) => args?.version ? key + " " + args.version : key;');
    return next(url, context);
  },
});
const { render } = await import('../src/pages/setup.js');
const { gameFilesLabel } = await import('../src/pages/play.js');
hooks.deregister();

test('Play uses the detected build for direct folders, nested updates and patches', () => {
  assert.equal(gameFilesLabel({ kind: 'folder', game_version: '131072' }), 'common.update 131072');
  assert.equal(gameFilesLabel({ kind: 'patch', game_version: '1.2.0' }), 'common.update 1.2.0');
  assert.equal(gameFilesLabel({ kind: 'update', version: 'custom', game_version: '1.2.0' }), 'common.update 1.2.0');
  assert.equal(gameFilesLabel({ kind: 'base' }), 'common.baseGame');
  assert.equal(gameFilesLabel({ kind: 'folder' }), 'common.folder');
  assert.equal(gameFilesLabel({ kind: 'patch' }), 'setup.patchDump');
});

async function replaceNup(fail) {
  let checks = 0, focus, browse;
  globalThis.command = async name => {
    if (name === 'get_config') return { dump_dir: 'nup_dump' };
    if (name === 'get_overview') return { repo_ok: true };
    if (name === 'validate_dump') return { chosen: {}, errors: [], candidates: [] };
    if (name === 'setup_status') return { package: true, complete: ++checks === 1, progress: { state: 'idle' }, steps: [], log: [] };
    if (name === 'pick_nup') return 'new.nup';
    if (name === 'import_nup') {
      if (fail) throw new Error('Missing base files');
      return { path: 'nup_dump' };
    }
    throw new Error(name);
  };
  const el = {
    querySelectorAll: selector => selector === 'details[open]' ? [{ id: 'source-files' }] : [],
    querySelector: selector => ({
      addEventListener(event, fn) { if (selector === '#browse-nup') browse = fn; },
      focus() { focus = selector; }, setAttribute() {},
    }),
  };
  await render(el, { guard() {}, onSetup() {}, onLog() {}, confirm: async () => true });
  assert.match(el.innerHTML, /id="to-play"/);
  await browse();
  return { html: el.innerHTML, checks, focus };
}

test('a failed replacement shows the import error and base recovery controls', async () => {
  const { html, focus } = await replaceNup(true);
  assert.match(html, /id="source-files" open/);
  assert.match(html, /Missing base files/);
  assert.match(html, /id="browse-base"/);
  assert.doesNotMatch(html, /id="to-play"/);
  assert.equal(focus, '#import-error');
});

test('replacing nup_dump at the same path rechecks the build before offering Play', async () => {
  const { html, checks, focus } = await replaceNup(false);
  assert.equal(checks, 2);
  assert.doesNotMatch(html, /id="to-play"/);
  assert.match(focus, /#setup-run/);
});
