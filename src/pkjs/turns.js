// やり取りの保存と、続きとして渡す会話の組み立て（ADR-061、SPECS.md 5.2）。
// 1 件 = { id: 番号, prev: どの番号の続きか（0 なら新しい話）, q: 質問, a: 答え（「よみ:」の行つき）,
//          phase: 答えに付いてきた印（あれば）, shown: ウォッチに出した文, reading: 読み }

var KEY = 'turns';
var MAX_TURNS = 20;
var MAX_CHAIN = 5;  // 続けるときに渡す、さかのぼるやり取りの数

function createTurns(storage, now) {
  var turns = [];
  try {
    turns = JSON.parse(storage.getItem(KEY) || '[]');
    if (Object.prototype.toString.call(turns) !== '[object Array]') turns = [];
  } catch (e) {
    console.log('[WA] turns: broken, ignored');
  }

  function save() {
    try {
      storage.setItem(KEY, JSON.stringify(turns));
    } catch (e) {  // 保存できなくても、アプリを閉じるまでは続けられる
      console.log('[WA] turns: save failed: ' + e);
    }
  }

  function find(id) {
    for (var i = 0; i < turns.length; i++) {
      if (turns[i].id === id) return turns[i];
    }
    return null;
  }

  return {
    // id の話の続きとして渡す会話。古い順。id が 0 か、もう残っていなければ空
    messages: function(id) {
      var list = [];
      for (var turn = find(id), n = 0; turn && n < MAX_CHAIN; turn = find(turn.prev), n++) {
        var answer = { role: 'assistant', content: turn.a };
        // phase は回答に付いてきたときだけ残す（落とすと質が下がりうる、と公式の説明にある）
        if (turn.phase) answer.phase = turn.phase;
        list.unshift({ role: 'user', content: turn.q }, answer);
      }
      return list;
    },

    // 番号は答えた時刻（秒）。保存が消えても、前の番号と重ならない
    add: function(turn) {
      var last = turns.length ? turns[turns.length - 1].id : 0;
      turn.id = Math.max(Math.floor(now() / 1000), last + 1);
      turns.push(turn);
      while (turns.length > MAX_TURNS) turns.shift();
      save();
      return turn.id;
    },

    // ウォッチに出した文の読み。なければ ''
    readingFor: function(text, maybeCut) {
      var i;
      for (i = turns.length - 1; i >= 0; i--) {
        if (turns[i].shown === text) return turns[i].reading;
      }
      for (i = turns.length - 1; maybeCut && i >= 0; i--) {
        if (turns[i].shown.indexOf(text) === 0) return turns[i].reading;
      }
      return '';
    },

    clear: function() {
      storage.removeItem(KEY);
      turns = [];
    }
  };
}

module.exports = { createTurns: createTurns };
