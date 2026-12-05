// Smoke test for the findyourframe cloud API.
// Usage: FYF_BASE=http://127.0.0.1:8787 FYF_TOKEN=... FYF_VIEW_KEY=... node test.mjs
const BASE = (process.env.FYF_BASE || "").replace(/\/$/, "");
const TOKEN = process.env.FYF_TOKEN || "";
const VIEW_KEY = process.env.FYF_VIEW_KEY || "";
if (!BASE || !TOKEN) {
  console.error("set FYF_BASE and FYF_TOKEN (and FYF_VIEW_KEY for gallery checks)");
  process.exit(2);
}
const DEV = "testdevice";
const AUTH = { authorization: `Bearer ${TOKEN}` };
let pass = 0, fail = 0;

function check(name, cond, extra = "") {
  if (cond) { pass++; console.log(`  ok   ${name}`); }
  else { fail++; console.log(`  FAIL ${name} ${extra}`); }
}
const req = (path, init = {}) => fetch(BASE + path, { ...init, headers: { ...AUTH, ...(init.headers || {}) } });

const jpeg = new Uint8Array(300 * 1024).map((_, i) => (i * 31) & 255);
jpeg[0] = 0xff; jpeg[1] = 0xd8;
const pcm = new Uint8Array(48000).fill(7);
const result = {
  name: "Ladybug", category: "insect", fun_fact: "Ladybugs can eat 5,000 aphids in their life!",
  kid_line: "Spotty friend!", word: "LAY-dee-bug", dangerous: false, danger_reason: "",
  taken: new Date().toISOString(), location: "garden",
};

const t0 = Date.now();
let r = await fetch(BASE + "/v1/health");
check("health without token -> 401", r.status === 401, r.status);
r = await fetch(BASE + "/v1/health", { headers: { authorization: "Bearer wrong" } });
check("health wrong token -> 401", r.status === 401, r.status);
r = await req("/v1/health");
check("health -> 200 {ok:true}", r.status === 200 && (await r.json()).ok === true, r.status);

r = await req(`/v1/finds/${DEV}/1/photo.jpg`, { method: "PUT", body: jpeg });
let j = await r.json();
check("PUT photo.jpg", r.status === 200 && j.ok && j.key === `${DEV}/000001/photo.jpg`, JSON.stringify(j));
r = await req(`/v1/finds/${DEV}/1/result.json`, { method: "PUT", body: JSON.stringify(result) });
check("PUT result.json", r.status === 200, r.status);
r = await req(`/v1/finds/${DEV}/1/voice.pcm`, { method: "PUT", body: pcm });
check("PUT voice.pcm", r.status === 200, r.status);
r = await req(`/v1/finds/${DEV}/1/voice.pcm`, { method: "PUT", body: pcm.slice(0, 1000) });
check("PUT voice.pcm again (overwrite)", r.status === 200, r.status);
r = await req(`/v1/finds/${DEV}/2/result.json`, { method: "PUT", body: JSON.stringify({ ...result, name: "Nettle", dangerous: true, danger_reason: "It stings" }) });
check("PUT serial 2 result.json", r.status === 200, r.status);

r = await req(`/v1/finds/${DEV}/1/photo.jpg`);
let buf = new Uint8Array(await r.arrayBuffer());
check("GET photo.jpg bytes match", r.status === 200 && r.headers.get("content-type") === "image/jpeg" &&
  buf.length === jpeg.length && buf.every((b, i) => b === jpeg[i]), `${r.status} ${buf.length}`);
r = await req(`/v1/finds/${DEV}/1/photo.jpg`, { headers: { range: "bytes=100-199" } });
buf = new Uint8Array(await r.arrayBuffer());
check("GET photo.jpg range -> 206", r.status === 206 && buf.length === 100 && buf[0] === jpeg[100], `${r.status} ${buf.length}`);
r = await req(`/v1/finds/${DEV}/1/voice.pcm`);
buf = new Uint8Array(await r.arrayBuffer());
check("GET voice.pcm overwritten + content-type", r.status === 200 && buf.length === 1000 &&
  r.headers.get("content-type") === "audio/L16;rate=24000;channels=1", `${r.status} ${buf.length} ${r.headers.get("content-type")}`);
r = await req(`/v1/finds/${DEV}/1/say.pcm`);
check("GET missing kind -> 404", r.status === 404, r.status);

r = await req(`/v1/finds/${DEV}`);
j = await r.json();
check("list: newest first, 2 finds", r.status === 200 && j.finds.length === 2 && j.finds[0].serial === 2 && j.finds[1].serial === 1, JSON.stringify(j).slice(0, 200));
const f1 = j.finds.find((f) => f.serial === 1);
check("list: kinds + parsed result + uploaded", f1 && f1.kinds.join() === "photo.jpg,result.json,voice.pcm" &&
  f1.result?.name === "Ladybug" && !isNaN(Date.parse(f1.uploaded)), JSON.stringify(f1));

// validation
for (const [p, want] of [
  [`/v1/finds/bad.device/1/photo.jpg`, 400], [`/v1/finds/${DEV}/0/photo.jpg`, 400],
  [`/v1/finds/${DEV}/1000000/photo.jpg`, 400], [`/v1/finds/${DEV}/1/evil.exe`, 400],
]) {
  r = await req(p, { method: "PUT", body: "x" });
  check(`PUT ${p} -> ${want}`, r.status === want, r.status);
}
r = await req(`/v1/finds/${DEV}/3/result.json`, { method: "PUT", body: "{not json" });
check("PUT invalid result.json -> 400", r.status === 400, r.status);
r = await req(`/v1/finds/${DEV}/3/photo.jpg`, { method: "PUT", body: new Uint8Array(2 * 1024 * 1024 + 1) });
check("PUT > 2 MB -> 413", r.status === 413, r.status);
r = await fetch(BASE + `/v1/finds/${DEV}/1/photo.jpg`);
check("GET object without token -> 401", r.status === 401, r.status);

// gallery
r = await fetch(BASE + `/view/${DEV}`);
check("gallery without k -> 403", r.status === 403, r.status);
r = await fetch(BASE + `/view/${DEV}?k=wrong`);
check("gallery wrong k -> 403", r.status === 403, r.status);
r = await fetch(BASE + `/view/${DEV}/1/photo.jpg?k=wrong`);
check("gallery photo wrong k -> 403", r.status === 403, r.status);
if (VIEW_KEY) {
  r = await fetch(BASE + `/view/${DEV}?k=${encodeURIComponent(VIEW_KEY)}`);
  const html = await r.text();
  check("gallery page renders", r.status === 200 && html.includes("Ladybug") && html.includes("Careful!") &&
    html.includes("Say it:") && html.includes("#F6EEDC"), r.status);
  r = await fetch(BASE + `/view/${DEV}/1/photo.jpg?k=${encodeURIComponent(VIEW_KEY)}`);
  buf = new Uint8Array(await r.arrayBuffer());
  check("gallery photo served", r.status === 200 && buf.length === jpeg.length, r.status);
}

// cleanup
for (const s of [1, 2, 3]) {
  r = await req(`/v1/finds/${DEV}/${s}`, { method: "DELETE" });
  check(`DELETE serial ${s}`, r.status === 200 && (await r.json()).ok === true, r.status);
}
r = await req(`/v1/finds/${DEV}/1/photo.jpg`);
check("GET after delete -> 404", r.status === 404, r.status);
r = await req(`/v1/finds/${DEV}`);
check("list empty after delete", (await r.json()).finds.length === 0);

console.log(`\n${pass} passed, ${fail} failed (${Date.now() - t0} ms) against ${BASE}`);
process.exit(fail ? 1 : 0);
