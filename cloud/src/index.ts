// findyourframe cloud backend: Cloudflare Worker + R2.
// Dependency-free: the few R2 types we use are declared below.

interface R2Range { offset?: number; length?: number; suffix?: number }
interface R2Object {
  key: string;
  size: number;
  etag: string;
  httpEtag: string;
  uploaded: Date;
  range?: R2Range;
  customMetadata?: Record<string, string>;
  writeHttpMetadata(headers: Headers): void;
}
interface R2ObjectBody extends R2Object {
  body: ReadableStream;
  text(): Promise<string>;
}
interface R2Objects {
  objects: R2Object[];
  truncated: boolean;
  cursor?: string;
}
interface R2Bucket {
  get(key: string, opts?: { range?: Headers; onlyIf?: Headers }): Promise<R2Object | R2ObjectBody | null>;
  put(
    key: string,
    value: ReadableStream | ArrayBuffer | string,
    opts?: { httpMetadata?: { contentType?: string }; customMetadata?: Record<string, string> },
  ): Promise<R2Object | null>;
  delete(keys: string | string[]): Promise<void>;
  list(opts: { prefix?: string; cursor?: string; limit?: number; include?: string[] }): Promise<R2Objects>;
}

export interface Env {
  MEDIA: R2Bucket;
  DEVICE_TOKEN: string;
  VIEW_KEY: string;
}

const MAX_BODY = 2 * 1024 * 1024;
const MAX_LIST = 200;
// R2 custom metadata is capped at 2 KiB; small result.json files are mirrored
// there so the list endpoint never needs a GET per find.
const META_RESULT_MAX = 1800;

const KINDS: Record<string, string> = {
  "photo.jpg": "image/jpeg",
  "thumb.rgb565": "application/octet-stream",
  "result.json": "application/json",
  "voice.pcm": "audio/L16;rate=24000;channels=1",
  "say.pcm": "audio/L16;rate=24000;channels=1",
};

const DEVICE_RE = /^[A-Za-z0-9_-]{1,40}$/;
const SERIAL_RE = /^[1-9][0-9]{0,5}$/;

function json(body: unknown, status = 200): Response {
  return new Response(JSON.stringify(body), {
    status,
    headers: { "content-type": "application/json", "cache-control": "no-store" },
  });
}
const err = (status: number, error: string) => json({ ok: false, error }, status);

function safeEqual(a: string, b: string): boolean {
  if (!a || !b || a.length !== b.length) return false;
  let diff = 0;
  for (let i = 0; i < a.length; i++) diff |= a.charCodeAt(i) ^ b.charCodeAt(i);
  return diff === 0;
}

const pad = (serial: number) => String(serial).padStart(6, "0");
const keyOf = (device: string, serial: number, kind: string) => `${device}/${pad(serial)}/${kind}`;

function parseSerial(s: string): number | null {
  return SERIAL_RE.test(s) ? Number(s) : null;
}

// Read a body without Content-Length, aborting once it exceeds the cap.
async function readCapped(body: ReadableStream): Promise<ArrayBuffer | null> {
  const reader = body.getReader();
  const chunks: Uint8Array[] = [];
  let total = 0;
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    total += value.byteLength;
    if (total > MAX_BODY) {
      await reader.cancel();
      return null;
    }
    chunks.push(value);
  }
  const out = new Uint8Array(total);
  let off = 0;
  for (const c of chunks) { out.set(c, off); off += c.byteLength; }
  return out.buffer;
}

async function putFind(req: Request, env: Env, device: string, serial: number, kind: string): Promise<Response> {
  const contentType = KINDS[kind];
  const key = keyOf(device, serial, kind);
  if (!req.body) return err(400, "empty body");
  const lenHeader = req.headers.get("content-length");
  const len = lenHeader === null ? null : Number(lenHeader);
  if (len !== null && (!Number.isFinite(len) || len < 0)) return err(400, "bad content-length");
  if (len !== null && len > MAX_BODY) return err(413, "body too large (max 2 MB)");
  if (len === 0) return err(400, "empty body");

  const customMetadata: Record<string, string> = {};
  let value: ReadableStream | ArrayBuffer;

  if (kind === "result.json" || len === null) {
    const buf = await readCapped(req.body);
    if (buf === null) return err(413, "body too large (max 2 MB)");
    if (buf.byteLength === 0) return err(400, "empty body");
    if (kind === "result.json") {
      const text = new TextDecoder().decode(buf);
      let parsed: unknown;
      try { parsed = JSON.parse(text); } catch { return err(400, "result.json is not valid JSON"); }
      if (!parsed || typeof parsed !== "object" || Array.isArray(parsed)) return err(400, "result.json must be an object");
      const compact = JSON.stringify(parsed);
      if (new TextEncoder().encode(compact).byteLength <= META_RESULT_MAX) customMetadata.r = compact;
    }
    value = buf;
  } else {
    value = req.body; // known length: stream straight into R2
  }

  await env.MEDIA.put(key, value, { httpMetadata: { contentType }, customMetadata });
  return json({ ok: true, key });
}

async function getObject(req: Request, env: Env, key: string, publicView = false): Promise<Response> {
  const obj = await env.MEDIA.get(key, { range: req.headers, onlyIf: req.headers });
  if (obj === null) return err(404, "not found");
  const headers = new Headers();
  obj.writeHttpMetadata(headers);
  headers.set("etag", obj.httpEtag);
  headers.set("accept-ranges", "bytes");
  headers.set("cache-control", publicView ? "private, max-age=86400" : "no-store");
  if (!("body" in obj)) return new Response(null, { status: 304, headers });

  let status = 200;
  let length = obj.size;
  const r = obj.range;
  if (req.headers.has("range") && r) {
    let start: number, end: number;
    if (r.suffix !== undefined) {
      start = Math.max(0, obj.size - r.suffix);
      end = obj.size - 1;
    } else {
      start = r.offset ?? 0;
      end = r.length !== undefined ? start + r.length - 1 : obj.size - 1;
    }
    if (start > 0 || end < obj.size - 1) {
      status = 206;
      length = end - start + 1;
      headers.set("content-range", `bytes ${start}-${end}/${obj.size}`);
    }
  }
  headers.set("content-length", String(length));
  return new Response(obj.body, { status, headers });
}

interface FindEntry { serial: number; kinds: string[]; result: unknown; uploaded: string }

async function listFinds(env: Env, device: string): Promise<FindEntry[]> {
  const bySerial = new Map<number, { kinds: string[]; result: unknown; resultMissing: boolean; uploaded: number }>();
  let cursor: string | undefined;
  do {
    const page = await env.MEDIA.list({ prefix: `${device}/`, cursor, limit: 1000, include: ["customMetadata"] });
    for (const o of page.objects) {
      const parts = o.key.split("/");
      if (parts.length !== 3 || !(parts[2] in KINDS)) continue;
      const serial = Number(parts[1]);
      if (!Number.isInteger(serial) || serial < 1) continue;
      let e = bySerial.get(serial);
      if (!e) { e = { kinds: [], result: null, resultMissing: false, uploaded: 0 }; bySerial.set(serial, e); }
      e.kinds.push(parts[2]);
      e.uploaded = Math.max(e.uploaded, new Date(o.uploaded).getTime());
      if (parts[2] === "result.json") {
        const m = o.customMetadata?.r;
        if (m) { try { e.result = JSON.parse(m); } catch { e.resultMissing = true; } }
        else e.resultMissing = true;
      }
    }
    cursor = page.truncated ? page.cursor : undefined;
  } while (cursor);

  const newest = [...bySerial.entries()].sort((a, b) => b[0] - a[0]).slice(0, MAX_LIST);
  // Rare fallback: result.json too large for metadata -> fetch in parallel.
  await Promise.all(newest.filter(([, e]) => e.resultMissing).map(async ([serial, e]) => {
    const o = await env.MEDIA.get(keyOf(device, serial, "result.json"));
    if (o && "body" in o) { try { e.result = JSON.parse(await o.text()); } catch { e.result = null; } }
  }));
  return newest.map(([serial, e]) => ({
    serial,
    kinds: e.kinds.sort(),
    result: e.result,
    uploaded: new Date(e.uploaded).toISOString(),
  }));
}

async function handleV1(req: Request, env: Env, segs: string[]): Promise<Response> {
  const auth = req.headers.get("authorization") ?? "";
  const token = auth.startsWith("Bearer ") ? auth.slice(7).trim() : "";
  if (!safeEqual(token, env.DEVICE_TOKEN ?? "")) return err(401, "unauthorized");

  const m = req.method;
  if (segs.length === 1 && segs[0] === "health") {
    return m === "GET" ? json({ ok: true }) : err(405, "method not allowed");
  }
  if (segs[0] !== "finds" || segs.length < 2 || segs.length > 4) return err(404, "not found");

  const device = segs[1];
  if (!DEVICE_RE.test(device)) return err(400, "invalid device id");

  if (segs.length === 2) {
    if (m !== "GET") return err(405, "method not allowed");
    return json({ finds: await listFinds(env, device) });
  }

  const serial = parseSerial(segs[2]);
  if (serial === null) return err(400, "invalid serial (1..999999)");

  if (segs.length === 3) {
    if (m !== "DELETE") return err(405, "method not allowed");
    await env.MEDIA.delete(Object.keys(KINDS).map((k) => keyOf(device, serial, k)));
    return json({ ok: true });
  }

  const kind = segs[3];
  if (!(kind in KINDS)) return err(400, "invalid kind");
  if (m === "PUT") return putFind(req, env, device, serial, kind);
  if (m === "GET") return getObject(req, env, keyOf(device, serial, kind));
  return err(405, "method not allowed");
}

// ---------- read-only gallery ----------

function esc(v: unknown): string {
  return String(v ?? "").replace(/[&<>"']/g, (c) =>
    ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" })[c]!,
  );
}

function galleryHtml(device: string, k: string, finds: FindEntry[]): string {
  const kq = encodeURIComponent(k);
  const cards = finds.map((f) => {
    const r = (f.result && typeof f.result === "object" ? f.result : {}) as Record<string, unknown>;
    const img = f.kinds.includes("photo.jpg")
      ? `<img loading="lazy" src="/view/${esc(device)}/${f.serial}/photo.jpg?k=${esc(kq)}" alt="${esc(r.name ?? "photo")}">`
      : `<div class="noimg">📷</div>`;
    const danger = r.dangerous === true
      ? `<span class="danger" title="${esc(r.danger_reason)}">Careful!</span>` : "";
    const reason = r.dangerous === true && r.danger_reason ? `<p class="reason">${esc(r.danger_reason)}</p>` : "";
    const taken = r.taken ?? f.uploaded;
    return `<article class="card">${img}<div class="body">
<div class="head"><h2>${esc(r.name ?? `Find #${f.serial}`)}</h2>${danger}</div>
${reason}${r.fun_fact ? `<p>${esc(r.fun_fact)}</p>` : ""}
${r.word ? `<p class="word">Say it: <b>${esc(r.word)}</b></p>` : ""}
<time data-t="${esc(taken)}">${esc(taken)}</time></div></article>`;
  }).join("\n");

  return `<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<meta name="robots" content="noindex">
<title>Find Your Frame</title>
<link rel="preconnect" href="https://fonts.googleapis.com"><link rel="preconnect" href="https://fonts.gstatic.com" crossorigin>
<link href="https://fonts.googleapis.com/css2?family=Nunito:wght@400;700;900&display=swap" rel="stylesheet">
<style>
:root{--cream:#F6EEDC;--green:#3F5B33;--yellow:#F2CD74}
*{box-sizing:border-box}
body{margin:0;background:var(--cream);color:var(--green);font-family:Nunito,system-ui,sans-serif}
header{background:var(--green);color:var(--cream);padding:20px 16px;text-align:center}
header h1{margin:0;font-weight:900;font-size:1.8rem}
header p{margin:4px 0 0;color:var(--yellow);font-weight:700}
main{max-width:1100px;margin:0 auto;padding:16px;display:grid;gap:16px;grid-template-columns:repeat(auto-fill,minmax(260px,1fr))}
.card{background:#fff;border-radius:20px;overflow:hidden;border:3px solid var(--green);box-shadow:0 4px 0 var(--green)}
.card img,.noimg{display:block;width:100%;aspect-ratio:4/3;object-fit:cover;background:var(--yellow)}
.noimg{display:grid;place-items:center;font-size:3rem}
.body{padding:12px 16px 16px}
.head{display:flex;align-items:center;gap:8px;justify-content:space-between}
h2{margin:0;font-size:1.3rem;font-weight:900}
p{margin:8px 0;line-height:1.4}
.word{background:var(--yellow);border-radius:12px;padding:6px 10px;display:inline-block}
.danger{background:#D33A2C;color:#fff;font-weight:900;border-radius:999px;padding:4px 10px;font-size:.85rem;white-space:nowrap}
.reason{color:#B02A1E;font-weight:700}
time{display:block;font-size:.85rem;opacity:.75;margin-top:6px}
.empty{grid-column:1/-1;text-align:center;font-size:1.2rem;padding:40px 0}
</style></head><body>
<header><h1>Find Your Frame</h1><p>${finds.length} ${finds.length === 1 ? "find" : "finds"} by ${esc(device)}</p></header>
<main>${cards || `<p class="empty">No finds yet. Go explore! 🔎</p>`}</main>
<script>document.querySelectorAll("time[data-t]").forEach(function(t){var d=new Date(t.dataset.t);if(!isNaN(d))t.textContent=d.toLocaleString([], {dateStyle:"medium",timeStyle:"short"})})</script>
</body></html>`;
}

async function handleView(req: Request, env: Env, segs: string[], url: URL): Promise<Response> {
  const k = url.searchParams.get("k") ?? "";
  if (!safeEqual(k, env.VIEW_KEY ?? "")) return new Response("Forbidden", { status: 403, headers: { "content-type": "text/plain" } });
  if (req.method !== "GET" && req.method !== "HEAD") return err(405, "method not allowed");
  const device = segs[0];
  if (!device || !DEVICE_RE.test(device)) return err(404, "not found");
  if (segs.length === 1) {
    const html = galleryHtml(device, k, await listFinds(env, device));
    return new Response(html, {
      headers: { "content-type": "text/html; charset=utf-8", "cache-control": "no-store", "referrer-policy": "no-referrer" },
    });
  }
  if (segs.length === 3 && segs[2] === "photo.jpg") {
    const serial = parseSerial(segs[1]);
    if (serial === null) return err(404, "not found");
    return getObject(req, env, keyOf(device, serial, "photo.jpg"), true);
  }
  return err(404, "not found");
}

export default {
  async fetch(req: Request, env: Env): Promise<Response> {
    const url = new URL(req.url);
    const segs = url.pathname.split("/").filter(Boolean);
    try {
      if (segs[0] === "v1") return await handleV1(req, env, segs.slice(1));
      if (segs[0] === "view") return await handleView(req, env, segs.slice(1), url);
      return err(404, "not found");
    } catch (e) {
      console.error(e);
      return err(500, "internal error");
    }
  },
};
