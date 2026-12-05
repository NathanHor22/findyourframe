# findyourframe cloud

Cloudflare Worker + R2 (`findyourframe-media`, binding `MEDIA`) that stores every find
(photo, thumb, result, voice) for the camera. See `src/index.ts` for the `/v1` API and the
`/view/{device}?k=…` gallery.

Local: put `DEVICE_TOKEN=…` and `VIEW_KEY=…` in `.dev.vars` (git-ignored), then
`npx wrangler dev --local` and
`FYF_BASE=http://127.0.0.1:8787 FYF_TOKEN=… FYF_VIEW_KEY=… node test.mjs`.

Deploy (needs `CLOUDFLARE_API_TOKEN` + `CLOUDFLARE_ACCOUNT_ID` in the env):

```sh
npx wrangler r2 bucket create findyourframe-media   # once
npx wrangler deploy
printf %s "$DEVICE_TOKEN" | npx wrangler secret put DEVICE_TOKEN
printf %s "$VIEW_KEY"     | npx wrangler secret put VIEW_KEY
```
