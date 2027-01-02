// WristAgent companion JS - OpenAI API integration and conversation history management

var KEY_QUERY           = 0;
var KEY_RESPONSE        = 1;
var KEY_STATUS          = 2;
var KEY_COMMAND         = 3;
var KEY_TIMER_SET       = 4;
var KEY_TIMER_LABEL     = 5;
var KEY_STOPWATCH_START = 6;
// 回答の読み上げ（ADR-036）
var KEY_SPEAK           = 7;
var KEY_PCM_CHUNK_MAX   = 8;
var KEY_PCM_CREDIT      = 9;
var KEY_PCM_TOTAL       = 10;
var KEY_PCM_CHUNK       = 11;
var KEY_PCM_END         = 12;
var KEY_PCM_RX          = 15;  // watch -> phone: ここまで受け取ったバイト数（ADR-042）
// ADR-038
var KEY_SPEAK_TEXT      = 13;   // watch -> phone: 読み上げる文（表示中の回答）
var KEY_SPEAK_STATE     = 14;   // phone -> watch: 'prep' | 'off' | 'err:<理由>'
var KEY_SPEAK_SPEED     = 16;   // watch -> phone: 話す速さ（百分率。125 = 1.25倍）
// 自前の音声認識（ADR-051）
var KEY_STT             = 17;   // phone -> watch: 音声入力の方式。1 = 自前、0 = 標準の Dictation
var KEY_LISTEN          = 18;   // phone -> watch: 'end'（話し終わり） | 'nospeech' | 'err:<理由>'
var KEY_HEARD           = 19;   // phone -> watch: 聞き取った文
// 別のアプリを開く（ADR-053）
var KEY_APPS            = 20;   // phone -> watch: 機能の一覧に出すアプリ（open_app.js の forWatch）。空なら行を出さない
var KEY_APP_STATUS      = 21;   // phone -> watch: 開けなかったときに出す文
// タイマー/SW をセットできたかの確認（ADR-057）
var KEY_TOOL_RESULT     = 22;   // phone -> watch: 依頼の番号。watch -> phone: '<番号>:ok:<秒>' | '<番号>:full' | '<番号>:fail'

// 音声合成は PKJS の中の awa-tts（ADR-044、SPECS.md 12 章）。オン・オフは設定ページ（既定はオン）。
var SPEAK_SETTING = 'speak_enabled';  // '0' ならオフ。未設定はオン

// 音声入力の方式と、よく使う名前の一覧（1 行 1 語）。どちらも設定ページで変える。既定は標準
var STT_SETTING = 'stt_own';          // '1' なら自前（gpt-transcribe）
var STT_WORDS_SETTING = 'stt_words';

// 機能の一覧から開く別のアプリ。設定ページで選んだ [[uuid, 名前], ...] の JSON
var APPS_SETTING = 'open_apps';
var APP_LIST_WAIT_MS = 3000;  // 設定ページを開く前に、アプリの一覧を待つ上限

var awaTts = require('./awa_tts');
var openApp = require('./open_app');
var stt = require('./stt');
var speechText = require('./speech_text');
var createSender = require('./pcm_sender').createSender;
var pcmSender = createSender({ Total: KEY_PCM_TOTAL, Chunk: KEY_PCM_CHUNK, End: KEY_PCM_END });
var lastAnswer = '';     // ウォッチに最後に送った回答（読み上げる文）
var lastReading = '';    // その回答のひらがなの読み（LLMが「よみ:」の行で返す。' はアクセント）
var speakRequest = 0;    // 要求ごとに増やし、古い応答を捨てる

var conversationHistory = [
  { role: 'system', content: 'You are a helpful assistant on a smartwatch. Answer concisely in plain text. Do not use emoji or Markdown.' +
    ' Use web search only when the answer depends on recent or changing facts (news, prices, opening hours, results,' +
    ' releases) or when the user asks you to look something up; for weather always use get_weather instead.' +
    ' After searching, answer in at most three short sentences.' +
    ' In the answer, write every number with the digits 0-9, never with kanji numerals (12度, not 十二度).' +
    ' After the answer, add one last line that starts with "よみ:" and gives the whole answer in hiragana, with a' +
    ' space after each phrase, and numbers, units and symbols written out in hiragana; keep 、 。 and ？.' +
    " Mark the Tokyo pitch accent: put ' right after the mora where the pitch falls; a phrase with no fall gets no mark." +
    ' Write a noun followed by する (セットしました, 開始します) as two phrases with a space, and mark each.' +
    ' In that line, read a decimal point as てん (3.9 → さんてんきゅう), a minus sign as まいなす (-2 → まいなすに),' +
    ' 7 as なな, km/h as きろ and m/s as めーとる; never leave digits or symbols in it.' +
    ' Always add that line, also when you answer after using a tool. Put nothing after that line. Example:\n' +
    '今日は東京へ行きます。最高気温は12℃です。傘はいりますか？5分のタイマーをセットしました。\n' +
    "よみ: きょ'うは とうきょうへ いきま'す。さいこうき'おんは じゅうに'どです。か'さは いりま'すか？" +
    "ご'ふんの た'いまーを せ'っと しま'した。" }
];
var MAX_HISTORY = 10;

// ES5互換: findIndex の代替
function firstNonSystemIndex() {
  for (var i = 0; i < conversationHistory.length; i++) {
    if (conversationHistory[i].role !== 'system') return i;
  }
  return -1;
}

function countNonSystem() {
  var n = 0;
  for (var i = 0; i < conversationHistory.length; i++) {
    if (conversationHistory[i].role !== 'system') n++;
  }
  return n;
}

// phase は回答に付いてきたときだけ残す（次の問い合わせで落とすと質が下がりうる、と公式の説明にある）
function addToHistory(role, content, phase) {
  var message = { role: role, content: content };
  if (phase) message.phase = phase;
  conversationHistory.push(message);
  while (countNonSystem() > MAX_HISTORY) {
    var idx = firstNonSystemIndex();
    if (idx === -1) break;
    conversationHistory.splice(idx, 1);
  }
}

// onFail は、送り直しても届かなかったときに呼ぶ（省ける）
function sendWithRetry(dict, label, onFail) {
  Pebble.sendAppMessage(dict,
    function() { console.log('[WA] sent: ' + label); },
    function(e) {
      console.log('[WA] nack ' + label + ', retry: ' + JSON.stringify(e));
      setTimeout(function() {
        Pebble.sendAppMessage(dict,
          function() { console.log('[WA] retry ok: ' + label); },
          function(e2) {
            console.log('[WA] retry fail: ' + JSON.stringify(e2));
            if (onFail) onFail();
          }
        );
      }, 500);
    }
  );
}

function sendStatus(msg) {
  console.log('[WA] status len=' + msg.length);
  var dict = {};
  dict[KEY_STATUS] = msg;
  sendWithRetry(dict, 'status');
}

// 回答から「よみ:」以降を外し、表示する文と読みに分ける。LLMは行頭でなく文の途中や括弧の中、
// 「読み:」「ヨミ:」と書くこともあるので、最後に現れた印から後ろをすべて読みとみなす。
var READING_MARK = /[\(\uff08\[\u3010]?[ \t]*(?:\u3088\u307f|\u8aad\u307f|\u30e8\u30df)[ \t]*[:\uff1a]/g;
function splitReading(reply) {
  var m, last = null;
  READING_MARK.lastIndex = 0;
  while ((m = READING_MARK.exec(reply)) !== null) last = m;
  if (!last) return { text: reply, reading: '' };
  var reading = reply.substring(last.index + last[0].length)
    .replace(/[\)\uff09\]\u3011]\s*$/, '').replace(/\s+/g, ' ').replace(/^\s+|\s+$/g, '');
  // 本文の「読み:」（「新宿の読み: しんじゅく」など）を読みの行と取り違えないよう、印が行頭か文の終わりの
  // 後ろにあり、後ろがほぼ かな（漢字が 1 割以下）のときだけ読みの行とみなす
  var before = reply.substring(0, last.index).replace(/[ \t]+$/, '');
  var kanji = (reading.match(/[\u3400-\u9fff\uf900-\ufaff]/g) || []).length;
  if (!reading.length || kanji * 10 > reading.length ||
      (before.length && !/[\n\u3002\uff01\uff1f.!?\)\uff09]$/.test(before))) {
    return { text: reply, reading: '' };
  }
  return { text: reply.substring(0, last.index).replace(/\s+$/, ''), reading: reading };
}

// web検索の回答には、本文の途中に「([example.com](https://example.com/...))」の形で出典が入る。
// ウォッチでは押せず読み上げの邪魔にもなるので、本文から外し、サイトの名前だけを最後の行に出す（ADR-054）
var URL_SRC = 'https?:\\/\\/(?:[^\\s()]|\\([^\\s()]*\\))+';
var LINK_SRC = '\\[([^\\]]*)\\]\\(' + URL_SRC + '\\)';
var CITATION_RE = new RegExp('[ \\t]*[(\uff08]\\s*' + LINK_SRC + '(?:[\\s,;\u3001]*' + LINK_SRC + ')*\\s*[)\uff09]', 'g');
var LINK_RE = new RegExp(LINK_SRC, 'g');
function hostOf(url) {
  var m = /^https?:\/\/(?:www\.)?([^\/:?#()]+)/.exec(url);
  return m ? m[1] : '';
}
function stripLinks(text) {
  return text
    .replace(/\ue200[^\ue201]*\ue201/g, '')                       // 出典の内部の印が、まれにそのまま出てくる
    .replace(CITATION_RE, '')
    // かっこのないリンクは、言葉なら残し、サイトの名前だけなら外す
    .replace(LINK_RE, function(m, label) {
      return label.replace(/^www\./, '') === hostOf(m.substring(label.length + 3)) ? '' : label;
    })
    .replace(/[ \t]+(?=[\u3001\u3002\n]|$)/g, '');
}

// 出典のサイトの名前。同じサイトは 1 回だけ、2 つまで
var SOURCE_MARK = '出典: ';
var MAX_SOURCES = 2;
function sourceLine(urls) {
  var hosts = [];
  for (var i = 0; i < urls.length && hosts.length < MAX_SOURCES; i++) {
    var host = hostOf(urls[i]);
    if (host && hosts.indexOf(host) < 0) hosts.push(host);
  }
  return hosts.length ? '\n' + SOURCE_MARK + hosts.join(', ') : '';
}

function utf8Length(text) { return unescape(encodeURIComponent(text)).length; }

// 回答は 500 文字（sendResponse）と 511 バイト（ウォッチ）で切られる。途中で切れたことが分かり、最後の
// 出典の行も残るよう、長い本文のほうを「…」で縮める
var ANSWER_MAX_CHARS = 500;
var WATCH_TEXT_BYTES = 511;
function fitsWatch(text) { return text.length <= ANSWER_MAX_CHARS && utf8Length(text) <= WATCH_TEXT_BYTES; }
function withSources(text, urls) {
  var line = sourceLine(urls);
  if (fitsWatch(text + line)) return text + line;
  while (text.length && !fitsWatch(text + '…' + line)) {
    text = text.slice(0, -1).replace(/[\ud800-\udbff]$/, '');  // 2 単位の文字を半分だけ残すと、数えるときに例外になる
  }
  return text + '…' + line;
}

// 表示した回答ごとの読み。会話履歴から読み上げるときにも使う（ウォッチの履歴は5件まで）。
var readings = [];
function rememberReading(text, reading) {
  if (!reading) return;
  readings.push({ text: text, reading: reading });
  while (readings.length > 10) readings.shift();
}
function readingFor(text) {
  for (var i = readings.length - 1; i >= 0; i--) {
    if (readings[i].text === text) return readings[i].reading;
  }
  // ウォッチの履歴は回答を 511 バイトで切る。切られた長さのときだけ、同じ回答の頭なら同じ読みを使う
  if (!text || utf8Length(text) < 480) return '';
  for (var j = readings.length - 1; j >= 0; j--) {
    if (readings[j].text.indexOf(text) === 0) return readings[j].reading;
  }
  return '';
}

// 句の終わりの は・へ・を を発音どおりに直す（awa-tts はカナを書かれたとおりに読む）。
// 読みは句ごとに空白で区切らせているので、空白・句読点・末尾の前の は・へ は助詞とみなす。
// アクセントの印 ' が助詞の後ろに付くこともあるので、印をはさんでも句の終わりとみなす。
var PHRASE_END = "(?='?(?:[\\s\\u3001\\u3002\\uff01\\uff1f!?]|$))";
function spokenReading(r) {
  return r
    .replace(/[\u2018\u2019\uff07\u00b4`]/g, "'")                           // 全角などの ' をそろえる
    // ー・ん・っ のあとは下がり目にならないので、印を1拍前へ戻す（たいまー' → たいま'ー）
    .replace(/([\u3041-\u3096\u30a1-\u30fa][\u3083\u3085\u3087\u30e3\u30e5\u30e7]?)([\u30fc\u3093\u30f3\u3063\u30c3])'/g, "$1'$2")
    .replace(new RegExp('\u306f' + PHRASE_END, 'g'), '\u308f')   // は → わ
    .replace(new RegExp('\u30cf' + PHRASE_END, 'g'), '\u30ef')   // ハ → ワ
    .replace(new RegExp('\u3078' + PHRASE_END, 'g'), '\u3048')   // へ → え
    .replace(new RegExp('\u30d8' + PHRASE_END, 'g'), '\u30a8')   // ヘ → エ
    .replace(/\u3092/g, '\u304a').replace(/\u30f2/g, '\u30aa')           // を・ヲ → お・オ
    .replace(/[^\s\u3001\u3002\uff01\uff1f!?]+/g, function (p) { return markEnding(dictAccent(p)); });
}

// よく使う言葉は、LLM の印より Open JTalk の辞書から作った表を優先する（ADR-045、tools/accent/gen_dict.py）。
// 句の頭が表の言葉で、そのあとが助詞などのときだけ置き換える（「あめ」が「あめりか」に当たらないように）。
var ACCENT = require('./accent_dict');
var ACCENT_KEYS = Object.keys(ACCENT).sort(function (a, b) { return b.length - a.length; });
var AFTER_WORD = /^(?:$|の|が|わ|お|に|え|で|と|も|や|か|ね|よ|から|まで|より|だ|じゃ|って|など|ごろ|くらい|ぐらい)/;
function dictAccent(phrase) {
  var plain = phrase.replace(/'/g, '');
  for (var i = 0; i < ACCENT_KEYS.length; i++) {
    var k = ACCENT_KEYS[i];
    if (plain.indexOf(k) !== 0) continue;
    var rest = plain.substring(k.length);
    if (!AFTER_WORD.test(rest)) continue;
    var word = ACCENT[k];
    // 表の言葉に下がり目があれば、句の下がり目はそこだけ。平らな言葉なら、うしろの LLM の印は残す
    if (word.indexOf("'") >= 0) return word + rest;
    var tail = phrase, n = 0;
    while (n < k.length) { if (tail.charAt(0) !== "'") n++; tail = tail.substring(1); }
    return word + tail.replace(/^'/, '');
  }
  return phrase;
}

// 印のない句で、決まった語尾にアクセントの印を付ける（awa-tts は辞書を持たず、印のない句は平らに読む）。
// 長いものから順に見る。印が1つでもある句は LLM の印を信じて、そのままにする。
var ENDINGS = [
  ['ましょう', "ましょ'う"], ['でしょう', "でしょ'う"], ['ませんでした', "ませ'んでした"],
  ['ました', "ま'した"], ['ません', "ませ'ん"], ['でした', "で'した"], ['ます', "ま'す"], ['です', "で'す"],
  ['マショウ', "マショ'ウ"], ['デショウ', "デショ'ウ"], ['マセンデシタ', "マセ'ンデシタ"],
  ['マシタ', "マ'シタ"], ['マセン', "マセ'ン"], ['デシタ', "デ'シタ"], ['マス', "マ'ス"], ['デス', "デ'ス"]
];
function markEnding(phrase) {
  if (phrase.indexOf("'") >= 0) return phrase;
  for (var i = 0; i < ENDINGS.length; i++) {
    var e = ENDINGS[i][0];
    var at = phrase.length - e.length;
    if (at >= 0 && phrase.substring(at) === e) return phrase.substring(0, at) + ENDINGS[i][1];
  }
  return phrase;
}

function sendResponse(text, reading) {
  var dict = {};
  // LLM が読みに数字や記号を残すこともあるので、かなにしてから、かな以外を落とす
  lastReading = spokenReading(awaTts.numbersToKana(speechText.spoken(reading || '')))
    .replace(/[^\u3040-\u30ff\u3001\u3002\uff01\uff1f!?' ]/g, '').substring(0, 500);
  // 絵文字はウォッチの字体で豆腐になり、awa-tts も読めないので送る前に除く（ADR-040）
  lastAnswer = speechText.stripEmoji(text).replace(/\u2103/g, '度').substring(0, ANSWER_MAX_CHARS);
  dict[KEY_RESPONSE] = lastAnswer;
  rememberReading(lastAnswer, lastReading);
  sendWithRetry(dict, 'response');
}

// ---------------------------------------------------------------------------
// 回答の読み上げ（ADR-036）
// ---------------------------------------------------------------------------
function payloadValue(payload, key, name) {
  return payload[key] !== undefined ? payload[key] : payload[name];
}

// 読み上げの状態をウォッチの画面下に出す（ADR-038）
function sendSpeakState(state) {
  var dict = {};
  dict[KEY_SPEAK_STATE] = state.substring(0, 30);
  Pebble.sendAppMessage(dict);
}

// 音声が作れなかったときも End を送り、ウォッチの待ち受けを終わらせる。
// state を渡すと、その理由をウォッチに出す（'off' または 'err:...'）。
function endSpeech(reason, state) {
  console.log('[WA] speech skipped: ' + reason);
  pcmSender.cancel();
  if (state) sendSpeakState(state);
  var dict = {};
  dict[KEY_PCM_END] = 1;
  Pebble.sendAppMessage(dict);
}

function speakEnabled() {
  return localStorage.getItem(SPEAK_SETTING) !== '0';
}

// 全文を 1 回の処理の中で文ごとに合成し、できた音はその場で送る列に積む（ADR-043）。
// iOS は Pebble アプリが裏に回ると PKJS をほとんど動かさず、送信の ack やウォッチからの
// メッセージも前面に戻るまで処理されない。依頼を受けた 1 回の処理で合成と送信の依頼を済ませ、
// 送るのは Pebble アプリ本体に任せる。合成に失敗した文は飛ばす（ADR-038）。
function speakPieces(id, pieces, format, chunkMax, credit) {
  var started = false;
  var lastError = '';
  for (var i = 0; i < pieces.length; i++) {
    if (id !== speakRequest) return;
    sendSpeakState('synth:' + (i + 1) + '/' + pieces.length);
    var pcm = null;
    try {
      pcm = awaTts.synth(pieces[i], format);
    } catch (e) {
      lastError = String(e && e.message || e).substring(0, 60);
      console.log('[WA] synth failed, skipped: "' + pieces[i] + '" ' + lastError);
    }
    if (!pcm || !pcm.length) continue;
    if (!started) {
      started = true;
      pcmSender.stream(pcm, {
        chunkMax: chunkMax,
        credit: credit,
        onDone: function(stat) { console.log('[WA] speech queued: ' + stat); },
        onError: function(msg) { endSpeech(msg, 'err:send'); }
      });
    } else {
      pcmSender.append(pcm);
    }
  }
  if (id !== speakRequest) return;
  if (!started) {
    endSpeech('no audio: ' + lastError, 'err:synth');
    return;
  }
  pcmSender.end();
}

// text はウォッチが送ってきた表示中の回答。古いウォッチ側からは来ないので、最後の回答で代える。
function handleSpeak(format, chunkMax, credit, text, speed) {
  var id = ++speakRequest;
  if (speed) awaTts.setSpeed(speed / 100);
  if (!speakEnabled()) {
    endSpeech('off', 'off');
    return;
  }
  // 表示中の回答の、LLMの読み(ひらがな)を読む。awa-tts の小さな読みモデルは地名や熟語をよく誤るので、
  // 読みが見つからない古い回答だけ文のまま読む
  var shown = text || lastAnswer || '';
  var reading = readingFor(shown);
  // 読みがなければ文のまま読むが、出典の行は読まない
  var pieces = speechText.sentences(reading || shown.split('\n' + SOURCE_MARK)[0]);
  if (!pieces.length) {
    endSpeech('no text', 'err:text');
    return;
  }
  // 初回はモデルの準備（保存があれば読み込み、なければダウンロード）を待ってから話す
  if (!awaTts.ready()) sendSpeakState('prep');
  awaTts.prepare(function(err) {
    if (id !== speakRequest) return;
    if (err) {
      endSpeech(err, err.indexOf('download') === 0 ? 'err:download' : 'err:load');
      return;
    }
    speakPieces(id, pieces, format, chunkMax, credit);
  });
}

function stopSpeak() {
  speakRequest++;
  pcmSender.cancel();
}

// ===========================================================================
// Tools (OpenAI function calling)
// ===========================================================================

// strict を書かないと、API が引数をすべて必須とみなす形に直そうとする。省ける引数があるので false にする
var OPENAI_TOOLS = [
  {
    type: 'function',
    name: 'get_weather',
    description: 'Get the weather forecast for a location on a date. ' +
      'Use this for any question about weather, temperature, rain, snow or wind.',
    parameters: {
      type: 'object',
      properties: {
        location: {
          type: 'string',
          description: "Place name, e.g. 'Tokyo' or '大阪'. " +
            "Omit to use the user's current location."
        },
        date: {
          type: 'string',
          description: 'Target date in YYYY-MM-DD. Omit for today. ' +
            'Forecasts are available up to 16 days ahead.'
        }
      }
    },
    strict: false
  },
  {
    type: 'function',
    name: 'set_timer',
    description: 'Set a countdown timer on the smartwatch. ' +
      'Use this when the user asks for a timer, e.g. "12分タイマーして".',
    parameters: {
      type: 'object',
      properties: {
        duration_seconds: {
          type: 'integer',
          description: 'Timer length in seconds. Minimum 30.'
        },
        label: {
          type: 'string',
          description: "Short label for the timer, e.g. 'パスタ'. " +
            'Omit if the user gave no purpose.'
        }
      },
      required: ['duration_seconds']
    },
    strict: false
  },
  {
    type: 'function',
    name: 'start_stopwatch',
    description: 'Start a stopwatch on the smartwatch. ' +
      'Use this when the user asks to start a stopwatch, e.g. "ストップウォッチ開始".',
    parameters: {
      type: 'object',
      properties: {
        label: {
          type: 'string',
          description: 'Short label for the stopwatch. Omit if none given.'
        }
      }
    },
    strict: false
  }
];

var OPENAI_MODEL = 'gpt-6-luna';  // ADR-049

// ツール実行→再問い合わせの最大ラウンド数（無限ループ防止）
var MAX_TOOL_ROUNDS = 2;

// web検索（ADR-054）。検索は 1 回ごとに料金がかかるので、1 つの質問で使える回数を決めておく。0 なら検索しない
var MAX_WEB_SEARCHES = 3;
var WEB_SEARCH_TOOL = {
  type: 'web_search',
  search_context_size: 'low',                              // 短い答えには少しで足り、速くて安い
  user_location: { type: 'approximate', country: 'JP' }    // 省くと米国とみなされる
};

var REQUEST_TIMEOUT_MS = 30000;  // 検索が入ると返事が遅くなる

function pad2(n) { return (n < 10 ? '0' : '') + n; }

function localDateStr(d) {
  return d.getFullYear() + '-' + pad2(d.getMonth() + 1) + '-' + pad2(d.getDate());
}

function httpGetJson(url, timeoutMs, cb) {
  var req = new XMLHttpRequest();
  req.open('GET', url, true);
  req.timeout = timeoutMs;
  req.onload = function() {
    if (req.status === 200) {
      try { cb(null, JSON.parse(req.responseText)); return; } catch (e) {}
    }
    cb('http_' + req.status);
  };
  req.ontimeout = function() { cb('timeout'); };
  req.onerror = function() { cb('network'); };
  req.send(null);
}

// WMO weather code → 日本語表現
function wmoToText(code) {
  if (code === 0) return '快晴';
  if (code === 1 || code === 2) return '晴れ時々曇り';
  if (code === 3) return '曇り';
  if (code === 45 || code === 48) return '霧';
  if (code >= 51 && code <= 57) return '霧雨';
  if (code >= 61 && code <= 67) return '雨';
  if (code >= 71 && code <= 77) return '雪';
  if (code >= 80 && code <= 82) return 'にわか雨';
  if (code === 85 || code === 86) return 'にわか雪';
  if (code >= 95) return '雷雨';
  return '不明(code=' + code + ')';
}

// 地名 → 緯度経度（未指定なら現在地）
function resolveLocation(name, cb) {
  if (name) {
    var url = 'https://geocoding-api.open-meteo.com/v1/search?count=1&language=ja&name=' +
              encodeURIComponent(name);
    httpGetJson(url, 10000, function(err, data) {
      if (err || !data.results || !data.results.length) {
        console.log('[WA] geocode fail: ' + (err || 'no_results'));
        cb('place_not_found');
        return;
      }
      var r = data.results[0];
      cb(null, { lat: r.latitude, lon: r.longitude, name: r.name });
    });
  } else {
    if (!navigator.geolocation) {
      cb('no_geolocation');
      return;
    }
    navigator.geolocation.getCurrentPosition(
      function(pos) {
        cb(null, { lat: pos.coords.latitude, lon: pos.coords.longitude, name: '現在地' });
      },
      function(err) {
        console.log('[WA] geolocation fail: ' + JSON.stringify(err));
        cb('geolocation_failed');
      },
      { timeout: 10000, maximumAge: 600000 }
    );
  }
}

// get_weather ツール本体。結果は tool メッセージ用の JSON 文字列で返す
function getWeather(args, cb) {
  resolveLocation(args.location, function(err, loc) {
    if (err) {
      cb(JSON.stringify({ error: err }));
      return;
    }
    var date = args.date || localDateStr(new Date());
    var url = 'https://api.open-meteo.com/v1/forecast' +
      '?latitude=' + loc.lat + '&longitude=' + loc.lon +
      '&daily=weather_code,temperature_2m_max,temperature_2m_min,' +
      'precipitation_probability_max,wind_speed_10m_max' +
      '&timezone=auto&start_date=' + date + '&end_date=' + date;
    httpGetJson(url, 10000, function(werr, data) {
      if (werr || !data.daily || !data.daily.time || !data.daily.time.length) {
        console.log('[WA] weather fail: ' + (werr || 'no_daily'));
        cb(JSON.stringify({ error: 'weather_unavailable', detail: werr || 'no_data' }));
        return;
      }
      cb(JSON.stringify({
        place: loc.name,
        date: data.daily.time[0],
        weather: wmoToText(data.daily.weather_code[0]),
        temp_max_c: data.daily.temperature_2m_max[0],
        temp_min_c: data.daily.temperature_2m_min[0],
        precip_prob_pct: data.daily.precipitation_probability_max[0],
        wind_max_kmh: data.daily.wind_speed_10m_max[0]
      }));
    });
  });
}

// ウォッチにタイマー/SW を頼み、セットできたかの返事を待つ（ADR-057）。
// cb(state, 秒): state は 'ok' | 'full'（すでに 1 件ある） | 'fail'（予約できない） | 'none'（返事がない）
var TOOL_RESULT_WAIT_MS = 3000;  // 送り直し（0.5 秒後に 1 回）より長くする
var toolRequest = 0;
var toolWaiting = {};            // 番号 -> 返事を受け取る関数

function askWatch(dict, label, cb) {
  var id = ++toolRequest;
  var timer = setTimeout(function() { done('none'); }, TOOL_RESULT_WAIT_MS);
  function done(state, seconds) {
    if (!toolWaiting[id]) return;  // 遅れて届いた
    delete toolWaiting[id];
    clearTimeout(timer);
    cb(state, seconds);
  }
  toolWaiting[id] = done;
  dict[KEY_TOOL_RESULT] = id;
  sendWithRetry(dict, label, function() { done('none'); });
}

function handleToolResult(text) {
  var parts = String(text).split(':');
  if (toolWaiting[parts[0]]) toolWaiting[parts[0]](parts[1], parseInt(parts[2], 10));
}

// セットできなかったときに、モデルへ返す理由。kind は 'timer' か 'stopwatch'
function notSet(kind, state) {
  var reason = {
    full: 'The watch already has a ' + kind + ' and can hold only one. The existing one is unchanged. ' +
      'Tell the user it was not set, and to reset the current one on the watch first.',
    fail: 'The watch could not schedule it. Tell the user it was not set.',
    none: 'The watch did not confirm. Tell the user you could not confirm it, and to check the watch.'
  }[state];
  return JSON.stringify({ error: 'not_set', detail: reason || state });
}

function setTimerOnWatch(args, cb) {
  var secs = parseInt(args.duration_seconds, 10);
  if (!secs || secs <= 0) {
    cb(JSON.stringify({ error: 'invalid_duration' }));
    return;
  }
  var dict = {};
  dict[KEY_TIMER_SET] = secs;
  dict[KEY_TIMER_LABEL] = args.label ? String(args.label) : '';
  askWatch(dict, 'timer_set', function(state, actual) {
    // 30 秒より短い依頼は、ウォッチが 30 秒に延ばす。実際の長さを返す
    cb(state === 'ok' ? JSON.stringify({ status: 'scheduled', duration_seconds: actual || secs })
                      : notSet('timer', state));
  });
}

function startStopwatchOnWatch(args, cb) {
  var dict = {};
  dict[KEY_STOPWATCH_START] = 1;
  dict[KEY_TIMER_LABEL] = args.label ? String(args.label) : '';
  askWatch(dict, 'stopwatch_start', function(state) {
    cb(state === 'ok' ? JSON.stringify({ status: 'started' }) : notSet('stopwatch', state));
  });
}

// モデルが頼んだツールをすべて実行し、結果を添えて再問い合わせする
function executeToolCalls(question, calls, apiKey, extraItems, round, searchesLeft) {
  var results = [];
  var pending = calls.length;

  function finish(idx, content) {
    results[idx] = { type: 'function_call_output', call_id: calls[idx].call_id, output: content };
    pending--;
    if (pending === 0) {
      runResponse(question, apiKey, extraItems.concat(results), round + 1, searchesLeft);
    }
  }

  for (var i = 0; i < calls.length; i++) {
    (function(idx) {
      var fn = calls[idx];
      console.log('[WA] tool call: ' + fn.name + ' args=' + fn.arguments);
      var args = {};
      try { args = JSON.parse(fn.arguments || '{}'); } catch (e) {}
      if (fn.name === 'get_weather') {
        getWeather(args, function(content) { finish(idx, content); });
      } else if (fn.name === 'set_timer') {
        setTimerOnWatch(args, function(content) { finish(idx, content); });
      } else if (fn.name === 'start_stopwatch') {
        startStopwatchOnWatch(args, function(content) { finish(idx, content); });
      } else {
        finish(idx, JSON.stringify({ error: 'unknown_tool' }));
      }
    })(i);
  }
}

// system 指示。相対日付（明日・週末等）解決用に今日の日付を注入する。
function buildInstructions() {
  var now = new Date();
  var days = ['Sun', 'Mon', 'Tue', 'Wed', 'Thu', 'Fri', 'Sat'];
  return conversationHistory[0].content +
    ' Today is ' + localDateStr(now) + ' (' + days[now.getDay()] + ').';
}

// 応答の output を、回答の文・出典の URL・ツールの呼び出し・検索した回数に分ける
function readOutput(output) {
  var result = { text: '', phase: undefined, urls: [], calls: [], replay: [], searches: 0 };
  var texts = [];
  for (var i = 0; i < output.length; i++) {
    var item = output[i];
    if (item.type === 'web_search_call') {
      result.searches++;
      continue;  // store: false では、検索の記録を送り返すと「見つからない」と断られる（ADR-054）
    }
    result.replay.push(item);
    if (item.type === 'function_call') result.calls.push(item);
    if (item.type !== 'message' || item.phase === 'commentary') continue;  // commentary は途中の独り言
    if (item.phase) result.phase = item.phase;
    for (var j = 0; j < item.content.length; j++) {
      var part = item.content[j];
      if (part.type === 'refusal') texts.push(part.refusal);
      if (part.type !== 'output_text') continue;
      texts.push(part.text);
      var notes = part.annotations || [];
      for (var k = 0; k < notes.length; k++) {
        if (notes[k].type === 'url_citation') result.urls.push(notes[k].url);
      }
    }
  }
  result.text = texts.join('\n');
  return result;
}

// 答えを待っている質問（conversationHistory の要素）。なければ null。
// ウォッチで待つのをやめたり、次の質問が来たりしたら入れ替わるので、前の質問の続きはそこで止まる（ADR-059）
var pendingQuestion = null;

// 待っている質問をやめる。答えのない質問が会話に残ると、次の質問と一緒に答えようとする
function dropQuestion() {
  var idx = conversationHistory.indexOf(pendingQuestion);
  if (idx > 0) conversationHistory.splice(idx, 1);
  pendingQuestion = null;
}

function failQuestion(question, reason) {
  if (question !== pendingQuestion) return;
  dropQuestion();
  sendStatus('error:' + reason);
}

// conversationHistory + 今回のツール往復（extraItems）を送る。
// ツールの往復は履歴に残さない（トリムで呼び出しと結果のペアが壊れるのを防ぐ）。
function runResponse(question, apiKey, extraItems, round, searchesLeft) {
  if (question !== pendingQuestion) return;
  var request = {
    model: OPENAI_MODEL,
    reasoning: { effort: 'none' },  // 既定の medium は遅く、考えた分も上限に数えられる
    max_output_tokens: 800,         // 回答とその読み、検索の言葉、出典のリンク
    store: false,                   // 省くと、会話が OpenAI に 30 日以上残る
    instructions: buildInstructions(),
    input: conversationHistory.slice(1).concat(extraItems),
    tools: OPENAI_TOOLS
  };
  if (searchesLeft > 0) {
    request.tools = OPENAI_TOOLS.concat([WEB_SEARCH_TOOL]);
    request.max_tool_calls = searchesLeft;  // 数えるのは web検索だけで、自作のツールは入らない
  }
  var body = JSON.stringify(request);
  console.log('[WA] request body length: ' + body.length + ' round=' + round);

  var req = new XMLHttpRequest();
  req.open('POST', 'https://api.openai.com/v1/responses', true);
  req.setRequestHeader('Content-Type', 'application/json');
  req.setRequestHeader('Authorization', 'Bearer ' + apiKey);
  req.timeout = REQUEST_TIMEOUT_MS;

  req.onload = function() {
    console.log('[WA] onload status: ' + req.status);
    if (question !== pendingQuestion) return;
    console.log('[WA] response len=' + req.responseText.length);
    if (req.status === 200) {
      try {
        var data = JSON.parse(req.responseText);
        if (data.status === 'failed') {  // HTTP は 200 でも、中で失敗していることがある
          failQuestion(question, ((data.error && data.error.message) || 'failed').substring(0, 60));
          return;
        }
        var out = readOutput(data.output);
        if (out.searches) console.log('[WA] web searches: ' + out.searches);
        if (out.calls.length > 0) {
          if (round >= MAX_TOOL_ROUNDS) {
            console.log('[WA] tool round limit exceeded');
            failQuestion(question, '答えがまとまりませんでした');
            return;
          }
          executeToolCalls(question, out.calls, apiKey, extraItems.concat(out.replay), round, searchesLeft - out.searches);
          return;
        }
        var answer = stripLinks(out.text);
        var parts = splitReading(answer);
        console.log('[WA] reply len=' + parts.text.length + ' reading len=' + parts.reading.length);
        if (!parts.text) {
          failQuestion(question, '答えが空でした');
          return;
        }
        // 履歴には「よみ:」の行も残す（モデルが前の回答を見て読みの行を省くようにならないよう）
        pendingQuestion = null;
        addToHistory('assistant', answer, out.phase);
        sendResponse(withSources(parts.text, out.urls), parts.reading);
      } catch (err) {
        console.log('[WA] parse error: ' + err);
        failQuestion(question, '答えを読めませんでした');
      }
    } else {
      // エラー内容の先頭をウォッチに表示
      var errMsg = 'HTTP ' + req.status;
      try {
        var errData = JSON.parse(req.responseText);
        if (errData.error && errData.error.message) {
          errMsg = errData.error.message.substring(0, 60);
        }
      } catch (e2) {}
      failQuestion(question, errMsg);
    }
  };

  req.ontimeout = function() {
    console.log('[WA] timeout');
    failQuestion(question, '時間切れです');
  };

  req.onerror = function() {
    console.log('[WA] onerror');
    failQuestion(question, 'インターネットにつながりません');
  };

  req.send(body);
}

// 自前の音声認識（ADR-051）。音声はウォッチのマイクから audiostream イベントで届く
function sttOwn() {
  return localStorage.getItem(STT_SETTING) === '1';
}

// ウォッチが覚えておく設定。起動時と、設定を保存したときに送る
function sendSettings() {
  var dict = {};
  dict[KEY_STT] = sttOwn() ? 1 : 0;
  dict[KEY_APPS] = openApp.forWatch(chosenApps());
  sendWithRetry(dict, 'settings');
}

function chosenApps() {
  return openApp.chosen(localStorage.getItem(APPS_SETTING) || '[]');
}

function handleOpenApp(id) {
  openApp.open(Pebble, openApp.findUuid(chosenApps(), id), function(text) {
    var dict = {};
    dict[KEY_APP_STATUS] = text;
    sendWithRetry(dict, 'app status');
  });
}

function sendListen(msg) {
  var dict = {};
  dict[KEY_LISTEN] = msg;
  sendWithRetry(dict, 'listen ' + msg);
}

// ウォッチの画面に出す理由。ほかは 'http 500' のようにそのまま出す
var STT_ERRORS = {
  nokey: 'APIキーが未設定',
  key: 'APIキーが無効',
  network: '通信エラー',
  timeout: '時間切れ',
  noaudio: '音声なし'
};

var listener = stt.createListener({
  getKey: function() { return localStorage.getItem('openai_api_key'); },
  getWords: function() { return stt.cleanWords(localStorage.getItem(STT_WORDS_SETTING)); },
  onEnd: function() { sendListen('end'); },
  onText: function(text) {
    var dict = {};
    dict[KEY_HEARD] = text;
    sendWithRetry(dict, 'heard');
  },
  onFail: function(reason) {
    sendListen(reason === 'nospeech' ? 'nospeech' : 'err:' + (STT_ERRORS[reason] || reason));
  }
});

Pebble.addEventListener('audiostreamstart', function() { listener.start(); });
Pebble.addEventListener('audiostream', function(e) { listener.audio(e.data); });
Pebble.addEventListener('audiostreamstop', function() { listener.streamStopped(); });

function handleQuery(text) {
  console.log('[WA] handleQuery len=' + text.length);

  dropQuestion();  // 前の質問の答えは、もう待っていない
  var apiKey = localStorage.getItem('openai_api_key');
  console.log('[WA] ls_key=' + (apiKey ? apiKey.substring(0, 7) + '...' : 'null'));
  if (!apiKey) {
    sendStatus('error:APIキーが未設定です');
    return;
  }
  console.log('[WA] using key prefix: ' + apiKey.substring(0, 7));

  addToHistory('user', text);
  pendingQuestion = conversationHistory[conversationHistory.length - 1];
  runResponse(pendingQuestion, apiKey, [], 0, MAX_WEB_SEARCHES);
}

Pebble.addEventListener('ready', function() {
  var stored = localStorage.getItem('openai_api_key');
  console.log('[WA] ready. ls_key=' + (stored ? stored.substring(0, 7) + '...(len=' + stored.length + ')' : 'null'));
  sendSettings();
  // 読み上げがオンなら、最初の回答より前にモデルを用意しておく（起動直後の通信と重ならないよう少し待つ）
  if (speakEnabled()) {
    setTimeout(function() { awaTts.prepare(); }, 3000);
  }
});

Pebble.addEventListener('appmessage', function(e) {
  var payload = e.payload;
  console.log('[WA] appmessage keys=' + Object.keys(payload).join(','));

  var query   = payload[KEY_QUERY]   !== undefined ? payload[KEY_QUERY]   : payload.KEY_QUERY;
  var command = payload[KEY_COMMAND] !== undefined ? payload[KEY_COMMAND] : payload.KEY_COMMAND;
  var speak   = payloadValue(payload, KEY_SPEAK, 'KEY_SPEAK');
  var credit  = payloadValue(payload, KEY_PCM_CREDIT, 'KEY_PCM_CREDIT');
  var rx      = payloadValue(payload, KEY_PCM_RX, 'KEY_PCM_RX');
  var toolResult = payloadValue(payload, KEY_TOOL_RESULT, 'KEY_TOOL_RESULT');

  if (speak !== undefined) {
    handleSpeak(speak, payloadValue(payload, KEY_PCM_CHUNK_MAX, 'KEY_PCM_CHUNK_MAX'), credit,
      payloadValue(payload, KEY_SPEAK_TEXT, 'KEY_SPEAK_TEXT'),
      payloadValue(payload, KEY_SPEAK_SPEED, 'KEY_SPEAK_SPEED'));
  } else {
    // 受領を先に。ウォッチは 1 通に受領とクレジットをまとめて送ることがある（ADR-042）
    if (rx !== undefined) pcmSender.receipt(rx);
    if (credit !== undefined) pcmSender.addCredit(credit);
  }

  if (command === 'speak_stop') {
    stopSpeak();
  }

  if (command === 'ask_cancel') dropQuestion();
  if (command === 'listen_cancel') listener.cancel();
  if (command === 'listen_end') listener.end();
  if (command === 'listen_retry') listener.retry();

  if (/^open_app:/.test(command)) handleOpenApp(command.substring(9));

  if (toolResult !== undefined) handleToolResult(toolResult);

  if (query !== undefined) {
    handleQuery(String(query));
  }

  if (command === 'reset') {
    conversationHistory = [conversationHistory[0]];
    sendStatus('reset_ok');
  }

});

var configOpening = false;  // アプリの一覧を待っている間に、もう一度押された分は無視する

// 一覧が読めなくても、必ず 1 回 openURL する（Pebble アプリは 10 秒しか待たない）
Pebble.addEventListener('showConfiguration', function() {
  console.log('[WA] showConfiguration fired');
  if (configOpening) return;
  configOpening = true;
  openApp.list(Pebble, APP_LIST_WAIT_MS, function(state, apps) {
    configOpening = false;
    openConfig(state, apps);
  });
});

function openConfig(state, apps) {
  // キーそのものは URL に載せない（設定ページのサーバーに届くため）。設定済みかどうかだけ渡す
  var hasKey = !!localStorage.getItem('openai_api_key');
  var url = 'https://kukai.github.io/pebble-wrist-agent/config/' +
            '?v=12' +
            '&return_to=' + encodeURIComponent('pebblejs://close') +
            '&has_key=' + (hasKey ? '1' : '0') +
            '&speak=' + (speakEnabled() ? '1' : '0') +
            '&stt=' + (sttOwn() ? '1' : '0') +
            // 名前の一覧とアプリの一覧は # の後ろに置く（# より後ろは設定ページのサーバーに送られない）
            '#words=' + encodeURIComponent(localStorage.getItem(STT_WORDS_SETTING) || '') +
            '&apps=' + encodeURIComponent(JSON.stringify({ state: state, on: chosenApps(), all: apps }));
  console.log('[WA] openURL called');
  Pebble.openURL(url);
}

Pebble.addEventListener('webviewclosed', function(e) {
  console.log('[WA] webviewclosed len=' + (e.response ? e.response.length : 0));
  if (!e.response || e.response.length === 0) return;

  try {
    var raw = e.response.replace(/^#/, '');
    console.log('[WA] webviewclosed raw len=' + raw.length + ' prefix=' + raw.substring(0, 20));
    var config = JSON.parse(decodeURIComponent(raw));
    if (config.cancelled) { console.log('[WA] cancelled'); return; }
    if (config.speak !== undefined) {
      localStorage.setItem(SPEAK_SETTING, config.speak ? '1' : '0');
      console.log('[WA] speak ' + (config.speak ? 'on' : 'off'));
      if (config.speak) awaTts.prepare();
    }
    if (config.words !== undefined) {
      localStorage.setItem(STT_WORDS_SETTING, stt.cleanWords(config.words).join('\n'));
    }
    if (config.stt !== undefined) {
      localStorage.setItem(STT_SETTING, config.stt ? '1' : '0');
    }
    if (config.apps !== undefined) {
      localStorage.setItem(APPS_SETTING, JSON.stringify(openApp.chosen(config.apps)));
    }
    sendSettings();
    if (config.apiKey) {
      console.log('[WA] writing key prefix=' + config.apiKey.substring(0, 7));
      localStorage.setItem('openai_api_key', config.apiKey);
      var verify = localStorage.getItem('openai_api_key');
      console.log('[WA] verify read=' + (verify ? verify.substring(0, 7) + '...' : 'null'));
      if (verify === config.apiKey) {
        sendStatus('key_saved');
      } else {
        console.log('[WA] ls write FAILED');
        sendStatus('error:ls_write_fail');
      }
    }
  } catch (err) {
    console.log('[WA] webviewclosed parse err: ' + err);
    sendStatus('error:wvc_parse');
  }
});
