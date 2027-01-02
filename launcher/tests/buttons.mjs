import test from 'node:test';
import assert from 'node:assert/strict';
import * as menu from '../src/menu.js';

test('launcher face buttons follow the saved layout, including a change while holding Save', () => {
  const actions = [];
  const buttons = Array.from({ length: 16 }, () => ({ pressed: false }));
  Object.defineProperty(globalThis, 'navigator', { configurable: true, value: { getGamepads: () => [{ buttons, axes: [] }] } });
  const box = { hidden: true, addEventListener() {} };
  let keydown;
  globalThis.window = { addEventListener(name, fn) { if (name === 'keydown') keydown = fn; } };
  globalThis.document = {
    body: { dataset: {} }, hasFocus: () => true, getElementById: () => box, addEventListener() {},
    activeElement: { tagName: 'BUTTON', click: () => actions.push('confirm') },
  };
  globalThis.MutationObserver = globalThis.ResizeObserver = class { observe() {} };
  const frames = [];
  globalThis.requestAnimationFrame = (fn) => frames.push(fn);
  menu.initMenu({ back: () => actions.push('back') });
  menu.setKeys(['X', 'Y', '+'].map((pad) => ({ pad, label: pad, run: () => actions.push(pad) })));
  const poll = frames[0];
  function press(i) {
    buttons[i].pressed = true;
    poll(0);
    buttons[i].pressed = false;
    poll(10);
  }
  [0, 1, 2, 3, 9].forEach(press);
  assert.deepEqual(actions.splice(0), ['confirm', 'back', 'X', 'Y', '+']);
  buttons[2].pressed = true;
  poll(0);
  menu.setNintendoButtons(true);
  poll(500);
  buttons[2].pressed = false;
  poll(510);
  assert.deepEqual(actions.splice(0), ['X']);
  [1, 0, 3, 2, 9].forEach(press);
  assert.deepEqual(actions.splice(0), ['confirm', 'back', 'X', 'Y', '+']);
  menu.setNintendoButtons(false);
  press(0);
  assert.deepEqual(actions, ['confirm']);

  // Clicking Details, then closing it, leaves focus on its footer button.
  // Tab stays there across redraws. Both directional inputs return to the view.
  const footer = { tagName: 'BUTTON', closest: sel => sel === '#foot' };
  const row = { offsetParent: {}, focus() { document.activeElement = this; }, scrollIntoView() {} };
  const view = { contains: el => el === row, offsetParent: {}, querySelectorAll: () => [row] };
  box.contains = () => false;
  document.contains = () => true;
  document.getElementById = id => id === 'view' ? view : box;
  document.activeElement = footer;
  menu.restoreFocus();
  assert.equal(document.activeElement, footer);
  keydown({ key: 'ArrowUp', preventDefault() {}, stopPropagation() {} });
  assert.equal(document.activeElement, row);
  document.activeElement = footer;
  press(15);
  assert.equal(document.activeElement, row);
});
