// tts_client: ask the user's iOS app for speech as raw PCM.
// ES5 only. The HTTP contract (GET /v1/watch-tts on 127.0.0.1:50510) is in SPECS.md section 12.
//
//   fetchSpeech({ server, text, voice, format }, function (err, bytes, info) { ... });
//
// format is the SpeakerPcmFormat value (0-3). info has http and synth times in ms.

// Indexed by SpeakerPcmFormat (bit0 = 16 kHz, bit1 = 16-bit).
var FORMAT_NAMES = ['s8_8k', 's8_16k', 's16_8k', 's16_16k'];
var DEFAULT_SERVER = 'http://127.0.0.1:50510';
var TIMEOUT_MS = 30000;

function now() {
  return new Date().getTime();
}

function header(xhr, name) {
  try {
    return xhr.getResponseHeader(name) || '';
  } catch (e) {
    return '';
  }
}

function fetchSpeech(opts, callback) {
  var server = opts.server || DEFAULT_SERVER;
  var url = server + '/v1/watch-tts?format=' + FORMAT_NAMES[opts.format] +
    (opts.voice ? '&voice=' + encodeURIComponent(opts.voice) : '') +
    '&text=' + encodeURIComponent(opts.text);
  var xhr = new XMLHttpRequest();
  var t0 = now();
  var done = false;
  function end(err, bytes, info) {
    if (done) return;
    done = true;
    callback(err, bytes, info);
  }
  xhr.open('GET', url, true);
  xhr.responseType = 'arraybuffer';
  xhr.timeout = TIMEOUT_MS;
  xhr.onload = function () {
    if (xhr.status !== 200) {
      end('http ' + xhr.status);
      return;
    }
    end(null, new Uint8Array(xhr.response), {
      httpMs: now() - t0,
      synthMs: header(xhr, 'X-Synth-Ms'),
      convertMs: header(xhr, 'X-Convert-Ms')
    });
  };
  xhr.onerror = function () { end('app not reachable'); };
  xhr.ontimeout = function () { end('app timeout'); };
  xhr.send();
}

module.exports = { fetchSpeech: fetchSpeech, FORMAT_NAMES: FORMAT_NAMES };
