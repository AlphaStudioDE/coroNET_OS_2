// Exercises the actual inline web functions with controlled asynchronous replies.
import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import assert from 'node:assert/strict';
import { fileURLToPath } from 'node:url';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const html = fs.readFileSync(path.join(root, 'web/index.html'), 'utf8');
const scripts = [...html.matchAll(/<script\b[^>]*>([\s\S]*?)<\/script>/g)].map(match => match[1]);
scripts.forEach((source, index) => new vm.Script(source, { filename: `web-inline-${index}.js` }));
console.log(`Web syntax: ${scripts.length} inline script(s) compiled`);
const functionLine = name => {
  const line = html.split(/\r?\n/).find(value => value.startsWith(`function ${name}(`) || value.startsWith(`async function ${name}(`));
  assert.ok(line, `Missing ${name}`);
  if (line.endsWith('}')) return line;
  const body = html.slice(html.indexOf(line)).match(/^[\s\S]*?\r?\n\}/);
  assert.ok(body, `Missing end of ${name}`);
  return body[0];
};

const replies = [];
const colors = {};
const context = vm.createContext({
  ledCat: 0,
  ledCatalog: [],
  ledCatalogRequest: 0,
  settings: { accentHueDegrees: 0 },
  request: url => new Promise(resolve => replies.push({ url, resolve })),
  renderLed() {},
  toast(message) { throw new Error(message); },
  matchMedia: () => ({ matches: false }),
  document: { documentElement: { style: { setProperty(key, value) { colors[key] = value; } } } },
});
vm.runInContext(functionLine('loadLedCatalog'), context);
vm.runInContext(functionLine('applyTheme'), context);
const idleRequest = vm.runInContext('loadLedCatalog()', context);
context.ledCat = 1;
const printRequest = vm.runInContext('loadLedCatalog()', context);
replies[1].resolve({ animations: ['PRINT catalogue'] });
await printRequest;
replies[0].resolve({ animations: ['IDLE catalogue'] });
await idleRequest;
assert.equal(context.ledCat, 1);
assert.equal(context.ledCatalog[0], 'PRINT catalogue');
console.log('PASS: late IDLE catalogue cannot replace PRINT');
const oldRequest = vm.runInContext('loadLedCatalog()', context);
const newRequest = vm.runInContext('loadLedCatalog()', context);
replies[3].resolve({ animations: ['Newest PRINT'] });
await newRequest;
replies[2].resolve({ animations: ['Older PRINT'] });
await oldRequest;
assert.equal(context.ledCatalog[0], 'Newest PRINT');
console.log('PASS: newest catalogue wins within the same category');
vm.runInContext('applyTheme()', context);
assert.match(colors['--accent'], /^hsl\(0 /);
console.log('PASS: accent hue zero remains red');

const writes = [], previews = [], notices = [];
const editor = vm.createContext({
  settings: { settingsRevision: 1, hue: 0, ledAnimation: [0, 0] },
  settingWrites: [], settingsGeneration: 0, ledCat: 0, ledIntent: 0,
  ledCatalog: ['Idle', 'One', 'Two'], ledSelectionBusy: false, ledSelectionQueued: null, ledSelectionTimer: 0,
  request: (url, opts = {}) => new Promise((resolve, reject) => writes.push({ url, opts, resolve, reject })),
  renderSettings() {}, renderLed() {}, setConnection() {}, renderState() {}, schedulePoll() {},
  toast: msg => notices.push(msg), previewLedSelection: (...args) => previews.push(args),
  clearTimeout() {}, setTimeout() {},
});
for (const name of ['patch', 'drainSettings', 'refreshState', 'selectLedAnimation', 'flushLedSelection']) {
  vm.runInContext(functionLine(name), editor);
}
const tick = () => new Promise(resolve => setImmediate(resolve));
const oldPoll = editor.refreshState();
writes.shift().resolve({ settingsRevision: 2 });
await tick();
const oldRead = writes.shift();
const first = editor.patch({ hue: 10 });
const second = editor.patch({ hue: 20 });
assert.equal(writes.length, 1);
assert.equal(editor.settings.hue, 20);
writes.shift().reject(new Error('offline'));
assert.equal(await first, false);
assert.equal(editor.settings.hue, 20);
assert.equal(JSON.parse(writes[0].opts.body).hue, 20);
writes.shift().resolve({});
await tick();
writes.shift().resolve({ settingsRevision: 3, hue: 20, ledAnimation: [0, 0] });
assert.equal(await second, true);
oldRead.resolve({ settingsRevision: 2, hue: 5 });
await oldPoll;
assert.equal(editor.settings.hue, 20);
console.log('PASS: failed writes and delayed polling cannot undo later settings');

editor.selectLedAnimation(1);
const flush = editor.flushLedSelection();
editor.selectLedAnimation(2);
writes.shift().resolve({});
await tick();
writes.shift().resolve({ settingsRevision: 4, ledAnimation: [1, 0] });
await tick();
assert.deepEqual(JSON.parse(writes[0].opts.body).ledAnimation, [2, 0]);
writes.shift().resolve({});
await tick();
writes.shift().reject(new Error('read timed out'));
await flush;
assert.equal(editor.settings.ledAnimation[0], 2);
assert.equal(editor.settings.settingsRevision, 0);
assert.deepEqual(previews, [[false, 2, 0]]);
assert.equal(writes.length, 0);
console.log('PASS: rapid animation selection keeps the newest preview even if readback fails');
