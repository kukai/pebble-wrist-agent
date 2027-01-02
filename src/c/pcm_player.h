// pcm_player: play PCM on the Pebble speaker from the phone (AppMessage) or from a resource.
//
// Brought over from a separate test app (Speaker Test).
// It owns a ring buffer, feeds speaker_stream_write() from a timer, starts the
// speaker once PCM_PLAYER_PREBUFFER_MS of audio is buffered, or the ring has no room
// for one more chunk (the speaker's own stream buffer is only 8 KB), and grants the phone credit as space frees up.
//
// The app keeps its own AppMessage handlers and forwards each received
// dictionary to pcm_player_handle_message(). Keys are passed in at init, so
// the app chooses them (MESSAGE_KEY_* or numeric appKeys).
#pragma once

#include <pebble.h>

#define PCM_PLAYER_RING_SIZE    (32 * 1024)  // 1 s at 16 kHz 16-bit (4 s at 8 kHz 8-bit); a static array over 64 KB breaks the app header (ADR-043)
#define PCM_PLAYER_PREBUFFER_MS 1000

typedef struct {
  uint32_t key_total;   // phone -> watch: uint32, bytes that will follow
  uint32_t key_chunk;   // phone -> watch: byte array
  uint32_t key_end;     // phone -> watch: any value, no more chunks
  uint32_t key_credit;  // watch -> phone: uint32, extra bytes the phone may send
  uint32_t key_rx;      // watch -> phone: uint32, bytes received so far (0 = not used)
  uint32_t chunk_max;   // most bytes of audio the phone puts in one message
  uint8_t volume;       // 0-100, scaled by the user's speaker volume setting
  void (*on_change)(void *ctx);  // state or numbers changed (UI refresh)
  void *ctx;
} PcmPlayerConfig;

typedef enum {
  PcmPlayerIdle = 0,
  PcmPlayerBuffering,  // waiting for PCM_PLAYER_PREBUFFER_MS of audio
  PcmPlayerPlaying,
  PcmPlayerDraining,   // all data handed to the speaker
} PcmPlayerState;

typedef struct {
  PcmPlayerState state;
  SpeakerPcmFormat format;
  bool muted;              // speaker muted or Quiet Time when playback started
  uint32_t total;          // bytes announced
  uint32_t received;       // bytes received
  uint32_t overflow;       // bytes dropped because the ring was full (0 with credit)
  uint32_t underruns;      // estimated times the speaker ran dry
  uint32_t t_start;        // ms, pcm_player_start_*()
  uint32_t t_first_byte;   // ms
  uint32_t t_last_byte;    // ms, 0 until the end
  uint32_t t_open;         // ms, speaker opened (first sound)
  int finish_reason;       // SpeakerFinishReason of the last run, -1 while none
  bool failed_open;        // speaker_stream_open() returned false
} PcmPlayerStats;

void pcm_player_init(const PcmPlayerConfig *config);
void pcm_player_deinit(void);

// Expect audio from the phone. The caller sends its own request message and
// includes pcm_player_initial_credit() in it under config->key_credit.
void pcm_player_start_remote(SpeakerPcmFormat format);
uint32_t pcm_player_initial_credit(void);

// Play a raw resource: 4-byte header "PCM" + SpeakerPcmFormat value, then data.
bool pcm_player_start_resource(uint32_t resource_id);

// Returns true if the dictionary held one of the audio keys.
bool pcm_player_handle_message(DictionaryIterator *iter);

// Call from the app's outbox-failed handler. Returns true if the failed message
// was a credit or receipt message; it is sent again on the next tick.
bool pcm_player_handle_outbox_failed(DictionaryIterator *iter);

void pcm_player_stop(void);

// 0-100. Applies at once if playing. The speaker multiplies it by the user's
// speaker volume setting, so an app can turn it down but not above that setting.
void pcm_player_set_volume(uint8_t volume);
uint8_t pcm_player_volume(void);
const PcmPlayerStats *pcm_player_stats(void);
uint32_t pcm_player_bytes_per_sec(SpeakerPcmFormat format);
uint32_t pcm_player_now_ms(void);
