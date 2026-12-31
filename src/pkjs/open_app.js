// ウォッチで別のアプリを開く（ADR-053）。Pebble アプリに入っている Watch State プラグインに頼む

// Watch State プラグインの UUID。公式アプリのソース（coredevices/mobileapp の BuiltInPlugins.kt）にある値
var WATCH_STATE = '00000000-0000-0000-0001-000000000007';
var NAME_MAX = 10;  // ウォッチの 1 行に収まる長さ。UTF-8 で 30 バイト以下

var UUID = /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/;

// 名前と UUID を整える。どちらかが欠けるか UUID の形でなければ、両方とも空（＝行を出さない）
function target(name, uuid) {
  var n = String(name || '').replace(/\s+/g, ' ').replace(/^ | $/g, '').substring(0, NAME_MAX)
    .replace(/[\ud800-\udbff]$/, '').replace(/ $/, '');
  var u = String(uuid || '').replace(/\s+/g, '').toLowerCase();
  return n && UUID.test(u) ? { name: n, uuid: u } : { name: '', uuid: '' };
}

// ウォッチの画面に出す文。1 行（全角 10 字）に収める
var ERRORS = {
  PERMISSION_DENIED: '許可がありません',
  INVALID_ARGS: 'アプリが見つからず'  // スマホの Pebble アプリの一覧に、その UUID がない
};

// 開けたときは何も返さない（ウォッチではこのアプリが閉じる）。開けなければ onFail(文) を 1 回呼ぶ
function open(pebble, uuid, onFail) {
  if (!uuid) {
    onFail('設定を確認');
    return;
  }
  if (typeof pebble.invokeAction !== 'function') {
    onFail('Pebbleアプリが古い');
    return;
  }
  function fail(code, message) {
    console.log('[WA] open app: ' + code + ' ' + message);
    onFail(ERRORS[code] || '開けませんでした');
  }
  try {
    pebble.invokeAction({ plugin: WATCH_STATE, action: 'launch_app', args: { uuid: uuid } }).then(
      function(result) {
        if (result && result.ok) console.log('[WA] open app: ok');
        else fail(result && result.code, result && result.message);
      },
      function(err) { fail('rejected', err); }
    );
  } catch (err) {
    fail('threw', err);
  }
}

module.exports = { target: target, open: open };
