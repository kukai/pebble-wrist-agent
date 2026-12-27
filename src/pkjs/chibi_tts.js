// chibi_tts: Japanese speech synthesis with chibi-tts inside PebbleKit JS (ADR-037).
// ES5 only here. The chibi-runtime code (modern JS + WebAssembly) is a string in chibi_bundle.js,
// evaluated at run time, so the PKJS build never parses it.
//
//   chibiTts.prepare(function (err) { ... });   // load the models (from localStorage, else download)
//   chibiTts.ready();                           // true once loaded
//   chibiTts.sentences(text);                   // split an answer into short pieces to synthesize one by one
//   chibiTts.synth(piece, format);              // Uint8Array of PCM in SpeakerPcmFormat `format`
//
// On iOS, Pebble Core runs PKJS in JavaScriptCore without JIT, so WebAssembly is interpreted.
// Measured on an iPhone (2026-12-27): 2.8 s of audio in 1.2 s, models load in 0.3 s.
// synth() blocks the JS thread while it runs, so callers synthesize one short piece at a time.

// chibi-runtime 0.3.0's model catalog (pinned revisions, sizes from the catalog). About 10 MB in all.
var MODELS = {
  tts: { url: 'https://huggingface.co/simulacra-inc/chibi-tts/resolve/f1d97065f3bd87586e2af41aef24e9acc8569c95/chibi-runtime/chibi-tts-int4.gguf', size: 3100096 },
  yomi: { url: 'https://huggingface.co/simulacra-inc/chibi-yomi/resolve/d76d99c3c193db5bdd3086cb1723e80fb70749fd/chibi-runtime/chibi-yomi-int4.gguf', size: 6764960 },
  words: { url: 'https://huggingface.co/simulacra-inc/chibi-yomi/resolve/d76d99c3c193db5bdd3086cb1723e80fb70749fd/words.tsv', size: 193974 }
};
var VOICE = 'yamato';
var DOWNLOAD_TRIES = 3;
var DOWNLOAD_TIMEOUT_MS = 180000;
var PIECE_MAX = 40;      // characters per synthesized piece (about 5 s of speech)

// Models are kept in localStorage (measured on an iPhone: 14 MB of text fits). The two binary models
// are stored as base64, about 13.2 MB with words.tsv. If saving fails they are downloaded again next time.
var CACHE_PREFIX = 'chibi_model_';
var CACHE_VERSION = 'v1';

var state = 'idle';      // idle | loading | ready | failed
var waiters = [];
var impl = null;

function now() { return new Date().getTime(); }

function log(msg) { console.log('[chibi] ' + msg); }

// ---- base64 for the localStorage cache ----
var B64 = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
var B64_CODES = (function () { var a = []; for (var i = 0; i < 64; i++) a.push(B64.charCodeAt(i)); return a; })();
var B64_VALUES = (function () { var a = new Uint8Array(128); for (var i = 0; i < 64; i++) a[B64.charCodeAt(i)] = i; return a; })();

function toB64(bytes) {
  var parts = [];
  var step = 3 * 8192;
  for (var start = 0; start < bytes.length; start += step) {
    var end = Math.min(start + step, bytes.length);
    var codes = new Array(Math.ceil((end - start) / 3) * 4);
    var o = 0;
    for (var i = start; i < end; i += 3) {
      var b0 = bytes[i], b1 = i + 1 < end ? bytes[i + 1] : 0, b2 = i + 2 < end ? bytes[i + 2] : 0;
      codes[o++] = B64_CODES[b0 >> 2];
      codes[o++] = B64_CODES[((b0 & 3) << 4) | (b1 >> 4)];
      codes[o++] = i + 1 < end ? B64_CODES[((b1 & 15) << 2) | (b2 >> 6)] : 61;
      codes[o++] = i + 2 < end ? B64_CODES[b2 & 63] : 61;
    }
    parts.push(String.fromCharCode.apply(null, codes));
  }
  return parts.join('');
}

function fromB64(str, size) {
  var out = new Uint8Array(size);
  var o = 0;
  for (var i = 0; i + 3 < str.length && o < size; i += 4) {
    var v = (B64_VALUES[str.charCodeAt(i)] << 18) | (B64_VALUES[str.charCodeAt(i + 1)] << 12) |
      (B64_VALUES[str.charCodeAt(i + 2)] << 6) | B64_VALUES[str.charCodeAt(i + 3)];
    out[o++] = v >> 16;
    if (o < size) out[o++] = (v >> 8) & 255;
    if (o < size) out[o++] = v & 255;
  }
  return out;
}

// ---- localStorage cache ----
function cacheClear() {
  for (var name in MODELS) {
    try { localStorage.removeItem(CACHE_PREFIX + name); } catch (e) {}
  }
  try { localStorage.removeItem(CACHE_PREFIX + 'version'); } catch (e2) {}
}

function cacheLoad() {
  try {
    if (localStorage.getItem(CACHE_PREFIX + 'version') !== CACHE_VERSION) return null;
    var got = {};
    for (var name in MODELS) {
      var v = localStorage.getItem(CACHE_PREFIX + name);
      if (!v) return null;
      if (name === 'words') {
        got.words = v;
      } else {
        if (v.length !== Math.ceil(MODELS[name].size / 3) * 4) return null;
        got[name] = fromB64(v, MODELS[name].size);
      }
    }
    return got;
  } catch (e) {
    return null;
  }
}

function cacheSave(got) {
  try {
    cacheClear();
    localStorage.setItem(CACHE_PREFIX + 'words', got.words);
    localStorage.setItem(CACHE_PREFIX + 'tts', toB64(got.tts));
    localStorage.setItem(CACHE_PREFIX + 'yomi', toB64(got.yomi));
    localStorage.setItem(CACHE_PREFIX + 'version', CACHE_VERSION);
    return true;
  } catch (e) {
    log('cache save failed: ' + e);
    cacheClear();
    return false;
  }
}

// ---- download ----
function get(url, type, cb) {
  var xhr = new XMLHttpRequest();
  var done = false;
  function end(err, value) { if (!done) { done = true; cb(err, value); } }
  xhr.open('GET', url, true);
  xhr.responseType = type;
  xhr.timeout = DOWNLOAD_TIMEOUT_MS;
  xhr.onload = function () {
    if (xhr.status !== 200) { end('http ' + xhr.status); return; }
    end(null, xhr.response);
  };
  xhr.onerror = function () { end('network'); };
  xhr.ontimeout = function () { end('timeout'); };
  xhr.send();
}

function download(cb) {
  var got = {};
  var left = 3;
  var failed = false;
  function one(name, type, tries) {
    get(MODELS[name].url, type, function (err, value) {
      if (failed) return;
      if (!err && type === 'arraybuffer') {
        value = new Uint8Array(value);
        if (value.length !== MODELS[name].size) err = 'size ' + value.length;
      }
      if (err && tries > 1) { log('retry ' + name + ' after ' + err); one(name, type, tries - 1); return; }
      if (err) { failed = true; cb('download ' + name + ': ' + err); return; }
      got[name] = value;
      if (--left === 0) cb(null, got);
    });
  }
  one('tts', 'arraybuffer', DOWNLOAD_TRIES);
  one('yomi', 'arraybuffer', DOWNLOAD_TRIES);
  one('words', 'text', DOWNLOAD_TRIES);
}

// ---- loading ----
function finish(err) {
  state = err ? 'failed' : 'ready';
  var list = waiters;
  waiters = [];
  for (var i = 0; i < list.length; i++) list[i](err);
}

function load(got) {
  try {
    var t0 = now();
    var bundle = require('./chibi_bundle');
    var chibi = new Function('B', 'log', bundle.impl)(bundle, log);
    var info = chibi.open(got.tts, got.yomi, got.words);
    impl = chibi;
    log('loaded ' + info.build + ' in ' + (now() - t0) + 'ms, ' + info.sampleRate + ' Hz');
    finish(null);
  } catch (e) {
    finish('load: ' + String(e && e.message || e).substring(0, 80));
  }
}

function prepare(cb) {
  if (state === 'ready') { if (cb) cb(null); return; }
  if (cb) waiters.push(cb);
  if (state === 'loading') return;
  state = 'loading';
  var t0 = now();
  var cached = cacheLoad();
  if (cached) {
    log('models from cache in ' + (now() - t0) + 'ms');
    load(cached);
    return;
  }
  download(function (err, got) {
    if (err) { log(err); finish(err); return; }
    log('models downloaded in ' + (now() - t0) + 'ms');
    var t1 = now();
    log(cacheSave(got) ? 'models saved in ' + (now() - t1) + 'ms' : 'models not saved');
    load(got);
  });
}

// ---- text ----
// Markdown marks and URLs are not read aloud.
function clean(text) {
  return String(text)
    .replace(/https?:\/\/\S+/g, '')
    .replace(/^[ \t]*(?:[\u30fb\u2022][ \t]*|-[ \t]+|\d+[.)][ \t]+)/gm, '')
    .replace(/[*_`#>|~]/g, '')
    .replace(/[ \t]+/g, ' ');
}

// Split at the end of each sentence or line, then cut long sentences at a comma or space.
function sentences(text) {
  var parts = clean(text).split(/(?:[\u3002\uff01\uff1f!?]+|\.(?=\s)|\n)+/);
  var out = [];
  for (var i = 0; i < parts.length; i++) {
    var s = parts[i].replace(/^\s+|\s+$/g, '');
    while (s.length > PIECE_MAX) {
      var cut = -1;
      for (var k = PIECE_MAX; k >= PIECE_MAX / 2; k--) {
        var c = s.charAt(k);
        if (c === '\u3001' || c === '\uff0c' || c === ',' || c === ' ') { cut = k + 1; break; }
      }
      if (cut < 0) cut = PIECE_MAX;
      out.push(s.substring(0, cut).replace(/\s+$/, ''));
      s = s.substring(cut).replace(/^\s+/, '');
    }
    if (s.length) out.push(s);
  }
  return out;
}

// ---- audio ----
// 24 kHz Float32 -> SpeakerPcmFormat (bit0: 16 kHz, bit1: 16-bit), linear resampling, peak about -1 dBFS
function toPcm(audio, srcRate, fmt) {
  var dstRate = (fmt & 1) ? 16000 : 8000;
  var is16 = (fmt & 2) !== 0;
  var n = Math.floor(audio.length * dstRate / srcRate);
  var peak = 0;
  var i;
  for (i = 0; i < audio.length; i++) { var a = Math.abs(audio[i]); if (a > peak) peak = a; }
  var gain = peak > 0 ? 0.89 / peak : 1;
  var out = new Uint8Array(n * (is16 ? 2 : 1));
  for (i = 0; i < n; i++) {
    var pos = i * srcRate / dstRate;
    var k = Math.floor(pos);
    var f = pos - k;
    var s0 = audio[k] || 0;
    var s1 = audio[k + 1] || s0;
    var v = (s0 + (s1 - s0) * f) * gain;
    if (v > 1) v = 1;
    if (v < -1) v = -1;
    if (is16) {
      var x = Math.round(v * 32767);
      out[i * 2] = x & 255;
      out[i * 2 + 1] = (x >> 8) & 255;
    } else {
      out[i] = Math.round(v * 127) & 255;
    }
  }
  return out;
}

function synth(piece, fmt) {
  if (!impl) return null;
  var t0 = now();
  var audio = impl.speak(piece, VOICE);
  var pcm = toPcm(audio, impl.sampleRate(), fmt);
  log('synth ' + piece.length + ' chars -> ' + Math.round(audio.length * 1000 / impl.sampleRate()) + 'ms audio in ' + (now() - t0) + 'ms');
  return pcm;
}

module.exports = {
  prepare: prepare,
  ready: function () { return state === 'ready'; },
  state: function () { return state; },
  sentences: sentences,
  synth: synth,
  clearCache: cacheClear,
  _toPcm: toPcm,
  _toB64: toB64,
  _fromB64: fromB64
};
