// Shared tactical sailing math, chart datasets, WMS projection & UI helpers
// Used by both cockpit display (index.html) and mobile companion (phone.html).
(function (global) {
  'use strict';

  const EARTH_RADIUS_NM = 3440.065;
  const MERC_RADIUS_M = 6378137.0;

  function escapeHtml(str) {
    if (str == null) return '';
    return String(str)
      .replace(/&/g, '&amp;')
      .replace(/</g, '&lt;')
      .replace(/>/g, '&gt;')
      .replace(/"/g, '&quot;')
      .replace(/'/g, '&#39;');
  }

  function normDeg(deg) {
    if (!Number.isFinite(deg)) return 0;
    const d = deg % 360;
    return d < 0 ? d + 360 : d;
  }

  function geoDistNm(lat1, lon1, lat2, lon2) {
    const dLat = (lat2 - lat1) * 60.0;
    const cosMeanLat = Math.cos(((lat1 + lat2) * 0.5 * Math.PI) / 180.0);
    let dLonDeg = ((lon2 - lon1 + 540.0) % 360.0) - 180.0;
    const dLon = dLonDeg * 60.0 * cosMeanLat;
    return Math.hypot(dLat, dLon);
  }

  function geoBearingDeg(lat1, lon1, lat2, lon2) {
    const meanLatRad = ((lat1 + lat2) * 0.5 * Math.PI) / 180.0;
    const dLat = lat2 - lat1;
    let dLon = ((lon2 - lon1 + 540.0) % 360.0) - 180.0;
    dLon *= Math.cos(meanLatRad);
    return normDeg((Math.atan2(dLon, dLat) * 180.0) / Math.PI);
  }

  function stepLatLon(lat, lon, cogDeg, sogKn, dtSec) {
    const distDeg = (sogKn * (dtSec / 3600.0)) / 60.0;
    const rad = (cogDeg * Math.PI) / 180.0;
    const cosLat = Math.max(0.05, Math.cos((lat * Math.PI) / 180.0));
    const nLat = lat + Math.cos(rad) * distDeg;
    const nLon = lon + (Math.sin(rad) * distDeg) / cosLat;
    return [nLat, nLon];
  }

  function lonToMercX(lon) {
    return MERC_RADIUS_M * ((lon * Math.PI) / 180.0);
  }

  function latToMercY(lat) {
    const clamped = Math.max(-85.05112878, Math.min(85.05112878, lat));
    return MERC_RADIUS_M * Math.log(Math.tan(Math.PI / 4.0 + (clamped * Math.PI) / 360.0));
  }

  // Ping-order-invariant line bias via projection of (Pin - RC) onto wind unit vector
  function calcStartLineBias(pinLat, pinLon, rcLat, rcLon, twdDeg, ownLat, ownLon, sogKn, countdownRemS) {
    const midLat = (pinLat + rcLat) * 0.5;
    const cosLat = Math.cos((midLat * Math.PI) / 180.0);
    const mPerDeg = (Math.PI / 180.0) * EARTH_RADIUS_NM * 1852.0;

    const dx = (((pinLon - rcLon + 540.0) % 360.0) - 180.0) * mPerDeg * cosLat;
    const dy = (pinLat - rcLat) * mPerDeg;
    const lineLenM = Math.hypot(dx, dy);

    if (lineLenM < 1.0) {
      return { lineLenM: 0, biasDeg: 0, biasM: 0, pinFavored: false, distToLineM: 0, isOcs: false, burnS: 0 };
    }

    const twdRad = (twdDeg * Math.PI) / 180.0;
    const wx = Math.sin(twdRad);
    const wy = Math.cos(twdRad);
    const pinAdvM = dx * wx + dy * wy;
    const pinFavored = pinAdvM > 0;
    const biasM = Math.abs(pinAdvM);
    const ratio = Math.min(1.0, biasM / lineLenM);
    const biasDeg = (Math.asin(ratio) * 180.0) / Math.PI;

    let distToLineM = 0;
    let isOcs = false;
    let burnS = 0;

    if (ownLat != null && ownLon != null) {
      const tx = dx / lineLenM;
      const ty = dy / lineLenM;
      // Course-side normal: whichever perpendicular points into wind vector (wx, wy)
      let nx = ty, ny = -tx;
      if (nx * wx + ny * wy < 0) {
        nx = -nx;
        ny = -ny;
      }
      const bx = (((ownLon - rcLon + 540.0) % 360.0) - 180.0) * mPerDeg * cosLat;
      const by = (ownLat - rcLat) * mPerDeg;
      const s = bx * tx + by * ty;
      const dCourse = bx * nx + by * ny; // positive = course side (OCS), negative = pre-start
      isOcs = dCourse > 0;
      const dPerp = Math.abs(dCourse);
      if (s >= 0 && s <= lineLenM) {
        distToLineM = dPerp;
      } else if (s < 0) {
        distToLineM = Math.hypot(s, dPerp);
      } else {
        distToLineM = Math.hypot(s - lineLenM, dPerp);
      }

      if (sogKn != null && countdownRemS != null) {
        const sogMs = Math.max(0, sogKn) * 0.514444;
        if (isOcs) {
          burnS = countdownRemS + (sogMs > 0.2 ? distToLineM / sogMs : 0);
        } else if (sogMs < 0.2) {
          burnS = distToLineM < 5.0 ? countdownRemS : -999;
        } else {
          burnS = countdownRemS - (distToLineM / sogMs);
        }
      }
    }

    return { lineLenM, biasDeg, biasM, pinFavored, distToLineM, isOcs, burnS };
  }

  function computeAutoZoom(fleet, own) {
    if (!fleet || !own || fleet.length === 0) return 0.5;
    let maxDist = 0.15;
    for (const b of fleet) {
      if (b.is_own_ship) continue;
      const d = geoDistNm(own.lat, own.lon, b.lat, b.lon);
      if (d > maxDist) maxDist = d;
    }
    return Math.max(0.35, maxDist * 1.35);
  }

  // Authoritative Fleet & Course Defaults (Manchester, MA & Newport, RI)
  const REGATTA_VENUES = {
    manchester: {
      id: "manchester",
      name: "Manchester YC Patton Bowl",
      shortName: "Manchester, MA",
      subtitle: "Sabre 36-2 • PHRF 108 • Manchester, MA",
      twd: 10.0,
      tws: 14.0,
      center: [42.5535, -70.7710],
      marks: {
        windward: { name: "House Island", lat: 42.5695, lon: -70.7720 },
        leeward:  { name: "Gales Ledge Gate", lat: 42.5450, lon: -70.7720 },
        rc:       { name: "RC Gales", lat: 42.5535, lon: -70.7685 },
        pin:      { name: "Pin Gales", lat: 42.5535, lon: -70.7745 }
      },
      fleet: [
        { mmsi: 368000001, sail_no: "USA 228", name: "Kahala", model: "Sabre 36-2", phrf: 108,
          lat: 42.5585, lon: -70.7715, sog: 6.5, cog: 328.0, heading: 332.0, is_own_ship: true,
          starboard_tack: true, dtm: 0.69, vmc: 5.9, dist_delta_m: 0, corrected_delta_s: 0, status: "TIE", rank: 2 },
        { mmsi: 368000002, sail_no: "USA 32767", name: "Osprey", model: "C&C 44", phrf: 69,
          lat: 42.5608, lon: -70.7735, sog: 7.2, cog: 330.0, heading: 334.0, is_own_ship: false,
          starboard_tack: true, dtm: 0.58, vmc: 6.6, dist_delta_m: -200, corrected_delta_s: -26, status: "LOSING TIME", rank: 1 },
        { mmsi: 368000003, sail_no: "USA 73335", name: "Mischief", model: "Frers 38", phrf: 81,
          lat: 42.5592, lon: -70.7695, sog: 6.9, cog: 48.0, heading: 44.0, is_own_ship: false,
          starboard_tack: false, dtm: 0.66, vmc: 6.1, dist_delta_m: -55, corrected_delta_s: 12, status: "TIE", rank: 3 },
        { mmsi: 368000004, sail_no: "USA 30493", name: "Incentive", model: "Peterson 34", phrf: 120,
          lat: 42.5570, lon: -70.7705, sog: 6.1, cog: 329.0, heading: 333.0, is_own_ship: false,
          starboard_tack: true, dtm: 0.78, vmc: 5.5, dist_delta_m: 165, corrected_delta_s: 34, status: "SAVING TIME", rank: 4 },
        { mmsi: 368000005, sail_no: "USA 227", name: "Puffin", model: "Pearson 10M", phrf: 150,
          lat: 42.5552, lon: -70.7725, sog: 5.4, cog: 46.0, heading: 42.0, is_own_ship: false,
          starboard_tack: false, dtm: 0.89, vmc: 4.7, dist_delta_m: 370, corrected_delta_s: 68, status: "SAVING TIME", rank: 5 }
      ]
    },
    newport: {
      id: "newport",
      name: "Newport Grand Prix",
      shortName: "Newport, RI",
      subtitle: "Botin 44 • PHRF -18 • Newport, RI",
      twd: 20.0,
      tws: 16.0,
      center: [41.4720, -71.3550],
      marks: {
        windward: { name: "Rose Island", lat: 41.4920, lon: -71.3520 },
        leeward:  { name: "Brenton Cove", lat: 41.4580, lon: -71.3550 },
        rc:       { name: "RC Brenton", lat: 41.4680, lon: -71.3580 },
        pin:      { name: "Pin Brenton", lat: 41.4680, lon: -71.3650 }
      },
      fleet: [
        { mmsi: 368154000, sail_no: "USA 4401", name: "Interlodge IV", model: "Botin 44 IRC", phrf: -18,
          lat: 41.4720, lon: -71.3580, sog: 7.8, cog: 339.0, heading: 341.0, is_own_ship: true,
          starboard_tack: true, dtm: 1.25, vmc: 7.4, dist_delta_m: 0, corrected_delta_s: 0, status: "TIE", rank: 2 },
        { mmsi: 368214000, sail_no: "USA 52001", name: "Vesper", model: "TP52", phrf: -66,
          lat: 41.4760, lon: -71.3550, sog: 8.5, cog: 341.0, heading: 343.0, is_own_ship: false,
          starboard_tack: true, dtm: 1.02, vmc: 8.1, dist_delta_m: -425, corrected_delta_s: -42, status: "LOSING TIME", rank: 1 },
        { mmsi: 367741230, sail_no: "USA 4210", name: "Spackler", model: "Swan 42 Club", phrf: 30,
          lat: 41.4705, lon: -71.3610, sog: 7.3, cog: 62.0, heading: 59.0, is_own_ship: false,
          starboard_tack: false, dtm: 1.38, vmc: 6.4, dist_delta_m: 240, corrected_delta_s: 38, status: "SAVING TIME", rank: 4 },
        { mmsi: 367469000, sail_no: "USA 7201", name: "Bella Mente", model: "Maxi 72", phrf: -90,
          lat: 41.4810, lon: -71.3520, sog: 9.4, cog: 342.0, heading: 344.0, is_own_ship: false,
          starboard_tack: true, dtm: 0.72, vmc: 9.0, dist_delta_m: -980, corrected_delta_s: 15, status: "TIE", rank: 3 },
        { mmsi: 368001200, sail_no: "US 26", name: "Courageous", model: "12-Metre", phrf: 12,
          lat: 41.4680, lon: -71.3590, sog: 7.5, cog: 64.0, heading: 61.0, is_own_ship: false,
          starboard_tack: false, dtm: 1.45, vmc: 6.5, dist_delta_m: 370, corrected_delta_s: 52, status: "SAVING TIME", rank: 5 }
      ]
    }
  };

  // Marine Vector Chart Polygons (S-52 ENC Backup & Landmass Reference)
  const VENUE_CHARTS = {
    manchester: {
      name: "Manchester Harbor & Salem Sound",
      center: [42.5535, -70.7710],
      islands: [
        { name: "HOUSE ISLAND", coords: [[42.5710,-70.7745],[42.5720,-70.7725],[42.5715,-70.7705],[42.5695,-70.7695],[42.5680,-70.7715],[42.5685,-70.7740]] },
        { name: "RAM ISLAND", coords: [[42.5655,-70.7680],[42.5660,-70.7665],[42.5645,-70.7655],[42.5635,-70.7670]] },
        { name: "LITTLE MISERY", coords: [[42.5545,-70.7980],[42.5550,-70.7950],[42.5530,-70.7940],[42.5520,-70.7975]] },
        { name: "GREAT MISERY", coords: [[42.5535,-70.7925],[42.5540,-70.7875],[42.5505,-70.7865],[42.5480,-70.7895],[42.5495,-70.7935]] },
        { name: "BAKERS ISLAND", coords: [[42.5395,-70.7885],[42.5400,-70.7830],[42.5355,-70.7815],[42.5330,-70.7850],[42.5350,-70.7895]] },
        { name: "PROCTOR PT / SHORE", coords: [[42.5740,-70.7900],[42.5750,-70.7820],[42.5765,-70.7760],[42.5755,-70.7680],[42.5770,-70.7620],[42.5830,-70.7600],[42.5850,-70.7950]] }
      ],
      shoals: [
        { coords: [[42.5730,-70.7770],[42.5735,-70.7680],[42.5670,-70.7675],[42.5665,-70.7765]] },
        { coords: [[42.5525,-70.7690],[42.5530,-70.7630],[42.5490,-70.7620],[42.5485,-70.7680]] },
        { coords: [[42.5560,-70.8010],[42.5565,-70.7840],[42.5470,-70.7840],[42.5465,-70.8010]] }
      ],
      soundings: [
        { lat: 42.5630, lon: -70.7720, depth: 24 }, { lat: 42.5660, lon: -70.7750, depth: 16 },
        { lat: 42.5580, lon: -70.7730, depth: 36 }, { lat: 42.5550, lon: -70.7760, depth: 42 },
        { lat: 42.5510, lon: -70.7660, depth: 14 }, { lat: 42.5500, lon: -70.7750, depth: 52 },
        { lat: 42.5430, lon: -70.7720, depth: 64 }, { lat: 42.5480, lon: -70.7800, depth: 48 },
        { lat: 42.5380, lon: -70.7760, depth: 72 }
      ],
      buoys: [
        { lat: 42.5620, lon: -70.7700, type: "green", label: 'G "1" Fl G 2.5s' },
        { lat: 42.5500, lon: -70.7640, type: "red",   label: 'R "2" Fl R 4s Bell' },
        { lat: 42.5670, lon: -70.7745, type: "can",   label: 'C "3"' },
        { lat: 42.5520, lon: -70.7705, type: "nun",   label: 'N "4"' },
        { lat: 42.5360, lon: -70.7860, type: "light", label: 'Bakers I. Light Fl 10s' }
      ]
    },
    newport: {
      name: "Newport Harbor & Narragansett Bay",
      center: [41.4720, -71.3550],
      islands: [
        { name: "NEWPORT / FORT ADAMS", coords: [[41.4550,-71.3550],[41.4620,-71.3630],[41.4750,-71.3580],[41.4780,-71.3480],[41.4820,-71.3380],[41.4720,-71.3280],[41.4550,-71.3320]] },
        { name: "ROSE ISLAND", coords: [[41.4985,-71.3455],[41.4990,-71.3415],[41.4945,-71.3405],[41.4940,-71.3445]] },
        { name: "GOAT ISLAND", coords: [[41.4910,-71.3290],[41.4915,-71.3265],[41.4835,-71.3260],[41.4830,-71.3285]] },
        { name: "CONANICUT / JAMESTOWN", coords: [[41.4550,-71.3780],[41.4750,-71.3750],[41.5050,-71.3720],[41.5150,-71.3700],[41.5150,-71.3950],[41.4550,-71.3950]] }
      ],
      shoals: [
        { coords: [[41.4580,-71.3700],[41.4585,-71.3580],[41.4480,-71.3570],[41.4475,-71.3690]] },
        { coords: [[41.4650,-71.3680],[41.4660,-71.3600],[41.4600,-71.3590],[41.4590,-71.3670]] },
        { coords: [[41.5010,-71.3480],[41.5015,-71.3380],[41.4920,-71.3370],[41.4915,-71.3475]] }
      ],
      soundings: [
        { lat: 41.4650, lon: -71.3550, depth: 58 }, { lat: 41.4680, lon: -71.3620, depth: 34 },
        { lat: 41.4740, lon: -71.3580, depth: 82 }, { lat: 41.4800, lon: -71.3560, depth: 98 },
        { lat: 41.4850, lon: -71.3520, depth: 114 }, { lat: 41.4920, lon: -71.3480, depth: 42 },
        { lat: 41.4540, lon: -71.3620, depth: 22 }, { lat: 41.4600, lon: -71.3650, depth: 28 },
        { lat: 41.4780, lon: -71.3440, depth: 36 }
      ],
      buoys: [
        { lat: 41.4520, lon: -71.3640, type: "red",   label: 'R "2" Fl R 4s Bell' },
        { lat: 41.4620, lon: -71.3620, type: "green", label: 'G "3" Fl G 4s' },
        { lat: 41.4760, lon: -71.3450, type: "can",   label: 'G "5" Gong' },
        { lat: 41.4860, lon: -71.3350, type: "red",   label: 'R "6" Fl R 2.5s' },
        { lat: 41.4620, lon: -71.3630, type: "light", label: 'Castle Hill Light' },
        { lat: 41.4960, lon: -71.3430, type: "light", label: 'Rose Island Light' }
      ]
    }
  };

  function normMark(m, fallback) {
    if (Array.isArray(m) && m.length >= 2) {
      return { name: (fallback && fallback.name) || 'Mark', lat: Number(m[0]), lon: Number(m[1]) };
    }
    if (m && m.lat != null && m.lon != null) {
      return { name: m.name || (fallback && fallback.name) || 'Mark', lat: Number(m.lat), lon: Number(m.lon) };
    }
    return fallback ? Object.assign({}, fallback) : { name: 'Mark', lat: 0, lon: 0 };
  }

  function showToast(msg) {
    let toast = document.getElementById('marine-toast');
    if (!toast) {
      toast = document.createElement('div');
      toast.id = 'marine-toast';
      toast.style.cssText = 'position:fixed; bottom:74px; left:50%; transform:translateX(-50%); background:#0f172a; color:#f1f5f9; border:1px solid #334155; font-size:0.78rem; font-weight:600; padding:7px 14px; border-radius:6px; z-index:999; box-shadow:0 4px 12px rgba(0,0,0,0.45); pointer-events:none; transition:opacity 0.2s; opacity:0; max-width:90vw; text-align:center;';
      document.body.appendChild(toast);
    }
    toast.textContent = msg;
    toast.style.opacity = '1';
    clearTimeout(toast._timer);
    toast._timer = setTimeout(() => { toast.style.opacity = '0'; }, 2000);
  }

  // Aligned EPSG:3857 projection + snapped WMS tile manager (prevents per-frame WMS spam & projection skew)
  function createChartManager(optsOrBase) {
    let wmsImg = null;
    let tileMercX = 0;
    let tileMercY = 0;
    let tileSpanM = 0;
    let tileRadiusNm = 0;
    let tileLat = 0;
    let tileLon = 0;
    let lastReqKey = '';
    let lastFailMs = 0;
    let apiBase = typeof optsOrBase === 'string'
      ? optsOrBase.replace(/\/+$/, '')
      : (optsOrBase && optsOrBase.apiBase ? optsOrBase.apiBase.replace(/\/+$/, '') : '');
    let onLoadCb = (optsOrBase && typeof optsOrBase === 'object' && typeof optsOrBase.onLoad === 'function')
      ? optsOrBase.onLoad
      : null;

    function setApiBase(base) {
      apiBase = base ? base.replace(/\/+$/, '') : '';
    }

    function setOnLoad(fn) {
      onLoadCb = typeof fn === 'function' ? fn : null;
    }

    function reset() {
      wmsImg = null;
      lastReqKey = '';
      lastFailMs = 0;
      tileSpanM = 0;
    }

    function maybeLoadTile(lat, lon, radiusNm) {
      if (!Number.isFinite(lat) || !Number.isFinite(lon) || !Number.isFinite(radiusNm)) return;
      const cosLat = Math.max(0.1, Math.cos((lat * Math.PI) / 180.0));
      // Only re-fetch WMS when boat drifts >25% of current radius or zoom changes by >18%
      if (lastReqKey && tileSpanM > 0) {
        const driftNm = geoDistNm(lat, lon, tileLat, tileLon);
        const relZoom = Math.abs(radiusNm - tileRadiusNm) / Math.max(tileRadiusNm, 0.1);
        if (driftNm < radiusNm * 0.25 && relZoom < 0.18) {
          return;
        }
      }

      const mercX = lonToMercX(lon);
      const mercY = latToMercY(lat);
      const spanM = Math.round((radiusNm * 1852.0 * 1.45) / cosLat);
      const bbox = `${(mercX - spanM).toFixed(0)},${(mercY - spanM).toFixed(0)},${(mercX + spanM).toFixed(0)},${(mercY + spanM).toFixed(0)}`;
      const key = `${bbox}_512_512`;
      if (key === lastReqKey) return;
      if (lastFailMs && Date.now() - lastFailMs < 5000) return;

      lastReqKey = key;
      const img = new Image();
      img.crossOrigin = 'anonymous';
      img.onload = () => {
        if (img.naturalWidth <= 1 || img.naturalHeight <= 1) {
          wmsImg = null;
          return;
        }
        wmsImg = img;
        tileMercX = mercX;
        tileMercY = mercY;
        tileSpanM = spanM;
        tileRadiusNm = radiusNm;
        tileLat = lat;
        tileLon = lon;
        if (onLoadCb) onLoadCb();
      };
      img.onerror = () => {
        lastFailMs = Date.now();
        lastReqKey = '';
      };
      img.src = `${apiBase}/api/chart_wms?bbox=${bbox}&width=512&height=512`;
    }

    // Supports both positional args and options object (lat, lon, opts)
    function project(lat, lon, centerLatOrOpts, centerLon, rotDeg, w, h, radiusNm, panX, panY, courseUp) {
      let cLat = centerLatOrOpts;
      let cLon = centerLon;
      let rot = rotDeg;
      let width = w;
      let height = h;
      let rNm = radiusNm;
      let pX = panX;
      let pY = panY;
      let cUp = courseUp;
      if (centerLatOrOpts && typeof centerLatOrOpts === 'object') {
        const o = centerLatOrOpts;
        cLat = o.centerLat;
        cLon = o.centerLon;
        rot = o.rotDeg;
        width = o.w;
        height = o.h;
        rNm = o.radiusNm;
        pX = o.panX;
        pY = o.panY;
        cUp = o.courseUp;
      }
      const cx = width / 2, cy = height / 2;
      const cosLat = Math.max(0.1, Math.cos((cLat * Math.PI) / 180.0));
      const mercPerScreenPx = (Math.min(width, height) * 0.44) / ((Math.max(0.05, rNm) * 1852.0) / cosLat);
      let mx = (lonToMercX(lon) - lonToMercX(cLon)) * mercPerScreenPx;
      let my = -(latToMercY(lat) - latToMercY(cLat)) * mercPerScreenPx;
      if (cUp && rot) {
        const rad = -(rot * Math.PI) / 180.0;
        const rx = mx * Math.cos(rad) - my * Math.sin(rad);
        const ry = mx * Math.sin(rad) + my * Math.cos(rad);
        mx = rx;
        my = ry;
      }
      return { x: cx + mx + (pX || 0), y: cy + my + (pY || 0) };
    }

    function draw(ctx, w, h, opts) {
      const {
        venueId, centerLat, centerLon, rotDeg, radiusNm, panX, panY, courseUp, theme
      } = opts;
      const isSun = theme === 'sunlight';
      const isNvis = theme === 'nvis';
      const chart = VENUE_CHARTS[venueId] || VENUE_CHARTS.manchester;

      maybeLoadTile(centerLat, centerLon, radiusNm);

      // 1. Water Base
      ctx.fillStyle = isSun ? '#d8ebf5' : (isNvis ? '#090101' : '#070d18');
      ctx.fillRect(0, 0, w, h);

      const hasWms = !!(wmsImg && wmsImg.complete && wmsImg.naturalWidth > 1 && tileSpanM > 0);

      // 2. NOAA WMS Chart Tile (aligned pixel-for-pixel in EPSG:3857)
      if (hasWms) {
        const cosLat = Math.max(0.1, Math.cos((centerLat * Math.PI) / 180.0));
        const mercPerScreenPx = (Math.min(w, h) * 0.44) / ((radiusNm * 1852.0) / cosLat);
        const cx = w / 2 + (panX || 0);
        const cy = h / 2 + (panY || 0);
        const dx = (tileMercX - lonToMercX(centerLon)) * mercPerScreenPx;
        const dy = -(tileMercY - latToMercY(centerLat)) * mercPerScreenPx;
        const halfPx = tileSpanM * mercPerScreenPx;

        ctx.save();
        ctx.translate(cx, cy);
        if (courseUp && rotDeg) {
          ctx.rotate(-(rotDeg * Math.PI) / 180.0);
        }
        if (isNvis) {
          ctx.filter = 'sepia(1) hue-rotate(-55deg) saturate(3) brightness(0.45)';
          ctx.globalAlpha = 0.68;
        } else {
          ctx.globalAlpha = isSun ? 0.90 : 0.48;
        }
        ctx.drawImage(wmsImg, dx - halfPx, dy - halfPx, halfPx * 2, halfPx * 2);
        ctx.restore();
      }

      const proj = (lat, lon) => project(lat, lon, centerLat, centerLon, rotDeg, w, h, radiusNm, panX, panY, courseUp);

      // Draw backup vector shoals/islands/soundings/buoys ONLY when offline / WMS unavailable
      if (!hasWms) {
        ctx.fillStyle = isSun ? 'rgba(189, 228, 244, 0.65)' : (isNvis ? '#1b0404' : '#0d2235');
        ctx.strokeStyle = isSun ? '#72b6d6' : (isNvis ? '#4a0b0b' : '#174468');
        ctx.lineWidth = 1.2;
        for (const s of chart.shoals) {
          ctx.beginPath();
          s.coords.forEach((c, idx) => {
            const p = proj(c[0], c[1]);
            if (idx === 0) ctx.moveTo(p.x, p.y);
            else ctx.lineTo(p.x, p.y);
          });
          ctx.closePath();
          ctx.fill();
          ctx.stroke();
        }

        const landFill = isSun ? '#ded3a5' : (isNvis ? '#260606' : '#172216');
        const landStroke = isSun ? '#7a6e42' : (isNvis ? '#7f1d1d' : '#344b32');
        const landText = isSun ? '#574a24' : (isNvis ? '#f87171' : '#7ea67b');
        const labelPts = [];
        for (const isl of chart.islands) {
          ctx.fillStyle = landFill;
          ctx.strokeStyle = landStroke;
          ctx.lineWidth = 1.8;
          ctx.beginPath();
          isl.coords.forEach((c, idx) => {
            const p = proj(c[0], c[1]);
            if (idx === 0) ctx.moveTo(p.x, p.y);
            else ctx.lineTo(p.x, p.y);
          });
          ctx.closePath();
          ctx.fill();
          ctx.stroke();
          const p0 = proj(isl.coords[0][0], isl.coords[0][1]);
          if (p0.x > 25 && p0.x < w - 25 && p0.y > 25 && p0.y < h - 25) {
            labelPts.push({ x: p0.x - 18, y: p0.y, name: isl.name });
          }
        }
        ctx.fillStyle = landText;
        ctx.font = 'bold 10px system-ui, sans-serif';
        for (const lbl of labelPts) {
          ctx.fillText(lbl.name, lbl.x, lbl.y);
        }

        ctx.fillStyle = isSun ? '#3a617c' : (isNvis ? '#7f1d1d' : '#3b5b7a');
        ctx.font = 'italic 10px monospace';
        for (const snd of chart.soundings) {
          const p = proj(snd.lat, snd.lon);
          if (p.x > 16 && p.x < w - 16 && p.y > 16 && p.y < h - 16) {
            ctx.fillText(String(snd.depth), p.x - 5, p.y + 4);
          }
        }

        for (const b of chart.buoys) {
          const p = proj(b.lat, b.lon);
          if (p.x < -30 || p.x > w + 30 || p.y < -30 || p.y > h + 30) continue;
          if (b.type === 'green' || b.type === 'can') {
            ctx.fillStyle = isNvis ? '#991b1b' : '#10b981';
            ctx.fillRect(p.x - 4, p.y - 4, 8, 8);
            ctx.strokeStyle = '#000';
            ctx.lineWidth = 1.2;
            ctx.strokeRect(p.x - 4, p.y - 4, 8, 8);
          } else if (b.type === 'red' || b.type === 'nun') {
            ctx.fillStyle = '#ef4444';
            ctx.beginPath();
            ctx.moveTo(p.x, p.y - 7);
            ctx.lineTo(p.x + 5, p.y + 4);
            ctx.lineTo(p.x - 5, p.y + 4);
            ctx.closePath();
            ctx.fill();
            ctx.strokeStyle = '#000';
            ctx.lineWidth = 1.2;
            ctx.stroke();
          } else if (b.type === 'light') {
            ctx.fillStyle = isNvis ? 'rgba(239,68,68,0.28)' : 'rgba(250,204,21,0.35)';
            ctx.beginPath();
            ctx.arc(p.x, p.y, 12, 0, Math.PI * 2);
            ctx.fill();
            ctx.fillStyle = isNvis ? '#ef4444' : '#facc15';
            ctx.beginPath();
            ctx.arc(p.x, p.y, 4, 0, Math.PI * 2);
            ctx.fill();
          }
          ctx.fillStyle = isSun ? '#0f172a' : (isNvis ? '#f87171' : '#cbd5e1');
          ctx.font = 'bold 9px monospace';
          ctx.fillText(b.label, p.x + 8, p.y + 3);
        }
      }

      // Radar Range Rings
      ctx.strokeStyle = isSun ? 'rgba(15, 23, 42, 0.16)' : (isNvis ? 'rgba(185,28,28,0.26)' : 'rgba(148, 163, 184, 0.18)');
      ctx.lineWidth = 1.0;
      const rCx = w / 2, rCy = h / 2;
      const rStep = (Math.min(w, h) * 0.44) / 2;
      ctx.beginPath();
      ctx.arc(rCx, rCy, rStep, 0, Math.PI * 2);
      ctx.arc(rCx, rCy, rStep * 2, 0, Math.PI * 2);
      ctx.stroke();

      return proj;
    }

    return { setApiBase, setOnLoad, reset, maybeLoadTile, project, draw };
  }

  // Pre-cache WMS zoom levels for a venue into Service Worker cache for offline use
  async function precacheVenueCharts(venueId, apiBase) {
    const v = REGATTA_VENUES[venueId] || REGATTA_VENUES.manchester;
    const base = apiBase ? apiBase.replace(/\/+$/, '') : '';
    const [lat, lon] = v.center;
    const cosLat = Math.max(0.1, Math.cos((lat * Math.PI) / 180.0));
    const mercX = lonToMercX(lon);
    const mercY = latToMercY(lat);
    const radii = [0.5, 1.2, 2.5];
    let okCount = 0;
    for (const rNm of radii) {
      const spanM = Math.round((rNm * 1852.0 * 1.45) / cosLat);
      const bbox = `${(mercX - spanM).toFixed(0)},${(mercY - spanM).toFixed(0)},${(mercX + spanM).toFixed(0)},${(mercY + spanM).toFixed(0)}`;
      try {
        const res = await fetch(`${base}/api/chart_wms?bbox=${bbox}&width=512&height=512`);
        if (res.ok) okCount++;
      } catch (e) {}
    }
    return okCount;
  }

  global.MarineShared = {
    escapeHtml,
    normDeg,
    normMark,
    geoDistNm,
    geoBearingDeg,
    stepLatLon,
    lonToMercX,
    latToMercY,
    calcStartLineBias,
    computeAutoZoom,
    REGATTA_VENUES,
    VENUE_CHARTS,
    showToast,
    createChartManager,
    precacheVenueCharts
  };
})(window);
