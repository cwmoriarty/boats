// SailSight shared tactical sailing math, NOAA ENC projection, collision-free label engine & UI helpers
// Used by both the 800x800 helm display (index.html) and mobile/tablet companion (phone.html).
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

  function formatDeg(deg) {
    return `${String(Math.round(normDeg(deg)) % 360).padStart(3, '0')}\u00B0`;
  }

  function formatTimer(sec) {
    const s = Math.max(0, Math.round(Number(sec) || 0));
    const m = Math.floor(s / 60);
    const r = s % 60;
    return `${String(m).padStart(2, '0')}:${String(r).padStart(2, '0')}`;
  }

  function formatDelta(sec) {
    const n = Math.round(Number(sec) || 0);
    if (n === 0) return '0s';
    const sign = n > 0 ? '+' : '-';
    const abs = Math.abs(n);
    if (abs >= 120) {
      const m = Math.floor(abs / 60);
      const r = abs % 60;
      return `${sign}${m}m ${String(r).padStart(2, '0')}s`;
    }
    return `${sign}${abs}s`;
  }

  function geoDistNm(lat1, lon1, lat2, lon2) {
    const dLat = (lat2 - lat1) * 60.0;
    const cosMeanLat = Math.cos(((lat1 + lat2) * 0.5 * Math.PI) / 180.0);
    const dLonDeg = ((lon2 - lon1 + 540.0) % 360.0) - 180.0;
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
    const nLat = Math.max(-85.0, Math.min(85.0, lat + Math.cos(rad) * distDeg));
    const nLon = (((lon + (Math.sin(rad) * distDeg) / cosLat) + 180.0) % 360.0 + 360.0) % 360.0 - 180.0;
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
    let maxDist = 0.16;
    for (const b of fleet) {
      if (b.is_own_ship) continue;
      const d = geoDistNm(own.lat, own.lon, b.lat, b.lon);
      if (d > maxDist) maxDist = d;
    }
    return Math.max(0.32, maxDist * 1.38);
  }

  // Theme-consistent marine chart palette for Dark Cockpit, High-Contrast Sunlight, and Red NVIS
  function getChartPalette(theme) {
    if (theme === 'sunlight') {
      return {
        water: '#dceef8',
        ring: 'rgba(15, 23, 42, 0.15)',
        own: '#0284c7',
        saving: '#059669',
        losing: '#dc2626',
        tie: '#d97706',
        selectedRing: '#0284c7',
        vector: 'rgba(15, 23, 42, 0.58)',
        labelPrimary: '#0f172a',
        labelSecondary: '#334155',
        labelHalo: 'rgba(255, 255, 255, 0.92)',
        labelBg: 'rgba(255, 255, 255, 0.86)',
        labelBorder: 'rgba(15, 23, 42, 0.18)',
        startLine: '#dc2626',
        pin: '#ea580c',
        rc: '#2563eb',
        mark: '#ca8a04',
        markStroke: '#0f172a',
        leeward: '#0284c7',
        layFill: 'rgba(5, 150, 105, 0.08)',
        layPort: 'rgba(220, 38, 38, 0.65)',
        layStbd: 'rgba(5, 150, 105, 0.65)',
        bubbleBg: 'rgba(255, 255, 255, 0.94)',
        bubbleBorder: 'rgba(15, 23, 42, 0.18)',
        bubbleText: '#0f172a',
        bubbleMuted: '#475569',
        accent: '#0284c7',
        accentSoft: 'rgba(2, 132, 199, 0.14)',
        savingSoft: 'rgba(5, 150, 105, 0.14)',
        losingSoft: 'rgba(220, 38, 38, 0.14)',
        windArrow: '#d97706',
        markBug: '#be185d',
        compassTick: 'rgba(15, 23, 42, 0.38)',
        compassText: '#334155',
        compassCard: '#0284c7',
        bezel: '#cbd5e1',
        tide: '#0284c7',
        hazard: '#dc2626'
      };
    }
    if (theme === 'nvis') {
      return {
        water: '#080101',
        ring: 'rgba(185, 28, 28, 0.24)',
        own: '#ff4d4d',
        saving: '#dc2626',
        losing: '#ff2424',
        tie: '#b91c1c',
        selectedRing: '#ff6b6b',
        vector: 'rgba(255, 77, 77, 0.55)',
        labelPrimary: '#ff5252',
        labelSecondary: '#b91c1c',
        labelHalo: 'rgba(10, 1, 1, 0.92)',
        labelBg: 'rgba(16, 2, 2, 0.88)',
        labelBorder: 'rgba(153, 27, 27, 0.6)',
        startLine: '#ef4444',
        pin: '#ef4444',
        rc: '#dc2626',
        mark: '#ff4444',
        markStroke: '#1a0202',
        leeward: '#991b1b',
        layFill: 'rgba(185, 28, 28, 0.09)',
        layPort: 'rgba(239, 68, 68, 0.55)',
        layStbd: 'rgba(185, 28, 28, 0.55)',
        bubbleBg: 'rgba(14, 2, 2, 0.95)',
        bubbleBorder: 'rgba(127, 29, 29, 0.7)',
        bubbleText: '#ff4444',
        bubbleMuted: '#b91c1c',
        accent: '#ff3b30',
        accentSoft: 'rgba(255, 59, 48, 0.18)',
        savingSoft: 'rgba(220, 38, 38, 0.15)',
        losingSoft: 'rgba(255, 36, 36, 0.22)',
        windArrow: '#ff4444',
        markBug: '#ef4444',
        compassTick: 'rgba(185, 28, 28, 0.45)',
        compassText: '#b91c1c',
        compassCard: '#ff4444',
        bezel: '#3b0707',
        tide: '#ef4444',
        hazard: '#ff2424'
      };
    }
    // Dark Cockpit (default)
    return {
      water: '#080e17',
      ring: 'rgba(148, 163, 184, 0.14)',
      own: '#38bdf8',
      saving: '#10b981',
      losing: '#f43f5e',
      tie: '#f59e0b',
      selectedRing: '#e2e8f0',
      vector: 'rgba(226, 232, 240, 0.58)',
      labelPrimary: '#f8fafc',
      labelSecondary: '#cbd5e1',
      labelHalo: 'rgba(8, 14, 23, 0.94)',
      labelBg: 'rgba(11, 17, 26, 0.84)',
      labelBorder: 'rgba(51, 65, 85, 0.65)',
      startLine: '#f43f5e',
      pin: '#f97316',
      rc: '#3b82f6',
      mark: '#facc15',
      markStroke: '#090d12',
      leeward: '#38bdf8',
      layFill: 'rgba(16, 185, 129, 0.10)',
      layPort: 'rgba(244, 63, 94, 0.55)',
      layStbd: 'rgba(16, 185, 129, 0.55)',
      bubbleBg: 'rgba(11, 17, 26, 0.92)',
      bubbleBorder: 'rgba(51, 65, 85, 0.7)',
      bubbleText: '#f1f5f9',
      bubbleMuted: '#94a3b8',
      accent: '#38bdf8',
      accentSoft: 'rgba(56, 189, 248, 0.16)',
      savingSoft: 'rgba(16, 185, 129, 0.14)',
      losingSoft: 'rgba(244, 63, 94, 0.14)',
      windArrow: '#facc15',
      markBug: '#f472b6',
      compassTick: 'rgba(148, 163, 184, 0.35)',
      compassText: '#94a3b8',
      compassCard: '#38bdf8',
      bezel: '#253142',
      tide: '#38bdf8',
      hazard: '#f43f5e'
    };
  }

  function drawHaloText(ctx, text, x, y, fillStyle, haloStyle, lineWidth) {
    ctx.save();
    ctx.lineJoin = 'round';
    ctx.miterLimit = 2;
    ctx.lineWidth = lineWidth || 3.5;
    ctx.strokeStyle = haloStyle;
    ctx.strokeText(text, x, y);
    ctx.fillStyle = fillStyle;
    ctx.fillText(text, x, y);
    ctx.restore();
  }

  // Screen-space collision-avoiding boat label layout + crisp pill/halo rendering
  // items: [{ boat, x, y, primary, secondary, accentColor, isOwn, isSelected }]
  function drawBoatLabels(ctx, items, bounds, theme) {
    const pal = getChartPalette(theme);
    const padX = 6;
    const boxH = 27;
    const placed = [];

    function overlaps(a, b) {
      return !(a.x + a.w + 3 < b.x || b.x + b.w + 3 < a.x || a.y + a.h + 3 < b.y || b.y + b.h + 3 < a.y);
    }

    function inBounds(r) {
      const m = bounds.margin || 8;
      if (r.x < m || r.y < m || r.x + r.w > bounds.w - m || r.y + r.h > bounds.h - m) return false;
      if (bounds.circleR) {
        const cx = bounds.w / 2, cy = bounds.h / 2;
        const corners = [
          [r.x, r.y], [r.x + r.w, r.y],
          [r.x, r.y + r.h], [r.x + r.w, r.y + r.h]
        ];
        for (const [px, py] of corners) {
          if (Math.hypot(px - cx, py - cy) > bounds.circleR) return false;
        }
      }
      return true;
    }

    // Reserve small boxes around hull icons so labels don't sit directly on top of another hull
    const hullBoxes = items.map(it => ({ x: it.x - 10, y: it.y - 10, w: 20, h: 20 }));

    // Prioritize selected boat, then own ship, then race rank
    const ordered = [...items].sort((a, b) => {
      if (a.isSelected !== b.isSelected) return a.isSelected ? -1 : 1;
      if (a.isOwn !== b.isOwn) return a.isOwn ? -1 : 1;
      return (a.boat.rank || 99) - (b.boat.rank || 99);
    });

    ctx.save();
    ctx.textAlign = 'left';
    ctx.textBaseline = 'top';

    for (const it of ordered) {
      ctx.font = '600 10.5px -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif';
      const w1 = ctx.measureText(it.primary).width;
      ctx.font = '600 9.5px ui-monospace, SFMono-Regular, Menlo, monospace';
      const w2 = ctx.measureText(it.secondary).width;
      const boxW = Math.ceil(Math.max(w1, w2) + padX * 2 + 4);

      const candidates = [
        { x: it.x + 14, y: it.y - boxH / 2 },
        { x: it.x - boxW - 14, y: it.y - boxH / 2 },
        { x: it.x - boxW / 2, y: it.y - boxH - 16 },
        { x: it.x - boxW / 2, y: it.y + 16 },
        { x: it.x + 12, y: it.y - boxH - 12 },
        { x: it.x + 12, y: it.y + 12 },
        { x: it.x - boxW - 12, y: it.y - boxH - 12 },
        { x: it.x - boxW - 12, y: it.y + 12 },
        // Second ring for tightly bunched starts (connected with crisp leader line)
        { x: it.x - boxW / 2, y: it.y + 44 },
        { x: it.x - boxW / 2, y: it.y - boxH - 44 },
        { x: it.x + 24, y: it.y + 34 },
        { x: it.x - boxW - 24, y: it.y + 34 },
        { x: it.x + 24, y: it.y - boxH - 34 },
        { x: it.x - boxW - 24, y: it.y - boxH - 34 }
      ];

      let chosen = null;
      let bestOverlapScore = Infinity;

      for (const c of candidates) {
        const rect = { x: Math.round(c.x), y: Math.round(c.y), w: boxW, h: boxH };
        if (!inBounds(rect)) continue;
        let score = 0;
        for (const p of placed) {
          if (overlaps(rect, p)) score += 100;
        }
        for (const hb of hullBoxes) {
          if (overlaps(rect, hb)) score += 15;
        }
        if (score === 0) {
          chosen = rect;
          break;
        }
        if (score < bestOverlapScore) {
          bestOverlapScore = score;
          chosen = rect;
        }
      }

      if (!chosen) {
        chosen = {
          x: Math.round(Math.max(8, Math.min(bounds.w - boxW - 8, it.x + 14))),
          y: Math.round(Math.max(8, Math.min(bounds.h - boxH - 8, it.y - boxH / 2))),
          w: boxW,
          h: boxH
        };
      }
      placed.push(chosen);

      // Subtle leader line if nudged farther than default offset
      const cxBox = chosen.x + chosen.w / 2;
      const cyBox = chosen.y + chosen.h / 2;
      if (Math.hypot(cxBox - it.x, cyBox - it.y) > boxW * 0.5 + 18) {
        ctx.strokeStyle = pal.labelBorder;
        ctx.lineWidth = 1;
        ctx.beginPath();
        ctx.moveTo(it.x, it.y);
        ctx.lineTo(
          Math.max(chosen.x, Math.min(chosen.x + chosen.w, it.x)),
          Math.max(chosen.y, Math.min(chosen.y + chosen.h, it.y))
        );
        ctx.stroke();
      }

      // Crisp rounded label chip with subtle color edge
      ctx.fillStyle = pal.labelBg;
      ctx.strokeStyle = it.isSelected ? pal.accent : pal.labelBorder;
      ctx.lineWidth = it.isSelected ? 1.5 : 1;
      ctx.beginPath();
      ctx.roundRect(chosen.x, chosen.y, chosen.w, chosen.h, 4);
      ctx.fill();
      ctx.stroke();

      // Left semantic accent bar (2.5px)
      ctx.fillStyle = it.accentColor || pal.accent;
      ctx.fillRect(chosen.x + 1, chosen.y + 3, 2.5, chosen.h - 6);

      ctx.font = '600 10.5px -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif';
      ctx.fillStyle = pal.labelPrimary;
      ctx.fillText(it.primary, chosen.x + padX + 2, chosen.y + 3);

      ctx.font = '600 9.5px ui-monospace, SFMono-Regular, Menlo, monospace';
      ctx.fillStyle = it.secondaryColor || pal.labelSecondary;
      ctx.fillText(it.secondary, chosen.x + padX + 2, chosen.y + 15);
    }

    ctx.restore();
  }

  function hitTestFleet(screenX, screenY, projectedItems, maxDistPx) {
    const limit = maxDistPx || 28;
    let best = null;
    let bestD = limit;
    for (const it of projectedItems) {
      const d = Math.hypot(screenX - it.x, screenY - it.y);
      if (d < bestD) {
        bestD = d;
        best = it.boat;
      }
    }
    return best;
  }

  // Authoritative Fleet & Course Defaults (Manchester, MA & Newport, RI)
  const REGATTA_VENUES = {
    manchester: {
      id: "manchester",
      name: "Manchester YC Patton Bowl",
      shortName: "Manchester, MA",
      subtitle: "Sabre 36-2 \u00B7 PHRF 108 \u00B7 Manchester",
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
      subtitle: "Botin 44 \u00B7 PHRF -18 \u00B7 Newport",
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

  // Marine Vector Chart Polygons (Offline S-52 ENC Backup)
  const VENUE_CHARTS = {
    manchester: {
      name: "Manchester Harbor & Salem Sound",
      center: [42.5535, -70.7710],
      islands: [
        { name: "House Island", coords: [[42.5710,-70.7745],[42.5720,-70.7725],[42.5715,-70.7705],[42.5695,-70.7695],[42.5680,-70.7715],[42.5685,-70.7740]] },
        { name: "Ram Island", coords: [[42.5655,-70.7680],[42.5660,-70.7665],[42.5645,-70.7655],[42.5635,-70.7670]] },
        { name: "Little Misery", coords: [[42.5545,-70.7980],[42.5550,-70.7950],[42.5530,-70.7940],[42.5520,-70.7975]] },
        { name: "Great Misery", coords: [[42.5535,-70.7925],[42.5540,-70.7875],[42.5505,-70.7865],[42.5480,-70.7895],[42.5495,-70.7935]] },
        { name: "Bakers Island", coords: [[42.5395,-70.7885],[42.5400,-70.7830],[42.5355,-70.7815],[42.5330,-70.7850],[42.5350,-70.7895]] },
        { name: "Proctor Pt", coords: [[42.5740,-70.7900],[42.5750,-70.7820],[42.5765,-70.7760],[42.5755,-70.7680],[42.5770,-70.7620],[42.5830,-70.7600],[42.5850,-70.7950]] }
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
        { lat: 42.5620, lon: -70.7700, type: "green", label: 'G "1"' },
        { lat: 42.5500, lon: -70.7640, type: "red",   label: 'R "2" Bell' },
        { lat: 42.5670, lon: -70.7745, type: "can",   label: 'C "3"' },
        { lat: 42.5520, lon: -70.7705, type: "nun",   label: 'N "4"' },
        { lat: 42.5360, lon: -70.7860, type: "light", label: 'Bakers I. Lt' }
      ]
    },
    newport: {
      name: "Newport Harbor & Narragansett Bay",
      center: [41.4720, -71.3550],
      islands: [
        { name: "Fort Adams", coords: [[41.4550,-71.3550],[41.4620,-71.3630],[41.4750,-71.3580],[41.4780,-71.3480],[41.4820,-71.3380],[41.4720,-71.3280],[41.4550,-71.3320]] },
        { name: "Rose Island", coords: [[41.4985,-71.3455],[41.4990,-71.3415],[41.4945,-71.3405],[41.4940,-71.3445]] },
        { name: "Goat Island", coords: [[41.4910,-71.3290],[41.4915,-71.3265],[41.4835,-71.3260],[41.4830,-71.3285]] },
        { name: "Jamestown", coords: [[41.4550,-71.3780],[41.4750,-71.3750],[41.5050,-71.3720],[41.5150,-71.3700],[41.5150,-71.3950],[41.4550,-71.3950]] }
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
        { lat: 41.4520, lon: -71.3640, type: "red",   label: 'R "2" Bell' },
        { lat: 41.4620, lon: -71.3620, type: "green", label: 'G "3"' },
        { lat: 41.4760, lon: -71.3450, type: "can",   label: 'G "5" Gong' },
        { lat: 41.4860, lon: -71.3350, type: "red",   label: 'R "6"' },
        { lat: 41.4620, lon: -71.3630, type: "light", label: 'Castle Hill Lt' },
        { lat: 41.4960, lon: -71.3430, type: "light", label: 'Rose I. Lt' }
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

  // Accessible polite toast positioned in top-right on wide screens and above bottom nav on mobile
  function showToast(msg) {
    let toast = document.getElementById('marine-toast');
    if (!toast) {
      toast = document.createElement('div');
      toast.id = 'marine-toast';
      toast.setAttribute('role', 'status');
      toast.setAttribute('aria-live', 'polite');
      toast.style.cssText = [
        'position:fixed',
        'background:var(--toast-bg, #121923)',
        'color:var(--toast-fg, #f1f5f9)',
        'border:1px solid var(--toast-border, #2b384a)',
        'font-size:0.78rem',
        'font-weight:500',
        'padding:7px 14px',
        'border-radius:8px',
        'z-index:1000',
        'box-shadow:0 8px 24px rgba(0,0,0,0.38)',
        'pointer-events:none',
        'transition:opacity 0.16s ease',
        'opacity:0',
        'max-width:min(88vw, 360px)',
        'text-align:center',
        'white-space:nowrap',
        'overflow:hidden',
        'text-overflow:ellipsis'
      ].join(';');
      document.body.appendChild(toast);
    }
    if (window.innerWidth >= 700) {
      toast.style.top = '14px';
      toast.style.right = '16px';
      toast.style.bottom = 'auto';
      toast.style.left = 'auto';
      toast.style.transform = 'none';
    } else {
      toast.style.top = 'auto';
      toast.style.right = 'auto';
      toast.style.bottom = '82px';
      toast.style.left = '50%';
      toast.style.transform = 'translateX(-50%)';
    }
    toast.textContent = msg;
    toast.style.opacity = '1';
    clearTimeout(toast._timer);
    toast._timer = setTimeout(() => {
      toast.style.opacity = '0';
    }, 1800);
  }

  // Aligned EPSG:3857 projection + snapped WMS tile manager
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
      if (lastFailMs && Date.now() - lastFailMs < 8000) return;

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
      const pal = getChartPalette(theme);
      const isSun = theme === 'sunlight';
      const isNvis = theme === 'nvis';
      const chart = VENUE_CHARTS[venueId] || VENUE_CHARTS.manchester;

      maybeLoadTile(centerLat, centerLon, radiusNm);

      // 1. Water Base
      ctx.fillStyle = pal.water;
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
          ctx.filter = 'sepia(1) hue-rotate(-55deg) saturate(3) brightness(0.42)';
          ctx.globalAlpha = 0.65;
        } else {
          ctx.globalAlpha = isSun ? 0.92 : 0.44;
        }
        ctx.drawImage(wmsImg, dx - halfPx, dy - halfPx, halfPx * 2, halfPx * 2);
        ctx.restore();
      }

      const proj = (lat, lon) => project(lat, lon, centerLat, centerLon, rotDeg, w, h, radiusNm, panX, panY, courseUp);

      // 3. Offline S-52 Vector Backup ONLY when live WMS tile is not yet available
      if (!hasWms) {
        ctx.fillStyle = isSun ? 'rgba(186, 226, 244, 0.7)' : (isNvis ? '#1b0404' : '#0c1f31');
        ctx.strokeStyle = isSun ? '#7ab8d6' : (isNvis ? '#4a0b0b' : '#163b5a');
        ctx.lineWidth = 1.1;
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

        const landFill = isSun ? '#e2d7ae' : (isNvis ? '#260606' : '#152016');
        const landStroke = isSun ? '#85784c' : (isNvis ? '#7f1d1d' : '#2d4230');
        const landText = isSun ? '#574a24' : (isNvis ? '#f87171' : '#7ba07a');
        const labelPts = [];
        for (const isl of chart.islands) {
          ctx.fillStyle = landFill;
          ctx.strokeStyle = landStroke;
          ctx.lineWidth = 1.5;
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
        ctx.font = '600 10px -apple-system, BlinkMacSystemFont, sans-serif';
        for (const lbl of labelPts) {
          ctx.fillText(lbl.name, lbl.x, lbl.y);
        }

        ctx.fillStyle = isSun ? '#3b6480' : (isNvis ? '#7f1d1d' : '#3a5773');
        ctx.font = 'italic 10px ui-monospace, SFMono-Regular, monospace';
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
            ctx.lineWidth = 1.1;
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
            ctx.lineWidth = 1.1;
            ctx.stroke();
          } else if (b.type === 'light') {
            ctx.fillStyle = isNvis ? 'rgba(239,68,68,0.28)' : 'rgba(250,204,21,0.32)';
            ctx.beginPath();
            ctx.arc(p.x, p.y, 11, 0, Math.PI * 2);
            ctx.fill();
            ctx.fillStyle = isNvis ? '#ef4444' : '#facc15';
            ctx.beginPath();
            ctx.arc(p.x, p.y, 3.8, 0, Math.PI * 2);
            ctx.fill();
          }
          ctx.font = '600 9px ui-monospace, SFMono-Regular, monospace';
          drawHaloText(ctx, b.label, p.x + 8, p.y + 3, pal.labelSecondary, pal.labelHalo, 2.5);
        }
      }

      // 4. Radar Range Rings
      ctx.strokeStyle = pal.ring;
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
        if (res.ok && res.status === 200) okCount++;
      } catch (e) {}
    }
    return okCount;
  }

  // Safari fallback for <dialog closedby="any"> light-dismiss
  function installDialogLightDismissFallback() {
    if (typeof HTMLDialogElement === 'undefined' || ('closedBy' in HTMLDialogElement.prototype)) return;
    const outside = (e, dialog) => {
      const r = dialog.getBoundingClientRect();
      return e.clientX < r.left || e.clientX > r.right || e.clientY < r.top || e.clientY > r.bottom;
    };
    for (const dialog of document.querySelectorAll('dialog[closedby="any"]')) {
      let pressedOutside = false;
      dialog.addEventListener('pointerdown', (e) => { pressedOutside = outside(e, dialog); });
      dialog.addEventListener('pointerup', (e) => { if (pressedOutside && outside(e, dialog)) dialog.close(); });
    }
  }

  global.MarineShared = {
    escapeHtml,
    normDeg,
    normMark,
    formatDeg,
    formatTimer,
    formatDelta,
    geoDistNm,
    geoBearingDeg,
    stepLatLon,
    lonToMercX,
    latToMercY,
    calcStartLineBias,
    computeAutoZoom,
    getChartPalette,
    drawHaloText,
    drawBoatLabels,
    hitTestFleet,
    REGATTA_VENUES,
    VENUE_CHARTS,
    showToast,
    createChartManager,
    precacheVenueCharts,
    installDialogLightDismissFallback
  };
})(window);
