// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal browser boundary for executing the shipped inline page in JavaScriptCore.
var elements = {}, buttons = [], timers = [], requests = [];
function element(id) {
  return { id: id, value: '', disabled: false, textContent: '', className: '',
    selectionStart: 0, selectionEnd: 0, handlers: {}, attrs: {},
    classList: { add: function () {}, remove: function () {}, toggle: function () {} },
    addEventListener: function (name, fn) { this.handlers[name] = fn; },
    getAttribute: function (name) { return this.attrs[name] || null; },
    setSelectionRange: function (a, b) { this.selectionStart = a; this.selectionEnd = b; },
    fire: function (name, event) { if (this.handlers[name]) this.handlers[name](event || {}); }
  };
}
['enter', 'tab', 'leftArrow', 'backspace'].forEach(function (key) {
  var b = element(key); b.attrs['data-key'] = key; buttons.push(b);
});
var document = {
  hidden: false, handlers: {},
  getElementById: function (id) { return elements[id] || (elements[id] = element(id)); },
  querySelectorAll: function () { return buttons; },
  addEventListener: function (name, fn) { this.handlers[name] = fn; }
};
function storage() { return { getItem: function () { return null; }, setItem: function () {} }; }
var sessionStorage = storage(), localStorage = storage();
function setTimeout(fn, delay) { timers.push({fn: fn, delay: delay}); return timers.length; }
function clearTimeout(id) { if (timers[id - 1]) timers[id - 1].fn = null; }
function setInterval() { return 0; }
function fetch(url, options) {
  return new Promise(function (resolve, reject) {
    requests.push({url: url, body: options ? JSON.parse(options.body) : null,
                   resolve: resolve, reject: reject, answered: false});
  });
}
function reply(path, json, code) {
  var req = requests.find(function (r) { return !r.answered && r.url.indexOf(path) === 0; });
  if (!req) throw new Error('no pending request: ' + path);
  req.answered = true;
  req.resolve({ok: !code || code === 200, status: code || 200,
               json: function () { return Promise.resolve(json); }});
}
function runTimer(delay) {
  var t = timers.find(function (t) { return t.fn && t.delay === delay; });
  if (!t) throw new Error('no timer: ' + delay);
  var f = t.fn; t.fn = null; f();
}
function input(text) {
  var p = elements.pad; p.value = text; p.selectionStart = p.selectionEnd = text.length;
  p.fire('input', {isComposing: false});
}
function wireEvents() {
  return requests.filter(function (r) { return r.body; }).map(function (r) { return r.body.events; });
}
