// stt: ウォッチのマイクの音声をためて、話し終わりを見つけ、文字にする（ADR-051）
//
// ウォッチの mic_stream_to_phone_start() で届く 16 kHz・16bit・モノラルの PCM（約 100 ms ごと）を受け取る。
// 送り先は transcribe() の中だけに閉じているので、別のサービスへ替えるときはここを書き替える。

var SAMPLE_RATE = 16000;
var CHUNK_MS = 100;              // 音量を測る単位
var CHUNK_BYTES = SAMPLE_RATE * 2 * CHUNK_MS / 1000;

// 話し終わりの判定。周りの音の大きさは場所で変わるので、固定の大きさでは決めない
var END_SILENCE_MS = 1500;       // 声のあと、これだけ静かなら終わり
var NO_SPEECH_MS = 5000;         // これだけ待っても声がなければやめる
var MAX_MS = 15000;              // 1 回の上限
var TAIL_WAIT_MS = 600;          // SELECT で終えたとき、残りの音声を待つ上限
var MIN_SPEECH_MS = 200;         // 物音と区別するため、声とみなす合計の長さ
var FLOOR_WINDOW_MS = 5000;      // 周りの音の大きさを見る範囲
var FLOOR_PERCENTILE = 0.1;
var SPEECH_RATIO = 2.2;          // 周りの音の何倍なら声か
var SPEECH_MIN_RMS = 150;        // ごく静かな場所での下限

var STT_URL = 'https://api.openai.com/v1/audio/transcriptions';
var STT_MODEL = 'gpt-transcribe';
var STT_TIMEOUT_MS = 12000;
var MAX_WORDS = 100;
var MAX_TEXT_BYTES = 480;        // ウォッチの s_query_buf (512) に収める

function log(msg) { console.log('[STT] ' + msg); }

// ---- 話し終わりの判定 ----
function createEndpointer() {
  var levels = [];
  var spoken = false;

  function floorLevel() {
    var from = Math.max(0, levels.length - FLOOR_WINDOW_MS / CHUNK_MS);
    var recent = [];
    for (var i = from; i < levels.length; i++) {
      if (levels[i] >= 5) recent.push(levels[i]);  // 録り始めの無音（ほぼ 0）は数えない
    }
    if (!recent.length) return 0;
    recent.sort(function(a, b) { return a - b; });
    return recent[Math.floor(recent.length * FLOOR_PERCENTILE)];
  }

  return {
    // 音量を 1 つ足し、'' | 'end' | 'nospeech' | 'max' を返す。
    // 話し始めが早いと最初は周りの音が分からないので、毎回さかのぼって数え直す
    push: function(rms) {
      levels.push(rms);
      var limit = Math.max(floorLevel() * SPEECH_RATIO, SPEECH_MIN_RMS);
      var count = 0, last = -1;
      for (var i = 0; i < levels.length; i++) {
        if (levels[i] > limit) { count++; last = i; }
      }
      if (count * CHUNK_MS >= MIN_SPEECH_MS) spoken = true;
      var elapsed = levels.length * CHUNK_MS;
      if (spoken && (levels.length - 1 - last) * CHUNK_MS >= END_SILENCE_MS) return 'end';
      if (!spoken && elapsed >= NO_SPEECH_MS) return 'nospeech';
      if (elapsed >= MAX_MS) return 'max';
      return '';
    },
    describe: function() {
      return 'ms=' + levels.length * CHUNK_MS + ' floor=' + Math.round(floorLevel()) +
        ' peak=' + Math.round(Math.max.apply(null, levels.concat([0]))) + ' spoken=' + spoken;
    }
  };
}

function rmsOf(bytes, start, end) {
  var sum = 0, n = 0;
  for (var i = start; i + 1 < end; i += 2) {
    var v = bytes[i] | (bytes[i + 1] << 8);
    if (v >= 32768) v -= 65536;
    sum += v * v;
    n++;
  }
  return n ? Math.sqrt(sum / n) : 0;
}

// ---- 送る形にする ----
function utf8(str) {
  var s = unescape(encodeURIComponent(str));
  var out = new Uint8Array(s.length);
  for (var i = 0; i < s.length; i++) out[i] = s.charCodeAt(i);
  return out;
}

function concat(parts) {
  var len = 0, i;
  for (i = 0; i < parts.length; i++) len += parts[i].length;
  var out = new Uint8Array(len);
  var at = 0;
  for (i = 0; i < parts.length; i++) { out.set(parts[i], at); at += parts[i].length; }
  return out;
}

function wavHeader(dataLen) {
  var h = new Uint8Array(44);
  function str(at, s) { for (var i = 0; i < s.length; i++) h[at + i] = s.charCodeAt(i); }
  function num(at, v, size) { for (var i = 0; i < size; i++) h[at + i] = (v >>> (8 * i)) & 255; }
  str(0, 'RIFF'); num(4, 36 + dataLen, 4); str(8, 'WAVEfmt ');
  num(16, 16, 4); num(20, 1, 2); num(22, 1, 2);
  num(24, SAMPLE_RATE, 4); num(28, SAMPLE_RATE * 2, 4); num(32, 2, 2); num(34, 16, 2);
  str(36, 'data'); num(40, dataLen, 4);
  return h;
}

function multipart(fields, fileName, wav, boundary) {
  var head = '';
  for (var i = 0; i < fields.length; i++) {
    head += '--' + boundary + '\r\nContent-Disposition: form-data; name="' + fields[i][0] + '"\r\n\r\n' +
      fields[i][1] + '\r\n';
  }
  head += '--' + boundary + '\r\nContent-Disposition: form-data; name="file"; filename="' + fileName +
    '"\r\nContent-Type: audio/wav\r\n\r\n';
  return concat([utf8(head), wav, utf8('\r\n--' + boundary + '--\r\n')]);
}

// 1 行 1 語の一覧を、送ってよい形にそろえる。< > を含む語が 1 つでもあると、API は要求ごと断る
function cleanWords(text) {
  var lines = String(text || '').split(/[\r\n]+/);
  var out = [], seen = {};
  for (var i = 0; i < lines.length && out.length < MAX_WORDS; i++) {
    var w = lines[i].replace(/[<>\u0000-\u001f]/g, ' ').replace(/\s+/g, ' ').replace(/^ | $/g, '');
    if (!w || seen['w:' + w]) continue;
    seen['w:' + w] = true;
    out.push(w);
  }
  return out;
}

function clip(text) {
  var t = text;
  while (utf8(t).length > MAX_TEXT_BYTES) {
    t = t.substring(0, t.length - 1);
    if (/[\ud800-\udbff]$/.test(t)) t = t.substring(0, t.length - 1);
  }
  return t;
}

// ---- 送り先（ここだけが OpenAI に依存する）----
// cb(err, text)。err は { reason, again }。again なら送り直す価値がある。戻り値の関数で取り消せる
function transcribe(wav, words, apiKey, cb) {
  var done = false;
  var guard;
  function finish(err, text) {
    if (done) return;
    done = true;
    clearTimeout(guard);
    cb(err, text);
  }
  var fields = [['model', STT_MODEL], ['languages[]', 'ja']];
  for (var i = 0; i < words.length; i++) fields.push(['keywords[]', words[i]]);
  var boundary = '----wristagent' + Math.floor(Math.random() * 1e9) + 'x' + Date.now();

  var xhr = new XMLHttpRequest();
  xhr.open('POST', STT_URL, true);
  xhr.setRequestHeader('Authorization', 'Bearer ' + apiKey);
  xhr.setRequestHeader('Content-Type', 'multipart/form-data; boundary=' + boundary);
  xhr.timeout = STT_TIMEOUT_MS;
  xhr.onload = function() {
    if (xhr.status === 200) {
      var text;
      try { text = JSON.parse(xhr.responseText).text; } catch (e) { text = undefined; }
      if (typeof text !== 'string') { finish({ reason: 'parse', again: false }); return; }
      finish(null, text.replace(/\s+/g, ' ').replace(/^ | $/g, ''));
      return;
    }
    log('http ' + xhr.status + ' ' + String(xhr.responseText || '').substring(0, 200));
    finish({
      reason: xhr.status === 401 ? 'key' : 'http ' + xhr.status,
      again: xhr.status === 429 || xhr.status >= 500
    });
  };
  xhr.onerror = function() { finish({ reason: 'network', again: true }); };
  xhr.ontimeout = function() { finish({ reason: 'timeout', again: true }); };
  guard = setTimeout(function() {
    try { xhr.abort(); } catch (e) {}
    finish({ reason: 'timeout', again: true });
  }, STT_TIMEOUT_MS + 1000);
  xhr.send(multipart(fields, 'voice.wav', wav, boundary).buffer);

  return function() {
    if (done) return;
    done = true;
    clearTimeout(guard);
    try { xhr.abort(); } catch (e) {}
  };
}

// ---- 聞き取り 1 回分の流れ ----
// opts: getKey(), getWords(), onEnd()（話し終わり。ウォッチはマイクを止める）, onText(text), onFail(reason)
// onFail の理由: 'nospeech'（声がない・空の結果）, 'noaudio', 'nokey', 'key', 'timeout', 'network', 'http <n>', 'parse'
function createListener(opts) {
  var chunks = [];          // 届いた PCM
  var rest = null;          // 音量をまだ測っていない端数
  var endpointer = null;
  var listening = false;
  var streamOpen = false;   // マイクの音声がまだ届くか
  var endTimer = null;      // ウォッチから「終わり」が来て、残りの音声を待っている
  var wav = null;           // 送り直しのために残す
  var abortRequest = null;

  function cancelRequest() {
    if (abortRequest) { abortRequest(); abortRequest = null; }
  }

  function send(tries) {
    var key = opts.getKey();
    if (!key) { opts.onFail('nokey'); return; }
    var from = Date.now();
    abortRequest = transcribe(wav, opts.getWords(), key, function(err, text) {
      abortRequest = null;
      log((err ? err.reason : 'ok len=' + text.length) + ' in ' + (Date.now() - from) + ' ms');
      if (err) {
        if (err.again && tries > 1) { send(tries - 1); return; }
        opts.onFail(err.reason);
        return;
      }
      if (!text) { opts.onFail('nospeech'); return; }
      opts.onText(clip(text));
    });
  }

  function clearEnd() {
    if (endTimer) { clearTimeout(endTimer); endTimer = null; }
  }

  function finish(why) {
    listening = false;
    clearEnd();
    log(why + ' ' + endpointer.describe());
    var pcm = concat(chunks);
    chunks = [];
    rest = null;
    if (why === 'nospeech') { opts.onFail('nospeech'); return; }
    if (why !== 'stopped') opts.onEnd();
    if (pcm.length < CHUNK_BYTES * 3) { opts.onFail('nospeech'); return; }
    wav = concat([wavHeader(pcm.length), pcm]);
    send(2);
  }

  return {
    start: function() {
      cancelRequest();
      clearEnd();
      chunks = [];
      rest = null;
      wav = null;
      streamOpen = true;
      endpointer = createEndpointer();
      listening = true;
    },
    audio: function(buffer) {
      if (!listening) return;
      var bytes = new Uint8Array(buffer);
      chunks.push(bytes);
      var buf = rest ? concat([rest, bytes]) : bytes;
      var at = 0;
      for (; at + CHUNK_BYTES <= buf.length; at += CHUNK_BYTES) {
        var why = endpointer.push(rmsOf(buf, at, at + CHUNK_BYTES));
        if (why) { finish(why); return; }
      }
      rest = at < buf.length ? buf.subarray(at) : null;
    },
    // マイクが止まった。やめたとき（BACK）にも来るので、これだけでは送らない
    streamStopped: function() {
      streamOpen = false;
      if (endTimer) finish('stopped');
    },
    // ウォッチの SELECT で話し終えた。途中の音声が残っていれば、届くのを少し待つ
    end: function() {
      if (!listening || endTimer) return;
      if (!streamOpen) { finish('stopped'); return; }
      endTimer = setTimeout(function() { endTimer = null; finish('stopped'); }, TAIL_WAIT_MS);
    },
    cancel: function() {
      listening = false;
      clearEnd();
      chunks = [];
      rest = null;
      wav = null;
      cancelRequest();
    },
    retry: function() {
      cancelRequest();
      if (!wav) { opts.onFail('noaudio'); return; }
      send(1);
    }
  };
}

module.exports = {
  createListener: createListener,
  createEndpointer: createEndpointer,
  cleanWords: cleanWords
};
