// awa_tts: Japanese speech synthesis with awa-tts (https://github.com/sizumita/awa-tts, Apache-2.0)
// inside PebbleKit JS (ADR-044). ES5 only.
//
//   awaTts.prepare(function (err) { ... });   // load awa-tts (from localStorage, else download)
//   awaTts.ready();                           // true once loaded
//   awaTts.synth(piece, format);              // Uint8Array of PCM in SpeakerPcmFormat `format`
//   awaTts.setSpeed(1.25);                    // speaking rate (1 = awa's own)
//
// awa-tts is not bundled with this app. On first use its prebuilt WebAssembly modules and models
// (about 80 KB) are downloaded from the upstream repository at a pinned commit, checked against the
// SHA-256 below, and kept in localStorage. The first download needs the phone online.
//
// Everything compiles synchronously (new WebAssembly.Module / Instance): on iOS, Pebble Core's PKJS
// runs without JIT and never delivers the completion of an asynchronous compile, and in the
// background it runs only briefly. Measured on an iPhone: 4.3 s of audio in 0.5 s.

var speechText = require('./speech_text');

var REV = '16c41d581b0d472820c333c75b09c6c023b137b8';
var BASE_URL = 'https://raw.githubusercontent.com/sizumita/awa-tts/' + REV + '/web/';
var FILES = {
  tts: { path: 'awa_tts.wasm', size: 55549,
    sha256: 'e45a7921eb167560dcb1018f46d8f3048d456adb02bd5e12e7f869547cd77d6b' },
  g2p: { path: 'awa_g2p.wasm', size: 16876,
    sha256: 'ab6b066e8776c29f338b8fdd7a9cc5701b22b8af031916e2bf31ee3631baf5e9' },
  voice: { path: 'models/awa-voice-2kb.k2fn', size: 2016,
    sha256: '36847784fa9183f8fb38e3cf5fda0302f842e12db89fa5a9e01a3e89a3bb0bc0' },
  g2pModel: { path: 'models/awa-g2p-5kb.ag2u', size: 5619,
    sha256: '778e5eb62cddd4be855b6207b2378e34803b0d54130a5158fb36afdfa4a5a92d' }
};
var DOWNLOAD_TRIES = 3;
var DOWNLOAD_TIMEOUT_MS = 60000;
var CACHE_PREFIX = 'awa_file_';
var CACHE_VERSION = REV.substring(0, 7);
var OLD_CACHE_KEYS = ['chibi_model_tts', 'chibi_model_yomi', 'chibi_model_words', 'chibi_model_version'];

var SAMPLE_RATE = 24000;
var PITCH_SEMITONES = -6;   // 声の高さ（半音）。もとの声は約430Hzで高いので、約300Hzに下げる
var speed = 1.25;           // 話す速さ（1 = もとの速さ）。ウォッチの設定から setSpeed() で変わる

// K2FN の声モデルは 5〜6 バイト目に長さの基準（log1p(フレーム数) に足す値）、
// 9〜10 バイト目に基準の高さ log(F0/200) を持つ（どちらも f16、リトルエンディアン）。
// ここを変えると速さと高さだけが変わる（声の質と合成の重さは変わらない）。
function f16ToF32(h) {
  var s = (h & 0x8000) ? -1 : 1, e = (h >> 10) & 31, f = h & 1023;
  return e ? s * Math.pow(2, e - 15) * (1 + f / 1024) : s * Math.pow(2, -14) * (f / 1024);
}
function f32ToF16(v) {
  var x = new Uint32Array(new Float32Array([v]).buffer)[0];
  var s = (x >>> 16) & 0x8000, e = ((x >>> 23) & 255) - 127 + 15, m = (x >>> 13) & 1023;
  return e <= 0 ? s : (s | (e << 10) | m);
}
function addF16(model, at, delta) {
  var h = f32ToF16(f16ToF32(model[at] | (model[at + 1] << 8)) + delta);
  model[at] = h & 255; model[at + 1] = h >> 8;
}
function tuneVoice(model, semitones, speed) {
  if (model.length < 11 || String.fromCharCode(model[0], model[1], model[2], model[3]) !== 'K2FN') return model;
  if (speed && speed !== 1) addF16(model, 5, -Math.log(speed));   // 1.25 で 6.2 秒の文が 4.8 秒に
  if (semitones) addF16(model, 9, semitones * Math.LN2 / 12);
  return model;
}
var state = 'idle';   // idle | loading | ready | failed
var waiters = [];
var tts = null;       // exports of awa_tts.wasm
var g2p = null;       // exports of awa_g2p.wasm
var voiceRaw = null;  // the voice model as downloaded (tuneVoice works on a copy)

function now() { return new Date().getTime(); }
function log(msg) { console.log('[awa] ' + msg); }

// ---- SHA-256 (to check the downloaded files) ----
var K256 = [
  0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
  0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
  0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
  0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
  0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
  0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
  0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
  0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
];

function sha256Hex(bytes) {
  var n = bytes.length;
  var blocks = Math.ceil((n + 9) / 64);
  var m = new Uint8Array(blocks * 64);
  m.set(bytes);
  m[n] = 0x80;
  var bits = n * 8;
  for (var b = 0; b < 4; b++) m[m.length - 1 - b] = (bits >>> (8 * b)) & 255;
  m[m.length - 5] = Math.floor(n / 0x20000000) & 255;
  var h = [0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19];
  var w = new Array(64);
  for (var off = 0; off < m.length; off += 64) {
    var t;
    for (t = 0; t < 16; t++) {
      var p = off + t * 4;
      w[t] = ((m[p] << 24) | (m[p + 1] << 16) | (m[p + 2] << 8) | m[p + 3]) | 0;
    }
    for (t = 16; t < 64; t++) {
      var x = w[t - 15], y = w[t - 2];
      var s0 = ((x >>> 7) | (x << 25)) ^ ((x >>> 18) | (x << 14)) ^ (x >>> 3);
      var s1 = ((y >>> 17) | (y << 15)) ^ ((y >>> 19) | (y << 13)) ^ (y >>> 10);
      w[t] = (w[t - 16] + s0 + w[t - 7] + s1) | 0;
    }
    var a = h[0], c1 = h[1], c2 = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (t = 0; t < 64; t++) {
      var S1 = ((e >>> 6) | (e << 26)) ^ ((e >>> 11) | (e << 21)) ^ ((e >>> 25) | (e << 7));
      var ch = (e & f) ^ (~e & g);
      var t1 = (hh + S1 + ch + K256[t] + w[t]) | 0;
      var S0 = ((a >>> 2) | (a << 30)) ^ ((a >>> 13) | (a << 19)) ^ ((a >>> 22) | (a << 10));
      var maj = (a & c1) ^ (a & c2) ^ (c1 & c2);
      var t2 = (S0 + maj) | 0;
      hh = g; g = f; f = e; e = (d + t1) | 0; d = c2; c2 = c1; c1 = a; a = (t1 + t2) | 0;
    }
    h[0] = (h[0] + a) | 0; h[1] = (h[1] + c1) | 0; h[2] = (h[2] + c2) | 0; h[3] = (h[3] + d) | 0;
    h[4] = (h[4] + e) | 0; h[5] = (h[5] + f) | 0; h[6] = (h[6] + g) | 0; h[7] = (h[7] + hh) | 0;
  }
  var hex = '';
  for (var k = 0; k < 8; k++) hex += ('00000000' + (h[k] >>> 0).toString(16)).slice(-8);
  return hex;
}

// ---- base64 for the localStorage cache ----
var B64 = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
var B64V = (function () { var a = new Uint8Array(128); for (var i = 0; i < 64; i++) a[B64.charCodeAt(i)] = i; return a; })();

function toB64(bytes) {
  var parts = [];
  for (var start = 0; start < bytes.length; start += 3 * 4096) {
    var end = Math.min(start + 3 * 4096, bytes.length);
    var s = '';
    for (var i = start; i < end; i += 3) {
      var b0 = bytes[i], b1 = i + 1 < end ? bytes[i + 1] : 0, b2 = i + 2 < end ? bytes[i + 2] : 0;
      s += B64.charAt(b0 >> 2) + B64.charAt(((b0 & 3) << 4) | (b1 >> 4)) +
        (i + 1 < end ? B64.charAt(((b1 & 15) << 2) | (b2 >> 6)) : '=') +
        (i + 2 < end ? B64.charAt(b2 & 63) : '=');
    }
    parts.push(s);
  }
  return parts.join('');
}

function unb64(s) {
  var n = s.length;
  while (n > 0 && s.charAt(n - 1) === '=') n--;
  var out = new Uint8Array(Math.floor(n * 3 / 4));
  var o = 0;
  for (var i = 0; i < n; i += 4) {
    var a = B64V[s.charCodeAt(i)], b = B64V[s.charCodeAt(i + 1)];
    var c = i + 2 < n ? B64V[s.charCodeAt(i + 2)] : 0, d = i + 3 < n ? B64V[s.charCodeAt(i + 3)] : 0;
    var v = (a << 18) | (b << 12) | (c << 6) | d;
    if (o < out.length) out[o++] = (v >> 16) & 255;
    if (o < out.length) out[o++] = (v >> 8) & 255;
    if (o < out.length) out[o++] = v & 255;
  }
  return out;
}

// ---- localStorage cache ----
function cacheClear() {
  for (var name in FILES) {
    try { localStorage.removeItem(CACHE_PREFIX + name); } catch (e) {}
  }
  try { localStorage.removeItem(CACHE_PREFIX + 'version'); } catch (e2) {}
}

function cacheLoad() {
  try {
    if (localStorage.getItem(CACHE_PREFIX + 'version') !== CACHE_VERSION) return null;
    var got = {};
    for (var name in FILES) {
      var v = localStorage.getItem(CACHE_PREFIX + name);
      if (!v) return null;
      got[name] = unb64(v);
      if (got[name].length !== FILES[name].size) return null;
    }
    return got;
  } catch (e) {
    return null;
  }
}

function cacheSave(got) {
  try {
    cacheClear();
    for (var name in FILES) localStorage.setItem(CACHE_PREFIX + name, toB64(got[name]));
    localStorage.setItem(CACHE_PREFIX + 'version', CACHE_VERSION);
    return true;
  } catch (e) {
    log('cache save failed: ' + e);
    cacheClear();
    return false;
  }
}

// chibi-tts の版が残した約 13 MB のモデルを消す（ADR-044）
function dropOldCache() {
  for (var i = 0; i < OLD_CACHE_KEYS.length; i++) {
    try { localStorage.removeItem(OLD_CACHE_KEYS[i]); } catch (e) {}
  }
}

// ---- download ----
function get(url, cb) {
  var xhr = new XMLHttpRequest();
  var done = false;
  function end(err, value) { if (!done) { done = true; cb(err, value); } }
  xhr.open('GET', url, true);
  xhr.responseType = 'arraybuffer';
  xhr.timeout = DOWNLOAD_TIMEOUT_MS;
  xhr.onload = function () {
    if (xhr.status !== 200) { end('http ' + xhr.status); return; }
    end(null, new Uint8Array(xhr.response));
  };
  xhr.onerror = function () { end('network'); };
  xhr.ontimeout = function () { end('timeout'); };
  xhr.send();
}

function download(cb) {
  var got = {};
  var left = 0;
  var failed = false;
  function one(name, tries) {
    get(BASE_URL + FILES[name].path, function (err, bytes) {
      if (failed) return;
      if (!err && bytes.length !== FILES[name].size) err = 'size ' + bytes.length;
      if (!err && sha256Hex(bytes) !== FILES[name].sha256) err = 'hash';
      if (err && tries > 1) { log('retry ' + name + ' after ' + err); one(name, tries - 1); return; }
      if (err) { failed = true; cb('download ' + name + ': ' + err); return; }
      got[name] = bytes;
      if (--left === 0) cb(null, got);
    });
  }
  for (var name in FILES) left++;
  for (var n in FILES) one(n, DOWNLOAD_TRIES);
}

function utf8(text) {
  var bytes = [];
  for (var i = 0; i < text.length; i++) {
    var c = text.charCodeAt(i);
    if (c >= 0xd800 && c < 0xdc00 && i + 1 < text.length) {
      c = 0x10000 + ((c - 0xd800) << 10) + (text.charCodeAt(++i) - 0xdc00);
    }
    if (c < 0x80) bytes.push(c);
    else if (c < 0x800) bytes.push(0xc0 | (c >> 6), 0x80 | (c & 63));
    else if (c < 0x10000) bytes.push(0xe0 | (c >> 12), 0x80 | ((c >> 6) & 63), 0x80 | (c & 63));
    else bytes.push(0xf0 | (c >> 18), 0x80 | ((c >> 12) & 63), 0x80 | ((c >> 6) & 63), 0x80 | (c & 63));
  }
  return bytes;
}

function fromUtf8(b) {
  var s = '';
  for (var i = 0; i < b.length;) {
    var c = b[i++];
    if (c >= 0xf0) c = ((c & 7) << 18) | ((b[i++] & 63) << 12) | ((b[i++] & 63) << 6) | (b[i++] & 63);
    else if (c >= 0xe0) c = ((c & 15) << 12) | ((b[i++] & 63) << 6) | (b[i++] & 63);
    else if (c >= 0xc0) c = ((c & 31) << 6) | (b[i++] & 63);
    if (c >= 0x10000) { c -= 0x10000; s += String.fromCharCode(0xd800 + (c >> 10), 0xdc00 + (c & 1023)); }
    else s += String.fromCharCode(c);
  }
  return s;
}

var ENV = { env: { js_sin: Math.sin, js_cos: Math.cos, js_exp: Math.exp, js_log: Math.log,
  js_log10: Math.log10 || function (x) { return Math.log(x) / Math.LN10; }, js_pow: Math.pow,
  js_floor: Math.floor, js_round: Math.round } };

function instance(bytes) {
  return new WebAssembly.Instance(new WebAssembly.Module(bytes), ENV).exports;
}

function loadModel(ex, bytes, fn) {
  ex.wasm_reset_all();
  var p = ex.wasm_alloc(bytes.length);
  new Uint8Array(ex.memory.buffer, p, bytes.length).set(bytes);
  if (!ex[fn](p, bytes.length)) throw new Error(fn + ' failed');
}

function cstr(ex, text) {
  ex.wasm_reset();
  var u8 = utf8(text);
  var p = ex.wasm_alloc(u8.length + 1);
  var mem = new Uint8Array(ex.memory.buffer);
  for (var i = 0; i < u8.length; i++) mem[p + i] = u8[i];
  mem[p + u8.length] = 0;
  return p;
}

function voiceModel() {
  return tuneVoice(new Uint8Array(voiceRaw), PITCH_SEMITONES, speed);
}

// ---- loading ----
function finish(err) {
  state = err ? 'failed' : 'ready';
  var list = waiters;
  waiters = [];
  for (var i = 0; i < list.length; i++) list[i](err);
}

function load(got) {
  var t0 = now();
  var stage = 'tts';
  try {
    voiceRaw = got.voice;
    tts = instance(got.tts);
    loadModel(tts, voiceModel(), 'tts_load');
    stage = 'g2p';
    g2p = instance(got.g2p);
    loadModel(g2p, got.g2pModel, 'g2p_load');
    log('loaded awa-tts ' + CACHE_VERSION + ' in ' + (now() - t0) + 'ms');
    finish(null);
  } catch (e) {
    tts = g2p = null;
    finish('load: ' + stage + ': ' + String(e && e.message || e).substring(0, 60));
  }
}

function prepare(cb) {
  if (state === 'ready') { if (cb) cb(null); return; }
  if (cb) waiters.push(cb);
  if (state === 'loading') return;
  state = 'loading';
  dropOldCache();
  var t0 = now();
  var cached = cacheLoad();
  if (cached) {
    log('files from cache in ' + (now() - t0) + 'ms');
    load(cached);
    return;
  }
  download(function (err, got) {
    if (err) { log(err); finish(err); return; }
    log('files downloaded in ' + (now() - t0) + 'ms');
    log(cacheSave(got) ? 'files saved' : 'files not saved');
    load(got);
  });
}

// 数字と、よく使う助数詞を かな にする。awa の読みモデルは数字を落とす（3分 → サンワ）ので、
// LLM の読みがないとき（古い回答など）に G2P の前でだけ使う。
var DIGIT = ['', 'いち', 'に', 'さん', 'よん', 'ご', 'ろく', 'なな', 'はち', 'きゅう'];
function under10000(n) {
  var s = '', th = Math.floor(n / 1000), h = Math.floor(n / 100) % 10, t = Math.floor(n / 10) % 10, o = n % 10;
  if (th) s += th === 1 ? 'せん' : th === 3 ? 'さんぜん' : th === 8 ? 'はっせん' : DIGIT[th] + 'せん';
  if (h) s += h === 1 ? 'ひゃく' : h === 3 ? 'さんびゃく' : h === 6 ? 'ろっぴゃく' : h === 8 ? 'はっぴゃく' : DIGIT[h] + 'ひゃく';
  if (t) s += (t === 1 ? '' : DIGIT[t]) + 'じゅう';
  if (o) s += DIGIT[o];
  return s;
}
function numKana(n) {
  if (n === 0) return 'ぜろ';
  if (n >= 100000000) return String(n);
  var man = Math.floor(n / 10000), rest = n % 10000;
  return (man ? under10000(man) + 'まん' : '') + under10000(rest);
}
// 1・6・8・10 で終わる数は 分・回 などの前で つまる（いっぷん、ろっかい、はっぷん、じゅっぷん）
function geminate(k) { return k.replace(/(いち|ろく|はち|じゅう)$/, function (m) { return m === 'じゅう' ? 'じゅっ' : m.charAt(0) + 'っ'; }); }
function counter(n, unit) {
  var k = numKana(n), last = n % 10;
  if (unit === '分') {
    if (last === 1 || last === 6 || last === 8 || last === 0) return geminate(k) + 'ぷん';
    return k + (last === 3 || last === 4 ? 'ぷん' : 'ふん');
  }
  if (unit === '回' || unit === '個' || unit === '階') {
    var tail = unit === '回' ? 'かい' : unit === '個' ? 'こ' : (last === 3 ? 'がい' : 'かい');
    return (last === 1 || last === 6 || last === 8 || last === 0 ? geminate(k) : k) + tail;
  }
  if (unit === '人') return n === 1 ? 'ひとり' : n === 2 ? 'ふたり' : k + 'にん';
  if (unit === '時') return (n === 4 ? 'よ' : n === 7 ? 'しち' : n === 9 ? 'く' : k) + 'じ';
  var simple = { '秒': 'びょう', '時間': 'じかん', '度': 'ど', '円': 'えん', 'キロ': 'きろ', 'ミリ': 'みり', 'メートル': 'めーとる', 'パーセント': 'ぱーせんと' };
  return k + (simple[unit] || '');
}
// 小数のあとの単位の読み（音が変わらない形）
var UNIT_KANA = { '時間': 'じかん', '分': 'ふん', '秒': 'びょう', '時': 'じ', '度': 'ど', '回': 'かい', '個': 'こ', '階': 'かい',
  '人': 'にん', '円': 'えん', 'キロ': 'きろ', 'ミリ': 'みり', 'メートル': 'めーとる', 'パーセント': 'ぱーせんと' };
function numbersToKana(text) {
  return String(text)
    .replace(/[\uff10-\uff19]/g, function (c) { return String.fromCharCode(c.charCodeAt(0) - 0xfee0); })
    .replace(/(^|[^\d])[-\u2212\uff0d](?=\d)/g, '$1まいなす')   // 数字の前の - だけ（3-5 の - は残す）
    // 小数は単位ごと読む（3.9度 → さんてんきゅうど）。分・回 などの つまる音は小数では使わない
    .replace(/(\d+)\.(\d+)(時間|分|秒|時|度|回|個|階|人|円|キロ|ミリ|メートル|パーセント)?/g, function (m, a, b, unit) {
      return numKana(parseInt(a, 10)) + 'てん' + b.split('').map(function (d) { return d === '0' ? 'ぜろ' : DIGIT[+d]; }).join('') +
        (unit ? UNIT_KANA[unit] : '');
    })
    .replace(/(\d+)(時間|分|秒|時|度|回|個|階|人|円|キロ|ミリ|メートル|パーセント)?/g, function (m, d, unit) {
      var n = parseInt(d, 10);
      return unit ? counter(n, unit) : numKana(n);
    });
}

function reading(text) {
  text = numbersToKana(text);
  var n = g2p.g2p_convert(cstr(g2p, text));
  if (n <= 0) return text;
  return fromUtf8(new Uint8Array(g2p.memory.buffer, g2p.g2p_out_ptr(), n));
}

function synth(piece, fmt) {
  if (state !== 'ready') return null;
  var t0 = now();
  // かなの読み（LLMの「よみ:」行）は G2P に通さず、句の空白・アクセントの ' ・文末の記号を残して合成する。
  // 漢字・数字・英字が混じるとき（読みがないとき）だけ G2P で読みにする。
  var kana = /[\u3400-\u9fff\uf900-\ufaff\u3005\u3006A-Za-z0-9\uff10-\uff19\uff21-\uff5a]/.test(piece) ? reading(piece) : piece;
  var t1 = now();
  var n = tts.tts_synth(cstr(tts, kana));
  if (n <= 0) throw new Error('tts_synth failed: ' + kana.substring(0, 30));
  var audio = new Float32Array(new Float32Array(tts.memory.buffer, tts.tts_pcm_ptr(), n));  // コピー（TypedArray の slice は ES5 にない）
  var pcm = speechText.toPcm(audio, SAMPLE_RATE, fmt);
  log('synth ' + piece.length + ' chars -> ' + Math.round(n * 1000 / SAMPLE_RATE) + 'ms audio in ' +
      (now() - t0) + 'ms (g2p ' + (t1 - t0) + 'ms)');
  return pcm;
}

// 速さを変える。読み込み済みなら声モデルを読み直す（JIT なしでも 0.03 秒ほど）
function setSpeed(s) {
  s = Number(s);
  if (!(s >= 0.5 && s <= 2) || Math.abs(s - speed) < 0.001) return;
  speed = s;
  if (state !== 'ready') return;
  var t0 = now();
  try {
    loadModel(tts, voiceModel(), 'tts_load');
    log('speed ' + speed + ' in ' + (now() - t0) + 'ms');
  } catch (e) {
    state = 'failed';
    log('speed: ' + (e && e.message || e));
  }
}

module.exports = {
  prepare: prepare,
  setSpeed: setSpeed,
  ready: function () { return state === 'ready'; },
  state: function () { return state; },
  synth: synth,
  numbersToKana: numbersToKana,
  clearCache: cacheClear,
  _sha256Hex: sha256Hex
};
