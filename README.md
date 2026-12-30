# Pebble Wrist Agent

A Pebble watch app that you talk to by voice. Answers come from an LLM through PebbleKit JS and can be
read aloud on the watch speaker.

- Specification: [SPECS.md](SPECS.md)
- Design decisions: [docs/adr/ADR.md](docs/adr/ADR.md)

## Credits

- Speech synthesis: [awa-tts](https://github.com/sizumita/awa-tts) by its contributors (Apache License 2.0).
  It is downloaded at run time and is not included here.
- Pitch accents of common words: generated from the Open JTalk dictionary (NAIST-jdic, UniDic; BSD-style licenses).

See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## License

MIT. See [LICENSE](LICENSE).
