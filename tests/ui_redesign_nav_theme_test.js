const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

function makeClassList(initial = []) {
  const set = new Set(initial);
  return {
    add: (...c) => c.forEach(x => set.add(x)),
    remove: (...c) => c.forEach(x => set.delete(x)),
    toggle: (c, force) => {
      if (force === undefined) { if (set.has(c)) set.delete(c); else set.add(c); }
      else if (force) set.add(c); else set.delete(c);
    },
    contains: c => set.has(c),
  };
}

function makeEl(tag, extra = {}) {
  const attrs = {};
  const el = {
    tagName: tag.toUpperCase(),
    className: '',
    classList: makeClassList(),
    dataset: extra.dataset || {},
    children: [],
    hidden: false,
    textContent: '',
    style: {},
    setAttribute(k, v) { attrs[k] = String(v); },
    getAttribute(k) { return attrs[k]; },
    removeAttribute(k) { delete attrs[k]; },
    addEventListener() {},
    appendChild(child) { this.children.push(child); return child; },
  };
  let htmlVal = '';
  Object.defineProperty(el, 'innerHTML', {
    get() { return htmlVal; },
    set(v) { htmlVal = String(v); if (!htmlVal) el.children = []; },
  });
  return el;
}

function contrastRatio(hex1, hex2) {
  const toLum = hex => {
    const rgb = [1, 3, 5].map(i => parseInt(hex.slice(i, i + 2), 16) / 255);
    const lin = rgb.map(v => (v <= 0.04045 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4)));
    return 0.2126 * lin[0] + 0.7152 * lin[1] + 0.0722 * lin[2];
  };
  const [a, b] = [toLum(hex1), toLum(hex2)].sort((x, y) => y - x);
  return (a + 0.05) / (b + 0.05);
}

function blendHex(fgHex, bgHex, alpha) {
  const f = [1, 3, 5].map(i => parseInt(fgHex.slice(i, i + 2), 16));
  const b = [1, 3, 5].map(i => parseInt(bgHex.slice(i, i + 2), 16));
  const m = f.map((v, idx) => Math.round(v * alpha + b[idx] * (1 - alpha)));
  return '#' + m.map(v => v.toString(16).padStart(2, '0')).join('');
}

// 1. 验证浅色与深色主题核心文字及合成背景/按钮对比度 >= 4.5:1
const cssText = fs.readFileSync(path.join(__dirname, '../code/web_src/app.css'), 'utf8');
const lightAccent = cssText.match(/:root\s*\{[\s\S]*?--accent:\s*(#[0-9A-Fa-f]{6})/)[1];
const darkBlock = cssText.match(/\[data-theme="dark"\]\s*\{[\s\S]*?\}/)[0];
const darkAccent = darkBlock.match(/--accent:\s*(#[0-9A-Fa-f]{6})/)[1];
const darkBtnBg = darkBlock.match(/--btn-primary-bg:\s*(#[0-9A-Fa-f]{6})/)[1];
const darkBtnHover = darkBlock.match(/--btn-primary-hover:\s*(#[0-9A-Fa-f]{6})/)[1];

assert.ok(contrastRatio(lightAccent, '#FFFFFF') >= 4.5, `浅色主色 ${lightAccent} 在白底对比度不足 4.5`);
assert.ok(contrastRatio(lightAccent, blendHex(lightAccent, '#F5F5F7', 0.10)) >= 4.5, '浅色侧栏选中项合成对比度不足 4.5');
assert.ok(contrastRatio('#FFFFFF', lightAccent) >= 4.5, '浅色主按钮白字对比度不足 4.5');
assert.ok(contrastRatio('#6E6E73', '#FFFFFF') >= 4.5, '浅色次要文字对比度不足 4.5');
assert.ok(contrastRatio('#15803D', '#FFFFFF') >= 4.5, '浅色绿色文字对比度不足 4.5');
assert.ok(contrastRatio('#C81E1E', '#FFFFFF') >= 4.5, '浅色红色文字对比度不足 4.5');
assert.ok(contrastRatio(darkAccent, '#161618') >= 4.5, '深色主色在深底对比度不足 4.5');
assert.ok(contrastRatio('#FFFFFF', darkBtnBg) >= 4.5, '深色主按钮白字对比度不足 4.5');
assert.ok(contrastRatio('#FFFFFF', darkBtnHover) >= 4.5, '深色主按钮悬浮白字对比度不足 4.5');
assert.ok(contrastRatio('#8E8E93', '#161618') >= 4.5, '深色次要文字对比度不足 4.5');

// 2. 验证 5 主导航 + 子 Tab 联动 + 桌面/手机主题切换同步
const store = {};
const docAttrs = { 'data-theme': 'light' };
const navPanels = ['overview', 'inbox', 'sim', 'push', 'settings'];
const sideLinks = navPanels.map(p => makeEl('a', { dataset: { panel: p } }));
const mobLinks = navPanels.map(p => makeEl('a', { dataset: { panel: p } }));
const elements = {
  panelHost: makeEl('div'),
  panelSubnav: makeEl('div'),
  themeLightBtn: makeEl('button'),
  themeDarkBtn: makeEl('button'),
  mobileThemeBtn: makeEl('button'),
};

const ctx = {
  console,
  location: { hash: '#overview', href: 'http://sms.local/' },
  localStorage: {
    getItem: k => (k in store ? store[k] : null),
    setItem: (k, v) => { store[k] = String(v); },
  },
  document: {
    documentElement: {
      getAttribute: k => docAttrs[k] || null,
      setAttribute: (k, v) => { docAttrs[k] = String(v); },
    },
    getElementById: id => elements[id] || null,
    querySelectorAll: sel => (sel.includes('.sidebar-nav a') ? sideLinks.concat(mobLinks) : []),
    querySelector: () => null,
    createElement: tag => makeEl(tag),
    addEventListener() {},
  },
  window: { addEventListener() {}, location: { hash: '#overview' } },
  setTimeout: () => 1,
  clearTimeout() {},
  setInterval: () => 1,
  clearInterval() {},
  fetch: () => Promise.resolve({ ok: true, text: () => Promise.resolve(''), json: () => Promise.resolve({}) }),
};
vm.createContext(ctx);
vm.runInContext(fs.readFileSync(path.join(__dirname, '../code/web_src/app.js'), 'utf8'), ctx);

// 主题切换（桌面 + 手机同步）
assert.strictEqual(elements.mobileThemeBtn.textContent, '切换深色');
ctx.toggleUiTheme();
assert.strictEqual(docAttrs['data-theme'], 'dark');
assert.strictEqual(store.sms_ui_theme, 'dark');
assert.strictEqual(elements.themeDarkBtn.classList.contains('active'), true);
assert.strictEqual(elements.mobileThemeBtn.textContent, '切换浅白');
ctx.setUiTheme('light');
assert.strictEqual(docAttrs['data-theme'], 'light');
assert.strictEqual(elements.themeLightBtn.classList.contains('active'), true);
assert.strictEqual(elements.mobileThemeBtn.textContent, '切换深色');

// 5 主导航 + 子 Tab 映射（push <-> keepalive, settings <-> log <-> atterm）
ctx.activateNav('keepalive');
assert.strictEqual(sideLinks[3].classList.contains('active'), true, 'keepalive 应高亮转发与保号主导航');
assert.strictEqual(mobLinks[3].classList.contains('active'), true, '手机端应同步高亮转发主导航');
assert.strictEqual(elements.panelSubnav.hidden, false);
assert.strictEqual(elements.panelSubnav.children.length, 2);
assert.ok(elements.panelSubnav.children[1].className.includes('active'));

ctx.activateNav('atterm');
assert.strictEqual(sideLinks[4].classList.contains('active'), true, 'atterm 应高亮系统主导航');
assert.strictEqual(mobLinks[4].classList.contains('active'), true, '手机端应同步高亮系统主导航');
assert.strictEqual(elements.panelSubnav.hidden, false);
assert.strictEqual(elements.panelSubnav.children.length, 3);
assert.ok(elements.panelSubnav.children[2].className.includes('active'));

ctx.activateNav('overview');
assert.strictEqual(elements.panelSubnav.hidden, true, 'overview 无子 Tab 时应隐藏子导航栏');

console.log('UI redesign theme, contrast, 5-nav and subnav regressions passed');
