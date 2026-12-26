# SailSight NOAA ENC Edge Tile Cache

A Cloudflare Worker that caches public-domain NOAA MaritimeChartService ENC tiles at Cloudflare's edge for 7 days (`~25 ms` cache hits instead of `2-8 s` direct NOAA WMS requests), allowing 10,000+ concurrent sailors on race day without hammering NOAA.

## Deploy

```sh
cd workers/chart-proxy
npx wrangler deploy
```

Attach a custom domain (recommended: `charts.boatrace.cwmoriarty.com` or `boatrace-charts.cwmoriarty.com`) in Cloudflare Workers **Settings → Domains & Routes**, then set `CHART_PROXY_BASE` in `tools/web_preview/sw.js` and `tools/web_preview/shared.js` if using a custom hostname.
