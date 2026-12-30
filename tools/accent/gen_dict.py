#!/usr/bin/env python3
"""よく使う言葉のアクセント表 src/pkjs/accent_dict.js を作る（ADR-045）。

awa-tts は辞書を持たず、読みの ' の印だけで高さを決める。印は LLM が付けるが外れがあるので、
よく使う言葉だけは Open JTalk の辞書から取った印を優先する。
Open JTalk（pyopenjtalk）はこのスクリプトを動かすときだけ使い、アプリには入らない。

  pip install pyopenjtalk
  python3 tools/accent/gen_dict.py > src/pkjs/accent_dict.js
"""
import json
import os
import sys

import pyopenjtalk

# Open JTalk に読ませる言葉。数字と単位は入れない（Open JTalk でも外れが多い）
WORDS = """
天気 晴れ 曇り 雨 雪 雷 霧 台風 風 強風 気温 最高気温 最低気温 降水確率 湿度 予報 天気予報 予想
傘 時々 一時 のち 晴れ時々曇り 曇り時々雨 大雨 小雨 にわか雨 夕立 猛暑 真夏日 冬日 寒さ 暑さ
今日 明日 明後日 昨日 今週 来週 週末 今月 来月 今年 来年 午前 午後 朝 昼 夜 夕方 今夜 明け方 深夜 日中
月曜日 火曜日 水曜日 木曜日 金曜日 土曜日 日曜日 祝日
タイマー ストップウォッチ セット 開始 終了 停止 再開 リセット アラーム 時間 時刻 予定 天気 場所 現在
東京 仙台 大阪 京都 横浜 川崎 札幌 名古屋 福岡 神戸 広島 那覇 千葉 埼玉 新宿 渋谷 品川
北海道 東北 関東 関西 九州 沖縄
おはよう こんにちは こんばんは ありがとう すみません お疲れ様 分かりました はい いいえ
""".split()

# Open JTalk が外れる言葉は手で直す（読み: 印付き）
OVERRIDES = {
    'はれ': "は'れ",          # 晴れ（頭高）
    'あさって': "あさ'って",  # 明後日（Open JTalk は「みょうごにち」と読む）
    'こんにちは': "こんにちわ",
}

SMALL = set('ぁぃぅぇぉゃゅょゎァィゥェォャュョヮ')


def hira(s):
    return ''.join(chr(ord(c) - 0x60) if 'ァ' <= c <= 'ヶ' else c for c in s)


def moras(s):
    out = []
    for c in s:
        if c in SMALL and out:
            out[-1] += c
        else:
            out.append(c)
    return out


def entry(word):
    njd = [w for w in pyopenjtalk.run_frontend(word) if w['pos'] != '記号']
    if not njd:
        return None
    # 1つのアクセント句にまとまる言葉だけ使う
    if any(w['chain_flag'] != 1 for w in njd[1:]):
        return None
    read = hira(''.join(w['read'] for w in njd)).replace('’', '')
    acc = njd[0]['acc']
    m = moras(read)
    if acc <= 0 or acc > len(m):
        return read, read
    return read, ''.join(m[:acc]) + "'" + ''.join(m[acc:])


def dict_dir():
    d = pyopenjtalk.OPEN_JTALK_DICT_DIR
    return d.decode() if isinstance(d, bytes) else d


def dict_name():
    return os.path.basename(os.path.normpath(dict_dir()))


def copying():
    with open(os.path.join(dict_dir(), 'COPYING'), encoding='utf-8') as f:
        return f.read().strip()


def main():
    table = {}
    for w in WORDS:
        e = entry(w)
        if not e:
            print('skip', w, file=sys.stderr)
            continue
        table[e[0]] = e[1]
    for k, v in OVERRIDES.items():
        table[k] = v
    # 読みの句の終わりの は は先に わ に直る（index.js の spokenReading）ので、表もそろえる
    for k in [k for k in table if k.endswith('は')]:
        v = table.pop(k)
        i = v.rfind('は')
        table[k[:-1] + 'わ'] = v if i < 0 else v[:i] + 'わ' + v[i + 1:]
    # LLM は長音を ー で書くこともあるので、う・い の長音を ー にした形も入れる
    for k, v in list(table.items()):
        lk = k.replace('おう', 'おー').replace('よう', 'よー').replace('ょう', 'ょー').replace('こう', 'こー')
        lk = lk.replace('とう', 'とー').replace('そう', 'そー').replace('ほう', 'ほー').replace('ゅう', 'ゅー').replace('えい', 'えー')
        if lk != k and lk not in table:
            table[lk] = v.replace('おう', 'おー').replace('よう', 'よー').replace('ょう', 'ょー').replace('こう', 'こー') \
                .replace('とう', 'とー').replace('そう', 'そー').replace('ほう', 'ほー').replace('ゅう', 'ゅー').replace('えい', 'えー') \
                .replace("お'う", "お'ー").replace("ょ'う", "ょ'ー").replace("よ'う", "よ'ー").replace("と'う", "と'ー") \
                .replace("こ'う", "こ'ー").replace("ゅ'う", "ゅ'ー")
    body = json.dumps(dict(sorted(table.items())), ensure_ascii=False, indent=0)
    print('// tools/accent/gen_dict.py が Open JTalk の辞書から作る（手で直さない。直す言葉は OVERRIDES へ）')
    print('// よみ（ひらがな）: アクセントの印付きのよみ（印のない言葉は平らに読む）')
    print('//')
    print('// The readings and accents below come from the Open JTalk dictionary ' + dict_name() + ',')
    print('// which is built from NAIST-jdic and UniDic. Its license (COPYING) follows.')
    print('//')
    for line in copying().splitlines():
        print(('// ' + line).rstrip())
    print('module.exports = ' + body + ';')


if __name__ == '__main__':
    main()
