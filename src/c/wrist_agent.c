#include <pebble.h>
#include "pcm_player.h"

// ---------------------------------------------------------------------------
// AppMessage key constants (must match appinfo.json appKeys)
// ---------------------------------------------------------------------------
#define KEY_QUERY           0
#define KEY_RESPONSE        1
#define KEY_STATUS          2
#define KEY_COMMAND         3
#define KEY_TIMER_SET       4
#define KEY_TIMER_LABEL     5
#define KEY_STOPWATCH_START 6
// 回答の読み上げ（ADR-036）
#define KEY_SPEAK           7   // watch -> phone: SpeakerPcmFormat。最新の回答の音声を求める
#define KEY_PCM_CHUNK_MAX   8   // watch -> phone: 1 メッセージに載せる PCM の上限バイト
#define KEY_PCM_CREDIT      9   // watch -> phone: 追加で送ってよいバイト数
#define KEY_PCM_TOTAL       10  // phone -> watch: これから送る PCM のバイト数
#define KEY_PCM_CHUNK       11  // phone -> watch: PCM のバイト列
#define KEY_PCM_END         12  // phone -> watch: 送り終わり（音声が取れなかったときも送る）
#define KEY_PCM_RX          15  // watch -> phone: ここまで受け取ったバイト数（ADR-042）
// ADR-038
#define KEY_SPEAK_TEXT      13  // watch -> phone: 読み上げる文（表示中の回答）
#define KEY_SPEAK_STATE     14  // phone -> watch: "prep" | "off" | "err:<理由>"
#define KEY_SPEAK_SPEED     16  // watch -> phone: 話す速さ（百分率。125 = 1.25倍）
// 自前の音声認識（ADR-051）
#define KEY_STT             17  // phone -> watch: 音声入力の方式。1 = 自前、0 = 標準の Dictation
#define KEY_LISTEN          18  // phone -> watch: "end"（話し終わり） | "nospeech" | "err:<理由>"
#define KEY_HEARD           19  // phone -> watch: 聞き取った文
// 別のアプリを開く（ADR-053）
#define KEY_APPS            20  // phone -> watch: ホームに出すアプリの一覧（handle_apps() 参照）。空なら行を出さない
#define KEY_APP_STATUS      21  // phone -> watch: 開けなかったときに出す文
#define KEY_TOOL_RESULT     22  // phone -> watch: 依頼の番号（タイマー/SW と一緒に届く）。watch -> phone: "<番号>:ok:<秒>" 等（ADR-057）

#define SPEAK_FORMAT        SpeakerPcmFormat_16kHz_16bit  // 8bit の量子化の雑音を避ける（送る量は倍、ADR-044）
#define SPEAK_VOLUME        50    // 音量の初期値（設定メニューで変更、ADR-038）
#define SPEAK_VOLUME_STEP   10
#define CLEAR_TIMEOUT_MS    10000  // 会話の消去で、スマホの返事を待つ上限（ADR-056）
#define PERSIST_KEY_VOLUME  300
#define PERSIST_KEY_SPEED   301
#define PERSIST_KEY_STT     302   // 前回受け取った KEY_STT。起動直後、PKJS の準備前から使う
#define PERSIST_KEY_APPS    303  // 前回受け取った KEY_APPS
#define SPEAK_SPEED         125   // 話す速さの初期値（百分率）
#define INBOX_SIZE_MAX      8192  // PCM を載せるため（ADR-036 で ADR-004 の 512 を上書き）
#define OUTBOX_SIZE_MAX     1024  // 読み上げる文（最大 512 bytes）を送るため（ADR-038）
#define PCM_DICT_OVERHEAD   64

// 聞き取った文を見せてから自動で送るまでの時間（ADR-047）
#define HEARD_WAIT_MS       2000
#define HEARD_BAR_HEIGHT    10

// 自前の聞き取り（ADR-051）。どちらも PKJS から何も届かないときの保険で、ふだんは PKJS が先に終える
#define LISTEN_TIMEOUT_MS     25000  // 許可待ち・聞き取り（PKJS の上限は 15 秒）
#define TRANSCRIBE_TIMEOUT_MS 30000  // 文字にする（PKJS は 12 秒 x 2 回）
// 起動の直後は、スマホ側がこのアプリの PKJS を立ち上げるまで、マイクを頼んでもすぐ断られる（ADR-052）
#define PHONE_READY_WAIT_MS   8000   // PKJS の準備ができた合図（KEY_STT）を待つ上限。最初に待ち始めたときから数える
#define LISTEN_RETRY_MS       1000   // スマホ側に断られたとき、1 回だけやり直すまでの間
#define LISTEN_EARLY_STOP_MS  1500   // 始まってすぐスマホ側に止められたとみなす長さ

// 別のアプリを開く（ADR-053）。開くとこのアプリは閉じるので、どちらも残っているときだけ動く
#define APP_MAX             5      // 設定ページと PKJS（open_app.js）でも同じ数に止める
#define APP_ID_LEN          8      // UUID の先頭 8 桁。元の UUID は PKJS が覚えている
#define APP_NAME_SIZE       31     // 名前は UTF-8 で 30 バイトまで
#define APP_LIST_SIZE       200    // KEY_APPS の全体
#define APP_ASK_MS          3000   // まだ開かなければ、許可の返事を待っているとみなして案内する
#define APP_GIVE_UP_MS      15000  // 許可の待ち時間は Pebble アプリ側で 10 秒

// ---------------------------------------------------------------------------
// Buffer sizes
// ---------------------------------------------------------------------------
#define QUERY_BUF_SIZE    512
#define RESPONSE_BUF_SIZE 512

// ---------------------------------------------------------------------------
// Conversation history (C-side ring buffer)
// ---------------------------------------------------------------------------
#define HIST_CAP    5
#define HIST_Q_SIZE 128
#define HIST_A_SIZE 512
typedef struct { char q[HIST_Q_SIZE]; char a[HIST_A_SIZE]; } HistEntry;

// ---------------------------------------------------------------------------
// Timer / stopwatch slots (persisted)
// ---------------------------------------------------------------------------
// タイマー・SW とも同時に保持できるのは 1 件まで（ADR-022）。スロット自体は
// 種別ごとに 1 つずつ、計 2 件で足りる。
#define SLOT_COUNT            2
#define SLOT_LABEL_SIZE       24
#define PERSIST_KEY_SLOT_BASE 100
#define TIMER_MIN_SECONDS     30   // Wakeup API rejects reservations < 30 s
#define WAKEUP_RETRY_MAX      8
#define WAKEUP_RETRY_SHIFT_S  5    // shift on exclusion-window collision
// SW の Lap 履歴。上限を超えたら最古を捨てて詰める（HIST_CAP と同じ考え方）。
#define MAX_LAPS               8

// ---------------------------------------------------------------------------
// Conversation history persistence
// ---------------------------------------------------------------------------
// PersistentStorage caps a single key at 256 bytes, so HIST_A_SIZE (512) must
// be split across two keys per entry.
#define PERSIST_KEY_HIST_META    200
#define PERSIST_KEY_HIST_Q_BASE  210  // +i, i in [0, HIST_CAP)
#define PERSIST_KEY_HIST_A0_BASE 220  // +i, first 256 bytes of a
#define PERSIST_KEY_HIST_A1_BASE 230  // +i, remaining bytes of a
#define HIST_A_CHUNK 256

typedef enum {
  SLOT_EMPTY     = 0,
  SLOT_TIMER     = 1,
  SLOT_STOPWATCH = 2,
} SlotKind;

typedef struct {
  uint8_t kind;       // SlotKind
  uint8_t running;    // 1 = running, 0 = paused
  int32_t duration;   // timer: original length in seconds (for reset)
  time_t  target_ts;  // timer running: expiry time
  int32_t remaining;  // timer paused: seconds left
  time_t  start_ts;   // stopwatch running: origin (accumulated-adjusted)
  int32_t elapsed;    // stopwatch paused: accumulated seconds
  int32_t wakeup_id;  // timer: WakeupId (-1 = none), cookie = slot index
  int32_t last_lap;   // stopwatch: latest lap seconds (0 = none)
  char    label[SLOT_LABEL_SIZE];
  int32_t laps[MAX_LAPS];  // stopwatch: 記録した Lap 履歴（古い順）
  uint8_t lap_count;       // 0..MAX_LAPS
} Slot;

static Slot s_slots[SLOT_COUNT];
static void trim_utf8_tail(char *buf);

// ---------------------------------------------------------------------------
// Home menu (単一セクション・固定行リスト)
// ---------------------------------------------------------------------------
// 「話す」「天気」「タイマー」「ストップウォッチ」「会話履歴」はすべて同列の
// 固定行として並ぶ。タイマー/SW は動的にインスタンスの数だけ行が増えることは
// せず、常に1行のまま存在し、サブタイトルで状態（未設定/残り・経過時間）を
// 表現する（ADR-021 参照）。同時に保持できるのはタイマー・SW とも 1 件まで
// （ADR-022）。
typedef void (*MenuRowCallback)(void);
typedef const char *(*MenuRowSubtitleFn)(void);  // NULL を返せばサブタイトルなし

typedef struct {
  const char *title;
  MenuRowCallback callback;
  MenuRowSubtitleFn subtitle;
  GBitmap **icon;  // NULL = アイコンなし。実行時に読み込んだ GBitmap* へのポインタ
} MenuRow;

static void menu_row_talk(void);
static void menu_item_timer(void);
static void menu_item_stopwatch(void);
static void menu_item_history(void);
static void menu_item_weather(void);
static void menu_item_settings(void);
static const char *settings_row_subtitle(void);
static const char *talk_subtitle(void);
static const char *timer_row_subtitle(void);
static const char *stopwatch_row_subtitle(void);
static const char *no_subtitle(void);

static GBitmap *s_icon_weather;

// 将来の項目追加は配列への追記だけで済む。
// 設定で選んだ別のアプリの行は、ここには入れず HOME_APP_ROW の位置に差し込む（home_app() 参照）
static const MenuRow s_home_rows[] = {
  { "\xe8\xa9\xb1\xe3\x81\x99", menu_row_talk, talk_subtitle, NULL },
  // UTF-8: "話す"
  { "\xe5\xa4\xa9\xe6\xb0\x97", menu_item_weather, no_subtitle, &s_icon_weather },
  // UTF-8: "天気"
  { "\xe3\x82\xbf\xe3\x82\xa4\xe3\x83\x9e\xe3\x83\xbc", menu_item_timer, timer_row_subtitle, NULL },
  // UTF-8: "タイマー"
  { "\xe3\x82\xb9\xe3\x83\x88\xe3\x83\x83\xe3\x83\x97\xe3\x82\xa6\xe3\x82\xa9\xe3\x83\x83\xe3\x83\x81",
    menu_item_stopwatch, stopwatch_row_subtitle, NULL },
  // UTF-8: "ストップウォッチ"
  { "\xe4\xbc\x9a\xe8\xa9\xb1\xe5\xb1\xa5\xe6\xad\xb4", menu_item_history, no_subtitle, NULL },
  // UTF-8: "会話履歴"
  { "\xe8\xa8\xad\xe5\xae\x9a", menu_item_settings, settings_row_subtitle, NULL },
  // UTF-8: "設定"
};
#define HOME_APP_ROW 4  // 「ストップウォッチ」の下

// ホームから開く別のアプリ（ADR-053）
typedef struct {
  char id[APP_ID_LEN + 1];
  char name[APP_NAME_SIZE];
} HomeApp;
static HomeApp s_apps[APP_MAX];
static int     s_app_count;

// ---------------------------------------------------------------------------
// Screen states
// ---------------------------------------------------------------------------
// 「会話履歴」（ANSWER）に続き、「天気」「タイマー/ストップウォッチ」
// （SLOT）「タイマー設定」もそれぞれ専用のフルスクリーンビューを持つ。
// いずれも Pebble Window は増やさず、単一の s_window 内でレイヤーの
// 表示/非表示と Click Config Provider を切り替えるだけの既存方式を踏襲する。
typedef enum {
  SCREEN_HOME,
  SCREEN_HEARD,     // 聞き取った文と残り時間のバー。ANSWER のレイヤーを使い回す（ADR-047）
  SCREEN_LISTEN,      // 自前の聞き取り中（ADR-051）。以下 3 つも ANSWER のレイヤーを使い回す
  SCREEN_TRANSCRIBE,  // 文字にしている
  SCREEN_STT_FAIL,    // 文字にできなかった
  SCREEN_LOADING,
  SCREEN_ANSWER,
  SCREEN_WEATHER,
  SCREEN_SLOT,
  SCREEN_TIMER_SET,
  SCREEN_TIMER_CONFIRM,
  SCREEN_LAPS,
  SCREEN_ALARM,
  SCREEN_SETTINGS,  // 設定の一覧（ADR-055）
  SCREEN_SETTING,   // 一覧で選んだ 1 項目の値。SLOT のレイヤーを使い回す
  SCREEN_CLEAR,     // 会話を消す前の確認。同上（ADR-056）
} Screen;

// ---------------------------------------------------------------------------
// UI elements
// ---------------------------------------------------------------------------
static Window      *s_window;

// Home
static TextLayer   *s_home_title_layer;
static MenuLayer   *s_home_menu_layer;
static TextLayer   *s_home_status_layer;

// Loading
static TextLayer   *s_loading_title_layer;
static TextLayer   *s_loading_msg_layer;

// Answer / Weather (会話履歴と天気は同じスクロール可能テキスト表示を共有する)
static TextLayer   *s_answer_title_layer;
static ScrollLayer *s_answer_scroll_layer;
static TextLayer   *s_answer_text_layer;
static TextLayer   *s_answer_hint_layer;

// Heard (聞き取った文の確認。文字は Answer のレイヤー、残り時間だけ専用のバー)
static Layer       *s_heard_bar_layer;
static Animation   *s_heard_anim;       // NULL = 待っていない
static int          s_heard_left;       // 残り時間の割合 (0..ANIMATION_NORMALIZED_MAX)

// Slot view (タイマー/ストップウォッチ共通の操作ビュー)
static TextLayer   *s_slot_title_layer;
static TextLayer   *s_slot_time_layer;
static TextLayer   *s_slot_sub_layer;
static TextLayer   *s_slot_hint_layer;
static int          s_open_slot = -1;  // SCREEN_SLOT が表示中のスロット番号

// Settings list (題と下部ヒントは Slot view のものを使い回す)。
// 隠したレイヤーにもタッチは当たる。HOME のメニューと重なる位置なので、HOME を
// タップして設定の行が選ばれないよう、出していない間は隠すのでなく画面から外す。
static MenuLayer   *s_settings_menu_layer;

// Timer set picker (分秒ピッカー)
static TextLayer   *s_tset_title_layer;
static TextLayer   *s_tset_min_layer;
static TextLayer   *s_tset_colon_layer;
static TextLayer   *s_tset_sec_layer;
static TextLayer   *s_tset_hint_layer;
// 新規作成・既存タイマーの「時間設定」いずれも、この初期値から始める。
// 既存タイマーの現在の長さをプリフィルしない（「リセット」という言葉から
// 期待される「まっさらな初期状態に戻る」という直感に合わせるため。ADR-031）。
#define TSET_DEFAULT_MINUTES 5
#define TSET_DEFAULT_SECONDS 0
static int          s_ts_minutes = TSET_DEFAULT_MINUTES;
static int          s_ts_seconds = TSET_DEFAULT_SECONDS;
static int          s_ts_field   = 0;  // 0 = 分選択中, 1 = 秒選択中

// Alarm (タイマー満了。ユーザーが止めるまでバイブを繰り返す)
static TextLayer   *s_alarm_title_layer;
static TextLayer   *s_alarm_msg_layer;
static TextLayer   *s_alarm_hint_layer;
static AppTimer     *s_alarm_timer;
static char          s_alarm_label[SLOT_LABEL_SIZE];
#define ALARM_VIBE_INTERVAL_MS 1000

// HOME click config: menu_layer_set_click_config_onto_window() owns SELECT;
// we chain onto its provider once and add an explicit BACK handler (see
// home_click_config_provider) instead of relying on default fallback, and
// override UP/DOWN with cyclic-scroll versions (home_up_click/home_down_click).
static ClickConfigProvider s_home_menu_ccp;
static ClickConfigProvider s_settings_menu_ccp;

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
static DictationSession *s_dictation_session;
static Screen            s_current_screen;

static char      s_query_buf[QUERY_BUF_SIZE];
static char      s_response_buf[RESPONSE_BUF_SIZE];
static char      s_status_buf[64];

static HistEntry s_hist[HIST_CAP];
static int       s_hist_len  = 0;
static int       s_hist_view = 0;
static char      s_answer_display[HIST_Q_SIZE + HIST_A_SIZE + 8];
static char      s_answer_title_text[16];

// 自前の聞き取り（ADR-051）
typedef enum {
  ListenOff,
  ListenWaiting,       // スマホ側の準備か、やり直しを待っている。マイクはまだ頼んでいない
  ListenStarting,
  ListenOn,
  ListenTranscribing,
} ListenState;
static ListenState s_listen;
static AppTimer   *s_listen_timer;
static bool        s_phone_ready;    // この起動で KEY_STT を受け取ったか、待つ上限が来た
static AppTimer   *s_phone_timer;
static bool        s_listen_retried;  // この聞き取りで、もうやり直した
static int64_t     s_listen_on_ms;    // 音声が流れ始めた時刻
static bool        s_stt_own;     // 自前の音声認識を使う（PKJS の設定から届く）
static char        s_stt_err[96];

// 音声経由でタイマー/SWをセットした直後の応答は ANSWER でなく HOME に戻す
static bool      s_pending_home = false;
// 「天気」経由の応答は ANSWER でなく SCREEN_WEATHER に表示する
static bool      s_pending_weather = false;

// 読み上げ（ADR-038）
static uint8_t   s_volume = SPEAK_VOLUME;
static uint8_t   s_speed = SPEAK_SPEED;     // 話す速さ（百分率）
static bool      s_settings_speed;          // 値の画面が「話す速さ」か（false なら「音量」）

// 会話の消去（ADR-056）
typedef enum { ClearAsk, ClearWaiting, ClearFailed } ClearState;
static ClearState s_clear;
static AppTimer  *s_clear_timer;

static char      s_speak_note[32];    // PKJS からの状態（"prep" / "off" / "err:..."）
static char      s_speak_hint[48];    // ANSWER / WEATHER の下部ヒント

// ---------------------------------------------------------------------------
// Forward declarations
// ---------------------------------------------------------------------------
static void show_screen(Screen screen);
static void speak_stop(void);
static void speak_start(const char *text);
static void update_speak_hint(void);
static void refresh_setting_screen(void);
static void send_query(void);
static void heard_cancel(void);
static void refresh_heard_screen(void);
static void start_listening(void);
static void mic_stopped(MicStreamStopReason reason, void *ctx);
static void listen_cancel(void);
static void refresh_listen_screen(void);
static void refresh_transcribe_screen(void);
static void refresh_stt_fail_screen(void);
static bool send_command(const char *command);
static void refresh_clear_screen(void);
static void refresh_answer_screen(void);
static void refresh_weather_screen(void);
static void refresh_slot_screen(void);
static void refresh_timer_set_screen(void);
static void refresh_timer_confirm_screen(void);
static void refresh_laps_screen(void);
static void refresh_alarm_screen(void);
static void refresh_home_menu(void);
static void set_home_status(const char *text);
static int handle_timer_set(int32_t seconds, const char *label, bool set_pending_home);
static int handle_stopwatch_start(const char *label, bool set_pending_home);
static void clear_history(void);
static void persist_history(void);

// ---------------------------------------------------------------------------
// Slot helpers
// ---------------------------------------------------------------------------
static int find_free_slot(void) {
  for (int i = 0; i < SLOT_COUNT; i++) {
    if (s_slots[i].kind == SLOT_EMPTY) return i;
  }
  return -1;
}

static void persist_slot(int idx) {
  if (s_slots[idx].kind == SLOT_EMPTY) {
    persist_delete(PERSIST_KEY_SLOT_BASE + idx);
  } else {
    persist_write_data(PERSIST_KEY_SLOT_BASE + idx, &s_slots[idx], sizeof(Slot));
  }
}

static void clear_slot(int idx) {
  memset(&s_slots[idx], 0, sizeof(Slot));
  s_slots[idx].wakeup_id = -1;
  persist_slot(idx);
}

static void slots_load(void) {
  for (int i = 0; i < SLOT_COUNT; i++) {
    memset(&s_slots[i], 0, sizeof(Slot));
    s_slots[i].wakeup_id = -1;
    if (persist_exists(PERSIST_KEY_SLOT_BASE + i)) {
      persist_read_data(PERSIST_KEY_SLOT_BASE + i, &s_slots[i], sizeof(Slot));
      trim_utf8_tail(s_slots[i].label);  // 前の版が末尾を壊して保存したラベル
    }
  }
}

// 表示用の秒数。カウンタは持たず、描画のたびにタイムスタンプ差分から再計算する
static int32_t slot_display_seconds(const Slot *s) {
  time_t now = time(NULL);
  int32_t v = 0;
  if (s->kind == SLOT_TIMER) {
    v = s->running ? (int32_t)(s->target_ts - now) : s->remaining;
  } else if (s->kind == SLOT_STOPWATCH) {
    v = s->running ? (int32_t)(now - s->start_ts) : s->elapsed;
  }
  return v < 0 ? 0 : v;
}

static void format_hms(char *buf, size_t len, int32_t secs) {
  if (secs >= 3600) {
    snprintf(buf, len, "%d:%02d:%02d",
             (int)(secs / 3600), (int)((secs / 60) % 60), (int)(secs % 60));
  } else {
    snprintf(buf, len, "%02d:%02d", (int)(secs / 60), (int)(secs % 60));
  }
}

// 末尾の文字が途中で切れていたら、その文字だけ落とす。途中で切れた文字が 1 つでもあると、
// Pebble はその文字列を丸ごと描かない（回答の画面が白紙になる）
static void trim_utf8_tail(char *buf) {
  size_t len = strlen(buf);
  size_t start = len;  // 最後の文字の先頭バイト
  while (start > 0 && ((uint8_t)buf[start - 1] & 0xC0) == 0x80) start--;
  if (start == 0) return;
  uint8_t lead = (uint8_t)buf[--start];
  size_t need = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
  if (len - start < need) buf[start] = '\0';
}

// size に収まるところまで写す。文字の途中では切らない
static void copy_utf8(char *dst, const char *src, size_t size) {
  strncpy(dst, src, size - 1);
  dst[size - 1] = '\0';
  trim_utf8_tail(dst);
}

// ---------------------------------------------------------------------------
// Wakeup (timers)
// ---------------------------------------------------------------------------
// 排他ウィンドウ衝突 (負値エラー) 時は数秒ずらして再試行する
// OS への Wakeup 予約のみを行い、実際に予約できた時刻を *out_target に返す
// （呼び出し元が target_ts を書き換えるかどうかを選べるようにするため。
// ADR-035）。30秒未満は Wakeup API の制約で30秒にクランプされる。
static bool schedule_timer_wakeup_only(int idx, int32_t seconds, time_t *out_target) {
  if (seconds < TIMER_MIN_SECONDS) seconds = TIMER_MIN_SECONDS;
  time_t target = time(NULL) + seconds;
  for (int attempt = 0; attempt < WAKEUP_RETRY_MAX; attempt++) {
    WakeupId id = wakeup_schedule(target, idx, true);
    if (id >= 0) {
      s_slots[idx].wakeup_id = id;
      if (out_target) *out_target = target;
      return true;
    }
    APP_LOG(APP_LOG_LEVEL_WARNING, "wakeup_schedule failed (%d), shifting", (int)id);
    target += WAKEUP_RETRY_SHIFT_S;
  }
  return false;
}

// 新規作成・sanitize 用: target_ts も含めて予約する（従来どおりの挙動。
// 30秒未満の指定は表示上の残り時間も含めて30秒に切り上げてよい場面
// でのみ使う）。
static bool schedule_timer_wakeup(int idx, int32_t seconds) {
  time_t target;
  bool ok = schedule_timer_wakeup_only(idx, seconds, &target);
  if (ok) s_slots[idx].target_ts = target;
  return ok;
}

// タイマー満了時のバイブを一定間隔で繰り返す（ユーザーが SCREEN_ALARM で
// 何かボタンを押して止めるまで鳴り続ける）。
static void alarm_vibe_timer_cb(void *ctx) {
  vibes_double_pulse();
  s_alarm_timer = app_timer_register(ALARM_VIBE_INTERVAL_MS, alarm_vibe_timer_cb, NULL);
}

static void start_alarm_vibration(void) {
  vibes_double_pulse();
  s_alarm_timer = app_timer_register(ALARM_VIBE_INTERVAL_MS, alarm_vibe_timer_cb, NULL);
}

static void stop_alarm_vibration(void) {
  if (s_alarm_timer) {
    app_timer_cancel(s_alarm_timer);
    s_alarm_timer = NULL;
  }
}

static void handle_timer_fired(int idx, bool vibrate) {
  if (idx < 0 || idx >= SLOT_COUNT || s_slots[idx].kind != SLOT_TIMER) return;
  strncpy(s_alarm_label, s_slots[idx].label, SLOT_LABEL_SIZE - 1);
  s_alarm_label[SLOT_LABEL_SIZE - 1] = '\0';
  clear_slot(idx);
  refresh_home_menu();
  if (vibrate) {
    start_alarm_vibration();
    show_screen(SCREEN_ALARM);
  } else {
    snprintf(s_status_buf, sizeof(s_status_buf),
             "\xe3\x82\xbf\xe3\x82\xa4\xe3\x83\x9e\xe3\x83\xbc\xe7\xb5\x82\xe4\xba\x86 %s",
             s_alarm_label[0] ? s_alarm_label : "");
    // UTF-8: "タイマー終了 <label>"
    set_home_status(s_status_buf);
  }
}

static void wakeup_handler(WakeupId id, int32_t cookie) {
  int idx = (int)cookie;
  if (idx < 0 || idx >= SLOT_COUNT) return;
  if (s_slots[idx].kind != SLOT_TIMER || s_slots[idx].wakeup_id != (int32_t)id) return;
  handle_timer_fired(idx, true);
}

// 起動時: Wakeup が失われた/発火済みのタイマーを整理する
static void sanitize_slots(void) {
  time_t now = time(NULL);
  for (int i = 0; i < SLOT_COUNT; i++) {
    Slot *s = &s_slots[i];
    if (s->kind != SLOT_TIMER || !s->running) continue;
    if (wakeup_query(s->wakeup_id, NULL)) continue;
    if (now >= s->target_ts) {
      // アプリ外で発火済み (Wakeup 起動経路で通知済みのはず)
      clear_slot(i);
    } else {
      // 予約が失われている → 残り時間で再スケジュール
      if (!schedule_timer_wakeup(i, (int32_t)(s->target_ts - now))) {
        clear_slot(i);
      } else {
        persist_slot(i);
      }
    }
  }
}

// ---------------------------------------------------------------------------
// History management
// ---------------------------------------------------------------------------
// 会話履歴はユーザーがリセットするまで永続化する（ADR-005 の HIST_CAP=5 方針を踏襲）。
// 1 キー最大 256 bytes の制約があるため、a (512 bytes) は 2 キーに分割する。
static void persist_history(void) {
  persist_write_int(PERSIST_KEY_HIST_META, s_hist_len);
  for (int i = 0; i < HIST_CAP; i++) {
    if (i < s_hist_len) {
      persist_write_data(PERSIST_KEY_HIST_Q_BASE + i, s_hist[i].q, sizeof(s_hist[i].q));
      persist_write_data(PERSIST_KEY_HIST_A0_BASE + i, s_hist[i].a, HIST_A_CHUNK);
      persist_write_data(PERSIST_KEY_HIST_A1_BASE + i, s_hist[i].a + HIST_A_CHUNK,
                         HIST_A_SIZE - HIST_A_CHUNK);
    } else {
      persist_delete(PERSIST_KEY_HIST_Q_BASE + i);
      persist_delete(PERSIST_KEY_HIST_A0_BASE + i);
      persist_delete(PERSIST_KEY_HIST_A1_BASE + i);
    }
  }
}

static void history_load(void) {
  s_hist_len = 0;
  if (persist_exists(PERSIST_KEY_HIST_META)) {
    int32_t len = persist_read_int(PERSIST_KEY_HIST_META);
    if (len < 0) len = 0;
    if (len > HIST_CAP) len = HIST_CAP;
    s_hist_len = len;
  }
  for (int i = 0; i < s_hist_len; i++) {
    memset(&s_hist[i], 0, sizeof(HistEntry));
    if (persist_exists(PERSIST_KEY_HIST_Q_BASE + i)) {
      persist_read_data(PERSIST_KEY_HIST_Q_BASE + i, s_hist[i].q, sizeof(s_hist[i].q));
      s_hist[i].q[HIST_Q_SIZE - 1] = '\0';
      trim_utf8_tail(s_hist[i].q);  // 前の版が途中で切って保存した履歴も読めるようにする
    }
    if (persist_exists(PERSIST_KEY_HIST_A0_BASE + i)) {
      persist_read_data(PERSIST_KEY_HIST_A0_BASE + i, s_hist[i].a, HIST_A_CHUNK);
    }
    if (persist_exists(PERSIST_KEY_HIST_A1_BASE + i)) {
      persist_read_data(PERSIST_KEY_HIST_A1_BASE + i, s_hist[i].a + HIST_A_CHUNK,
                        HIST_A_SIZE - HIST_A_CHUNK);
    }
    s_hist[i].a[HIST_A_SIZE - 1] = '\0';
    trim_utf8_tail(s_hist[i].a);
  }
  s_hist_view = s_hist_len > 0 ? s_hist_len - 1 : 0;
}

static void clear_history(void) {
  s_hist_len  = 0;
  s_hist_view = 0;
  persist_history();
}

static void push_history(const char *q, const char *a) {
  if (s_hist_len == HIST_CAP) {
    memmove(s_hist, s_hist + 1, sizeof(HistEntry) * (HIST_CAP - 1));
    s_hist_len--;
  }
  copy_utf8(s_hist[s_hist_len].q, q, HIST_Q_SIZE);
  copy_utf8(s_hist[s_hist_len].a, a, HIST_A_SIZE);
  s_hist_len++;
  s_hist_view = s_hist_len - 1;
  persist_history();
}

// ---------------------------------------------------------------------------
// Answer / Weather (共有のスクロール可能テキスト表示)
// ---------------------------------------------------------------------------
// 会話履歴 (ANSWER) と天気 (WEATHER) は同じレイヤー構成（タイトル+スクロール
// 本文+下部ヒント）を使い回す。タイトル・本文・ヒントの中身だけ差し替える。
static void set_answer_style_content(const char *title, const char *body, const char *hint) {
  text_layer_set_text(s_answer_title_layer, title);
  strncpy(s_answer_display, body, sizeof(s_answer_display) - 1);
  s_answer_display[sizeof(s_answer_display) - 1] = '\0';
  text_layer_set_text(s_answer_text_layer, s_answer_display);
  text_layer_set_text(s_answer_hint_layer, hint);

  // 本文の高さは、いったん十分高くしてから測る。今の高さのまま測ると、前の短い本文の高さで
  // 切られてしまい、長い本文の最後までスクロールできなかった。テキストは y=4 から始まるので、
  // スクロール量にはその分と下の余白も足す。
  GRect scroll_bounds = layer_get_bounds(scroll_layer_get_layer(s_answer_scroll_layer));
  int16_t text_w = scroll_bounds.size.w - 8;
  text_layer_set_size(s_answer_text_layer, GSize(text_w, 4000));
  GSize text_size = text_layer_get_content_size(s_answer_text_layer);
  int16_t text_h = text_size.h + 8;
  if (text_h < scroll_bounds.size.h - 4) text_h = scroll_bounds.size.h - 4;
  text_layer_set_size(s_answer_text_layer, GSize(text_w, text_h));
  scroll_layer_set_content_size(s_answer_scroll_layer, GSize(scroll_bounds.size.w, text_h + 8));
  scroll_layer_set_content_offset(s_answer_scroll_layer, GPointZero, false);
}

static void refresh_answer_screen(void) {
  if (s_hist_len == 0) return;
  HistEntry *e = &s_hist[s_hist_view];
  char body[HIST_Q_SIZE + HIST_A_SIZE + 8];
  snprintf(body, sizeof(body), "Q: %s\n\nA: %s", e->q, e->a);
  snprintf(s_answer_title_text, sizeof(s_answer_title_text),
           "%d/%d", s_hist_view + 1, s_hist_len);
  set_answer_style_content(s_answer_title_text, body, "");
  update_speak_hint();
}

static void refresh_weather_screen(void) {
  char body[HIST_Q_SIZE + HIST_A_SIZE + 8];
  snprintf(body, sizeof(body), "%s", s_response_buf);
  set_answer_style_content(
    "\xe5\xa4\xa9\xe6\xb0\x97",  // UTF-8: "天気"
    body, "");
  update_speak_hint();
}

// ---------------------------------------------------------------------------
// Home menu (MenuLayer)
// ---------------------------------------------------------------------------
static void set_home_status(const char *text) {
  if (s_home_status_layer) text_layer_set_text(s_home_status_layer, text);
}

static void refresh_home_menu(void) {
  if (!s_home_menu_layer) return;
  menu_layer_reload_data(s_home_menu_layer);
  layer_mark_dirty(menu_layer_get_layer(s_home_menu_layer));
}

static uint16_t menu_get_num_sections(MenuLayer *menu, void *ctx) {
  return 1;
}

// UP/DOWN は循環スクロールにする（最後の行で DOWN → 先頭へ、先頭の行で UP → 末尾へ）。
// MenuLayer の既定の UP/DOWN（末尾/先頭で止まる）を上書きする。
static void menu_step(MenuLayer *menu, uint16_t rows, int delta) {
  MenuIndex idx = menu_layer_get_selected_index(menu);
  idx.row = (uint16_t)((idx.row + rows + delta) % rows);
  // MenuRowAlignNone だと選択行が切り替わってもビューポートがスクロールせず、
  // どの行が選ばれているか画面上わからなくなるため Center を指定する。
  menu_layer_set_selected_index(menu, idx, MenuRowAlignCenter, true);
}

static uint16_t home_row_count(void) {
  return ARRAY_LENGTH(s_home_rows) + s_app_count;
}

// index 番目の行が別のアプリならそれ。そうでなければ NULL
static const HomeApp *home_app(uint16_t index) {
  if (index < HOME_APP_ROW || index >= HOME_APP_ROW + s_app_count) return NULL;
  return &s_apps[index - HOME_APP_ROW];
}

// index 番目の行。別のアプリの行と範囲の外は NULL
static const MenuRow *home_row(uint16_t index) {
  if (home_app(index)) return NULL;
  if (index >= HOME_APP_ROW) index -= s_app_count;
  return index < ARRAY_LENGTH(s_home_rows) ? &s_home_rows[index] : NULL;
}

static uint16_t menu_get_num_rows(MenuLayer *menu, uint16_t section, void *ctx) {
  return home_row_count();
}

static void menu_draw_row(GContext *ctx, const Layer *cell_layer,
                          MenuIndex *index, void *data) {
  const HomeApp *app = home_app(index->row);
  if (app) {
    menu_cell_basic_draw(ctx, cell_layer, app->name,
                         "\xe3\x82\xa2\xe3\x83\x97\xe3\x83\xaa\xe3\x82\x92\xe9\x96\x8b\xe3\x81\x8f", NULL);
    // UTF-8: "アプリを開く"
    return;
  }
  const MenuRow *row = home_row(index->row);
  if (!row) return;
  GBitmap *icon = row->icon ? *row->icon : NULL;
  menu_cell_basic_draw(ctx, cell_layer, row->title, row->subtitle(), icon);
}

// ---------------------------------------------------------------------------
// 行サブタイトル（タイマー/SW は 1 件までなので、あればその状態、なければ
// "未設定" を表示するだけでよい。行自体は増減しない）
// ---------------------------------------------------------------------------
static const char *no_subtitle(void) { return NULL; }

static const char *settings_row_subtitle(void) {
  static char buf[40];
  snprintf(buf, sizeof(buf), "\xe9\x9f\xb3\xe9\x87\x8f %d \xe9\x80\x9f\xe3\x81\x95 %d.%02d",
           (int)s_volume, s_speed / 100, s_speed % 100);  // UTF-8: "音量 %d 速さ %d.%02d"
  return buf;
}

static const char *talk_subtitle(void) {
  return "Select\xe3\x81\xa7\xe9\x9f\xb3\xe5\xa3\xb0\xe5\x85\xa5\xe5\x8a\x9b";
  // UTF-8: "Selectで音声入力"
}

static const char *slot_kind_row_subtitle(SlotKind kind) {
  static char buf[48];
  int idx = -1;
  for (int i = 0; i < SLOT_COUNT; i++) {
    if (s_slots[i].kind == kind) { idx = i; break; }
  }
  if (idx < 0) {
    return "\xe6\x9c\xaa\xe8\xa8\xad\xe5\xae\x9a";  // UTF-8: "未設定"
  }
  Slot *s = &s_slots[idx];
  char tbuf[12];
  format_hms(tbuf, sizeof(tbuf), slot_display_seconds(s));
  const char *paused = "(\xe5\x81\x9c\xe6\xad\xa2)";  // UTF-8: "(停止)"
  char state[32];
  if (kind == SLOT_STOPWATCH && s->last_lap > 0) {
    char lbuf[12];
    format_hms(lbuf, sizeof(lbuf), s->last_lap);
    snprintf(state, sizeof(state), "%s%s%s Lap %s",
             tbuf, s->running ? "" : " ", s->running ? "" : paused, lbuf);
  } else if (s->running) {
    snprintf(state, sizeof(state), "%s", tbuf);
  } else {
    snprintf(state, sizeof(state), "%s %s", tbuf, paused);
  }
  if (s->label[0]) {
    snprintf(buf, sizeof(buf), "%s %s", s->label, state);
  } else {
    snprintf(buf, sizeof(buf), "%s", state);
  }
  return buf;
}

static const char *timer_row_subtitle(void) {
  return slot_kind_row_subtitle(SLOT_TIMER);
}

static const char *stopwatch_row_subtitle(void) {
  return slot_kind_row_subtitle(SLOT_STOPWATCH);
}

// ---------------------------------------------------------------------------
// Slot actions (タイマー/SW 操作。SCREEN_SLOT のクリックハンドラから直接
// 呼ばれる。all local — no LLM round-trip)
// ---------------------------------------------------------------------------
static void slot_toggle(int idx) {
  Slot *s = &s_slots[idx];
  if (s->kind == SLOT_TIMER) {
    if (s->running) {
      wakeup_cancel(s->wakeup_id);
      s->wakeup_id = -1;
      int32_t rem = (int32_t)(s->target_ts - time(NULL));
      s->remaining = rem < 1 ? 1 : rem;
      s->running = 0;
    } else {
      // 残り30秒未満は Wakeup を30秒後にしか予約できないが、表示（target_ts）
      // まで30秒に巻き戻すと「一時停止→再開で設定時間に戻る」ように見える
      // バグになる（ADR-035）。表示は常に本当の残り時間を使い、フォア
      // グラウンド中は tick_handler が正確なタイミングで満了を検知する。
      // Wakeup 予約自体はバックグラウンド時の保険としてベストエフォートで
      // 試みる（30秒未満なら実際にはその30秒後に鳴る）。
      time_t true_target = time(NULL) + s->remaining;
      time_t wakeup_target;
      if (schedule_timer_wakeup_only(idx, s->remaining, &wakeup_target)) {
        s->target_ts = (s->remaining < TIMER_MIN_SECONDS) ? true_target : wakeup_target;
        s->running = 1;
      } else {
        set_home_status("\xe4\xba\x88\xe7\xb4\x84\xe5\xa4\xb1\xe6\x95\x97");  // "予約失敗"
      }
    }
  } else if (s->kind == SLOT_STOPWATCH) {
    time_t now = time(NULL);
    if (s->running) {
      s->elapsed = (int32_t)(now - s->start_ts);
      s->running = 0;
    } else {
      s->start_ts = now - s->elapsed;
      s->running  = 1;
    }
  }
  persist_slot(idx);
  refresh_home_menu();
}

// Lap は履歴として複数件保持する（MAX_LAPS 超過時は最古を捨てて詰める）。
static void slot_lap(int idx) {
  Slot *s = &s_slots[idx];
  if (s->kind != SLOT_STOPWATCH || !s->running) return;
  int32_t t = slot_display_seconds(s);
  s->last_lap = t;
  if (s->lap_count < MAX_LAPS) {
    s->laps[s->lap_count] = t;
    s->lap_count++;
  } else {
    memmove(s->laps, s->laps + 1, sizeof(int32_t) * (MAX_LAPS - 1));
    s->laps[MAX_LAPS - 1] = t;
  }
  persist_slot(idx);
  refresh_home_menu();
}

static void slot_delete(int idx) {
  Slot *s = &s_slots[idx];
  if (s->kind == SLOT_TIMER && s->running && s->wakeup_id >= 0) {
    wakeup_cancel(s->wakeup_id);
  }
  clear_slot(idx);
  refresh_home_menu();
}

// ---------------------------------------------------------------------------
// SCREEN_SLOT (タイマー/ストップウォッチ専用ビュー)
// ---------------------------------------------------------------------------
static void refresh_slot_screen(void) {
  if (s_open_slot < 0 || s_open_slot >= SLOT_COUNT) return;
  Slot *s = &s_slots[s_open_slot];
  if (s->kind == SLOT_EMPTY) return;

  bool is_timer = (s->kind == SLOT_TIMER);
  text_layer_set_text(s_slot_title_layer,
    is_timer ? "\xe3\x82\xbf\xe3\x82\xa4\xe3\x83\x9e\xe3\x83\xbc"           // "タイマー"
             : "\xe3\x82\xb9\xe3\x83\x88\xe3\x83\x83\xe3\x83\x97\xe3\x82"
               "\xa6\xe3\x82\xa9\xe3\x83\x83\xe3\x83\x81");                // "ストップウォッチ"

  static char time_buf[16];
  format_hms(time_buf, sizeof(time_buf), slot_display_seconds(s));
  text_layer_set_text(s_slot_time_layer, time_buf);

  static char sub_buf[64];
  const char *paused = "\xe5\x81\x9c\xe6\xad\xa2\xe4\xb8\xad";  // "停止中"
  const char *running_timer = "\xe6\xae\x8b\xe3\x82\x8a";        // "残り"
  const char *running_sw    = "\xe8\xa8\x88\xe6\xb8\xac\xe4\xb8\xad";  // "計測中"
  if (s->label[0]) {
    if (s->running) {
      snprintf(sub_buf, sizeof(sub_buf), "%s %s", s->label, is_timer ? running_timer : running_sw);
    } else {
      snprintf(sub_buf, sizeof(sub_buf), "%s %s", s->label, paused);
    }
  } else {
    snprintf(sub_buf, sizeof(sub_buf), "%s", s->running ? (is_timer ? running_timer : running_sw) : paused);
  }
  if (!is_timer && s->last_lap > 0) {
    char lbuf[12];
    format_hms(lbuf, sizeof(lbuf), s->last_lap);
    size_t len = strlen(sub_buf);
    snprintf(sub_buf + len, sizeof(sub_buf) - len, " Lap %s", lbuf);
  }
  text_layer_set_text(s_slot_sub_layer, sub_buf);

  // 下部ヒントは 1 行に収まる長さにする（ADR-048）。長押しと DOWN は止まっている間も効く
  const char *hint;
  if (!s->running) {
    hint = is_timer
      ? "SEL:\xe5\x86\x8d\xe9\x96\x8b \xe9\x95\xb7:\xe3\x83\xaa\xe3\x82\xbb\xe3\x83\x83\xe3\x83\x88"   // "SEL:再開 長:リセット"
      : "SEL:\xe9\x96\x8b\xe5\xa7\x8b \xe9\x95\xb7:\xe3\x83\xaa\xe3\x82\xbb\xe3\x83\x83\xe3\x83\x88";  // "SEL:開始 長:リセット"
  } else {
    hint = is_timer
      ? "SEL:\xe5\x81\x9c\xe6\xad\xa2 \xe9\x95\xb7:\xe3\x83\xaa\xe3\x82\xbb\xe3\x83\x83\xe3\x83\x88"   // "SEL:停止 長:リセット"
      : "SEL:\xe5\x81\x9c\xe6\xad\xa2 UP:Lap DN:\xe4\xb8\x80\xe8\xa6\xa7";  // "SEL:停止 UP:Lap DN:一覧"
  }
  text_layer_set_text(s_slot_hint_layer, hint);
}

static void slot_select_click(ClickRecognizerRef r, void *ctx) {
  slot_toggle(s_open_slot);
  refresh_slot_screen();
}

// タイマー: 「未設定」に相当する自然な待機状態がないため、リセット＝
// スロットを完全にクリアしてそのまま時刻設定画面（分秒ピッカー）へ進む
// （ADR-034）。
// SW: 実物のストップウォッチと同じく「00:00で止まっている」のが自然な
// 待機状態なので、スロットは消さず 0秒・停止状態にリセットして同じ
// SLOT 画面にとどまる（HOME には遷移しない）。
static void slot_select_long_click(ClickRecognizerRef r, void *ctx) {
  Slot *s = &s_slots[s_open_slot];
  if (s->kind == SLOT_TIMER) {
    slot_delete(s_open_slot);
    s_open_slot  = -1;
    s_ts_minutes = TSET_DEFAULT_MINUTES;
    s_ts_seconds = TSET_DEFAULT_SECONDS;
    s_ts_field   = 0;
    show_screen(SCREEN_TIMER_SET);
  } else if (s->kind == SLOT_STOPWATCH) {
    s->running   = 0;
    s->elapsed   = 0;
    s->start_ts  = 0;
    s->last_lap  = 0;
    s->lap_count = 0;
    persist_slot(s_open_slot);
    refresh_home_menu();
    refresh_slot_screen();
  }
}

static void slot_up_click(ClickRecognizerRef r, void *ctx) {
  slot_lap(s_open_slot);
  refresh_slot_screen();
}

// SW の Lap 履歴一覧 (SCREEN_LAPS) へ。タイマーには割当なし。
static void slot_down_click(ClickRecognizerRef r, void *ctx) {
  if (s_open_slot < 0 || s_slots[s_open_slot].kind != SLOT_STOPWATCH) return;
  show_screen(SCREEN_LAPS);
}

static void slot_back_click(ClickRecognizerRef r, void *ctx) {
  show_screen(SCREEN_HOME);
}

static void slot_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_SELECT, slot_select_click);
  window_long_click_subscribe(BUTTON_ID_SELECT, 700, slot_select_long_click, NULL);
  window_single_click_subscribe(BUTTON_ID_UP, slot_up_click);
  window_single_click_subscribe(BUTTON_ID_DOWN, slot_down_click);
  window_single_click_subscribe(BUTTON_ID_BACK, slot_back_click);
}

// ---------------------------------------------------------------------------
// SCREEN_LAPS (SW の Lap 履歴一覧。ANSWER/WEATHER と同じ共有レイヤーを使う)
// ---------------------------------------------------------------------------
static void refresh_laps_screen(void) {
  if (s_open_slot < 0 || s_slots[s_open_slot].kind != SLOT_STOPWATCH) return;
  Slot *s = &s_slots[s_open_slot];
  char body[512];
  size_t len = 0;
  body[0] = '\0';
  if (s->lap_count == 0) {
    snprintf(body, sizeof(body), "\xe3\x83\xa9\xe3\x83\x83\xe3\x83\x97\xe3\x81\xaa\xe3\x81\x97");
    // UTF-8: "ラップなし"
  } else {
    for (int i = 0; i < s->lap_count; i++) {
      char lbuf[12];
      format_hms(lbuf, sizeof(lbuf), s->laps[i]);
      len += snprintf(body + len, sizeof(body) - len, "Lap %d: %s\n", i + 1, lbuf);
      if (len >= sizeof(body)) break;
    }
  }
  set_answer_style_content("Lap", body, "BACK: \xe6\x88\xbb\xe3\x82\x8b");  // UTF-8: "BACK: 戻る"
}

static void refresh_heard_screen(void) {
  set_answer_style_content("\xe8\x81\x9e\xe3\x81\x8d\xe5\x8f\x96\xe3\x82\x8a", s_query_buf,
                           "SEL:\xe9\x80\x81\xe3\x82\x8b BACK:\xe8\xa8\x80\xe3\x81\x84\xe7\x9b\xb4\xe3\x81\x99");
  // UTF-8: "聞き取り" / "SEL:送る BACK:言い直す"
}

// 聞き取り中は画面の下にシステムの「Listening」が出て下部の帯を隠すので、操作は本文に書く
static void refresh_listen_screen(void) {
  set_answer_style_content("\xe8\x81\x9e\xe3\x81\x8d\xe5\x8f\x96\xe3\x82\x8a", s_listen == ListenOn
      ? "\xe8\xa9\xb1\xe3\x81\x97\xe3\x81\xa6\xe3\x81\x8f\xe3\x81\xa0\xe3\x81\x95\xe3\x81\x84\n\nSEL:\xe7\xb5\x82\xe3\x82\x8f\xe3\x82\x8b\nBACK:\xe3\x82\x84\xe3\x82\x81\xe3\x82\x8b"
      : "\xe6\xba\x96\xe5\x82\x99\xe4\xb8\xad...", "");
  // UTF-8: "聞き取り" / "話してください\n\nSEL:終わる\nBACK:やめる" / "準備中..."
}

static void refresh_transcribe_screen(void) {
  set_answer_style_content("\xe8\x81\x9e\xe3\x81\x8d\xe5\x8f\x96\xe3\x82\x8a",
      "\xe6\x96\x87\xe5\xad\x97\xe3\x81\xab\xe3\x81\x97\xe3\x81\xa6\xe3\x81\x84\xe3\x81\xbe\xe3\x81\x99...",
      "BACK:\xe3\x82\x84\xe3\x82\x81\xe3\x82\x8b");
  // UTF-8: "聞き取り" / "文字にしています..." / "BACK:やめる"
}

static void refresh_stt_fail_screen(void) {
  set_answer_style_content("\xe8\x81\x9e\xe3\x81\x8d\xe5\x8f\x96\xe3\x82\x8a", s_stt_err,
      "SEL:\xe5\x86\x8d\xe9\x80\x81 BACK:\xe8\xa8\x80\xe3\x81\x84\xe7\x9b\xb4\xe3\x81\x99");
  // UTF-8: "聞き取り" / "SEL:再送 BACK:言い直す"
}

// ---------------------------------------------------------------------------
// SCREEN_TIMER_SET (タイマー設定, 分秒ピッカー)
// ---------------------------------------------------------------------------
static void refresh_timer_set_screen(void) {
  static char min_buf[4];
  static char sec_buf[4];
  snprintf(min_buf, sizeof(min_buf), "%02d", s_ts_minutes);
  snprintf(sec_buf, sizeof(sec_buf), "%02d", s_ts_seconds);
  text_layer_set_text(s_tset_min_layer, min_buf);
  text_layer_set_text(s_tset_sec_layer, sec_buf);

  bool min_selected = (s_ts_field == 0);
  text_layer_set_background_color(s_tset_min_layer, min_selected ? GColorBlack : GColorWhite);
  text_layer_set_text_color(s_tset_min_layer, min_selected ? GColorWhite : GColorBlack);
  text_layer_set_background_color(s_tset_sec_layer, min_selected ? GColorWhite : GColorBlack);
  text_layer_set_text_color(s_tset_sec_layer, min_selected ? GColorBlack : GColorWhite);

  // ヒントは編集中フィールドで SEL の行き先が変わるので都度更新する
  text_layer_set_text(s_tset_hint_layer, min_selected
    ? "UP/DN:\xe5\xa2\x97\xe6\xb8\x9b SEL:\xe7\xa7\x92\xe3\x81\xb8"    // "UP/DN:増減 SEL:秒へ"
    : "UP/DN:\xe5\xa2\x97\xe6\xb8\x9b SEL:\xe7\xa2\xba\xe8\xaa\x8d\xe3\x81\xb8");  // "UP/DN:増減 SEL:確認へ"
}

// 秒は10秒刻み（0/10/.../50）で選ぶ。
#define TSET_SECOND_STEP 10

// Wakeup API は30秒未満を予約できず、handle_timer_set() がその場合
// TIMER_MIN_SECONDS(30) に黙って切り上げてしまう。ピッカーで30秒未満を
// 選べてしまうと「10秒を選んだのに30秒になる」という見た目と結果の食い違い
// が起きるため、分=0のときは秒を30未満に選べないようにする。
static void tset_clamp_min_duration(void) {
  if (s_ts_minutes == 0 && s_ts_seconds < TIMER_MIN_SECONDS) {
    s_ts_seconds = TIMER_MIN_SECONDS;
  }
}

static void tset_up_click(ClickRecognizerRef r, void *ctx) {
  if (s_ts_field == 0) {
    s_ts_minutes = (s_ts_minutes + 1) % 181;
  } else {
    s_ts_seconds = (s_ts_seconds + TSET_SECOND_STEP) % 60;
  }
  tset_clamp_min_duration();
  refresh_timer_set_screen();
}

static void tset_down_click(ClickRecognizerRef r, void *ctx) {
  if (s_ts_field == 0) {
    s_ts_minutes = (s_ts_minutes + 180) % 181;
  } else {
    s_ts_seconds = (s_ts_seconds + (60 - TSET_SECOND_STEP)) % 60;
  }
  tset_clamp_min_duration();
  refresh_timer_set_screen();
}

// SELECT 短押しは「分→秒→確認画面」と前に進むだけにする（長押しでの確定は
// 直感に反するという指摘を受け、専用の確認ビュー SCREEN_TIMER_CONFIRM へ
// 遷移させる方式に変更した）。確認画面で BACK を押すと分の入力からやり直せる。
static void tset_select_click(ClickRecognizerRef r, void *ctx) {
  if (s_ts_field == 0) {
    s_ts_field = 1;
    refresh_timer_set_screen();
  } else {
    show_screen(SCREEN_TIMER_CONFIRM);
  }
}

// 秒を編集中の BACK は一段階戻って分編集へ（キャンセルではない）。
// 分編集中の BACK のみ HOME へ戻る（キャンセル）。
static void tset_back_click(ClickRecognizerRef r, void *ctx) {
  if (s_ts_field == 1) {
    s_ts_field = 0;
    refresh_timer_set_screen();
  } else {
    show_screen(SCREEN_HOME);
  }
}

static void tset_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_UP, tset_up_click);
  window_single_click_subscribe(BUTTON_ID_DOWN, tset_down_click);
  window_single_click_subscribe(BUTTON_ID_SELECT, tset_select_click);
  window_single_click_subscribe(BUTTON_ID_BACK, tset_back_click);
}

// ---------------------------------------------------------------------------
// SCREEN_TIMER_CONFIRM (分秒ピッカーの確定画面。長押しの代わりに明示的な
// 確認ステップを設ける)。表示は SCREEN_SLOT と同じレイヤーを再利用する
// （幅の狭い s_tset_min_layer 等を流用すると ADR-026 と同じ省略記号の
// 問題が再発するため、フル幅の s_slot_* 側を使う）。
// ---------------------------------------------------------------------------
static void refresh_timer_confirm_screen(void) {
  text_layer_set_text(s_slot_title_layer,
    "\xe7\xa2\xba\xe8\xaa\x8d");  // UTF-8: "確認"
  static char value_buf[16];
  snprintf(value_buf, sizeof(value_buf), "%02d:%02d", s_ts_minutes, s_ts_seconds);
  text_layer_set_text(s_slot_time_layer, value_buf);
  text_layer_set_text(s_slot_sub_layer,
    "\xe3\x81\x93\xe3\x81\xae\xe6\x99\x82\xe9\x96\x93\xe3\x81\xa7\xe9\x96\x8b"
    "\xe5\xa7\x8b\xe3\x81\x97\xe3\x81\xbe\xe3\x81\x99\xe3\x81\x8b\xef\xbc\x9f");
    // UTF-8: "この時間で開始しますか？"
  text_layer_set_text(s_slot_hint_layer,
    "SEL:\xe9\x96\x8b\xe5\xa7\x8b BACK:\xe3\x82\x84\xe3\x82\x8a\xe7\x9b\xb4\xe3\x81\x99");
    // UTF-8: "SEL:開始 BACK:やり直す"
}

// リセット（slot_select_long_click）が既存タイマーを削除してからこの
// ピッカーへ進む設計になったため（ADR-033）、この時点で s_open_slot が
// 既存タイマーを指していることはなく、常に新規作成として扱ってよい。
static void tconfirm_select_click(ClickRecognizerRef r, void *ctx) {
  int32_t seconds = (int32_t)(s_ts_minutes * 60 + s_ts_seconds);
  int idx = handle_timer_set(seconds, NULL, false);
  if (idx >= 0) {
    s_open_slot = idx;
    show_screen(SCREEN_SLOT);
  } else {
    show_screen(SCREEN_HOME);
  }
}

// やり直す場合は分の入力からやり直す（値は保持したまま）
static void tconfirm_back_click(ClickRecognizerRef r, void *ctx) {
  s_ts_field = 0;
  show_screen(SCREEN_TIMER_SET);
}

static void tconfirm_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_SELECT, tconfirm_select_click);
  window_single_click_subscribe(BUTTON_ID_BACK, tconfirm_back_click);
}

// ---------------------------------------------------------------------------
// SCREEN_ALARM (タイマー満了。止めるまでバイブを繰り返す)
// ---------------------------------------------------------------------------
static void refresh_alarm_screen(void) {
  text_layer_set_text(s_alarm_msg_layer,
    s_alarm_label[0] ? s_alarm_label
                      : "\xe3\x82\xbf\xe3\x82\xa4\xe3\x83\x9e\xe3\x83\xbc\xe7\xb5\x82\xe4\xba\x86");
                      // "タイマー終了"
}

static void alarm_dismiss_click(ClickRecognizerRef r, void *ctx) {
  stop_alarm_vibration();
  show_screen(SCREEN_HOME);
}

static void alarm_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_SELECT, alarm_dismiss_click);
  window_single_click_subscribe(BUTTON_ID_BACK, alarm_dismiss_click);
  window_single_click_subscribe(BUTTON_ID_UP, alarm_dismiss_click);
  window_single_click_subscribe(BUTTON_ID_DOWN, alarm_dismiss_click);
}

// ---------------------------------------------------------------------------
// Menu row callbacks
// ---------------------------------------------------------------------------
static void menu_row_talk(void) {
  start_listening();
}

// ---------------------------------------------------------------------------
// 別のアプリを開く（ADR-053）。ウォッチだけでは開けないので、PKJS に頼む
// ---------------------------------------------------------------------------
static AppTimer *s_app_timer;       // NULL = 開くのを待っていない
static int       s_app_dropped;     // 待つのをやめたが、失敗の知らせがまだ来ていない依頼の数
static char      s_app_status[64];  // PKJS から届いた、開けなかった理由

static void app_wait_end(const char *status) {
  if (s_app_timer) {
    app_timer_cancel(s_app_timer);
    s_app_timer = NULL;
  }
  if (status) set_home_status(status);
}

static void app_give_up(void *ctx) {
  s_app_timer = NULL;
  set_home_status("\xe9\x96\x8b\xe3\x81\x91\xe3\x81\xbe\xe3\x81\x9b\xe3\x82\x93\xe3\x81\xa7\xe3\x81\x97\xe3\x81\x9f");
  // UTF-8: "開けませんでした"
}

static void app_ask(void *ctx) {
  s_app_timer = app_timer_register(APP_GIVE_UP_MS - APP_ASK_MS, app_give_up, NULL);
  set_home_status("\xe8\xa8\xb1\xe5\x8f\xaf\xe3\x81\xae\xe9\x80\x9a\xe7\x9f\xa5\xe3\x82\x92\xe7\xa2\xba\xe8\xaa\x8d");
  // UTF-8: "許可の通知を確認"
}

static void app_no_phone(void) {
  app_wait_end("\xe3\x82\xb9\xe3\x83\x9e\xe3\x83\x9b\xe3\x81\xa8\xe6\x9c\xaa\xe6\x8e\xa5\xe7\xb6\x9a");
  // UTF-8: "スマホと未接続"
}

static void menu_item_app(const HomeApp *app) {
  if (s_app_timer) return;  // もう頼んである
  if (!connection_service_peek_pebble_app_connection()) {
    app_no_phone();
    return;
  }
  char command[sizeof("open_app:") + APP_ID_LEN];
  snprintf(command, sizeof(command), "open_app:%s", app->id);
  if (!send_command(command)) {  // ほかのメッセージを送っている途中など。もう一度押せば開ける
    app_wait_end("\xe3\x82\x82\xe3\x81\x86\xe4\xb8\x80\xe5\xba\xa6\xe6\x8a\xbc\xe3\x81\x97\xe3\x81\xa6");
    // UTF-8: "もう一度押して"
    return;
  }
  s_app_timer = app_timer_register(APP_ASK_MS, app_ask, NULL);
  set_home_status("\xe9\x96\x8b\xe3\x81\x84\xe3\x81\xa6\xe3\x81\x84\xe3\x81\xbe\xe3\x81\x99\x2e\x2e\x2e");
  // UTF-8: "開いています..."
}

// 1 行に 1 つ、UUID の先頭 8 桁のすぐ後ろに名前。形の違う行は飛ばす
static void apps_parse(const char *list) {
  s_app_count = 0;
  while (*list && s_app_count < APP_MAX) {
    const char *end = strchr(list, '\n');
    size_t len = end ? (size_t)(end - list) : strlen(list);
    size_t id_len = strspn(list, "0123456789abcdef");
    if (id_len >= APP_ID_LEN && len > APP_ID_LEN && len - APP_ID_LEN < APP_NAME_SIZE) {
      HomeApp *app = &s_apps[s_app_count++];
      memcpy(app->id, list, APP_ID_LEN);
      app->id[APP_ID_LEN] = '\0';
      memcpy(app->name, list + APP_ID_LEN, len - APP_ID_LEN);
      app->name[len - APP_ID_LEN] = '\0';
    }
    if (!end) break;
    list = end + 1;
  }
}

static void apps_load(void) {
  char list[APP_LIST_SIZE];
  if (!persist_exists(PERSIST_KEY_APPS)) return;
  persist_read_string(PERSIST_KEY_APPS, list, sizeof(list));
  apps_parse(list);
}

static void handle_apps(const char *list) {
  char saved[APP_LIST_SIZE] = "";
  if (strlen(list) >= sizeof(saved)) return;
  if (persist_exists(PERSIST_KEY_APPS)) persist_read_string(PERSIST_KEY_APPS, saved, sizeof(saved));
  if (strcmp(list, saved) == 0) return;
  persist_write_string(PERSIST_KEY_APPS, list);
  if (!s_home_menu_layer) {  // 閉じる途中
    apps_parse(list);
    return;
  }

  // 行の数が変わっても、選んでいる項目を変えない。その項目がなくなったら先頭に戻す
  uint16_t selected = menu_layer_get_selected_index(s_home_menu_layer).row;
  const MenuRow *row = home_row(selected);
  char id[APP_ID_LEN + 1] = "";
  if (home_app(selected)) strcpy(id, home_app(selected)->id);
  apps_parse(list);
  uint16_t moved = 0;
  for (uint16_t i = 0; i < home_row_count(); i++) {
    const HomeApp *app = home_app(i);
    if (app ? strcmp(app->id, id) == 0 : home_row(i) == row) {
      moved = i;
      break;
    }
  }
  refresh_home_menu();
  if (moved != selected) {
    menu_layer_set_selected_index(s_home_menu_layer, MenuIndex(0, moved), MenuRowAlignCenter, false);
  }
}

// 失敗の知らせが来た。待つのをやめた依頼のものなら false。知らせは頼んだ順に来るとみなす
static bool app_failed(void) {
  if (s_app_dropped == 0) return true;
  s_app_dropped--;
  return false;
}

static void handle_app_status(const char *status) {
  if (!app_failed()) return;
  if (!s_app_timer) return;  // あきらめたあとに届いた
  strncpy(s_app_status, status, sizeof(s_app_status) - 1);
  s_app_status[sizeof(s_app_status) - 1] = '\0';
  app_wait_end(s_app_status);
}

static void menu_item_history(void) {
  if (s_hist_len > 0) {
    s_hist_view = s_hist_len - 1;
    show_screen(SCREEN_ANSWER);
  } else {
    set_home_status("\xe5\xb1\xa5\xe6\xad\xb4\xe3\x81\xaa\xe3\x81\x97");  // "履歴なし"
  }
}

// 未設定ならタイマー設定画面(分秒ピッカー)へ、設定済みなら専用ビュー
// (SCREEN_SLOT) を開く。タイマーは同時に1件までしか保持できない。
static void menu_item_timer(void) {
  for (int i = 0; i < SLOT_COUNT; i++) {
    if (s_slots[i].kind == SLOT_TIMER) {
      s_open_slot = i;
      show_screen(SCREEN_SLOT);
      return;
    }
  }
  s_open_slot  = -1;  // 新規作成であって既存タイマーの編集ではないことを明示
  s_ts_minutes = TSET_DEFAULT_MINUTES;
  s_ts_seconds = TSET_DEFAULT_SECONDS;
  s_ts_field   = 0;
  show_screen(SCREEN_TIMER_SET);
}

// 未設定なら即座にストップウォッチを開始、設定済みなら専用ビューを開く
// 未設定なら 0秒・停止状態で新規作成する（HOME からのボタン操作では
// オートスタートしない。ADR-034）。音声経由の start_stopwatch
// （handle_stopwatch_start）は従来どおり即座に計測を開始する — 「今から
// 計測して」という発話の意図に対応するため、この関数とはロジックを共有
// しない。
static void menu_item_stopwatch(void) {
  for (int i = 0; i < SLOT_COUNT; i++) {
    if (s_slots[i].kind == SLOT_STOPWATCH) {
      s_open_slot = i;
      show_screen(SCREEN_SLOT);
      return;
    }
  }
  int idx = find_free_slot();
  if (idx < 0) {
    set_home_status("\xe3\x82\xbf\xe3\x82\xa4\xe3\x83\x9e\xe3\x83\xbc\xe6\x9e\xa0"
                    "\xe6\xba\x80\xe6\x9d\xaf");  // UTF-8: "タイマー枠満杯"
    return;
  }
  Slot *s = &s_slots[idx];
  memset(s, 0, sizeof(Slot));
  s->kind      = SLOT_STOPWATCH;
  s->wakeup_id = -1;
  persist_slot(idx);
  refresh_home_menu();
  s_open_slot = idx;
  show_screen(SCREEN_SLOT);
}

// 音声を使わず「今日の天気を教えて」を送信する。既存の get_weather ツール（JS 側）が
// 応答するため、ここでは通常の音声質問と同じ send_query() の経路をそのまま再利用する。
// 応答表示は ANSWER でなく専用の SCREEN_WEATHER に出す (s_pending_weather 参照)。
static void menu_item_weather(void) {
  snprintf(s_query_buf, QUERY_BUF_SIZE, "%s",
    "\xe4\xbb\x8a\xe6\x97\xa5\xe3\x81\xae\xe5\xa4\xa9\xe6\xb0\x97\xe3\x82\x92"
    "\xe6\x95\x99\xe3\x81\x88\xe3\x81\xa6");
  // UTF-8: "今日の天気を教えて"
  s_pending_weather = true;
  send_query();
}

static void menu_select_callback(MenuLayer *menu, MenuIndex *index, void *ctx) {
  const HomeApp *app = home_app(index->row);
  if (app) {
    menu_item_app(app);
    return;
  }
  // 別の操作を始めたら、開くのを待つのをやめる。あとから届く文で、その操作の表示を消さない
  if (s_app_timer) {
    s_app_dropped++;
    app_wait_end("");
  }
  const MenuRow *row = home_row(index->row);
  if (row) row->callback();
}

// ---------------------------------------------------------------------------
// TickTimerService (home / slot-view foreground only; redraw recomputes from
// timestamps)
// ---------------------------------------------------------------------------
static void tick_handler(struct tm *tick_time, TimeUnits units_changed) {
  // フォアグラウンドにいる間は、実際の満了（target_ts 到達）を Wakeup の
  // 通知を待たずに検知する。30秒未満で再開したタイマー（ADR-035）は
  // Wakeup が30秒後にしか予約できないため、これがないと画面を見ていても
  // 満了に気づけない。
  for (int i = 0; i < SLOT_COUNT; i++) {
    Slot *s = &s_slots[i];
    if (s->kind == SLOT_TIMER && s->running && slot_display_seconds(s) <= 0) {
      handle_timer_fired(i, true);
    }
  }
  if (s_current_screen == SCREEN_HOME && s_home_menu_layer) {
    layer_mark_dirty(menu_layer_get_layer(s_home_menu_layer));
  } else if (s_current_screen == SCREEN_SLOT) {
    refresh_slot_screen();
  }
}

// ---------------------------------------------------------------------------
// Layer visibility
// ---------------------------------------------------------------------------
static void hide_all_screens(void) {
  layer_set_hidden(text_layer_get_layer(s_home_title_layer), true);
  layer_set_hidden(menu_layer_get_layer(s_home_menu_layer), true);
  layer_set_hidden(text_layer_get_layer(s_home_status_layer), true);
  layer_set_hidden(text_layer_get_layer(s_loading_title_layer), true);
  layer_set_hidden(text_layer_get_layer(s_loading_msg_layer), true);
  layer_set_hidden(text_layer_get_layer(s_answer_title_layer), true);
  layer_set_hidden(scroll_layer_get_layer(s_answer_scroll_layer), true);
  layer_set_hidden(text_layer_get_layer(s_answer_hint_layer), true);
  layer_set_hidden(s_heard_bar_layer, true);
  layer_set_hidden(text_layer_get_layer(s_slot_title_layer), true);
  layer_set_hidden(text_layer_get_layer(s_slot_time_layer), true);
  layer_set_hidden(text_layer_get_layer(s_slot_sub_layer), true);
  layer_set_hidden(text_layer_get_layer(s_slot_hint_layer), true);
  layer_remove_from_parent(menu_layer_get_layer(s_settings_menu_layer));
  layer_set_hidden(text_layer_get_layer(s_tset_title_layer), true);
  layer_set_hidden(text_layer_get_layer(s_tset_min_layer), true);
  layer_set_hidden(text_layer_get_layer(s_tset_colon_layer), true);
  layer_set_hidden(text_layer_get_layer(s_tset_sec_layer), true);
  layer_set_hidden(text_layer_get_layer(s_tset_hint_layer), true);
  layer_set_hidden(text_layer_get_layer(s_alarm_title_layer), true);
  layer_set_hidden(text_layer_get_layer(s_alarm_msg_layer), true);
  layer_set_hidden(text_layer_get_layer(s_alarm_hint_layer), true);
}

// ---------------------------------------------------------------------------
// Click handlers (ANSWER / WEATHER / LOADING)
// ---------------------------------------------------------------------------
// 中ボタン: 読み上げ中なら止め、止まっていれば表示中の回答を読み上げる（ADR-038）
static void answer_select_click(ClickRecognizerRef r, void *ctx) {
  if (pcm_player_stats()->state != PcmPlayerIdle) {
    speak_stop();
    return;
  }
  if (s_current_screen == SCREEN_WEATHER) {
    speak_start(s_response_buf);
  } else if (s_hist_len > 0) {
    speak_start(s_hist[s_hist_view].a);
  }
}

static void answer_back_click(ClickRecognizerRef r, void *ctx) {
  show_screen(SCREEN_HOME);
}

static void answer_up_click(ClickRecognizerRef r, void *ctx) {
  GPoint offset = scroll_layer_get_content_offset(s_answer_scroll_layer);
  offset.y += 30;
  if (offset.y > 0) offset.y = 0;
  scroll_layer_set_content_offset(s_answer_scroll_layer, offset, true);
}

static void answer_down_click(ClickRecognizerRef r, void *ctx) {
  GPoint offset = scroll_layer_get_content_offset(s_answer_scroll_layer);
  offset.y -= 30;
  scroll_layer_set_content_offset(s_answer_scroll_layer, offset, true);
}

static void answer_up_long_click(ClickRecognizerRef r, void *ctx) {
  if (s_hist_view > 0) {
    speak_stop();
    s_hist_view--;
    refresh_answer_screen();
  }
}

static void answer_down_long_click(ClickRecognizerRef r, void *ctx) {
  if (s_hist_view < s_hist_len - 1) {
    speak_stop();
    s_hist_view++;
    refresh_answer_screen();
  }
}

static void answer_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_SELECT, answer_select_click);
  window_single_click_subscribe(BUTTON_ID_BACK, answer_back_click);
  window_single_click_subscribe(BUTTON_ID_UP, answer_up_click);
  window_single_click_subscribe(BUTTON_ID_DOWN, answer_down_click);
  window_long_click_subscribe(BUTTON_ID_UP, 500, answer_up_long_click, NULL);
  window_long_click_subscribe(BUTTON_ID_DOWN, 500, answer_down_long_click, NULL);
}

// 天気は単発の応答表示のため、履歴前後移動・リセットの長押しはバインドしない
// ---------------------------------------------------------------------------
// Settings (音量・話す速さ。ADR-038、一覧は ADR-055)
// ---------------------------------------------------------------------------
static void set_volume(int v) {
  if (v < SPEAK_VOLUME_STEP) v = SPEAK_VOLUME_STEP;
  if (v > 100) v = 100;
  s_volume = (uint8_t)v;
  pcm_player_set_volume(s_volume);
  persist_write_int(PERSIST_KEY_VOLUME, s_volume);
  refresh_setting_screen();
}

// 話す速さ（百分率）。読み上げのたびに PKJS へ送る
static const uint8_t SPEEDS[] = { 80, 100, 125, 150, 175 };
#define SPEED_COUNT ((int)(sizeof(SPEEDS) / sizeof(SPEEDS[0])))

static int speed_index(void) {
  for (int i = 0; i < SPEED_COUNT; i++) if (SPEEDS[i] >= s_speed) return i;
  return SPEED_COUNT - 1;
}

static void step_speed(int delta) {
  int i = speed_index() + delta;
  if (i < 0) i = 0;
  if (i >= SPEED_COUNT) i = SPEED_COUNT - 1;
  s_speed = SPEEDS[i];
  persist_write_int(PERSIST_KEY_SPEED, s_speed);
  refresh_setting_screen();
}

static void setting_up_click(ClickRecognizerRef r, void *ctx) {
  if (s_settings_speed) step_speed(1);
  else set_volume((int)s_volume + SPEAK_VOLUME_STEP);
}

static void setting_down_click(ClickRecognizerRef r, void *ctx) {
  if (s_settings_speed) step_speed(-1);
  else set_volume((int)s_volume - SPEAK_VOLUME_STEP);
}

// 試しの声。読み上げ中なら止める
static void setting_select_click(ClickRecognizerRef r, void *ctx) {
  if (pcm_player_stats()->state != PcmPlayerIdle) {
    speak_stop();
    return;
  }
  speak_start(s_settings_speed
    ? "\xe3\x81\x93\xe3\x81\xae\xe9\x80\x9f\xe3\x81\x95\xe3\x81\xa7\xe8\xaa\xad\xe3\x81\xbf\xe4\xb8\x8a\xe3\x81\x92\xe3\x81\xbe\xe3\x81\x99\xe3\x80\x82"  // UTF-8: "この速さで読み上げます。"
    : "\xe3\x81\x93\xe3\x81\xae\xe9\x9f\xb3\xe9\x87\x8f\xe3\x81\xa7\xe8\xaa\xad\xe3\x81\xbf\xe4\xb8\x8a\xe3\x81\x92\xe3\x81\xbe\xe3\x81\x99\xe3\x80\x82");
  // UTF-8: "この音量で読み上げます。"
}

static void setting_back_click(ClickRecognizerRef r, void *ctx) {
  show_screen(SCREEN_SETTINGS);
}

static void setting_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_SELECT, setting_select_click);
  window_single_click_subscribe(BUTTON_ID_BACK, setting_back_click);
  window_single_repeating_click_subscribe(BUTTON_ID_UP, 300, setting_up_click);
  window_single_repeating_click_subscribe(BUTTON_ID_DOWN, 300, setting_down_click);
}

static void refresh_setting_screen(void) {
  static char val[8];
  if (s_settings_speed) {
    snprintf(val, sizeof(val), "%d.%02d", s_speed / 100, s_speed % 100);
  } else {
    snprintf(val, sizeof(val), "%d", (int)s_volume);
  }
  text_layer_set_text(s_slot_title_layer, s_settings_speed
    ? "\xe8\xa9\xb1\xe3\x81\x99\xe9\x80\x9f\xe3\x81\x95"   // UTF-8: "話す速さ"
    : "\xe9\x9f\xb3\xe9\x87\x8f");  // UTF-8: "音量"
  text_layer_set_text(s_slot_time_layer, val);
  text_layer_set_text(s_slot_sub_layer, s_settings_speed
    ? "\xe8\xaa\xad\xe3\x81\xbf\xe4\xb8\x8a\xe3\x81\x92\xe3\x81\xae\xe9\x80\x9f\xe3\x81\x95"   // UTF-8: "読み上げの速さ"
    : "\xe8\xaa\xad\xe3\x81\xbf\xe4\xb8\x8a\xe3\x81\x92\xe3\x81\xae\xe9\x9f\xb3\xe9\x87\x8f");  // UTF-8: "読み上げの音量"
  text_layer_set_text(s_slot_hint_layer, "UP/DN:\xe5\xa4\x89\xe6\x9b\xb4 SEL:\xe8\xa9\xa6\xe3\x81\x99");
  // UTF-8: "UP/DN:変更 SEL:試す"
}

static void setting_open_volume(void) {
  s_settings_speed = false;
  show_screen(SCREEN_SETTING);
}

static void setting_open_speed(void) {
  s_settings_speed = true;
  show_screen(SCREEN_SETTING);
}

static const char *volume_subtitle(void) {
  static char buf[8];
  snprintf(buf, sizeof(buf), "%d", (int)s_volume);
  return buf;
}

static const char *speed_subtitle(void) {
  static char buf[12];
  snprintf(buf, sizeof(buf), "%d.%02d\xe5\x80\x8d", s_speed / 100, s_speed % 100);
  // UTF-8: "%d.%02d倍"
  return buf;
}

// 会話を消す（ADR-056）。スマホの会話が消えたと返事が来てから、ウォッチの履歴を消す。
// 先にウォッチだけ消すと、スマホに残った会話が次の質問と一緒に送られる
static void clear_timer_cancel(void) {
  if (s_clear_timer) app_timer_cancel(s_clear_timer);
  s_clear_timer = NULL;
}

static void clear_set(ClearState state) {
  clear_timer_cancel();
  s_clear = state;
  if (s_current_screen == SCREEN_CLEAR) refresh_clear_screen();
}

static void clear_timeout(void *ctx) {
  s_clear_timer = NULL;
  clear_set(ClearFailed);
}

// 遅れて届くこともある。スマホ側はもう消えているので、どの画面にいても合わせて消す
static void handle_cleared(void) {
  clear_timer_cancel();
  clear_history();
  if (s_current_screen == SCREEN_CLEAR || s_current_screen == SCREEN_SETTINGS) {
    show_screen(SCREEN_SETTINGS);
  } else if (s_current_screen == SCREEN_ANSWER) {
    show_screen(SCREEN_HOME);
  }
}

static void clear_select_click(ClickRecognizerRef r, void *ctx) {
  if (s_clear == ClearWaiting) return;
  if (!connection_service_peek_pebble_app_connection() || !send_command("reset")) {
    clear_set(ClearFailed);
    return;
  }
  clear_set(ClearWaiting);
  s_clear_timer = app_timer_register(CLEAR_TIMEOUT_MS, clear_timeout, NULL);
}

static void clear_back_click(ClickRecognizerRef r, void *ctx) {
  show_screen(SCREEN_SETTINGS);
}

static void clear_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_SELECT, clear_select_click);
  window_single_click_subscribe(BUTTON_ID_BACK, clear_back_click);
}

static void refresh_clear_screen(void) {
  static char count[8];
  snprintf(count, sizeof(count), "%d", s_hist_len);
  text_layer_set_text(s_slot_title_layer, "\xe7\xa2\xba\xe8\xaa\x8d");  // UTF-8: "確認"
  text_layer_set_text(s_slot_time_layer, count);
  switch (s_clear) {
    case ClearAsk:
      text_layer_set_text(s_slot_sub_layer, "\xe4\xbb\xb6\xe3\x81\xae\xe4\xbc\x9a\xe8\xa9\xb1\xe3\x82\x92\xe6\xb6\x88\xe3\x81\x97\xe3\x81\xbe\xe3\x81\x99\xe3\x81\x8b\xef\xbc\x9f");  // UTF-8: "件の会話を消しますか？"
      text_layer_set_text(s_slot_hint_layer, "SEL:\xe6\xb6\x88\xe3\x81\x99 BACK:\xe3\x82\x84\xe3\x82\x81\xe3\x82\x8b");  // UTF-8: "SEL:消す BACK:やめる"
      break;
    case ClearWaiting:
      text_layer_set_text(s_slot_sub_layer, "\xe6\xb6\x88\xe3\x81\x97\xe3\x81\xa6\xe3\x81\x84\xe3\x81\xbe\xe3\x81\x99...");  // UTF-8: "消しています..."
      text_layer_set_text(s_slot_hint_layer, "");
      break;
    case ClearFailed:
      text_layer_set_text(s_slot_sub_layer, "\xe3\x81\xa4\xe3\x81\xaa\xe3\x81\x8c\xe3\x82\x89\xe3\x81\x9a\xe3\x80\x81\xe6\xb6\x88\xe3\x81\x9b\xe3\x81\xbe\xe3\x81\x9b\xe3\x82\x93");  // UTF-8: "つながらず、消せません"
      text_layer_set_text(s_slot_hint_layer, "SEL:\xe3\x82\x82\xe3\x81\x86\xe4\xb8\x80\xe5\xba\xa6 BACK:\xe6\x88\xbb\xe3\x82\x8b");  // UTF-8: "SEL:もう一度 BACK:戻る"
      break;
  }
}

static void setting_open_clear(void) {
  if (s_hist_len == 0) return;
  s_clear = ClearAsk;
  show_screen(SCREEN_CLEAR);
}

static const char *clear_subtitle(void) {
  static char buf[12];
  if (s_hist_len == 0) return "\xe4\xbc\x9a\xe8\xa9\xb1\xe3\x81\xaa\xe3\x81\x97";  // UTF-8: "会話なし"
  snprintf(buf, sizeof(buf), "%d\xe4\xbb\xb6", s_hist_len);  // UTF-8: "%d件"
  return buf;
}

// 設定の一覧（ADR-055）。項目の追加は配列への追記だけで済む
static const MenuRow s_settings_rows[] = {
  { "\xe9\x9f\xb3\xe9\x87\x8f", setting_open_volume, volume_subtitle, NULL },
  // UTF-8: "音量"
  { "\xe8\xa9\xb1\xe3\x81\x99\xe9\x80\x9f\xe3\x81\x95", setting_open_speed, speed_subtitle, NULL },
  // UTF-8: "話す速さ"
  { "\xe4\xbc\x9a\xe8\xa9\xb1\xe3\x82\x92\xe6\xb6\x88\xe3\x81\x99", setting_open_clear, clear_subtitle, NULL },
  // UTF-8: "会話を消す"
};

static uint16_t settings_get_num_rows(MenuLayer *menu, uint16_t section, void *ctx) {
  return ARRAY_LENGTH(s_settings_rows);
}

static void settings_draw_row(GContext *ctx, const Layer *cell_layer,
                              MenuIndex *index, void *data) {
  if (index->row >= ARRAY_LENGTH(s_settings_rows)) return;
  const MenuRow *row = &s_settings_rows[index->row];
  menu_cell_basic_draw(ctx, cell_layer, row->title, row->subtitle(), NULL);
}

static void settings_select_callback(MenuLayer *menu, MenuIndex *index, void *ctx) {
  if (index->row < ARRAY_LENGTH(s_settings_rows)) s_settings_rows[index->row].callback();
}

static void settings_back_click(ClickRecognizerRef r, void *ctx) {
  show_screen(SCREEN_HOME);
}

static void settings_up_click(ClickRecognizerRef r, void *ctx) {
  menu_step(s_settings_menu_layer, ARRAY_LENGTH(s_settings_rows), -1);
}

static void settings_down_click(ClickRecognizerRef r, void *ctx) {
  menu_step(s_settings_menu_layer, ARRAY_LENGTH(s_settings_rows), 1);
}

static void settings_click_config(void *ctx) {
  if (s_settings_menu_ccp) s_settings_menu_ccp(ctx);
  window_single_click_subscribe(BUTTON_ID_BACK, settings_back_click);
  window_single_click_subscribe(BUTTON_ID_UP, settings_up_click);
  window_single_click_subscribe(BUTTON_ID_DOWN, settings_down_click);
}

// HOME から開いたときは先頭の行から。値の画面から戻ったときは、選んでいた行のまま
static void menu_item_settings(void) {
  menu_layer_set_selected_index(s_settings_menu_layer, MenuIndex(0, 0), MenuRowAlignTop, false);
  show_screen(SCREEN_SETTINGS);
}

static void weather_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_SELECT, answer_select_click);
  window_single_click_subscribe(BUTTON_ID_BACK, answer_back_click);
  window_single_click_subscribe(BUTTON_ID_UP, answer_up_click);
  window_single_click_subscribe(BUTTON_ID_DOWN, answer_down_click);
}

// Lap 一覧は HOME でなく SLOT (ストップウォッチ操作画面) へ戻る
static void laps_back_click(ClickRecognizerRef r, void *ctx) {
  show_screen(SCREEN_SLOT);
}

static void laps_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_SELECT, laps_back_click);
  window_single_click_subscribe(BUTTON_ID_BACK, laps_back_click);
  window_single_click_subscribe(BUTTON_ID_UP, answer_up_click);
  window_single_click_subscribe(BUTTON_ID_DOWN, answer_down_click);
}

// LOADING 中は「操作無効」の仕様どおり BACK も含めて何も起きないようにする。
// 何もサブスクライブしないと BACK はデフォルトの「ウィンドウを閉じる」動作にフォール
// バックしてしまい、リクエスト中にアプリが終了できてしまうため明示的に無効化する。
static void noop_click(ClickRecognizerRef r, void *ctx) {}

static void loading_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_BACK, noop_click);
}

// ---------------------------------------------------------------------------
// SCREEN_HEARD (聞き取った文を見せ、待ち時間が過ぎたら自動で送る。ADR-047)
// ---------------------------------------------------------------------------
static void heard_bar_draw(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  graphics_context_set_fill_color(ctx, GColorWhite);
  graphics_fill_rect(ctx, b, 0, GCornerNone);
  b.size.w = (int16_t)((int32_t)b.size.w * s_heard_left / ANIMATION_NORMALIZED_MAX);
  graphics_context_set_fill_color(ctx, GColorCobaltBlue);
  graphics_fill_rect(ctx, b, 0, GCornerNone);
}

static void heard_anim_update(Animation *anim, const AnimationProgress progress) {
  s_heard_left = ANIMATION_NORMALIZED_MAX - (int)progress;
  layer_mark_dirty(s_heard_bar_layer);
}

static const AnimationImplementation s_heard_anim_impl = { .update = heard_anim_update };

static void heard_anim_stopped(Animation *anim, bool finished, void *ctx) {
  if (anim != s_heard_anim) return;  // 取り消し済み
  s_heard_anim = NULL;               // 止まったアニメーションは SDK が破棄する
  if (finished) send_query();
}

static void heard_cancel(void) {
  if (!s_heard_anim) return;
  Animation *anim = s_heard_anim;
  s_heard_anim = NULL;  // 先に外し、stopped ハンドラで送らせない
  animation_unschedule(anim);
}

static void heard_start(void) {
  s_heard_left = ANIMATION_NORMALIZED_MAX;
  show_screen(SCREEN_HEARD);
  light_enable_interaction();
  s_heard_anim = animation_create();
  if (!s_heard_anim) {
    send_query();
    return;
  }
  animation_set_implementation(s_heard_anim, &s_heard_anim_impl);
  animation_set_duration(s_heard_anim, HEARD_WAIT_MS);
  animation_set_curve(s_heard_anim, AnimationCurveLinear);
  animation_set_handlers(s_heard_anim, (AnimationHandlers){ .stopped = heard_anim_stopped }, NULL);
  if (!animation_schedule(s_heard_anim)) {
    animation_destroy(s_heard_anim);
    s_heard_anim = NULL;
    send_query();
  }
}

static void heard_select_click(ClickRecognizerRef ref, void *ctx) {
  heard_cancel();
  send_query();
}

static void heard_back_click(ClickRecognizerRef ref, void *ctx) {
  heard_cancel();
  start_listening();
}

static void heard_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_SELECT, heard_select_click);
  window_single_click_subscribe(BUTTON_ID_BACK, heard_back_click);
}

// ---------------------------------------------------------------------------
// 音声入力の開始と、自前の聞き取り（ADR-051）
// ---------------------------------------------------------------------------
// マイクの音声は PKJS へ流れ、話し終わりの判定と文字にする処理は PKJS（stt.js）が行う。
// 結果は KEY_HEARD で届き、標準の Dictation と同じ SCREEN_HEARD へ進む。
static void start_dictation(void) {
  if (!s_dictation_session) {
    set_home_status("\xe3\x83\x9e\xe3\x82\xa4\xe3\x82\xaf\xe9\x9d\x9e\xe5\xaf\xbe\xe5\xbf\x9c");
    // UTF-8: "マイク非対応"
    show_screen(SCREEN_HOME);
    return;
  }
  if (dictation_session_start(s_dictation_session) != DictationSessionStatusSuccess) {
    set_home_status("\xe9\x9f\xb3\xe5\xa3\xb0\xe5\x85\xa5\xe5\x8a\x9b\xe3\x82\x92\xe9\x96\x8b\xe5\xa7\x8b\xe3\x81\xa7\xe3\x81\x8d\xe3\x81\x9a");
    // UTF-8: "音声入力を開始できず"
    show_screen(SCREEN_HOME);
  }
}

static bool send_command(const char *command) {
  DictionaryIterator *out;
  if (app_message_outbox_begin(&out) != APP_MSG_OK) return false;
  dict_write_cstring(out, KEY_COMMAND, command);
  return app_message_outbox_send() == APP_MSG_OK;
}

static void listen_timer_set(uint32_t ms, AppTimerCallback callback) {
  if (s_listen_timer) app_timer_cancel(s_listen_timer);
  s_listen_timer = ms ? app_timer_register(ms, callback, NULL) : NULL;
}

// 後片付けだけ。PKJS には知らせない
static void listen_reset(void) {
  listen_timer_set(0, NULL);
  if (mic_stream_to_phone_is_active()) mic_stream_to_phone_stop();
  s_listen = ListenOff;
}

// 途中でやめる。PKJS にも、ためた音声と要求を捨てさせる
static void listen_cancel(void) {
  if (s_listen == ListenOff) return;
  bool asked = s_listen != ListenWaiting;
  listen_reset();
  if (!asked) return;  // まだ何も頼んでいない
  send_command("listen_cancel");  // 届かなくても、次の聞き取りの開始で捨てられる
}

static void listen_to_home(const char *status) {
  listen_reset();
  set_home_status(status);
  show_screen(SCREEN_HOME);
}

static void stt_fail(const char *reason) {
  listen_reset();
  snprintf(s_stt_err, sizeof(s_stt_err),
           "\xe6\x96\x87\xe5\xad\x97\xe3\x81\xab\xe3\x81\xa7\xe3\x81\x8d\xe3\x81\x9a\n\n%s", reason);
  // UTF-8: "文字にできず\n\n%s"
  show_screen(SCREEN_STT_FAIL);
}

static void transcribe_timeout(void *ctx) {
  s_listen_timer = NULL;
  send_command("listen_cancel");
  stt_fail("no reply");
}

static void enter_transcribe(void) {
  if (mic_stream_to_phone_is_active()) mic_stream_to_phone_stop();
  s_listen = ListenTranscribing;
  listen_timer_set(TRANSCRIBE_TIMEOUT_MS, transcribe_timeout);
  show_screen(SCREEN_TRANSCRIBE);
}

static void listen_timeout(void *ctx) {
  s_listen_timer = NULL;
  listen_cancel();
  listen_to_home("\xe8\x81\x9e\xe3\x81\x8d\xe5\x8f\x96\xe3\x82\x8a\xe3\x81\x8c\xe4\xb8\xad\xe6\x96\xad");
  // UTF-8: "聞き取りが中断"
}

static int64_t now_ms(void) {
  time_t sec;
  uint16_t ms;
  time_ms(&sec, &ms);
  return (int64_t)sec * 1000 + ms;
}

static void mic_started(void *ctx) {
  if (s_listen != ListenStarting) return;
  s_listen = ListenOn;
  s_listen_on_ms = now_ms();
  refresh_listen_screen();
  light_enable_interaction();
}

static MicStreamStartResult listen_open_mic(void) {
  s_listen = ListenStarting;
  MicStreamStartResult result = mic_stream_to_phone_start((MicStreamHandlers){
    .started = mic_started,
    .stopped = mic_stopped,
  }, NULL);
  if (result != MicStreamStartOk) {
    APP_LOG(APP_LOG_LEVEL_WARNING, "mic start: %d", (int)result);
    s_listen = ListenOff;
    return result;
  }
  listen_timer_set(LISTEN_TIMEOUT_MS, listen_timeout);
  show_screen(SCREEN_LISTEN);
  return result;
}

static void listen_begin(void) {
  if (s_stt_own) {
    MicStreamStartResult result = listen_open_mic();
    if (result == MicStreamStartOk) return;
    if (result == MicStreamStartErrNotForeground) {  // 待っている間に、通知などが前に出た
      listen_to_home("\xe9\x80\x9a\xe7\x9f\xa5\xe3\x81\xaa\xe3\x81\xa9\xe3\x81\xa7\xe4\xb8\xad\xe6\x96\xad");
      // UTF-8: "通知などで中断"
      return;
    }
    // ほかの理由（古いファームウェア、スマホと未接続など）なら、標準の音声入力に任せる
  }
  if (s_current_screen == SCREEN_LISTEN) show_screen(SCREEN_HOME);
  start_dictation();
}

static void listen_wait_end(void) {
  if (s_listen != ListenWaiting) return;
  listen_reset();
  listen_begin();
}

static void listen_retry(void *ctx) {
  s_listen_timer = NULL;
  listen_wait_end();
}

// ms = 0 なら、phone_ready() を待つ
static void listen_wait(uint32_t ms) {
  s_listen = ListenWaiting;
  listen_timer_set(ms, listen_retry);
  show_screen(SCREEN_LISTEN);
}

// PKJS の準備ができたか、待つ上限が来た。待つのは起動ごとに 1 回だけで、このあとは待たずにマイクを頼む
static void phone_ready(void) {
  if (s_phone_ready) return;
  s_phone_ready = true;
  if (s_phone_timer) {
    app_timer_cancel(s_phone_timer);
    s_phone_timer = NULL;
  }
  listen_wait_end();
}

static void phone_ready_timeout(void *ctx) {
  s_phone_timer = NULL;
  phone_ready();
}

// アプリが自分で止めたとき以外に呼ばれる
static void mic_stopped(MicStreamStopReason reason, void *ctx) {
  if (s_listen != ListenStarting && s_listen != ListenOn) return;
  bool starting = s_listen == ListenStarting;
  bool phone = reason == MicStreamStopReasonPhone;
  APP_LOG(APP_LOG_LEVEL_WARNING, "mic stopped: %d%s", (int)reason, starting ? " (starting)" : "");
  if (phone && !s_listen_retried &&
      (starting || now_ms() - s_listen_on_ms < LISTEN_EARLY_STOP_MS)) {
    s_listen_retried = true;
    listen_wait(LISTEN_RETRY_MS);
    return;
  }
  listen_cancel();
  // どこで止まったかを、実機の画面で見分けられるように文を分ける
  if (phone && starting) {
    listen_to_home("\xe3\x83\x9e\xe3\x82\xa4\xe3\x82\xaf\xe3\x81\xae\xe8\xa8\xb1\xe5\x8f\xaf\xe3\x82\x92\xe7\xa2\xba\xe8\xaa\x8d");
    // UTF-8: "マイクの許可を確認"
  } else if (phone) {
    listen_to_home("\xe3\x82\xb9\xe3\x83\x9e\xe3\x83\x9b\xe5\x81\xb4\xe3\x81\xa7\xe4\xb8\xad\xe6\x96\xad");
    // UTF-8: "スマホ側で中断"
  } else if (reason == MicStreamStopReasonFocusLost) {
    listen_to_home("\xe9\x80\x9a\xe7\x9f\xa5\xe3\x81\xaa\xe3\x81\xa9\xe3\x81\xa7\xe4\xb8\xad\xe6\x96\xad");
    // UTF-8: "通知などで中断"
  } else {
    listen_to_home("\xe8\x81\x9e\xe3\x81\x8d\xe5\x8f\x96\xe3\x82\x8a\xe3\x81\x8c\xe4\xb8\xad\xe6\x96\xad");
    // UTF-8: "聞き取りが中断"
  }
}

static void start_listening(void) {
  if (s_stt_own) {
    listen_cancel();
    speak_stop();
    s_listen_retried = false;
    if (!s_phone_ready && connection_service_peek_pebble_app_connection()) {
      if (!s_phone_timer) s_phone_timer = app_timer_register(PHONE_READY_WAIT_MS, phone_ready_timeout, NULL);
      listen_wait(0);
      return;
    }
  }
  listen_begin();
}

static void handle_listen_message(const char *msg) {
  if (s_listen == ListenOff || s_listen == ListenWaiting) return;  // やめたあとに届いた
  if (strcmp(msg, "end") == 0) {
    if (s_listen != ListenTranscribing) enter_transcribe();
  } else if (strcmp(msg, "nospeech") == 0) {
    listen_to_home("\xe5\xa3\xb0\xe3\x82\x92\xe8\x81\x9e\xe3\x81\x8d\xe5\x8f\x96\xe3\x82\x8c\xe3\x81\x9a");
    // UTF-8: "声を聞き取れず"
  } else if (strncmp(msg, "err:", 4) == 0) {
    stt_fail(msg + 4);
  }
}

static void handle_heard(const char *text) {
  if (s_listen == ListenOff || s_listen == ListenWaiting) return;
  listen_reset();
  copy_utf8(s_query_buf, text, QUERY_BUF_SIZE);
  heard_start();
}

static void listen_select_click(ClickRecognizerRef ref, void *ctx) {
  if (s_listen != ListenOn) return;
  if (send_command("listen_end")) enter_transcribe();  // 送れなければ、話し終わりの判定に任せる
}

static void listen_back_click(ClickRecognizerRef ref, void *ctx) {
  set_home_status("");       // 自分でやめたので、前の失敗の文も残さない
  show_screen(SCREEN_HOME);  // show_screen() が聞き取りを取り消す
}

static void listen_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_SELECT, listen_select_click);
  window_single_click_subscribe(BUTTON_ID_BACK, listen_back_click);
}

// 同じ音声をもう一度送る
static void stt_fail_select_click(ClickRecognizerRef ref, void *ctx) {
  if (send_command("listen_retry")) enter_transcribe();
}

// 自前の認識が使えないときなので、言い直しは標準の音声入力で開く
static void stt_fail_back_click(ClickRecognizerRef ref, void *ctx) {
  show_screen(SCREEN_HOME);
  start_dictation();
}

static void stt_fail_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_SELECT, stt_fail_select_click);
  window_single_click_subscribe(BUTTON_ID_BACK, stt_fail_back_click);
}

// HOME: menu_layer_set_click_config_onto_window() が上書きする Click Config
// Provider に対し、BACK ボタンだけ明示的にサブスクライブし直す。BACK は本来
// 何もバインドしなければデフォルトで「ウィンドウを閉じる」動作にフォールバック
// するはずだが、音声認識サイクルを繰り返した後に反応しなくなる不具合が実機で
// 報告されたため、暗黙のデフォルト挙動に頼らず明示的なハンドラを持たせる
// （MenuLayer + カスタム BACK の定石パターン。参考: Pebble SDK issue の回避策）。
static void home_back_click(ClickRecognizerRef r, void *ctx) {
  window_stack_remove(s_window, true);
}

static void home_up_click(ClickRecognizerRef r, void *ctx) {
  menu_step(s_home_menu_layer, home_row_count(), -1);
}

static void home_down_click(ClickRecognizerRef r, void *ctx) {
  menu_step(s_home_menu_layer, home_row_count(), 1);
}

static void home_click_config_provider(void *context) {
  if (s_home_menu_ccp) {
    s_home_menu_ccp(context);
  }
  window_single_click_subscribe(BUTTON_ID_BACK, home_back_click);
  window_single_click_subscribe(BUTTON_ID_UP, home_up_click);
  window_single_click_subscribe(BUTTON_ID_DOWN, home_down_click);
}

// ---------------------------------------------------------------------------
// show_screen
// ---------------------------------------------------------------------------
static void show_screen(Screen screen) {
  speak_stop();  // 画面が変わったら読み上げを止める（ADR-036）
  if (screen != SCREEN_LISTEN && screen != SCREEN_TRANSCRIBE) listen_cancel();  // 聞き取り中も同じ（ADR-051）
  if (screen != SCREEN_CLEAR) clear_timer_cancel();
  heard_cancel();  // 聞き取りの確認中に別の画面（タイマー満了など）へ移ったら、送らない（ADR-047）
  s_current_screen = screen;
  hide_all_screens();

  if (screen == SCREEN_HOME || screen == SCREEN_SLOT) {
    tick_timer_service_subscribe(SECOND_UNIT, tick_handler);
  } else {
    tick_timer_service_unsubscribe();
  }

  switch (screen) {
    case SCREEN_HOME:
      layer_set_hidden(text_layer_get_layer(s_home_title_layer), false);
      layer_set_hidden(menu_layer_get_layer(s_home_menu_layer), false);
      layer_set_hidden(text_layer_get_layer(s_home_status_layer), false);
      menu_layer_reload_data(s_home_menu_layer);
      // 常に「話す」を初期選択にし、Select 即発話の起動感を維持する
      menu_layer_set_selected_index(s_home_menu_layer,
                                    MenuIndex(0, 0),
                                    MenuRowAlignTop, false);
      window_set_click_config_provider_with_context(
        s_window, home_click_config_provider, s_home_menu_layer);
      break;

    case SCREEN_HEARD:
      refresh_heard_screen();
      layer_set_hidden(text_layer_get_layer(s_answer_title_layer), false);
      layer_set_hidden(scroll_layer_get_layer(s_answer_scroll_layer), false);
      layer_set_hidden(text_layer_get_layer(s_answer_hint_layer), false);
      layer_set_hidden(s_heard_bar_layer, false);
      window_set_click_config_provider(s_window, heard_click_config);
      break;

    case SCREEN_LISTEN:
      refresh_listen_screen();
      layer_set_hidden(text_layer_get_layer(s_answer_title_layer), false);
      layer_set_hidden(scroll_layer_get_layer(s_answer_scroll_layer), false);
      window_set_click_config_provider(s_window, listen_click_config);
      break;

    case SCREEN_TRANSCRIBE:
      refresh_transcribe_screen();
      layer_set_hidden(text_layer_get_layer(s_answer_title_layer), false);
      layer_set_hidden(scroll_layer_get_layer(s_answer_scroll_layer), false);
      layer_set_hidden(text_layer_get_layer(s_answer_hint_layer), false);
      window_set_click_config_provider(s_window, listen_click_config);
      break;

    case SCREEN_STT_FAIL:
      refresh_stt_fail_screen();
      layer_set_hidden(text_layer_get_layer(s_answer_title_layer), false);
      layer_set_hidden(scroll_layer_get_layer(s_answer_scroll_layer), false);
      layer_set_hidden(text_layer_get_layer(s_answer_hint_layer), false);
      window_set_click_config_provider(s_window, stt_fail_click_config);
      break;

    case SCREEN_LOADING:
      layer_set_hidden(text_layer_get_layer(s_loading_title_layer), false);
      layer_set_hidden(text_layer_get_layer(s_loading_msg_layer), false);
      window_set_click_config_provider(s_window, loading_click_config);
      break;

    case SCREEN_ANSWER:
      refresh_answer_screen();
      layer_set_hidden(text_layer_get_layer(s_answer_title_layer), false);
      layer_set_hidden(scroll_layer_get_layer(s_answer_scroll_layer), false);
      layer_set_hidden(text_layer_get_layer(s_answer_hint_layer), false);
      window_set_click_config_provider(s_window, answer_click_config);
      break;

    case SCREEN_WEATHER:
      refresh_weather_screen();
      layer_set_hidden(text_layer_get_layer(s_answer_title_layer), false);
      layer_set_hidden(scroll_layer_get_layer(s_answer_scroll_layer), false);
      layer_set_hidden(text_layer_get_layer(s_answer_hint_layer), false);
      window_set_click_config_provider(s_window, weather_click_config);
      break;

    case SCREEN_SLOT:
      refresh_slot_screen();
      layer_set_hidden(text_layer_get_layer(s_slot_title_layer), false);
      layer_set_hidden(text_layer_get_layer(s_slot_time_layer), false);
      layer_set_hidden(text_layer_get_layer(s_slot_sub_layer), false);
      layer_set_hidden(text_layer_get_layer(s_slot_hint_layer), false);
      window_set_click_config_provider(s_window, slot_click_config);
      break;

    case SCREEN_TIMER_SET:
      refresh_timer_set_screen();
      layer_set_hidden(text_layer_get_layer(s_tset_title_layer), false);
      layer_set_hidden(text_layer_get_layer(s_tset_min_layer), false);
      layer_set_hidden(text_layer_get_layer(s_tset_colon_layer), false);
      layer_set_hidden(text_layer_get_layer(s_tset_sec_layer), false);
      layer_set_hidden(text_layer_get_layer(s_tset_hint_layer), false);
      window_set_click_config_provider(s_window, tset_click_config);
      break;

    case SCREEN_TIMER_CONFIRM:
      refresh_timer_confirm_screen();
      layer_set_hidden(text_layer_get_layer(s_slot_title_layer), false);
      layer_set_hidden(text_layer_get_layer(s_slot_time_layer), false);
      layer_set_hidden(text_layer_get_layer(s_slot_sub_layer), false);
      layer_set_hidden(text_layer_get_layer(s_slot_hint_layer), false);
      window_set_click_config_provider(s_window, tconfirm_click_config);
      break;

    case SCREEN_LAPS:
      refresh_laps_screen();
      layer_set_hidden(text_layer_get_layer(s_answer_title_layer), false);
      layer_set_hidden(scroll_layer_get_layer(s_answer_scroll_layer), false);
      layer_set_hidden(text_layer_get_layer(s_answer_hint_layer), false);
      window_set_click_config_provider(s_window, laps_click_config);
      break;

    case SCREEN_SETTINGS:
      text_layer_set_text(s_slot_title_layer, "\xe8\xa8\xad\xe5\xae\x9a");  // UTF-8: "設定"
      text_layer_set_text(s_slot_hint_layer, "SEL:\xe9\x81\xb8\xe3\x81\xb6 BACK:\xe6\x88\xbb\xe3\x82\x8b");  // UTF-8: "SEL:選ぶ BACK:戻る"
      menu_layer_reload_data(s_settings_menu_layer);
      layer_set_hidden(text_layer_get_layer(s_slot_title_layer), false);
      layer_add_child(window_get_root_layer(s_window), menu_layer_get_layer(s_settings_menu_layer));
      layer_set_hidden(text_layer_get_layer(s_slot_hint_layer), false);
      window_set_click_config_provider_with_context(
        s_window, settings_click_config, s_settings_menu_layer);
      break;

    case SCREEN_SETTING:
      refresh_setting_screen();
      layer_set_hidden(text_layer_get_layer(s_slot_title_layer), false);
      layer_set_hidden(text_layer_get_layer(s_slot_time_layer), false);
      layer_set_hidden(text_layer_get_layer(s_slot_sub_layer), false);
      layer_set_hidden(text_layer_get_layer(s_slot_hint_layer), false);
      window_set_click_config_provider(s_window, setting_click_config);
      break;

    case SCREEN_CLEAR:
      refresh_clear_screen();
      layer_set_hidden(text_layer_get_layer(s_slot_title_layer), false);
      layer_set_hidden(text_layer_get_layer(s_slot_time_layer), false);
      layer_set_hidden(text_layer_get_layer(s_slot_sub_layer), false);
      layer_set_hidden(text_layer_get_layer(s_slot_hint_layer), false);
      window_set_click_config_provider(s_window, clear_click_config);
      break;

    case SCREEN_ALARM:
      refresh_alarm_screen();
      layer_set_hidden(text_layer_get_layer(s_alarm_title_layer), false);
      layer_set_hidden(text_layer_get_layer(s_alarm_msg_layer), false);
      layer_set_hidden(text_layer_get_layer(s_alarm_hint_layer), false);
      window_set_click_config_provider(s_window, alarm_click_config);
      break;
  }
}

// ---------------------------------------------------------------------------
// AppMessage send helpers
// ---------------------------------------------------------------------------
static void send_query(void) {
  DictionaryIterator *out;
  AppMessageResult result = app_message_outbox_begin(&out);
  if (result != APP_MSG_OK) {
    snprintf(s_status_buf, sizeof(s_status_buf), "send err %d", (int)result);
    set_home_status(s_status_buf);
    s_pending_weather = false;
    show_screen(SCREEN_HOME);
    return;
  }
  s_pending_home = false;
  dict_write_cstring(out, KEY_QUERY, s_query_buf);
  app_message_outbox_send();
  show_screen(SCREEN_LOADING);
}

// ---------------------------------------------------------------------------
// AppMessage receive
// ---------------------------------------------------------------------------
// 同時に保持できるタイマーは 1 件まで（ADR-022）。音声経由（LLM の
// set_timer 関数呼び出し）でも同じ制限を適用するため、この関数自身でガードする。
// 成功時は作成したスロット番号、失敗時は SET_FULL か SET_FAILED（どちらも負）を返す
#define SET_FULL   -1  // すでに 1 件ある
#define SET_FAILED -2  // Wakeup を予約できない
static int handle_timer_set(int32_t seconds, const char *label, bool set_pending_home) {
  for (int i = 0; i < SLOT_COUNT; i++) {
    if (s_slots[i].kind == SLOT_TIMER) {
      set_home_status("\xe3\x82\xbf\xe3\x82\xa4\xe3\x83\x9e\xe3\x83\xbc\xe3\x81\xaf"
                      "1\xe3\x81\xa4\xe3\x81\xbe\xe3\x81\xa7");
      // UTF-8: "タイマーは1つまで"
      return SET_FULL;
    }
  }
  int idx = find_free_slot();
  if (idx < 0) {
    set_home_status("\xe3\x82\xbf\xe3\x82\xa4\xe3\x83\x9e\xe3\x83\xbc\xe6\x9e\xa0"
                    "\xe6\xba\x80\xe6\x9d\xaf");  // UTF-8: "タイマー枠満杯"
    return SET_FULL;
  }
  Slot *s = &s_slots[idx];
  memset(s, 0, sizeof(Slot));
  s->kind      = SLOT_TIMER;
  s->duration  = seconds < TIMER_MIN_SECONDS ? TIMER_MIN_SECONDS : seconds;
  s->wakeup_id = -1;
  if (label) {
    copy_utf8(s->label, label, SLOT_LABEL_SIZE);
  }
  if (schedule_timer_wakeup(idx, seconds)) {
    s->running = 1;
    persist_slot(idx);
    if (set_pending_home) s_pending_home = true;
    refresh_home_menu();
    return idx;
  }
  clear_slot(idx);
  set_home_status("\xe4\xba\x88\xe7\xb4\x84\xe5\xa4\xb1\xe6\x95\x97");  // "予約失敗"
  return SET_FAILED;
}

// 同時に保持できる SW は 1 件まで（ADR-022）。音声経由（LLM の
// start_stopwatch 関数呼び出し）でも同じ制限を適用するため、この関数自身でガードする。
// 戻り値は handle_timer_set() と同じ
static int handle_stopwatch_start(const char *label, bool set_pending_home) {
  for (int i = 0; i < SLOT_COUNT; i++) {
    if (s_slots[i].kind == SLOT_STOPWATCH) {
      set_home_status("\xe8\xa8\x88\xe6\xb8\xac\xe3\x81\xaf"
                      "1\xe3\x81\xa4\xe3\x81\xbe\xe3\x81\xa7");
      // UTF-8: "計測は1つまで"
      return SET_FULL;
    }
  }
  int idx = find_free_slot();
  if (idx < 0) {
    set_home_status("\xe3\x82\xbf\xe3\x82\xa4\xe3\x83\x9e\xe3\x83\xbc\xe6\x9e\xa0"
                    "\xe6\xba\x80\xe6\x9d\xaf");  // UTF-8: "タイマー枠満杯"
    return SET_FULL;
  }
  Slot *s = &s_slots[idx];
  memset(s, 0, sizeof(Slot));
  s->kind      = SLOT_STOPWATCH;
  s->running   = 1;
  s->start_ts  = time(NULL);
  s->wakeup_id = -1;
  if (label) {
    copy_utf8(s->label, label, SLOT_LABEL_SIZE);
  }
  persist_slot(idx);
  if (set_pending_home) s_pending_home = true;
  refresh_home_menu();
  return idx;
}

// 声で頼まれたタイマー/SW をセットできたかを PKJS へ返す（ADR-057）。モデルは、これを見てから答える。
// 送信口がふさがっていたら少し待ってやり直す。届かなければ、PKJS は 3 秒で待つのをやめる
#define TOOL_RESULT_RETRY_MS  200
#define TOOL_RESULT_QUEUE     4    // 1 つの質問でいくつも頼まれたとき。あふれた分は返さない
static char      s_tool_results[TOOL_RESULT_QUEUE][24];
static int       s_tool_result_count;
static AppTimer *s_tool_result_timer;

static void tool_results_flush(void *ctx) {
  s_tool_result_timer = NULL;
  if (s_tool_result_count == 0) return;
  DictionaryIterator *out;
  if (app_message_outbox_begin(&out) == APP_MSG_OK) {
    dict_write_cstring(out, KEY_TOOL_RESULT, s_tool_results[0]);
    if (app_message_outbox_send() == APP_MSG_OK) {
      s_tool_result_count--;
      memmove(s_tool_results, s_tool_results + 1, sizeof(s_tool_results[0]) * s_tool_result_count);
    }
  }
  if (s_tool_result_count > 0) {
    s_tool_result_timer = app_timer_register(TOOL_RESULT_RETRY_MS, tool_results_flush, NULL);
  }
}

static void tool_result_send(int32_t id, int slot) {
  if (s_tool_result_count == TOOL_RESULT_QUEUE) return;
  char *buf = s_tool_results[s_tool_result_count++];
  if (slot >= 0) {
    snprintf(buf, sizeof(s_tool_results[0]), "%d:ok:%d", (int)id, (int)s_slots[slot].duration);
  } else {
    snprintf(buf, sizeof(s_tool_results[0]), "%d:%s", (int)id, slot == SET_FULL ? "full" : "fail");
  }
  if (!s_tool_result_timer) tool_results_flush(NULL);
}

// ---------------------------------------------------------------------------
// 回答の読み上げ（ADR-036・ADR-037・ADR-038）
// 読む文をウォッチから送り、PKJS の中の awa-tts が作った PCM を AppMessage で受けて鳴らす。
// ---------------------------------------------------------------------------
static uint32_t s_inbox_size = 512;

// 送信口がふさがっていたら少し待ってやり直す（回答を受けた直後など）
#define SPEAK_RETRY_MS  250
#define SPEAK_RETRY_MAX 4
static AppTimer   *s_speak_retry_timer;
static const char *s_speak_retry_text;
static int         s_speak_retry_left;

static void speak_send(const char *text);

// 見張り: 音が届かないまま止まったら打ち切る（ADR-039）。iPhone の Pebble アプリが裏で止められると、
// PCM も End も来ないまま「合成中」で止まるため。
#define SPEAK_WATCHDOG_MS 20000
static AppTimer *s_speak_watchdog;
static uint32_t  s_speak_watch_received;

static void speak_watchdog(void *ctx) {
  s_speak_watchdog = NULL;
  const PcmPlayerStats *st = pcm_player_stats();
  if (st->state == PcmPlayerIdle) return;
  if (st->t_last_byte == 0 && st->received == s_speak_watch_received) {
    pcm_player_stop();
    strncpy(s_speak_note, "timeout", sizeof(s_speak_note) - 1);
    s_speak_note[sizeof(s_speak_note) - 1] = '\0';
    update_speak_hint();
    DictionaryIterator *it;
    if (app_message_outbox_begin(&it) == APP_MSG_OK) {
      dict_write_cstring(it, KEY_COMMAND, "speak_stop");
      app_message_outbox_send();
    }
    return;
  }
  s_speak_watch_received = st->received;
  s_speak_watchdog = app_timer_register(SPEAK_WATCHDOG_MS, speak_watchdog, NULL);
}

static void speak_watchdog_cancel(void) {
  if (s_speak_watchdog) {
    app_timer_cancel(s_speak_watchdog);
    s_speak_watchdog = NULL;
  }
}

static void speak_retry(void *ctx) {
  s_speak_retry_timer = NULL;
  speak_send(s_speak_retry_text);
}

static void speak_start(const char *text) {
  if (!text || !text[0]) return;
  if (s_speak_retry_timer) {
    app_timer_cancel(s_speak_retry_timer);
    s_speak_retry_timer = NULL;
  }
  s_speak_retry_left = SPEAK_RETRY_MAX;
  speak_send(text);
}

// text は s_hist / s_response_buf / 文字列定数を指すので、やり直すまで内容は変わらない
static void speak_send(const char *text) {
  DictionaryIterator *it;
  if (app_message_outbox_begin(&it) != APP_MSG_OK) {
    if (s_speak_retry_left-- > 0) {
      s_speak_retry_text = text;
      s_speak_retry_timer = app_timer_register(SPEAK_RETRY_MS, speak_retry, NULL);
      return;
    }
    strncpy(s_speak_note, "err:busy", sizeof(s_speak_note) - 1);
    update_speak_hint();
    return;
  }
  s_speak_note[0] = '\0';
  pcm_player_start_remote(SPEAK_FORMAT);
  dict_write_int32(it, KEY_SPEAK, (int32_t)SPEAK_FORMAT);
  dict_write_int32(it, KEY_SPEAK_SPEED, (int32_t)s_speed);
  dict_write_uint32(it, KEY_PCM_CHUNK_MAX, s_inbox_size - PCM_DICT_OVERHEAD);
  dict_write_uint32(it, KEY_PCM_CREDIT, pcm_player_initial_credit());
  dict_write_cstring(it, KEY_SPEAK_TEXT, text);
  if (app_message_outbox_send() != APP_MSG_OK) {
    pcm_player_stop();
  } else {
    speak_watchdog_cancel();
    s_speak_watch_received = 0;
    s_speak_watchdog = app_timer_register(SPEAK_WATCHDOG_MS, speak_watchdog, NULL);
  }
  update_speak_hint();
}

// ANSWER / WEATHER の下部ヒントに読み上げの状態を出す
static void update_speak_hint(void) {
  if (s_current_screen != SCREEN_ANSWER && s_current_screen != SCREEN_WEATHER) return;
  const PcmPlayerStats *st = pcm_player_stats();
  char hint[sizeof(s_speak_hint)];
  if (st->state == PcmPlayerBuffering) {
    if (strncmp(s_speak_note, "synth:", 6) == 0) {
      snprintf(hint, sizeof(hint), "\xe5\x90\x88\xe6\x88\x90\xe4\xb8\xad ""%.20s SEL:""\xe6\xad\xa2\xe3\x82\x81\xe3\x82\x8b", s_speak_note + 6);
      // UTF-8: "合成中 %s SEL:止める"
    } else if (strcmp(s_speak_note, "prep") == 0) {
      snprintf(hint, sizeof(hint), "\xe6\xba\x96\xe5\x82\x99\xe4\xb8\xad\xe2\x80\xa6 SEL:\xe6\xad\xa2\xe3\x82\x81\xe3\x82\x8b");  // UTF-8: "準備中… SEL:止める"
    } else {
      snprintf(hint, sizeof(hint), "\xe5\x90\x88\xe6\x88\x90\xe4\xb8\xad\xe2\x80\xa6 SEL:\xe6\xad\xa2\xe3\x82\x81\xe3\x82\x8b");  // UTF-8: "合成中… SEL:止める"
    }
  } else if (st->state != PcmPlayerIdle) {
    if (st->muted) {
      snprintf(hint, sizeof(hint), "\xe6\xb6\x88\xe9\x9f\xb3\xe4\xb8\xad(\xe6\x9c\xac\xe4\xbd\x93\xe8\xa8\xad\xe5\xae\x9a)");  // UTF-8: "消音中(本体設定)"
    } else {
      snprintf(hint, sizeof(hint), "\xe8\xaa\xad\xe3\x81\xbf\xe4\xb8\x8a\xe3\x81\x92\xe4\xb8\xad SEL:\xe6\xad\xa2\xe3\x82\x81\xe3\x82\x8b");  // UTF-8: "読み上げ中 SEL:止める"
    }
  } else if (st->failed_open) {
    snprintf(hint, sizeof(hint), "\xe3\x82\xb9\xe3\x83\x94\xe3\x83\xbc\xe3\x82\xab\xe3\x83\xbc\xe3\x82\x92\xe9\x96\x8b\xe3\x81\x91\xe3\x81\x9a");  // UTF-8: "スピーカーを開けず"
  } else if (strcmp(s_speak_note, "timeout") == 0) {
    snprintf(hint, sizeof(hint), "\xe5\xbf\x9c\xe7\xad\x94\xe3\x81\xaa\xe3\x81\x97 SEL:\xe3\x82\x82\xe3\x81\x86\xe4\xb8\x80\xe5\xba\xa6");  // UTF-8: "応答なし SEL:もう一度"
  } else if (strcmp(s_speak_note, "off") == 0) {
    snprintf(hint, sizeof(hint), "\xe8\xaa\xad\xe3\x81\xbf\xe4\xb8\x8a\xe3\x81\x92\xe3\x82\xaa\xe3\x83\x95(\xe8\xa8\xad\xe5\xae\x9a)");  // UTF-8: "読み上げオフ(設定)"
  } else if (strncmp(s_speak_note, "err:", 4) == 0) {
    snprintf(hint, sizeof(hint), "\xe8\xaa\xad\xe3\x82\x81\xe3\x81\x9a:""%s", s_speak_note + 4);  // UTF-8: "読めず:"
  } else if (s_current_screen == SCREEN_WEATHER) {
    snprintf(hint, sizeof(hint), "SEL:\xe8\xaa\xad\xe3\x82\x80 BACK:\xe6\x88\xbb\xe3\x82\x8b");  // UTF-8: "SEL:読む BACK:戻る"
  } else {
    snprintf(hint, sizeof(hint), "SEL:\xe8\xaa\xad\xe3\x82\x80 UP/DN\xe9\x95\xb7:\xe5\x89\x8d\xe5\xbe\x8c");  // UTF-8: "SEL:読む UP/DN長:前後"
  }
  if (strcmp(hint, s_speak_hint) == 0) return;
  strncpy(s_speak_hint, hint, sizeof(s_speak_hint) - 1);
  s_speak_hint[sizeof(s_speak_hint) - 1] = '\0';
  text_layer_set_text(s_answer_hint_layer, s_speak_hint);
}

// 読み上げ中（合成を待つ間も含む）はバックライトを点けたままにする。
// 終わったら自動に戻し、いつもの数秒だけ点けておく。
static bool s_speak_light;
static void update_speak_light(void) {
  bool on = pcm_player_stats()->state != PcmPlayerIdle;
  if (on == s_speak_light) return;
  s_speak_light = on;
  light_enable(on);
  if (!on) light_enable_interaction();
}

static void pcm_changed(void *ctx) {
  update_speak_light();
  update_speak_hint();
}

static void speak_stop(void) {
  speak_watchdog_cancel();
  if (s_speak_retry_timer) {
    app_timer_cancel(s_speak_retry_timer);
    s_speak_retry_timer = NULL;
  }
  if (pcm_player_stats()->state == PcmPlayerIdle) return;
  pcm_player_stop();
  DictionaryIterator *it;
  if (app_message_outbox_begin(&it) != APP_MSG_OK) return;  // 届かなくても、次の要求で取り消される
  dict_write_cstring(it, KEY_COMMAND, "speak_stop");
  app_message_outbox_send();
}

static void inbox_received_handler(DictionaryIterator *iter, void *ctx) {
  Tuple *speak_state = dict_find(iter, KEY_SPEAK_STATE);
  if (speak_state) {
    strncpy(s_speak_note, speak_state->value->cstring, sizeof(s_speak_note) - 1);
    s_speak_note[sizeof(s_speak_note) - 1] = '\0';
    update_speak_hint();
  }
  if (pcm_player_handle_message(iter)) return;

  Tuple *stt_tuple = dict_find(iter, KEY_STT);
  if (stt_tuple) {
    s_stt_own = stt_tuple->value->int32 != 0;
    persist_write_int(PERSIST_KEY_STT, s_stt_own ? 1 : 0);
    phone_ready();
  }
  Tuple *listen_tuple = dict_find(iter, KEY_LISTEN);
  if (listen_tuple) handle_listen_message(listen_tuple->value->cstring);
  Tuple *heard_tuple = dict_find(iter, KEY_HEARD);
  if (heard_tuple) handle_heard(heard_tuple->value->cstring);
  Tuple *apps_tuple = dict_find(iter, KEY_APPS);
  if (apps_tuple) handle_apps(apps_tuple->value->cstring);
  Tuple *app_status_tuple = dict_find(iter, KEY_APP_STATUS);
  if (app_status_tuple) handle_app_status(app_status_tuple->value->cstring);

  Tuple *resp_tuple   = dict_find(iter, KEY_RESPONSE);
  Tuple *status_tuple = dict_find(iter, KEY_STATUS);
  Tuple *timer_tuple  = dict_find(iter, KEY_TIMER_SET);
  Tuple *label_tuple  = dict_find(iter, KEY_TIMER_LABEL);
  Tuple *sw_tuple     = dict_find(iter, KEY_STOPWATCH_START);
  Tuple *tool_tuple   = dict_find(iter, KEY_TOOL_RESULT);

  const char *label = NULL;
  if (label_tuple && label_tuple->value->cstring[0] != '\0') {
    label = label_tuple->value->cstring;
  }

  if (timer_tuple) {
    int slot = handle_timer_set(timer_tuple->value->int32, label, true);
    if (tool_tuple) tool_result_send(tool_tuple->value->int32, slot);
  }

  if (sw_tuple) {
    int slot = handle_stopwatch_start(label, true);
    if (tool_tuple) tool_result_send(tool_tuple->value->int32, slot);
  }

  if (resp_tuple) {
    copy_utf8(s_response_buf, resp_tuple->value->cstring, RESPONSE_BUF_SIZE);
    push_history(s_query_buf, s_response_buf);
    if (s_pending_home) {
      // タイマー/SW セット時も回答（「5分のタイマーをセットしました」など）を見せて読み上げる。
      // 戻るとホームで、タイマーの行で状態を確かめられる
      s_pending_home = false;
      set_home_status("\xe3\x82\xbb\xe3\x83\x83\xe3\x83\x88\xe5\xae\x8c\xe4\xba\x86");
      // UTF-8: "セット完了"
      show_screen(SCREEN_ANSWER);
      speak_start(s_hist[s_hist_view].a);
    } else if (s_pending_weather) {
      s_pending_weather = false;
      show_screen(SCREEN_WEATHER);
      speak_start(s_response_buf);
    } else {
      show_screen(SCREEN_ANSWER);
      speak_start(s_hist[s_hist_view].a);
    }
  }

  if (status_tuple) {
    const char *status = status_tuple->value->cstring;
    if (strncmp(status, "error:", 6) == 0) {
      strncpy(s_status_buf, status + 6, sizeof(s_status_buf) - 1);
      s_status_buf[sizeof(s_status_buf) - 1] = '\0';
      set_home_status(s_status_buf);
      s_pending_weather = false;
      show_screen(SCREEN_HOME);
    } else if (strcmp(status, "reset_ok") == 0) {
      handle_cleared();
    } else if (strcmp(status, "key_saved") == 0) {
      set_home_status("APIキー保存完了!");
      show_screen(SCREEN_HOME);
    }
  }
}

static void outbox_failed_handler(DictionaryIterator *iter, AppMessageResult reason, void *ctx) {
  // 読み上げのメッセージが落ちても、画面とステータスは変えない（ADR-036）
  if (pcm_player_handle_outbox_failed(iter)) return;
  if (dict_find(iter, KEY_SPEAK)) {
    pcm_player_stop();
    return;
  }
  if (dict_find(iter, KEY_TOOL_RESULT)) return;  // PKJS は待つのをやめ、確かめられなかったと答える
  Tuple *cmd = dict_find(iter, KEY_COMMAND);
  if (cmd && strcmp(cmd->value->cstring, "speak_stop") == 0) return;
  if (cmd && strcmp(cmd->value->cstring, "listen_cancel") == 0) return;
  if (cmd && strcmp(cmd->value->cstring, "reset") == 0) {
    if (s_clear == ClearWaiting) clear_set(ClearFailed);
    return;
  }
  if (cmd && strncmp(cmd->value->cstring, "open_app:", 9) == 0) {
    if (app_failed()) app_no_phone();
    return;
  }

  snprintf(s_status_buf, sizeof(s_status_buf), "outbox err %d", (int)reason);
  set_home_status(s_status_buf);
  s_pending_weather = false;
  show_screen(SCREEN_HOME);
}

// ---------------------------------------------------------------------------
// Dictation callback
// ---------------------------------------------------------------------------
// 標準の音声入力が文字を返さずに終わったとき、HOME の帯に出す文。BACK でやめたのは本人の操作なので、何も出さない
static const char *dictation_end_text(DictationSessionStatus status) {
  switch (status) {
    case DictationSessionStatusFailureTranscriptionRejected:
    case DictationSessionStatusFailureTranscriptionRejectedWithError:  // 一度失敗したあとに BACK
      return "";
    case DictationSessionStatusFailureNoSpeechDetected:
      return "\xe5\xa3\xb0\xe3\x82\x92\xe8\x81\x9e\xe3\x81\x8d\xe5\x8f\x96\xe3\x82\x8c\xe3\x81\x9a";  // UTF-8: "声を聞き取れず"
    case DictationSessionStatusFailureConnectivityError:
      return "\xe9\x80\x9a\xe4\xbf\xa1\xe3\x82\xa8\xe3\x83\xa9\xe3\x83\xbc";  // UTF-8: "通信エラー"
    case DictationSessionStatusFailureDisabled:
      return "\xe9\x9f\xb3\xe5\xa3\xb0\xe5\x85\xa5\xe5\x8a\x9b\xe3\x81\x8c\xe3\x82\xaa\xe3\x83\x95";  // UTF-8: "音声入力がオフ"
    default:
      return "\xe8\xaa\x8d\xe8\xad\x98\xe5\xa4\xb1\xe6\x95\x97\xe3\x80\x82\xe5\x86\x8d\xe8\xa9\xa6\xe8\xa1\x8c\xe3\x82\x92";  // UTF-8: "認識失敗。再試行を"
  }
}

static void dictation_session_callback(DictationSession *session,
                                       DictationSessionStatus status,
                                       char *transcription,
                                       void *context) {
  if (status == DictationSessionStatusSuccess) {
    copy_utf8(s_query_buf, transcription, QUERY_BUF_SIZE);
    heard_start();
  } else {
    set_home_status(dictation_end_text(status));
    show_screen(SCREEN_HOME);
  }
}

// ---------------------------------------------------------------------------
// Window load / unload
// ---------------------------------------------------------------------------
static TextLayer *make_title_bar(Layer *root, GRect bounds, const char *title) {
  TextLayer *tl = text_layer_create(GRect(0, 0, bounds.size.w, 30));
  text_layer_set_background_color(tl, GColorBlack);
  text_layer_set_text_color(tl, GColorWhite);
  text_layer_set_font(tl, fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD));
  text_layer_set_text_alignment(tl, GTextAlignmentCenter);
  text_layer_set_text(tl, title);
  layer_add_child(root, text_layer_get_layer(tl));
  return tl;
}

static TextLayer *make_bottom_hint(Layer *root, GRect bounds, const char *text) {
  TextLayer *tl = text_layer_create(GRect(0, bounds.size.h - 30, bounds.size.w, 30));
  text_layer_set_background_color(tl, GColorLightGray);
  // 24px の字は 30px の帯の上下中央にほぼ収まる。幅は 200px なので、全角だけなら 10 字まで（ADR-048）
  text_layer_set_font(tl, fonts_get_system_font(FONT_KEY_GOTHIC_24));
  text_layer_set_text_alignment(tl, GTextAlignmentCenter);
  text_layer_set_text(tl, text);
  layer_add_child(root, text_layer_get_layer(tl));
  return tl;
}

static void window_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  GRect  bounds = layer_get_bounds(root);
  int    content_top = 30;
  int    content_bot = bounds.size.h - 30;
  int    content_h   = content_bot - content_top;

  window_set_background_color(window, GColorWhite);

  s_icon_weather = gbitmap_create_with_resource(RESOURCE_ID_ICON_WEATHER);

  // ── Home (MenuLayer dashboard) ────────────────────────────────────────────
  s_home_title_layer = make_title_bar(root, bounds, "WristAgent");

  s_home_menu_layer = menu_layer_create(GRect(0, content_top, bounds.size.w, content_h));
  menu_layer_set_callbacks(s_home_menu_layer, NULL, (MenuLayerCallbacks) {
    .get_num_sections  = menu_get_num_sections,
    .get_num_rows      = menu_get_num_rows,
    .draw_row          = menu_draw_row,
    .select_click      = menu_select_callback,
  });
  layer_add_child(root, menu_layer_get_layer(s_home_menu_layer));

  // MenuLayer 自身の Click Config Provider を一度だけ取得し、以後は
  // home_click_config_provider でラップして使う（BACK ハンドラを補強するため）。
  menu_layer_set_click_config_onto_window(s_home_menu_layer, s_window);
  s_home_menu_ccp = window_get_click_config_provider(s_window);

  s_home_status_layer = make_bottom_hint(root, bounds, "");

  // ── Loading ───────────────────────────────────────────────────────────────
  s_loading_title_layer = make_title_bar(root, bounds, "WristAgent");

  s_loading_msg_layer = text_layer_create(GRect(0, 80, bounds.size.w, 60));
  text_layer_set_font(s_loading_msg_layer, fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD));
  text_layer_set_text_alignment(s_loading_msg_layer, GTextAlignmentCenter);
  text_layer_set_text(s_loading_msg_layer, "\xe8\x80\x83\xe3\x81\x88\xe4\xb8\xad...");
  // UTF-8: "考え中..."
  layer_add_child(root, text_layer_get_layer(s_loading_msg_layer));

  // ── Answer / Weather (共有レイヤー) ─────────────────────────────────────
  s_answer_title_layer = make_title_bar(root, bounds, "");

  GRect answer_scroll_frame = GRect(0, content_top, bounds.size.w, content_h);
  s_answer_scroll_layer = scroll_layer_create(answer_scroll_frame);
  scroll_layer_set_shadow_hidden(s_answer_scroll_layer, true);

  s_answer_text_layer = text_layer_create(
    GRect(4, 4, answer_scroll_frame.size.w - 8, answer_scroll_frame.size.h));
  text_layer_set_font(s_answer_text_layer, fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD));
  text_layer_set_overflow_mode(s_answer_text_layer, GTextOverflowModeWordWrap);
  scroll_layer_add_child(s_answer_scroll_layer, text_layer_get_layer(s_answer_text_layer));
  layer_add_child(root, scroll_layer_get_layer(s_answer_scroll_layer));

  s_answer_hint_layer = make_bottom_hint(root, bounds, "");

  // 聞き取りの確認中だけ出す残り時間のバー（下部ヒントのすぐ上）
  s_heard_bar_layer = layer_create(
    GRect(0, content_bot - HEARD_BAR_HEIGHT, bounds.size.w, HEARD_BAR_HEIGHT));
  layer_set_update_proc(s_heard_bar_layer, heard_bar_draw);
  layer_add_child(root, s_heard_bar_layer);

  // ── Slot view (タイマー/ストップウォッチ) ───────────────────────────────
  // 時間表示+サブテキストのブロックをコンテンツ領域内で上下中央に配置する。
  s_slot_title_layer = make_title_bar(root, bounds, "");

  const int slot_time_h  = 50;
  const int slot_sub_h   = 30;
  const int slot_gap     = 4;
  int slot_block_h = slot_time_h + slot_gap + slot_sub_h;
  int slot_block_y = content_top + (content_h - slot_block_h) / 2;

  s_slot_time_layer = text_layer_create(GRect(0, slot_block_y, bounds.size.w, slot_time_h));
  text_layer_set_font(s_slot_time_layer, fonts_get_system_font(FONT_KEY_BITHAM_42_BOLD));
  text_layer_set_text_alignment(s_slot_time_layer, GTextAlignmentCenter);
  layer_add_child(root, text_layer_get_layer(s_slot_time_layer));

  s_slot_sub_layer = text_layer_create(
    GRect(0, slot_block_y + slot_time_h + slot_gap, bounds.size.w, slot_sub_h));
  text_layer_set_font(s_slot_sub_layer, fonts_get_system_font(FONT_KEY_GOTHIC_18));
  text_layer_set_text_alignment(s_slot_sub_layer, GTextAlignmentCenter);
  layer_add_child(root, text_layer_get_layer(s_slot_sub_layer));

  s_slot_hint_layer = make_bottom_hint(root, bounds, "");

  // ── Settings list ─────────────────────────────────────────────────────────
  s_settings_menu_layer = menu_layer_create(GRect(0, content_top, bounds.size.w, content_h));
  menu_layer_set_callbacks(s_settings_menu_layer, NULL, (MenuLayerCallbacks) {
    .get_num_sections  = menu_get_num_sections,
    .get_num_rows      = settings_get_num_rows,
    .draw_row          = settings_draw_row,
    .select_click      = settings_select_callback,
  });
  menu_layer_set_click_config_onto_window(s_settings_menu_layer, s_window);
  s_settings_menu_ccp = window_get_click_config_provider(s_window);

  // ── Timer set picker (分秒ピッカー) ──────────────────────────────────────
  // 分・コロン・秒をまとめて画面中央に配置し、選択中フィールドのハイライト
  // (背景反転) が数字の幅にぴったり収まる（画面端まで伸びない）ようにする。
  s_tset_title_layer = make_title_bar(root, bounds,
    "\xe3\x82\xbf\xe3\x82\xa4\xe3\x83\x9e\xe3\x83\xbc\xe8\xa8\xad\xe5\xae\x9a");
  // UTF-8: "タイマー設定"

  // digit_w は BITHAM_42_BOLD で2桁がちょうど収まる幅。狭すぎると Pebble の
  // TextLayer が描画しきれず "..." (省略記号) になってしまう（ADR-026）。
  const int tset_digit_w = 70;
  const int tset_colon_w = 20;
  const int tset_row_h   = 50;
  int tset_total_w = tset_digit_w * 2 + tset_colon_w;
  int tset_start_x = (bounds.size.w - tset_total_w) / 2;
  int tset_row_y   = content_top + (content_h - tset_row_h) / 2;

  s_tset_min_layer = text_layer_create(GRect(tset_start_x, tset_row_y, tset_digit_w, tset_row_h));
  text_layer_set_font(s_tset_min_layer, fonts_get_system_font(FONT_KEY_BITHAM_42_BOLD));
  text_layer_set_text_alignment(s_tset_min_layer, GTextAlignmentCenter);
  layer_add_child(root, text_layer_get_layer(s_tset_min_layer));

  s_tset_colon_layer = text_layer_create(
    GRect(tset_start_x + tset_digit_w, tset_row_y, tset_colon_w, tset_row_h));
  text_layer_set_font(s_tset_colon_layer, fonts_get_system_font(FONT_KEY_BITHAM_42_BOLD));
  text_layer_set_text_alignment(s_tset_colon_layer, GTextAlignmentCenter);
  text_layer_set_text(s_tset_colon_layer, ":");
  layer_add_child(root, text_layer_get_layer(s_tset_colon_layer));

  s_tset_sec_layer = text_layer_create(
    GRect(tset_start_x + tset_digit_w + tset_colon_w, tset_row_y, tset_digit_w, tset_row_h));
  text_layer_set_font(s_tset_sec_layer, fonts_get_system_font(FONT_KEY_BITHAM_42_BOLD));
  text_layer_set_text_alignment(s_tset_sec_layer, GTextAlignmentCenter);
  layer_add_child(root, text_layer_get_layer(s_tset_sec_layer));

  s_tset_hint_layer = make_bottom_hint(root, bounds, "");
  // 実際のヒント文言は refresh_timer_set_screen() が編集中フィールドに
  // 応じて都度設定する

  // ── Alarm (タイマー満了) ──────────────────────────────────────────────────
  s_alarm_title_layer = make_title_bar(root, bounds,
    "\xe3\x82\xbf\xe3\x82\xa4\xe3\x83\x9e\xe3\x83\xbc\xe7\xb5\x82\xe4\xba\x86");
  // UTF-8: "タイマー終了"

  const int alarm_msg_h = 60;
  s_alarm_msg_layer = text_layer_create(
    GRect(0, content_top + (content_h - alarm_msg_h) / 2, bounds.size.w, alarm_msg_h));
  text_layer_set_font(s_alarm_msg_layer, fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD));
  text_layer_set_text_alignment(s_alarm_msg_layer, GTextAlignmentCenter);
  layer_add_child(root, text_layer_get_layer(s_alarm_msg_layer));

  s_alarm_hint_layer = make_bottom_hint(root, bounds,
    "\xe3\x81\xa9\xe3\x82\x8c\xe3\x81\x8b\xe3\x81\xae\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3"
    "\xe3\x81\xa7\xe5\x81\x9c\xe6\xad\xa2");
  // UTF-8: "どれかのボタンで停止"

  // ── Show initial screen ───────────────────────────────────────────────────
  show_screen(SCREEN_HOME);
}

static void window_unload(Window *window) {
  gbitmap_destroy(s_icon_weather);
  s_icon_weather = NULL;

  text_layer_destroy(s_home_title_layer);
  menu_layer_destroy(s_home_menu_layer);
  s_home_menu_layer = NULL;
  text_layer_destroy(s_home_status_layer);
  s_home_status_layer = NULL;

  text_layer_destroy(s_loading_title_layer);
  text_layer_destroy(s_loading_msg_layer);

  text_layer_destroy(s_answer_title_layer);
  text_layer_destroy(s_answer_text_layer);
  scroll_layer_destroy(s_answer_scroll_layer);
  text_layer_destroy(s_answer_hint_layer);
  heard_cancel();
  layer_destroy(s_heard_bar_layer);

  text_layer_destroy(s_slot_title_layer);
  text_layer_destroy(s_slot_time_layer);
  text_layer_destroy(s_slot_sub_layer);
  text_layer_destroy(s_slot_hint_layer);
  menu_layer_destroy(s_settings_menu_layer);

  text_layer_destroy(s_tset_title_layer);
  text_layer_destroy(s_tset_min_layer);
  text_layer_destroy(s_tset_colon_layer);
  text_layer_destroy(s_tset_sec_layer);
  text_layer_destroy(s_tset_hint_layer);

  text_layer_destroy(s_alarm_title_layer);
  text_layer_destroy(s_alarm_msg_layer);
  text_layer_destroy(s_alarm_hint_layer);
}

// ---------------------------------------------------------------------------
// App init / deinit
// ---------------------------------------------------------------------------
// クイック起動の DOWN 長押しで開かれたか。同じアプリをほかのボタンに割り当てても、
// そちらはこれまでどおりホームから始まる（ADR-052）
static bool launched_by_down_hold(void) {
  return launch_reason() == APP_LAUNCH_QUICK_LAUNCH &&
         launch_button() == BUTTON_ID_DOWN &&
         launch_get_quick_launch_action() == APP_QUICK_LAUNCH_ACTION_HOLD;
}

static void launch_listen(void *ctx) {
  // 起動の直後にタイマーが満了して ALARM が出ていたら、そちらを優先する
  if (s_current_screen == SCREEN_HOME) start_listening();
}

static void init(void) {
  slots_load();
  history_load();
  if (persist_exists(PERSIST_KEY_VOLUME)) {
    int32_t v = persist_read_int(PERSIST_KEY_VOLUME);
    if (v >= SPEAK_VOLUME_STEP && v <= 100) s_volume = (uint8_t)v;
  }
  if (persist_exists(PERSIST_KEY_SPEED)) {
    int32_t v = persist_read_int(PERSIST_KEY_SPEED);
    if (v >= 50 && v <= 200) s_speed = (uint8_t)v;
  }
  if (persist_exists(PERSIST_KEY_STT)) s_stt_own = persist_read_int(PERSIST_KEY_STT) == 1;
  apps_load();

  app_message_register_inbox_received(inbox_received_handler);
  app_message_register_outbox_failed(outbox_failed_handler);
  {
    uint32_t inbox  = app_message_inbox_size_maximum();
    uint32_t outbox = app_message_outbox_size_maximum();
    s_inbox_size = inbox < INBOX_SIZE_MAX ? inbox : INBOX_SIZE_MAX;
    app_message_open(s_inbox_size,
                     outbox < OUTBOX_SIZE_MAX ? outbox : OUTBOX_SIZE_MAX);
  }
  pcm_player_init(&(PcmPlayerConfig){
    .key_total  = KEY_PCM_TOTAL,
    .key_chunk  = KEY_PCM_CHUNK,
    .key_end    = KEY_PCM_END,
    .key_credit = KEY_PCM_CREDIT,
    .key_rx     = KEY_PCM_RX,
    .volume     = s_volume,
    .on_change  = pcm_changed,
  });

#if defined(PBL_MICROPHONE)
  s_dictation_session = dictation_session_create(QUERY_BUF_SIZE,
                                                 dictation_session_callback,
                                                 NULL);
  // 標準の確認画面は出さない。代わりに SCREEN_HEARD で見せて自動で送る（ADR-047）
  if (s_dictation_session) {
    dictation_session_enable_confirmation(s_dictation_session, false);
  }
#endif

  s_window = window_create();
  window_set_window_handlers(s_window, (WindowHandlers){
    .load   = window_load,
    .unload = window_unload,
  });
  window_stack_push(s_window, true);

  // Wakeup 起動 (タイマー満了) の処理はレイヤー生成後に行う
  if (launch_reason() == APP_LAUNCH_WAKEUP) {
    WakeupId id;
    int32_t  cookie;
    if (wakeup_get_launch_event(&id, &cookie)) {
      handle_timer_fired((int)cookie, true);
    }
  }
  sanitize_slots();
  refresh_home_menu();
  wakeup_service_subscribe(wakeup_handler);

  // 聞き取りの開始と結果はイベントで動くので、イベントループに入ってから始める
  if (launched_by_down_hold()) app_timer_register(1, launch_listen, NULL);
}

static void deinit(void) {
  listen_cancel();
  if (s_phone_timer) app_timer_cancel(s_phone_timer);
  app_wait_end(NULL);
  pcm_player_deinit();
  if (s_speak_light) light_enable(false);
  stop_alarm_vibration();
  tick_timer_service_unsubscribe();
#if defined(PBL_MICROPHONE)
  if (s_dictation_session) {
    dictation_session_destroy(s_dictation_session);
  }
#endif
  window_destroy(s_window);
}

int main(void) {
  init();
  app_event_loop();
  deinit();
}
