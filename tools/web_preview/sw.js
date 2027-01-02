// SailSight Service Worker (PWA Offline Shell + Bounded LRU Nautical Chart Tile Cache)
const CACHE_NAME = 'sailsight-shell-v16';
const CHART_CACHE = 'sailsight-charts-v5';
const MAX_CHART_TILES = 240;
const CHART_EDGE_ORIGIN = 'https://boatrace-charts.cwmoriarty.com';
const APP_SHELL = [
  '/',
  '/index.html',
  '/phone.html',
  '/phone/',
  '/legal.html',
  '/shared.js',
  '/manifest.json',
  '/icon.svg'
];
const APP_SHELL_PATHS = new Set(APP_SHELL);

self.addEventListener('install', (event) => {
  event.waitUntil(
    caches.open(CACHE_NAME).then(async (cache) => {
      await Promise.allSettled(APP_SHELL.map((url) => cache.add(url)));
    }).then(() => self.skipWaiting())
  );
});

self.addEventListener('activate', (event) => {
  event.waitUntil(
    caches.keys().then((keys) => {
      return Promise.all(
        keys.filter((key) => key !== CACHE_NAME && key !== CHART_CACHE).map((key) => caches.delete(key))
      );
    }).then(() => self.clients.claim())
  );
});

async function trimChartCache(cache) {
  try {
    const keys = await cache.keys();
    if (keys.length > MAX_CHART_TILES) {
      const excess = keys.length - MAX_CHART_TILES;
      await Promise.all(keys.slice(0, excess).map((req) => cache.delete(req)));
    }
  } catch (e) {}
}

async function fetchDirectNoaaChart(urlObj) {
  const bbox = urlObj.searchParams.get('bbox') || '';
  const w = urlObj.searchParams.get('width') || '512';
  const h = urlObj.searchParams.get('height') || '512';
  if (!bbox) return null;

  const edgeProxy = `https://boatrace-charts.cwmoriarty.com/tile?bbox=${encodeURIComponent(bbox)}&width=${encodeURIComponent(w)}&height=${encodeURIComponent(h)}`;
  try {
    const r0 = await fetch(edgeProxy, { mode: 'cors' });
    const ct0 = (r0.headers && r0.headers.get('content-type')) || '';
    if (r0.ok && ct0.includes('image/png')) return r0;
  } catch (e) {}

  const noaaWms = 'https://gis.charttools.noaa.gov/arcgis/rest/services/MCS/NOAAChartDisplay/MapServer/exts/MaritimeChartService/WMSServer?' +
    `SERVICE=WMS&VERSION=1.3.0&REQUEST=GetMap&LAYERS=1,2,3,4,5,6,7&CRS=EPSG:3857&BBOX=${encodeURIComponent(bbox)}&WIDTH=${encodeURIComponent(w)}&HEIGHT=${encodeURIComponent(h)}&FORMAT=image/png&TRANSPARENT=FALSE`;
  try {
    const r1 = await fetch(noaaWms, { mode: 'cors' });
    const ct1 = (r1.headers && r1.headers.get('content-type')) || '';
    if (r1.ok && ct1.includes('image/png')) return r1;
  } catch (e) {}

  return null;
}

self.addEventListener('fetch', (event) => {
  const url = new URL(event.request.url);

  // Cache-first offline storage for crisp multi-tile NOAA / OSM / OpenSeaMap edge tiles
  if (url.origin === CHART_EDGE_ORIGIN && event.request.method === 'GET' &&
      /^\/(noaa|osm|seamark)\/\d+\/\d+\/\d+\.png$/.test(url.pathname)) {
    event.respondWith(
      caches.open(CHART_CACHE).then(async (cache) => {
        const cached = await cache.match(event.request);
        if (cached) return cached;
        try {
          const resp = await fetch(event.request);
          const ct = (resp.headers && resp.headers.get('content-type')) || '';
          if (resp.ok && ct.includes('image/png')) {
            const copy = resp.clone();
            event.waitUntil(cache.put(event.request, copy).then(() => trimChartCache(cache)));
          }
          return resp;
        } catch (e) {
          return new Response('', { status: 504 });
        }
      })
    );
    return;
  }

  // Do not intercept other cross-origin requests (ESP32 telemetry, weather, regatta rooms)
  if (url.origin !== self.location.origin) {
    return;
  }

  // Cache-first with true LRU refresh for NOAA / Ocean WMS nautical chart tiles
  // Works both against local race_sim.py (/api/chart_wms) and static GitHub Pages (boatrace.cwmoriarty.com)!
  if (url.pathname === '/api/chart_wms' && event.request.method === 'GET') {
    event.respondWith(
      caches.open(CHART_CACHE).then(async (cache) => {
        const cached = await cache.match(event.request);
        if (cached) {
          return cached;
        }
        try {
          let resp = null;
          const isStaticHost = self.location.hostname === 'boatrace.cwmoriarty.com' || self.location.hostname.endsWith('.github.io');
          if (!isStaticHost) {
            try {
              const localResp = await fetch(event.request);
              const lct = (localResp && localResp.headers && localResp.headers.get('content-type')) || '';
              if (localResp && localResp.status === 200 && lct.includes('image/png')) {
                resp = localResp;
              }
            } catch (e) {}
          }
          if (!resp) {
            resp = await fetchDirectNoaaChart(url);
          }
          if (resp && resp.status === 200) {
            const copy = resp.clone();
            event.waitUntil(cache.put(event.request, copy).then(() => trimChartCache(cache)));
            return resp;
          }
          return new Response('', { status: 504 });
        } catch (err) {
          return new Response('', { status: 504 });
        }
      })
    );
    return;
  }

  // Network-only for live race/config/replay telemetry APIs
  if (url.pathname.startsWith('/api/')) {
    event.respondWith(
      fetch(event.request).catch(() => {
        return new Response(JSON.stringify({ offline: true, error: 'Offline network mode' }), {
          status: 503,
          headers: { 'Content-Type': 'application/json' }
        });
      })
    );
    return;
  }

  // Stale-while-revalidate for static PWA shell assets
  event.respondWith(
    caches.match(event.request).then((cachedResponse) => {
      if (cachedResponse) {
        if (event.request.method === 'GET') {
          event.waitUntil(
            fetch(event.request).then(async (networkResponse) => {
              if (networkResponse && networkResponse.status === 200) {
                const cache = await caches.open(CACHE_NAME);
                await cache.put(event.request, networkResponse.clone());
              }
            }).catch(() => {})
          );
        }
        return cachedResponse;
      }

      return fetch(event.request).then((networkResponse) => {
        if (networkResponse && networkResponse.status === 200 && !networkResponse.redirected &&
            event.request.method === 'GET' && APP_SHELL_PATHS.has(url.pathname)) {
          const responseToCache = networkResponse.clone();
          event.waitUntil(
            caches.open(CACHE_NAME).then((cache) => cache.put(event.request, responseToCache))
          );
        }
        return networkResponse;
      }).catch(async () => {
        if (event.request.mode === 'navigate') {
          const wantHelm = url.pathname === '/' || url.pathname === '/index.html';
          return (await caches.match(wantHelm ? '/index.html' : '/phone.html'))
            || (await caches.match('/'))
            || new Response('Offline', { status: 503 });
        }
        return new Response('', { status: 504 });
      });
    })
  );
});
