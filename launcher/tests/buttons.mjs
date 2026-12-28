import test from 'node:test';
import assert from 'node:assert/strict';
import * as menu from '../src/menu.js';

test('launcher face buttons follow the saved layout, including a change while holding Save', () => {
  const actions = [];
  const buttons = Array.from({ length: 10 }, () => ({ pressed: false }));
  Object.defineProperty(globalThis, 'navigator', { configurable: true, value: { getGamepads: () => [{ buttons, axes: [] }] } });
  const box = { hidden: true, addEventListener() {} };
  globalThis.window = box;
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
});
