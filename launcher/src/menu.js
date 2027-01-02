/*
 * Game-menu behaviour for the launcher: a cursor that follows the focus, the arrow keys and a controller to move it,
 * confirm and back, tabs on Q / E (L / R on a pad), the help box and the key help at the bottom right, a yes / no prompt.
 * The mouse and the Tab key keep working as in any page: this only adds to them.
 *
 * Markup it reads:
 *   .field            a settings row: up / down move between rows, left / right change a list or a switch in it
 *   .row              a line of buttons: left / right move along it
 *   .tab              a tab button; .tab.active is the open one (tabs are turned, never focused)
 *   [data-help]       text for the help box while the focus is inside
 */
import { esc } from './util.js';

const view = () => document.getElementById('view');
const nav = () => document.getElementById('nav');
const cursor = () => document.getElementById('cursor');
const helpBox = () => document.getElementById('help');
const keysBox = () => document.getElementById('keys');
const dialog = () => document.getElementById('dialog');

const FOCUSABLE = 'summary, button:not(:disabled):not([tabindex="-1"]), input:not(:disabled), select:not(:disabled), [tabindex="0"]';
const isTyping = (el) => el && el.tagName === 'INPUT' && (el.type === 'text' || el.type === 'search' || el.type === 'number');
const visible = (el) => el.offsetParent !== null || el.getClientRects().length > 0;
const onTitle = () => document.body.dataset.screen === 'title';

let opts = { back() {} };
let keytabs = [];
let defaultHelp = '';
let lastKey = { view: '', nav: '' };
let dialogDone = null;
let opener = null;

// ----- focus stops -----
const stops = (root) => (root ? [...root.querySelectorAll(FOCUSABLE)].filter(visible) : []);
const groupOf = (el) => el.closest('.field, .browse-bar') || el.tagName === 'SUMMARY' ? el : el.closest('.row') || el;
const scopeOf = (el) => (dialog().contains(el) ? dialog() : nav().contains(el) ? nav() : view().contains(el) ? view() : null);

/** A selector that finds the same control again after its page was drawn anew. */
function keyOf(el) {
  if (el.dataset.f) return `[data-f="${el.dataset.f}"]${el.dataset.part ? `[data-part="${el.dataset.part}"]` : ''}`;
  if (el.dataset.tab) return `[data-tab="${el.dataset.tab}"]`;
  const mod = el.closest('[data-mod]');
  if (mod && el.dataset.act) return `[data-mod="${CSS.escape(mod.dataset.mod)}"] [data-act="${el.dataset.act}"]`;
  if (el.id) return `#${CSS.escape(el.id)}`;
  for (const k of ['page', 'open', 'browse']) if (el.dataset[k]) return `[data-${k}="${el.dataset[k]}"]`;
  return '';
}

function focus(el) {
  if (!el || !visible(el) || el.disabled) return false;
  el.focus({ preventScroll: true });
  el.scrollIntoView({ block: 'nearest', inline: 'nearest' });
  return true;
}

/** Puts the focus where it was (or on the first stop) when a redraw dropped it. */
export function restoreFocus(prefer, directional = false) {
  const active = document.activeElement;
  // A redraw must preserve Tab focus in the footer. An arrow or D-pad press returns to the page.
  if (active && active !== document.body && document.contains(active) && (scopeOf(active) || (!directional && active.closest('#foot')))) return;
  if (!dialog().hidden) return void focus(stops(dialog())[0]);
  const order = prefer === 'nav' || (onTitle() && prefer !== 'view') ? ['nav', 'view'] : ['view', 'nav'];
  for (const name of order) {
    const root = name === 'nav' ? nav() : view();
    if (!visible(root)) continue;
    const again = lastKey[name] && root.querySelector(lastKey[name]);
    if (again && again.matches(FOCUSABLE) && visible(again)) return void focus(again);
    const first = name === 'nav' ? root.querySelector('.nav-item.active:not(:disabled)') || stops(root)[0] : stops(root)[0];
    if (first) return void focus(first);
  }
}

function moveVertical(dir) {
  const el = document.activeElement;
  const scope = scopeOf(el);
  if (!scope) return restoreFocus(undefined, true);
  if (el.classList.contains('mod-long')) {
    const remaining = dir < 0 ? el.scrollTop : el.scrollHeight - el.clientHeight - el.scrollTop;
    if (remaining > 1) {
      el.scrollTop += dir * Math.max(1, el.clientHeight - 24);
      return;
    }
  }
  if (el.classList.contains('settings-scroll')) {
    const first = stops(el)[0];
    if (first) return void focus(first);
    return void focus(view().querySelector('.category[aria-current=true]') || view().querySelector('#category-picker'));
  }
  const list = stops(scope);
  const g = groupOf(el);
  let i = list.indexOf(el);
  for (i += dir; i >= 0 && i < list.length; i += dir) {
    const other = groupOf(list[i]);
    if (other !== g) return void focus(list.find((x) => groupOf(x) === other));     // the first control of that row
  }
}

function moveHorizontal(dir) {
  const el = document.activeElement;
  const scope = scopeOf(el);
  if (!scope) return restoreFocus(undefined, true);
  if (el.getAttribute('role') === 'tab') return turnTab(dir);
  if (el.classList.contains('category') && dir > 0) {
    const current = view().querySelector('.category[aria-current=true]');
    if (current !== el) el.click();
    const panel = view().querySelector('.settings-scroll');
    return void focus(stops(panel)[0] || panel);
  }
  const inGroup = stops(el.closest('.field') || groupOf(el));
  const next = inGroup[inGroup.indexOf(el) + dir];
  if (next) return void focus(next);
  if (onTitle() && scope === nav() && dir > 0) return void (focus(view().querySelector(lastKey.view || 'none')) || focus(stops(view())[0]));
  if (onTitle() && scope === view() && dir < 0) return void (focus(nav().querySelector(lastKey.nav || 'none')) || focus(stops(nav())[0]));
}

/** Left / right on a value: the next or previous choice of a list (wrapping), the other state of a switch. */
function changeValue(el, dir) {
  if (el.tagName === 'SELECT') {
    const n = el.options.length;
    if (!n) return true;
    let index = el.selectedIndex;
    for (let i = 0; i < n; i++) {
      index = (index + dir + n) % n;
      if (!el.options[index].disabled) break;
    }
    if (el.options[index].disabled) return true;
    el.selectedIndex = index;
    el.dispatchEvent(new Event('change', { bubbles: true }));
    return true;
  }
  if (el.tagName === 'INPUT' && el.type === 'checkbox') {
    el.click();
    return true;
  }
  if (el.tagName === 'INPUT' && el.type === 'range') {
    const step = 5 * dir;
    el.value = String(Math.min(Number(el.max), Math.max(Number(el.min), Number(el.value) + step)));
    el.dispatchEvent(new Event('input', { bubbles: true }));
    return true;
  }
  return false;
}

function turnTab(dir) {
  const turn = view().querySelector(`.category-heading [data-turn="${dir}"]`);
  if (turn) return turn.click();
  const tabs = [...view().querySelectorAll('.tab')];
  if (!tabs.length) return;
  const i = tabs.findIndex((x) => x.classList.contains('active'));
  tabs[(i + dir + tabs.length) % tabs.length].click();
}

function confirm() {
  const el = document.activeElement;
  if (!el || el === document.body) return restoreFocus();
  if (!changeValue(el, 1)) el.click();
}

function back() {
  if (!dialog().hidden) return closeDialog(false);
  opts.back();
}

// ----- the cursor, the help box -----
function placeCursor() {
  const c = cursor();
  const el = document.activeElement;
  if (!el || el === document.body || !scopeOf(el) || !document.hasFocus()) {
    if (!c.hidden) c.hidden = true;
    return;
  }
  // a settings row is pointed at as a whole; anything else (a button in a line of buttons) by itself
  const row = el.closest('.field');
  const r = (row || el).getBoundingClientRect();
  // a row scrolled out of its list is not pointed at (the mouse wheel moves the list without moving the focus)
  for (let box = (row || el).parentElement; box && box !== document.body; box = box.parentElement) {
    const flow = getComputedStyle(box).overflowY;
    if (flow !== 'auto' && flow !== 'scroll' && flow !== 'hidden') continue;
    const b = box.getBoundingClientRect();
    const middle = r.top + Math.min(r.height, 44) / 2;
    if (middle < b.top || middle > b.bottom) {
      if (!c.hidden) c.hidden = true;
      return;
    }
  }
  const inNav = nav().contains(el);
  const x = Math.max(2, inNav ? r.left + 8 : r.left - 30);
  const y = Math.max(2, r.top - (inNav ? 16 : 20));
  const at = `translate(${Math.round(x)}px, ${Math.round(y)}px)`;
  if (c.style.transform !== at) c.style.transform = at;
  if (c.hidden) c.hidden = false;
}

/** The row under the cursor can move without any event (a page finishing its layout, a log growing): follow it every frame. */
function followCursor() {
  placeCursor();
  requestAnimationFrame(followCursor);
}

function showHelp() {
  const el = document.activeElement;
  if (el === document.getElementById('help-more') || !dialog().hidden) return;
  const from = el && el.closest ? el.closest('[data-help]') : null;
  const text = from?.dataset.help || defaultHelp;
  helpBox().textContent = text;
  const more = document.getElementById('help-more');
  more.hidden = !view().querySelector('.settings-page') || !text;
  if (!more.hidden) {
    const first = text.match(/^.*?[。！？]|^.*?[.!?](?=\s|$)/)?.[0] || text;
    helpBox().textContent = first;
    more.dataset.full = text;
  }
}

/** The text of the help box while nothing with its own help has the cursor. */
export function setHelp(text) {
  defaultHelp = text || '';
  showHelp();
}

// ----- key help -----
/**
 * The tabs at the bottom right. Each is { kbd, pad, label, run, disabled, note }: `kbd` is the key's name as `KeyboardEvent.key`
 * gives it for a letter, or "Esc" / "Enter"; `pad` the controller button (A, B, X, Y, +). A tab without `run` only explains.
 */
export function setKeys(list) {
  keytabs = list.filter(Boolean);
  keysBox().innerHTML = keytabs
    .map(
      (k, i) =>
        `<button class="keytab ${k.run ? '' : 'plain'}" ${k.run ? '' : 'tabindex="-1"'} data-keytab="${i}" ${k.disabled ? 'disabled' : ''}>` +
        (k.kbd ? `<span class="key kbd">${esc(k.kbd === 'Enter' ? '↵' : k.kbd.toUpperCase())}</span>` : '') +
        (k.pad ? `<span class="key pad">${esc(k.pad)}</span>` : '') +
        `<span>${esc(k.label)}</span>${k.note ? `<span class="note">${esc(k.note)}</span>` : ''}</button>`,
    )
    .join('');
}

function runKey(match) {
  const k = keytabs.find((x) => !x.disabled && x.run && match(x));
  if (k) k.run();
  return !!k;
}

// ----- the yes / no prompt -----
function closeDialog(answer) {
  const done = dialogDone;
  dialogDone = null;
  dialog().hidden = true;
  dialog().innerHTML = '';
  document.getElementById('app').inert = false;
  if (!opener?.isConnected || !focus(opener)) restoreFocus();
  opener = null;
  if (done) done(answer);
}

/** Asks a yes / no question in the game's manner. Resolves true for yes; back answers no. */
export function confirmBox(message, yes, no, discard) {
  if (dialogDone) closeDialog(false);
  const d = dialog();
  opener = document.activeElement;
  document.getElementById('app').inert = true;
  d.innerHTML = `<div class="box"><p id="dialog-text">${esc(message)}</p><div class="row wrap">
    ${yes ? `<button class="btn" id="dialog-yes">${esc(yes)}</button>` : ''}
    ${discard ? `<button class="btn" id="dialog-discard">${esc(discard)}</button>` : ''}
    <button class="btn" id="dialog-no">${esc(no)}</button></div></div>`;
  d.querySelector('#dialog-discard')?.addEventListener('click', () => closeDialog('discard'));
  d.hidden = false;
  d.querySelector('#dialog-yes')?.addEventListener('click', () => closeDialog(true));
  d.querySelector('#dialog-no').addEventListener('click', () => closeDialog(false));
  focus(d.querySelector('#dialog-no'));
  return new Promise((resolve) => {
    dialogDone = resolve;
  });
}

// ----- keyboard -----
function onKeyDown(e) {
  if (e.altKey || e.metaKey || e.isComposing || e.keyCode === 229) return;
  document.body.dataset.input = 'kbd';
  const el = document.activeElement;
  const typing = isTyping(el);
  const stop = () => {
    e.preventDefault();
    e.stopPropagation();
  };
  if (e.key === 'Tab' && !dialog().hidden) {
    stop();
    const list = stops(dialog());
    return focus(list[(list.indexOf(el) + (e.shiftKey ? -1 : 1) + list.length) % list.length]);
  }
  if (dialog().hidden && e.ctrlKey && e.key.toLowerCase() === 's' && runKey(k => k.kbd === 'S')) return stop();
  if (dialog().hidden && e.key === 'F1' && !document.getElementById('help-more').hidden) {
    stop();
    return document.getElementById('help-more').click();
  }
  switch (e.key) {
    case 'ArrowUp':
      stop();
      return moveVertical(-1);
    case 'ArrowDown':
      stop();
      return moveVertical(1);
    case 'ArrowLeft':
    case 'ArrowRight': {
      if (typing) return;
      stop();
      const dir = e.key === 'ArrowLeft' ? -1 : 1;
      if (!changeValue(el, dir)) moveHorizontal(dir);
      return;
    }
    case 'Enter':
      if (typing || !el || el.tagName === 'BUTTON' || el.tagName === 'SUMMARY') return;       // a text box and a button handle Enter themselves
      stop();
      return confirm();
    case 'Escape':
      stop();
      return back();
    case 'Backspace':
      if (typing) return;
      stop();
      return back();
    default:
  }
  if (typing || e.ctrlKey || e.key.length !== 1 || !dialog().hidden) return;
  const k = e.key.toLowerCase();
  if (k === 'q' || k === 'e') {
    stop();
    return turnTab(k === 'q' ? -1 : 1);
  }
  if (runKey((x) => x.kbd && x.kbd.toLowerCase() === k)) stop();
  else if (el && el.tagName === 'SELECT' && k !== ' ') e.preventDefault();      // no jumping to a choice by its first letter
}

// ----- controller -----
const PAD = { 0: 'A', 1: 'B', 2: 'X', 3: 'Y', 4: 'L', 5: 'R', 9: '+', 12: 'up', 13: 'down', 14: 'left', 15: 'right' };
const NINTENDO = { A: 'B', B: 'A', X: 'Y', Y: 'X' };
let nintendoButtons = false;

export function setNintendoButtons(enabled) {
  nintendoButtons = !!enabled;
}

const REPEAT_FIRST = 380;
const REPEAT_NEXT = 120;
const held = {};
let polling = false;

function padAction(name) {
  document.body.dataset.input = 'pad';
  const el = document.activeElement;
  if (name === 'up') return moveVertical(-1);
  if (name === 'down') return moveVertical(1);
  if (name === 'left' || name === 'right') {
    const dir = name === 'left' ? -1 : 1;
    if (el.type === 'number') {
      if (dir > 0) el.stepUp();
      else el.stepDown();
      el.dispatchEvent(new Event('input', { bubbles: true }));
    } else if (isTyping(el) || !changeValue(el, dir)) moveHorizontal(dir);
    return;
  }
  if (name === 'A') return confirm();
  if (name === 'B') return back();
  if (!dialog().hidden) return;
  if (name === '+' && !document.getElementById('help-more').hidden) return document.getElementById('help-more').click();
  if (name === 'L') return turnTab(-1);
  if (name === 'R') return turnTab(1);
  runKey((x) => x.pad === name);
}

function poll(now) {
  const pads = navigator.getGamepads ? [...navigator.getGamepads()].filter(Boolean) : [];
  if (!pads.length) {
    polling = false;
    return;
  }
  const down = {};
  for (const p of pads) {
    for (const [i, name] of Object.entries(PAD)) if (p.buttons[i] && p.buttons[i].pressed) down[name] = true;
    const [x, y] = p.axes;
    if (y < -0.6) down.up = true;
    if (y > 0.6) down.down = true;
    if (x < -0.6) down.left = true;
    if (x > 0.6) down.right = true;
  }
  if (document.hasFocus()) {
    for (const name of Object.values(PAD)) {
      const h = held[name];
      if (!down[name]) {
        delete held[name];
      } else if (!h) {
        held[name] = now + REPEAT_FIRST;
        // Track the physical button until release so saving a new layout cannot trigger a second action.
        padAction(nintendoButtons ? NINTENDO[name] ?? name : name);
      } else if (now >= h && ['up', 'down', 'left', 'right'].includes(name)) {
        held[name] = now + REPEAT_NEXT;
        padAction(name);
      }
    }
  }
  requestAnimationFrame(poll);
}

function startPolling() {
  if (polling) return;
  polling = true;
  requestAnimationFrame(poll);
}

/** Wires the behaviour up once. `back` is called for Esc, Backspace and B. */
export function initMenu(options) {
  opts = { ...opts, ...options };
  window.addEventListener('keydown', onKeyDown, true);
  window.addEventListener('gamepadconnected', startPolling);
  startPolling();
  document.addEventListener('focusin', (e) => {
    const scope = scopeOf(e.target);
    if (scope === view()) lastKey.view = keyOf(e.target);
    if (scope === nav()) lastKey.nav = keyOf(e.target);
    showHelp();        // first: a longer help text moves the rows
    placeCursor();
  });
  requestAnimationFrame(followCursor);
  document.addEventListener('scroll', placeCursor, true);
  window.addEventListener('resize', placeCursor);
  const moved = new ResizeObserver(placeCursor);
  moved.observe(view());
  moved.observe(helpBox());
  document.addEventListener('mousemove', () => {
    if (document.body.dataset.input === 'pad') document.body.dataset.input = 'kbd';
  });
  // the title list follows the mouse, as the game's does
  nav().addEventListener('mouseover', (e) => {
    const item = e.target.closest('.nav-item:not(:disabled)');
    if (item && document.activeElement !== item) item.focus({ preventScroll: true });
  });
  const more = document.getElementById('help-more');
  more.addEventListener('click', () => confirmBox(more.dataset.full, null, more.dataset.close));
  keysBox().addEventListener('click', (e) => {
    const b = e.target.closest('[data-keytab]');
    const k = b && keytabs[Number(b.dataset.keytab)];
    if (k && k.run && !k.disabled) k.run();
  });
  // a page that draws itself again drops the focus: put it back, and keep the cursor on its row
  const again = new MutationObserver(() => queueMicrotask(() => restoreFocus()));
  again.observe(view(), { childList: true, subtree: true });
  again.observe(nav(), { childList: true });
}

/** Forgets where the cursor was on the page (a new page starts at its first row). */
export function resetViewFocus() {
  lastKey.view = '';
}

/** Puts the cursor at the start of a screen: the open entry of the title list, or the first row of a panel. */
export function focusStart(name) {
  const root = name === 'nav' ? nav() : view();
  const selected = root.querySelector('.category[aria-current=true], .setup-page #to-play, .setup-page #setup-run:enabled, .setup-page #browse:enabled');
  const first = name === 'nav' ? root.querySelector('.nav-item.active:not(:disabled)') || stops(root)[0]
    : root.querySelector('.setup-page #to-play') || (selected && visible(selected) ? selected : stops(root)[0]);
  if (!focus(first)) restoreFocus(name);
  placeCursor();
}
