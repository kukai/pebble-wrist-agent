// pcm_sender: send PCM bytes to the watch by AppMessage, with credit-based flow control.
// ES5 only. Brought over from a separate test app (Speaker Test).
//
// The watch (pcm_player.c) grants credit: an initial amount in its request and
// more as its ring buffer frees space. Chunks go one at a time, each after the
// last is acked, and a nacked chunk is sent again, so the audio has no gaps.
//
//   var sender = createSender({ Total: 'Total', Chunk: 'Chunk', End: 'End', Stat: 'Stat' });
//   sender.start(bytes, { chunkMax: n, credit: n, stat: 'text', onDone: fn(stat), onError: fn(msg) });
//   sender.stream(firstBytes, opts); sender.append(bytes); ...; sender.end();   // pieces as they are made
//   sender.addCredit(n);   // on each Credit message from the watch
//   sender.receipt(n);     // on each receipt (bytes received so far) from the watch
//   sender.cancel();
//
// Keys are the names (messageKeys) or numbers (appKeys) the app uses.

function now() {
  return new Date().getTime();
}

function createSender(keys) {
  var run = null;

  function finish(r) {
    var ms = Math.max(1, now() - r.t0);
    var kbps = Math.round(r.queuedBytes / ms * 10) / 10;
    var stat = (r.stat ? r.stat + ' | ' : '') + 'queued ' + ms + 'ms ' + kbps + 'kB/s chunk ' + r.chunkMax +
      (r.nacks ? ' nack ' + r.nacks : '');
    var dict = {};
    dict[keys.End] = 1;
    if (keys.Stat !== undefined) dict[keys.Stat] = stat.substring(0, 90);
    r.finished = true;
    Pebble.sendAppMessage(dict);
    if (r.onDone) r.onDone(stat);
  }

  function noteAcked(r, n) {
    if (n > r.ackedBytes) r.ackedBytes = n;
  }

  // One chunk in flight at a time, in order: the next goes when the last is acked. A nack sends
  // the same chunk again (up to MAX_TRIES), so no audio is skipped and nothing arrives out of order.
  // Retries go out at once, not on a timer: timers may not fire while the app is in the background.
  var MAX_TRIES = 4;

  function pump(r) {
    if (run !== r || r.finished || r.inFlight) return;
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
    if (r.credit < len) return;  // resumes in addCredit()
    var dict = {};
    dict[keys.Chunk] = Array.prototype.slice.call(piece.subarray(r.qOffset, r.qOffset + len));
    if (!r.totalSent) {
      // The watch uses Total only for its statistics; for a stream it is the first piece's length.
      dict[keys.Total] = r.firstLength;
      if (keys.Stat !== undefined && r.stat) dict[keys.Stat] = r.stat.substring(0, 90);
    }
    r.inFlight = true;
    send(r, dict, len, 1);
  }

  function send(r, dict, len, tries) {
    Pebble.sendAppMessage(dict, function () {
      if (run !== r) return;
      r.inFlight = false;
      r.totalSent = true;
      r.qOffset += len;
      r.credit -= len;
      r.queuedBytes += len;
      noteAcked(r, r.queuedBytes);
      pump(r);
    }, function () {
      if (run !== r) return;
      r.nacks++;
      if (tries < MAX_TRIES) {
        send(r, dict, len, tries + 1);
        return;
      }
      r.inFlight = false;
      if (r.onError) r.onError('chunk failed at ' + r.queuedBytes);
      run = null;
    });
  }

  // Opens a run. bytes (optional) is the first piece; more can follow with append() until end().
  function stream(bytes, opts) {
    var r = {
      queue: [],
      qOffset: 0,
      queuedBytes: 0,
      ackedBytes: 0,
      totalBytes: bytes ? bytes.length : 0,
      firstLength: bytes ? bytes.length : 0,
      totalSent: false,
      nacks: 0,
      inFlight: false,
      ended: false,
      finished: false,
      t0: now(),
      chunkMax: opts.chunkMax,
      credit: opts.credit,
      stat: opts.stat || '',
      onDone: opts.onDone,
      onError: opts.onError
    };
    if (bytes && bytes.length) r.queue.push(bytes);
    run = r;
    pump(r);
    return r;
  }

  return {
    start: function (bytes, opts) {
      var r = stream(bytes, opts);
      r.ended = true;
      pump(r);
    },
    stream: function (bytes, opts) {
      stream(bytes, opts);
    },
    append: function (bytes) {
      if (!run || run.ended || !bytes || !bytes.length) return;
      run.queue.push(bytes);
      run.totalBytes += bytes.length;
      pump(run);
    },
    end: function () {
      if (!run || run.ended) return;
      run.ended = true;
      pump(run);
    },
    // The watch's receipt: n is the bytes it has received in this run (diagnostics only).
    receipt: function (n) {
      if (run) noteAcked(run, n);
    },
    addCredit: function (n) {
      if (!run) return;
      run.credit += n;
      pump(run);
    },
    cancel: function () {
      run = null;
    },
    busy: function () {
      return run !== null && !run.finished;
    },
    // Bytes the watch has confirmed, and bytes made so far.
    acked: function () {
      return run ? run.ackedBytes : 0;
    },
    total: function () {
      return run ? run.totalBytes : 0;
    }
  };
}

module.exports = { createSender: createSender };
