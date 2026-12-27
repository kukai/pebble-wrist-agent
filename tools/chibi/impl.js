// Runs chibi-runtime (WebAssembly) inside PebbleKit JS. Modern JS: PKJS builds only see this as a string
// (chibi_bundle.js) and evaluate it at run time with new Function("B", "log", source).
// The module loader and TextDecoder/TextEncoder stand-ins are for a JavaScriptCore context without fetch / ES modules.
"use strict";

const ROOT = "cr";

const B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
const LOOKUP = new Uint8Array(256);
for (let i = 0; i < 64; i++) LOOKUP[B64.charCodeAt(i)] = i;
function base64(s) {
  let n = s.length;
  while (n > 0 && s.charCodeAt(n - 1) === 61) n--;
  const out = new Uint8Array(Math.floor(n * 3 / 4));
  let o = 0;
  for (let i = 0; i + 3 < n + 3; i += 4) {
    const a = LOOKUP[s.charCodeAt(i)], b = LOOKUP[s.charCodeAt(i + 1)];
    const c = i + 2 < n ? LOOKUP[s.charCodeAt(i + 2)] : 0, d = i + 3 < n ? LOOKUP[s.charCodeAt(i + 3)] : 0;
    const v = (a << 18) | (b << 12) | (c << 6) | d;
    if (o < out.length) out[o++] = (v >> 16) & 255;
    if (o < out.length) out[o++] = (v >> 8) & 255;
    if (o < out.length) out[o++] = v & 255;
  }
  return out;
}

if (typeof globalThis.TextDecoder === "undefined") {
  globalThis.TextDecoder = class {
    decode(bytes) {
      if (!bytes) return "";
      let out = "";
      for (let i = 0; i < bytes.length;) {
        let c = bytes[i++];
        if (c >= 0xf0) c = ((c & 7) << 18) | ((bytes[i++] & 63) << 12) | ((bytes[i++] & 63) << 6) | (bytes[i++] & 63);
        else if (c >= 0xe0) c = ((c & 15) << 12) | ((bytes[i++] & 63) << 6) | (bytes[i++] & 63);
        else if (c >= 0xc0) c = ((c & 31) << 6) | (bytes[i++] & 63);
        out += String.fromCodePoint(c);
      }
      return out;
    }
  };
}
if (typeof globalThis.TextEncoder === "undefined") {
  globalThis.TextEncoder = class {
    encode(text) {
      const binary = unescape(encodeURIComponent(text));
      const bytes = new Uint8Array(binary.length);
      for (let i = 0; i < binary.length; i++) bytes[i] = binary.charCodeAt(i);
      return bytes;
    }
  };
}

const modules = new Map();
function resolvePath(from, spec) {
  const parts = from.split("/").slice(0, -1);
  for (const part of spec.split("/")) {
    if (part === "..") parts.pop();
    else if (part !== ".") parts.push(part);
  }
  return parts.join("/");
}
const define = (exports, name, get) => Object.defineProperty(exports, name, { get, enumerable: true });
const names = (list) => list.split(",").map((s) => s.trim()).filter(Boolean)
  .map((s) => { const [local, exported] = s.split(/\s+as\s+/); return [local, exported ?? local]; });
function transform(source, path) {
  const out = source
    .replace(/^import\s+(\w+)\s+from\s+("[^"]+");?$/gm, "const $1 = __require($2).default;")
    .replace(/^import\s*\{([^}]*)\}\s*from\s*("[^"]+");?$/gm,
             (_, list, from) => `const { ${names(list).map(([a, b]) => `${a}: ${b}`).join(", ")} } = __require(${from});`)
    .replace(/^export\s*\{([^}]*)\}\s*from\s*("[^"]+");?$/gm,
             (_, list, from) => names(list).map(([a, b]) => `__define(exports, "${b}", () => __require(${from}).${a});`).join(" "))
    .replace(/^export\s*\{([^}]*)\};?$/gm,
             (_, list) => names(list).map(([a, b]) => `__define(exports, "${b}", () => ${a});`).join(" "))
    .replace(/^export\s+default\s+/m, "exports.default = ")
    .replace(/^export\s+((?:async\s+)?function\*?|class|const|let|var)\s+(\w+)/gm, `__define(exports, "$2", () => $2); $1 $2`)
    .replace(/import\.meta\.url/g, "__meta.url")
    .replace(/\bimport\(/g, "__import(");
  const left = out.match(/^\s*(import|export)\b.*$/m);
  if (left) throw new Error(`${path}: cannot load "${left[0].trim()}"`);
  return out;
}
function require(path) {
  if (modules.has(path)) return modules.get(path);
  const source = B.files[path];
  if (source == null) throw new Error(`${path} is not in the bundle`);
  const exports = {};
  modules.set(path, exports);
  const local = (spec) => require(resolvePath(path, spec));
  new Function("exports", "__require", "__import", "__meta", "__define", '"use strict";\n' + transform(source, path))(
    exports, local, async (spec) => local(spec), { url: "file:///" + path }, define);
  return exports;
}

let speaker = null;
let split = null;

return {
  relaxed() {
    return require(`${ROOT}/js/load.mjs`).relaxed;
  },
  // ttsModel, yomiModel: Uint8Array. words: string.
  open(ttsModel, yomiModel, words) {
    const { relaxed, place } = require(`${ROOT}/js/load.mjs`);
    const build = relaxed ? "relaxed" : "simd";
    const runtime = (crate) => {
      const module = require(`${ROOT}/dist/${crate}/web/${build}/chibi_${crate}.js`);
      const wasm = B.wasm[`${ROOT}/dist/${crate}/web/${build}/chibi_${crate}_bg.wasm`];
      if (!wasm) throw new Error(`no ${build} wasm for ${crate} in the bundle`);
      module.initSync({ module: base64(wasm) });
      return module;
    };
    const yomi = runtime("yomi");
    place(yomi, yomiModel);
    const reader = yomi.Reader.from_reserved();
    reader.set_dictionary(words);
    const tts = runtime("tts");
    place(tts, ttsModel);
    const { Speaker } = require(`${ROOT}/js/tts.mjs`);
    speaker = new Speaker(tts.Synthesizer.from_reserved(), reader);
    return { build, voices: speaker.voices, sampleRate: speaker.sampleRate };
  },
  ready() {
    return speaker !== null;
  },
  // Float32Array at speaker.sampleRate
  speak(text, voice) {
    return speaker.speak(text, { voice: voice || 0 }).audio;
  },
  sampleRate() {
    return speaker ? speaker.sampleRate : 0;
  },
};
