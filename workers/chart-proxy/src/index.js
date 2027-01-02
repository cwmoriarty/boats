// SailSight Production Edge Worker (10,000-user scale):
// 1. NOAA ENC WMS Edge Cache (/tile) — US waters, 7-day edge TTL (~25 ms hits)
// 2. Global OSM + OpenSeaMap Edge Cache (/osm/{z}/{x}/{y}.png, /seamark/{z}/{x}/{y}.png)
// 3. Global Marine Wind Edge Cache (/weather?lat=...&lon=...) — 0.1 deg grid, 15-min edge TTL
// 4. 4-Letter Phone Regatta Rooms (/room/{CODE}/sync) — SQLite Durable Objects w/ 6h auto-cleanup alarm

import { DurableObject } from 'cloudflare:workers';

const NOAA_WMS_BASE =
  'https://gis.charttools.noaa.gov/arcgis/rest/services/MCS/NOAAChartDisplay/MapServer/exts/MaritimeChartService/WMSServer';
const NOAA_TILE_BASE =
  'https://gis.charttools.noaa.gov/arcgis/rest/services/MarineChart_Services/NOAACharts/MapServer/tile';
// 1x1 transparent PNG returned for non-US NOAA tile requests so browser <img> triggers clean onload fallback without 404 console noise
const BLANK_PNG_1X1 = new Uint8Array([
  0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
  0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
  0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4, 0x89, 0x00, 0x00, 0x00,
  0x0a, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0x00, 0x01, 0x00, 0x00,
  0x05, 0x00, 0x01, 0x0d, 0x0a, 0x2d, 0xb4, 0x00, 0x00, 0x00, 0x00, 0x49,
  0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
]);
const ALLOWED_SIZES = new Set(['256', '512']);
const MAX_MERC = 20037508.34;
const PNG_MAGIC = [0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a];
const ROOM_CODE_RE = /^[A-Z0-9]{4,8}$/;
const BOAT_TTL_MS = 5 * 60 * 1000;
const ROOM_IDLE_TTL_MS = 6 * 3600 * 1000;
const MAX_BOATS_PER_ROOM = 64;
const MAX_ROOM_BODY_BYTES = 16384;
const MAX_UPSTREAM_TILE_BYTES = 4 * 1024 * 1024;

const SECURITY_HEADERS = {
  'Strict-Transport-Security': 'max-age=31536000; includeSubDomains; preload',
  'X-Content-Type-Options': 'nosniff',
  'X-Frame-Options': 'DENY',
  'Referrer-Policy': 'strict-origin-when-cross-origin',
  'Permissions-Policy': 'camera=(), microphone=(), geolocation=(self), payment=(), usb=()',
};

// Lightweight isolate-level rate limiter + Cloudflare PoP-wide Rate Limit bindings
const ipBuckets = new Map();
function checkRateLimit(ip, bucket, maxPerMin) {
  const now = Date.now();
  const key = `${bucket}:${ip || 'anon'}`;
  let entry = ipBuckets.get(key);
  if (!entry || now - entry.winStart >= 60000) {
    entry = { winStart: now, count: 0 };
    if (ipBuckets.size > 4096) ipBuckets.clear();
    ipBuckets.set(key, entry);
  }
  entry.count += 1;
  return entry.count <= maxPerMin;
}

async function enforceRateLimit(env, ip, bucket, maxPerMin, kind = 'api') {
  const binding = kind === 'tile' ? env?.TILE_LIMITER : env?.API_LIMITER;
  if (binding) {
    try {
      const { success } = await binding.limit({ key: `${bucket}:${ip || 'anon'}` });
      if (!success) return false;
    } catch {
      // Fall through to isolate limiter if binding unavailable locally
    }
  }
  return checkRateLimit(ip, bucket, maxPerMin);
}

async function readBoundedJson(request, maxBytes) {
  const cl = Number(request.headers.get('content-length') || 0);
  if (Number.isFinite(cl) && cl > maxBytes) {
    return { ok: false, status: 413, error: 'payload too large' };
  }
  if (!request.body) {
    return { ok: true, data: {} };
  }
  const reader = request.body.getReader();
  const chunks = [];
  let total = 0;
  try {
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      if (!value || !value.byteLength) continue;
      total += value.byteLength;
      if (total > maxBytes) {
        await reader.cancel().catch(() => {});
        return { ok: false, status: 413, error: 'payload too large' };
      }
      chunks.push(value);
    }
  } finally {
    reader.releaseLock();
  }
  if (total === 0) return { ok: true, data: {} };
  const merged = new Uint8Array(total);
  let offset = 0;
  for (const c of chunks) {
    merged.set(c, offset);
    offset += c.byteLength;
  }
  try {
    const parsed = JSON.parse(new TextDecoder('utf-8').decode(merged));
    if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) {
      return { ok: false, status: 400, error: 'invalid json' };
    }
    return { ok: true, data: parsed };
  } catch {
    return { ok: false, status: 400, error: 'invalid json' };
  }
}

function allowedOrigin(origin, requestUrl) {
  if (!origin) return 'https://boatrace.cwmoriarty.com';
  if (origin === 'https://boatrace.cwmoriarty.com') {
    return origin;
  }
  const isLocalDev = requestUrl && (requestUrl.hostname === 'localhost' || requestUrl.hostname === '127.0.0.1');
  if (isLocalDev && /^http:\/\/(localhost|127\.0\.0\.1)(:\d+)?$/.test(origin)) {
    return origin;
  }
  return '';
}

function corsHeaders(origin, extra = {}) {
  return Object.assign(
    {},
    SECURITY_HEADERS,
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

function sanitizeCourse(c) {
  if (!c || typeof c !== 'object') return null;
  const cleanPt = (p, fallbackName) => {
    if (!p || typeof p !== 'object') return null;
    const lat = clampNum(p.lat, -90, 90, NaN);
    const lon = clampNum(p.lon, -180, 180, NaN);
    if (!Number.isFinite(lat) || !Number.isFinite(lon)) return null;
    return {
      name: cleanStr(p.name, 24, fallbackName),
      lat: Math.round(lat * 1e6) / 1e6,
      lon: Math.round(lon * 1e6) / 1e6,
    };
  };
  const out = {};
  const pin = cleanPt(c.pin, 'Pin End');
  const rc = cleanPt(c.rc, 'RC Boat');
  if (pin) out.pin = pin;
  if (rc) out.rc = rc;
  if (Array.isArray(c.waypoints)) {
    const wps = [];
    for (const wp of c.waypoints.slice(0, 8)) {
      const cp = cleanPt(wp, `Mark ${wps.length + 1}`);
      if (cp) wps.push(cp);
    }
    if (wps.length > 0) {
      out.waypoints = wps;
      out.active_mark_idx = Math.round(clampNum(c.active_mark_idx, 0, wps.length - 1, 0));
    }
  }
  return Object.keys(out).length > 0 ? out : null;
}

export class RegattaRoom extends DurableObject {
  hasTables() {
    const row = this.ctx.storage.sql
      .exec("SELECT COUNT(*) AS n FROM sqlite_master WHERE type = 'table' AND name IN ('boats', 'room_meta')")
      .one();
    return Boolean(row && Number(row.n) === 2);
  }

  ensureSchema() {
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
  }

  async alarm() {
    if (!this.hasTables()) {
      await this.ctx.storage.deleteAll();
      return;
    }
    const now = Date.now();
    this.ctx.storage.sql.exec('DELETE FROM boats WHERE updated_ms <= ?', now - BOAT_TTL_MS);
    this.ctx.storage.sql.exec('DELETE FROM room_meta WHERE updated_ms <= ?', now - ROOM_IDLE_TTL_MS);
    const boatRow = this.ctx.storage.sql.exec('SELECT COUNT(*) AS n FROM boats').one();
    const metaRow = this.ctx.storage.sql.exec('SELECT COUNT(*) AS n FROM room_meta').one();
    const remaining = (boatRow ? Number(boatRow.n) : 0) + (metaRow ? Number(metaRow.n) : 0);
    if (remaining === 0) {
      await this.ctx.storage.deleteAll();
    } else {
      await this.ctx.storage.setAlarm(now + ROOM_IDLE_TTL_MS);
    }
  }

  async syncBoat(payload) {
    const now = Date.now();
    const cutoff = now - BOAT_TTL_MS;
    const hasBoatWrite = Boolean(payload && payload.boat && typeof payload.boat === 'object');
    const hasCourseWrite = Boolean(payload && payload.course && typeof payload.course === 'object');
    const hasGunWrite = Boolean(
      payload &&
      (typeof payload.gun_epoch_ms === 'number' ||
        (typeof payload.gun_epoch_ms === 'string' && payload.gun_epoch_ms.trim() !== '')) &&
      Number.isFinite(Number(payload.gun_epoch_ms))
    );

    if (!hasBoatWrite && !hasCourseWrite && !hasGunWrite && !this.hasTables()) {
      return {
        ok: true,
        server_ms: now,
        boats: [],
        course: null,
        course_updated_ms: 0,
        gun_epoch_ms: null,
        gun_updated_ms: 0,
      };
    }

    this.ensureSchema();
    this.ctx.storage.sql.exec('DELETE FROM boats WHERE updated_ms <= ?', cutoff);

    if (hasBoatWrite) {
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
      const cleanCourse = sanitizeCourse(payload.course);
      if (cleanCourse) {
        const serialized = JSON.stringify(cleanCourse);
        if (serialized.length <= 4096) {
          this.ctx.storage.sql.exec(
            `INSERT INTO room_meta (k, v, updated_ms) VALUES ('course', ?, ?)
             ON CONFLICT(k) DO UPDATE SET v=excluded.v, updated_ms=excluded.updated_ms`,
            serialized, now
          );
        }
      }
    }

    if (hasGunWrite) {
      const gunMs = Math.round(Number(payload.gun_epoch_ms));
      if (gunMs === 0 || Math.abs(gunMs - now) <= 6 * 3600 * 1000) {
        this.ctx.storage.sql.exec(
          `INSERT INTO room_meta (k, v, updated_ms) VALUES ('gun_epoch_ms', ?, ?)
           ON CONFLICT(k) DO UPDATE SET v=excluded.v, updated_ms=excluded.updated_ms`,
          String(gunMs), now
        );
      }
    }

    const boats = this.ctx.storage.sql
      .exec('SELECT id, mmsi, name, sail_no, model, phrf, lat, lon, sog, cog, heading, updated_ms FROM boats ORDER BY updated_ms DESC')
      .toArray();
    const metaRows = this.ctx.storage.sql.exec('SELECT k, v, updated_ms FROM room_meta').toArray();
    let course = null;
    let courseUpdatedMs = 0;
    let gunEpochMs = null;
    let gunUpdatedMs = 0;
    let activeMetaCount = 0;
    for (const row of metaRows) {
      if (now - Number(row.updated_ms) > ROOM_IDLE_TTL_MS) continue;
      activeMetaCount++;
      if (row.k === 'course') {
        try {
          course = JSON.parse(row.v);
          courseUpdatedMs = Number(row.updated_ms) || 0;
        } catch (e) {}
      } else if (row.k === 'gun_epoch_ms') {
        const g = Number(row.v);
        if (Number.isFinite(g) && g > 0) {
          gunEpochMs = g;
          gunUpdatedMs = Number(row.updated_ms) || 0;
        }
      }
    }

    // Schedule/refresh 6-hour automatic cleanup alarm only for rooms holding active state
    if (boats.length > 0 || activeMetaCount > 0) {
      await this.ctx.storage.setAlarm(now + ROOM_IDLE_TTL_MS);
    }

    return {
      ok: true,
      server_ms: now,
      boats,
      course,
      course_updated_ms: courseUpdatedMs,
      gun_epoch_ms: gunEpochMs,
      gun_updated_ms: gunUpdatedMs,
    };
  }
}

async function handleWeather(request, ctx, origin, url) {
  const latParam = url.searchParams.get('lat');
  const lonParam = url.searchParams.get('lon');
  if (latParam === null || lonParam === null || latParam.trim() === '' || lonParam.trim() === '') {
    return Response.json({ error: 'invalid lat/lon' }, { status: 400, headers: corsHeaders(origin) });
  }
  const latRaw = Number(latParam);
  const lonRaw = Number(lonParam);
  if (!Number.isFinite(latRaw) || !Number.isFinite(lonRaw) ||
      latRaw < -85 || latRaw > 85 || lonRaw < -180 || lonRaw > 180) {
    return Response.json({ error: 'invalid lat/lon' }, { status: 400, headers: corsHeaders(origin) });
  }
  // Snap to 0.1 deg (~6 nm) grid so an entire harbor shares 1 cached forecast every 15 minutes
  const lat = (Math.round(latRaw * 10) / 10).toFixed(1);
  const lon = (Math.round(lonRaw * 10) / 10).toFixed(1);
  const cacheKey = new Request(`https://chart-cache.internal/weather?lat=${lat}&lon=${lon}`, { method: 'GET' });
  const cache = caches.default;
  const hit = await cache.match(cacheKey);
  if (hit) {
    const hdrs = new Headers(hit.headers);
    for (const [k, v] of Object.entries(SECURITY_HEADERS)) hdrs.set(k, v);
    hdrs.set('X-Cache', 'HIT');
    if (origin) hdrs.set('Access-Control-Allow-Origin', origin);
    hdrs.set('Vary', 'Origin');
    return new Response(hit.body, { status: 200, headers: hdrs });
  }

  const omUrl =
    `https://api.open-meteo.com/v1/forecast?latitude=${lat}&longitude=${lon}` +
    '&current=wind_speed_10m,wind_direction_10m,wind_gusts_10m&wind_speed_unit=kn';
  try {
    const upstream = await fetch(omUrl, {
      headers: { 'User-Agent': 'SailSight-EdgeCache/1.0 (+https://boatrace.cwmoriarty.com)' },
      signal: AbortSignal.timeout(5000),
    });
    if (!upstream.ok) {
      return Response.json({ ok: false, error: 'weather upstream error' }, { status: 502, headers: corsHeaders(origin) });
    }
    const data = await upstream.json();
    const cur = data && data.current;
    if (!cur || !Number.isFinite(Number(cur.wind_direction_10m)) || !Number.isFinite(Number(cur.wind_speed_10m))) {
      return Response.json({ ok: false, error: 'missing wind data' }, { status: 502, headers: corsHeaders(origin) });
    }
    const payload = {
      ok: true,
      grid_lat: Number(lat),
      grid_lon: Number(lon),
      twd: Math.round(((Number(cur.wind_direction_10m) % 360) + 360) % 360),
      tws: Math.round(Math.max(0, Number(cur.wind_speed_10m)) * 10) / 10,
      gust: Number.isFinite(Number(cur.wind_gusts_10m)) ? Math.round(Number(cur.wind_gusts_10m) * 10) / 10 : null,
      source: 'Open-Meteo (CC-BY-4.0)',
      fetched_ms: Date.now(),
    };
    const outHeaders = corsHeaders(origin, {
      'Content-Type': 'application/json',
      'Cache-Control': 'public, max-age=900, stale-while-revalidate=300',
      'X-Cache': 'MISS',
    });
    const resp = new Response(JSON.stringify(payload), { status: 200, headers: outHeaders });
    ctx.waitUntil(cache.put(cacheKey, resp.clone()));
    return resp;
  } catch (err) {
    return Response.json({ ok: false, error: 'weather timeout' }, { status: 504, headers: corsHeaders(origin) });
  }
}

async function handleSlippyTile(request, ctx, origin, kind, zStr, xStr, yStr) {
  const z = Number(zStr), x = Number(xStr), y = Number(yStr);
  const maxCoord = (1 << z) - 1;
  const minZ = kind === 'seamark' ? 6 : (kind === 'noaa' ? 4 : 3);
  const maxZ = kind === 'noaa' ? 16 : 17;
  if (!Number.isInteger(z) || !Number.isInteger(x) || !Number.isInteger(y) ||
      z < minZ || z > maxZ || x < 0 || y < 0 || x > maxCoord || y > maxCoord) {
    return new Response('Invalid tile coords', { status: 400, headers: corsHeaders(origin) });
  }

  const cacheKey = new Request(`https://chart-cache.internal/${kind}/${z}/${x}/${y}.png`, { method: 'GET' });
  const cache = caches.default;
  const hit = await cache.match(cacheKey);
  if (hit) {
    const hdrs = new Headers(hit.headers);
    for (const [k, v] of Object.entries(SECURITY_HEADERS)) hdrs.set(k, v);
    hdrs.set('X-Cache', 'HIT');
    if (origin) hdrs.set('Access-Control-Allow-Origin', origin);
    hdrs.set('Vary', 'Origin');
    return new Response(request.method === 'HEAD' ? null : hit.body, { status: hit.status, headers: hdrs });
  }

  // NOAA NOAACharts MapServer LOD 0 corresponds to standard Web Mercator z=2 (level = z - 2)
  const upstreamUrl = kind === 'noaa'
    ? `${NOAA_TILE_BASE}/${z - 2}/${y}/${x}`
    : kind === 'seamark'
      ? `https://tiles.openseamap.org/seamark/${z}/${x}/${y}.png`
      : `https://tile.openstreetmap.org/${z}/${x}/${y}.png`;

  try {
    const upstream = await fetch(upstreamUrl, {
      headers: { 'User-Agent': 'SailSight-EdgeCache/1.0 (+https://boatrace.cwmoriarty.com)' },
      signal: AbortSignal.timeout(10000),
    });
    if (upstream.status === 404) {
      if (kind === 'noaa') {
        const blankHeaders = corsHeaders(origin, {
          'Content-Type': 'image/png',
          'Cache-Control': 'public, max-age=86400',
          'X-Cache': 'MISS-NON-US',
        });
        const blankResp = new Response(BLANK_PNG_1X1, { status: 200, headers: blankHeaders });
        ctx.waitUntil(cache.put(cacheKey, blankResp.clone()));
        return new Response(request.method === 'HEAD' ? null : BLANK_PNG_1X1, { status: 200, headers: blankHeaders });
      }
      return new Response(null, { status: 204, headers: corsHeaders(origin, { 'Cache-Control': 'public, max-age=86400' }) });
    }
    if (!upstream.ok) {
      return new Response('Upstream tile error', { status: 502, headers: corsHeaders(origin) });
    }
    const cl = Number(upstream.headers.get('content-length') || 0);
    if (Number.isFinite(cl) && cl > MAX_UPSTREAM_TILE_BYTES) {
      await upstream.body?.cancel().catch(() => {});
      return new Response('Upstream tile too large', { status: 502, headers: corsHeaders(origin) });
    }
    const buf = await upstream.arrayBuffer();
    if (buf.byteLength > MAX_UPSTREAM_TILE_BYTES) {
      return new Response('Upstream tile too large', { status: 502, headers: corsHeaders(origin) });
    }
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
    const reqOrigin = request.headers.get('Origin') || '';
    const origin = allowedOrigin(reqOrigin, url);
    const clientIp = request.headers.get('CF-Connecting-IP') || '';

    if (request.method === 'OPTIONS') {
      if (reqOrigin && !origin) {
        return new Response('Origin not allowed', { status: 403, headers: corsHeaders('') });
      }
      return new Response(null, {
        status: 204,
        headers: corsHeaders(origin, { 'Access-Control-Max-Age': '86400' }),
      });
    }

    if (url.pathname === '/health') {
      return Response.json(
        { ok: true, service: 'sailsight-edge', features: ['noaa-tile', 'osm-seamark', 'weather', 'regatta-rooms'] },
        { headers: corsHeaders(origin, { 'Cache-Control': 'no-store' }) }
      );
    }

    if (reqOrigin && !origin) {
      return Response.json({ error: 'origin not allowed' }, { status: 403, headers: corsHeaders('') });
    }

    if (url.pathname === '/weather' && request.method === 'GET') {
      if (!(await enforceRateLimit(env, clientIp, 'wx', 30, 'api'))) {
        return Response.json({ error: 'rate limit exceeded' }, { status: 429, headers: corsHeaders(origin, { 'Retry-After': '60' }) });
      }
      return handleWeather(request, ctx, origin, url);
    }

    const roomMatch = url.pathname.match(/^\/room\/([A-Za-z0-9]{4,8})\/sync$/);
    if (roomMatch && (request.method === 'POST' || request.method === 'GET')) {
      if (!(await enforceRateLimit(env, clientIp, 'room', 90, 'api'))) {
        return Response.json({ error: 'rate limit exceeded' }, { status: 429, headers: corsHeaders(origin, { 'Retry-After': '60' }) });
      }
      const code = roomMatch[1].toUpperCase();
      if (!ROOM_CODE_RE.test(code)) {
        return Response.json({ error: 'invalid room code' }, { status: 400, headers: corsHeaders(origin) });
      }
      let body = {};
      if (request.method === 'POST') {
        const parsed = await readBoundedJson(request, MAX_ROOM_BODY_BYTES);
        if (!parsed.ok) {
          return Response.json({ error: parsed.error }, { status: parsed.status, headers: corsHeaders(origin) });
        }
        body = parsed.data;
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

    const slippyMatch = url.pathname.match(/^\/(noaa|osm|seamark)\/(\d+)\/(\d+)\/(\d+)\.png$/);
    if (slippyMatch) {
      const cap = slippyMatch[1] === 'noaa' ? 420 : 180;
      if (!(await enforceRateLimit(env, clientIp, slippyMatch[1] === 'noaa' ? 'noaa_tile' : 'slippy', cap, 'tile'))) {
        return new Response('Rate limit exceeded', { status: 429, headers: corsHeaders(origin, { 'Retry-After': '60' }) });
      }
      return handleSlippyTile(request, ctx, origin, slippyMatch[1], slippyMatch[2], slippyMatch[3], slippyMatch[4]);
    }

    if (url.pathname !== '/tile' && url.pathname !== '/api/chart_wms') {
      return new Response('Not Found', { status: 404, headers: corsHeaders(origin) });
    }

    if (!(await enforceRateLimit(env, clientIp, 'noaa', 120, 'tile'))) {
      return new Response('Rate limit exceeded', { status: 429, headers: corsHeaders(origin, { 'Retry-After': '60' }) });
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
      for (const [k, v] of Object.entries(SECURITY_HEADERS)) hdrs.set(k, v);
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
      const cl = Number(upstream.headers.get('content-length') || 0);
      if (Number.isFinite(cl) && cl > MAX_UPSTREAM_TILE_BYTES) {
        await upstream.body?.cancel().catch(() => {});
        return new Response('Upstream chart too large', { status: 502, headers: corsHeaders(origin) });
      }
      const buf = await upstream.arrayBuffer();
      if (buf.byteLength > MAX_UPSTREAM_TILE_BYTES) {
        return new Response('Upstream chart too large', { status: 502, headers: corsHeaders(origin) });
      }
      if (!isPng(buf)) {
        return new Response('Invalid chart response', { status: 502, headers: corsHeaders(origin) });
      }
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
