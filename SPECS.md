# WristAgent 仕様書 (SPECS)

> このファイルは現行仕様のスナップショット。仕様変更時に上書き更新する。
> 決定の経緯は `docs/adr/ADR.md` を参照。

最終更新: 2027-01-01

---

## 1. アプリ概要

| 項目           | 値                          |
|----------------|-----------------------------|
| アプリ名       | WristAgent                  |
| UUID           | 7388c494-40c6-41fc-931a-f01c7b6d47e8 |
| バージョン     | 1.0.0                       |
| SDK バージョン | 3                           |
| ターゲット機種 | Pebble Emery                |
| 言語           | C (watch) / ES5 JS (phone)  |

## 2. アーキテクチャ概要

```
[Pebble Watch]                    [Smartphone]
  wrist_agent.c                     index.js (PebbleKit JS)
  ┌──────────────┐                 ┌──────────────────────┐
  │ Dictation    │──KEY_QUERY───▶ │ handleQuery()        │
  │ Session      │                 │   ├── localStorage   │
  │              │◀──KEY_RESPONSE─│   └── OpenAI API     │
  │ Ring Buffer  │◀──KEY_STATUS───│         ↕             │
  │ (5 entries)  │──KEY_COMMAND──▶│   "reset"            │
  └──────────────┘                 └──────────────────────┘
         ▲                                   ▲
         │ Pebble app store / sideload       │ GitHub Pages
         │                            config/index.html
         │                            (API Key 設定 UI)
```

## 3. スクリーン仕様

画面下部の帯（ボタンのヒントと HOME のステータス行）はどの画面も共通で、高さ 30px・`FONT_KEY_GOTHIC_24`。
文言は 1 行（幅 200px、全角だけなら 10 字まで）に収める（ADR-048）。

### 3.0 起動したときの最初の画面（ADR-052）

| 開き方 | 最初の画面 |
|--------|-----------|
| クイック起動の DOWN 長押し | 聞き取り（「話す」を押したのと同じ。3.1c または標準の Dictation） |
| ほかのボタンのクイック起動、アプリ一覧、スマホから | HOME（3.1） |
| タイマーの満了（Wakeup） | ALARM（3.6） |

- 見分け方: `launch_reason()` が `APP_LAUNCH_QUICK_LAUNCH`、`launch_button()` が `BUTTON_ID_DOWN`、
  `launch_get_quick_launch_action()` が `APP_QUICK_LAUNCH_ACTION_HOLD` のときだけ聞き取りから始める
  （SDK 4.17 以降）。DOWN の短押しや、2 つのボタンの同時押しに割り当てたときは HOME。
- 聞き取りを BACK でやめると HOME に出る。天気やタイマーなどのメニューへは、ここから入る。
- 始めるのは起動時の 1 回だけ。起動の直後に ALARM が出ていたら始めない。
- 自前の音声認識では、スマホ側の準備ができるまで「準備中...」で待ってからマイクを頼む（3.1c）。

### 3.1 HOME（MenuLayer ダッシュボード）

タイトルバー（"WristAgent"）と下部ステータス行（エラー・通知表示用）の間に
MenuLayer を配置した**単一セクション・固定 6 行**構成（`s_home_rows[]`）。
設定（9 章）で別のアプリを選んだときだけ、「ストップウォッチ」の下にその数（最大 5）の行が増える（3.1d）。
「話す」「天気」「タイマー」「ストップウォッチ」「会話履歴」「設定」はすべて同列の
固定行として並び、タイマー/SW もインスタンスの有無にかかわらず**常に1行の
まま存在する**（ADR-021。旧 S1/S2/S3 の 3 セクション構成、および S2 の
インスタンス数だけ行が増減する設計から変更）。タイマー・SW とも同時に保持
できるのは 1 件までに制限している（ADR-022）。

| 行 | タイトル | アイコン | サブタイトル |
|----|---------|---------|-------------|
| 1 | 話す | なし | "Selectで音声入力"（固定） |
| 2 | 天気 | 太陽アイコン（`resources/images/icon_weather.png`） | なし |
| 3 | タイマー | なし | 未設定なら "未設定"。設定済みなら残り時間 `MM:SS`（1h以上は`H:MM:SS`）+ ラベル（あれば） |
| 4 | ストップウォッチ | なし | タイマーと同様（経過時間、Lap があれば "Lap MM:SS" も付記） |
| 5 | 会話履歴 | なし | なし |
| 6 | 設定 | なし | "音量 50"（読み上げの音量、ADR-038） |

- HOME 表示のたびに「話す」（行0）を初期選択行に設定し、Select 即押しで
  音声入力へ（起動感を維持）。
- **UP/DOWN は循環スクロール**: 末尾の行で DOWN を押すと先頭へ、先頭の行で
  UP を押すと末尾へ戻る（`home_up_click`/`home_down_click` が MenuLayer の
  既定の「端で止まる」挙動を上書き）。
- タイマー/SW 行のサブタイトルはカウンタを持たず、TickTimerService
  （SECOND_UNIT、HOME 表示中のみ購読）で `layer_mark_dirty` → 描画時に
  タイムスタンプ差分から都度再計算。
- 「天気」Select — 音声を使わず「今日の天気を教えて」を `KEY_QUERY` として送信し、
  通常の音声質問と全く同じ経路（LOADING → `get_weather` ツール、7.1 参照）を通るが、
  応答は ANSWER（会話履歴）ではなく天気専用の WEATHER 画面（3.3b）に表示する
  （ADR-023）。新しい AppMessage キーは追加しない。
- 「タイマー」Select — タイマーが未設定ならタイマー設定画面（3.5、分秒ピッカー）
  へ自動遷移し、作成後はそのタイマーの専用ビュー SLOT（3.4）をそのまま開く。
  設定済みならその SLOT（3.4）を開く。
- 「ストップウォッチ」Select — SW が未設定ならボタン操作のみで即座に開始
  （ラベルなし）し、開始後はその SW の専用ビュー SLOT（3.4）をそのまま開く。
  設定済みならその SLOT（3.4）を開く。
- 「会話履歴」Select で ANSWER 画面へ（履歴 0 件時はステータス行に「履歴なし」）。
- 「設定」Select で SETTINGS 画面（3.7）へ。

ボタン操作:
- **UP / DOWN** — メニュー行移動（循環）
- **SELECT** — 選択行の実行（話す = 音声入力開始）
- **BACK** — アプリ終了（`home_click_config_provider` で明示的にサブスクライブ。ADR-016 参照）

### 3.1b HEARD（聞き取りの確認）

音声認識が成功すると、標準の確認画面（SDK の Dictation UI）は出さず、この画面に聞き取った文を
2 秒（`HEARD_WAIT_MS`）見せてから自動で送る（ADR-047）。下部ヒントのすぐ上のバーが、残り時間に
合わせて右端から縮む。表示は ANSWER のレイヤーを使い回し、バーだけ専用の Layer を持つ。

- 何もしない — 2 秒後に `KEY_QUERY` を送り LOADING へ
- **SELECT** — 待たずにすぐ送る
- **BACK** — 送らずに、もう一度音声入力を始める（始められなければ HOME へ戻り「音声入力を開始できず」）
- 待っている間に別の画面（タイマー満了の ALARM など）へ移ったら、送らない
- 「天気」の定型文は音声を使わないので、この画面を通らず直接送る

### 3.1c LISTEN / TRANSCRIBE / STT_FAIL（自前の音声認識、ADR-051）

設定（9 章）で「音声認識にOpenAIを使う」をオンにしたときだけ、標準の Dictation の代わりに通る。文字にできたら
HEARD（3.1b）へ進み、そこから先は標準と同じ。3 画面とも ANSWER のレイヤーを使い回す。

| 画面 | 表示 | SELECT | BACK |
|------|------|--------|------|
| LISTEN | 「準備中...」→「話してください」と操作 | 話し終える（マイクが始まってから） | やめて HOME へ |
| TRANSCRIBE | 「文字にしています...」 | − | やめて HOME へ |
| STT_FAIL | 「文字にできず」と理由 | 同じ音声をもう一度送る | 標準の音声入力で言い直す |

- LISTEN の間は、画面の下にシステムの「Listening」の表示が出る（消せない）。下部の帯は隠れるので使わず、操作は本文に書く。
- 話し終わりは PKJS が決める（13 章）。声がなければ「声を聞き取れず」で HOME へ戻り、OpenAI には送らない。
- **スマホ側の準備待ち**（ADR-052）: 起動の直後は、スマホ側がこのアプリの PKJS を立ち上げるまで、マイクを頼んでもすぐ
  断られる。そこで、この起動で `KEY_STT` を受け取るまでは「準備中...」のまま待ち、届いたらマイクを頼む。最初に
  待ち始めてから 8 秒たっても届かなければ、そのまま頼み、その起動ではもう待たない。待つ間は SELECT は効かず、BACK で HOME へ戻る（PKJS には何も送らない）。
- スマホ側に断られたとき、または始まって 1.5 秒以内にスマホ側に止められたときは、1 秒おいて 1 回だけやり直す。
- 聞き取りが止まったら HOME へ戻り、ステータス行に理由を出す。

  | ステータス行 | 止まり方 |
  |------|------|
  | 「マイクの許可を確認」 | 始める前にスマホ側に断られた |
  | 「スマホ側で中断」 | 始まったあとにスマホ側に止められた |
  | 「通知などで中断」 | 通知などで画面を離れた。準備を待つ間に通知が前に出ていたときも含む |
  | 「聞き取りが中断」 | そのほか |
  | 「声を聞き取れず」 | 声がなかった |

- マイクを始められない（スマホと未接続など）ときは、標準の Dictation を開く。
- PKJS から何も届かないときの保険として、聞き取りは 25 秒、文字にする間は 30 秒でやめる。

### 3.1d 別のアプリを開く行（ADR-053）

HOME の「ストップウォッチ」の下に、設定ページで選んだアプリが 1 行ずつ、最大 5 行出る。タイトルはそのアプリの名前
（30 バイトまで。幅に収まらない分は省略）、サブタイトルは「アプリを開く」。選んでいなければ行はない。一覧は persist 303 に
覚え、起動直後から出す。

どのアプリを出すかは設定ページのチェックで選ぶ（9 章）。候補は、設定を開くたびに PKJS が Watch State プラグインの
`watch/app` ソースから読む。文字盤とこのアプリ自身は除く。

SELECT を押すと PKJS に頼み（`open_app:<UUID の先頭 8 桁>`）、Pebble アプリの Watch State プラグインの `launch_app` で開く。
開くとこのアプリは閉じる。開くまでは HOME のまま、ステータス行に次を出す。

| 出る文 | いつ |
|--------|------|
| 開いています... | 押した直後。待っている間の二度押しは無視する |
| 許可の通知を確認 | 3 秒たっても開かないとき。初回は Pebble アプリが `LaunchApps` の許可を聞く |
| 許可がありません | 断られたか、10 秒以内に許可されなかった |
| アプリが見つからず | その UUID のアプリが、スマホの Pebble アプリに入っていない |
| スマホと未接続 | 押したときに Pebble アプリとつながっていないか、送れなかった |
| もう一度押して | ほかのメッセージを送っている途中だった |
| Pebbleアプリが古い | `Pebble.invokeAction` がない |
| 設定を確認 | 選んだアプリの設定がスマホ側にない。設定を開いて選び直す |
| 開けませんでした | そのほかの失敗。または 15 秒たっても返事がない |

開くのを待つ間に HOME でアプリ以外の行を選んだら、待つのをやめ、上の文は出さない（許可が下りれば、アプリは開くことがある）。
設定の保存で行の数が変わっても、選んでいる項目は変えない。その項目がなくなったら「話す」に戻す。

### 3.2 LOADING

"考え中..." を表示。操作無効（ボタン設定なし）。

### 3.3 ANSWER（会話履歴）

Q&A ペアをスクロール表示。タイトルバーに "現在位置/総件数" を表示。
HOME の「会話履歴」項目からも遷移可能。

- **SELECT** — 表示中の回答を読み上げる。読み上げ中（準備中を含む）なら止める（ADR-038）
- **BACK** — HOME へ戻る
- **SELECT 長押し (700 ms)** — 会話リセット（JS 側コンテキスト含む）→ HOME へ
- **UP / DOWN 短押し** — スクロール ±30 px
- **UP 長押し (500 ms)** — 履歴を 1 件前へ
- **DOWN 長押し (500 ms)** — 履歴を 1 件後へ（前後どちらでも読み上げは止まる）

新しい回答が届いて ANSWER を開いたときは、読み上げがオンなら PKJS の awa-tts で読み上げる
（12 章、ADR-036・ADR-044）。会話履歴から開いたときは自動では読まず、SELECT で読む。画面を離れると止まる。
下部のヒントは読み上げの状態を出す: 止まっているとき「SEL:読む UP/DN長:前後」、
「準備中…」（モデルの用意待ち）、「合成中 2/5」（何文目を合成中か）、「読み上げ中」、「消音中(本体設定)」、「応答なし」（20 秒音が届かず打ち切った）、
「スピーカーを開けず」、「読み上げオフ(設定)」、「読めず:<理由>」（`download`・`load`・`synth`・`send`・`text`・`busy`）。

### 3.3b WEATHER（天気専用ビュー）

ANSWER と同じスクロール可能テキスト表示レイヤーを共有するが、タイトルは
固定「天気」、本文は直近の `get_weather` 応答のみ（Q&A形式ではない）、
履歴前後移動・会話リセットの長押しはバインドしない単発表示画面
（ADR-023）。応答は引き続き会話履歴にも保存される（保存範囲は変更なし）。
ANSWER と同じく、読み上げがオンなら読み上げる（12 章）。

- **SELECT** — 天気を読み上げる。読み上げ中なら止める（ADR-038）
- **BACK** — HOME へ戻る
- **UP / DOWN 短押し** — スクロール ±30 px

### 3.4 SLOT（「タイマー」「ストップウォッチ」専用ビュー）

ActionMenu ではなく、専用のフルスクリーンビューでボタンに直接アクションを
割り当てる（ADR-023。旧 ActionMenu 方式から変更）。タイトルバー（種別名）
+ 大きな時間表示（残り/経過、`FONT_KEY_BITHAM_42_BOLD`）+ ラベル/状態
サブテキスト + 下部ボタンヒントの構成。時間表示+サブテキストのブロックは
タイトルバーと下部ヒントの間のコンテンツ領域内で上下中央に配置する
（ADR-025）。すべてローカル処理で完結し、LLM 往復を挟まない。
下部ヒントは状態で変える: 動いているときはタイマー「SEL:停止 長:リセット」・ストップウォッチ
「SEL:停止 UP:Lap DN:一覧」、止まっているときは「SEL:再開 長:リセット」・「SEL:開始 長:リセット」（ADR-048）。

| ボタン | タイマー | ストップウォッチ |
|--------|---------|-----------------|
| SELECT 短押し | 一時停止 / 再開 トグル | 開始 / 停止 トグル |
| SELECT 長押し (700 ms) | リセット（即時。スロットを完全に削除して未設定に戻し、そのまま分秒ピッカー3.5へ） | リセット（即時。0秒・停止状態に戻し、同じ SLOT 画面にとどまる。ADR-034） |
| UP 短押し | （割当なし） | Lap（実行中のみ記録、停止中/タイマーは無視。履歴として複数件保持） |
| DOWN 短押し | （割当なし） | Lap 一覧（3.5b SCREEN_LAPS）を開く |
| BACK 短押し | HOME へ戻る（状態は保持） | 同左 |

- タイマーの一時停止 = Wakeup キャンセル + 残り秒保存。再開 = 残り秒で
  再スケジュール。**残り30秒未満で再開した場合、表示（`target_ts`）は
  常に本当の残り秒数を使う**（ADR-035）。Wakeup API は30秒未満を予約
  できないため OS への通知自体は30秒後にしか予約できないが、その制約を
  表示にまで持ち込むと「一時停止→再開すると設定時間に巻き戻る」ように
  見えるバグになっていた。アプリがフォアグラウンドにある間は
  `tick_handler` が毎秒、`target_ts` 到達を Wakeup 通知を待たずに検知して
  満了させる。バックグラウンドに回った場合のみ、Wakeup 予約（30秒後）が
  保険として機能する。
- **「リセット」の定義はタイマーと SW で異なる**（ADR-034。ADR-033 時点
  では両方とも「完全に削除」で統一していたが、SW については削除せず
  スロットを残す方式に戻した）。
  - **タイマー**: スロットを完全に削除して未設定に戻し、そのまま分秒
    ピッカー（3.5）→確認画面（3.5b）を開き、次の時間をすぐ設定できる
    （ピッカーは常にデフォルト値5分0秒から開始）。タイマーには「動いて
    いるか存在しないか」以外の自然な待機状態がないため、削除して
    設定し直す方式にしている。
  - **SW**: スロットは削除せず、実物のストップウォッチと同じ「0秒で
    止まっている」状態（`running=0, elapsed=0`, Lap履歴もクリア）に
    戻して同じ SLOT 画面にとどまる。HOME には遷移しない。
  - どちらも操作した瞬間に確定しており、その後 BACK で HOME に戻っても
    元の状態が復活することはない。
  - （経緯）ADR-027〜032 では「リセット＝停止状態・元の長さ/0秒に戻す
    だけでスロットは残す」という設計を試したのち、ADR-033 で「リセット＝
    完全に削除」に統一したが、SW については「HOME に遷移せず、その場で
    0秒・停止に戻ってほしい」という指摘を受け、SW だけ ADR-034 で
    元の「スロットを残したままその場でリセット」方式に戻した。
- **HOME からストップウォッチを新規作成する際、オートスタートしない**
  （ADR-034）。従来は `menu_item_stopwatch()` が未設定時に即座に計測を
  開始していたが、`running=0, elapsed=0` の停止状態で作成し、SLOT画面で
  ユーザーが明示的に SELECT を押すまで計測を始めないようにした。音声
  経由（LLM の `start_stopwatch` 関数呼び出し、`handle_stopwatch_start()`）
  は従来どおり即座に計測を開始する（「今から計測して」という発話の意図に
  対応するため）。
- タイマー/SW を新規作成した直後は、作成したスロットの SLOT 画面をそのまま
  `show_screen()` で開く（画面切り替えが同期的なため、旧 ActionMenu の
  `did_close` 経由の遅延オープンは不要になった）。
- タイマー・SW とも同時に保持できるのは 1 件までのため（ADR-022）、複数
  インスタンスの切り替え導線はない。

### 3.5 タイマー設定画面（分秒ピッカー）

MenuLayer ベースの専用ビュー（ADR-023。旧 ActionMenu プリセット選択から
変更）。HOME「タイマー」行が未設定のときに遷移する。

- 分（0–180、循環）・秒（0/10/20/.../50、10秒刻みで循環。ADR-027 で
  1秒刻みから変更）を左右に大きく表示し、選択中のフィールドは反転表示
  （黒地白文字）でハイライトする。分・コロン・秒の3要素はまとめて画面
  中央（上下左右）に配置し、ハイライトの反転表示は数字の幅にぴったり
  収まる（画面端まで伸びない）（ADR-025。フィールド幅70px、ADR-026 で
  50pxから拡大 — 50pxでは `FONT_KEY_BITHAM_42_BOLD` の2桁数字が収まらず
  省略記号表示になる回帰があったため）。
- **UP / DOWN 短押し** — 選択中フィールドの値を増減（分は±1循環、秒は
  ±10秒循環）
- **分が0のとき、秒は30秒未満を選べない**（ADR-029）。Wakeup API が30秒
  未満の予約を受け付けず `handle_timer_set()` が黙って30秒に切り上げて
  しまうため、「10秒を選んだのに30秒になる」という見た目と結果の食い違い
  を防ぐ目的でピッカー側の選択肢自体を30秒以上に制限する（分が0のときの
  秒の選択肢は 30/40/50 のみ）。分を1以上にすれば秒は0から選べる。
- **SELECT 短押し** — 分を編集中なら秒編集へ、秒を編集中なら確認画面
  （3.5b SCREEN_TIMER_CONFIRM）へ進む。
- **BACK 短押し** — 秒を編集中なら分編集へ一段階戻る（ADR-030。以前は
  秒編集中も BACK で即座に HOME へキャンセルしていたが、分に戻ってやり
  直せないとの指摘を受け変更した）。分を編集中なら何も作成せず HOME へ
  戻る（キャンセル）。下部ヒントは編集中フィールドに応じて
  「UP/DN:増減 SEL:秒へ」/「UP/DN:増減 SEL:確認へ」を切り替える。

### 3.5b SCREEN_TIMER_CONFIRM（タイマー確定確認画面）

分秒ピッカーで長押しによる確定は直感的でないとの指摘を受け、明示的な
確認ビューに変更した（ADR-027）。表示は SLOT（3.4）と同じレイヤーを
再利用し、タイトル「確認」+ 選択した `MM:SS` + 「この時間で開始しますか？」
+ 下部ヒントを表示する。

- **SELECT 短押し** — 決定。`分*60+秒` を `handle_timer_set()` にローカル
  実行で渡す（ラベルなし。音声経由の `set_timer` ツールと同じ内部関数を
  再利用。30秒未満は既存クランプで30秒に切り上げ）。この画面に来る時点で
  既存タイマーは必ず削除済み（SLOT の SELECT長押し＝リセットが分秒
  ピッカーへ進む前にスロットを削除するため。ADR-033）なので常に新規作成
  として扱う。成功時は作成したスロットの SLOT 画面（3.4）を開く。
  タイマーが1件残ってしまっている異常系では `handle_timer_set()` 内部の
  ガードにより作成できず、ステータス行に「タイマーは1つまで」を
  表示して HOME へ戻る（音声経由でも同じ制限がかかる）。
- **BACK 短押し** — 分秒ピッカー（3.5）の分編集からやり直す（入力値は
  保持したまま）。

### 3.5c SCREEN_LAPS（ストップウォッチの Lap 一覧）

SLOT（3.4）のストップウォッチ画面で DOWN を押すと開く。ANSWER/WEATHER と
同じ共有スクロール表示レイヤーを流用し、タイトル「Lap」+ 記録順（Lap 1
が最初）の一覧本文 + 「戻る」ヒントを表示する。Lap が0件のときは
「ラップなし」と表示する。

- **SELECT / BACK** — 呼び出し元の SLOT 画面へ戻る（HOME へは戻らない）
- **UP / DOWN 短押し** — スクロール ±30 px

### 3.6 SCREEN_ALARM（タイマー満了）

タイマーが満了すると、直前まで何を表示していたかに関わらず強制的に
この画面へ遷移する（ADR-024）。該当スロットは遷移前に削除済み。

- タイトルバー「タイマー終了」、本文にラベル（あれば）をコンテンツ領域内で
  上下中央に表示（ADR-025）。
- バイブ（double pulse）を `ALARM_VIBE_INTERVAL_MS`（1秒。ADR-025 で 2秒
  から短縮）間隔で繰り返す。
- **SELECT / BACK / UP / DOWN いずれか短押し** — バイブを止めて HOME へ戻る

### 3.7 SETTINGS（設定）

読み上げの音量を変える（ADR-038）。SLOT（3.4）のレイヤーを使い回し、タイトル「設定」、
大きな数字で音量（10〜100、初期値 50）、その下に「読み上げの音量」を表示する。
音量は PersistentStorage（キー 300）に保存し、起動時に読む。実際の音量は本体のスピーカー
音量の設定との積。

- **UP / DOWN**（押し続けで連続） — 音量を ±10
- **SELECT** — 試しの声（「この音量で読み上げます。」）を鳴らす。鳴っていれば止める
- **BACK** — HOME へ戻る

## 4. AppMessage プロトコル

### 4.1 キー定義

```json
{
  "KEY_QUERY":           0,
  "KEY_RESPONSE":        1,
  "KEY_STATUS":          2,
  "KEY_COMMAND":         3,
  "KEY_TIMER_SET":       4,
  "KEY_TIMER_LABEL":     5,
  "KEY_STOPWATCH_START": 6,
  "KEY_SPEAK":           7,
  "KEY_PCM_CHUNK_MAX":   8,
  "KEY_PCM_CREDIT":      9,
  "KEY_PCM_TOTAL":       10,
  "KEY_PCM_CHUNK":       11,
  "KEY_PCM_END":         12,
  "KEY_SPEAK_TEXT":      13,
  "KEY_SPEAK_STATE":     14,
  "KEY_PCM_RX":          15,
  "KEY_SPEAK_SPEED":     16,
  "KEY_STT":             17,
  "KEY_LISTEN":          18,
  "KEY_HEARD":           19,
  "KEY_APPS":            20,
  "KEY_APP_STATUS":      21
}
```

### 4.2 メッセージフロー

```
Watch → Phone: { KEY_QUERY: "<音声認識テキスト>" }
Phone → Watch: { KEY_RESPONSE: "<AI応答テキスト (≤500文字)>" }

Phone → Watch: { KEY_STT: 1|0, KEY_APPS: "<UUID の先頭 8 桁><名前>\n..." }
                                             起動時と設定の保存時。1 = 自前の音声認識（persist 302・303 に保存）。
                                             KEY_APPS はホームに出すアプリ（最大 5 行、199 バイトまで。なければ空文字）
Phone → Watch: { KEY_LISTEN: "end" | "nospeech" | "err:<理由>" }
Phone → Watch: { KEY_HEARD: "<聞き取った文 (≤480バイト)>" }
Watch → Phone: { KEY_COMMAND: "listen_end" | "listen_cancel" | "listen_retry" }

Watch → Phone: { KEY_COMMAND: "open_app:<UUID の先頭 8 桁>" }
Phone → Watch: { KEY_APP_STATUS: "<画面に出す文>" }  開けなかったときだけ（3.1d）

Watch → Phone: { KEY_COMMAND: "reset" }
Phone → Watch: { KEY_STATUS: "reset_ok" }

Phone → Watch: { KEY_STATUS: "error:<詳細>" }
Phone → Watch: { KEY_STATUS: "key_saved" }

Phone → Watch: { KEY_TIMER_SET: <秒数:int>, KEY_TIMER_LABEL: "<ラベル|空文字>" }
Phone → Watch: { KEY_STOPWATCH_START: 1, KEY_TIMER_LABEL: "<ラベル|空文字>" }
```

読み上げ（12 章）:

```
Watch → Phone: { KEY_SPEAK: <SpeakerPcmFormat>, KEY_PCM_CHUNK_MAX: <bytes>, KEY_PCM_CREDIT: <bytes>,
                 KEY_SPEAK_TEXT: "<読む文。表示中の回答、≤512 bytes>" }
Phone → Watch: { KEY_SPEAK_STATE: "prep" | "synth:<i>/<n>" }  （モデルの用意待ち・i 文目を合成中。"off"・"err:<理由>" は End の直前に送る）
Phone → Watch: { KEY_PCM_TOTAL: <bytes>, KEY_PCM_CHUNK: <byte array> }  （最初のチャンク。Total は 1 文目の長さで、統計にだけ使う）
Phone → Watch: { KEY_PCM_CHUNK: <byte array> } × n   （クレジットの範囲で 1 件ずつ。前のチャンクの ack か受領で次へ、ADR-042）
Watch → Phone: { KEY_PCM_RX: <bytes>, KEY_PCM_CREDIT?: <bytes> }  （チャンクを受け取るたびの受領＝累計バイト数。クレジットは空いた分）
Phone → Watch: { KEY_PCM_END: 1 }                   （全文を送り終えたとき。音声を作れなかったときはこれだけ）
Watch → Phone: { KEY_COMMAND: "speak_stop" }        （画面を離れたとき）
```

タイマー/SW メッセージは LLM の function call 実行時にウォッチ応答（KEY_RESPONSE）
より先に送信される。ウォッチはこれを受けてスロット作成・Wakeup 予約を行い、
直後の KEY_RESPONSE 受信時は ANSWER でなく HOME に戻る（応答は履歴に保存）。

### 4.3 バッファサイズ

| 種別             | サイズ |
|------------------|--------|
| AppMessage inbox | min(max, 8192) bytes（PCM を載せるため、ADR-036） |
| AppMessage outbox| min(max, 1024) bytes（読む文を送るため、ADR-038） |
| C クエリバッファ | 512 bytes |
| C レスポンスバッファ | 512 bytes |
| JS 応答トリム上限 | 500 文字 |

## 5. 会話履歴

### 5.1 ウォッチ側（C）

- リングバッファ、容量 `HIST_CAP = 5` 件
- Q: 最大 128 bytes、A: 最大 512 bytes
- 上限超過時は最古エントリを押し出し
- ANSWER 画面で `s_hist_view` インデックスで閲覧
- `reset` コマンドで `s_hist_len = 0` にリセット
- **PersistentStorage に永続化**（ユーザーがリセットするまでアプリ再起動をまたいで保持。
  ADR-018 参照）。1 キー最大 256 bytes の制約があるため、エントリごとに
  Q 用 1 キー（≤128B）+ A 用 2 キー（各 256B）に分割して保存し、件数はメタキー
  （`PERSIST_KEY_HIST_META`）に保存する。`push_history()` のたびに全件書き直す。

### 5.2 スマートフォン側（JS）

- `conversationHistory` 配列（system メッセージを先頭に常駐）
- 非 system メッセージの最大保持数: `MAX_HISTORY = 10`
- 上限超過時は最古の非 system メッセージを削除
- PKJS のメモリにだけ置き、保存しない。回答は、出典のリンクを外し「よみ:」の行を残した形で入れる
- `reset` コマンドで system メッセージのみ残してリセット

## 6. タイマー・ストップウォッチ（スロット管理）

### 6.1 スロット

- 固定長スロット `s_slots[SLOT_COUNT]`、**SLOT_COUNT = 2**（タイマー用・SW用に
  1つずつ）。タイマー・SW とも同時に保持できるのは **1 件まで**（ADR-022）。
  この制限は `handle_timer_set()`/`handle_stopwatch_start()` 自身が入口で
  チェックするため、ボタン操作・音声（LLM の関数呼び出し）のどちらの経路でも
  一貫して適用される。既に1件ある状態で追加しようとした場合はステータス行に
  「タイマーは1つまで」/「計測は1つまで」を表示して拒否する
  （LLM へのフィードバックはなし。音声で「もう一つタイマーをセットして」と
  言われても、実際には作成されない）。
- 各スロット: `kind`（TIMER/STOPWATCH）、`running`、`duration`（タイマー元秒数）、
  `target_ts`（実行中タイマーの満了時刻）、`remaining`（停止中タイマーの残り秒）、
  `start_ts`（実行中 SW の起点）、`elapsed`（停止中 SW の累積秒）、`wakeup_id`、
  `last_lap`（直近Lap秒、HOME行のサブタイトル用）、
  `laps[MAX_LAPS=8]`・`lap_count`（SW の Lap 履歴。ADR-027 で追加。上限
  超過時は会話履歴と同じ「最古を捨てて詰める」方式）、
  `label`（最大 23 bytes、UTF-8 境界で安全に切り詰め）。
- PersistentStorage キー `100 + スロット番号` に構造体ごと保存。変更のたびに書き込み、
  削除時は `persist_delete`。起動時に全スロットをロード。

### 6.2 Wakeup（タイマー満了通知）

- `wakeup_schedule(満了時刻, cookie=スロット番号, notify_if_missed=true)`。
- 最短 30 秒（`TIMER_MIN_SECONDS`。それ未満の指定は 30 秒に切り上げ）。
- 予約失敗（排他ウィンドウ衝突等で負値）時は **5 秒ずらして最大 8 回リトライ**。
  全滅時はスロットを作らず「予約失敗」を表示。
- 満了時: 該当スロットは即座に削除し、専用の SCREEN_ALARM 画面へ遷移する
  （ADR-024）。バイブ（double pulse）は `ALARM_VIBE_INTERVAL_MS`（1秒。
  ADR-025 で 2秒から短縮）間隔で
  ユーザーがボタン（SELECT/BACK/UP/DOWNいずれか）を押して止めるまで繰り返す
  （旧: 一度だけ鳴らしてステータス行に表示するのみだった挙動を変更）。
  - アプリがフォアグラウンド: `wakeup_service_subscribe` ハンドラで処理。画面は
    ユーザーが何をしていても強制的に SCREEN_ALARM に切り替わる。
  - アプリ非起動: システムがアプリを Wakeup 起動し、`launch_reason() == APP_LAUNCH_WAKEUP`
    経路で同処理。
- 起動時サニタイズ: 実行中タイマーの `wakeup_query` が無効な場合、満了済みなら削除、
  未満了なら残り時間で再スケジュール（失敗時は削除）。
- 一時停止中のタイマーは Wakeup を持たない（再開時に再スケジュール）。
- **フォアグラウンド満了検知**（ADR-035）: `tick_handler`（毎秒）が
  `running` 中の全タイマーの `target_ts` 到達を直接チェックし、到達して
  いれば Wakeup の通知を待たず `handle_timer_fired()` を呼ぶ。残り30秒
  未満で再開したタイマーは Wakeup が30秒後にしか予約できないため、この
  経路がないとアプリを見ていても正確なタイミングで満了に気づけない。
  Wakeup（バックグラウンド用）と重複して発火することはない
  （`handle_timer_fired()` が最初の呼び出しでスロットを削除するため、
  後から来た方は `kind != SLOT_TIMER` で無視される）。
- ストップウォッチは自動終了せず、ユーザーが明示的に削除するまで保持。

## 7. OpenAI API 連携

| 項目           | 値                                              |
|----------------|-------------------------------------------------|
| エンドポイント | `https://api.openai.com/v1/responses`（Responses API、ADR-054） |
| モデル         | `gpt-6-luna`（ADR-049）                          |
| max_output_tokens | 800（回答と「よみ:」の行、検索の言葉、出典のリンク。12 章） |
| reasoning.effort | `none`                                        |
| store          | `false`（応答を OpenAI に保存させない）          |
| タイムアウト   | 30,000 ms（1 回の問い合わせごと）                |
| system 指示    | `instructions` で渡す。"You are a helpful assistant on a smartwatch. Answer concisely in plain text. Do not use emoji or Markdown." + web検索の使いどころ（7.3） + 今日の日付 + 「よみ:」の行の書き方（12 章） |
| リトライ       | NACK 時 500 ms 後に 1 回再送（sendWithRetry）   |
| ツール         | `get_weather` / `set_timer` / `start_stopwatch`（7.1〜7.2 参照）。実行は最大 2 ラウンド。ほかに OpenAI 側の `web_search`（7.3） |

### 7.1 get_weather ツール

OpenAI function calling で宣言。天気・気温・降水・風に関する質問で LLM が呼び出す。

| 項目       | 内容                                                          |
|------------|---------------------------------------------------------------|
| 引数       | `location`（省略時は現在地）, `date`（YYYY-MM-DD、省略時は当日）|
| 現在地     | `navigator.geolocation`（appinfo `capabilities: ["location"]`）|
| ジオコーディング | Open-Meteo Geocoding API（`language=ja`, `count=1`）     |
| 予報       | Open-Meteo Forecast API（daily: 天気コード・最高/最低気温・最大降水確率・最大風速、`timezone=auto`）|
| 期間       | 16 日先まで（Open-Meteo の予報範囲）                           |
| API キー   | 不要                                                          |
| タイムアウト | 各 HTTP 10 s                                                 |
| エラー     | 失敗内容を tool 結果として LLM に渡し文章化させる。ツールラウンド超過時のみ `error:tool_loop` |

### 7.2 set_timer / start_stopwatch ツール

音声からタイマー・ストップウォッチを操作するための function calling 定義。

| ツール | 引数 | JS 側の処理 |
|--------|------|-------------|
| `set_timer` | `duration_seconds`（必須, integer）, `label`（任意） | `{ KEY_TIMER_SET, KEY_TIMER_LABEL }` をウォッチへ送信 |
| `start_stopwatch` | `label`（任意） | `{ KEY_STOPWATCH_START: 1, KEY_TIMER_LABEL }` をウォッチへ送信 |

- tool 結果は**ウォッチの ack を待たず楽観的に即時返却**する
  （`{"status":"scheduled",...}` / `{"status":"started"}`）。Wakeup 予約失敗や
  スロット満杯はウォッチ側のステータス行表示で通知され、LLM には伝わらない。
- `duration_seconds` が不正（0 以下・非数値）の場合は `{"error":"invalid_duration"}` を返す。
- ウォッチ側の実処理（スロット作成・Wakeup 予約・HOME 復帰）は 4.2 / 6 章を参照。

tool 往復（`function_call` / `function_call_output`）は会話履歴に
永続化せず、履歴には user と最終 assistant 応答のみ保存する
（MAX_HISTORY トリムでペアが分断されると OpenAI API がエラーになるため）。

### 7.3 web検索（ADR-054）

OpenAI 側で動く `web_search` ツール。アプリは検索先のサイトと直接は通信しない。

| 項目 | 内容 |
|------|------|
| 使うとき | モデルが決める。system 指示で、最近のことや変わりやすいこと、調べてと頼まれたときだけに絞り、天気は `get_weather` に任せる |
| 回数の上限 | 1 つの質問で 3 回（`MAX_WEB_SEARCHES`）。ツールの往復をまたいで数え、残りを `max_tool_calls` で渡す。使い切ったら `web_search` を外す。0 にすると検索しない |
| 設定 | `search_context_size: low`、`user_location` は国（日本）だけ |
| 回答の長さ | system 指示で 3 文まで |
| 出典 | 本文の中のリンクは外し、最後に「出典: example.com, example.org」の行を足す（同じサイトは 1 回、最大 2 つ）。この行は読み上げない |
| 長い回答 | 出典の行まで入れて 511 バイト（ウォッチの上限）に収まるよう、本文の終わりを「…」で縮める |

- 途中の独り言（`phase: commentary`）は出さない。文のない応答は `error:empty_reply`、`status: failed` は理由をステータス行に出す。
- ツールの結果を返すときは、応答の output をそのまま送り返す。`web_search_call` だけは外す（`store: false` では断られるため）。

## 8. API キー管理

1. 設定 UI (`config/index.html`) でユーザーが入力
2. `doSave()` が `pebblejs://close#<URLencoded JSON>` にリダイレクト
3. `webviewclosed` イベントで JS が受け取り `localStorage.setItem('openai_api_key', key)` に保存
4. 書き込み検証: `getItem` で読み返して一致チェック
5. 成功時 `key_saved`、失敗時 `error:ls_write_fail` を送信
6. キーをソースに書く方法はない（公開リポジトリのため。ADR-046）

注意: PebbleKit JS の localStorage はアプリ UUID ごとに分離されるため、
`appinfo.json` の UUID を変更すると保存済みキーは参照できなくなる。
UUID 変更後は設定 UI からキーを再入力すること（ADR-012 参照）。

## 9. 設定 Web UI

- ホスト: `https://kukai.github.io/pebble-wrist-agent/config/`
- URL パラメータ:
  - `?v=N` — キャッシュバスト用バージョン番号（現在 v=12）
  - `&return_to=pebblejs://close` — 保存後のリダイレクト先
  - `&has_key=1|0` — キーが設定済みか。キー（一部も含む）は URL に載せない（ADR-046）。
    古いアプリが付ける `&current=<masked>` は、設定済みの印としてだけ扱い表示しない
  - `&speak=1|0` — 「回答を読み上げる」の現在値（12 章）
  - `&stt=1|0` — 「音声認識にOpenAIを使う」の現在値（13 章）。付いていない古いアプリには、この項目を出さない
  - `#words=...&apps=...` — よく使う名前の一覧と、ホームに出すアプリ（3.1d）。`#` の後ろなので、設定ページのサーバーには
    送られない。`apps=` のない古いアプリには、アプリの項目を出さない。`apps` は次の JSON:
    `{ "state": "ok"|"wait"|"denied"|"old"|"error", "on": [[uuid, 名前], ...], "all": [[uuid, 名前], ...] }`
    （`on` = 選んでいるもの、`all` = 入っているもの。`all` が読めなくても、`on` は外せるように出す）
- 設定を開くとき、PKJS はアプリの一覧を 3 秒まで待ってから `openURL` する。初回は `ReadApps` の許可を聞かれて間に合わないので、
  ページに「許可して、設定を開き直してください」と出す（`wait`）
- 戻り値（`#` 以降の JSON）: `{ "apiKey"?: "...", "speak": true|false, "stt"?: true|false, "words"?: "1行1語", "apps"?: [[uuid, 名前], ...] }`。キーが設定済みなら
  空欄のまま保存でき、そのときは `apiKey` を返さない。`{ "cancelled": true }` は変更なし。

## 10. ビルドターゲット

| 項目           | 値        |
|----------------|-----------|
| プラットフォーム | emery    |
| watchface      | false     |
| enableMultiJS  | true      |
| capabilities   | configurable, location |
| manifestVersion | 2（ADR-050） |
| ビルドツール   | WAF (wscript) |

### 権限（`appinfo.json` の `usesPermissions`、ADR-050）

ここに書いていない通信先・機能は、Pebble アプリに止められる。通信先を足すときは `domains` にも足す。

| 権限 | 必須 | 使いみち |
|------|------|----------|
| Internet | ○ | `api.openai.com`（回答・音声認識）、`geocoding-api.open-meteo.com`・`api.open-meteo.com`（天気）、`raw.githubusercontent.com`（読み上げのモデル）、`kukai.github.io`（設定ページ） |
| Location | − | 地名なしで天気を聞いたときの現在地 |
| WatchMicrophone | − | 自前の音声認識（13 章）。標準の Dictation には要らない |
| ReadApps | − | 設定ページに出すアプリの一覧（9 章）。最初に設定を開くときに聞かれる |
| LaunchApps | − | ホームから別のアプリを開く（3.1d）。最初に開くときに聞かれる |

## 11. リソース

| リソース ID | ファイル | 用途 |
|-------------|---------|------|
| `RESOURCE_ID_ICON_WEATHER` | `resources/images/icon_weather.png`（25x25、透過PNG） | HOME「天気」行のアイコン |

`appinfo.json` の `resources.media` に登録し、Pebble のビルドパイプラインが
`RESOURCE_ID_<name>` マクロを自動生成する。`gbitmap_create_with_resource()`
で読み込み、`window_unload` で `gbitmap_destroy()` する。

## 12. 回答の読み上げ（ADR-036・ADR-044・ADR-045）

- 音声合成は PKJS の中で awa-tts（https://github.com/sizumita/awa-tts 、コミット 16c41d5、WebAssembly）が行う。
  iPhone の Pebble Core（JIT なし）で、4.3 秒の声を 0.5 秒で合成（2026-12-29 実機）。Pebble アプリが裏にあっても声が出る。
- オン・オフは設定 Web UI の「回答を読み上げる」（9 章）。PKJS の localStorage `speak_enabled`
  に `'1'`/`'0'` で保存し、未設定はオン。
- awa-tts はアプリに入れない。最初の準備で、上流リポジトリの固定コミットから wasm 2 つと声・読みのモデル（計約 80 KB）を
  取り、大きさと SHA-256 を確かめて localStorage に保存する（キー `awa_file_*`、base64）。次からは保存分を読む。
  通信エラーは 3 回までやり直す。chibi-tts の版が残したモデル（`chibi_model_*`）は消す。
- PKJS の `ready` から 3 秒後に用意する（オンのときだけ）。用意できる前に読み上げの要求が来たら、「準備中」を出し、用意を待ってから話す。
- 声の高さはもとの声から 6 半音下げる。話す速さはウォッチの設定メニューで選ぶ（0.8・1・1.25・1.5・1.75 倍、既定 1.25）。
  設定メニューの音量の画面で SELECT 長押しにより「音量」と「話す速さ」を切り替える。速さは persist 301 に保存し、
  読み上げの依頼ごとにキー 16 `KEY_SPEAK_SPEED`（100 倍の整数）で送る。
- 読み: system プロンプトで、回答の最後に「よみ:」の行（ひらがな、句ごとに空白、下がり目の直後に `'`）を書かせる。
  この行は画面に出さず、回答ごとに 10 件まで覚えて、表示中の回答の読みを読む。読みは、残った数字・単位をかなにし、句の終わりの は・へ・を を わ・え・お に、
  ー・ん・っ の直後の `'` を 1 拍前にし、よく使う言葉は `accent_dict.js`（Open JTalk の辞書から生成）の印を優先し、
  印のない句の ます・です などの語尾に印を付けてから合成する（ADR-045）。回答の数字は 0〜9 で書かせ、読みでは小数点を「てん」、マイナスを「まいなす」、km/h を「きろ」と書かせる。
- 読みのない回答は、出典の行（7.3）を除いて文のまま、awa-tts の読みモデル（G2P）で読む。その前に数字と助数詞をかなにする。
- 回答（≤500 文字）から Markdown 記号・URL・行頭の箇条書き記号を除き、文末（。！？!?、改行）で
  区切る。文末の記号は残す（awa-tts は 。で下がり、？で上がる）。40 文字を超える文は読点・空白で切る。
- PKJS は読み上げの依頼を受けた 1 回の処理で全文を文ごとに合成し（ADR-043）、各文の前に「合成中 i/n」を送る。
- PCM の送信は、Total を最初のチャンクに入れて始める。チャンクは 1 つずつ送り、前のチャンクの ack で次へ進む。
  nack は同じチャンクをすぐ送り直す（最大 4 回、ADR-044）。ウォッチは受け取った累計バイト数をキー 15 `KEY_PCM_RX` で返す
  （クレジットがあれば同じメッセージに入れる、ADR-042）が、PKJS は記録するだけで送り方には使わない。
- ウォッチは読み上げを頼んでから 20 秒ごとに見張り、PCM が増えず End も来ていなければ打ち切って
  「応答なし」を出し、`speak_stop` を送る（ADR-039）。
- 回答は、ウォッチへ送る前に絵文字を除き、「℃」を「度」にする。読み上げでは、さらに
  「°C」→「度」、「%」→「パーセント」、数字の間の「〜」→「から」、「mm」→「ミリ」、
  「m/s」→「メートル」、「km/h」→「キロ」に置き換える。system プロンプトでも絵文字と Markdown を
  使わないよう頼む（ADR-040）。
- 実装: `src/pkjs/awa_tts.js`（取得・保存・合成・高さと速さ）、`src/pkjs/speech_text.js`（文の区切り・絵文字・PCM への変換）、
  `src/pkjs/accent_dict.js`（アクセント表、`tools/accent/gen_dict.py` で生成）、`src/pkjs/pcm_sender.js`
  （`stream`/`append`/`end` で文ごとに送る）。
- ウォッチ（`src/c/pcm_player.c`）は 32 KB のリングバッファに受け、1 秒ためてから
  `speaker_stream_*` で鳴らす。形式 16 kHz・16 bit・モノラル、音量 50（本体設定との積）（ADR-044）。
- 読み上げ中（合成を待つ間も）はバックライトを点けたままにし、終わったら自動に戻す。
- オフ・用意できない・合成に失敗したときは `KEY_PCM_END` だけを送り、鳴らさず文字だけ。
- 画面が変わるか、ANSWER で履歴を前後に移ると止まる。

## 13. 自前の音声認識（ADR-051）

既定はオフ（標準の Dictation）。オンのとき、ウォッチは Microphone API の `mic_stream_to_phone_start()` でマイクの音声
（16 kHz・16bit・モノラル）を PKJS へ流し、`src/pkjs/stt.js` が話し終わりを見つけて OpenAI の `gpt-transcribe` で文字にする。

- **話し終わり**: 100 ms ごとの音量で決める。直近 5 秒の下から 10% を周りの音とみなし、その 2.2 倍（下限 150）を
  超えたら声とする。声のあと 1.5 秒静かなら終わり、5 秒待っても声がなければやめる。上限は 15 秒。
- **送る内容**: `POST https://api.openai.com/v1/audio/transcriptions` に WAV を multipart で送る。`model=gpt-transcribe`、
  `languages[]=ja`、`keywords[]=` に名前の一覧（100 語まで。`<` `>` と改行は、1 つでもあると要求ごと断られるので除く）。
  API キーは回答用と同じもの。
- **失敗したとき**: 12 秒で時間切れ。時間切れ・通信エラー・429・5xx は自動で 1 回だけ送り直し、だめなら STT_FAIL を出す。
  音声は送り直しのために PKJS のメモリに 1 回分だけ残し、次の聞き取りや取り消しで捨てる。ファイルには保存しない。
- **設定**: localStorage の `stt_own`（`1` でオン）と `stt_words`（1 行 1 語）。
- **別のサービスに替えるとき**: 送り先に依存するのは `stt.js` の `transcribe()` だけ。通信先は 10 章の権限にも足す。
