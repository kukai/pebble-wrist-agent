# Pebble Wrist Agent

A Pebble watch app that you talk to by voice. Answers come from an LLM through PebbleKit JS and can be
read aloud on the watch speaker.

- Specification: [SPECS.md](SPECS.md)
- Design decisions: [docs/adr/ADR.md](docs/adr/ADR.md)

## Getting started

You need:

- A Pebble watch on the `emery` platform (the only build target) with a microphone and speaker for voice
  input and reading aloud.
- The Pebble app on your phone.
- An OpenAI API key. Each question is a paid request to OpenAI (`gpt-6-luna`), billed to your key. When a question
  needs recent information, the model also searches the web: up to 3 searches per question, each billed separately
  (see [OpenAI's pricing](https://developers.openai.com/api/docs/pricing)). To change the limit, edit
  `MAX_WEB_SEARCHES` in `src/pkjs/index.js` (0 turns web search off).

Build and install with the Pebble SDK:

```sh
pebble build
pebble install --phone <phone IP>   # or: pebble install --emulator emery
```

On install, the Pebble app asks you to allow the app's permissions: internet access to the hosts listed
below, your location (optional), the watch microphone (optional; needed only for speech
recognition with OpenAI, see below), and reading the list of installed apps and opening other apps (both optional;
asked the first time you use them).

Then open the app's settings in the Pebble phone app, enter your API key, and choose whether answers are
read aloud. The key is stored only in the app's storage on your phone; the settings page does not send it
anywhere (it is handed back to the app through `pebblejs://close`).

By default, your voice is turned into text by the Pebble system dictation. In the settings you can switch to
OpenAI's `gpt-transcribe`, which uses the same API key (billed by audio length), and add names it should
recognize, one per line. This needs SDK 4.44 and watch firmware 4.44.3 or later.

If you assign the app to a hold of the DOWN button in the watch's Quick Launch settings, it starts listening as
soon as it opens. Opened any other way, it starts at "新しい話", without your earlier answers: SELECT
starts a new conversation, or continues the exchange on screen. UP goes back to earlier answers, and DOWN past "新しい話" opens the list of functions (weather, up to 3 timers,
stopwatch, settings). Hold UP to jump to the oldest answer, or DOWN to jump to "新しい話". Hold SELECT to hear the answer on screen; SELECT or BACK stops it.

To open other watch apps from that list, tick them in the settings (up to five). The list shows the apps
installed in the Pebble app; it is passed to the settings page inside your phone and not sent anywhere. This needs
Pebble app 2.0.0 or later and a connected phone. The first time, allow it in the notification and open the
settings again.

## Where your data goes

- **OpenAI** (`api.openai.com`): what you say to the watch (as text) and, when you continue an exchange, up to
  five earlier exchanges of that conversation. Web searches
  run on OpenAI's side; the app itself does not contact the sites it finds. The app asks OpenAI not to store the
  responses (`store: false`). If you turn on speech recognition with OpenAI, also the recording of what you say and your list of names.
- **Open-Meteo** (`open-meteo.com`): for weather questions, the place name you asked about, or your phone's
  location if you did not name one.
- **GitHub** (`raw.githubusercontent.com`): on first use of reading aloud, the awa-tts files (about 80 KB)
  are downloaded once from a fixed commit and checked by SHA-256.
- **GitHub Pages** (`kukai.github.io`): the settings page. Only whether a key is set and the on/off
  settings are passed in its URL, never the key. Your list of names, the names and
  UUIDs of the watch apps installed in the Pebble app, and which of them you chose are passed after `#`, which
  browsers do not send to the server.

Your last 20 exchanges are saved in the app's storage on your phone and on the watch. To delete both, open
設定 (settings) in the watch app and choose 会話を消す.

## Known limitations

- Japanese only for reading aloud. The voice is small and less clear than larger TTS models, and readings or
  accents of uncommon words can be wrong.
- No sound while the watch is muted or in Quiet Time. On iPhone, reading aloud with the Pebble app in the
  background depends on how long iOS lets the app run.
- Answers from a web search show only the names of up to two source sites on the last line, because links cannot be
  opened on the watch. That line is not read aloud.
- Reading aloud needs a network connection the first time (to download awa-tts).
- Tested only on `emery`.

## Credits

- Speech synthesis: [awa-tts](https://github.com/sizumita/awa-tts) by its contributors (Apache License 2.0).
  It is downloaded at run time and is not included here.
- Pitch accents of common words: generated from the Open JTalk dictionary (NAIST-jdic, UniDic; BSD-style licenses).

See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## License

MIT. See [LICENSE](LICENSE).
