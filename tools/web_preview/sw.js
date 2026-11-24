// SailSight Service Worker (PWA Offline Shell + Bounded LRU NOAA Chart Cache)
const CACHE_NAME = 'sailsight-shell-v4';
const CHART_CACHE = 'sailsight-charts-v2';
const MAX_CHART_TILES = 96;
const APP_SHELL = [
  '/',
  '/index.html',
  '/phone.html',
  '/phone',
  '/shared.js',
  '/manifest.json',
  '/icon.svg'
];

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

self.addEventListener('fetch', (event) => {
  const url = new URL(event.request.url);

  // Cache-first with bounded LRU storage for NOAA / Ocean WMS nautical chart tiles
  if (url.pathname === '/api/chart_wms' && event.request.method === 'GET') {
    event.respondWith(
      caches.open(CHART_CACHE).then((cache) => {
        return cache.match(event.request).then((cached) => {
          if (cached) return cached;
          return fetch(event.request).then((resp) => {
            const ct = (resp && resp.headers && resp.headers.get('content-type')) || '';
            if (resp && resp.status === 200 && ct.includes('image/png')) {
              const copy = resp.clone();
              cache.put(event.request, copy).then(() => trimChartCache(cache));
            }
            return resp;
          }).catch(() => cached || new Response('', { status: 504 }));
        });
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
          fetch(event.request).then((networkResponse) => {
            if (networkResponse && networkResponse.status === 200) {
              caches.open(CACHE_NAME).then((cache) => cache.put(event.request, networkResponse.clone()));
            }
          }).catch(() => {});
        }
        return cachedResponse;
      }

      return fetch(event.request).then((networkResponse) => {
        if (networkResponse && networkResponse.status === 200 && event.request.method === 'GET') {
          const responseToCache = networkResponse.clone();
          caches.open(CACHE_NAME).then((cache) => cache.put(event.request, responseToCache));
        }
        return networkResponse;
      }).catch(() => {
        if (event.request.mode === 'navigate') {
          return caches.match('/phone.html');
        }
      });
    })
  );
});
