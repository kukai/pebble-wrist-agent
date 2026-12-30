// speech_text: turn an answer into short pieces to speak, and audio into the watch's PCM format.
// ES5 only.
//
//   speechText.stripEmoji(text);           // remove emoji and pictographs (ADR-040)
//   speechText.spoken(text);               // units and symbols written the way they are spoken
//   speechText.sentences(text);            // split into short pieces to synthesize one by one
//   speechText.toPcm(audio, rate, format); // Float32Array -> Uint8Array in SpeakerPcmFormat `format`

var PIECE_MAX = 40;      // characters per synthesized piece (about 5 s of speech)

// Emoji and pictographs: the watch font shows them as boxes and awa-tts cannot read them (ADR-040).
// ES5 has no /u flag, so match the surrogate pairs and the BMP symbol blocks by hand.
var PICTO_RE = /(?:\ud83c[\udc00-\udfff]|\ud83d[\udc00-\udfff]|\ud83e[\udc00-\udfff]|[\u2600-\u27bf\u2b00-\u2bff\u2300-\u23ff\ufe0e\ufe0f\u200d\u20e3])/g;

function stripEmoji(text) {
  return String(text).replace(PICTO_RE, '').replace(/[ \t]{2,}/g, ' ').replace(/^[ \t]+/gm, '');
}

// Units and symbols written the way they are spoken (ADR-040).
function spoken(text) {
  return String(text)
    .replace(/(\d)\s*[\u301c\uff5e~]\s*(-?\d)/g, '$1から$2')
    .replace(/\u2103|\u00b0\s*C|\u00b0/g, '度')
    .replace(/[%\uff05]/g, 'パーセント')
    .replace(/(\d)\s*mm\b/g, '$1ミリ')
    .replace(/(\d)\s*m\/s\b/g, '$1メートル')
    .replace(/(\d)\s*km\/h\b/g, '$1キロ')
    .replace(/[\u301c\uff5e]/g, '、');
}

// Markdown marks and URLs are not read aloud.
function clean(text) {
  return spoken(stripEmoji(text))
    .replace(/https?:\/\/\S+/g, '')
    .replace(/^[ \t]*(?:[\u30fb\u2022][ \t]*|-[ \t]+|\d+[.)][ \t]+)/gm, '')
    .replace(/[*_`#>|~]/g, '')
    .replace(/[ \t]+/g, ' ');
}

// Split at the end of each sentence or line, then cut long sentences at a comma or space.
function sentences(text) {
  // 区切りの記号は文の終わりに残す（awa-tts は 。と ？ で文末の下がり・上がりを付ける）
  var parts = clean(text).split(/((?:[\u3002\uff01\uff1f!?]+|\.(?=\s)|\n)+)/);
  var out = [];
  for (var i = 0; i < parts.length; i += 2) {
    var end = (parts[i + 1] || '').replace(/[\s.]/g, '').slice(-1);
    var s = parts[i].replace(/^\s+|\s+$/g, '');
    if (s.length) s += end;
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

// Float32 audio at srcRate -> SpeakerPcmFormat (bit0: 16 kHz, bit1: 16-bit), linear resampling, peak about -1 dBFS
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

module.exports = {
  stripEmoji: stripEmoji,
  spoken: spoken,
  sentences: sentences,
  toPcm: toPcm
};
