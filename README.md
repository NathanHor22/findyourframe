# findyourframe

An explorer camera for kids aged 3–6, built on the **ESP-Mosaico** (ESP32-S31). A child photographs
something, and **Pip** tells them what it is, shares a tiny fun fact, and plays a *say-it-with-me*
word game: Pip listens, says "Try again!" or "Great job!", and keeps every find in a **My finds**
(Pokédex-style) gallery.

## What it does

- **Take a photo** with the orange button. The AI starts immediately and the answer is spoken about
  2–4 s later ("Hey, it's a stool! … Say it with me: stool!").
- **Say it with me**: a beep, the child repeats the word, the board checks the pronunciation leniently,
  then "Great job!" or "Try again!". This works on new photos and on older ones in My finds.
- **Today's quest**: a daily theme (Plants → Home items → Healthy food), read out loud.
- **Guardrails**: kid-safe prompt rules (never comments on race, looks, body, religion…) plus an
  on-device word filter. Dangerous things (knives, fire, open water…) get a gentle "Careful!" instead
  of praise, and are flagged for a parent alert.
- **Buttons**: orange = shutter (hold 3 s = SOS), left = back, right = power. Touch works everywhere.

## Repository layout

| Path | What |
|---|---|
| [`firmware/`](firmware/) | ESP-IDF application (C, LVGL UI, camera, mic/speaker, AI worker) |
| [`firmware/patches/`](firmware/patches/) | Fixes applied to the pinned `esp-mosaico-bsp` (see below) |
| [`cloud/`](cloud/) | Cloudflare Worker + R2 backend that stores every find (photo, result, voice) and serves a parent gallery |

## Architecture

```
ESP-Mosaico ──► OpenAI gpt-5.6-terra (vision: name, fun fact, word, danger)
            ──► Fish Audio (Pip's voice; OpenAI TTS fallback)
            ──► OpenAI gpt-4o-mini-transcribe (say-it-with-me check)
            ──► Cloudflare Worker /v1 ──► R2 (photos, results, voice)   [backend ready, device sync next]
```

## Building the firmware

The firmware is an ESP-Mosaico "Vibe" application. It expects to live inside the
[esp-mosaico-vibe](https://github.com/esp-mosaico/esp-mosaico-vibe) workspace:

1. Clone `esp-mosaico-vibe` with its submodules, and install the pinned ESP-IDF (`master` @ `7b9cc1ac`)
   with `install.ps1 esp32s31` (on Windows, run it from PowerShell, not Git Bash).
2. Copy `firmware/` to `esp-mosaico-vibe/projects/findyourframe/`.
3. Apply the BSP fixes:
   `git -C submodule/esp-mosaico-bsp apply ../../projects/findyourframe/patches/esp-mosaico-bsp-fixes.patch`
4. Create `projects/findyourframe/main/app_secrets.h` (git-ignored, never commit it):
   ```c
   #pragma once
   #define OPENAI_API_KEY "sk-..."
   #define FISH_API_KEY   "..."
   #define FISH_VOICE_ID  "88aef4a31fd94aaa874c32252245b43f"
   ```
5. Save your Wi-Fi in Vibe Mode on the board (Settings → Wi-Fi, 2.4 GHz only), then:
   `python mosaico.py iris system-update --project projects/findyourframe`

### Hardware notes (SC101IOT camera module v1.4)

The stock board package doesn't deliver camera frames for the SC101IOT sensor. Four fixes are needed,
and all of them are in this repo:

1. **`components/esp_video` override** → uses the ESP-Claw fork `tda-2030/claw_video` (stock esp_video
   2.6.0 times out in `VIDIOC_DQBUF` on the S31; see esp-mosaico-bsp#47).
2. **Camera PWDN fix** from upstream BSP commit `b60f5d8` (in `patches/`).
3. **LF line endings** for the BSP's sensor patches (they fail silently with CRLF on Windows; in `patches/`).
4. **25 fps SC101IOT profile** (in `sdkconfig.application.defaults`).

Also in `patches/`: `psram_dma_direct = true` for the display (upstream fix `d1eef04`), which stops
partial screen draws once Wi-Fi is up.

## Cloud backend

See [`cloud/README.md`](cloud/README.md). Deploying needs a Cloudflare API token with **Workers Scripts:
Edit** and **Workers R2 Storage: Edit**, plus your account id.
