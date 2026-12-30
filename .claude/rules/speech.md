---
paths:
  - "src/pkjs/awa_tts.js"
  - "src/pkjs/speech_text.js"
  - "src/pkjs/index.js"
  - "src/pkjs/accent_dict.js"
  - "tools/accent/**"
---
# 読み上げ（ADR-044・ADR-045）

- 読み（LLM の「よみ:」行とその後の処理、数字のかな変換）を変えたら、node で次を含む回答を通して確かめる:
  小数（3.9度）、マイナス（-2.3度）、単位（km/h・m/s・分・℃）、読みの行に数字や記号が残った場合、
  読みの行がない場合、本文に「読み:」を含む場合。
