"""Generate kid-voice clips with OpenAI TTS as raw PCM (24 kHz, 16-bit mono) plus a WAV copy for listening."""
import json, sys, time, wave, pathlib, urllib.request

KEY = pathlib.Path(sys.argv[1]).read_text().strip()
OUT = pathlib.Path(sys.argv[2]); OUT.mkdir(parents=True, exist_ok=True)
VOICE = sys.argv[3] if len(sys.argv) > 3 else "coral"
INSTRUCTIONS = ("Voice of Pip, a soft, gentle, warm friend talking to a 4 year old, like a calm bedtime-story voice that smiles. "
                "Soft and soothing, gently happy, never loud. Speak slowly and clearly.")

CLIPS = {
    "nice_1": "Nice photo!",
    "nice_2": "Ooh, great shot!",
    "nice_3": "Wow, nice photo, explorer!",
    "nice_4": "Snap! Got it!",
    "nice_5": "Ooh, what did you find?",
    "thinking": "Hmm, I'm still looking closely. One second!",
    "retry": "Hmm, I couldn't see that one. Let's try again later!",
    "sos": "Don't worry! I'm calling your grown-up right now.",
    "hello": "Hi explorer! Let's go find cool things today!",
    "careful": "Careful! That one could be dangerous. Let's stay away and ask a grown-up.",
}

for name, text in CLIPS.items():
    body = {"model": "gpt-4o-mini-tts", "voice": VOICE, "input": text,
            "instructions": INSTRUCTIONS, "response_format": "pcm"}
    req = urllib.request.Request("https://api.openai.com/v1/audio/speech", json.dumps(body).encode(),
                                 {"Authorization": f"Bearer {KEY}", "Content-Type": "application/json"})
    t = time.time()
    with urllib.request.urlopen(req, timeout=60) as r:
        first = r.read(1); ttfb = time.time() - t
        pcm = first + r.read()
    (OUT / f"{name}.pcm").write_bytes(pcm)
    with wave.open(str(OUT / f"{name}.wav"), "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(24000); w.writeframes(pcm)
    print(f"{name:14} first byte {ttfb:.2f}s  total {time.time() - t:.2f}s  {len(pcm) / 48000:.1f}s audio  {len(pcm) // 1024} KB")
