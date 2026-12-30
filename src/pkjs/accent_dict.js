// tools/accent/gen_dict.py が Open JTalk の辞書から作る（手で直さない。直す言葉は OVERRIDES へ）
// よみ（ひらがな）: アクセントの印付きのよみ（印のない言葉は平らに読む）
//
// The readings and accents below come from the Open JTalk dictionary open_jtalk_dic_utf_8-1.11,
// which is built from NAIST-jdic and UniDic. Its license (COPYING) follows.
//
// Copyright (c) 2009, Nara Institute of Science and Technology, Japan.
//
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are
// met:
//
// Redistributions of source code must retain the above copyright notice,
// this list of conditions and the following disclaimer.
// Redistributions in binary form must reproduce the above copyright
// notice, this list of conditions and the following disclaimer in the
// documentation and/or other materials provided with the distribution.
// Neither the name of the Nara Institute of Science and Technology
// (NAIST) nor the names of its contributors may be used to endorse or
// promote products derived from this software without specific prior
// written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
// A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR
// CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
// EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
// PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
// PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
// LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
// NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
// SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
//
// Copyright (c) 2011-2017, The UniDic Consortium
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are
// met:
//
//  * Redistributions of source code must retain the above copyright
//    notice, this list of conditions and the following disclaimer.
//
//  * Redistributions in binary form must reproduce the above copyright
//    notice, this list of conditions and the following disclaimer in the
//    documentation and/or other materials provided with the
//    distribution.
//
//  * Neither the name of the UniDic Consortium nor the names of its
//    contributors may be used to endorse or promote products derived
//    from this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
// A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
// OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
// SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
// LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
// DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
// THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
//
// /* ----------------------------------------------------------------- */
// /*           The Japanese TTS System "Open JTalk"                    */
// /*           developed by HTS Working Group                          */
// /*           http://open-jtalk.sourceforge.net/                      */
// /* ----------------------------------------------------------------- */
// /*                                                                   */
// /*  Copyright (c) 2008-2016  Nagoya Institute of Technology          */
// /*                           Department of Computer Science          */
// /*                                                                   */
// /* All rights reserved.                                              */
// /*                                                                   */
// /* Redistribution and use in source and binary forms, with or        */
// /* without modification, are permitted provided that the following   */
// /* conditions are met:                                               */
// /*                                                                   */
// /* - Redistributions of source code must retain the above copyright  */
// /*   notice, this list of conditions and the following disclaimer.   */
// /* - Redistributions in binary form must reproduce the above         */
// /*   copyright notice, this list of conditions and the following     */
// /*   disclaimer in the documentation and/or other materials provided */
// /*   with the distribution.                                          */
// /* - Neither the name of the HTS working group nor the names of its  */
// /*   contributors may be used to endorse or promote products derived */
// /*   from this software without specific prior written permission.   */
// /*                                                                   */
// /* THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND            */
// /* CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES,       */
// /* INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF          */
// /* MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE          */
// /* DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS */
// /* BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,          */
// /* EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED   */
// /* TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,     */
// /* DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON */
// /* ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,   */
// /* OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY    */
// /* OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE           */
// /* POSSIBILITY OF SUCH DAMAGE.                                       */
// /* ----------------------------------------------------------------- */
module.exports = {
"あけがた": "あけがた",
"あさ": "あ'さ",
"あさって": "あさ'って",
"あした": "あした'",
"あつさ": "あつ'さ",
"あめ": "あ'め",
"あらーむ": "あら'ーむ",
"ありがとう": "あり'がとう",
"ありがとー": "あり'がとー",
"いいえ": "いいえ'",
"いちじ": "いち'じ",
"おおあめ": "おおあ'め",
"おおさか": "おおさか",
"おきなわ": "おきなわ",
"おつかれさま": "おつかれさま",
"おはよう": "おはよう",
"おはよー": "おはよー",
"かいし": "かいし",
"かさ": "か'さ",
"かぜ": "かぜ",
"かみなり": "かみな'り",
"かようび": "かよ'うび",
"かよーび": "かよ'ーび",
"かわさき": "かわさき",
"かんさい": "か'んさい",
"かんとう": "か'んとう",
"かんとー": "か'んとー",
"きおん": "きおん",
"きのう": "きの'う",
"きゅうしゅう": "きゅ'うしゅう",
"きゅーしゅー": "きゅ'ーしゅー",
"きょう": "きょ'う",
"きょうと": "きょ'うと",
"きょうふう": "きょうふう",
"きょー": "きょ'ー",
"きょーと": "きょ'ーと",
"きょーふう": "きょーふう",
"きり": "きり",
"きんようび": "きんよ'うび",
"きんよーび": "きんよ'ーび",
"くもり": "くもり'",
"げつようび": "げつよ'うび",
"げつよーび": "げつよ'ーび",
"げんざい": "げ'んざい",
"こうすいかくりつ": "こうすいか'くりつ",
"こうべ": "こ'うべ",
"こさめ": "こさめ",
"ことし": "ことし",
"こんげつ": "こんげつ",
"こんしゅう": "こんしゅう",
"こんしゅー": "こんしゅー",
"こんにちわ": "こんにちわ",
"こんばんわ": "こんばんわ'",
"こんや": "こ'んや",
"こーすいかくりつ": "こーすいか'くりつ",
"こーべ": "こ'ーべ",
"ごご": "ご'ご",
"ごぜん": "ご'ぜん",
"さいかい": "さいかい",
"さいこうきおん": "さいこうき'おん",
"さいこーきおん": "さいこーき'おん",
"さいたま": "さ'いたま",
"さいていきおん": "さいていき'おん",
"さっぽろ": "さっぽろ",
"さむさ": "さむ'さ",
"しつど": "し'つど",
"しながわ": "しながわ",
"しぶや": "しぶや",
"しゅうまつ": "しゅうまつ",
"しゅうりょう": "しゅうりょう",
"しゅくじつ": "しゅくじつ",
"しゅーまつ": "しゅーまつ",
"しゅーりょー": "しゅーりょー",
"しんじゅく": "しんじゅく",
"しんや": "し'んや",
"じかん": "じかん",
"じこく": "じ'こく",
"すいようび": "すいよ'うび",
"すいよーび": "すいよ'ーび",
"すとっぷうぉっち": "すとっぷうぉ'っち",
"すみません": "すみませ'ん",
"せっと": "せ'っと",
"せんだい": "せ'んだい",
"たいふう": "たいふ'う",
"たいまー": "た'いまー",
"ちば": "ち'ば",
"ていし": "ていし",
"てんき": "て'んき",
"てんきよほう": "てんきよ'ほう",
"てんきよほー": "てんきよ'ほー",
"とうきょう": "とうきょう",
"とうほく": "とうほく",
"ときどき": "ときどき",
"とーきょー": "とーきょー",
"とーほく": "とーほく",
"どようび": "どよ'うび",
"どよーび": "どよ'ーび",
"なごや": "な'ごや",
"なわ": "な'わ",
"にちようび": "にちよ'うび",
"にちよーび": "にちよ'ーび",
"にっちゅう": "にっちゅう",
"にっちゅー": "にっちゅー",
"にわかあめ": "にわかあ'め",
"のち": "のち'",
"はい": "は'い",
"はれ": "は'れ",
"ばしょ": "ばしょ",
"ひる": "ひる'",
"ひろしま": "ひろしま",
"ふくおか": "ふく'おか",
"ふゆび": "ふゆ'び",
"ほっかいどう": "ほっか'いどう",
"まなつび": "まなつ'び",
"みょうごにち": "みょうご'にち",
"みょーごにち": "みょーご'にち",
"もうしょ": "も'うしょ",
"もくようび": "もくよ'うび",
"もくよーび": "もくよ'ーび",
"ゆうがた": "ゆうがた",
"ゆうだち": "ゆうだち",
"ゆき": "ゆき'",
"よこはま": "よこはま",
"よそう": "よそう",
"よそー": "よそー",
"よてい": "よてい",
"よほう": "よほう",
"よほー": "よほー",
"よる": "よ'る",
"らいげつ": "ら'いげつ",
"らいしゅう": "らいしゅう",
"らいしゅー": "らいしゅー",
"らいねん": "らいねん",
"りせっと": "りせ'っと",
"わかりました": "わかりま'した"
};
