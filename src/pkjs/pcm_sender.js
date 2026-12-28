// pcm_sender: send PCM bytes to the watch by AppMessage, with credit-based flow control.
// ES5 only. Brought over from a separate test app (Speaker Test).
//
// The watch (pcm_player.c) grants credit: an initial amount in its request and
// more as its ring buffer frees space. The sender never has more bytes in
// flight than the credit allows, and sends one message at a time.
//
//   var sender = createSender({ Total: 'Total', Chunk: 'Chunk', End: 'End', Stat: 'Stat' });
//   sender.start(bytes, { chunkMax: n, credit: n, stat: 'text', onDone: fn(stat), onError: fn(msg) });
//   sender.stream(firstBytes, opts); sender.append(bytes); ...; sender.end();   // pieces as they are made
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
    var kbps = Math.round(r.sentBytes / ms * 10) / 10;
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
    if (run !== r || r.sending || !r.started) return;
    while (r.queue.length && r.qOffset >= r.queue[0].length) {
      r.queue.shift();
      r.qOffset = 0;
    }
    if (!r.queue.length) {
      if (r.ended) finish(r);
      return;  // resumes in append() or end()
    }
    var piece = r.queue[0];
    var len = Math.min(r.chunkMax, piece.length - r.qOffset);
    if (r.credit < len) {
      r.waiting = true;  // resumes in addCredit()
      return;
    }
    r.waiting = false;
    r.sending = true;
    var dict = {};
    dict[keys.Chunk] = Array.prototype.slice.call(piece.subarray(r.qOffset, r.qOffset + len));
    Pebble.sendAppMessage(dict, function () {
      r.sending = false;
      r.qOffset += len;
      r.sentBytes += len;
      r.credit -= len;
      r.retries = 0;
      sendNext(r);
      if (r.onProgress && run === r) r.onProgress();
    }, function () {
      r.sending = false;
      if (run !== r) return;
      r.retries++;
      if (r.retries > MAX_RETRIES) {
        fail(r, 'chunk failed at ' + r.sentBytes);
        return;
      }
      setTimeout(function () { sendNext(r); }, RETRY_MS);
    });
  }

  // Opens a run. bytes (optional) is the first piece; more can follow with append() until end().
  function stream(bytes, opts) {
    var r = {
      queue: [],
      qOffset: 0,
      sentBytes: 0,
      ended: false,
      started: false,
      retries: 0,
      chunkMax: opts.chunkMax,
      credit: opts.credit,
      stat: opts.stat || '',
      onProgress: opts.onProgress,  // after each chunk is acknowledged
      onDone: opts.onDone,
      onError: opts.onError
    };
    if (bytes && bytes.length) r.queue.push(bytes);
    run = r;
    var dict = {};
    // The watch uses Total only for its statistics; for a stream it is the first piece's length.
    dict[keys.Total] = bytes ? bytes.length : 0;
    if (keys.Stat !== undefined && r.stat) dict[keys.Stat] = r.stat.substring(0, 90);
    Pebble.sendAppMessage(dict, function () {
      if (run !== r) return;
      r.t0 = now();
      r.started = true;
      sendNext(r);
    }, function () {
      fail(r, 'send Total failed');
    });
    return r;
  }

  return {
    start: function (bytes, opts) {
      var r = stream(bytes, opts);
      r.ended = true;
    },
    stream: function (bytes, opts) {
      stream(bytes, opts);
    },
    append: function (bytes) {
      if (!run || run.ended || !bytes || !bytes.length) return;
      run.queue.push(bytes);
      sendNext(run);
    },
    end: function () {
      if (!run) return;
      run.ended = true;
      sendNext(run);
    },
    addCredit: function (n) {
      if (!run) return;
      run.credit += n;
      if (run.waiting) sendNext(run);
      if (run && run.onProgress) run.onProgress();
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
