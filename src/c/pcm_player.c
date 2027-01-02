#include "pcm_player.h"

#define FEED_INTERVAL_MS 20
#define CREDIT_STEP      4096
#define CLIP_HEADER_SIZE 4

#ifndef SPEAKER_MAX_STREAM_WRITE
#define SPEAKER_MAX_STREAM_WRITE 8192  // PebbleOS services/speaker/limits.h
#endif

typedef enum { SRC_NONE = 0, SRC_RESOURCE, SRC_REMOTE } Source;

static PcmPlayerConfig s_cfg;
static PcmPlayerStats s_stats;

static uint8_t s_ring[PCM_PLAYER_RING_SIZE];
static uint32_t s_head, s_tail, s_count;

static Source s_source;
static bool s_input_done, s_opened, s_closing;
static bool s_expect_stop;            // we called speaker_stop(); ignore its Stopped callback
static uint32_t s_written;            // bytes handed to the speaker
static uint32_t s_silence_bytes;      // estimated silence the speaker inserted
static bool s_in_underrun;
static uint32_t s_freed_since_credit;
static bool s_rx_pending;             // a receipt (bytes received so far) is owed to the phone
static AppTimer *s_timer;
static ResHandle s_res;
static uint32_t s_res_offset, s_res_size;

uint32_t pcm_player_now_ms(void) {
  time_t sec;
  uint16_t ms;
  time_ms(&sec, &ms);
  return (uint32_t)sec * 1000u + ms;
}

uint32_t pcm_player_bytes_per_sec(SpeakerPcmFormat fmt) {
  uint32_t rate = (fmt & 1) ? 16000 : 8000;
  uint32_t width = (fmt & 2) ? 2 : 1;
  return rate * width;
}

uint32_t pcm_player_initial_credit(void) { return PCM_PLAYER_RING_SIZE; }

const PcmPlayerStats *pcm_player_stats(void) { return &s_stats; }

static void notify(void) {
  if (s_cfg.on_change) s_cfg.on_change(s_cfg.ctx);
}

// ---- ring buffer ----

static uint32_t ring_free(void) { return PCM_PLAYER_RING_SIZE - s_count; }

static uint32_t ring_write(const uint8_t *data, uint32_t len) {
  uint32_t n = len < ring_free() ? len : ring_free();
  uint32_t first = PCM_PLAYER_RING_SIZE - s_head;
  if (first > n) first = n;
  memcpy(&s_ring[s_head], data, first);
  memcpy(&s_ring[0], data + first, n - first);
  s_head = (s_head + n) % PCM_PLAYER_RING_SIZE;
  s_count += n;
  return n;
}

static uint32_t ring_contiguous(void) {
  uint32_t until_end = PCM_PLAYER_RING_SIZE - s_tail;
  return s_count < until_end ? s_count : until_end;
}

static void ring_consume(uint32_t n) {
  s_tail = (s_tail + n) % PCM_PLAYER_RING_SIZE;
  s_count -= n;
  s_freed_since_credit += n;
}

// ---- playback ----

// Credit and the receipt go in one message. The receipt (bytes received so far) was added
// so the phone could send without waiting for its ack (ADR-042); the phone now sends one chunk
// per ack and only records the receipt (ADR-044).
static void send_credit(bool force) {
  if (s_source != SRC_REMOTE || s_input_done) return;
  bool credit = force || s_freed_since_credit >= CREDIT_STEP;
  bool rx = s_rx_pending && s_cfg.key_rx;
  if (!credit && !rx) return;
  DictionaryIterator *it;
  if (app_message_outbox_begin(&it) != APP_MSG_OK) return;  // busy: try on the next tick
  if (credit) dict_write_uint32(it, s_cfg.key_credit, s_freed_since_credit);
  if (rx) dict_write_uint32(it, s_cfg.key_rx, s_stats.received);
  if (app_message_outbox_send() == APP_MSG_OK) {
    if (credit) s_freed_since_credit = 0;
    s_rx_pending = false;
  }
}

static void halt(void) {
  if (s_timer) {
    app_timer_cancel(s_timer);
    s_timer = NULL;
  }
  if (s_opened) {
    s_expect_stop = true;
    speaker_stop();
  }
  s_opened = false;
  s_closing = false;
  s_source = SRC_NONE;
  s_stats.state = PcmPlayerIdle;
}

void pcm_player_set_volume(uint8_t volume) {
  if (volume > 100) volume = 100;
  s_cfg.volume = volume;
  if (s_opened) speaker_set_volume(volume);
}

uint8_t pcm_player_volume(void) { return s_cfg.volume; }

void pcm_player_stop(void) {
  halt();
  notify();
}

static void fill_from_resource(void) {
  while (!s_input_done && ring_free() >= 512) {
    uint32_t space = PCM_PLAYER_RING_SIZE - s_head;
    if (space > ring_free()) space = ring_free();
    uint32_t left = s_res_size - s_res_offset;
    uint32_t n = space < left ? space : left;
    size_t got = n ? resource_load_byte_range(s_res, s_res_offset, &s_ring[s_head], n) : 0;
    s_head = (s_head + got) % PCM_PLAYER_RING_SIZE;
    s_count += got;
    s_res_offset += got;
    s_stats.received += got;
    if (got < n || n == 0) {
      s_input_done = true;
      s_stats.t_last_byte = pcm_player_now_ms();
    }
  }
}

// Estimate whether the speaker ran dry: compare what was handed over with
// how much should have played since the stream opened.
static void check_underrun(uint32_t now) {
  if (!s_opened || s_closing) return;
  uint32_t played = (uint32_t)((uint64_t)(now - s_stats.t_open) * pcm_player_bytes_per_sec(s_stats.format) / 1000u);
  uint32_t supplied = s_written + s_silence_bytes;
  if (played > supplied) {
    s_silence_bytes += played - supplied;
    if (!s_in_underrun) {
      s_stats.underruns++;
      s_in_underrun = true;
    }
  } else {
    s_in_underrun = false;
  }
}

static void feed(void *ctx) {
  s_timer = NULL;
  uint32_t now = pcm_player_now_ms();

  if (s_source == SRC_RESOURCE) fill_from_resource();

  if (!s_opened && s_source != SRC_NONE && s_input_done && s_count == 0) {
    // The phone ended the run without audio (no speech server, an error).
    halt();
    notify();
    return;
  }

  if (!s_opened && s_source != SRC_NONE) {
    uint32_t need = pcm_player_bytes_per_sec(s_stats.format) * PCM_PLAYER_PREBUFFER_MS / 1000u;
    // The phone sends a chunk only when all of it fits, and the end of a sentence makes a short
    // chunk, so the ring can stop filling just below `need`. Nothing more comes until it is played.
    bool full = s_source == SRC_REMOTE && ring_free() < s_cfg.chunk_max;
    if (s_count >= need || full || (s_input_done && s_count > 0)) {
      if (!speaker_stream_open(s_stats.format, s_cfg.volume)) {
        s_stats.failed_open = true;
        pcm_player_stop();
        return;
      }
      s_opened = true;
      s_stats.t_open = now;
      s_stats.muted = speaker_is_muted();
      s_stats.state = PcmPlayerPlaying;
    }
  }

  if (s_opened && !s_closing) {
    while (s_count > 0) {
      uint32_t len = ring_contiguous();
      if (len > SPEAKER_MAX_STREAM_WRITE) len = SPEAKER_MAX_STREAM_WRITE;
      if (s_stats.format & 2) len &= ~1u;
      if (len == 0) break;
      uint32_t accepted = speaker_stream_write(&s_ring[s_tail], len);
      ring_consume(accepted);
      s_written += accepted;
      if (accepted < len) break;
    }
    check_underrun(now);
    if (s_count == 0 && s_input_done) {
      speaker_stream_close();
      s_closing = true;
      s_stats.state = PcmPlayerDraining;
    }
  }

  send_credit(false);
  notify();
  if (s_source != SRC_NONE && !s_closing) {
    s_timer = app_timer_register(FEED_INTERVAL_MS, feed, NULL);
  }
}

static void reset_run(Source src, SpeakerPcmFormat fmt) {
  halt();
  s_head = s_tail = s_count = 0;
  s_freed_since_credit = 0;
  s_rx_pending = false;
  s_input_done = false;
  s_written = s_silence_bytes = 0;
  s_in_underrun = false;
  memset(&s_stats, 0, sizeof(s_stats));
  s_stats.finish_reason = -1;
  s_stats.format = fmt;
  s_stats.state = PcmPlayerBuffering;
  s_stats.t_start = pcm_player_now_ms();
  s_source = src;
}

void pcm_player_start_remote(SpeakerPcmFormat format) {
  reset_run(SRC_REMOTE, format);
  s_timer = app_timer_register(FEED_INTERVAL_MS, feed, NULL);
  notify();
}

bool pcm_player_start_resource(uint32_t resource_id) {
  ResHandle res = resource_get_handle(resource_id);
  size_t size = resource_size(res);
  uint8_t header[CLIP_HEADER_SIZE];
  if (size <= CLIP_HEADER_SIZE ||
      resource_load_byte_range(res, 0, header, CLIP_HEADER_SIZE) != CLIP_HEADER_SIZE ||
      header[0] != 'P' || header[1] != 'C' || header[2] != 'M' || header[3] >= SpeakerPcmFormatCount) {
    return false;
  }
  reset_run(SRC_RESOURCE, (SpeakerPcmFormat)header[3]);
  s_res = res;
  s_res_offset = CLIP_HEADER_SIZE;
  s_res_size = size;
  s_stats.total = size - CLIP_HEADER_SIZE;
  s_stats.t_first_byte = s_stats.t_start;
  feed(NULL);
  return true;
}

bool pcm_player_handle_message(DictionaryIterator *iter) {
  Tuple *total = dict_find(iter, s_cfg.key_total);
  Tuple *chunk = dict_find(iter, s_cfg.key_chunk);
  Tuple *end = dict_find(iter, s_cfg.key_end);
  if (!total && !chunk && !end) return false;
  if (s_source != SRC_REMOTE) return true;  // stale data from a stopped run
  if (total) s_stats.total = total->value->uint32;
  if (chunk) {
    if (!s_stats.t_first_byte) s_stats.t_first_byte = pcm_player_now_ms();
    uint32_t n = ring_write(chunk->value->data, chunk->length);
    s_stats.received += chunk->length;
    s_stats.overflow += chunk->length - n;
    s_rx_pending = true;
  }
  if (end) {
    s_input_done = true;
    s_stats.t_last_byte = pcm_player_now_ms();
  }
  if (chunk) send_credit(false);  // receipt now; if the outbox is busy, the next tick sends it
  return true;
}

bool pcm_player_handle_outbox_failed(DictionaryIterator *iter) {
  Tuple *credit = dict_find(iter, s_cfg.key_credit);
  Tuple *rx = s_cfg.key_rx ? dict_find(iter, s_cfg.key_rx) : NULL;
  if (!credit && !rx) return false;
  if (s_source == SRC_REMOTE) {
    if (credit) s_freed_since_credit += credit->value->uint32;
    if (rx) s_rx_pending = true;
  }
  return true;
}

static void finished(SpeakerFinishReason reason, void *ctx) {
  if (reason == SpeakerFinishReasonStopped && s_expect_stop) {
    s_expect_stop = false;
    return;
  }
  if (s_timer) {
    app_timer_cancel(s_timer);
    s_timer = NULL;
  }
  s_opened = false;
  s_closing = false;
  s_source = SRC_NONE;
  s_stats.state = PcmPlayerIdle;
  s_stats.finish_reason = (int)reason;
  notify();
}

void pcm_player_init(const PcmPlayerConfig *config) {
  s_cfg = *config;
  memset(&s_stats, 0, sizeof(s_stats));
  s_stats.finish_reason = -1;
  speaker_set_finish_callback(finished, NULL);
}

void pcm_player_deinit(void) {
  halt();
  speaker_set_finish_callback(NULL, NULL);
}
