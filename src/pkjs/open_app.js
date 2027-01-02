// ウォッチの機能の一覧から別のアプリを開く（ADR-053）。入っているアプリの一覧を読むのも、開くのも、
// Pebble アプリに入っている Watch State プラグインに頼む

// Watch State プラグインの UUID。公式アプリのソース（coredevices/mobileapp の BuiltInPlugins.kt）にある値
var WATCH_STATE = '00000000-0000-0000-0001-000000000007';
var OWN_UUID = '7388c494-40c6-41fc-931a-f01c7b6d47e8';  // このアプリ（appinfo.json の uuid）

var MAX = 5;             // 一覧に出せる数。ウォッチ（APP_MAX）と設定ページも同じ
var ID_LENGTH = 8;       // ウォッチには UUID の先頭だけを渡す
var NAME_MAX_BYTES = 30; // ウォッチに渡す名前。UTF-8 のバイト数

var UUID = /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/;

function byteLength(text) {
  return unescape(encodeURIComponent(text)).length;
}

function cleanName(name) {
  var chars = String(name || '').replace(/[\s\u0000-\u001f\u007f]+/g, ' ').replace(/^ | $/g, '')
    .match(/[\ud800-\udbff][\udc00-\udfff]|[^\ud800-\udfff]/g) || [];
  var out = '';
  var bytes = 0;
  for (var i = 0; i < chars.length; i++) {
    bytes += byteLength(chars[i]);
    if (bytes > NAME_MAX_BYTES) break;
    out += chars[i];
  }
  return out.replace(/ $/, '');
}

// [[uuid, name], ...] を整える。形の違うもの、重なり、このアプリ自身は捨てる
function cleanApps(apps, max) {
  var out = [];
  var seen = {};
  for (var i = 0; apps && i < apps.length && out.length < max; i++) {
    var uuid = String(apps[i] && apps[i][0] || '').toLowerCase();
    var name = cleanName(apps[i] && apps[i][1]);
    if (!UUID.test(uuid) || !name || uuid === OWN_UUID || seen[uuid]) continue;
    seen[uuid] = true;
    out.push([uuid, name]);
  }
  return out;
}

// 選んだアプリ。設定ページから戻った値にも、保存した JSON にも使う
function chosen(apps) {
  if (typeof apps === 'string') {
    try { apps = JSON.parse(apps); } catch (err) { apps = []; }
  }
  return cleanApps(apps, MAX);
}

// ウォッチに送る形。1 行に 1 つ、UUID の先頭 8 桁のすぐ後ろに名前
function forWatch(apps) {
  var lines = [];
  for (var i = 0; i < apps.length; i++) lines.push(apps[i][0].substring(0, ID_LENGTH) + apps[i][1]);
  return lines.join('\n');
}

// ウォッチから来た先頭 8 桁に合うアプリの UUID。なければ空
function findUuid(apps, id) {
  for (var i = 0; i < apps.length; i++) {
    if (apps[i][0].substring(0, ID_LENGTH) === id) return apps[i][0];
  }
  return '';
}

function propertyText(instance, name) {
  var shape = instance.properties && instance.properties[name];
  return shape && shape.shortText && shape.shortText.text || '';
}

// 入っているアプリの一覧を読み、done(状態, [[uuid, name], ...]) を 1 回だけ呼ぶ。文字盤は除く。
// 状態は 'ok'、'wait'（waitMs までに返事がない。初回は許可の返事待ち）、'denied'、'old'（Pebble アプリが古い）、'error'
function list(pebble, waitMs, done) {
  var subscription = null;
  var finished = false;
  var timer = null;

  function finish(state, apps) {
    if (finished) return;
    finished = true;
    clearTimeout(timer);
    if (subscription) subscription.unsubscribe();
    console.log('[WA] app list: ' + state + ' ' + apps.length);
    done(state, apps);
  }

  if (typeof pebble.subscribeToSource !== 'function') {
    finish('old', []);
    return;
  }
  timer = setTimeout(function() { finish('wait', []); }, waitMs);
  try {
    subscription = pebble.subscribeToSource({
      category: 'watch',
      item: 'app',
      plugin: WATCH_STATE,
      limit: 200,
      onData: function(data) {
        var apps = [];
        var instances = data && data.instances || [];
        for (var i = 0; i < instances.length; i++) {
          if (propertyText(instances[i], 'type') !== 'watchapp') continue;
          apps.push([instances[i].instanceId, propertyText(instances[i], 'name')]);
        }
        finish('ok', cleanApps(apps, 200));
      },
      onError: function(err) {
        var code = err && err.code;
        console.log('[WA] app list: ' + code + ' ' + (err && err.message));
        finish(code === 'PERMISSION_DENIED' ? 'denied' : code === 'PLUGIN_UNAVAILABLE' ? 'old' : 'error', []);
      }
    });
    if (finished && subscription) subscription.unsubscribe();  // 登録の途中で返事が来た
  } catch (err) {
    console.log('[WA] app list threw: ' + err);
    finish('error', []);
  }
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

module.exports = { list: list, chosen: chosen, forWatch: forWatch, findUuid: findUuid, open: open };
