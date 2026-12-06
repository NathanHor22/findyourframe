# findyourframe

An explorer camera for kids aged 3–6, built on the **ESP-Mosaico** (ESP32-S31). A child photographs
something, and **Pip**, a friendly cartoon-voiced buddy, tells them what it is and shares a tiny fun fact.
Then Pip plays a **say-it-with-me** word game in **English, Bahasa Melayu and Mandarin**. Every find is kept
in a Pokédex-style **My finds** gallery, and parents get a **phone alarm** for SOS or danger.

## What it does today

### 📸 Explore → Pip tells you what it is
- Press the **orange button** (or tap the camera view) to take a photo. Pip says *"Nice photo!"*.
- The AI starts **as soon as the shutter is pressed**. About 2–4 s later the screen shows the name and Pip
  speaks: *"Hey, it's a stool! Stools help us sit. Say it with me: stool!"*
- Pip reads the **whole scene** (e.g. two people + racquets + shuttlecock = *badminton*). People are described
  kindly ("a grown-up man", "a kid"), never by looks, race or identity.

### 🗣️ Say it with me (English, then a BM / Mandarin bonus)
1. 🔔 **High beep**: the child says the word. 🔔 **Low beep**: recording done.
2. **Right** → *"Yay! Great job! You said it!"* ✓. **Wrong** → *"Oops! Try again!"*, and Pip repeats the word.
   The bar shows what it heard, e.g. *"Try again! (heard: banana)"*.
3. ⭐ **Bonus round**, alternating per photo:
   - **Bahasa Melayu**: *"Now in Malay! Bottle in Malay is botol. Say it with me: botol!"* → *"Wah, pandai!"*
   - **Mandarin**: *"Now in Chinese! Bottle in Chinese is 瓶子…"*. The screen shows **瓶子 píngzi** → *"很棒!"*
4. After 3 tries it always ends kindly (*"Good try! You're a super explorer!"*).

Every attempt is checked by an **audio-aware AI judge** that hears the recording and knows the target word:
- **English is strict about rhymes**: "fall" for *stall*, "night" for *light* or "bone" for *phone* gets "Try again!",
  but child pronunciation and accents are fine (16/17 correct in testing, including every rhyming wrong word).
- **Malay and Mandarin are gentler**, since they're bonus words in a second language.
- If the check fails or times out, Pip says *"Hmm, I didn't hear you. Try again!"*. It never gives a free "Great job!".

The screen stays simple: the bar shows only the word (**bottle**, then **botol** or **瓶子 píngzi**) and
"✓ Great job!" / "Try again!". The voice does the teaching.

### 🗂️ My finds
- A grid of photo cards with names (*"Thinking…"* while the AI works).
- Tap a card for the photo, name, fun fact and time. Pip replays the answer and runs the **same word game**,
  including on photos taken earlier.

### 🎯 Today's quest
- **Tasks** shows and **reads out** today's quest. It rotates daily: Plants → Home items → Healthy food.

### 🚨 SOS & danger alerts → parent's phone
- **Triple-tap the screen** (or hold the orange button for 3 s): the Mosaico vibrates, shows a red **"SOS sent!"**
  screen and says *"Don't worry! I'm calling your grown-up right now."*
- The parent's phone gets an **urgent alarm** through [ntfy](https://ntfy.sh): *"SOS! Your child needs help"*,
  the location, an **Open map** button and the last photo.
- The SOS screen shows real delivery status (*Sending… → ✓ Phone alerted!*) and **retries until it gets through**.
- **Danger photos** (knife, scissors, fire, open water close up, road, socket, medicine…): Pip says *"Careful!
  Stay away and ask a grown-up"* instead of praise, and the parent's phone gets *"Danger spotted by your child"*
  with the photo (at most one per minute).
- **Demo without a real knife:** on the camera screen, **long-press** the preview (about 1 s) to use a built-in knife
  photo. The full danger flow runs for real.

### ☁️ Cloudflare storage & parent gallery
- Every find (photo, thumbnail, result, voice clips) is uploaded to **Cloudflare R2** through the findyourframe Worker.
- The board keeps photos, thumbnails and results. When space runs low it deletes the **voice clips of the oldest finds,
  only once they're safely in the cloud**, and downloads them again when a find is opened (no voice credits used).
- A private, kid-friendly **web gallery** (`/view/<device>?k=<view key>`) shows every find: photo, name, fun fact,
  word, and a red "Careful!" badge for danger.

### 🛡️ Guardrails
- Prompt rules: kind and positive only. Pip never comments on race, skin colour, religion, body, weight or looks,
  never insults or rates people, never identifies who someone is, and avoids scary, violent or grown-up topics.
- An **on-device word filter** replaces any flagged answer with a safe line before it's spoken.

### 🎛️ Controls
| Control | Action |
|---|---|
| 🟠 Orange button | Take photo / jump to camera · hold 3 s = SOS |
| ⬅️ Left button | Back |
| ⏻ Right button | Power |
| 👆 Triple-tap screen | SOS |
| 🔊 Speaker button (Home) | Volume: quiet / loud / max |
| ✋ Long-press camera view | Demo danger photo (knife) |

## How it works

```
ESP-Mosaico (ESP32-S31, camera, mic, speaker, 480×480 touch screen)
  ├─► OpenAI gpt-5.6-terra          vision → name, fun fact, kid line, word in EN/BM/ZH, danger flag
  ├─► Fish Audio ("Cute Child")     Pip's voice (OpenAI TTS as automatic fallback)
  ├─► OpenAI gpt-audio              pronunciation judge (English strict, BM / Mandarin gentle)
  ├─► ntfy.sh                       SOS + danger alarm on the parent's phone
  └─► Cloudflare Worker + R2        every find backed up; voice clips downloaded on demand
```

- Built-in voice lines ("Nice photo!", quests, beeps, praise) are stored on the device, so they play instantly.
- Connections to OpenAI and Fish are **pre-warmed** when the camera opens, so the first photo doesn't wait.
- Photos, results and voice answers are saved to a FAT partition on internal flash and survive restarts.

## Repository layout

| Path | What |
|---|---|
| [`firmware/`](firmware/) | ESP-IDF application (C, LVGL UI, camera, mic/speaker, AI worker) |
| [`firmware/patches/`](firmware/patches/) | Fixes applied to the pinned `esp-mosaico-bsp` (camera, display) |
| [`cloud/`](cloud/) | Cloudflare Worker + R2 backend for finds, with a parent web gallery |

## Building the firmware

The firmware is an ESP-Mosaico "Vibe" application and expects to live inside the
[esp-mosaico-vibe](https://github.com/esp-mosaico/esp-mosaico-vibe) workspace:

1. Clone `esp-mosaico-vibe` with its submodules, and install the pinned ESP-IDF (`master` @ `7b9cc1ac`)
   with `install.ps1 esp32s31` (on Windows, run it from PowerShell, not Git Bash).
2. Copy `firmware/` to `esp-mosaico-vibe/projects/findyourframe/`.
3. Apply the BSP fixes:
   `git -C submodule/esp-mosaico-bsp apply ../../projects/findyourframe/patches/esp-mosaico-bsp-fixes.patch`
4. Create `projects/findyourframe/main/app_secrets.h` (git-ignored, **never commit it**):
   ```c
   #pragma once
   #define OPENAI_API_KEY "sk-..."
   #define FISH_API_KEY   "..."
   #define FISH_VOICE_ID  "88aef4a31fd94aaa874c32252245b43f"
   #define NTFY_TOPIC     "fyf-sos-<long-random-name>"   /* subscribe to this in the ntfy app */
   #define FYF_CLOUD_URL  "https://<your-worker>.workers.dev"
   #define FYF_CLOUD_TOKEN "<DEVICE_TOKEN secret of the Worker>"
   ```
5. Save your Wi-Fi in Vibe Mode on the board (2.4 GHz only), then:
   `python mosaico.py iris system-update --project projects/findyourframe`

If an update fails with device error `0x101`, hold the orange button while switching the board on to enter
Vibe Mode, then run the update again.

### Self-test (proves the core loop on the board, from the PC)
The firmware exposes an ESP-Iris RPC (service `18009`, method `1`):
```sh
python mosaico.py iris rpc 18009 1 --payload inject:wrong,right --project projects/findyourframe
python mosaico.py iris rpc 18009 1 --payload shoot     # real photo → AI → voice → word game
python mosaico.py iris rpc 18009 1 --payload status    # e.g. trace=ALwLc… (A answer, L listen, w wrong, c correct)
python mosaico.py iris rpc 18009 1 --payload danger    # demo knife photo → danger alert
```
`inject` replaces the microphone for the next attempts: `wrong` is a different phrase, and `right` is Pip saying only
the target word.

### Parent phone setup (ntfy)
1. Install **ntfy** (Android/iOS) and subscribe to your `NTFY_TOPIC` on ntfy.sh, with instant delivery on.
2. Android: Settings → Apps → ntfy → Battery → **Unrestricted**.
3. Settings → Apps → ntfy → Notifications → **Max priority**: sound on, override Do Not Disturb.

### Hardware notes (SC101IOT camera module v1.4)
The stock board package doesn't deliver frames for the SC101IOT sensor. Four fixes are needed, and all of
them are in this repo:
1. **`components/esp_video` override** → uses the ESP-Claw fork `tda-2030/claw_video` (stock esp_video 2.6.0
   times out in `VIDIOC_DQBUF` on the S31; see esp-mosaico-bsp#47).
2. **Camera PWDN fix** from upstream BSP commit `b60f5d8` (in `patches/`).
3. **LF line endings** for the BSP's sensor patches (they fail silently with CRLF on Windows; in `patches/`).
4. **25 fps SC101IOT profile** (in `sdkconfig.application.defaults`).

Also in `patches/`: `psram_dma_direct = true` for the display (upstream fix `d1eef04`), which stops partial
screen draws once Wi-Fi is up. Software AES and PSRAM Wi-Fi buffers keep internal RAM free for the display,
camera and TLS.

## Cloud backend
See [`cloud/README.md`](cloud/README.md). Deploying needs **R2 enabled** on the account and an API token with
**Workers Scripts: Edit**, **Workers R2 Storage: Edit** and **Account Settings: Read**, plus your account id.
Then set the Worker secrets `DEVICE_TOKEN` and `VIEW_KEY` with `wrangler secret put`.

## Roadmap
- Real location (GPS / phone) instead of the fixed demo location
- On-device face detection for an instant "I see someone!"
- "Talk to Pip": two-way voice conversation
