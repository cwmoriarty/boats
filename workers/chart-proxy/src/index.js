// SailSight Edge Worker:
// 1. NOAA ENC WMS Edge Cache (/tile) — US waters, 7-day edge TTL (~25 ms hits)
// 2. Global OSM + OpenSeaMap Edge Cache (/osm/{z}/{x}/{y}.png, /seamark/{z}/{x}/{y}.png)
// 3. 4-Letter Phone Regatta Rooms (/room/{CODE}/sync) via SQLite-backed Durable Objects

import { DurableObject } from 'cloudflare:workers';

const NOAA_WMS_BASE =
  'https://gis.charttools.noaa.gov/arcgis/rest/services/MCS/NOAAChartDisplay/MapServer/exts/MaritimeChartService/WMSServer';
const ALLOWED_SIZES = new Set(['256', '512']);
const MAX_MERC = 20037508.34;
const PNG_MAGIC = [0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a];
const ROOM_CODE_RE = /^[A-Z0-9]{4,8}$/;
const BOAT_TTL_MS = 5 * 60 * 1000;
const MAX_BOATS_PER_ROOM = 64;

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

function corsHeaders(origin, extra = {}) {
  return Object.assign(
    {
      'Access-Control-Allow-Origin': origin || 'https://boatrace.cwmoriarty.com',
      'Access-Control-Allow-Methods': 'GET, POST, HEAD, OPTIONS',
      'Access-Control-Allow-Headers': 'Content-Type',
      Vary: 'Origin',
    },
    extra
  );
}

function normalizeBbox(raw) {
  if (!raw || typeof raw !== 'string') return null;
  const parts = raw.split(',');
  if (parts.length !== 4) return null;
  const nums = parts.map(Number);
  if (!nums.every((n) => Number.isFinite(n) && Math.abs(n) <= MAX_MERC)) return null;
  const [x0, y0, x1, y1] = nums;
  if (x1 <= x0 || y1 <= y0) return null;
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

function clampNum(v, lo, hi, fallback) {
  const n = Number(v);
  if (!Number.isFinite(n)) return fallback;
  return Math.max(lo, Math.min(hi, n));
}

function cleanStr(v, maxLen, fallback = '') {
  if (typeof v !== 'string') return fallback;
  return v.replace(/[\x00-\x1f<>]/g, '').trim().slice(0, maxLen) || fallback;
}

export class RegattaRoom extends DurableObject {
  constructor(ctx, env) {
    super(ctx, env);
    ctx.blockConcurrencyWhile(async () => {
      this.ctx.storage.sql.exec(`
        CREATE TABLE IF NOT EXISTS boats (
          id TEXT PRIMARY KEY,
          mmsi INTEGER NOT NULL,
          name TEXT NOT NULL,
          sail_no TEXT NOT NULL,
          model TEXT NOT NULL,
          phrf INTEGER NOT NULL,
          lat REAL NOT NULL,
          lon REAL NOT NULL,
          sog REAL NOT NULL,
          cog REAL NOT NULL,
          heading REAL NOT NULL,
          updated_ms INTEGER NOT NULL
        )
      `);
      this.ctx.storage.sql.exec(`
        CREATE TABLE IF NOT EXISTS room_meta (
          k TEXT PRIMARY KEY,
          v TEXT NOT NULL,
          updated_ms INTEGER NOT NULL
        )
      `);
    });
  }

  async syncBoat(payload) {
    const now = Date.now();
    const cutoff = now - BOAT_TTL_MS;
    this.ctx.storage.sql.exec('DELETE FROM boats WHERE updated_ms < ?', cutoff);

    if (payload && payload.boat && typeof payload.boat === 'object') {
      const b = payload.boat;
      const lat = clampNum(b.lat, -90, 90, NaN);
      const lon = clampNum(b.lon, -180, 180, NaN);
      const id = cleanStr(String(b.id || b.mmsi || ''), 32);
      if (id && Number.isFinite(lat) && Number.isFinite(lon)) {
        const countRow = this.ctx.storage.sql.exec('SELECT COUNT(*) AS n FROM boats WHERE id != ?', id).one();
        if ((countRow ? Number(countRow.n) : 0) < MAX_BOATS_PER_ROOM) {
          const mmsi = Math.round(clampNum(b.mmsi, 1, 999999999, 369000001));
          const name = cleanStr(b.name, 24, 'Boat');
          const sailNo = cleanStr(b.sail_no, 14, '');
          const model = cleanStr(b.model, 20, 'Phone GPS');
          const phrf = Math.round(clampNum(b.phrf, -200, 2000, 108));
          const sog = Math.round(clampNum(b.sog, 0, 60, 0) * 10) / 10;
          const cog = Math.round(((clampNum(b.cog, -360, 720, 0) % 360) + 360) % 360);
          const heading = Math.round(((clampNum(b.heading, -360, 720, cog) % 360) + 360) % 360);
          this.ctx.storage.sql.exec(
            `INSERT INTO boats (id, mmsi, name, sail_no, model, phrf, lat, lon, sog, cog, heading, updated_ms)
             VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
             ON CONFLICT(id) DO UPDATE SET
               mmsi=excluded.mmsi, name=excluded.name, sail_no=excluded.sail_no,
               model=excluded.model, phrf=excluded.phrf, lat=excluded.lat, lon=excluded.lon,
               sog=excluded.sog, cog=excluded.cog, heading=excluded.heading, updated_ms=excluded.updated_ms`,
            id, mmsi, name, sailNo, model, phrf, lat, lon, sog, cog, heading, now
          );
        }
      }
    }

    if (payload && payload.course && typeof payload.course === 'object') {
      const serialized = JSON.stringify(payload.course);
      if (serialized.length <= 4096) {
        this.ctx.storage.sql.exec(
          `INSERT INTO room_meta (k, v, updated_ms) VALUES ('course', ?, ?)
           ON CONFLICT(k) DO UPDATE SET v=excluded.v, updated_ms=excluded.updated_ms`,
          serialized, now
        );
      }
    }

    if (payload && Number.isFinite(Number(payload.gun_epoch_ms))) {
      const gunMs = Math.round(Number(payload.gun_epoch_ms));
      this.ctx.storage.sql.exec(
        `INSERT INTO room_meta (k, v, updated_ms) VALUES ('gun_epoch_ms', ?, ?)
         ON CONFLICT(k) DO UPDATE SET v=excluded.v, updated_ms=excluded.updated_ms`,
        String(gunMs), now
      );
    }

    const boats = this.ctx.storage.sql
      .exec('SELECT id, mmsi, name, sail_no, model, phrf, lat, lon, sog, cog, heading, updated_ms FROM boats ORDER BY updated_ms DESC')
      .toArray();
    const metaRows = this.ctx.storage.sql.exec('SELECT k, v, updated_ms FROM room_meta').toArray();
    let course = null;
    let gunEpochMs = null;
    for (const row of metaRows) {
      if (now - Number(row.updated_ms) > 6 * 3600 * 1000) continue;
      if (row.k === 'course') {
        try { course = JSON.parse(row.v); } catch (e) {}
      } else if (row.k === 'gun_epoch_ms') {
        const g = Number(row.v);
        if (Number.isFinite(g)) gunEpochMs = g;
      }
    }

    return { ok: true, server_ms: now, boats, course, gun_epoch_ms: gunEpochMs };
  }
}

async function handleSlippyTile(request, ctx, origin, kind, zStr, xStr, yStr) {
  const z = Number(zStr), x = Number(xStr), y = Number(yStr);
  const maxCoord = (1 << z) - 1;
  const minZ = kind === 'seamark' ? 6 : 3;
  if (!Number.isInteger(z) || !Number.isInteger(x) || !Number.isInteger(y) ||
      z < minZ || z > 17 || x < 0 || y < 0 || x > maxCoord || y > maxCoord) {
    return new Response('Invalid tile coords', { status: 400, headers: corsHeaders(origin) });
  }

  const cacheKey = new Request(`https://chart-cache.internal/${kind}/${z}/${x}/${y}.png`, { method: 'GET' });
  const cache = caches.default;
  const hit = await cache.match(cacheKey);
  if (hit) {
    const hdrs = new Headers(hit.headers);
    hdrs.set('X-Cache', 'HIT');
    if (origin) hdrs.set('Access-Control-Allow-Origin', origin);
    hdrs.set('Vary', 'Origin');
    return new Response(request.method === 'HEAD' ? null : hit.body, { status: 200, headers: hdrs });
  }

  const upstreamUrl = kind === 'seamark'
    ? `https://tiles.openseamap.org/seamark/${z}/${x}/${y}.png`
    : `https://tile.openstreetmap.org/${z}/${x}/${y}.png`;

  try {
    const upstream = await fetch(upstreamUrl, {
      headers: { 'User-Agent': 'SailSight-EdgeCache/1.0 (+https://boatrace.cwmoriarty.com)' },
      signal: AbortSignal.timeout(6000),
    });
    if (upstream.status === 404) {
      return new Response(null, { status: 204, headers: corsHeaders(origin, { 'Cache-Control': 'public, max-age=86400' }) });
    }
    if (!upstream.ok) {
      return new Response('Upstream tile error', { status: 502, headers: corsHeaders(origin) });
    }
    const buf = await upstream.arrayBuffer();
    if (!isPng(buf)) {
      return new Response(null, { status: 204, headers: corsHeaders(origin) });
    }
    const outHeaders = corsHeaders(origin, {
      'Content-Type': 'image/png',
      'Cache-Control': 'public, max-age=604800, stale-while-revalidate=86400',
      'X-Cache': 'MISS',
    });
    const cacheResp = new Response(buf, { status: 200, headers: outHeaders });
    ctx.waitUntil(cache.put(cacheKey, cacheResp.clone()));
    return new Response(request.method === 'HEAD' ? null : buf, { status: 200, headers: outHeaders });
  } catch (err) {
    return new Response('Upstream timeout', { status: 504, headers: corsHeaders(origin) });
  }
}

export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);
    const origin = allowedOrigin(request.headers.get('Origin') || '');

    if (request.method === 'OPTIONS') {
      return new Response(null, {
        status: 204,
        headers: corsHeaders(origin, { 'Access-Control-Max-Age': '86400' }),
      });
    }

    if (url.pathname === '/health') {
      return Response.json(
        { ok: true, service: 'sailsight-edge', features: ['noaa-tile', 'osm-seamark', 'regatta-rooms'] },
        { headers: corsHeaders(origin) }
      );
    }

    // 4-letter Phone Regatta Room API: POST/GET /room/<CODE>/sync
    const roomMatch = url.pathname.match(/^\/room\/([A-Za-z0-9]{4,8})\/sync$/);
    if (roomMatch && (request.method === 'POST' || request.method === 'GET')) {
      const code = roomMatch[1].toUpperCase();
      if (!ROOM_CODE_RE.test(code)) {
        return Response.json({ error: 'invalid room code' }, { status: 400, headers: corsHeaders(origin) });
      }
      let body = {};
      if (request.method === 'POST') {
        const len = Number(request.headers.get('content-length') || 0);
        if (len > 16384) {
          return Response.json({ error: 'payload too large' }, { status: 413, headers: corsHeaders(origin) });
        }
        try {
          body = await request.json();
        } catch (e) {
          return Response.json({ error: 'invalid json' }, { status: 400, headers: corsHeaders(origin) });
        }
      }
      try {
        const stub = env.REGATTA_ROOMS.get(env.REGATTA_ROOMS.idFromName(code));
        const res = await stub.syncBoat(body);
        return Response.json(res, {
          headers: corsHeaders(origin, { 'Cache-Control': 'no-store' }),
        });
      } catch (err) {
        console.log(JSON.stringify({ event: 'room_sync_error', code, error: String(err) }));
        return Response.json({ ok: false, error: 'room unavailable' }, { status: 500, headers: corsHeaders(origin) });
      }
    }

    if (request.method !== 'GET' && request.method !== 'HEAD') {
      return new Response('Method Not Allowed', { status: 405, headers: corsHeaders(origin) });
    }

    // Global OSM & OpenSeaMap edge-cached tiles: /osm/{z}/{x}/{y}.png or /seamark/{z}/{x}/{y}.png
    const slippyMatch = url.pathname.match(/^\/(osm|seamark)\/(\d+)\/(\d+)\/(\d+)\.png$/);
    if (slippyMatch) {
      return handleSlippyTile(request, ctx, origin, slippyMatch[1], slippyMatch[2], slippyMatch[3], slippyMatch[4]);
    }

    if (url.pathname !== '/tile' && url.pathname !== '/api/chart_wms') {
      return new Response('Not Found', { status: 404, headers: corsHeaders(origin) });
    }

    const bbox = normalizeBbox(url.searchParams.get('bbox'));
    const w = url.searchParams.get('width') || '512';
    const h = url.searchParams.get('height') || '512';
    if (!bbox || !ALLOWED_SIZES.has(w) || !ALLOWED_SIZES.has(h)) {
      return Response.json({ error: 'invalid bbox or size' }, { status: 400, headers: corsHeaders(origin) });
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
      return new Response(request.method === 'HEAD' ? null : hit.body, { status: hit.status, headers: hdrs });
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
        return new Response('Upstream chart error', { status: 502, headers: corsHeaders(origin) });
      }
      const buf = await upstream.arrayBuffer();
      if (!isPng(buf)) {
        return new Response('Invalid chart response', { status: 502, headers: corsHeaders(origin) });
      }
      // NOAA returns a tiny uniform blank PNG (<= 1600 B) for non-US waters:
      // return 204 so the client immediately renders global OSM + OpenSeaMap tiles.
      if (buf.byteLength <= 1600) {
        const emptyHeaders = corsHeaders(origin, {
          'Cache-Control': 'public, max-age=86400',
          'X-Cache': 'MISS-NON-US',
        });
        const emptyResp = new Response(null, { status: 204, headers: emptyHeaders });
        ctx.waitUntil(cache.put(cacheKey, emptyResp.clone()));
        return emptyResp;
      }

      const outHeaders = corsHeaders(origin, {
        'Content-Type': 'image/png',
        'Cache-Control': 'public, max-age=604800, stale-while-revalidate=86400',
        'X-Cache': 'MISS',
      });
      const cacheResp = new Response(buf, { status: 200, headers: outHeaders });
      ctx.waitUntil(cache.put(cacheKey, cacheResp.clone()));
      console.log(JSON.stringify({ event: 'tile_cached', bbox, bytes: buf.byteLength, ms: Date.now() - t0 }));
      return new Response(request.method === 'HEAD' ? null : buf, { status: 200, headers: outHeaders });
    } catch (err) {
      console.log(JSON.stringify({ event: 'noaa_fetch_exception', error: String(err), bbox, ms: Date.now() - t0 }));
      return new Response('Upstream timeout', { status: 504, headers: corsHeaders(origin) });
    }
  },
};
