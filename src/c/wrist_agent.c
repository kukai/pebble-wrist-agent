#include <pebble.h>
#include <stddef.h>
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
#define KEY_APPS            20  // phone -> watch: 機能の一覧に出すアプリ（handle_apps() 参照）。空なら行を出さない
#define KEY_APP_STATUS      21  // phone -> watch: 開けなかったときに出す文
#define KEY_TOOL_RESULT     22  // phone -> watch: 依頼の番号（タイマー/SW と一緒に届く）。watch -> phone: "<番号>:ok:<秒>" 等（ADR-057）
#define KEY_TURN            23  // watch -> phone: 続ける話の番号（0 なら新しい話）。phone -> watch: 新しいやり取りの番号（ADR-061）

#define SPEAK_FORMAT        SpeakerPcmFormat_16kHz_16bit  // 8bit の量子化の雑音を避ける（送る量は倍、ADR-044）
#define SPEAK_VOLUME        50    // 音量の初期値（設定メニューで変更、ADR-038）
#define SPEAK_VOLUME_STEP   10
#define ASK_TIMEOUT_MS      150000 // 答えを待つ上限。PKJS がいちばん長くかかるとき（問い合わせ 3 回とツール 2 回）より長い（ADR-067）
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
#define HEARD_BAR_HEIGHT    6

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

// ---------------------------------------------------------------------------
// Conversation history (C-side ring buffer)
// ---------------------------------------------------------------------------
#define HIST_CAP    20
#define HIST_CACHE  5   // 読み込んでおくやり取りの数。画面に同時に見えるのは 4 件まで
#define TALK_MAX    5  // 続けるときにモデルへ渡る、さかのぼるやり取りの数（PKJS の turns.js と同じ）
#define HIST_Q_SIZE 128
#define HIST_A_SIZE 512

// ---------------------------------------------------------------------------
// Timer / stopwatch slots (persisted)
// ---------------------------------------------------------------------------
// 同時に使えるのは、タイマー 3 つとストップウォッチ 1 つ（ADR-063）
#define TIMER_MAX             3
#define SLOT_COUNT            (TIMER_MAX + 1)
#define SLOT_LABEL_SIZE       24
#define PERSIST_KEY_SLOT_BASE 100
#define TIMER_MIN_SECONDS     30   // Wakeup API rejects reservations < 30 s
#define WAKEUP_GAP_S          60   // 1 つのアプリの Wakeup は、この秒数より近づけて予約できない
#define WAKEUP_RETRY_MAX      8
#define WAKEUP_RETRY_SHIFT_S  5    // shift on exclusion-window collision
// SW の Lap 履歴。上限を超えたら最古を捨てて詰める（HIST_CAP と同じ考え方）。
#define MAX_LAPS               8

// ---------------------------------------------------------------------------
// Conversation history persistence（ADR-062）
// ---------------------------------------------------------------------------
// やり取りは 20 個の置き場所に 1 件ずつ書き、いっぱいになったら古いものから上書きする。
// 1 キー 256 bytes までなので、1 件を見出し（番号・質問・カード）と答え 2 つに分ける。
#define PERSIST_KEY_OLD_TIME     201  // 前の版が覚えた、最後のやり取りの時刻。もう使わない（ADR-065）
#define PERSIST_KEY_HIST_INDEX   202  // HistIndex
#define PERSIST_KEY_HIST_BASE    400  // +置き場所*4 に見出し、+1 に答えの前半、+2 に後半（長いときだけ）
#define HIST_A_CHUNK 256
// 前の版の置き場所（5 件を古い順に、毎回全部書いていた）。最初の起動で移して消す
#define OLD_HIST_CAP             5
#define PERSIST_KEY_OLD_META     200
#define PERSIST_KEY_OLD_Q_BASE   210  // +i
#define PERSIST_KEY_OLD_A0_BASE  220  // +i
#define PERSIST_KEY_OLD_A1_BASE  230  // +i
#define PERSIST_KEY_OLD_CARD_BASE 240  // +i（ADR-060）
#define PERSIST_KEY_OLD_TURN_BASE 250  // +i（ADR-061）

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
  int32_t stamp;           // 作った時刻。流れのカードと結び付ける（ADR-060）。前の版で作ったものは 0
} Slot;

static Slot s_slots[SLOT_COUNT];

// 声でセットしたタイマー/SW を、流れに出すカード（ADR-060）。動いている間はスロットから描き、
// スロットがなくなったら、残した記録を描く
#define CARD_MAX 3  // 1 つの質問でセットできる数
typedef struct {
  uint8_t kind;    // SlotKind。SLOT_EMPTY ならカードなし
  char    label[SLOT_LABEL_SIZE];
  int32_t stamp;   // Slot.stamp
  int32_t end_ts;  // 終わった時刻。0 なら、終わる前になくなった
} Card;
typedef struct {
  char q[HIST_Q_SIZE];
  Card cards[CARD_MAX];
  char a[HIST_A_SIZE];
} HistEntry;
#define HIST_HEAD_SIZE offsetof(HistEntry, a)  // 見出しのキーに書く大きさ

typedef struct {
  int32_t turn;  // スマホが付けた番号（答えた時刻）。前の版のやり取りは 0 で、続けられない（ADR-061）
  int32_t prev;  // どの番号の続きか。0 なら新しい話
} TalkId;

// 全部のやり取りの並びと番号。これだけは全件を読み込んでおく
typedef struct {
  uint8_t  start;  // いちばん古いやり取りの置き場所
  uint8_t  len;
  uint32_t cards;  // カードのある置き場所のビット
  TalkId   ids[HIST_CAP];  // 置き場所ごと
} HistIndex;
_Static_assert(sizeof(HistIndex) <= 256 && HIST_HEAD_SIZE <= 256 && HIST_CAP <= 32, "persist");
static void trim_utf8_tail(char *buf);

// ---------------------------------------------------------------------------
// 機能の一覧 (SCREEN_HOME。ADR-058)
// ---------------------------------------------------------------------------
// 会話の流れのいちばん下の先にある。「天気」「タイマー」「ストップウォッチ」「設定」は固定の項目で、
// タイマー/SW は状態（未設定/残り・経過時間）をサブタイトルに出す（ADR-021）。並びは home_item() が決める。
typedef void (*MenuRowCallback)(void);
typedef const char *(*MenuRowSubtitleFn)(void);  // NULL を返せばサブタイトルなし

typedef struct {
  const char *title;
  MenuRowCallback callback;
  MenuRowSubtitleFn subtitle;
  GBitmap **icon;  // NULL = アイコンなし。実行時に読み込んだ GBitmap* へのポインタ
} MenuRow;

static void menu_item_timer(void);
static void menu_item_stopwatch(void);
static void menu_item_weather(void);
static void menu_item_settings(void);
static const char *settings_row_subtitle(void);
static const char *new_timer_row_subtitle(void);
static const char *slot_subtitle(int idx);
static const char *stopwatch_row_subtitle(void);
static const char *no_subtitle(void);

static GBitmap *s_icon_weather;

// 一覧の項目の番号。別のアプリは HOME_ITEM_APP から順に続く
enum {
  HOME_ITEM_WEATHER,
  HOME_ITEM_TIMER,
  HOME_ITEM_STOPWATCH,
  HOME_ITEM_SETTINGS,
  HOME_ITEM_APP,
  HOME_ITEM_SLOT = 32,  // +スロット番号。セットしたタイマー
};
#define HOME_ITEM_NONE 0xFF

static const MenuRow s_home_rows[] = {
  [HOME_ITEM_WEATHER] =
  { "\xe5\xa4\xa9\xe6\xb0\x97", menu_item_weather, no_subtitle, &s_icon_weather },
  // UTF-8: "天気"
  [HOME_ITEM_TIMER] =
  { "\xe3\x82\xbf\xe3\x82\xa4\xe3\x83\x9e\xe3\x83\xbc", menu_item_timer, new_timer_row_subtitle, NULL },
  // UTF-8: "タイマー"
  [HOME_ITEM_STOPWATCH] =
  { "\xe3\x82\xb9\xe3\x83\x88\xe3\x83\x83\xe3\x83\x97\xe3\x82\xa6\xe3\x82\xa9\xe3\x83\x83\xe3\x83\x81", menu_item_stopwatch, stopwatch_row_subtitle, NULL },
  // UTF-8: "ストップウォッチ"
  [HOME_ITEM_SETTINGS] =
  { "\xe8\xa8\xad\xe5\xae\x9a", menu_item_settings, settings_row_subtitle, NULL },
  // UTF-8: "設定"
};

// 一覧から開く別のアプリ（ADR-053）
typedef struct {
  char id[APP_ID_LEN + 1];
  char name[APP_NAME_SIZE];
} HomeApp;
static HomeApp s_apps[APP_MAX];
static int     s_app_count;

// ---------------------------------------------------------------------------
// Screen states
// ---------------------------------------------------------------------------
// Pebble Window は増やさず、単一の s_window 内でレイヤーの表示/非表示と Click Config Provider を
// 切り替える。最初の画面は SCREEN_FLOW で、SCREEN_HOME は前のホームから会話の行を抜いた機能の一覧（ADR-058）。
typedef enum {
  SCREEN_FLOW,      // 会話の流れ。入るときは show_screen() でなく to_flow() を使う
  SCREEN_HOME,
  // ここから SCREEN_ASK_FAIL までは、話している途中の状態。流れのいちばん下に続きとして描く（ADR-059）
  SCREEN_HEARD,       // 聞き取った文と残り時間のバー（ADR-047）
  SCREEN_LISTEN,      // 自前の聞き取り中（ADR-051）
  SCREEN_TRANSCRIBE,  // 文字にしている
  SCREEN_STT_FAIL,    // 文字にできなかった
  SCREEN_LOADING,     // 答えを待っている
  SCREEN_ASK_FAIL,    // 答えをもらえなかった。質問は残し、送り直せる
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

// Flow
static Layer       *s_flow_layer;

// 上下の帯（ADR-068）。左上は今いる所、右上は時計、左下は状態、右下は押せるボタン。場所はいつも変えない
#define HEAD_H      26  // 下端の 2px は線
#define STRIP_H     28  // 上端の 2px は線
#define COLOR_LIVE  GColorOrange  // 色はこれだけ。聞き取り・読み上げ・残り時間など、動いているものに使う
static Layer       *s_head_layer;
static Layer       *s_strip_layer;
static struct {
  char        state[64];
  const char *key;   // ボタンの名前。NULL なら右下を出さない
  const char *act;   // そのボタンですること
  bool        live;  // 音が動いている（聞き取り・読み上げ）。帯を黒地にする
  bool        dot;   // 動いている印。live ならいつも付く
} s_strip;

// Home。隠したレイヤーにもタッチは当たる。メニューは流れや設定の一覧と重なる位置なので、
// 出していない間は隠すのでなく画面から外す（設定の一覧も同じ）
static TextLayer   *s_home_title_layer;
static MenuLayer   *s_home_menu_layer;
static TextLayer   *s_home_status_layer;
static uint8_t      s_home_selected;  // 最後に選んだ項目。その画面から戻ったときに選び直す

// スクロールできる文の画面（Lap 一覧）
static TextLayer   *s_answer_title_layer;
static ScrollLayer *s_answer_scroll_layer;
static TextLayer   *s_answer_text_layer;
static TextLayer   *s_answer_hint_layer;

// Heard (聞き取った文の確認。文字は流れに描き、残り時間だけ専用のバー)
static Layer       *s_heard_bar_layer;
static Animation   *s_heard_anim;       // NULL = 待っていない
static int          s_heard_left;       // 残り時間の割合 (0..ANIMATION_NORMALIZED_MAX)

// Slot view (タイマー/ストップウォッチ共通の操作ビュー)
static TextLayer   *s_slot_title_layer;
static TextLayer   *s_slot_time_layer;
static TextLayer   *s_slot_sub_layer;
static TextLayer   *s_slot_hint_layer;
static int          s_open_slot = -1;  // SCREEN_SLOT が表示中のスロット番号

// Settings list (題と下部ヒントは Slot view のものを使い回す)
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
static char          s_alarm_label[(SLOT_LABEL_SIZE + 2) * TIMER_MAX];  // 鳴っているタイマーの名前。続けて終わったら並べる
static bool          s_alarm_from_home;  // 機能の一覧か、その先の画面を見ているときに鳴った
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

static HistIndex s_hist_index;
static int       s_hist_len  = 0;
static int       s_hist_view = 0;  // 流れで見ている位置。s_hist_len なら、いちばん下の「新しい話」の場所
static char      s_answer_display[256];

// 会話の流れ（ADR-058）
static int16_t   s_flow_scroll;   // 見ている話が画面より長いとき、上から何 px 送ったか
static char      s_flow_note[64]; // 下の帯に出す、失敗などの文。空なら操作の案内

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

// 質問の行き先（ADR-059）。タイマーの満了で画面が替わっても覚えておく
typedef enum { AskNone, AskHeard, AskWaiting, AskFailed } AskState;  // AskHeard: 聞き取った文を、まだ見せていない
static AskState    s_ask;
static AppTimer   *s_ask_timer;     // 答えを待つ上限（ADR-067）
static int32_t     s_ask_prev;      // どの番号の続きとして話しているか。0 なら新しい話（ADR-061）
static char        s_ask_err[128];  // 答えをもらえなかった理由
static Card        s_ask_cards[CARD_MAX];  // 待っている間にセットされたもの。答えが届いたら履歴に入れる

// 読み上げ（ADR-038）
static uint8_t   s_volume = SPEAK_VOLUME;
static uint8_t   s_speed = SPEAK_SPEED;     // 話す速さ（百分率）
static bool      s_settings_speed;          // 値の画面が「話す速さ」か（false なら「音量」）

// 会話の消去（ADR-056）
typedef enum { ClearAsk, ClearWaiting, ClearFailed } ClearState;
static ClearState s_clear;
static AppTimer  *s_clear_timer;

static char      s_speak_note[32];    // PKJS からの状態（"prep" / "off" / "err:..."）
static bool      s_speak_result;      // 読み上げの結果（失敗の理由など）を帯に出すか。ほかの話へ移ったら消す
static bool      s_speak_asked;       // 長押しで頼まれた読み上げか。自動なら「オフ」は知らせない

// ---------------------------------------------------------------------------
// Forward declarations
// ---------------------------------------------------------------------------
static void show_screen(Screen screen);
static void to_flow(const char *note);
static void refresh_flow(void);
static void update_tick(void);
static void speak_stop(void);
static void speak_start(const char *text);
static void refresh_flow_strip(void);
static void refresh_setting_screen(void);
static void send_query(void);
static void heard_start(void);
static void heard_cancel(void);
static void start_listening(void);
static void mic_stopped(MicStreamStopReason reason, void *ctx);
static void listen_cancel(void);
static bool send_command(const char *command);
static void refresh_clear_screen(void);
static void refresh_slot_screen(void);
static void refresh_timer_set_screen(void);
static void refresh_timer_confirm_screen(void);
static void refresh_laps_screen(void);
static void refresh_alarm_screen(void);
static void refresh_home_menu(void);
static void home_open(void);
static void set_home_status(const char *text);
static int handle_timer_set(int32_t seconds, const char *label);
static int handle_stopwatch_start(const char *label);
static void clear_history(void);
static int hist_slot(int i);
static bool hist_cards_finish(int place, const Slot *slot);

// ---------------------------------------------------------------------------
// Slot helpers
// ---------------------------------------------------------------------------
static int timer_count(void) {
  int count = 0;
  for (int i = 0; i < SLOT_COUNT; i++) {
    if (s_slots[i].kind == SLOT_TIMER) count++;
  }
  return count;
}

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

static Slot *card_slot(const Card *card) {
  for (int i = 0; i < SLOT_COUNT; i++) {
    if (s_slots[i].kind == card->kind && s_slots[i].stamp == card->stamp) return &s_slots[i];
  }
  return NULL;
}

// 声でセットしたスロットのカードを、答えが届くまで置いておく
static void card_add(const Slot *slot) {
  for (int i = 0; i < CARD_MAX; i++) {
    Card *card = &s_ask_cards[i];
    if (card->kind != SLOT_EMPTY) continue;
    *card = (Card){ .kind = slot->kind, .stamp = slot->stamp };
    strcpy(card->label, slot->label);
    return;
  }
}

static bool cards_finish(Card *cards, int32_t stamp, time_t end_ts) {
  for (int i = 0; i < CARD_MAX; i++) {
    if (cards[i].kind == SLOT_EMPTY || cards[i].stamp != stamp) continue;
    cards[i].end_ts = (int32_t)end_ts;
    return true;
  }
  return false;
}

// タイマーが終わった。カードに時刻を残す
static void card_finish(const Slot *slot) {
  if (slot->stamp == 0 || cards_finish(s_ask_cards, slot->stamp, slot->target_ts)) return;
  for (int i = s_hist_len - 1; i >= 0; i--) {
    if (!(s_hist_index.cards & (1UL << hist_slot(i)))) continue;
    if (hist_cards_finish(hist_slot(i), slot)) return;
  }
}

// 同じ秒に 2 つ作っても重ならないようにする
static int32_t slot_new_stamp(void) {
  static int32_t last;
  int32_t now = (int32_t)time(NULL);
  last = now > last ? now : last + 1;
  return last;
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
      // 102 と 103 には、4 つまで使えた昔の版（ADR-022 より前）の残りがありうる。今の形でなければ捨てる
      if (i >= 2 && persist_get_size(PERSIST_KEY_SLOT_BASE + i) != (int)sizeof(Slot)) {
        persist_delete(PERSIST_KEY_SLOT_BASE + i);
        continue;
      }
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
// Pebble はその文字列を丸ごと描かない（答えが白紙になる）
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
// 予約できない（負の値）ときは、数秒ずらしてやり直す
static WakeupId schedule_wakeup(int idx, time_t *at) {
  for (int attempt = 0; attempt < WAKEUP_RETRY_MAX; attempt++) {
    WakeupId id = wakeup_schedule(*at, idx, true);
    if (id >= 0) return id;
    APP_LOG(APP_LOG_LEVEL_WARNING, "wakeup_schedule failed (%d), shifting", (int)id);
    *at += WAKEUP_RETRY_SHIFT_S;
  }
  return -1;
}

// 動いているタイマー全部の Wakeup を予約し直す（ADR-063）。1 つのアプリの予約は 1 分より近づけられないので、
// 早く終わるものから順に入れ、近すぎるものは後ろへずらす。target_ts は変えない。先に終わるもので
// アプリが開き、そのあとは tick_handler が正しい時刻に鳴らす。30 秒未満の予約もできないので、同じように後ろへずらす
static void wakeups_plan(void) {
  wakeup_cancel_all();
  time_t earliest = time(NULL) + TIMER_MIN_SECONDS;
  bool done[SLOT_COUNT] = { false };
  while (true) {
    int next = -1;
    for (int i = 0; i < SLOT_COUNT; i++) {
      if (done[i] || s_slots[i].kind != SLOT_TIMER || !s_slots[i].running) continue;
      if (next < 0 || s_slots[i].target_ts < s_slots[next].target_ts) next = i;
    }
    if (next < 0) return;
    Slot *s = &s_slots[next];
    time_t target = s->target_ts > earliest ? s->target_ts : earliest;
    s->wakeup_id = schedule_wakeup(next, &target);
    persist_slot(next);
    earliest = target + WAKEUP_GAP_S;
    done[next] = true;
  }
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

// 話している途中の状態か（流れのいちばん下に、続きとして描く）
static bool screen_is_asking(Screen screen) {
  return screen >= SCREEN_HEARD && screen <= SCREEN_ASK_FAIL;
}

// 流れを描く画面か。そうでなければ、機能の一覧か、そこから開く画面（と ALARM）
static bool screen_is_flow(Screen screen) {
  return screen == SCREEN_FLOW || screen_is_asking(screen);
}

static void handle_timer_fired(int idx) {
  if (idx < 0 || idx >= SLOT_COUNT || s_slots[idx].kind != SLOT_TIMER) return;
  // 鳴っている間に次が終わったら、名前を並べる
  size_t used = 0;
  if (s_current_screen == SCREEN_ALARM) {
    used = strlen(s_alarm_label);
    snprintf(s_alarm_label + used, sizeof(s_alarm_label) - used, "\xe3\x80\x81");  // UTF-8: "、"
    used = strlen(s_alarm_label);
  }
  if (s_slots[idx].label[0]) {
    copy_utf8(s_alarm_label + used, s_slots[idx].label, sizeof(s_alarm_label) - used);
  } else {
    format_hms(s_alarm_label + used, sizeof(s_alarm_label) - used, s_slots[idx].duration);
  }
  trim_utf8_tail(s_alarm_label);
  card_finish(&s_slots[idx]);
  clear_slot(idx);
  wakeups_plan();
  refresh_home_menu();
  stop_alarm_vibration();  // 続けて鳴ったとき、前の繰り返しを残さない
  start_alarm_vibration();
  if (s_current_screen != SCREEN_ALARM) s_alarm_from_home = !screen_is_flow(s_current_screen);
  show_screen(SCREEN_ALARM);
}

static void wakeup_handler(WakeupId id, int32_t cookie) {
  int idx = (int)cookie;
  if (idx < 0 || idx >= SLOT_COUNT) return;
  if (s_slots[idx].kind != SLOT_TIMER || s_slots[idx].wakeup_id != (int32_t)id) return;
  handle_timer_fired(idx);
}

// タイマーで起動したとき: 時刻になっているものを全部鳴らす。予約を後ろへずらしたものも、ここに入る
static void fire_due_timers(void) {
  time_t now = time(NULL);
  for (int i = 0; i < SLOT_COUNT; i++) {
    const Slot *s = &s_slots[i];
    if (s->kind == SLOT_TIMER && s->running && s->target_ts <= now) handle_timer_fired(i);
  }
}

// 起動時: Wakeup が失われた/発火済みのタイマーを整理する
static void sanitize_slots(void) {
  time_t now = time(NULL);
  bool lost = false;
  for (int i = 0; i < SLOT_COUNT; i++) {
    Slot *s = &s_slots[i];
    if (s->kind != SLOT_TIMER || !s->running) continue;
    if (wakeup_query(s->wakeup_id, NULL)) continue;  // 時刻が過ぎていれば、tick_handler が鳴らす
    if (now >= s->target_ts) {
      // アプリ外で発火済み (Wakeup 起動経路で通知済みのはず)
      card_finish(s);
      clear_slot(i);
    } else {
      lost = true;
    }
  }
  if (lost) wakeups_plan();
}

// ---------------------------------------------------------------------------
// History management
// ---------------------------------------------------------------------------
typedef struct {
  GSize   q;    // 質問の字の大きさ
  int16_t a_h;  // 答えの字の高さ。0 ならまだ測っていない
} FlowSize;
static FlowSize s_flow_sizes[HIST_CAP];  // 置き場所ごと

static uint32_t hist_key(int slot) {
  return PERSIST_KEY_HIST_BASE + slot * 4;
}

static void hist_read(int slot, HistEntry *entry) {
  memset(entry, 0, sizeof(*entry));
  uint32_t key = hist_key(slot);
  if (persist_exists(key)) persist_read_data(key, entry, HIST_HEAD_SIZE);
  if (persist_exists(key + 1)) persist_read_data(key + 1, entry->a, HIST_A_CHUNK);
  if (persist_exists(key + 2)) persist_read_data(key + 2, entry->a + HIST_A_CHUNK, HIST_A_SIZE - HIST_A_CHUNK);
  entry->q[HIST_Q_SIZE - 1] = '\0';
  entry->a[HIST_A_SIZE - 1] = '\0';
}

static void hist_delete(int slot) {
  for (int k = 0; k < 3; k++) persist_delete(hist_key(slot) + k);
}

// 入りきらなければ何も残さず false
static bool hist_write(int slot, const HistEntry *entry) {
  uint32_t key = hist_key(slot);
  hist_delete(slot);
  if (persist_write_data(key, entry, HIST_HEAD_SIZE) >= 0 &&
      persist_write_data(key + 1, entry->a, HIST_A_CHUNK) >= 0 &&
      (strlen(entry->a) < HIST_A_CHUNK ||
       persist_write_data(key + 2, entry->a + HIST_A_CHUNK, HIST_A_SIZE - HIST_A_CHUNK) >= 0)) {
    return true;
  }
  hist_delete(slot);
  return false;
}

// 読み込んだやり取り。見ている話の前後だけあれば足りるので、しばらく使っていないものから入れ替える
typedef struct {
  int       slot;  // -1 なら空
  uint32_t  used;
  HistEntry entry;
} HistCache;
static HistCache s_hist_cache[HIST_CACHE];
static uint32_t  s_hist_clock;

static void hist_cache_clear(void) {
  for (int i = 0; i < HIST_CACHE; i++) s_hist_cache[i] = (HistCache){ .slot = -1 };
}

// その置き場所の入れ物。なければ、いちばん長く使っていないものを空けて返す（中身は呼び出し側が入れる）
static HistCache *hist_cache_for(int slot) {
  HistCache *oldest = &s_hist_cache[0];
  for (int i = 0; i < HIST_CACHE; i++) {
    HistCache *cache = &s_hist_cache[i];
    if (cache->slot == slot) return cache;
    if (cache->used < oldest->used) oldest = cache;
  }
  return oldest;
}

// 古い順で i 番目の置き場所
static int hist_slot(int i) {
  return (s_hist_index.start + i) % HIST_CAP;
}

// 古い順で i 番目のやり取り。次に何件か読むと入れ替わるので、覚えておかない
static HistEntry *hist(int i) {
  int slot = hist_slot(i);
  HistCache *cache = hist_cache_for(slot);
  if (cache->slot != slot) {
    hist_read(slot, &cache->entry);
    cache->slot = slot;
  }
  cache->used = ++s_hist_clock;
  return &cache->entry;
}

// 「続き: ...」に出す質問だけ。遠くの話を 1 行のために読み込んで、見えている話を追い出さない
static void hist_question(int i, char *buf) {
  if (persist_read_data(hist_key(hist_slot(i)), buf, HIST_Q_SIZE) < 0) buf[0] = '\0';
  buf[HIST_Q_SIZE - 1] = '\0';
}

// 保存してあるカードに、終わった時刻を残す。読み上げている答えを追い出さないよう、hist() は使わない
static bool hist_cards_finish(int place, const Slot *slot) {
  struct {
    char q[HIST_Q_SIZE];
    Card cards[CARD_MAX];
  } head;  // HistEntry の頭と同じ並び
  _Static_assert(sizeof(head) == HIST_HEAD_SIZE, "head");
  if (persist_read_data(hist_key(place), &head, sizeof(head)) < (int)sizeof(head)) return false;
  if (!cards_finish(head.cards, slot->stamp, slot->target_ts)) return false;
  persist_write_data(hist_key(place), &head, sizeof(head));
  for (int i = 0; i < HIST_CACHE; i++) {
    if (s_hist_cache[i].slot == place) memcpy(s_hist_cache[i].entry.cards, head.cards, sizeof(head.cards));
  }
  return true;
}

static const TalkId *hist_id(int i) {
  return &s_hist_index.ids[hist_slot(i)];
}

static void hist_index_save(void) {
  s_hist_index.len = (uint8_t)s_hist_len;
  persist_write_data(PERSIST_KEY_HIST_INDEX, &s_hist_index, sizeof(s_hist_index));
}

static void hist_drop_oldest(void) {
  if (s_hist_len == 0) return;
  hist_delete(s_hist_index.start);
  s_hist_index.start = (uint8_t)((s_hist_index.start + 1) % HIST_CAP);
  s_hist_len--;
}

// いちばん新しいところに入れる。20 件になっていれば、いちばん古いものを消す。
// 保存できる量は OS の版で違い、入りきらなければ古いものから消す。タイマーの保存する場所も残すため、1 件多く消す
static void hist_add(const HistEntry *entry, TalkId id) {
  if (s_hist_len == HIST_CAP) hist_drop_oldest();
  int slot = hist_slot(s_hist_len);
  bool saved = hist_write(slot, entry);
  if (!saved) {
    while (!saved && s_hist_len > 0) {
      hist_drop_oldest();
      saved = hist_write(slot, entry);
    }
    hist_drop_oldest();
  }
  s_hist_len++;
  HistCache *cache = hist_cache_for(slot);
  cache->slot = slot;
  cache->used = ++s_hist_clock;
  cache->entry = *entry;
  s_hist_index.ids[slot] = id;
  s_hist_index.cards &= ~(1UL << slot);
  if (entry->cards[0].kind != SLOT_EMPTY) s_hist_index.cards |= 1UL << slot;
  s_flow_sizes[slot].a_h = 0;
  hist_index_save();
}

// 前の版の 5 件を移す。1 件ずつ、読んだら消してから書くので、途中で終わっても次の起動で残りを移せる
static void hist_migrate(void) {
  if (!persist_exists(PERSIST_KEY_OLD_META)) return;
  int len = persist_read_int(PERSIST_KEY_OLD_META);
  static HistEntry entry;  // スタックには大きい
  for (int i = 0; i < len && i < OLD_HIST_CAP; i++) {
    if (!persist_exists(PERSIST_KEY_OLD_Q_BASE + i)) continue;
    memset(&entry, 0, sizeof(entry));
    TalkId id = { 0, 0 };
    persist_read_data(PERSIST_KEY_OLD_Q_BASE + i, entry.q, sizeof(entry.q));
    persist_read_data(PERSIST_KEY_OLD_A0_BASE + i, entry.a, HIST_A_CHUNK);
    persist_read_data(PERSIST_KEY_OLD_A1_BASE + i, entry.a + HIST_A_CHUNK, HIST_A_SIZE - HIST_A_CHUNK);
    if (persist_exists(PERSIST_KEY_OLD_CARD_BASE + i)) {
      persist_read_data(PERSIST_KEY_OLD_CARD_BASE + i, entry.cards, sizeof(entry.cards));
    }
    if (persist_exists(PERSIST_KEY_OLD_TURN_BASE + i)) {
      persist_read_data(PERSIST_KEY_OLD_TURN_BASE + i, &id, sizeof(id));
    }
    entry.q[HIST_Q_SIZE - 1] = '\0';
    entry.a[HIST_A_SIZE - 1] = '\0';
    trim_utf8_tail(entry.q);  // さらに前の版が、文字の途中で切って保存したもの
    trim_utf8_tail(entry.a);
    persist_delete(PERSIST_KEY_OLD_Q_BASE + i);
    persist_delete(PERSIST_KEY_OLD_A0_BASE + i);
    persist_delete(PERSIST_KEY_OLD_A1_BASE + i);
    persist_delete(PERSIST_KEY_OLD_CARD_BASE + i);
    persist_delete(PERSIST_KEY_OLD_TURN_BASE + i);
    hist_add(&entry, id);
  }
  persist_delete(PERSIST_KEY_OLD_META);
}

static void history_load(void) {
  hist_cache_clear();
  memset(&s_hist_index, 0, sizeof(s_hist_index));
  memset(s_flow_sizes, 0, sizeof(s_flow_sizes));
  if (persist_exists(PERSIST_KEY_HIST_INDEX)) {
    persist_read_data(PERSIST_KEY_HIST_INDEX, &s_hist_index, sizeof(s_hist_index));
    if (s_hist_index.len > HIST_CAP || s_hist_index.start >= HIST_CAP) {
      memset(&s_hist_index, 0, sizeof(s_hist_index));
    }
  }
  s_hist_len = s_hist_index.len;
  hist_migrate();
  persist_delete(PERSIST_KEY_OLD_TIME);
  s_hist_view = s_hist_len;  // いつも「新しい話」の場所から始める（ADR-065）
  s_flow_scroll = 0;
}

static void clear_history(void) {
  for (int i = 0; i < s_hist_len; i++) {
    hist_delete(hist_slot(i));
  }
  persist_delete(PERSIST_KEY_HIST_INDEX);
  hist_cache_clear();
  memset(&s_hist_index, 0, sizeof(s_hist_index));
  s_hist_len    = 0;
  s_hist_view   = 0;
  s_flow_scroll = 0;
}

static void push_history(const char *q, const char *a, int32_t turn, int32_t prev) {
  static HistEntry entry;  // スタックには大きい
  memset(&entry, 0, sizeof(entry));
  copy_utf8(entry.q, q, HIST_Q_SIZE);
  copy_utf8(entry.a, a, HIST_A_SIZE);
  memcpy(entry.cards, s_ask_cards, sizeof(s_ask_cards));
  memset(s_ask_cards, 0, sizeof(s_ask_cards));
  hist_add(&entry, (TalkId){ turn, prev });
  s_hist_view   = s_hist_len - 1;
  s_flow_scroll = 0;
}

// ---------------------------------------------------------------------------
// スクロールできる文の画面 (Lap 一覧)
// ---------------------------------------------------------------------------
// タイトル+スクロール本文+下部ヒントのレイヤーを使い回し、中身だけ差し替える。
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

// ---------------------------------------------------------------------------
// 会話の流れ (SCREEN_FLOW、ADR-058)
// ---------------------------------------------------------------------------
// やり取りを古い順に縦につなぎ、最後に「新しい話」の場所を置いた 1 枚の絵を、上下に動かして見せる。
// 見ている話は上端にそろえる。ただし下が余るときは、余らないところまで下げて、前の話の終わりを見せる。
#define FLOW_TOP         32   // 上の帯（26px）の下から、少し空けて描く
#define FLOW_MARGIN      6
#define FLOW_BUBBLE_W    166  // 質問の字の幅の上限
#define FLOW_BUBBLE_PAD  7
#define FLOW_Q_EXTRA     10   // 質問の字の高さに足す、吹き出しの余白と、答えまでの間
#define FLOW_A_EXTRA     10   // 答えの字の下から、区切りの線まで
#define FLOW_GAP         10   // 区切りの線から、次の話まで
#define FLOW_LEAD        32   // 上に何もない「新しい話」と聞き取り中は、これだけ下げて描く
#define FLOW_NEW_H       82   // 「新しい話」の場所の高さ（操作の案内つき）
#define FLOW_NEXT_H      24   // 見ている話の下に見える「新しい話」
#define FLOW_KEY_H       22   // 操作の案内 1 行
#define FLOW_KEY_GAP     8    // 操作の案内と、その上の字との間
#define FLOW_KEY_X       56   // ボタンの名前の後ろ、することを書く位置
#define FLOW_STEP        96   // 長い答えを 1 回で送る量（4 行分）
#define FLOW_TIE_H       24   // 「続き: ...」の行（ADR-061）
#define FLOW_CARD_H      72   // 動いているタイマー（ADR-060）。下の 4px は残りの線
#define FLOW_CARD_SW_H   64   // ストップウォッチ。線はない
#define FLOW_CARD_DONE_H 46   // 終わったもの
#define FLOW_CARD_GAP    6

static GRect flow_bounds(void) {
  return layer_get_bounds(s_flow_layer);
}

static int16_t flow_view_h(void) {
  return flow_bounds().size.h - FLOW_TOP;
}

static GSize flow_text_size(const char *text, const char *font, int16_t width) {
  return graphics_text_layout_get_content_size(text, fonts_get_system_font(font), GRect(0, 0, width, 4000),
                                               GTextOverflowModeWordWrap, GTextAlignmentLeft);
}

static int16_t flow_text_w(void) {
  return flow_bounds().size.w - FLOW_MARGIN * 2;
}

// カードがあれば主役はカードなので、答え（「セットしました」など）は小さい字で添える
static const char *flow_answer_font(int i) {
  return hist(i)->cards[0].kind != SLOT_EMPTY ? FONT_KEY_GOTHIC_18 : FONT_KEY_GOTHIC_24_BOLD;
}

static int16_t flow_card_h(const Card *card) {
  const Slot *slot = card_slot(card);
  return !slot ? FLOW_CARD_DONE_H : slot->kind == SLOT_TIMER ? FLOW_CARD_H : FLOW_CARD_SW_H;
}

// 1 件のカード全部の高さ。終わると変わるので、覚えずに毎回数える
static int16_t flow_cards_h(int i) {
  int16_t h = 0;
  for (int k = 0; k < CARD_MAX && hist(i)->cards[k].kind != SLOT_EMPTY; k++) {
    h += flow_card_h(&hist(i)->cards[k]) + FLOW_CARD_GAP;
  }
  return h;
}

static const FlowSize *flow_size(int i) {
  FlowSize *size = &s_flow_sizes[hist_slot(i)];
  if (size->a_h == 0) {
    size->q = flow_text_size(hist(i)->q, FONT_KEY_GOTHIC_18, FLOW_BUBBLE_W);
    size->a_h = flow_text_size(hist(i)->a, flow_answer_font(i), flow_text_w()).h;
    if (size->a_h <= 0) size->a_h = 1;
  }
  return size;
}

// 操作の案内。ボタンの名前と、押すとすること
typedef struct {
  const char *key;
  const char *act;
} KeyHint;
static const KeyHint KEYS_NEW[] = {
  { "UP",   "\xe5\x89\x8d\xe3\x81\xae\xe8\xa9\xb1" },  // UTF-8: "前の話"
  { "DOWN", "\xe6\xa9\x9f\xe8\x83\xbd" },  // UTF-8: "機能"
};
static const KeyHint KEYS_LISTEN[] = {
  { "SEL",  "\xe7\xb5\x82\xe3\x82\x8f\xe3\x82\x8b" },  // UTF-8: "終わる"
  { "BACK", "\xe3\x82\x84\xe3\x82\x81\xe3\x82\x8b" },  // UTF-8: "やめる"
};
static const KeyHint KEYS_STT_FAIL[] = { { "BACK", "\xe8\xa8\x80\xe3\x81\x84\xe7\x9b\xb4\xe3\x81\x99" } };  // UTF-8: "言い直す"
static const KeyHint KEYS_ASK_FAIL[] = { { "BACK", "\xe8\xb3\xaa\xe5\x95\x8f\xe3\x82\x92\xe6\x8d\xa8\xe3\x81\xa6\xe3\x82\x8b" } };  // UTF-8: "質問を捨てる"

// 話している途中の 1 件（ADR-059）。「新しい話」の場所の代わりに描く
typedef struct {
  const char *q;     // 吹き出しの字。まだなければ ""
  const char *a;     // その下の字。なければ ""
  const char *sub;   // さらに下の小さい字。なければ ""
  const KeyHint *keys;  // いちばん下の、操作の案内
  int         key_count;
  FlowSize    size;
  int16_t     sub_h;
} FlowAsk;
static FlowAsk s_flow_ask;

static void flow_ask_set(const char *q, const char *a, const char *sub, const KeyHint *keys, int key_count) {
  s_flow_ask = (FlowAsk){
    .q = q, .a = a, .sub = sub, .keys = keys, .key_count = key_count,
    .size = {
      .q = q[0] ? flow_text_size(q, FONT_KEY_GOTHIC_18, FLOW_BUBBLE_W) : GSizeZero,
      .a_h = a[0] ? flow_text_size(a, FONT_KEY_GOTHIC_24_BOLD, flow_text_w()).h : 0,
    },
    .sub_h = sub[0] ? flow_text_size(sub, FONT_KEY_GOTHIC_18, flow_text_w()).h + 4 : 0,  // 4 = 上の字との間
  };
}

// 今の状態を、流れに描く形にする
static void flow_ask_refresh(void) {
  switch (s_current_screen) {
    case SCREEN_LISTEN:
      // 聞き取り中は、画面の下にシステムの「Listening」が出て帯を隠すので、操作は帯の上に書く
      if (s_listen == ListenOn) {
        flow_ask_set("", "\xe8\xa9\xb1\xe3\x81\x97\xe3\x81\xa6\xe3\x81\x8f\xe3\x81\xa0\xe3\x81\x95\xe3\x81\x84", "", KEYS_LISTEN, ARRAY_LENGTH(KEYS_LISTEN));  // UTF-8: "話してください"
      } else {
        flow_ask_set("", "\xe6\xba\x96\xe5\x82\x99\xe4\xb8\xad...", "", NULL, 0);  // UTF-8: "準備中..."
      }
      break;
    case SCREEN_TRANSCRIBE:
      flow_ask_set("", "\xe6\x96\x87\xe5\xad\x97\xe3\x81\xab\xe3\x81\x97\xe3\x81\xa6\xe3\x81\x84\xe3\x81\xbe\xe3\x81\x99...", "", NULL, 0);  // UTF-8: "文字にしています..."
      break;
    case SCREEN_STT_FAIL:
      flow_ask_set("", "\xe6\x96\x87\xe5\xad\x97\xe3\x81\xab\xe3\x81\xa7\xe3\x81\x8d\xe3\x81\x9a", s_stt_err, KEYS_STT_FAIL, ARRAY_LENGTH(KEYS_STT_FAIL));  // UTF-8: "文字にできず"
      break;
    case SCREEN_HEARD:
      flow_ask_set(s_query_buf, "", "", NULL, 0);
      break;
    case SCREEN_LOADING:
      flow_ask_set(s_query_buf, "\xe8\x80\x83\xe3\x81\x88\xe4\xb8\xad...", "", NULL, 0);  // UTF-8: "考え中..."
      break;
    case SCREEN_ASK_FAIL:
      flow_ask_set(s_query_buf, s_ask_err, "", KEYS_ASK_FAIL, ARRAY_LENGTH(KEYS_ASK_FAIL));
      break;
    default:
      break;
  }
}

// 濃く描く位置。話している途中は、見ていた位置（s_hist_view）を変えずに、いちばん下を見せる
static int flow_view(void) {
  return screen_is_asking(s_current_screen) ? s_hist_len : s_hist_view;
}

// i 番目がどの番号の続きか。0 なら新しい話
static int32_t flow_prev(int i) {
  if (i < s_hist_len) return hist_id(i)->prev;
  return screen_is_asking(s_current_screen) ? s_ask_prev : 0;
}

// すぐ上の話の続きか。そうなら、間の線を引かない
static bool flow_continues(int i) {
  return i > 0 && i <= s_hist_len && flow_prev(i) != 0 && hist_id(i - 1)->turn == flow_prev(i);
}

// 離れた話の続きなら、どの話の続きかを 1 行で出す
static int16_t flow_tie_h(int i) {
  return flow_prev(i) != 0 && !flow_continues(i) ? FLOW_TIE_H : 0;
}

// 見ている話の上に見せる、いちばん古い話。続いている話だけを見せ、ほかの話は UP で移るまで出さない（ADR-065）
static int flow_first(void) {
  int i = flow_view();
  while (flow_continues(i)) i--;
  return i;
}

static int hist_find(int32_t turn) {
  for (int i = s_hist_len - 1; turn != 0 && i >= 0; i--) {
    if (hist_id(i)->turn == turn) return i;
  }
  return -1;
}

// 濃く描く話か。見ている話と、それがさかのぼって続いている話（次に話すとき、モデルに渡る会話）
static bool flow_in_talk(int i) {
  int at = flow_view();
  int left = at < s_hist_len ? TALK_MAX : TALK_MAX + 1;
  for (; at >= 0 && left > 0; left--) {
    if (at == i) return true;
    at = hist_find(flow_prev(at));
  }
  return false;
}

static int16_t flow_height(int i) {
  if (i >= s_hist_len && screen_is_asking(s_current_screen)) {
    const FlowAsk *ask = &s_flow_ask;
    return flow_tie_h(i) + (ask->q[0] ? ask->size.q.h + FLOW_Q_EXTRA : 0) + ask->size.a_h + ask->sub_h +
           (ask->key_count ? FLOW_KEY_GAP + ask->key_count * FLOW_KEY_H : 0) + FLOW_A_EXTRA;
  }
  if (i >= s_hist_len) return i == flow_view() ? FLOW_NEW_H : FLOW_NEXT_H;
  const FlowSize *size = flow_size(i);
  return flow_tie_h(i) + size->q.h + FLOW_Q_EXTRA + flow_cards_h(i) + size->a_h + FLOW_A_EXTRA + FLOW_GAP;
}

// 見ている話の終わりまで送るのに必要な量。画面に収まっていれば 0
static int16_t flow_scroll_max(void) {
  int16_t over = flow_height(s_hist_view) - FLOW_GAP - flow_view_h();
  return s_hist_view < s_hist_len && over > 0 ? over : 0;
}

// 見ている話の上端の y
static int16_t flow_anchor(void) {
  int view = flow_view();
  int16_t view_h = flow_view_h();
  int16_t below = 0;
  for (int i = view; i <= s_hist_len && below < view_h; i++) below += flow_height(i);
  // 質問が長いと、その下の「考え中...」や失敗の理由が画面の外に出る。待っている間は、質問の終わりのほうを見せる
  if (below > view_h && (s_current_screen == SCREEN_LOADING || s_current_screen == SCREEN_ASK_FAIL)) {
    return FLOW_TOP + view_h - below;
  }
  if (below >= view_h) return FLOW_TOP - (view == s_hist_view ? s_flow_scroll : 0);
  int16_t room = view_h - below;
  int16_t above = 0;
  int first = flow_first();
  // 「新しい話」と、まだ質問のない聞き取り中で、上に何もないとき
  if (view == s_hist_len && first == view && !(screen_is_asking(s_current_screen) && s_flow_ask.q[0])) {
    return FLOW_TOP + FLOW_LEAD;
  }
  for (int i = view - 1; i >= first && above < room; i--) above += flow_height(i);
  return FLOW_TOP + (above < room ? above : room);
}

static void flow_draw_bubble(GContext *ctx, const char *text, GSize size, int16_t y, bool current) {
  int16_t w = size.w + FLOW_BUBBLE_PAD * 2;
  GRect bubble = GRect(flow_bounds().size.w - w - FLOW_MARGIN, y, w, size.h + 6);
  graphics_context_set_stroke_color(ctx, current ? GColorBlack : GColorLightGray);
  graphics_draw_round_rect(ctx, bubble, 3);
  graphics_context_set_text_color(ctx, current ? GColorBlack : GColorDarkGray);
  graphics_draw_text(ctx, text, fonts_get_system_font(FONT_KEY_GOTHIC_18),
                     GRect(bubble.origin.x + FLOW_BUBBLE_PAD, y - 1, FLOW_BUBBLE_W, size.h + 8),  // 測ったときと同じ幅
                     GTextOverflowModeWordWrap, GTextAlignmentLeft, NULL);
}

static void flow_draw_keys(GContext *ctx, const KeyHint *keys, int count, int16_t y) {
  graphics_context_set_text_color(ctx, GColorBlack);
  for (int i = 0; i < count; i++, y += FLOW_KEY_H) {
    graphics_draw_text(ctx, keys[i].key, fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD),
                       GRect(FLOW_MARGIN, y, FLOW_KEY_X - FLOW_MARGIN, FLOW_KEY_H),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
    graphics_draw_text(ctx, keys[i].act, fonts_get_system_font(FONT_KEY_GOTHIC_18),
                       GRect(FLOW_KEY_X, y, flow_bounds().size.w - FLOW_KEY_X, FLOW_KEY_H),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  }
}

static void flow_draw_ask(GContext *ctx, int16_t y) {
  const FlowAsk *ask = &s_flow_ask;
  if (ask->q[0]) {
    flow_draw_bubble(ctx, ask->q, ask->size.q, y, true);
    y += ask->size.q.h + FLOW_Q_EXTRA;
  }
  graphics_context_set_text_color(ctx, GColorBlack);
  if (ask->a[0]) {
    graphics_draw_text(ctx, ask->a, fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD),
                       GRect(FLOW_MARGIN, y, flow_text_w(), ask->size.a_h + 8),
                       GTextOverflowModeWordWrap, GTextAlignmentLeft, NULL);
  }
  y += ask->size.a_h;
  if (ask->sub[0]) {
    graphics_draw_text(ctx, ask->sub, fonts_get_system_font(FONT_KEY_GOTHIC_18),
                       GRect(FLOW_MARGIN, y + 4, flow_text_w(), ask->sub_h + 8),
                       GTextOverflowModeWordWrap, GTextAlignmentLeft, NULL);
  }
  flow_draw_keys(ctx, ask->keys, ask->key_count, y + ask->sub_h + FLOW_KEY_GAP);
}

// 動いている間（止めている間も）は残り・経過の時間、終わったら終わった時刻
static void flow_draw_card(GContext *ctx, const Card *card, int16_t y) {
  const Slot *slot = card_slot(card);
  int16_t w = flow_text_w();

  char title[64];
  // ストップウォッチは、名前があると 1 行に収まらないので短く書く
  const char *name = card->kind == SLOT_TIMER ? "\xe3\x82\xbf\xe3\x82\xa4\xe3\x83\x9e\xe3\x83\xbc"                          // UTF-8: "タイマー"
                     : card->label[0] ? "\xe8\xa8\x88\xe6\xb8\xac"              // UTF-8: "計測"
                                      : "\xe3\x82\xb9\xe3\x83\x88\xe3\x83\x83\xe3\x83\x97\xe3\x82\xa6\xe3\x82\xa9\xe3\x83\x83\xe3\x83\x81";  // UTF-8: "ストップウォッチ"
  snprintf(title, sizeof(title), "%s%s%s%s", name, card->label[0] ? " " : "", card->label,
           slot && !slot->running ? "(\xe5\x81\x9c\xe6\xad\xa2)" : "");  // UTF-8: "(停止)"
  graphics_context_set_text_color(ctx, slot ? GColorBlack : GColorDarkGray);
  graphics_draw_text(ctx, title, fonts_get_system_font(FONT_KEY_GOTHIC_18),
                     GRect(FLOW_MARGIN, y, w, 22),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);

  char text[40];
  if (slot) {
    int32_t seconds = slot_display_seconds(slot);
    format_hms(text, sizeof(text), seconds);
    graphics_draw_text(ctx, text, fonts_get_system_font(FONT_KEY_LECO_42_NUMBERS), GRect(FLOW_MARGIN, y + 16, w, 50),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
    if (slot->kind == SLOT_TIMER && slot->duration > 0) {  // 残りの割合
      graphics_context_set_fill_color(ctx, GColorLightGray);
      graphics_fill_rect(ctx, GRect(FLOW_MARGIN, y + 66, w, 4), 0, GCornerNone);
      graphics_context_set_fill_color(ctx, slot->running ? COLOR_LIVE : GColorDarkGray);
      graphics_fill_rect(ctx, GRect(FLOW_MARGIN, y + 66, (int16_t)((int64_t)w * seconds / slot->duration), 4), 0, GCornerNone);
    }
    return;
  }
  if (card->end_ts) {
    time_t end = card->end_ts;
    size_t len = strftime(text, sizeof(text), clock_is_24h_style() ? "%H:%M" : "%I:%M", localtime(&end));
    snprintf(text + len, sizeof(text) - len, "\xe3\x81\xab\xe7\xb5\x82\xe4\xba\x86");  // UTF-8: "に終了"
  } else {
    strcpy(text, card->kind == SLOT_TIMER ? "\xe5\x8f\x96\xe3\x82\x8a\xe6\xb6\x88\xe3\x81\x97\xe3\x81\xbe\xe3\x81\x97\xe3\x81\x9f"      // UTF-8: "取り消しました"
                                          : "\xe3\x83\xaa\xe3\x82\xbb\xe3\x83\x83\xe3\x83\x88\xe3\x81\x97\xe3\x81\xbe\xe3\x81\x97\xe3\x81\x9f");  // UTF-8: "リセットしました"
  }
  graphics_draw_text(ctx, text, fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD),
                     GRect(FLOW_MARGIN, y + 16, w, 30),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
}

static void flow_draw_entry(GContext *ctx, int i, int16_t y) {
  GRect b = flow_bounds();
  bool current = flow_in_talk(i);
  if (flow_tie_h(i) > 0) {
    char tie[HIST_Q_SIZE + 16] = "\xe5\x89\x8d\xe3\x81\xae\xe8\xa9\xb1\xe3\x81\xae\xe7\xb6\x9a\xe3\x81\x8d";  // UTF-8: "前の話の続き"（もう履歴にない）
    int from = hist_find(flow_prev(i));
    if (from >= 0) {
      char q[HIST_Q_SIZE];
      hist_question(from, q);
      snprintf(tie, sizeof(tie), "\xe7\xb6\x9a\xe3\x81\x8d: %s", q);  // UTF-8: "続き: %s"
    }
    graphics_context_set_text_color(ctx, current ? GColorDarkGray : GColorLightGray);
    graphics_draw_text(ctx, tie, fonts_get_system_font(FONT_KEY_GOTHIC_18),
                       GRect(FLOW_MARGIN, y - 2, flow_text_w(), 22),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
    y += FLOW_TIE_H;
  }
  if (i >= s_hist_len && screen_is_asking(s_current_screen)) {
    flow_draw_ask(ctx, y);
    return;
  }
  if (i >= s_hist_len) {
    graphics_context_set_text_color(ctx, current ? GColorBlack : GColorLightGray);
    graphics_draw_text(ctx, "\xe6\x96\xb0\xe3\x81\x97\xe3\x81\x84\xe8\xa9\xb1",  // UTF-8: "新しい話"
                       fonts_get_system_font(current ? FONT_KEY_GOTHIC_24_BOLD : FONT_KEY_GOTHIC_18),
                       GRect(FLOW_MARGIN, current ? y : y - 4, flow_text_w(), 30),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
    if (!current) return;
    int skip = s_hist_len > 0 ? 0 : 1;  // 履歴がなければ「UP 前の話」は出さない
    flow_draw_keys(ctx, KEYS_NEW + skip, ARRAY_LENGTH(KEYS_NEW) - skip, y + 28 + FLOW_KEY_GAP);
    return;
  }

  const FlowSize *size = flow_size(i);
  flow_draw_bubble(ctx, hist(i)->q, size->q, y, current);

  int16_t a_y = y + size->q.h + FLOW_Q_EXTRA;
  for (int k = 0; k < CARD_MAX && hist(i)->cards[k].kind != SLOT_EMPTY; k++) {
    flow_draw_card(ctx, &hist(i)->cards[k], a_y);
    a_y += flow_card_h(&hist(i)->cards[k]) + FLOW_CARD_GAP;
  }
  int16_t line_y = a_y + size->a_h + FLOW_A_EXTRA;
  if (a_y < b.size.h && line_y > FLOW_TOP) {  // 画面の外の長い答えは、並べる計算もさせない
    graphics_context_set_text_color(ctx, current ? GColorBlack : GColorLightGray);
    graphics_draw_text(ctx, hist(i)->a, fonts_get_system_font(flow_answer_font(i)),
                       GRect(FLOW_MARGIN, a_y, b.size.w - FLOW_MARGIN * 2, size->a_h + 8),
                       GTextOverflowModeWordWrap, GTextAlignmentLeft, NULL);
  }
  if (flow_continues(i + 1)) return;
  graphics_context_set_fill_color(ctx, GColorLightGray);
  graphics_fill_rect(ctx, GRect(FLOW_MARGIN, line_y, b.size.w - FLOW_MARGIN * 2, 1), 0, GCornerNone);
}

// そのスロットのカードが画面に見えているか（下の枠が少し隠れるくらいなら、時間は読める）
static bool flow_shows_slot(const Slot *slot) {
  int16_t bottom = flow_bounds().size.h;
  int first = flow_first();
  int top = flow_view();
  int16_t y = flow_anchor();
  while (top > first && y > FLOW_TOP) y -= flow_height(--top);
  for (int i = top; i < s_hist_len && y < bottom; i++) {
    int16_t card_y = y + flow_tie_h(i) + flow_size(i)->q.h + FLOW_Q_EXTRA;
    for (int k = 0; k < CARD_MAX && hist(i)->cards[k].kind != SLOT_EMPTY; k++) {
      const Card *card = &hist(i)->cards[k];
      int16_t h = flow_card_h(card);
      if (card_slot(card) == slot) return card_y >= FLOW_TOP && card_y + h <= bottom + 8;
      card_y += h + FLOW_CARD_GAP;
    }
    y += flow_height(i);
  }
  return false;
}

// 下の帯に出すスロット。動いていて、カードが見えていないもののうち、先に鳴るタイマー。なければ SW
static const Slot *flow_strip_slot(void) {
  const Slot *best = NULL;
  for (int i = 0; i < SLOT_COUNT; i++) {
    const Slot *slot = &s_slots[i];
    if (slot->kind == SLOT_EMPTY || !slot->running || flow_shows_slot(slot)) continue;
    if (!best || (slot->kind == SLOT_TIMER &&
                  (best->kind != SLOT_TIMER || slot->target_ts < best->target_ts))) best = slot;
  }
  return best;
}

static void flow_draw(Layer *layer, GContext *ctx) {
  GRect b = flow_bounds();
  int16_t anchor = flow_anchor();
  int16_t y = anchor;
  for (int i = flow_view(); i <= s_hist_len && y < b.size.h; i++) {
    flow_draw_entry(ctx, i, y);
    y += flow_height(i);
  }
  y = anchor;
  for (int i = flow_view() - 1, first = flow_first(); i >= first && y > FLOW_TOP; i--) {
    y -= flow_height(i);
    flow_draw_entry(ctx, i, y);
  }
}

// 上の帯。流れに重ねて描くので、地も塗る
static void head_draw(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  graphics_context_set_fill_color(ctx, GColorWhite);
  graphics_fill_rect(ctx, b, 0, GCornerNone);

  const char *tag = "Wrist Agent";
  char num[12] = "";
  if (screen_is_asking(s_current_screen)) {
    tag = s_ask_prev ? "\xe7\xb6\x9a\xe3\x81\x8d" : "\xe6\x96\xb0\xe3\x81\x97\xe3\x81\x84\xe8\xa9\xb1";  // UTF-8: "続き" / "新しい話"
  } else if (s_hist_view < s_hist_len) {
    tag = "\xe4\xbc\x9a\xe8\xa9\xb1";  // UTF-8: "会話"
    snprintf(num, sizeof(num), "%d", s_hist_view + 1);
  }
  int16_t tag_w = flow_text_size(tag, FONT_KEY_GOTHIC_18, b.size.w).w + 10;
  graphics_context_set_fill_color(ctx, GColorBlack);
  graphics_fill_rect(ctx, GRect(0, 0, tag_w, HEAD_H), 0, GCornerNone);
  graphics_fill_rect(ctx, GRect(0, HEAD_H - 2, b.size.w, 2), 0, GCornerNone);
  graphics_context_set_text_color(ctx, GColorWhite);
  graphics_draw_text(ctx, tag, fonts_get_system_font(FONT_KEY_GOTHIC_18), GRect(5, 0, tag_w, HEAD_H),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);

  char now[8];
  time_t t = time(NULL);
  strftime(now, sizeof(now), clock_is_24h_style() ? "%H:%M" : "%I:%M", localtime(&t));
  const char *digits = !clock_is_24h_style() && now[0] == '0' ? now + 1 : now;
  graphics_context_set_text_color(ctx, GColorBlack);
  graphics_draw_text(ctx, num, fonts_get_system_font(FONT_KEY_LECO_20_BOLD_NUMBERS),
                     GRect(tag_w + 6, -1, 40, HEAD_H), GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  graphics_draw_text(ctx, digits, fonts_get_system_font(FONT_KEY_LECO_20_BOLD_NUMBERS),
                     GRect(0, -1, b.size.w - 5, HEAD_H), GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
}

// 右下のボタンの幅
static int16_t strip_button_w(char *text, size_t size) {
  if (!s_strip.key) return 0;
  snprintf(text, size, "%s %s", s_strip.key, s_strip.act);
  return flow_text_size(text, FONT_KEY_GOTHIC_18, 200).w + 10;
}

static void strip_draw(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  GColor ground = s_strip.live ? GColorBlack : GColorWhite;
  GColor ink = s_strip.live ? GColorWhite : GColorBlack;
  graphics_context_set_fill_color(ctx, ground);
  graphics_fill_rect(ctx, b, 0, GCornerNone);
  graphics_context_set_fill_color(ctx, GColorBlack);
  graphics_fill_rect(ctx, GRect(0, 0, b.size.w, 2), 0, GCornerNone);

  char button[40];
  int16_t right = b.size.w - strip_button_w(button, sizeof(button));
  if (s_strip.key) {
    graphics_context_set_fill_color(ctx, ink);
    graphics_fill_rect(ctx, GRect(right, 2, b.size.w - right, b.size.h - 2), 0, GCornerNone);
    graphics_context_set_text_color(ctx, ground);
    graphics_draw_text(ctx, button, fonts_get_system_font(FONT_KEY_GOTHIC_18), GRect(right + 5, 3, b.size.w, 24),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  }
  int16_t x = 6;
  if (s_strip.dot) {
    graphics_context_set_fill_color(ctx, COLOR_LIVE);
    graphics_fill_rect(ctx, GRect(x, 10, 8, 8), 0, GCornerNone);
    x += 14;
  }
  graphics_context_set_text_color(ctx, ink);
  graphics_draw_text(ctx, s_strip.state, fonts_get_system_font(FONT_KEY_GOTHIC_18), GRect(x, 3, right - x - 2, 24),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
}

static void strip_set(const char *state, const char *key, const char *act) {
  copy_utf8(s_strip.state, state, sizeof(s_strip.state));
  s_strip.key = key;
  s_strip.act = act;
  s_strip.live = s_strip.dot = false;
  layer_mark_dirty(s_strip_layer);
}

static void strip_set_live(const char *state, const char *key, const char *act) {
  strip_set(state, key, act);
  s_strip.live = s_strip.dot = true;
}

// 知らせ。ボタンと並べて入りきらなければ、知らせを優先してボタンを出さない
static void strip_set_note(const char *note, const char *key, const char *act) {
  strip_set(note, key, act);
  char button[40];
  int16_t room = layer_get_bounds(s_strip_layer).size.w - 8 - strip_button_w(button, sizeof(button));
  GSize size = graphics_text_layout_get_content_size(note, fonts_get_system_font(FONT_KEY_GOTHIC_18),
                                                     GRect(0, 0, 1000, 40), GTextOverflowModeWordWrap, GTextAlignmentLeft);
  if (size.w > room) s_strip.key = NULL;
}

static void refresh_flow(void) {
  flow_ask_refresh();
  layer_mark_dirty(s_flow_layer);
  layer_mark_dirty(s_head_layer);
  refresh_flow_strip();
}

// 流れに戻る。見ていた位置は変えない。note は下の帯に出す文で、ボタンを押すと消える
static void to_flow(const char *note) {
  s_ask = AskNone;
  copy_utf8(s_flow_note, note, sizeof(s_flow_note));
  s_speak_result = false;
  show_screen(SCREEN_FLOW);
}

static void flow_go(int view) {
  speak_stop();
  s_speak_result = false;
  s_flow_note[0] = '\0';
  s_hist_view = view;
  s_flow_scroll = 0;
  refresh_flow();
}

static void flow_scroll_to(int16_t scroll) {
  s_flow_scroll = scroll;
  s_flow_note[0] = '\0';
  refresh_flow();
}

// 見ている話の続きとして話す。「新しい話」の場所なら、前の話を渡さない
static void talk_from_view(void) {
  s_ask_prev = s_hist_view < s_hist_len ? hist_id(s_hist_view)->turn : 0;
  start_listening();
}

// どこを見ていても話せる。読み上げ中（合成中も）は止めるだけで、もう一度押すと話す（ADR-064）
static void flow_select_click(ClickRecognizerRef r, void *ctx) {
  bool speaking = pcm_player_stats()->state != PcmPlayerIdle;
  speak_stop();  // 読み上げの頼み直しを待っているときも、ここでやめる
  if (speaking) return;
  s_flow_note[0] = '\0';
  talk_from_view();
}

static void flow_select_long_click(ClickRecognizerRef r, void *ctx) {
  if (pcm_player_stats()->state != PcmPlayerIdle) {
    speak_stop();
    return;
  }
  if (s_hist_view >= s_hist_len) return;
  s_flow_note[0] = '\0';
  s_speak_asked = true;
  speak_start(hist(s_hist_view)->a);
}

static void flow_up_click(ClickRecognizerRef r, void *ctx) {
  if (s_flow_scroll > 0) {
    flow_scroll_to(s_flow_scroll > FLOW_STEP ? s_flow_scroll - FLOW_STEP : 0);
  } else if (s_hist_view > 0) {
    flow_go(s_hist_view - 1);
  }
}

static void flow_down_click(ClickRecognizerRef r, void *ctx) {
  int16_t max = flow_scroll_max();
  if (s_flow_scroll < max) {
    flow_scroll_to(s_flow_scroll + FLOW_STEP < max ? s_flow_scroll + FLOW_STEP : max);
  } else if (s_hist_view < s_hist_len) {
    flow_go(s_hist_view + 1);
  } else {
    home_open();
  }
}

static void flow_back_click(ClickRecognizerRef r, void *ctx) {
  if (pcm_player_stats()->state != PcmPlayerIdle) {
    speak_stop();
  } else {
    window_stack_remove(s_window, true);
  }
}

static void flow_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_SELECT, flow_select_click);
  window_long_click_subscribe(BUTTON_ID_SELECT, 700, flow_select_long_click, NULL);
  window_single_click_subscribe(BUTTON_ID_UP, flow_up_click);
  window_single_click_subscribe(BUTTON_ID_DOWN, flow_down_click);
  window_single_click_subscribe(BUTTON_ID_BACK, flow_back_click);
}

// ---------------------------------------------------------------------------
// 機能の一覧 (SCREEN_HOME、MenuLayer)
// ---------------------------------------------------------------------------
// 空なら、操作の案内に戻す
static void set_home_status(const char *text) {
  if (!s_home_status_layer) return;
  text_layer_set_text(s_home_status_layer, text[0] ? text : "SEL:\xe9\x96\x8b\xe3\x81\x8f BACK:\xe6\x88\xbb\xe3\x82\x8b");
  // UTF-8: "SEL:開く BACK:戻る"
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

static bool slot_kind_running(SlotKind kind) {
  for (int i = 0; i < SLOT_COUNT; i++) {
    if (s_slots[i].kind == kind && s_slots[i].running) return true;
  }
  return false;
}

// 一覧の項目を、出す順に items へ書き、数を返す（items は NULL でもよい）。動いているタイマー（早く終わる順）と SW を
// 先頭に、止めたタイマーは「タイマー」の上に出す。「タイマー」は新しくセットする行で、3 つあるときは出さない
#define HOME_ROW_MAX (ARRAY_LENGTH(s_home_rows) + APP_MAX + TIMER_MAX)
static uint16_t home_items(uint8_t *out) {
  uint8_t items[HOME_ROW_MAX];
  uint16_t count = 0;
  for (int i = 0; i < SLOT_COUNT; i++) {
    if (s_slots[i].kind != SLOT_TIMER || !s_slots[i].running) continue;
    uint16_t at = count++;
    for (; at > 0 && s_slots[items[at - 1] - HOME_ITEM_SLOT].target_ts > s_slots[i].target_ts; at--) {
      items[at] = items[at - 1];
    }
    items[at] = HOME_ITEM_SLOT + i;
  }
  bool stopwatch = slot_kind_running(SLOT_STOPWATCH);
  if (stopwatch) items[count++] = HOME_ITEM_STOPWATCH;
  items[count++] = HOME_ITEM_WEATHER;
  for (int i = 0; i < SLOT_COUNT; i++) {
    if (s_slots[i].kind == SLOT_TIMER && !s_slots[i].running) items[count++] = HOME_ITEM_SLOT + i;
  }
  if (timer_count() < TIMER_MAX) items[count++] = HOME_ITEM_TIMER;
  if (!stopwatch) items[count++] = HOME_ITEM_STOPWATCH;
  for (int i = 0; i < s_app_count; i++) items[count++] = HOME_ITEM_APP + i;
  items[count++] = HOME_ITEM_SETTINGS;
  if (out) memcpy(out, items, count);
  return count;
}

static uint16_t home_row_count(void) {
  return home_items(NULL);
}

// index 番目の行に出す項目。範囲の外は HOME_ITEM_NONE
static uint8_t home_item(uint16_t index) {
  uint8_t items[HOME_ROW_MAX];
  return index < home_items(items) ? items[index] : HOME_ITEM_NONE;
}

// 項目が別のアプリならそれ。そうでなければ NULL
static const HomeApp *home_app(uint8_t item) {
  return item >= HOME_ITEM_APP && item < HOME_ITEM_APP + s_app_count ? &s_apps[item - HOME_ITEM_APP] : NULL;
}

// 項目がセットしたタイマーなら、そのスロット番号。そうでなければ -1
static int home_slot(uint8_t item) {
  int idx = item - HOME_ITEM_SLOT;
  return idx >= 0 && idx < SLOT_COUNT ? idx : -1;
}

// その項目の行を選ぶ。なければ先頭の行。終わったか消したタイマーなら「タイマー」の行
static void home_select_item(uint8_t item) {
  int slot = home_slot(item);
  if (slot >= 0 && s_slots[slot].kind != SLOT_TIMER) item = HOME_ITEM_TIMER;
  uint16_t row = 0;
  for (uint16_t i = 0; i < home_row_count(); i++) {
    if (home_item(i) == item) row = i;
  }
  menu_layer_set_selected_index(s_home_menu_layer, MenuIndex(0, row), MenuRowAlignCenter, false);
}

// 流れのいちばん下から、機能の一覧を開く
static void home_open(void) {
  set_home_status("");
  s_home_selected = home_item(0);
  show_screen(SCREEN_HOME);
}

static uint16_t menu_get_num_rows(MenuLayer *menu, uint16_t section, void *ctx) {
  return home_row_count();
}

static void menu_draw_row(GContext *ctx, const Layer *cell_layer,
                          MenuIndex *index, void *data) {
  uint8_t item = home_item(index->row);
  const HomeApp *app = home_app(item);
  if (app) {
    menu_cell_basic_draw(ctx, cell_layer, app->name,
                         "\xe3\x82\xa2\xe3\x83\x97\xe3\x83\xaa\xe3\x82\x92\xe9\x96\x8b\xe3\x81\x8f", NULL);
    // UTF-8: "アプリを開く"
    return;
  }
  int slot = home_slot(item);
  if (slot >= 0) {
    menu_cell_basic_draw(ctx, cell_layer, s_home_rows[HOME_ITEM_TIMER].title, slot_subtitle(slot), NULL);
    return;
  }
  if (item >= ARRAY_LENGTH(s_home_rows)) return;
  const MenuRow *row = &s_home_rows[item];
  GBitmap *icon = row->icon ? *row->icon : NULL;
  menu_cell_basic_draw(ctx, cell_layer, row->title, row->subtitle(), icon);
}

// ---------------------------------------------------------------------------
// 行サブタイトル
// ---------------------------------------------------------------------------
static const char *no_subtitle(void) { return NULL; }

static const char *settings_row_subtitle(void) {
  static char buf[40];
  snprintf(buf, sizeof(buf), "\xe9\x9f\xb3\xe9\x87\x8f %d \xe9\x80\x9f\xe3\x81\x95 %d.%02d",
           (int)s_volume, s_speed / 100, s_speed % 100);  // UTF-8: "音量 %d 速さ %d.%02d"
  return buf;
}

// セットしたタイマー/SW の、名前と時間
static const char *slot_subtitle(int idx) {
  static char buf[48];
  Slot *s = &s_slots[idx];
  char tbuf[12];
  format_hms(tbuf, sizeof(tbuf), slot_display_seconds(s));
  const char *paused = "(\xe5\x81\x9c\xe6\xad\xa2)";  // UTF-8: "(停止)"
  char state[32];
  if (s->kind == SLOT_STOPWATCH && s->last_lap > 0) {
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

// セットしたタイマーには自分の行があるので、この行はいつも新しいタイマー
static const char *new_timer_row_subtitle(void) {
  return timer_count() == 0 ? "\xe6\x9c\xaa\xe8\xa8\xad\xe5\xae\x9a"  // UTF-8: "未設定"
                            : "\xe6\x96\xb0\xe3\x81\x97\xe3\x81\x8f\xe3\x82\xbb\xe3\x83\x83\xe3\x83\x88";  // UTF-8: "新しくセット"
}

static const char *stopwatch_row_subtitle(void) {
  for (int i = 0; i < SLOT_COUNT; i++) {
    if (s_slots[i].kind == SLOT_STOPWATCH) return slot_subtitle(i);
  }
  return "\xe6\x9c\xaa\xe8\xa8\xad\xe5\xae\x9a";  // UTF-8: "未設定"
}

// ---------------------------------------------------------------------------
// Slot actions (タイマー/SW 操作。SCREEN_SLOT のクリックハンドラから直接
// 呼ばれる。all local — no LLM round-trip)
// ---------------------------------------------------------------------------
static void slot_toggle(int idx) {
  Slot *s = &s_slots[idx];
  if (s->kind == SLOT_TIMER) {
    if (s->running) {
      int32_t rem = (int32_t)(s->target_ts - time(NULL));
      s->remaining = rem < 1 ? 1 : rem;
      s->running = 0;
      s->wakeup_id = -1;
      wakeups_plan();
    } else {
      // 残りが 30 秒未満でも、表示は本当の残り時間のままにする（ADR-035）
      s->target_ts = time(NULL) + s->remaining;
      s->running = 1;
      wakeups_plan();
      if (s->wakeup_id < 0) {
        s->running = 0;
        set_home_status("\xe4\xba\x88\xe7\xb4\x84\xe5\xa4\xb1\xe6\x95\x97");  // UTF-8: "予約失敗"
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
  clear_slot(idx);
  wakeups_plan();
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
// SCREEN_LAPS (SW の Lap 履歴一覧。スクロールできる文の画面を使う)
// ---------------------------------------------------------------------------
static void refresh_laps_screen(void) {
  if (s_open_slot < 0 || s_slots[s_open_slot].kind != SLOT_STOPWATCH) return;
  Slot *s = &s_slots[s_open_slot];
  char body[sizeof(s_answer_display)];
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
  int idx = handle_timer_set(seconds, NULL);
  if (idx >= 0) {
    s_open_slot = idx;
    s_home_selected = HOME_ITEM_SLOT + idx;  // 一覧に戻ったら、このタイマーを選ぶ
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

// 鳴る前に見ていた側（機能の一覧か、会話の流れ）に戻る。答えを待っていたら、その続きに戻る
static void alarm_dismiss_click(ClickRecognizerRef r, void *ctx) {
  stop_alarm_vibration();
  if (s_ask == AskHeard) {
    s_ask = AskNone;
    heard_start();
  } else if (s_ask != AskNone) {
    show_screen(s_ask == AskWaiting ? SCREEN_LOADING : SCREEN_ASK_FAIL);
  } else if (s_alarm_from_home) {
    show_screen(SCREEN_HOME);
  } else {
    to_flow("");
  }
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
  uint8_t item = home_item(menu_layer_get_selected_index(s_home_menu_layer).row);
  const HomeApp *selected = home_app(item);
  char id[APP_ID_LEN + 1] = "";
  if (selected) strcpy(id, selected->id);
  apps_parse(list);
  if (selected) {
    item = HOME_ITEM_NONE;
    for (int i = 0; i < s_app_count; i++) {
      if (strcmp(s_apps[i].id, id) == 0) item = HOME_ITEM_APP + i;
    }
  }
  refresh_home_menu();
  home_select_item(item);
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

// 新しいタイマーの設定画面（分秒ピッカー）を開く。セットしたタイマーには、一覧に自分の行がある
static void menu_item_timer(void) {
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
  s->stamp     = slot_new_stamp();
  s->wakeup_id = -1;
  persist_slot(idx);
  refresh_home_menu();
  s_open_slot = idx;
  show_screen(SCREEN_SLOT);
}

// 音声を使わず「今日の天気を教えて」を送信する。既存の get_weather ツール（JS 側）が
// 応答するため、ここでは通常の音声質問と同じ send_query() の経路をそのまま再利用する。
// 応答も、ほかの質問と同じように流れに出る。
static void menu_item_weather(void) {
  snprintf(s_query_buf, QUERY_BUF_SIZE, "%s",
    "\xe4\xbb\x8a\xe6\x97\xa5\xe3\x81\xae\xe5\xa4\xa9\xe6\xb0\x97\xe3\x82\x92"
    "\xe6\x95\x99\xe3\x81\x88\xe3\x81\xa6");
  // UTF-8: "今日の天気を教えて"
  s_ask_prev = 0;  // いつも新しい話
  send_query();
}

// 別の操作を始めたら、開くのを待つのをやめる。あとから届く文で、その操作の表示を消さない
static void app_wait_drop(void) {
  if (!s_app_timer) return;
  s_app_dropped++;
  app_wait_end("");
}

static void menu_select_callback(MenuLayer *menu, MenuIndex *index, void *ctx) {
  uint8_t item = home_item(index->row);
  s_home_selected = item;
  const HomeApp *app = home_app(item);
  if (app) {
    menu_item_app(app);
    return;
  }
  app_wait_drop();
  int slot = home_slot(item);
  if (slot >= 0) {
    s_open_slot = slot;
    show_screen(SCREEN_SLOT);
  } else if (item < ARRAY_LENGTH(s_home_rows)) {
    s_home_rows[item].callback();
  }
}

// ---------------------------------------------------------------------------
// TickTimerService (flow / home / slot-view foreground only; redraw recomputes from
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
      handle_timer_fired(i);
    }
  }
  if (s_current_screen == SCREEN_HOME && s_home_menu_layer) {
    layer_mark_dirty(menu_layer_get_layer(s_home_menu_layer));
  } else if (s_current_screen == SCREEN_SLOT) {
    refresh_slot_screen();
  } else if (screen_is_flow(s_current_screen)) {
    bool card = false;
    for (int i = 0; i < SLOT_COUNT; i++) {
      if (s_slots[i].kind != SLOT_EMPTY && s_slots[i].running && flow_shows_slot(&s_slots[i])) card = true;
    }
    if (card) layer_mark_dirty(s_flow_layer);
    if (units_changed & MINUTE_UNIT) layer_mark_dirty(s_head_layer);  // 右上の時刻
    refresh_flow_strip();
  }
}

// 流れの画面は、タイマー/SW が動いているときだけ毎秒にする。ほかは時刻のために毎分でよい。
// それ以外の画面でも、タイマーが動いていれば毎秒にして、正しい時刻に鳴らす（tick_handler の先頭）
static void update_tick(void) {
  if (s_current_screen == SCREEN_HOME || s_current_screen == SCREEN_SLOT) {
    tick_timer_service_subscribe(SECOND_UNIT, tick_handler);
  } else if (screen_is_flow(s_current_screen)) {
    bool running = slot_kind_running(SLOT_TIMER) || slot_kind_running(SLOT_STOPWATCH);
    tick_timer_service_subscribe(running ? SECOND_UNIT : MINUTE_UNIT, tick_handler);
  } else if (slot_kind_running(SLOT_TIMER)) {
    tick_timer_service_subscribe(SECOND_UNIT, tick_handler);
  } else {
    tick_timer_service_unsubscribe();
  }
}

// ---------------------------------------------------------------------------
// Layer visibility
// ---------------------------------------------------------------------------
static void hide_all_screens(void) {
  layer_set_hidden(s_flow_layer, true);
  layer_set_hidden(s_head_layer, true);
  layer_set_hidden(s_strip_layer, true);
  layer_set_hidden(text_layer_get_layer(s_home_title_layer), true);
  layer_remove_from_parent(menu_layer_get_layer(s_home_menu_layer));
  layer_set_hidden(text_layer_get_layer(s_home_status_layer), true);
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
// Click handlers (スクロールできる文の画面)
// ---------------------------------------------------------------------------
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
  } else if (s_current_screen == SCREEN_FLOW) {
    to_flow("");
  } else if (screen_is_asking(s_current_screen)) {
    refresh_flow();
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
      // ウォッチに 1 件もなくても、スマホには残っていることがある（アプリを入れ直したあとなど）
      text_layer_set_text(s_slot_sub_layer, s_hist_len > 0
        ? "\xe4\xbb\xb6\xe3\x81\xae\xe4\xbc\x9a\xe8\xa9\xb1\xe3\x82\x92\xe6\xb6\x88\xe3\x81\x97\xe3\x81\xbe\xe3\x81\x99\xe3\x81\x8b\xef\xbc\x9f"   // UTF-8: "件の会話を消しますか？"
        : "\xe3\x82\xb9\xe3\x83\x9e\xe3\x83\x9b\xe3\x81\xae\xe5\x88\x86\xe3\x82\x82\xe6\xb6\x88\xe3\x81\x97\xe3\x81\xbe\xe3\x81\x99\xe3\x81\x8b");  // UTF-8: "スマホの分も消しますか"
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

// ---------------------------------------------------------------------------
// SCREEN_LOADING / SCREEN_ASK_FAIL (答えを待つ・もらえなかった。ADR-059)
// ---------------------------------------------------------------------------
// 待つのをやめる。スマホにも知らせ、この質問を会話に残させない。届かなくても、次の質問で捨てられる
static void loading_back_click(ClickRecognizerRef r, void *ctx) {
  send_command("ask_cancel");
  to_flow("");
}

static void loading_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_BACK, loading_back_click);
}

// 待っていた質問を、答えと一緒に履歴に入れる。見る位置も、この話に移る。
// タイマーが鳴っていたら画面は替えず、false を返す（止めたら、この話に戻る）
static bool ask_done(const char *answer, int32_t turn) {
  push_history(s_query_buf, answer, turn, s_ask_prev);
  if (s_current_screen == SCREEN_ALARM) {
    s_ask = AskNone;
    s_alarm_from_home = false;
    return false;
  }
  vibes_short_pulse();
  to_flow("");
  return true;
}

// 質問は残すので、SELECT で送り直せる。ただし、もう何かをセットしていたら、送り直すと 2 つ目ができてしまう。
// そのときは失敗にせず、カードを残す（ADR-066）
static void ask_fail(const char *reason) {
  if (s_ask == AskWaiting && s_ask_cards[0].kind != SLOT_EMPTY) {
    ask_done("\xe3\x82\xbb\xe3\x83\x83\xe3\x83\x88\xe3\x81\xaf\xe3\x81\xa7\xe3\x81\x8d\xe3\x81\xbe\xe3\x81\x97\xe3\x81\x9f\xe3\x81\x8c\xe3\x80\x81\xe7\xad\x94\xe3\x81\x88\xe3\x81\xaf\xe5\xb1\x8a\xe3\x81\x8d\xe3\x81\xbe\xe3\x81\x9b\xe3\x82\x93\xe3\x81\xa7\xe3\x81\x97\xe3\x81\x9f\xe3\x80\x82", 0);  // UTF-8: "セットはできましたが、答えは届きませんでした。"
    return;
  }
  copy_utf8(s_ask_err, reason, sizeof(s_ask_err));
  s_ask = AskFailed;
  if (s_current_screen != SCREEN_ALARM) show_screen(SCREEN_ASK_FAIL);
}

static void ask_timer_cancel(void) {
  if (s_ask_timer) app_timer_cancel(s_ask_timer);
  s_ask_timer = NULL;
}

// スマホから答えも失敗も届かない（Pebble アプリが止まった、答えの送信だけが失敗した、など）
static void ask_timeout(void *ctx) {
  s_ask_timer = NULL;
  if (s_ask != AskWaiting) return;  // もう答えが出たか、待つのをやめた
  send_command("ask_cancel");
  ask_fail("\xe3\x82\xb9\xe3\x83\x9e\xe3\x83\x9b\xe3\x81\x8b\xe3\x82\x89\xe8\xbf\x94\xe4\xba\x8b\xe3\x81\x8c\xe3\x81\x82\xe3\x82\x8a\xe3\x81\xbe\xe3\x81\x9b\xe3\x82\x93");  // UTF-8: "スマホから返事がありません"
}

static void ask_fail_select_click(ClickRecognizerRef r, void *ctx) {
  send_query();
}

static void ask_fail_back_click(ClickRecognizerRef r, void *ctx) {
  to_flow("");
}

static void ask_fail_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_SELECT, ask_fail_select_click);
  window_single_click_subscribe(BUTTON_ID_BACK, ask_fail_back_click);
}

// ---------------------------------------------------------------------------
// SCREEN_HEARD (聞き取った文を見せ、待ち時間が過ぎたら自動で送る。ADR-047)
// ---------------------------------------------------------------------------
static void heard_bar_draw(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  graphics_context_set_fill_color(ctx, GColorWhite);
  graphics_fill_rect(ctx, b, 0, GCornerNone);
  b.size.w = (int16_t)((int32_t)b.size.w * s_heard_left / ANIMATION_NORMALIZED_MAX);
  graphics_context_set_fill_color(ctx, COLOR_LIVE);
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
    to_flow("\xe3\x83\x9e\xe3\x82\xa4\xe3\x82\xaf\xe9\x9d\x9e\xe5\xaf\xbe\xe5\xbf\x9c");
    // UTF-8: "マイク非対応"
    return;
  }
  if (dictation_session_start(s_dictation_session) != DictationSessionStatusSuccess) {
    to_flow("\xe9\x9f\xb3\xe5\xa3\xb0\xe5\x85\xa5\xe5\x8a\x9b\xe3\x82\x92\xe9\x96\x8b\xe5\xa7\x8b\xe3\x81\xa7\xe3\x81\x8d\xe3\x81\x9a");
    // UTF-8: "音声入力を開始できず"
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

static void listen_to_flow(const char *note) {
  listen_reset();
  to_flow(note);
}

static void stt_fail(const char *reason) {
  listen_reset();
  copy_utf8(s_stt_err, reason, sizeof(s_stt_err));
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
  listen_to_flow("\xe8\x81\x9e\xe3\x81\x8d\xe5\x8f\x96\xe3\x82\x8a\xe3\x81\x8c\xe4\xb8\xad\xe6\x96\xad");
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
  refresh_flow();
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
      listen_to_flow("\xe9\x80\x9a\xe7\x9f\xa5\xe3\x81\xaa\xe3\x81\xa9\xe3\x81\xa7\xe4\xb8\xad\xe6\x96\xad");
      // UTF-8: "通知などで中断"
      return;
    }
    // ほかの理由（古いファームウェア、スマホと未接続など）なら、標準の音声入力に任せる
  }
  if (s_current_screen == SCREEN_LISTEN) to_flow("");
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
    listen_to_flow("\xe3\x83\x9e\xe3\x82\xa4\xe3\x82\xaf\xe3\x81\xae\xe8\xa8\xb1\xe5\x8f\xaf\xe3\x82\x92\xe7\xa2\xba\xe8\xaa\x8d");
    // UTF-8: "マイクの許可を確認"
  } else if (phone) {
    listen_to_flow("\xe3\x82\xb9\xe3\x83\x9e\xe3\x83\x9b\xe5\x81\xb4\xe3\x81\xa7\xe4\xb8\xad\xe6\x96\xad");
    // UTF-8: "スマホ側で中断"
  } else if (reason == MicStreamStopReasonFocusLost) {
    listen_to_flow("\xe9\x80\x9a\xe7\x9f\xa5\xe3\x81\xaa\xe3\x81\xa9\xe3\x81\xa7\xe4\xb8\xad\xe6\x96\xad");
    // UTF-8: "通知などで中断"
  } else {
    listen_to_flow("\xe8\x81\x9e\xe3\x81\x8d\xe5\x8f\x96\xe3\x82\x8a\xe3\x81\x8c\xe4\xb8\xad\xe6\x96\xad");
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
    listen_to_flow("\xe5\xa3\xb0\xe3\x82\x92\xe8\x81\x9e\xe3\x81\x8d\xe5\x8f\x96\xe3\x82\x8c\xe3\x81\x9a");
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
  to_flow("");  // show_screen() が聞き取りを取り消す。自分でやめたので、何も知らせない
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
  to_flow("");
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
// BACK は、会話の流れに戻る（アプリは流れから閉じる）。
static void home_back_click(ClickRecognizerRef r, void *ctx) {
  app_wait_drop();
  to_flow("");
}

// 先頭の行で UP を押すと、上にある会話の流れへ戻る
static void home_up_click(ClickRecognizerRef r, void *ctx) {
  if (menu_layer_get_selected_index(s_home_menu_layer).row == 0) {
    home_back_click(r, ctx);
  } else {
    menu_step(s_home_menu_layer, home_row_count(), -1);
  }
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

  update_tick();
  if (screen_is_flow(screen)) {
    refresh_flow();
    layer_set_hidden(s_flow_layer, false);
    layer_set_hidden(s_head_layer, false);
    layer_set_hidden(s_strip_layer, false);
  }

  switch (screen) {
    case SCREEN_FLOW:
      window_set_click_config_provider(s_window, flow_click_config);
      break;

    case SCREEN_HOME:
      layer_set_hidden(text_layer_get_layer(s_home_title_layer), false);
      layer_add_child(window_get_root_layer(s_window), menu_layer_get_layer(s_home_menu_layer));
      layer_set_hidden(text_layer_get_layer(s_home_status_layer), false);
      menu_layer_reload_data(s_home_menu_layer);
      home_select_item(s_home_selected);  // 流れから来たときは先頭（home_open()）
      window_set_click_config_provider_with_context(
        s_window, home_click_config_provider, s_home_menu_layer);
      break;

    case SCREEN_HEARD:
      layer_set_hidden(s_heard_bar_layer, false);
      window_set_click_config_provider(s_window, heard_click_config);
      break;

    case SCREEN_LISTEN:
    case SCREEN_TRANSCRIBE:
      window_set_click_config_provider(s_window, listen_click_config);
      break;

    case SCREEN_STT_FAIL:
      window_set_click_config_provider(s_window, stt_fail_click_config);
      break;

    case SCREEN_LOADING:
      window_set_click_config_provider(s_window, loading_click_config);
      break;

    case SCREEN_ASK_FAIL:
      window_set_click_config_provider(s_window, ask_fail_click_config);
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
  if (result == APP_MSG_OK) {
    dict_write_cstring(out, KEY_QUERY, s_query_buf);
    dict_write_int32(out, KEY_TURN, s_ask_prev);
    result = app_message_outbox_send();
  }
  if (result != APP_MSG_OK) {
    APP_LOG(APP_LOG_LEVEL_WARNING, "send query: %d", (int)result);
    ask_fail("\xe9\x80\x81\xe3\x82\x8c\xe3\x81\xbe\xe3\x81\x9b\xe3\x82\x93\xe3\x81\xa7\xe3\x81\x97\xe3\x81\x9f");  // UTF-8: "送れませんでした"
    return;
  }
  s_ask = AskWaiting;
  ask_timer_cancel();
  s_ask_timer = app_timer_register(ASK_TIMEOUT_MS, ask_timeout, NULL);
  memset(s_ask_cards, 0, sizeof(s_ask_cards));
  show_screen(SCREEN_LOADING);
}

// ---------------------------------------------------------------------------
// AppMessage receive
// ---------------------------------------------------------------------------
// 同時に使えるタイマーは 3 つまで（ADR-063）。声で頼まれたときも同じなので、ここで確かめる。
// 成功時は作成したスロット番号、失敗時は SET_FULL か SET_FAILED（どちらも負）を返す
#define SET_FULL   -1  // もう増やせない
#define SET_FAILED -2  // Wakeup を予約できない
static int handle_timer_set(int32_t seconds, const char *label) {
  if (timer_count() >= TIMER_MAX) {
    set_home_status("\xe3\x82\xbf\xe3\x82\xa4\xe3\x83\x9e\xe3\x83\xbc\xe3\x81\xaf""3\xe3\x81\xa4\xe3\x81\xbe\xe3\x81\xa7");  // UTF-8: "タイマーは3つまで"
    return SET_FULL;
  }
  int idx = find_free_slot();  // タイマーが 3 つないので、必ずある
  Slot *s = &s_slots[idx];
  memset(s, 0, sizeof(Slot));
  s->kind      = SLOT_TIMER;
  s->stamp     = slot_new_stamp();
  s->duration  = seconds < TIMER_MIN_SECONDS ? TIMER_MIN_SECONDS : seconds;
  s->wakeup_id = -1;
  if (label) {
    copy_utf8(s->label, label, SLOT_LABEL_SIZE);
  }
  s->target_ts = time(NULL) + s->duration;
  s->running   = 1;
  wakeups_plan();
  if (s->wakeup_id >= 0) {
    refresh_home_menu();
    update_tick();
    return idx;
  }
  clear_slot(idx);
  wakeups_plan();
  set_home_status("\xe4\xba\x88\xe7\xb4\x84\xe5\xa4\xb1\xe6\x95\x97");  // "予約失敗"
  return SET_FAILED;
}

// 同時に使える SW は 1 つまで（ADR-022）。声で頼まれたときも同じなので、ここで確かめる。
// 戻り値は handle_timer_set() と同じ
static int handle_stopwatch_start(const char *label) {
  for (int i = 0; i < SLOT_COUNT; i++) {
    if (s_slots[i].kind == SLOT_STOPWATCH) {
      // リセットして 0 秒で止まっているものは、使っていないのと同じ。作り直して計り始める
      if (!s_slots[i].running && s_slots[i].elapsed == 0) {
        clear_slot(i);
        break;
      }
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
  s->stamp     = slot_new_stamp();
  s->running   = 1;
  s->start_ts  = time(NULL);
  s->wakeup_id = -1;
  if (label) {
    copy_utf8(s->label, label, SLOT_LABEL_SIZE);
  }
  persist_slot(idx);
  refresh_home_menu();
  update_tick();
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

static void tool_result_queue(const char *text) {
  if (s_tool_result_count == TOOL_RESULT_QUEUE) return;
  strcpy(s_tool_results[s_tool_result_count++], text);
  if (!s_tool_result_timer) tool_results_flush(NULL);
}

// 済ませた依頼の番号と、そのときの返事。受け取った合図がスマホに届かないと同じ依頼がもう一度来るので、
// 2 つ目を作らずに同じ返事をする（ADR-066）
typedef struct {
  int32_t id;  // 0 なら空き
  char    text[sizeof(s_tool_results[0])];
} ToolDone;
#define TOOL_DONE_MAX 8
static ToolDone s_tool_done[TOOL_DONE_MAX];
static int      s_tool_done_next;

static bool tool_repeated(int32_t id) {
  for (int i = 0; i < TOOL_DONE_MAX; i++) {
    if (id != 0 && s_tool_done[i].id == id) {
      tool_result_queue(s_tool_done[i].text);
      return true;
    }
  }
  return false;
}

static void tool_result_send(int32_t id, int slot) {
  ToolDone *done = &s_tool_done[s_tool_done_next];
  s_tool_done_next = (s_tool_done_next + 1) % TOOL_DONE_MAX;
  done->id = id;
  if (slot >= 0) {
    snprintf(done->text, sizeof(done->text), "%d:ok:%d", (int)id, (int)s_slots[slot].duration);
  } else {
    snprintf(done->text, sizeof(done->text), "%d:%s", (int)id, slot == SET_FULL ? "full" : "fail");
  }
  tool_result_queue(done->text);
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
    refresh_flow_strip();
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
  s_speak_result = true;
  speak_send(text);
}

// text は見ているやり取りの答えか文字列定数を指す。ほかの話へ移ると読み上げを止めるので、やり直すまで内容は変わらない
static void speak_send(const char *text) {
  DictionaryIterator *it;
  if (app_message_outbox_begin(&it) != APP_MSG_OK) {
    if (s_speak_retry_left-- > 0) {
      s_speak_retry_text = text;
      s_speak_retry_timer = app_timer_register(SPEAK_RETRY_MS, speak_retry, NULL);
      return;
    }
    strncpy(s_speak_note, "err:busy", sizeof(s_speak_note) - 1);
    refresh_flow_strip();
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
  refresh_flow_strip();
}

// 話している途中の帯（ADR-059）
static void refresh_ask_strip(void) {
  const char *cancel = "\xe3\x82\x84\xe3\x82\x81\xe3\x82\x8b";  // UTF-8: "やめる"
  switch (s_current_screen) {
    case SCREEN_LISTEN:
      if (s_listen == ListenOn) {
        strip_set_live("\xe8\x81\x9e\xe3\x81\x8d\xe5\x8f\x96\xe3\x82\x8a\xe4\xb8\xad", "SEL", "\xe7\xb5\x82\xe3\x82\x8f\xe3\x82\x8b");  // UTF-8: "聞き取り中" / "終わる"
      } else {
        strip_set("\xe6\xba\x96\xe5\x82\x99\xe4\xb8\xad", "BACK", cancel);  // UTF-8: "準備中"
      }
      break;
    case SCREEN_TRANSCRIBE:
      strip_set("\xe5\xa4\x89\xe6\x8f\x9b\xe4\xb8\xad", "BACK", cancel);  // UTF-8: "変換中"
      break;
    case SCREEN_HEARD:
      strip_set("BACK \xe7\x9b\xb4\xe3\x81\x99", "SEL", "\xe9\x80\x81\xe3\x82\x8b");  // UTF-8: "直す" / "送る"
      break;
    case SCREEN_LOADING:
      strip_set("\xe8\xbf\x94\xe4\xba\x8b\xe5\xbe\x85\xe3\x81\xa1", "BACK", cancel);  // UTF-8: "返事待ち"
      break;
    case SCREEN_STT_FAIL:
    case SCREEN_ASK_FAIL:
      strip_set("\xe5\xa4\xb1\xe6\x95\x97", "SEL", "\xe9\x80\x81\xe3\x82\x8a\xe7\x9b\xb4\xe3\x81\x99");  // UTF-8: "失敗" / "送り直す"
      break;
    default:
      break;
  }
}

// 流れの下の帯。読み上げの状態、失敗などの文、動いているタイマー、操作の案内の順に優先する
static void refresh_flow_strip(void) {
  if (screen_is_asking(s_current_screen)) refresh_ask_strip();
  if (s_current_screen != SCREEN_FLOW) return;
  const PcmPlayerStats *st = pcm_player_stats();
  char text[sizeof(s_strip.state)];
  if (st->state != PcmPlayerIdle) {
    const char *state = "\xe8\xaa\xad\xe3\x81\xbf\xe4\xb8\x8a\xe3\x81\x92\xe4\xb8\xad";  // UTF-8: "読み上げ中"
    if (st->state == PcmPlayerBuffering) {
      if (strncmp(s_speak_note, "synth:", 6) == 0) {
        snprintf(text, sizeof(text), "\xe5\x90\x88\xe6\x88\x90\xe4\xb8\xad %.20s", s_speak_note + 6);  // UTF-8: "合成中 %s"
        state = text;
      } else {
        state = strcmp(s_speak_note, "prep") == 0 ? "\xe6\xba\x96\xe5\x82\x99\xe4\xb8\xad" : "\xe5\x90\x88\xe6\x88\x90\xe4\xb8\xad";  // UTF-8: "準備中" / "合成中"
      }
    } else if (st->muted) {
      state = "\xe6\x9c\xac\xe4\xbd\x93\xe3\x81\x8c\xe6\xb6\x88\xe9\x9f\xb3";  // UTF-8: "本体が消音"
    }
    strip_set_live(state, "SEL", "\xe6\xad\xa2\xe3\x82\x81\xe3\x82\x8b");  // UTF-8: "止める"
    return;
  }

  bool old = s_hist_view < s_hist_len;
  // 番号のない、前の版のやり取りは続けられない
  const char *act = old && hist_id(s_hist_view)->turn != 0 ? "\xe7\xb6\x9a\xe3\x81\x91\xe3\x82\x8b" : "\xe8\xa9\xb1\xe3\x81\x99";  // UTF-8: "続ける" / "話す"
  const char *note = NULL;
  if (s_flow_note[0]) {
    note = s_flow_note;
  } else if (s_speak_result && st->failed_open) {
    note = "\xe3\x82\xb9\xe3\x83\x94\xe3\x83\xbc\xe3\x82\xab\xe3\x83\xbc\xe3\x82\x92\xe9\x96\x8b\xe3\x81\x91\xe3\x81\x9a";  // UTF-8: "スピーカーを開けず"
  } else if (s_speak_result && strcmp(s_speak_note, "timeout") == 0) {
    note = "\xe8\xaa\xad\xe3\x81\xbf\xe4\xb8\x8a\xe3\x81\x92\xe3\x81\xae\xe5\xbf\x9c\xe7\xad\x94\xe3\x81\xaa\xe3\x81\x97";  // UTF-8: "読み上げの応答なし"
  } else if (s_speak_result && s_speak_asked && strcmp(s_speak_note, "off") == 0) {
    note = "\xe8\xaa\xad\xe3\x81\xbf\xe4\xb8\x8a\xe3\x81\x92\xe3\x82\xaa\xe3\x83\x95(\xe8\xa8\xad\xe5\xae\x9a)";  // UTF-8: "読み上げオフ(設定)"
  } else if (s_speak_result && strncmp(s_speak_note, "err:", 4) == 0) {
    snprintf(text, sizeof(text), "\xe8\xaa\xad\xe3\x82\x81\xe3\x81\x9a:%s", s_speak_note + 4);  // UTF-8: "読めず:%s"
    note = text;
  }
  if (note) {
    strip_set_note(note, "SEL", act);
    return;
  }

  const Slot *slot = flow_strip_slot();
  if (slot) {
    // 時間を先に書く。名前が長いときは、後ろが省略される
    char time_text[12];
    format_hms(time_text, sizeof(time_text), slot_display_seconds(slot));
    const char *name = slot->kind == SLOT_TIMER ? "\xe3\x82\xbf\xe3\x82\xa4\xe3\x83\x9e\xe3\x83\xbc" : "\xe8\xa8\x88\xe6\xb8\xac\xe4\xb8\xad";  // UTF-8: "タイマー" / "計測中"
    snprintf(text, sizeof(text), "%s %s", time_text, slot->label[0] ? slot->label : name);
    strip_set(text, "SEL", act);
    s_strip.dot = true;
  } else if (old) {
    strip_set(s_flow_scroll < flow_scroll_max() ? "\xe4\xb8\x8b: \xe7\xb6\x9a\xe3\x81\x8d" : "\xe9\x95\xb7\xe6\x8a\xbc\xe3\x81\x97: \xe8\xaa\xad\xe3\x82\x80", "SEL", act);  // UTF-8: "下: 続き" / "長押し: 読む"
  } else {
    strip_set("", "SEL", act);
  }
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
  refresh_flow_strip();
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
    refresh_flow_strip();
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

  bool repeated = tool_tuple && tool_repeated(tool_tuple->value->int32);

  if (timer_tuple && !repeated) {
    int slot = handle_timer_set(timer_tuple->value->int32, label);
    if (slot >= 0 && s_ask == AskWaiting) card_add(&s_slots[slot]);
    if (tool_tuple) tool_result_send(tool_tuple->value->int32, slot);
  }

  if (sw_tuple && !repeated) {
    int slot = handle_stopwatch_start(label);
    if (slot >= 0 && s_ask == AskWaiting) card_add(&s_slots[slot]);
    if (tool_tuple) tool_result_send(tool_tuple->value->int32, slot);
  }

  if (resp_tuple && s_ask == AskWaiting) {  // 待つのをやめたあとに届いた答えは捨てる
    Tuple *turn_tuple = dict_find(iter, KEY_TURN);
    if (ask_done(resp_tuple->value->cstring, turn_tuple ? turn_tuple->value->int32 : 0)) {
      s_speak_asked = false;
      speak_start(hist(s_hist_view)->a);
    }
  }

  if (status_tuple) {
    const char *status = status_tuple->value->cstring;
    if (strncmp(status, "error:", 6) == 0) {
      if (s_ask == AskWaiting) {
        ask_fail(status + 6);
      } else if (s_current_screen == SCREEN_FLOW) {  // 設定の保存の失敗など
        to_flow(status + 6);
      }
    } else if (strcmp(status, "reset_ok") == 0) {
      handle_cleared();
    } else if (strcmp(status, "key_saved") == 0 && s_current_screen == SCREEN_FLOW) {
      to_flow("API\xe3\x82\xad\xe3\x83\xbc\xe4\xbf\x9d\xe5\xad\x98\xe5\xae\x8c\xe4\xba\x86!");  // UTF-8: "APIキー保存完了!"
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

  APP_LOG(APP_LOG_LEVEL_WARNING, "outbox failed: %d", (int)reason);
  if (dict_find(iter, KEY_QUERY) && s_ask == AskWaiting) {
    ask_fail("\xe3\x81\xa4\xe3\x81\xaa\xe3\x81\x8c\xe3\x82\x89\xe3\x81\x9a\xe3\x80\x81\xe9\x80\x81\xe3\x82\x8c\xe3\x81\xbe\xe3\x81\x9b\xe3\x82\x93\xe3\x81\xa7\xe3\x81\x97\xe3\x81\x9f");  // UTF-8: "つながらず、送れませんでした"
  }
}

// ---------------------------------------------------------------------------
// Dictation callback
// ---------------------------------------------------------------------------
// 標準の音声入力が文字を返さずに終わったとき、流れの帯に出す文。BACK でやめたのは本人の操作なので、何も出さない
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
  // 音声入力の画面の裏でタイマーが鳴っていたら、先に止めてもらう。画面を替えると、振動を止めるボタンがなくなる
  bool alarm = s_current_screen == SCREEN_ALARM;
  if (status == DictationSessionStatusSuccess) {
    copy_utf8(s_query_buf, transcription, QUERY_BUF_SIZE);
    if (alarm) {
      s_ask = AskHeard;  // 止めたら、聞き取った文の確認へ進む
    } else {
      heard_start();
    }
  } else if (alarm) {
    return;
  } else {
    to_flow(dictation_end_text(status));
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

  // ── Flow (会話の流れ) ─────────────────────────────────────────────────────
  int strip_top = bounds.size.h - STRIP_H;
  s_flow_layer = layer_create(GRect(0, 0, bounds.size.w, strip_top));
  layer_set_update_proc(s_flow_layer, flow_draw);
  layer_add_child(root, s_flow_layer);
  s_head_layer = layer_create(GRect(0, 0, bounds.size.w, HEAD_H));
  layer_set_update_proc(s_head_layer, head_draw);
  layer_add_child(root, s_head_layer);
  s_strip_layer = layer_create(GRect(0, strip_top, bounds.size.w, STRIP_H));
  layer_set_update_proc(s_strip_layer, strip_draw);
  layer_add_child(root, s_strip_layer);

  // ── Home (機能の一覧) ─────────────────────────────────────────────────────
  s_home_title_layer = make_title_bar(root, bounds, "\xe6\xa9\x9f\xe8\x83\xbd");  // UTF-8: "機能"

  s_home_menu_layer = menu_layer_create(GRect(0, content_top, bounds.size.w, content_h));
  menu_layer_set_callbacks(s_home_menu_layer, NULL, (MenuLayerCallbacks) {
    .get_num_sections  = menu_get_num_sections,
    .get_num_rows      = menu_get_num_rows,
    .draw_row          = menu_draw_row,
    .select_click      = menu_select_callback,
  });

  // MenuLayer 自身の Click Config Provider を一度だけ取得し、以後は
  // home_click_config_provider でラップして使う（BACK ハンドラを補強するため）。
  menu_layer_set_click_config_onto_window(s_home_menu_layer, s_window);
  s_home_menu_ccp = window_get_click_config_provider(s_window);

  s_home_status_layer = make_bottom_hint(root, bounds, "");

  // ── スクロールできる文の画面 ─────────────────────────────────────────────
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
    GRect(0, strip_top - HEARD_BAR_HEIGHT, bounds.size.w, HEARD_BAR_HEIGHT));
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
    GRect(0, content_top + (content_h - alarm_msg_h) / 2, bounds.size.w, alarm_msg_h + 30));
  // 名前を 3 つ並べても入るように、下へ 1 行ぶん広げる
  text_layer_set_font(s_alarm_msg_layer, fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD));
  text_layer_set_text_alignment(s_alarm_msg_layer, GTextAlignmentCenter);
  layer_add_child(root, text_layer_get_layer(s_alarm_msg_layer));

  s_alarm_hint_layer = make_bottom_hint(root, bounds,
    "\xe3\x81\xa9\xe3\x82\x8c\xe3\x81\x8b\xe3\x81\xae\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3"
    "\xe3\x81\xa7\xe5\x81\x9c\xe6\xad\xa2");
  // UTF-8: "どれかのボタンで停止"

  // ── Show initial screen ───────────────────────────────────────────────────
  to_flow("");
}

static void window_unload(Window *window) {
  gbitmap_destroy(s_icon_weather);
  s_icon_weather = NULL;

  layer_destroy(s_flow_layer);
  layer_destroy(s_head_layer);
  layer_destroy(s_strip_layer);

  text_layer_destroy(s_home_title_layer);
  menu_layer_destroy(s_home_menu_layer);
  s_home_menu_layer = NULL;
  text_layer_destroy(s_home_status_layer);
  s_home_status_layer = NULL;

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
// そちらは会話の流れを開くだけにする（ADR-052）
static bool launched_by_down_hold(void) {
  return launch_reason() == APP_LAUNCH_QUICK_LAUNCH &&
         launch_button() == BUTTON_ID_DOWN &&
         launch_get_quick_launch_action() == APP_QUICK_LAUNCH_ACTION_HOLD;
}

static void launch_listen(void *ctx) {
  // 起動の直後にタイマーが満了して ALARM が出ていたら、そちらを優先する
  if (s_current_screen == SCREEN_FLOW) talk_from_view();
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
    fire_due_timers();
  }
  sanitize_slots();
  refresh_home_menu();
  wakeup_service_subscribe(wakeup_handler);

  // 聞き取りの開始と結果はイベントで動くので、イベントループに入ってから始める
  if (launched_by_down_hold()) app_timer_register(1, launch_listen, NULL);
}

static void deinit(void) {
  listen_cancel();
  ask_timer_cancel();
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
