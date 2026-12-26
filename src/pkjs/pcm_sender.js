// pcm_sender: send PCM bytes to the watch by AppMessage, with credit-based flow control.
// ES5 only. Brought over from a separate test app (Speaker Test).
//
// The watch (pcm_player.c) grants credit: an initial amount in its request and
// more as its ring buffer frees space. The sender never has more bytes in
// flight than the credit allows, and sends one message at a time.
//
//   var sender = createSender({ Total: 'Total', Chunk: 'Chunk', End: 'End', Stat: 'Stat' });
//   sender.start(bytes, { chunkMax: n, credit: n, stat: 'text', onDone: fn(stat), onError: fn(msg) });
//   sender.addCredit(n);   // on each Credit message from the watch
//   sender.cancel();
//
// Keys are the names (messageKeys) or numbers (appKeys) the app uses.

var MAX_RETRIES = 3;
var RETRY_MS = 100;

function now() {
  return new Date().getTime();
}

function createSender(keys) {
  var run = null;

  function finish(r) {
    var ms = Math.max(1, now() - r.t0);
    var kbps = Math.round(r.bytes.length / ms * 10) / 10;
    var stat = (r.stat ? r.stat + ' | ' : '') + 'send ' + ms + 'ms ' + kbps + 'kB/s chunk ' + r.chunkMax;
    var dict = {};
    dict[keys.End] = 1;
    if (keys.Stat !== undefined) dict[keys.Stat] = stat.substring(0, 90);
    run = null;
    Pebble.sendAppMessage(dict);
    if (r.onDone) r.onDone(stat);
  }

  function fail(r, msg) {
    if (run === r) run = null;
    if (r.onError) r.onError(msg);
  }

  function sendNext(r) {
    if (run !== r || r.sending) return;
    var left = r.bytes.length - r.offset;
    if (left <= 0) {
      finish(r);
      return;
    }
    var len = Math.min(r.chunkMax, left);
    if (r.credit < len) {
      r.waiting = true;  // resumes in addCredit()
      return;
    }
    r.waiting = false;
    r.sending = true;
    var dict = {};
    dict[keys.Chunk] = Array.prototype.slice.call(r.bytes.subarray(r.offset, r.offset + len));
    Pebble.sendAppMessage(dict, function () {
      r.sending = false;
      r.offset += len;
      r.credit -= len;
      r.retries = 0;
      sendNext(r);
    }, function () {
      r.sending = false;
      if (run !== r) return;
      r.retries++;
      if (r.retries > MAX_RETRIES) {
        fail(r, 'chunk failed at ' + r.offset);
        return;
      }
      setTimeout(function () { sendNext(r); }, RETRY_MS);
    });
  }

  return {
    start: function (bytes, opts) {
      var r = {
        bytes: bytes,
        offset: 0,
        retries: 0,
        chunkMax: opts.chunkMax,
        credit: opts.credit,
        stat: opts.stat || '',
        onDone: opts.onDone,
        onError: opts.onError
      };
      run = r;
      var dict = {};
      dict[keys.Total] = bytes.length;
      if (keys.Stat !== undefined && r.stat) dict[keys.Stat] = r.stat.substring(0, 90);
      Pebble.sendAppMessage(dict, function () {
        if (run !== r) return;
        r.t0 = now();
        sendNext(r);
      }, function () {
        fail(r, 'send Total failed');
      });
    },
    addCredit: function (n) {
      if (!run) return;
      run.credit += n;
      if (run.waiting) sendNext(run);
    },
    cancel: function () {
      run = null;
    },
    busy: function () {
      return run !== null;
    }
  };
}

module.exports = { createSender: createSender };
