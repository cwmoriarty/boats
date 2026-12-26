// SailSight NOAA ENC Edge Tile Cache Worker
// Proxies public-domain NOAA MaritimeChartService WMS tiles through
// Cloudflare's Edge Cache API so 10,000+ concurrent sailors share cached tiles
// in ~25 ms instead of hammering NOAA's ArcGIS MapServer directly.

const NOAA_WMS_BASE =
  'https://gis.charttools.noaa.gov/arcgis/rest/services/MCS/NOAAChartDisplay/MapServer/exts/MaritimeChartService/WMSServer';
const ALLOWED_SIZES = new Set(['256', '512']);
const MAX_MERC = 20037508.34;
const PNG_MAGIC = [0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a];

function allowedOrigin(origin) {
  if (!origin) return 'https://boatrace.cwmoriarty.com';
  if (
    origin === 'https://boatrace.cwmoriarty.com' ||
    origin.startsWith('http://localhost:') ||
    origin.startsWith('http://127.0.0.1:')
  ) {
    return origin;
  }
  return '';
}

function normalizeBbox(raw) {
  if (!raw || typeof raw !== 'string') return null;
  const parts = raw.split(',');
  if (parts.length !== 4) return null;
  const nums = parts.map(Number);
  if (!nums.every((n) => Number.isFinite(n) && Math.abs(n) <= MAX_MERC)) return null;
  const [x0, y0, x1, y1] = nums;
  if (x1 <= x0 || y1 <= y0) return null;
  // Snap to 10 m grid so nearby boats share the exact same edge cache key
  const snap = (v) => (Math.round(v / 10) * 10).toFixed(0);
  return `${snap(x0)},${snap(y0)},${snap(x1)},${snap(y1)}`;
}

function isPng(buf) {
  if (!buf || buf.byteLength < 64) return false;
  const u8 = new Uint8Array(buf, 0, 8);
  for (let i = 0; i < 8; i++) {
    if (u8[i] !== PNG_MAGIC[i]) return false;
  }
  return true;
}

export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);
    const origin = allowedOrigin(request.headers.get('Origin') || '');

    if (request.method === 'OPTIONS') {
      return new Response(null, {
        status: 204,
        headers: {
          'Access-Control-Allow-Origin': origin || 'https://boatrace.cwmoriarty.com',
          'Access-Control-Allow-Methods': 'GET, HEAD, OPTIONS',
          'Access-Control-Max-Age': '86400',
          Vary: 'Origin',
        },
      });
    }

    if (request.method !== 'GET' && request.method !== 'HEAD') {
      return new Response('Method Not Allowed', { status: 405 });
    }

    if (url.pathname === '/health') {
      return Response.json({ ok: true, service: 'sailsight-chart-proxy' });
    }

    if (url.pathname !== '/tile' && url.pathname !== '/api/chart_wms') {
      return new Response('Not Found', { status: 404 });
    }

    const bbox = normalizeBbox(url.searchParams.get('bbox'));
    const w = url.searchParams.get('width') || '512';
    const h = url.searchParams.get('height') || '512';
    if (!bbox || !ALLOWED_SIZES.has(w) || !ALLOWED_SIZES.has(h)) {
      return Response.json({ error: 'invalid bbox or size' }, { status: 400 });
    }

    const cacheKey = new Request(`https://chart-cache.internal/tile?bbox=${bbox}&w=${w}&h=${h}`, {
      method: 'GET',
    });
    const cache = caches.default;
    const hit = await cache.match(cacheKey);
    if (hit) {
      const hdrs = new Headers(hit.headers);
      hdrs.set('X-Cache', 'HIT');
      if (origin) hdrs.set('Access-Control-Allow-Origin', origin);
      hdrs.set('Vary', 'Origin');
      return new Response(request.method === 'HEAD' ? null : hit.body, { status: 200, headers: hdrs });
    }

    const noaaUrl =
      `${NOAA_WMS_BASE}?SERVICE=WMS&VERSION=1.3.0&REQUEST=GetMap&LAYERS=1,2,3,4,5,6,7` +
      `&CRS=EPSG:3857&BBOX=${encodeURIComponent(bbox)}&WIDTH=${w}&HEIGHT=${h}&FORMAT=image/png&TRANSPARENT=FALSE`;

    const t0 = Date.now();
    try {
      const upstream = await fetch(noaaUrl, {
        headers: { 'User-Agent': 'SailSight-EdgeCache/1.0 (+https://boatrace.cwmoriarty.com)' },
        signal: AbortSignal.timeout(8000),
      });
      if (!upstream.ok) {
        console.log(JSON.stringify({ event: 'noaa_upstream_error', status: upstream.status, bbox, ms: Date.now() - t0 }));
        return new Response('Upstream chart error', { status: 502 });
      }
      const buf = await upstream.arrayBuffer();
      if (!isPng(buf)) {
        return new Response('Invalid chart response', { status: 502 });
      }

      const outHeaders = {
        'Content-Type': 'image/png',
        'Cache-Control': 'public, max-age=604800, stale-while-revalidate=86400',
        'Access-Control-Allow-Origin': origin || 'https://boatrace.cwmoriarty.com',
        Vary: 'Origin',
        'X-Cache': 'MISS',
      };
      const cacheResp = new Response(buf, { status: 200, headers: outHeaders });
      ctx.waitUntil(cache.put(cacheKey, cacheResp.clone()));
      console.log(JSON.stringify({ event: 'tile_cached', bbox, bytes: buf.byteLength, ms: Date.now() - t0 }));
      return new Response(request.method === 'HEAD' ? null : buf, { status: 200, headers: outHeaders });
    } catch (err) {
      console.log(JSON.stringify({ event: 'noaa_fetch_exception', error: String(err), bbox, ms: Date.now() - t0 }));
      return new Response('Upstream timeout', { status: 504 });
    }
  },
};
