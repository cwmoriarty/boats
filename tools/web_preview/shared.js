// SailSight shared tactical sailing math, NOAA ENC projection, collision-free label engine,
// offline simulation physics, wind-shift trend SVG renderer, and UI helpers.
(function (global) {
  'use strict';

  const EARTH_RADIUS_NM = 3440.065;
  const MERC_RADIUS_M = 6378137.0;
  const METERS_PER_NM = 1852.0;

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
    const p1 = (lat1 * Math.PI) / 180.0;
    const p2 = (lat2 * Math.PI) / 180.0;
    const dLat = ((lat2 - lat1) * Math.PI) / 180.0;
    const dLon = ((((lon2 - lon1 + 540.0) % 360.0) - 180.0) * Math.PI) / 180.0;
    const s1 = Math.sin(dLat * 0.5);
    const s2 = Math.sin(dLon * 0.5);
    const a = Math.max(0, Math.min(1, s1 * s1 + Math.cos(p1) * Math.cos(p2) * s2 * s2));
    return 2.0 * EARTH_RADIUS_NM * Math.atan2(Math.sqrt(a), Math.sqrt(1.0 - a));
  }

  function geoBearingDeg(lat1, lon1, lat2, lon2) {
    const p1 = (lat1 * Math.PI) / 180.0;
    const p2 = (lat2 * Math.PI) / 180.0;
    const dLon = ((((lon2 - lon1 + 540.0) % 360.0) - 180.0) * Math.PI) / 180.0;
    const y = Math.sin(dLon) * Math.cos(p2);
    const x = Math.cos(p1) * Math.sin(p2) - Math.sin(p1) * Math.cos(p2) * Math.cos(dLon);
    return normDeg((Math.atan2(y, x) * 180.0) / Math.PI);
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

  function mercXToLon(x) {
    const raw = (x / MERC_RADIUS_M) * (180.0 / Math.PI);
    return (((raw + 180.0) % 360.0) + 360.0) % 360.0 - 180.0;
  }

  function mercYToLat(y) {
    const lat = (2.0 * Math.atan(Math.exp(y / MERC_RADIUS_M)) - Math.PI / 2.0) * (180.0 / Math.PI);
    return Math.max(-85.0, Math.min(85.0, lat));
  }

  // Ping-order-invariant line bias via projection of (Pin - RC) onto wind unit vector
  function calcStartLineBias(pinLat, pinLon, rcLat, rcLon, twdDeg, ownLat, ownLon, sogKn, countdownRemS) {
    const midLat = (pinLat + rcLat) * 0.5;
    const cosLat = Math.cos((midLat * Math.PI) / 180.0);
    const mPerDeg = (Math.PI / 180.0) * EARTH_RADIUS_NM * METERS_PER_NM;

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
      let nx = ty, ny = -tx;
      if (nx * wx + ny * wy < 0) {
        nx = -nx;
        ny = -ny;
      }
      const bx = (((ownLon - rcLon + 540.0) % 360.0) - 180.0) * mPerDeg * cosLat;
      const by = (ownLat - rcLat) * mPerDeg;
      const s = bx * tx + by * ty;
      const dCourse = bx * nx + by * ny;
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

  function calcCpa(ownLat, ownLon, ownSog, ownCog, tgtLat, tgtLon, tgtSog, tgtCog) {
    const midLat = (ownLat + tgtLat) * 0.5;
    const cosLat = Math.cos((midLat * Math.PI) / 180.0);
    const dLon = ((tgtLon - ownLon + 540.0) % 360.0) - 180.0;
    const dx = dLon * 60.0 * cosLat;
    const dy = (tgtLat - ownLat) * 60.0;
    const dist = Math.hypot(dx, dy);

    const ownRad = (ownCog * Math.PI) / 180.0;
    const tgtRad = (tgtCog * Math.PI) / 180.0;
    const vxRel = tgtSog * Math.sin(tgtRad) - ownSog * Math.sin(ownRad);
    const vyRel = tgtSog * Math.cos(tgtRad) - ownSog * Math.cos(ownRad);
    const vSq = vxRel * vxRel + vyRel * vyRel;
    if (vSq < 0.0001) return { cpaNm: dist, tcpaS: 0 };
    const tHr = -(dx * vxRel + dy * vyRel) / vSq;
    if (tHr < 0) return { cpaNm: dist, tcpaS: -1 };
    return {
      cpaNm: Math.hypot(dx + vxRel * tHr, dy + vyRel * tHr),
      tcpaS: tHr * 3600.0
    };
  }

  function computeAutoZoom(fleet, own) {
    if (!fleet || !own || fleet.length === 0) return 0.5;
    let maxDist = 0.16;
    for (const b of fleet) {
      if (b.is_own_ship) continue;
      const d = geoDistNm(own.lat, own.lon, b.lat, b.lon);
      if (Number.isFinite(d) && d <= 25.0 && d > maxDist) maxDist = d;
    }
    return Math.min(20.0, Math.max(0.32, maxDist * 1.38));
  }

  // Meteorological wind-shift calculation relative to running median (with tack lift/header sign)
  function computeTacticalWindShift(state, own) {
    const stbd = !!(own && own.starboard_tack);
    const optTwa = (state && state.polars && state.polars.opt_upwind_twa) || 42;
    const twd = (state && state.twd != null) ? Number(state.twd) : 0;
    const median = (state && state.twd_median != null) ? Number(state.twd_median) : twd;
    const targetHdg = stbd ? normDeg(twd - optTwa) : normDeg(twd + optTwa);

    // Positive metShift = wind veered right (clockwise); Negative = wind backed left
    let metShift = (state && state.twd_shift != null)
      ? Number(state.twd_shift)
      : (((twd - median + 540.0) % 360.0) - 180.0);

    // On Starboard tack, a right shift (veering, +) lifts the boat toward the windward mark.
    // On Port tack, a left shift (backing, -) lifts the boat toward the windward mark.
    const tackSignedDeg = stbd ? metShift : -metShift;
    const absDeg = Math.round(Math.abs(tackSignedDeg));
    const isLift = tackSignedDeg >= 0;
    return {
      metShiftDeg: metShift,
      tackSignedDeg,
      absDeg,
      isLift,
      medianDeg: median,
      targetHdg
    };
  }

  // Theme-consistent marine chart palette using milkweed.app green + neutral graphite surfaces.
  // Own boat hull uses high-contrast ivory (dark) / slate (sunlight) with a milkweed accent trim
  // so it never blends into green "Saving time" competitors.
  function getChartPalette(theme) {
    if (theme === 'sunlight') {
      return {
        water: '#dfeef6',
        ring: 'rgba(17, 17, 19, 0.14)',
        own: '#111113',
        ownTrim: '#2d6a4f',
        saving: '#16794c',
        losing: '#c92a2a',
        tie: '#a16207',
        selectedRing: '#2d6a4f',
        vector: 'rgba(17, 17, 19, 0.55)',
        labelPrimary: '#111113',
        labelSecondary: '#55555e',
        labelHalo: 'rgba(255, 255, 255, 0.94)',
        labelBg: 'rgba(255, 255, 255, 0.90)',
        labelBorder: 'rgba(0, 0, 0, 0.16)',
        startLine: '#c92a2a',
        pin: '#c2410c',
        rc: '#2d6a4f',
        mark: '#b45309',
        markStroke: '#111113',
        leeward: '#2d6a4f',
        layFill: 'rgba(45, 106, 79, 0.08)',
        layPort: 'rgba(201, 42, 42, 0.62)',
        layStbd: 'rgba(22, 121, 76, 0.62)',
        bubbleBg: 'rgba(255, 255, 255, 0.95)',
        bubbleBorder: 'rgba(0, 0, 0, 0.15)',
        bubbleText: '#111113',
        bubbleMuted: '#55555e',
        accent: '#2d6a4f',
        accentSoft: 'rgba(45, 106, 79, 0.11)',
        savingSoft: 'rgba(22, 121, 76, 0.12)',
        losingSoft: 'rgba(201, 42, 42, 0.12)',
        windArrow: '#b45309',
        markBug: '#2d6a4f',
        compassTick: 'rgba(17, 17, 19, 0.34)',
        compassText: '#55555e',
        compassCard: '#2d6a4f',
        bezel: '#d4d4d8',
        tide: '#2d6a4f',
        hazard: '#c92a2a'
      };
    }
    if (theme === 'nvis') {
      return {
        water: '#080101',
        ring: 'rgba(185, 28, 28, 0.24)',
        own: '#ff6b6b',
        ownTrim: '#ff3b30',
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
    // Dark Cockpit (neutral graphite + milkweed.app green)
    return {
      water: '#11161a',
      ring: 'rgba(255, 255, 255, 0.14)',
      own: '#f4f4f6',
      ownTrim: '#74c69d',
      saving: '#4cc38a',
      losing: '#ff6e73',
      tie: '#e5a000',
      selectedRing: '#74c69d',
      vector: 'rgba(244, 244, 246, 0.65)',
      labelPrimary: '#f4f4f6',
      labelSecondary: '#a8b0b8',
      labelHalo: 'rgba(12, 16, 18, 0.94)',
      labelBg: 'rgba(16, 20, 22, 0.90)',
      labelBorder: 'rgba(255, 255, 255, 0.16)',
      startLine: '#ff6e73',
      pin: '#f97316',
      rc: '#74c69d',
      mark: '#e5a000',
      markStroke: '#0c1012',
      leeward: '#74c69d',
      layFill: 'rgba(116, 198, 157, 0.10)',
      layPort: 'rgba(255, 110, 115, 0.64)',
      layStbd: 'rgba(76, 195, 138, 0.64)',
      bubbleBg: 'rgba(16, 20, 22, 0.92)',
      bubbleBorder: 'rgba(255, 255, 255, 0.15)',
      bubbleText: '#f4f4f6',
      bubbleMuted: '#a0a8b0',
      accent: '#74c69d',
      accentSoft: 'rgba(116, 198, 157, 0.14)',
      savingSoft: 'rgba(76, 195, 138, 0.14)',
      losingSoft: 'rgba(255, 110, 115, 0.16)',
      windArrow: '#e5a000',
      markBug: '#74c69d',
      compassTick: 'rgba(255, 255, 255, 0.34)',
      compassText: '#b8c0c8',
      compassCard: '#74c69d',
      bezel: '#27272a',
      tide: '#74c69d',
      hazard: '#ff6e73'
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

  // Screen-space collision-avoiding boat label layout + crisp 4px-grid pill rendering
  function drawBoatLabels(ctx, items, bounds, theme) {
    const pal = getChartPalette(theme);
    const padX = 8;
    const boxH = 28;
    const placed = [];

    function overlaps(a, b) {
      return !(a.x + a.w + 4 < b.x || b.x + b.w + 4 < a.x || a.y + a.h + 4 < b.y || b.y + b.h + 4 < a.y);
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

    const hullBoxes = items.map(it => ({ x: it.x - 10, y: it.y - 10, w: 20, h: 20 }));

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
      ctx.font = '500 9.5px ui-monospace, SFMono-Regular, Menlo, monospace';
      const w2 = ctx.measureText(it.secondary).width;
      const boxW = Math.ceil(Math.max(w1, w2) + padX * 2 + 4);

      const candidates = [
        { x: it.x + 16, y: it.y - boxH / 2 },
        { x: it.x - boxW - 16, y: it.y - boxH / 2 },
        { x: it.x - boxW / 2, y: it.y - boxH - 16 },
        { x: it.x - boxW / 2, y: it.y + 16 },
        { x: it.x + 12, y: it.y - boxH - 12 },
        { x: it.x + 12, y: it.y + 12 },
        { x: it.x - boxW - 12, y: it.y - boxH - 12 },
        { x: it.x - boxW - 12, y: it.y + 12 },
        { x: it.x - boxW / 2, y: it.y + 44 },
        { x: it.x - boxW / 2, y: it.y - boxH - 44 },
        { x: it.x + 24, y: it.y + 32 },
        { x: it.x - boxW - 24, y: it.y + 32 },
        { x: it.x + 24, y: it.y - boxH - 32 },
        { x: it.x - boxW - 24, y: it.y - boxH - 32 }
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
          x: Math.round(Math.max(8, Math.min(bounds.w - boxW - 8, it.x + 16))),
          y: Math.round(Math.max(8, Math.min(bounds.h - boxH - 8, it.y - boxH / 2))),
          w: boxW,
          h: boxH
        };
      }
      placed.push(chosen);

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

      ctx.fillStyle = pal.labelBg;
      ctx.strokeStyle = it.isSelected ? pal.accent : pal.labelBorder;
      ctx.lineWidth = it.isSelected ? 1.5 : 1;
      ctx.beginPath();
      ctx.roundRect(chosen.x, chosen.y, chosen.w, chosen.h, 6);
      ctx.fill();
      ctx.stroke();

      ctx.fillStyle = it.isOwn ? pal.ownTrim : (it.accentColor || pal.accent);
      ctx.fillRect(chosen.x + 2, chosen.y + 4, 2.5, chosen.h - 8);

      ctx.font = '600 10.5px -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif';
      ctx.fillStyle = pal.labelPrimary;
      ctx.fillText(it.primary, chosen.x + padX + 2, chosen.y + 4);

      ctx.font = '500 9.5px ui-monospace, SFMono-Regular, Menlo, monospace';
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

  const GOVERNMENT_BUOYS = {
    manchester: [
      { id: 'G1', name: 'G "1" House Island', lat: 42.5620, lon: -70.7700 },
      { id: 'R2', name: 'R "2" Gales Ledge Bell', lat: 42.5500, lon: -70.7640 },
      { id: 'C3', name: 'C "3" West Beach', lat: 42.5670, lon: -70.7745 },
      { id: 'N4', name: 'N "4" Channel', lat: 42.5520, lon: -70.7705 },
      { id: 'MISERY', name: 'G "5" Great Misery', lat: 42.5495, lon: -70.7935 },
      { id: 'BAKERS', name: 'RG "BI" Bakers Island', lat: 42.5360, lon: -70.7860 }
    ],
    newport: [
      { id: 'R2', name: 'R "2" Brenton Reef Bell', lat: 41.4520, lon: -71.3640 },
      { id: 'G3', name: 'G "3" Castle Hill', lat: 41.4620, lon: -71.3620 },
      { id: 'G5', name: 'G "5" Fort Adams Gong', lat: 41.4760, lon: -71.3450 },
      { id: 'R6', name: 'R "6" Goat Island', lat: 41.4860, lon: -71.3350 },
      { id: 'ROSE', name: 'GR "RI" Rose Island', lat: 41.4960, lon: -71.3430 },
      { id: 'DUMPLINGS', name: 'G "7" Dumplings', lat: 41.4780, lon: -71.3680 }
    ]
  };

  const COURSE_PRESETS = {
    manchester: {
      windward_leeward: {
        label: 'Windward-Leeward (2 marks)',
        waypoints: [
          { name: 'Gales Point Mark', lat: 42.5565, lon: -70.7715 },
          { name: 'Gales Ledge Gate', lat: 42.5365, lon: -70.7715 }
        ]
      },
      gov_triangle: {
        label: 'Government Triangle (3 buoys)',
        waypoints: [
          { name: 'C "3" West Beach', lat: 42.5670, lon: -70.7745 },
          { name: 'G "5" Great Misery', lat: 42.5495, lon: -70.7935 },
          { name: 'R "2" Gales Ledge Bell', lat: 42.5500, lon: -70.7640 }
        ]
      },
      around_islands: {
        label: 'Around the Islands (4 buoys)',
        waypoints: [
          { name: 'G "1" House Island', lat: 42.5620, lon: -70.7700 },
          { name: 'G "5" Great Misery', lat: 42.5495, lon: -70.7935 },
          { name: 'RG "BI" Bakers Island', lat: 42.5360, lon: -70.7860 },
          { name: 'N "4" Channel', lat: 42.5520, lon: -70.7705 }
        ]
      }
    },
    newport: {
      windward_leeward: {
        label: 'Windward-Leeward (2 marks)',
        waypoints: [
          { name: 'Rose Island', lat: 41.4920, lon: -71.3520 },
          { name: 'Brenton Cove', lat: 41.4580, lon: -71.3550 }
        ]
      },
      gov_triangle: {
        label: 'Government Triangle (3 buoys)',
        waypoints: [
          { name: 'GR "RI" Rose Island', lat: 41.4960, lon: -71.3430 },
          { name: 'G "7" Dumplings', lat: 41.4780, lon: -71.3680 },
          { name: 'G "3" Castle Hill', lat: 41.4620, lon: -71.3620 }
        ]
      },
      around_islands: {
        label: 'Around the Islands (4 buoys)',
        waypoints: [
          { name: 'GR "RI" Rose Island', lat: 41.4960, lon: -71.3430 },
          { name: 'R "6" Goat Island', lat: 41.4860, lon: -71.3350 },
          { name: 'R "2" Brenton Reef Bell', lat: 41.4520, lon: -71.3640 },
          { name: 'G "5" Fort Adams Gong', lat: 41.4760, lon: -71.3450 }
        ]
      }
    }
  };

  const POLAR_PRESETS = {
    sabre36: {
      boat_class: 'Sabre 36-2',
      tws: [6, 8, 10, 12, 14, 16, 20],
      twa: [35, 40, 45, 52, 60, 75, 90, 110, 120, 135, 150, 165],
      speed: [
        [4.1, 4.8, 5.2, 5.5, 5.8, 6.0, 6.0, 5.9, 5.6, 5.0, 4.3, 3.6],
        [5.1, 5.8, 6.2, 6.5, 6.8, 7.0, 7.0, 6.9, 6.6, 6.1, 5.4, 4.6],
        [5.7, 6.4, 6.8, 7.1, 7.4, 7.6, 7.7, 7.6, 7.4, 6.9, 6.3, 5.5],
        [6.0, 6.7, 7.1, 7.4, 7.7, 7.9, 8.1, 8.1, 8.0, 7.6, 7.0, 6.3],
        [6.2, 6.9, 7.3, 7.6, 7.9, 8.2, 8.4, 8.5, 8.4, 8.1, 7.6, 6.9],
        [6.3, 7.0, 7.4, 7.7, 8.0, 8.4, 8.7, 8.9, 8.8, 8.5, 8.1, 7.5],
        [6.4, 7.1, 7.5, 7.8, 8.2, 8.6, 9.1, 9.4, 9.5, 9.3, 8.9, 8.3]
      ]
    },
    j105: {
      boat_class: 'J/105',
      tws: [6, 8, 10, 12, 14, 16, 20],
      twa: [38, 42, 46, 52, 60, 75, 90, 110, 125, 140, 152, 168],
      speed: [
        [4.5, 5.1, 5.4, 5.8, 6.1, 6.3, 6.2, 6.0, 5.6, 5.0, 4.3, 3.5],
        [5.4, 6.0, 6.3, 6.7, 7.0, 7.2, 7.3, 7.2, 6.9, 6.4, 5.7, 4.7],
        [5.9, 6.5, 6.8, 7.2, 7.5, 7.8, 8.0, 8.1, 7.9, 7.5, 6.9, 5.8],
        [6.2, 6.7, 7.0, 7.4, 7.8, 8.2, 8.5, 8.8, 8.7, 8.5, 7.9, 6.8],
        [6.4, 6.9, 7.2, 7.6, 8.0, 8.5, 9.0, 9.5, 9.6, 9.4, 8.9, 7.7],
        [6.5, 7.0, 7.3, 7.7, 8.2, 8.8, 9.5, 10.3, 10.7, 10.6, 10.0, 8.6],
        [6.6, 7.1, 7.5, 7.9, 8.5, 9.3, 10.4, 11.8, 12.6, 12.8, 12.1, 10.4]
      ]
    },
    tp52: {
      boat_class: 'TP52',
      tws: [6, 8, 10, 12, 14, 16, 20],
      twa: [34, 38, 42, 50, 60, 75, 90, 110, 125, 140, 152, 166],
      speed: [
        [6.4, 7.1, 7.5, 8.1, 8.6, 9.1, 9.3, 9.4, 9.1, 8.4, 7.3, 6.0],
        [7.5, 8.2, 8.6, 9.2, 9.8, 10.4, 10.9, 11.3, 11.2, 10.6, 9.5, 7.9],
        [8.1, 8.8, 9.2, 9.8, 10.5, 11.4, 12.2, 13.0, 13.3, 12.8, 11.7, 9.8],
        [8.4, 9.1, 9.5, 10.2, 11.0, 12.2, 13.4, 14.6, 15.3, 15.0, 13.9, 11.8],
        [8.6, 9.3, 9.8, 10.5, 11.5, 13.0, 14.5, 16.2, 17.2, 17.1, 16.0, 13.7],
        [8.8, 9.5, 10.0, 10.8, 12.0, 13.8, 15.6, 17.8, 19.1, 19.2, 18.1, 15.6],
        [9.0, 9.7, 10.3, 11.3, 12.8, 15.0, 17.4, 20.4, 22.2, 22.6, 21.5, 18.8]
      ]
    }
  };

  function evalPolarSpeed(polarTbl, twsKn, twaDeg) {
    const tbl = (polarTbl && Array.isArray(polarTbl.tws) && polarTbl.tws.length >= 2) ? polarTbl : POLAR_PRESETS.sabre36;
    const twsG = tbl.tws;
    const twaG = tbl.twa;
    const spdG = tbl.speed;
    const rawTws = Number.isFinite(Number(twsKn)) ? Number(twsKn) : twsG[0];
    const lightScale = (rawTws < twsG[0] && twsG[0] > 0.1) ? Math.max(0, rawTws / twsG[0]) : 1.0;
    const tws = Math.max(twsG[0], Math.min(twsG[twsG.length - 1], rawTws));

    const absTwa = Number.isFinite(Number(twaDeg)) ? Math.abs(Number(twaDeg)) : twaG[0];
    let pinchScale = 1.0;
    if (absTwa < twaG[0] && twaG[0] > 0.1) {
      const r = Math.max(0, absTwa / twaG[0]);
      pinchScale = r * r;
    }
    const twa = Math.max(twaG[0], Math.min(twaG[twaG.length - 1], absTwa));

    let si = 0;
    while (si + 2 < twsG.length && twsG[si + 1] <= tws) si++;
    let ai = 0;
    while (ai + 2 < twaG.length && twaG[ai + 1] <= twa) ai++;

    const dw = twsG[si + 1] - twsG[si];
    const da = twaG[ai + 1] - twaG[ai];
    const u = dw > 1e-4 ? (tws - twsG[si]) / dw : 0;
    const v = da > 1e-4 ? (twa - twaG[ai]) / da : 0;
    const p00 = spdG[si][ai], p01 = spdG[si][ai + 1];
    const p10 = spdG[si + 1][ai], p11 = spdG[si + 1][ai + 1];
    const base = (1 - u) * ((1 - v) * p00 + v * p01) + u * ((1 - v) * p10 + v * p11);
    return base * lightScale * pinchScale;
  }

  function solvePolarVmgAngles(polarTbl, twsKn) {
    let bestUp = -1, upTwa = 42, upSpd = 6.5;
    for (let deg = 30; deg <= 72; deg++) {
      const spd = evalPolarSpeed(polarTbl, twsKn, deg);
      const vmg = spd * Math.cos((deg * Math.PI) / 180.0);
      if (vmg > bestUp) { bestUp = vmg; upTwa = deg; upSpd = spd; }
    }
    let bestDn = -1, dnTwa = 146;
    for (let deg = 115; deg <= 178; deg++) {
      const spd = evalPolarSpeed(polarTbl, twsKn, deg);
      const vmg = -spd * Math.cos((deg * Math.PI) / 180.0);
      if (vmg > bestDn) { bestDn = vmg; dnTwa = deg; }
    }
    return { optUpwindTwa: upTwa, optDownwindTwa: dnTwa, targetUpwindSog: upSpd };
  }

  function splitCsvRow(line) {
    let tabs = 0, semis = 0, commas = 0, inQ = false;
    for (let i = 0; i < line.length; i++) {
      const ch = line[i];
      if (ch === '"') inQ = !inQ;
      else if (!inQ) {
        if (ch === '\t') tabs++;
        else if (ch === ';') semis++;
        else if (ch === ',') commas++;
      }
    }
    const delim = (tabs > 0 && tabs >= commas && tabs >= semis) ? '\t' : (semis > commas ? ';' : ',');
    const out = [];
    let cur = '';
    inQ = false;
    for (let i = 0; i < line.length; i++) {
      const ch = line[i];
      if (ch === '"') {
        if (inQ && line[i + 1] === '"') { cur += '"'; i++; }
        else inQ = !inQ;
      } else if (!inQ && ch === delim) {
        out.push(cur.trim().replace(/^['"]|['"]$/g, '').trim());
        cur = '';
      } else {
        cur += ch;
      }
    }
    out.push(cur.trim().replace(/^['"]|['"]$/g, '').trim());
    return out;
  }

  function parsePolarCsv(csvText, boatClass) {
    if (!csvText || typeof csvText !== 'string') throw new Error('Polar CSV is empty');
    let twsCols = [];
    const rowsByTwa = new Map();
    for (const raw of csvText.split(/\r?\n/)) {
      const line = raw.trim();
      if (!line || line.startsWith('#') || line.startsWith('!')) continue;
      const parts = splitCsvRow(line);
      if (parts.length < 3) continue;
      if (!twsCols.length) {
        const cand = [];
        for (let i = 1; i < parts.length && cand.length < 16; i++) {
          const w = Number(parts[i]);
          if (Number.isFinite(w) && w > 0 && w <= 60 && (!cand.length || w > cand[cand.length - 1])) cand.push(w);
          else break;
        }
        if (cand.length >= 2) twsCols = cand;
        continue;
      }
      const twa = Number(parts[0]);
      if (!Number.isFinite(twa) || twa <= 0 || twa > 180) continue;
      const spds = [];
      for (let s = 0; s < twsCols.length; s++) {
        const v = Number(parts[s + 1]);
        spds.push(Number.isFinite(v) && v >= 0 && v <= 50 ? v : 0);
      }
      rowsByTwa.set(Math.round(twa * 100) / 100, spds);
    }
    if (twsCols.length < 2 || rowsByTwa.size < 3) {
      throw new Error('Polar table needs at least 2 wind speeds and 3 wind angles');
    }
    const sortedTwas = Array.from(rowsByTwa.keys()).sort((a, b) => a - b).slice(0, 24);
    const speed = twsCols.map((_, sIdx) => sortedTwas.map(a => rowsByTwa.get(a)[sIdx]));
    return {
      boat_class: String(boatClass || 'Custom Polar').trim().slice(0, 28) || 'Custom Polar',
      tws: twsCols,
      twa: sortedTwas,
      speed,
      custom: true
    };
  }

  function hashScratchMmsi(name, sailNo) {
    let h = 2166136261 >>> 0;
    for (const part of [name || '', sailNo || '']) {
      for (let i = 0; i < part.length; i++) {
        const ch = part[i];
        if (!/\s/.test(ch)) {
          h ^= ch.toUpperCase().charCodeAt(0);
          h = Math.imul(h, 16777619) >>> 0;
        }
      }
      h ^= 124;
      h = Math.imul(h, 16777619) >>> 0;
    }
    return 369900000 + (h % 89999) + 1;
  }

  function parseScratchSheetCsv(csvText) {
    if (!csvText || typeof csvText !== 'string') return [];
    let colName = -1, colSail = -1, colModel = -1, colPhrf = -1, colMmsi = -1;
    let headerChecked = false;
    const out = [];
    for (const raw of csvText.split(/\r?\n/)) {
      const line = raw.trim();
      if (!line || line.startsWith('#')) continue;
      const fields = splitCsvRow(line);
      if (fields.length < 2) continue;
      if (!headerChecked) {
        headerChecked = true;
        const low = fields.map(f => f.toLowerCase());
        if (low.some(f => f.includes('phrf') || f.includes('rating') || f.includes('handicap') || f === 'tod' || f.includes('mmsi') || f.includes('boat') || f.includes('yacht'))) {
          low.forEach((f, idx) => {
            if (colMmsi < 0 && f.includes('mmsi')) colMmsi = idx;
            else if (colPhrf < 0 && (f.includes('phrf') || f.includes('rating') || f.includes('handicap') || f === 'tod')) colPhrf = idx;
            else if (colSail < 0 && f.includes('sail')) colSail = idx;
            else if (colModel < 0 && (f.includes('type') || f.includes('model') || f.includes('design') || f.includes('make') || f === 'class')) colModel = idx;
            else if (colName < 0 && (f.includes('boat') || f.includes('yacht') || f.includes('name'))) colName = idx;
          });
          continue;
        }
      }
      let name = '', sailNo = '', model = '', phrfVal = NaN, mmsi = 0;
      if (colName >= 0 || colPhrf >= 0) {
        if (colName >= 0 && colName < fields.length) name = fields[colName];
        if (colSail >= 0 && colSail < fields.length) sailNo = fields[colSail];
        if (colModel >= 0 && colModel < fields.length) model = fields[colModel];
        if (colPhrf >= 0 && colPhrf < fields.length && fields[colPhrf] !== '') phrfVal = Math.round(Number(fields[colPhrf]));
        if (colMmsi >= 0 && colMmsi < fields.length) {
          const mv = Math.round(Number(fields[colMmsi]));
          if (Number.isFinite(mv) && mv >= 100000000 && mv <= 999999999) mmsi = mv;
        }
      } else {
        name = fields[0];
        if (fields.length === 2) phrfVal = Math.round(Number(fields[1]));
        else if (fields.length === 3) { sailNo = fields[1]; phrfVal = Math.round(Number(fields[2])); }
        else {
          sailNo = fields[1];
          model = fields[2];
          phrfVal = Math.round(Number(fields[3]));
          if (fields.length >= 5) {
            const mv = Math.round(Number(fields[4]));
            if (Number.isFinite(mv) && mv >= 100000000 && mv <= 999999999) mmsi = mv;
          }
        }
      }
      if (!name || !Number.isFinite(phrfVal) || phrfVal < -250 || phrfVal > 2000) continue;
      if (!mmsi) mmsi = hashScratchMmsi(name, sailNo);
      out.push({
        mmsi,
        name: name.slice(0, 24),
        sail_no: sailNo.slice(0, 14),
        model: (model || 'Scratch Entry').slice(0, 24),
        phrf: phrfVal
      });
    }
    return out;
  }

  function computeTrackDebrief(points, tacks, gybes) {
    const pts = Array.isArray(points) ? points : [];
    let distNm = 0;
    for (let i = 1; i < pts.length; i++) {
      const d = geoDistNm(pts[i - 1].lat, pts[i - 1].lon, pts[i].lat, pts[i].lon);
      if (d < 1.0) distNm += d;
    }
    const durS = pts.length >= 2 ? Math.max(0, Math.round((pts[pts.length - 1].ts - pts[0].ts))) : 0;
    const avgSog = pts.length ? pts.reduce((a, p) => a + (Number(p.sog) || 0), 0) / pts.length : 0;
    const maxSog = pts.length ? Math.max(...pts.map(p => Number(p.sog) || 0)) : 0;
    const avgVmc = pts.length ? pts.reduce((a, p) => a + (Number(p.vmc) || 0), 0) / pts.length : 0;
    const avgPol = pts.length ? pts.reduce((a, p) => a + (Number(p.polar_pct) || 0), 0) / pts.length : 0;
    return {
      samples: pts.length,
      duration_s: durS,
      distance_nm: Math.round(distNm * 100) / 100,
      tacks: Number(tacks) || 0,
      gybes: Number(gybes) || 0,
      avg_sog: Math.round(avgSog * 100) / 100,
      max_sog: Math.round(maxSog * 100) / 100,
      avg_vmc: Math.round(avgVmc * 100) / 100,
      avg_polar_pct: Math.round(avgPol * 10) / 10
    };
  }

  function buildGpxXml(state, points) {
    const pts = Array.isArray(points) ? points : (state && Array.isArray(state._trackPoints) ? state._trackPoints : []);
    const c = (state && state.course) || {};
    const wps = Array.isArray(c.waypoints) ? c.waypoints : [c.windward, c.leeward].filter(Boolean);
    const own = (state && Array.isArray(state.fleet) && (state.fleet.find(b => b.is_own_ship) || state.fleet[0])) || { name: 'SailSight' };
    const title = `${(state && state.venue_name) || 'SailSight Regatta'} - ${own.name || 'Own Ship'}`;
    const lines = [
      '<?xml version="1.0" encoding="UTF-8"?>',
      '<gpx version="1.1" creator="SailSight" xmlns="http://www.topografix.com/GPX/1/1">',
      `  <metadata><name>${escapeHtml(title)}</name></metadata>`
    ];
    if (c.pin && Number.isFinite(Number(c.pin.lat))) {
      lines.push(`  <wpt lat="${Number(c.pin.lat).toFixed(6)}" lon="${Number(c.pin.lon).toFixed(6)}"><name>Start Pin</name></wpt>`);
    }
    if (c.rc && Number.isFinite(Number(c.rc.lat))) {
      lines.push(`  <wpt lat="${Number(c.rc.lat).toFixed(6)}" lon="${Number(c.rc.lon).toFixed(6)}"><name>RC Boat</name></wpt>`);
    }
    wps.forEach((wp, i) => {
      if (wp && Number.isFinite(Number(wp.lat)) && Number.isFinite(Number(wp.lon))) {
        lines.push(`  <wpt lat="${Number(wp.lat).toFixed(6)}" lon="${Number(wp.lon).toFixed(6)}"><name>${escapeHtml(`M${i + 1} ${wp.name || 'Mark'}`)}</name></wpt>`);
      }
    });
    lines.push(`  <trk><name>${escapeHtml(own.name || 'SailSight')} Track</name><trkseg>`);
    for (const p of pts) {
      const iso = new Date((Number(p.ts) || Date.now() / 1000) * 1000).toISOString().replace(/\.\d{3}Z$/, 'Z');
      lines.push(`    <trkpt lat="${Number(p.lat).toFixed(6)}" lon="${Number(p.lon).toFixed(6)}"><time>${iso}</time><speed>${((Number(p.sog) || 0) * 0.514444).toFixed(2)}</speed><course>${(Number(p.cog) || 0).toFixed(1)}</course></trkpt>`);
    }
    lines.push('  </trkseg></trk>', '</gpx>');
    return lines.join('\n');
  }

  const REGATTA_VENUES = {
    manchester: {
      id: 'manchester',
      name: 'Manchester YC Patton Bowl',
      shortName: 'Manchester, MA',
      subtitle: 'Sabre 36-2 \u00B7 PHRF 108 \u00B7 Manchester',
      twd: 10.0,
      tws: 14.0,
      center: [42.5450, -70.7710],
      marks: {
        windward: { name: 'Gales Point Mark', lat: 42.5565, lon: -70.7715 },
        leeward:  { name: 'Gales Ledge Gate', lat: 42.5365, lon: -70.7715 },
        rc:       { name: 'RC Gales', lat: 42.5450, lon: -70.7685 },
        pin:      { name: 'Pin Gales', lat: 42.5450, lon: -70.7745 }
      },
      fleet: [
        { mmsi: 368000001, sail_no: 'USA 228', name: 'Kahala', model: 'Sabre 36-2', phrf: 108,
          lat: 42.5495, lon: -70.7715, sog: 6.5, cog: 328.0, heading: 332.0, is_own_ship: true,
          starboard_tack: true, leg_idx: 0, dtm: 0.45, vmc: 5.9, dist_delta_m: 0, corrected_delta_s: 0, status: 'TIE', rank: 2 },
        { mmsi: 368000002, sail_no: 'USA 32767', name: 'Osprey', model: 'C&C 44', phrf: 69,
          lat: 42.5518, lon: -70.7735, sog: 7.2, cog: 330.0, heading: 334.0, is_own_ship: false,
          starboard_tack: true, leg_idx: 0, dtm: 0.34, vmc: 6.6, dist_delta_m: -200, corrected_delta_s: -26, status: 'LOSING TIME', rank: 1 },
        { mmsi: 368000003, sail_no: 'USA 73335', name: 'Mischief', model: 'Frers 38', phrf: 81,
          lat: 42.5502, lon: -70.7695, sog: 6.9, cog: 48.0, heading: 44.0, is_own_ship: false,
          starboard_tack: false, leg_idx: 0, dtm: 0.42, vmc: 6.1, dist_delta_m: -55, corrected_delta_s: 12, status: 'TIE', rank: 3 },
        { mmsi: 368000004, sail_no: 'USA 30493', name: 'Incentive', model: 'Peterson 34', phrf: 120,
          lat: 42.5480, lon: -70.7705, sog: 6.1, cog: 329.0, heading: 333.0, is_own_ship: false,
          starboard_tack: true, leg_idx: 0, dtm: 0.54, vmc: 5.5, dist_delta_m: 165, corrected_delta_s: 34, status: 'SAVING TIME', rank: 4 },
        { mmsi: 368000005, sail_no: 'USA 227', name: 'Puffin', model: 'Pearson 10M', phrf: 150,
          lat: 42.5462, lon: -70.7725, sog: 5.4, cog: 46.0, heading: 42.0, is_own_ship: false,
          starboard_tack: false, leg_idx: 0, dtm: 0.65, vmc: 4.7, dist_delta_m: 370, corrected_delta_s: 68, status: 'SAVING TIME', rank: 5 }
      ]
    },
    newport: {
      id: 'newport',
      name: 'Newport Grand Prix',
      shortName: 'Newport, RI',
      subtitle: 'Botin 44 \u00B7 PHRF -18 \u00B7 Newport',
      twd: 20.0,
      tws: 16.0,
      center: [41.4720, -71.3550],
      marks: {
        windward: { name: 'Rose Island', lat: 41.4920, lon: -71.3520 },
        leeward:  { name: 'Brenton Cove', lat: 41.4580, lon: -71.3550 },
        rc:       { name: 'RC Brenton', lat: 41.4680, lon: -71.3580 },
        pin:      { name: 'Pin Brenton', lat: 41.4680, lon: -71.3650 }
      },
      fleet: [
        { mmsi: 368154000, sail_no: 'USA 4401', name: 'Interlodge IV', model: 'Botin 44 IRC', phrf: -18,
          lat: 41.4720, lon: -71.3580, sog: 7.8, cog: 339.0, heading: 341.0, is_own_ship: true,
          starboard_tack: true, leg_idx: 0, dtm: 1.25, vmc: 7.4, dist_delta_m: 0, corrected_delta_s: 0, status: 'TIE', rank: 2 },
        { mmsi: 368214000, sail_no: 'USA 52001', name: 'Vesper', model: 'TP52', phrf: -66,
          lat: 41.4760, lon: -71.3550, sog: 8.5, cog: 341.0, heading: 343.0, is_own_ship: false,
          starboard_tack: true, leg_idx: 0, dtm: 1.02, vmc: 8.1, dist_delta_m: -425, corrected_delta_s: -42, status: 'LOSING TIME', rank: 1 },
        { mmsi: 367741230, sail_no: 'USA 4210', name: 'Spackler', model: 'Swan 42 Club', phrf: 30,
          lat: 41.4705, lon: -71.3610, sog: 7.3, cog: 62.0, heading: 59.0, is_own_ship: false,
          starboard_tack: false, leg_idx: 0, dtm: 1.38, vmc: 6.4, dist_delta_m: 240, corrected_delta_s: 38, status: 'SAVING TIME', rank: 4 },
        { mmsi: 367469000, sail_no: 'USA 7201', name: 'Bella Mente', model: 'Maxi 72', phrf: -90,
          lat: 41.4810, lon: -71.3520, sog: 9.4, cog: 342.0, heading: 344.0, is_own_ship: false,
          starboard_tack: true, leg_idx: 0, dtm: 0.72, vmc: 9.0, dist_delta_m: -980, corrected_delta_s: 15, status: 'TIE', rank: 3 },
        { mmsi: 368001200, sail_no: 'US 26', name: 'Courageous', model: '12-Metre', phrf: 12,
          lat: 41.4680, lon: -71.3590, sog: 7.5, cog: 64.0, heading: 61.0, is_own_ship: false,
          starboard_tack: false, leg_idx: 0, dtm: 1.45, vmc: 6.5, dist_delta_m: 370, corrected_delta_s: 52, status: 'SAVING TIME', rank: 5 }
      ]
    }
  };

  // Full client-side simulation fallback when offline or disconnected from race_sim.py / ESP32
  function stepSimulatedFleet(state, dtSec, venueId) {
    const dt = Number.isFinite(dtSec) && dtSec > 0 ? dtSec : 1.0;
    const vDef = REGATTA_VENUES[venueId] || REGATTA_VENUES.manchester;
    const marks = state.marks || state.course || vDef.marks;
    const ww = normMark(marks.windward, vDef.marks.windward);
    const lw = normMark(marks.leeward, vDef.marks.leeward);
    const pin = normMark(marks.pin, vDef.marks.pin);
    const rc = normMark(marks.rc, vDef.marks.rc);
    const wps = (state.course && Array.isArray(state.course.waypoints) && state.course.waypoints.length > 0)
      ? state.course.waypoints.map((m, i) => normMark(m, { name: `M${i + 1}`, lat: ww.lat, lon: ww.lon }))
      : [ww, lw];
    const nWp = wps.length;

    state._simT = (state._simT || 0) + dt;
    if (!state._realWind) {
      const baseTwd = state._baseTwd != null ? state._baseTwd : (vDef.twd || 10.0);
      state._baseTwd = baseTwd;
      state.twd = normDeg(baseTwd + 8.0 * Math.sin(state._simT / 15.0));
    } else {
      state.twd = normDeg(Number(state.twd) || 0);
    }
    const tws = Number(state.tws) >= 0 ? Number(state.tws) : (vDef.tws || 12.0);
    state.tws = tws;
    if (state.twd_median == null) state.twd_median = state.twd;
    else {
      const diff = ((state.twd - state.twd_median + 540.0) % 360.0) - 180.0;
      state.twd_median = normDeg(state.twd_median + diff * 0.02);
    }
    state.twd_shift = Math.round((((state.twd - state.twd_median + 540.0) % 360.0) - 180.0) * 10) / 10;

    const nowSec = Math.floor(Date.now() / 1000);
    if (!Array.isArray(state.wind_history)) state.wind_history = [];
    if (!state._lastHistSec || nowSec - state._lastHistSec >= 5) {
      state._lastHistSec = nowSec;
      state.wind_history.push({ t: nowSec, twd: Math.round(state.twd * 10) / 10, shift: state.twd_shift });
      if (state.wind_history.length > 180) state.wind_history.shift();
    }

    const setDeg = (state.current && state.current.set != null) ? state.current.set : 132.0;
    const driftKn = (state.current && state.current.drift != null) ? state.current.drift : 0.6;
    const polTbl = state._polarTable || POLAR_PRESETS.sabre36;
    const vmgAngles = solvePolarVmgAngles(polTbl, tws);

    for (const b of state.fleet) {
      if (b.leg_idx == null) b.leg_idx = 0;
      const tgt = wps[b.leg_idx % nWp];
      const brgToMark = geoBearingDeg(b.lat, b.lon, tgt.lat, tgt.lon);
      const upwind = Math.abs(((brgToMark - state.twd + 540.0) % 360.0) - 180.0) <= 95.0;

      if (!b._gpsControlled) {
        const targetTwa = upwind ? vmgAngles.optUpwindTwa : vmgAngles.optDownwindTwa;
        const baseSpd = Math.max(4.4, Math.min(11.5, 6.5 - ((b.phrf || 100) - 108) * 0.013)) * (upwind ? 1.0 : 1.15);
        b.heading = b.starboard_tack ? normDeg(state.twd - targetTwa) : normDeg(state.twd + targetTwa);
        const axis = upwind ? state.twd : normDeg(state.twd + 180.0);
        const cross = ((brgToMark - axis + 540.0) % 360.0) - 180.0;
        if (upwind) {
          if ((b.starboard_tack && cross > 30) || (!b.starboard_tack && cross < -30)) b.starboard_tack = !b.starboard_tack;
        } else {
          if ((b.starboard_tack && cross < -35) || (!b.starboard_tack && cross > 35)) b.starboard_tack = !b.starboard_tack;
        }
        const leeway = b.starboard_tack ? -3.0 : 3.0;
        const wtRad = (normDeg(b.heading + leeway) * Math.PI) / 180.0;
        const setRad = (setDeg * Math.PI) / 180.0;
        const gx = baseSpd * Math.sin(wtRad) + driftKn * Math.sin(setRad);
        const gy = baseSpd * Math.cos(wtRad) + driftKn * Math.cos(setRad);
        b.sog = Math.round(Math.hypot(gx, gy) * 10) / 10;
        b.cog = normDeg((Math.atan2(gx, gy) * 180.0) / Math.PI);
        const [nLat, nLon] = stepLatLon(b.lat, b.lon, b.cog, b.sog, dt);
        b.lat = nLat;
        b.lon = nLon;
      } else {
        const dir = Number.isFinite(Number(b.heading)) ? Number(b.heading) : Number(b.cog) || 0;
        const rel = (dir - state.twd + 360.0) % 360.0;
        const distHead = rel <= 180.0 ? rel : 360.0 - rel;
        const distDead = Math.abs(rel - 180.0);
        if (distHead > 2.0 && distDead > 2.0) {
          b.starboard_tack = (rel >= 180.0);
        }
      }

      b.dtm = geoDistNm(b.lat, b.lon, tgt.lat, tgt.lon);
      if (b.dtm < 0.025) {
        b.leg_idx += 1;
        const nextTgt = wps[b.leg_idx % nWp];
        b.dtm = geoDistNm(b.lat, b.lon, nextTgt.lat, nextTgt.lon);
      }
      const curTgt = wps[b.leg_idx % nWp];
      const curBrg = geoBearingDeg(b.lat, b.lon, curTgt.lat, curTgt.lon);
      b.vmc = Math.round(b.sog * Math.cos(((b.cog - curBrg) * Math.PI) / 180.0) * 10) / 10;
    }

    const own = state.fleet.find(x => x.is_own_ship) || state.fleet[0];
    if (!own) return;
    const actIdx = (own.leg_idx || 0) % nWp;
    const actWp = wps[actIdx];
    const ownBrg = geoBearingDeg(own.lat, own.lon, actWp.lat, actWp.lon);
    const ownUpwind = Math.abs(((ownBrg - state.twd + 540.0) % 360.0) - 180.0) <= 95.0;

    const ownDir = Number.isFinite(Number(own.heading)) ? Number(own.heading) : Number(own.cog) || 0;
    const ownTwa = Math.abs(((ownDir - state.twd + 540.0) % 360.0) - 180.0);
    const tgtSog = evalPolarSpeed(polTbl, tws, ownTwa);
    const polPct = Math.round((own.sog / Math.max(0.5, tgtSog)) * 100);
    state.polars = {
      boat_class: polTbl.boat_class || 'Sabre 36-2',
      custom: !!polTbl.custom,
      target_sog: Math.round(tgtSog * 10) / 10,
      opt_upwind_twa: vmgAngles.optUpwindTwa,
      opt_downwind_twa: vmgAngles.optDownwindTwa,
      polar_perf_pct: polPct
    };

    const layTwa = ownUpwind ? vmgAngles.optUpwindTwa : vmgAngles.optDownwindTwa;
    state.laylines = {
      port: Math.round(normDeg(state.twd + 180.0 + layTwa) * 10) / 10,
      starboard: Math.round(normDeg(state.twd + 180.0 - layTwa) * 10) / 10
    };

    // Offline track & tack/gybe debrief counter
    if (!Array.isArray(state._trackPoints)) state._trackPoints = [];
    if (state._lastStbdTack != null && own.starboard_tack !== state._lastStbdTack) {
      if (own.sog >= 2.0 && (!state._lastManeuverSec || nowSec - state._lastManeuverSec >= 15)) {
        if (ownTwa <= 95) state._debriefTacks = (state._debriefTacks || 0) + 1;
        else state._debriefGybes = (state._debriefGybes || 0) + 1;
        state._lastManeuverSec = nowSec;
      }
    }
    state._lastStbdTack = own.starboard_tack;
    if (!state._trackPoints.length || nowSec - state._trackPoints[state._trackPoints.length - 1].ts >= 2) {
      state._trackPoints.push({
        ts: nowSec,
        lat: own.lat,
        lon: own.lon,
        sog: own.sog,
        cog: own.cog,
        vmc: own.vmc,
        polar_pct: polPct
      });
      if (state._trackPoints.length > 1800) state._trackPoints.shift();
    }
    state.debrief = computeTrackDebrief(state._trackPoints, state._debriefTacks, state._debriefGybes);

    const segLens = wps.map((wp, i) => {
      const nxt = wps[(i + 1) % nWp];
      return Math.max(0.15, geoDistNm(wp.lat, wp.lon, nxt.lat, nxt.lon));
    });
    const midLat = (pin.lat + rc.lat) * 0.5, midLon = (pin.lon + rc.lon) * 0.5;
    const firstLegNm = Math.max(0.15, geoDistNm(midLat, midLon, wps[0].lat, wps[0].lon));
    let nominalNm = firstLegNm;
    for (let i = 1; i < nWp; i++) nominalNm += geoDistNm(wps[i - 1].lat, wps[i - 1].lon, wps[i].lat, wps[i].lon);

    state.course = Object.assign({}, state.course || {}, {
      pin, rc,
      windward: wps[0],
      leeward: wps[nWp - 1] || lw,
      waypoints: wps,
      active_mark_idx: actIdx,
      active_target: actWp,
      total_nm: Math.round(nominalNm * 100) / 100,
      leg: ownUpwind ? 'windward' : 'leeward'
    });

    const topLeg = Math.max(nWp - 1, ...state.fleet.map(x => x.leg_idx || 0));
    let totalCourseNm = firstLegNm;
    for (let j = 1; j <= topLeg; j++) totalCourseNm += segLens[(j - 1) % nWp];

    const remToTop = (boat) => {
      let r = boat.dtm;
      for (let j = (boat.leg_idx || 0); j < topLeg; j++) r += segLens[j % nWp];
      return r;
    };
    const ownRemNm = remToTop(own);

    for (const b of state.fleet) {
      if (b === own) {
        b.dist_delta_m = 0;
        b.corrected_delta_s = 0;
        b.status = 'TIE';
        b.cpa_nm = 0;
        b.tcpa_s = 0;
        b.is_collision_hazard = false;
        continue;
      }
      const compRemNm = remToTop(b);
      b.dist_delta_m = Math.round((compRemNm - ownRemNm) * METERS_PER_NM);
      const allowDist = Math.max(totalCourseNm, ownRemNm, compRemNm);
      const allowanceS = ((b.phrf || 0) - (own.phrf || 0)) * allowDist;
      const waterLeadS = (compRemNm / Math.max(b.sog, 0.2) - ownRemNm / Math.max(own.sog, 0.2)) * 3600.0;
      b.corrected_delta_s = Math.round(waterLeadS - allowanceS);
      b.status = b.corrected_delta_s > 15 ? 'SAVING TIME' : (b.corrected_delta_s < -15 ? 'LOSING TIME' : 'TIE');
      const cpa = calcCpa(own.lat, own.lon, own.sog, own.cog, b.lat, b.lon, b.sog, b.cog);
      b.cpa_nm = Math.round(cpa.cpaNm * 100) / 100;
      b.tcpa_s = Math.round(cpa.tcpaS);
      b.is_collision_hazard = (cpa.cpaNm < 0.25 && cpa.tcpaS >= 0 && cpa.tcpaS < 900);
    }

    const sorted = [...state.fleet].sort((a, b) => a.corrected_delta_s - b.corrected_delta_s);
    sorted.forEach((b, idx) => { b.rank = idx + 1; });
  }

  // Real 15-minute Wind Shift Oscillation Trend Chart (SVG data visualization)
  function renderWindTrendSvg(svgEl, history, twd, twdMedian, twdShift, starboardTack, theme) {
    if (!svgEl) return;
    const pal = getChartPalette(theme);
    const W = 320, H = 76;
    const padL = 32, padR = 10, padT = 10, padB = 16;
    const plotW = W - padL - padR;
    const plotH = H - padT - padB;
    const midY = padT + plotH / 2;

    const pts = Array.isArray(history) && history.length >= 2
      ? history.slice(-90)
      : [
          { shift: Number(twdShift || 0) * 0.6 },
          { shift: Number(twdShift || 0) }
        ];

    const lastShiftVal = Number(pts[pts.length - 1].shift) || 0;
    const windKey = `${theme}|${starboardTack ? 1 : 0}|${Math.round(Number(twd) || 0)}|${Math.round(Number(twdMedian ?? twd) || 0)}|${pts.length}|${lastShiftVal.toFixed(1)}`;
    if (svgEl.dataset.windKey === windKey) return;
    svgEl.dataset.windKey = windKey;

    const maxAbs = Math.max(10, ...pts.map(p => Math.abs(Number(p.shift) || 0)));
    const scaleMax = Math.ceil(maxAbs / 4) * 4;
    const tackSign = starboardTack ? 1 : -1;

    const coords = pts.map((p, idx) => {
      const x = padL + (idx / (pts.length - 1)) * plotW;
      const val = (Number(p.shift) || 0) * tackSign;
      const clamped = Math.max(-scaleMax, Math.min(scaleMax, val));
      const y = midY - (clamped / scaleMax) * (plotH / 2);
      return [x, y, val];
    });

    const lineD = coords.map(([x, y], i) => `${i === 0 ? 'M' : 'L'}${x.toFixed(1)},${y.toFixed(1)}`).join(' ');
    const areaD = `${lineD} L${coords[coords.length - 1][0].toFixed(1)},${midY.toFixed(1)} L${coords[0][0].toFixed(1)},${midY.toFixed(1)} Z`;
    const last = coords[coords.length - 1];
    const lastColor = last[2] >= 1 ? pal.saving : (last[2] <= -1 ? pal.losing : pal.accent);

    svgEl.setAttribute('viewBox', `0 0 ${W} ${H}`);
    svgEl.setAttribute('role', 'img');
    svgEl.setAttribute(
      'aria-label',
      `Wind shift trend over recent race history, median ${formatDeg(twdMedian ?? twd)}, current ${last[2] >= 0 ? 'lift' : 'header'} ${Math.abs(Math.round(last[2]))} degrees`
    );

    const gridColor = theme === 'sunlight' ? 'rgba(0,0,0,0.08)' : (theme === 'nvis' ? 'rgba(185,28,28,0.28)' : 'rgba(255,255,255,0.08)');
    const axisText = pal.bubbleMuted;

    svgEl.innerHTML = [
      `<line x1="${padL}" y1="${padT}" x2="${W - padR}" y2="${padT}" stroke="${gridColor}" stroke-width="1"/>`,
      `<line x1="${padL}" y1="${midY}" x2="${W - padR}" y2="${midY}" stroke="${pal.compassTick}" stroke-width="1" stroke-dasharray="3 3"/>`,
      `<line x1="${padL}" y1="${padT + plotH}" x2="${W - padR}" y2="${padT + plotH}" stroke="${gridColor}" stroke-width="1"/>`,
      `<path d="${areaD}" fill="${pal.accentSoft}"/>`,
      `<path d="${lineD}" fill="none" stroke="${pal.accent}" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round"/>`,
      `<circle cx="${last[0].toFixed(1)}" cy="${last[1].toFixed(1)}" r="3" fill="${lastColor}"/>`,
      `<text x="${padL - 4}" y="${padT + 3}" text-anchor="end" fill="${axisText}" font-size="9" font-family="ui-monospace, SFMono-Regular, monospace">+${scaleMax}\u00B0</text>`,
      `<text x="${padL - 4}" y="${midY + 3}" text-anchor="end" fill="${axisText}" font-size="9" font-family="ui-monospace, SFMono-Regular, monospace">0\u00B0</text>`,
      `<text x="${padL - 4}" y="${padT + plotH + 2}" text-anchor="end" fill="${axisText}" font-size="9" font-family="ui-monospace, SFMono-Regular, monospace">-${scaleMax}\u00B0</text>`,
      `<text x="${padL}" y="${H - 3}" text-anchor="start" fill="${axisText}" font-size="8.5" font-family="ui-monospace, SFMono-Regular, monospace">Med ${formatDeg(twdMedian ?? twd)}</text>`,
      `<text x="${W - padR}" y="${H - 3}" text-anchor="end" fill="${axisText}" font-size="8.5" font-family="ui-monospace, SFMono-Regular, monospace">Now ${formatDeg(twd)}</text>`
    ].join('');
  }

  // Marine Vector Chart Polygons (Offline S-52 ENC Backup)
  const VENUE_CHARTS = {
    manchester: {
      name: 'Manchester Harbor & Salem Sound',
      center: [42.5535, -70.7710],
      islands: [
        { name: 'House Island', coords: [[42.5710,-70.7745],[42.5720,-70.7725],[42.5715,-70.7705],[42.5695,-70.7695],[42.5680,-70.7715],[42.5685,-70.7740]] },
        { name: 'Ram Island', coords: [[42.5655,-70.7680],[42.5660,-70.7665],[42.5645,-70.7655],[42.5635,-70.7670]] },
        { name: 'Little Misery', coords: [[42.5545,-70.7980],[42.5550,-70.7950],[42.5530,-70.7940],[42.5520,-70.7975]] },
        { name: 'Great Misery', coords: [[42.5535,-70.7925],[42.5540,-70.7875],[42.5505,-70.7865],[42.5480,-70.7895],[42.5495,-70.7935]] },
        { name: 'Bakers Island', coords: [[42.5395,-70.7885],[42.5400,-70.7830],[42.5355,-70.7815],[42.5330,-70.7850],[42.5350,-70.7895]] },
        { name: 'Proctor Pt', coords: [[42.5740,-70.7900],[42.5750,-70.7820],[42.5765,-70.7760],[42.5755,-70.7680],[42.5770,-70.7620],[42.5830,-70.7600],[42.5850,-70.7950]] }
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
        { lat: 42.5620, lon: -70.7700, type: 'green', label: 'G "1"' },
        { lat: 42.5500, lon: -70.7640, type: 'red',   label: 'R "2" Bell' },
        { lat: 42.5670, lon: -70.7745, type: 'can',   label: 'C "3"' },
        { lat: 42.5520, lon: -70.7705, type: 'nun',   label: 'N "4"' },
        { lat: 42.5360, lon: -70.7860, type: 'light', label: 'Bakers I. Lt' }
      ]
    },
    newport: {
      name: 'Newport Harbor & Narragansett Bay',
      center: [41.4720, -71.3550],
      islands: [
        { name: 'Fort Adams', coords: [[41.4550,-71.3550],[41.4620,-71.3630],[41.4750,-71.3580],[41.4780,-71.3480],[41.4820,-71.3380],[41.4720,-71.3280],[41.4550,-71.3320]] },
        { name: 'Rose Island', coords: [[41.4985,-71.3455],[41.4990,-71.3415],[41.4945,-71.3405],[41.4940,-71.3445]] },
        { name: 'Goat Island', coords: [[41.4910,-71.3290],[41.4915,-71.3265],[41.4835,-71.3260],[41.4830,-71.3285]] },
        { name: 'Jamestown', coords: [[41.4550,-71.3780],[41.4750,-71.3750],[41.5050,-71.3720],[41.5150,-71.3700],[41.5150,-71.3950],[41.4550,-71.3950]] }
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
        { lat: 41.4520, lon: -71.3640, type: 'red',   label: 'R "2" Bell' },
        { lat: 41.4620, lon: -71.3620, type: 'green', label: 'G "3"' },
        { lat: 41.4760, lon: -71.3450, type: 'can',   label: 'G "5" Gong' },
        { lat: 41.4860, lon: -71.3350, type: 'red',   label: 'R "6"' },
        { lat: 41.4620, lon: -71.3630, type: 'light', label: 'Castle Hill Lt' },
        { lat: 41.4960, lon: -71.3430, type: 'light', label: 'Rose I. Lt' }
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

  // Optional HTTP Basic Auth header builder for ESP32 AIS display endpoints (UTF-8 safe)
  function buildAuthHeaders(extraHeaders, password) {
    const h = Object.assign({}, extraHeaders || {});
    if (password) {
      try {
        const bytes = new TextEncoder().encode('admin:' + String(password));
        let bin = '';
        for (let i = 0; i < bytes.length; i++) bin += String.fromCharCode(bytes[i]);
        h.Authorization = 'Basic ' + btoa(bin);
      } catch (e) {}
    }
    return h;
  }

  function serializePolarCsv(tbl) {
    if (!tbl || !Array.isArray(tbl.tws) || !Array.isArray(tbl.twa) || !Array.isArray(tbl.speed)) return '';
    const lines = ['twa/tws;' + tbl.tws.map(w => Number(w)).join(';')];
    for (let r = 0; r < tbl.twa.length; r++) {
      const row = [Number(tbl.twa[r])];
      for (let c = 0; c < tbl.tws.length; c++) {
        const v = tbl.speed[c] && Number.isFinite(Number(tbl.speed[c][r])) ? Number(tbl.speed[c][r]) : 0;
        row.push(v);
      }
      lines.push(row.join(';'));
    }
    return lines.join('\n');
  }

  function snapChartTile(lat, lon, reqRadNm) {
    const buckets = [0.5, 1.2, 2.5, 5.0];
    let bucketNm = buckets[buckets.length - 1];
    for (let i = 0; i < buckets.length; i++) {
      if (reqRadNm <= buckets[i] * 1.15) {
        bucketNm = buckets[i];
        break;
      }
    }
    const cosLat = Math.max(0.1, Math.cos((lat * Math.PI) / 180.0));
    const spanM = Math.round((bucketNm * METERS_PER_NM * 1.45) / cosLat / 100) * 100;
    const stepM = Math.max(400, Math.round(spanM * 0.5));
    const mercX = Math.round(lonToMercX(lon) / stepM) * stepM;
    const mercY = Math.round(latToMercY(lat) / stepM) * stepM;
    const bbox = `${(mercX - spanM).toFixed(0)},${(mercY - spanM).toFixed(0)},${(mercX + spanM).toFixed(0)},${(mercY + spanM).toFixed(0)}`;
    return { mercX, mercY, spanM, bucketNm, bbox };
  }

  // Accessible polite toast positioned on a 4px grid
  function showToast(msg) {
    let toast = document.getElementById('marine-toast');
    if (!toast) {
      toast = document.createElement('div');
      toast.id = 'marine-toast';
      toast.setAttribute('role', 'status');
      toast.setAttribute('aria-live', 'polite');
      toast.style.cssText = [
        'position:fixed',
        'background:var(--toast-bg, #19191b)',
        'color:var(--toast-fg, #f4f4f6)',
        'border:1px solid var(--toast-border, rgba(255,255,255,0.14))',
        'font-size:0.78rem',
        'font-weight:500',
        'padding:8px 16px',
        'border-radius:8px',
        'z-index:1000',
        'box-shadow:0 8px 24px rgba(0,0,0,0.35)',
        'pointer-events:none',
        'transition:opacity 0.16s cubic-bezier(0.22, 1, 0.36, 1)',
        'opacity:0',
        'max-width:min(88%, 360px)',
        'text-align:center',
        'white-space:nowrap',
        'overflow:hidden',
        'text-overflow:ellipsis'
      ].join(';');
      document.body.appendChild(toast);
    }
    if (window.innerWidth >= 700) {
      toast.style.top = '16px';
      toast.style.right = '16px';
      toast.style.bottom = 'auto';
      toast.style.left = 'auto';
      toast.style.transform = 'none';
    } else {
      toast.style.top = 'auto';
      toast.style.right = 'auto';
      toast.style.bottom = '80px';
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

  // High-resolution multi-tile Web Mercator slippy chart engine:
  // - US waters: Pre-rendered NOAA NOAACharts tile pyramid (z=4..16, ~25ms edge cached, 1:1 native sharpness)
  // - Non-US waters: Seamless per-tile fallback to OpenStreetMap + OpenSeaMap seamarks
  // - Progressive parent-tile fallback during pan/zoom + ECDIS Dark / Vintage Paper / NVIS shaders + compass rose
  function createChartManager(optsOrBase) {
    const WORLD_M = 40075016.68557849;
    const NOAA_DIRECT_TILE_BASE = 'https://gis.charttools.noaa.gov/arcgis/rest/services/MarineChart_Services/NOAACharts/MapServer/tile';
    const noaaCache = new Map();
    const osmCache = new Map();
    const seamarkCache = new Map();

    let apiBase = typeof optsOrBase === 'string'
      ? optsOrBase.replace(/\/+$/, '')
      : (optsOrBase && optsOrBase.apiBase ? optsOrBase.apiBase.replace(/\/+$/, '') : '');
    let onLoadCb = (optsOrBase && typeof optsOrBase === 'object' && typeof optsOrBase.onLoad === 'function')
      ? optsOrBase.onLoad
      : null;

    function trimMap(map, limit) {
      while (map.size > limit) {
        const firstKey = map.keys().next().value;
        map.delete(firstKey);
      }
    }

    function touchLru(map, key, val) {
      map.delete(key);
      map.set(key, val);
    }

    function getOrRequestNoaaTile(z, tx, ty) {
      const k = `${z}/${tx}/${ty}`;
      let entry = noaaCache.get(k);
      if (entry) {
        touchLru(noaaCache, k, entry);
        return entry;
      }
      const img = new Image();
      img.crossOrigin = 'anonymous';
      entry = { img, status: 'loading', fallbackTried: false };
      noaaCache.set(k, entry);
      trimMap(noaaCache, 180);

      img.onload = () => {
        if (img.naturalWidth <= 1 || img.naturalHeight <= 1) {
          entry.status = 'empty';
        } else {
          entry.status = 'ok';
        }
        if (onLoadCb) onLoadCb();
      };
      img.onerror = () => {
        if (!entry.fallbackTried && z >= 4 && z <= 16) {
          entry.fallbackTried = true;
          img.src = `${NOAA_DIRECT_TILE_BASE}/${z - 2}/${ty}/${tx}`;
          return;
        }
        entry.status = 'empty';
        if (onLoadCb) onLoadCb();
      };
      img.src = `${EDGE_ORIGIN}/noaa/${z}/${tx}/${ty}.png`;
      return entry;
    }

    function getOrRequestGlobalTile(map, kind, z, tx, ty) {
      const k = `${z}/${tx}/${ty}`;
      let entry = map.get(k);
      if (entry) {
        touchLru(map, k, entry);
        return entry;
      }
      const img = new Image();
      img.crossOrigin = 'anonymous';
      entry = { img, status: 'loading' };
      map.set(k, entry);
      trimMap(map, 96);

      img.onload = () => {
        entry.status = (img.naturalWidth > 1 && img.naturalHeight > 1) ? 'ok' : 'empty';
        if (onLoadCb) onLoadCb();
      };
      img.onerror = () => {
        entry.status = 'empty';
      };
      img.src = `${EDGE_ORIGIN}/${kind}/${z}/${tx}/${ty}.png`;
      return entry;
    }

    function setApiBase(base) {
      apiBase = base ? base.replace(/\/+$/, '') : '';
    }

    function setOnLoad(fn) {
      onLoadCb = typeof fn === 'function' ? fn : null;
    }

    function reset() {
      // Keep decoded tile caches across venue/pan resets for instant re-entry
    }

    function maybeLoadTile() {
      // No-op: slippy tiles are requested on demand per rotated viewport in draw()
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
      const mercPerScreenPx = (Math.min(width, height) * 0.44) / ((Math.max(0.05, rNm) * METERS_PER_NM) / cosLat);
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

    function unproject(screenX, screenY, opts) {
      if (!opts) return null;
      const cLat = opts.centerLat;
      const cLon = opts.centerLon;
      const rot = opts.rotDeg || 0;
      const width = opts.w;
      const height = opts.h;
      const rNm = Math.max(0.05, Number(opts.radiusNm) || 0.5);
      const pX = opts.panX || 0;
      const pY = opts.panY || 0;
      const cUp = !!opts.courseUp;
      const cosLat = Math.max(0.1, Math.cos((cLat * Math.PI) / 180.0));
      const mercPerScreenPx = (Math.min(width, height) * 0.44) / ((rNm * METERS_PER_NM) / cosLat);
      let mx = screenX - width / 2 - pX;
      let my = screenY - height / 2 - pY;
      if (cUp && rot) {
        const rad = (rot * Math.PI) / 180.0;
        const ux = mx * Math.cos(rad) - my * Math.sin(rad);
        const uy = mx * Math.sin(rad) + my * Math.cos(rad);
        mx = ux;
        my = uy;
      }
      return {
        lat: mercYToLat(latToMercY(cLat) - my / mercPerScreenPx),
        lon: mercXToLon(lonToMercX(cLon) + mx / mercPerScreenPx)
      };
    }

    function drawCompassOverlay(ctx, w, h, safeRadNm, rotDeg, courseUp, twd, pal) {
      const rCx = w / 2, rCy = h / 2;
      const rOuter = Math.min(w, h) * 0.44;
      const rInner = rOuter * 0.5;

      ctx.save();
      // Inner dashed range ring
      ctx.strokeStyle = pal.ring;
      ctx.lineWidth = 1.0;
      ctx.setLineDash([4, 4]);
      ctx.beginPath();
      ctx.arc(rCx, rCy, rInner, 0, Math.PI * 2);
      ctx.stroke();
      ctx.setLineDash([]);

      // Outer precision compass bezel ring
      ctx.strokeStyle = pal.compassTick;
      ctx.lineWidth = 1.1;
      ctx.beginPath();
      ctx.arc(rCx, rCy, rOuter, 0, Math.PI * 2);
      ctx.stroke();

      // Graduated compass ticks (5 deg minor, 15 deg mid, 30 deg major) + 30 deg numerals
      const rotOffset = courseUp ? -(Number(rotDeg) || 0) : 0;
      const showNums = rOuter >= 115;
      ctx.font = '600 9px ui-monospace, SFMono-Regular, monospace';
      ctx.textAlign = 'center';
      ctx.textBaseline = 'middle';

      for (let deg = 0; deg < 360; deg += 5) {
        const a = ((deg + rotOffset - 90) * Math.PI) / 180.0;
        const ca = Math.cos(a), sa = Math.sin(a);
        const isMajor = (deg % 30 === 0);
        const isMid = (deg % 15 === 0);
        const len = isMajor ? 7.5 : (isMid ? 4.8 : 2.6);

        ctx.strokeStyle = isMajor ? pal.compassText : pal.compassTick;
        ctx.lineWidth = isMajor ? 1.25 : 0.85;
        ctx.beginPath();
        ctx.moveTo(rCx + ca * rOuter, rCy + sa * rOuter);
        ctx.lineTo(rCx + ca * (rOuter - len), rCy + sa * (rOuter - len));
        ctx.stroke();

        if (isMajor && showNums) {
          const lbl = deg === 0 ? 'N' : deg === 90 ? 'E' : deg === 180 ? 'S' : deg === 270 ? 'W' : String(deg).padStart(3, '0');
          const lr = rOuter - 16;
          const col = deg === 0 ? pal.compassCard : pal.compassText;
          drawHaloText(ctx, lbl, rCx + ca * lr, rCy + sa * lr, col, pal.labelHalo, 2.8);
        }
      }

      // True wind bearing bug on compass bezel rim
      if (twd != null && Number.isFinite(Number(twd))) {
        const wa = ((Number(twd) + rotOffset - 90) * Math.PI) / 180.0;
        const wx = rCx + Math.cos(wa) * (rOuter + 2);
        const wy = rCy + Math.sin(wa) * (rOuter + 2);
        ctx.save();
        ctx.translate(wx, wy);
        ctx.rotate(wa + Math.PI / 2);
        ctx.fillStyle = pal.windArrow;
        ctx.strokeStyle = pal.markStroke;
        ctx.lineWidth = 1.0;
        ctx.beginPath();
        ctx.moveTo(0, 5);
        ctx.lineTo(-4.5, -5);
        ctx.lineTo(4.5, -5);
        ctx.closePath();
        ctx.fill();
        ctx.stroke();
        ctx.restore();
      }

      // Subtle range ring distance readouts on upper-right 45 deg ray
      if (rOuter >= 110) {
        ctx.font = '500 8.5px ui-monospace, SFMono-Regular, monospace';
        ctx.textAlign = 'left';
        ctx.textBaseline = 'middle';
        const dAng = -Math.PI / 4;
        const innerTxt = `${(safeRadNm * 0.5).toFixed(2)} nm`;
        drawHaloText(
          ctx, innerTxt,
          rCx + Math.cos(dAng) * rInner + 4,
          rCy + Math.sin(dAng) * rInner - 2,
          pal.compassText, pal.labelHalo, 2.6
        );
      }

      ctx.restore();
    }

    function draw(ctx, w, h, opts) {
      const {
        venueId, centerLat, centerLon, rotDeg, radiusNm, panX, panY, courseUp, theme, twd
      } = opts;
      const safeRadNm = Math.max(0.05, Number(radiusNm) || 0.5);
      const pal = getChartPalette(theme);
      const isSun = theme === 'sunlight';
      const isNvis = theme === 'nvis';
      const chart = VENUE_CHARTS[venueId] || VENUE_CHARTS.manchester;

      const originX = lonToMercX(centerLon);
      const originY = latToMercY(centerLat);
      const cosLat = Math.max(0.1, Math.cos((centerLat * Math.PI) / 180.0));
      const mercPerScreenPx = (Math.min(w, h) * 0.44) / ((safeRadNm * METERS_PER_NM) / cosLat);

      // Inverse-project all 4 screen corners to get exact Web Mercator bounding box under any rotation/aspect
      const cx = w / 2 + (panX || 0);
      const cy = h / 2 + (panY || 0);
      const rotRad = (courseUp && rotDeg) ? ((rotDeg * Math.PI) / 180.0) : 0;
      const cosR = Math.cos(rotRad), sinR = Math.sin(rotRad);
      const cornerToMerc = (sx, sy) => {
        let mx = sx - cx;
        let my = sy - cy;
        if (rotRad) {
          const ux = mx * cosR - my * sinR;
          const uy = mx * sinR + my * cosR;
          mx = ux;
          my = uy;
        }
        return { x: originX + mx / mercPerScreenPx, y: originY - my / mercPerScreenPx };
      };
      const corners = [
        cornerToMerc(0, 0),
        cornerToMerc(w, 0),
        cornerToMerc(w, h),
        cornerToMerc(0, h)
      ];
      let minMx = corners[0].x, maxMx = corners[0].x;
      let minMy = corners[0].y, maxMy = corners[0].y;
      for (let i = 1; i < 4; i++) {
        if (corners[i].x < minMx) minMx = corners[i].x;
        if (corners[i].x > maxMx) maxMx = corners[i].x;
        if (corners[i].y < minMy) minMy = corners[i].y;
        if (corners[i].y > maxMy) maxMy = corners[i].y;
      }

      // Match Web Mercator slippy zoom to physical pixel density (1:1 crispness on Retina displays)
      const dpr = (typeof window !== 'undefined' && window.devicePixelRatio) ? Math.min(2, window.devicePixelRatio) : 1;
      let z = Math.max(4, Math.min(16, Math.round(Math.log2((WORLD_M / 256.0) * mercPerScreenPx * (dpr > 1.25 ? 1.55 : 1.15)))));
      let n, minTx, maxTx, minTy, maxTy;
      for (;;) {
        n = 1 << z;
        minTx = Math.floor(((minMx + WORLD_M / 2) / WORLD_M) * n);
        maxTx = Math.floor(((maxMx + WORLD_M / 2) / WORLD_M) * n);
        minTy = Math.max(0, Math.floor(((WORLD_M / 2 - maxMy) / WORLD_M) * n));
        maxTy = Math.min(n - 1, Math.floor(((WORLD_M / 2 - minMy) / WORLD_M) * n));
        if ((maxTx - minTx + 1) * (maxTy - minTy + 1) <= 56 || z <= 4) break;
        z--;
      }

      ctx.fillStyle = pal.water;
      ctx.fillRect(0, 0, w, h);

      const tileWorldM = WORLD_M / n;
      const tilePx = tileWorldM * mercPerScreenPx;
      const supportsFilter = typeof ctx.filter === 'string';
      let drewNoaa = false;
      let drewGlobalOsm = false;
      const pendingSeamarks = [];

      ctx.save();
      ctx.translate(cx, cy);
      if (rotRad) ctx.rotate(-rotRad);
      ctx.imageSmoothingEnabled = true;
      if ('imageSmoothingQuality' in ctx) ctx.imageSmoothingQuality = 'high';

      if (supportsFilter) {
        if (isNvis) {
          ctx.filter = 'invert(0.92) sepia(1) hue-rotate(-52deg) saturate(3.2) brightness(0.48) contrast(1.16)';
          ctx.globalAlpha = 0.96;
        } else if (isSun) {
          ctx.filter = 'contrast(1.04) saturate(1.06)';
          ctx.globalAlpha = 0.98;
        } else {
          // Tuned ECDIS night chart shader: white water -> deep slate, shoals stay marine blue, land -> warm dark earth, buoys keep hue
          ctx.filter = 'invert(0.90) hue-rotate(180deg) saturate(1.18) contrast(1.08) brightness(0.84)';
          ctx.globalAlpha = 0.96;
        }
      } else {
        ctx.globalAlpha = isSun ? 0.95 : 0.45;
      }

      for (let rawTx = minTx; rawTx <= maxTx; rawTx++) {
        const tx = ((rawTx % n) + n) % n;
        const px = (-WORLD_M / 2 + rawTx * tileWorldM - originX) * mercPerScreenPx;
        for (let ty = minTy; ty <= maxTy; ty++) {
          const py = -((WORLD_M / 2 - ty * tileWorldM) - originY) * mercPerScreenPx;
          const entry = getOrRequestNoaaTile(z, tx, ty);

          if (entry.status === 'ok' && entry.img.complete && entry.img.naturalWidth > 1) {
            ctx.drawImage(entry.img, px, py, tilePx + 0.65, tilePx + 0.65);
            drewNoaa = true;
          } else if (entry.status === 'loading') {
            // Draw cached parent quadrant immediately so zoom/pan never flashes blank
            for (let dz = 1; dz <= 2; dz++) {
              const pz = z - dz;
              if (pz < 4) break;
              const ptx = tx >> dz;
              const pty = ty >> dz;
              const pe = noaaCache.get(`${pz}/${ptx}/${pty}`);
              if (pe && pe.status === 'ok' && pe.img.complete && pe.img.naturalWidth > 1) {
                const div = 1 << dz;
                const sw = pe.img.naturalWidth / div;
                const sh = pe.img.naturalHeight / div;
                const sx = (tx - (ptx << dz)) * sw;
                const sy = (ty - (pty << dz)) * sh;
                ctx.drawImage(pe.img, sx, sy, sw, sh, px, py, tilePx + 0.65, tilePx + 0.65);
                drewNoaa = true;
                break;
              }
            }
          } else if (entry.status === 'empty') {
            // Non-US waters: seamless OpenStreetMap + OpenSeaMap fallback
            const osm = getOrRequestGlobalTile(osmCache, 'osm', z, tx, ty);
            if (osm.status === 'ok' && osm.img.complete && osm.img.naturalWidth > 1) {
              ctx.drawImage(osm.img, px, py, tilePx + 0.65, tilePx + 0.65);
              drewGlobalOsm = true;
            }
            if (z >= 7) {
              const sm = getOrRequestGlobalTile(seamarkCache, 'seamark', z, tx, ty);
              if (sm.status === 'ok' && sm.img.complete && sm.img.naturalWidth > 1) {
                pendingSeamarks.push({ img: sm.img, px, py });
              }
            }
          }
        }
      }

      // Draw OpenSeaMap buoys/lights un-inverted so red/green/yellow marine beacons stay bright
      if (pendingSeamarks.length) {
        if (supportsFilter) {
          ctx.filter = isNvis
            ? 'sepia(1) hue-rotate(-55deg) saturate(3) brightness(0.65)'
            : (isSun ? 'none' : 'brightness(1.12) contrast(1.08)');
        }
        ctx.globalAlpha = 0.96;
        for (const s of pendingSeamarks) {
          ctx.drawImage(s.img, s.px, s.py, tilePx + 0.65, tilePx + 0.65);
        }
      }
      ctx.restore();

      const proj = (lat, lon) => project(lat, lon, centerLat, centerLon, rotDeg, w, h, safeRadNm, panX, panY, courseUp);

      if (!drewNoaa && !drewGlobalOsm) {
        ctx.fillStyle = isSun ? 'rgba(186, 226, 244, 0.7)' : (isNvis ? '#1b0404' : '#122229');
        ctx.strokeStyle = isSun ? '#7ab8d6' : (isNvis ? '#4a0b0b' : '#1f3e4a');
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

        const landFill = isSun ? '#e2d7ae' : (isNvis ? '#260606' : '#18211b');
        const landStroke = isSun ? '#85784c' : (isNvis ? '#7f1d1d' : '#2d4436');
        const landText = isSun ? '#574a24' : (isNvis ? '#f87171' : '#85ad96');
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
          if (p0.x > 24 && p0.x < w - 24 && p0.y > 24 && p0.y < h - 24) {
            labelPts.push({ x: p0.x - 16, y: p0.y, name: isl.name });
          }
        }
        ctx.fillStyle = landText;
        ctx.font = '600 10px -apple-system, BlinkMacSystemFont, sans-serif';
        for (const lbl of labelPts) {
          ctx.fillText(lbl.name, lbl.x, lbl.y);
        }

        ctx.fillStyle = isSun ? '#3b6480' : (isNvis ? '#7f1d1d' : '#58717d');
        ctx.font = 'italic 10px ui-monospace, SFMono-Regular, monospace';
        for (const snd of chart.soundings) {
          const p = proj(snd.lat, snd.lon);
          if (p.x > 16 && p.x < w - 16 && p.y > 16 && p.y < h - 16) {
            ctx.fillText(String(snd.depth), p.x - 4, p.y + 4);
          }
        }

        for (const b of chart.buoys) {
          const p = proj(b.lat, b.lon);
          if (p.x < -30 || p.x > w + 30 || p.y < -30 || p.y > h + 30) continue;
          if (b.type === 'green' || b.type === 'can') {
            ctx.fillStyle = isNvis ? '#991b1b' : pal.saving;
            ctx.fillRect(p.x - 4, p.y - 4, 8, 8);
            ctx.strokeStyle = '#000';
            ctx.lineWidth = 1.1;
            ctx.strokeRect(p.x - 4, p.y - 4, 8, 8);
          } else if (b.type === 'red' || b.type === 'nun') {
            ctx.fillStyle = pal.losing;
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
            ctx.fillStyle = isNvis ? 'rgba(239,68,68,0.28)' : 'rgba(229,160,0,0.28)';
            ctx.beginPath();
            ctx.arc(p.x, p.y, 11, 0, Math.PI * 2);
            ctx.fill();
            ctx.fillStyle = isNvis ? '#ef4444' : pal.tie;
            ctx.beginPath();
            ctx.arc(p.x, p.y, 3.8, 0, Math.PI * 2);
            ctx.fill();
          }
          ctx.font = '500 9px ui-monospace, SFMono-Regular, monospace';
          drawHaloText(ctx, b.label, p.x + 8, p.y + 3, pal.labelSecondary, pal.labelHalo, 2.5);
        }
      }

      // Subtle dark instrument glass vignette around outer edges
      if (!isSun) {
        const vigR = Math.hypot(w, h) * 0.55;
        const grad = ctx.createRadialGradient(w / 2, h / 2, vigR * 0.62, w / 2, h / 2, vigR);
        grad.addColorStop(0, 'rgba(0, 0, 0, 0)');
        grad.addColorStop(1, isNvis ? 'rgba(8, 0, 0, 0.50)' : 'rgba(7, 10, 12, 0.36)');
        ctx.fillStyle = grad;
        ctx.fillRect(0, 0, w, h);
      }

      // Precision compass rose bezel + range rings + wind bug
      drawCompassOverlay(ctx, w, h, safeRadNm, rotDeg, courseUp, twd, pal);

      // Clean chart source attribution in bottom-right corner
      if (drewNoaa || drewGlobalOsm) {
        ctx.save();
        ctx.font = '500 9px -apple-system, BlinkMacSystemFont, sans-serif';
        ctx.textAlign = 'right';
        ctx.textBaseline = 'alphabetic';
        const attr = drewGlobalOsm && !drewNoaa ? '© OpenStreetMap · OpenSeaMap' : 'NOAA ENC';
        drawHaloText(ctx, attr, w - 10, h - 10, pal.labelSecondary, pal.labelHalo, 2.6);
        ctx.restore();
      }

      return proj;
    }

    return { setApiBase, setOnLoad, reset, maybeLoadTile, project, unproject, draw };
  }

  const OFFICIAL_PWA_ORIGIN = 'https://boatrace.cwmoriarty.com';
  const EDGE_ORIGIN = 'https://boatrace-charts.cwmoriarty.com';
  const EDGE_CHART_PROXY = `${EDGE_ORIGIN}/tile`;

  async function fetchLocalWind(lat, lon) {
    if (!Number.isFinite(Number(lat)) || !Number.isFinite(Number(lon))) return null;
    const res = await fetchWithTimeout(
      `${EDGE_ORIGIN}/weather?lat=${encodeURIComponent(Number(lat).toFixed(3))}&lon=${encodeURIComponent(Number(lon).toFixed(3))}`,
      { mode: 'cors' },
      3500
    );
    if (!res.ok) return null;
    const data = await res.json();
    return (data && data.ok) ? data : null;
  }

  async function syncRegattaRoom(roomCode, payload) {
    const code = String(roomCode || '').toUpperCase().replace(/[^A-Z0-9]/g, '').slice(0, 8);
    if (code.length < 4) return null;
    const res = await fetchWithTimeout(`${EDGE_ORIGIN}/room/${code}/sync`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(payload || {})
    }, 3000);
    if (!res.ok) return null;
    return res.json();
  }

  function buildEdgeChartProxyUrl(bbox, w = 512, h = 512) {
    return `${EDGE_CHART_PROXY}?bbox=${encodeURIComponent(bbox)}&width=${encodeURIComponent(w)}&height=${encodeURIComponent(h)}`;
  }

  function buildDirectNoaaWmsUrl(bbox, w = 512, h = 512) {
    return 'https://gis.charttools.noaa.gov/arcgis/rest/services/MCS/NOAAChartDisplay/MapServer/exts/MaritimeChartService/WMSServer?' +
      `SERVICE=WMS&VERSION=1.3.0&REQUEST=GetMap&LAYERS=1,2,3,4,5,6,7&CRS=EPSG:3857&BBOX=${encodeURIComponent(bbox)}&WIDTH=${encodeURIComponent(w)}&HEIGHT=${encodeURIComponent(h)}&FORMAT=image/png&TRANSPARENT=FALSE`;
  }

  async function precacheVenueCharts(venueId) {
    const v = REGATTA_VENUES[venueId] || REGATTA_VENUES.manchester;
    const [lat, lon] = v.center;
    const latRad = (lat * Math.PI) / 180.0;
    const urls = [];
    for (const z of [13, 14, 15]) {
      const n = 1 << z;
      const cx = Math.floor(((lon + 180.0) / 360.0) * n);
      const cy = Math.floor(((1.0 - Math.log(Math.tan(latRad) + 1.0 / Math.cos(latRad)) / Math.PI) / 2.0) * n);
      for (let dx = -1; dx <= 1; dx++) {
        for (let dy = -1; dy <= 1; dy++) {
          const tx = ((cx + dx) % n + n) % n;
          const ty = cy + dy;
          if (ty >= 0 && ty < n) urls.push(`${EDGE_ORIGIN}/noaa/${z}/${tx}/${ty}.png`);
        }
      }
    }
    const cache = typeof caches !== 'undefined' ? await caches.open('sailsight-charts-v5').catch(() => null) : null;
    let okCount = 0;
    await Promise.allSettled(urls.map(async (u) => {
      try {
        const res = await fetch(u, { mode: 'cors' });
        const ct = (res.headers && res.headers.get('content-type')) || '';
        if (res.ok && ct.includes('image/png')) {
          if (cache) await cache.put(u, res.clone());
          okCount++;
        }
      } catch (e) {}
    }));
    return okCount;
  }

  function encodeRaceStateHash(state, venueId, countdownSec) {
    if (!state) return '';
    try {
      const c = state.course || {};
      const compactFleet = Array.isArray(state.fleet)
        ? state.fleet.slice(0, 40).map(b => ({
            m: Number(b.mmsi) || 0,
            s: String(b.sail_no || '').slice(0, 14),
            n: String(b.name || '').slice(0, 24),
            d: String(b.model || '').slice(0, 20),
            p: Math.round(Number(b.phrf) || 100),
            la: Math.round((Number(b.lat) || 0) * 1e5) / 1e5,
            lo: Math.round((Number(b.lon) || 0) * 1e5) / 1e5,
            sg: Math.round((Number(b.sog) || 0) * 10) / 10,
            cg: Math.round(Number(b.cog) || 0),
            o: b.is_own_ship ? 1 : 0
          }))
        : [];
      const payload = {
        v: venueId || 'manchester',
        twd: Math.round((Number(state.twd) || 10) * 10) / 10,
        tws: Math.round((Number(state.tws) || 12) * 10) / 10,
        cd: Math.max(0, Math.round(Number(countdownSec) || 0)),
        c: {
          pin: c.pin,
          rc: c.rc,
          windward: c.windward,
          leeward: c.leeward,
          waypoints: Array.isArray(c.waypoints) ? c.waypoints.slice(0, 8) : undefined,
          active_mark_idx: Number(c.active_mark_idx) || 0,
          leg: c.leg || 'windward'
        },
        pol: state.polars || null,
        pt: (state._polarTable && state._polarTable.custom) ? state._polarTable : null,
        f: compactFleet
      };
      const bytes = new TextEncoder().encode(JSON.stringify(payload));
      let bin = '';
      for (let i = 0; i < bytes.length; i++) bin += String.fromCharCode(bytes[i]);
      return btoa(bin).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
    } catch (e) {
      return '';
    }
  }

  function decodeRaceStateHash(hashOrUrl) {
    if (!hashOrUrl || typeof hashOrUrl !== 'string' || hashOrUrl.length > 20000) return null;
    const m = hashOrUrl.match(/(?:^|[#&?])state=([A-Za-z0-9\-_]{1,16384})/);
    if (!m) return null;
    try {
      let b64 = m[1].replace(/-/g, '+').replace(/_/g, '/');
      while (b64.length % 4) b64 += '=';
      const bin = atob(b64);
      const bytes = new Uint8Array(bin.length);
      for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
      const obj = JSON.parse(new TextDecoder().decode(bytes));
      if (!obj || typeof obj !== 'object') return null;
      const fleet = Array.isArray(obj.f)
        ? obj.f.slice(0, 40).map((x, idx) => ({
            mmsi: Number(x && x.m) || (369900001 + idx),
            sail_no: String((x && x.s) || '').slice(0, 14),
            name: String((x && x.n) || `Boat ${idx + 1}`).slice(0, 24),
            model: String((x && x.d) || 'Scratch').slice(0, 20),
            phrf: Number.isFinite(Number(x && x.p)) ? Math.max(-250, Math.min(2000, Number(x.p))) : 100,
            lat: Number.isFinite(Number(x && x.la)) ? Number(x.la) : 42.5585,
            lon: Number.isFinite(Number(x && x.lo)) ? Number(x.lo) : -70.7715,
            sog: Number.isFinite(Number(x && x.sg)) ? Math.max(0, Math.min(60, Number(x.sg))) : 6.0,
            cog: Number.isFinite(Number(x && x.cg)) ? normDeg(Number(x.cg)) : 0,
            heading: Number.isFinite(Number(x && x.cg)) ? normDeg(Number(x.cg)) : 0,
            is_own_ship: !!(x && x.o),
            starboard_tack: true,
            leg_idx: (obj.c && Number.isFinite(Number(obj.c.active_mark_idx))) ? Math.max(0, Math.min(15, Number(obj.c.active_mark_idx))) : 0,
            dtm: 0.6,
            vmc: 5.5,
            dist_delta_m: 0,
            corrected_delta_s: 0,
            status: 'TIE',
            rank: idx + 1
          }))
        : [];
      let polarTable = null;
      if (obj.pt && typeof obj.pt === 'object' && Array.isArray(obj.pt.tws) && Array.isArray(obj.pt.twa) && Array.isArray(obj.pt.speed)) {
        const nTws = obj.pt.tws.length;
        const nTwa = obj.pt.twa.length;
        const validDims = nTws >= 2 && nTws <= 16 && nTwa >= 3 && nTwa <= 24 && obj.pt.speed.length === nTws &&
          obj.pt.tws.every(v => Number.isFinite(Number(v)) && Number(v) > 0 && Number(v) <= 60) &&
          obj.pt.twa.every(v => Number.isFinite(Number(v)) && Number(v) > 0 && Number(v) <= 180) &&
          obj.pt.speed.every(row => Array.isArray(row) && row.length === nTwa && row.every(v => Number.isFinite(Number(v)) && Number(v) >= 0 && Number(v) <= 50));
        if (validDims) {
          polarTable = {
            boat_class: String(obj.pt.boat_class || 'Custom Polar').slice(0, 32),
            custom: !!obj.pt.custom,
            tws: obj.pt.tws.map(Number),
            twa: obj.pt.twa.map(Number),
            speed: obj.pt.speed.map(row => row.map(Number))
          };
        }
      }
      return {
        venue: Object.prototype.hasOwnProperty.call(REGATTA_VENUES, obj.v) ? obj.v : 'manchester',
        twd: Number.isFinite(Number(obj.twd)) ? normDeg(Number(obj.twd)) : null,
        tws: Number.isFinite(Number(obj.tws)) ? Math.max(0, Math.min(80, Number(obj.tws))) : null,
        countdown: Number.isFinite(Number(obj.cd)) ? Math.max(0, Math.min(3600, Number(obj.cd))) : null,
        course: (obj.c && typeof obj.c === 'object') ? obj.c : null,
        polars: (obj.pol && typeof obj.pol === 'object') ? obj.pol : null,
        polarTable,
        fleet
      };
    } catch (e) {
      return null;
    }
  }

  function buildPwaBackupUrl(state, venueId, countdownSec, pagePath = '/phone.html') {
    const encoded = encodeRaceStateHash(state, venueId, countdownSec);
    return encoded ? `${OFFICIAL_PWA_ORIGIN}${pagePath}#state=${encoded}` : `${OFFICIAL_PWA_ORIGIN}${pagePath}`;
  }

  async function fetchWithTimeout(url, opts = {}, timeoutMs = 1800) {
    const ctrl = new AbortController();
    const tid = setTimeout(() => ctrl.abort(), timeoutMs);
    try {
      return await fetch(url, Object.assign({}, opts, { signal: ctrl.signal }));
    } finally {
      clearTimeout(tid);
    }
  }

  async function probeBoatDisplay(preferredBase) {
    const isHttps = typeof window !== 'undefined' && window.location && window.location.protocol === 'https:';
    const isPwaHost = typeof window !== 'undefined' && window.location &&
      (window.location.hostname === 'boatrace.cwmoriarty.com' || window.location.hostname.endsWith('.github.io'));
    const candidates = [];
    if (preferredBase) {
      const clean = preferredBase.replace(/\/+$/, '');
      if (!isHttps || clean.startsWith('https://') || clean.startsWith('http://localhost') || clean.startsWith('http://127.0.0.1')) {
        candidates.push(clean);
      }
    }
    if (!isPwaHost && typeof window !== 'undefined' && window.location && window.location.origin.startsWith('http')) {
      if (!candidates.includes(window.location.origin)) candidates.push(window.location.origin);
    }
    const scheme = isHttps ? 'https' : 'http';
    for (const host of [`${scheme}://sailsight.local`, `${scheme}://192.168.4.1`]) {
      if (!candidates.includes(host)) candidates.push(host);
    }

    const probes = candidates.map((base) =>
      fetchWithTimeout(`${base}/api/pair_info`, { cache: 'no-store' }, 1500)
        .then(async (res) => {
          if (!res.ok) throw new Error('HTTP ' + res.status);
          const info = await res.json().catch(() => ({}));
          if (info && info.ok) return { ok: true, base, info };
          throw new Error('not sailsight');
        })
    );
    try {
      return await Promise.any(probes);
    } catch (e) {
      return { ok: false, base: '' };
    }
  }

  // Accessible copy-button support (Invoker Commands + click fallback + VoiceOver dedup)
  let _copyInstalled = false;
  let _lastCopyAnnouncement = '';
  const _copyTimers = new WeakMap();

  function legacyClipboardCopy(text) {
    const prev = document.activeElement;
    const field = Object.assign(document.createElement('textarea'), { value: text });
    field.setAttribute('readonly', '');
    field.style.cssText = 'position:fixed;inset-block-start:0;opacity:0';
    document.body.append(field);
    field.select();
    try {
      return document.execCommand('copy');
    } finally {
      field.remove();
      if (prev && typeof prev.focus === 'function') prev.focus({ preventScroll: true });
    }
  }

  function reportCopyOutcome(button, ok) {
    const tip = button.nextElementSibling && button.nextElementSibling.getAttribute('role') === 'status'
      ? button.nextElementSibling
      : null;
    clearTimeout(_copyTimers.get(button));
    button.removeAttribute('data-copied');
    button.removeAttribute('data-failed');
    let msg = ok ? 'Copied' : 'Copy failed';
    if (msg === _lastCopyAnnouncement) msg += '\u00A0';
    _lastCopyAnnouncement = msg;
    button.setAttribute(ok ? 'data-copied' : 'data-failed', '');
    if (tip) {
      tip.textContent = '';
      requestAnimationFrame(() => { tip.textContent = msg; });
    } else {
      showToast(ok ? 'Copied crew sync link' : 'Copy failed');
    }
    _copyTimers.set(button, setTimeout(() => {
      button.removeAttribute('data-copied');
      button.removeAttribute('data-failed');
      if (tip) tip.textContent = '';
    }, 2000));
  }

  async function handleCopyTarget(button, target) {
    if (!button || !target) return;
    const text = target.matches('input, textarea') ? target.value.trim() : (target.innerText || target.textContent || '').trim();
    if (!text) return;
    try {
      await navigator.clipboard.writeText(text);
      reportCopyOutcome(button, true);
    } catch (e) {
      const ok = legacyClipboardCopy(text);
      reportCopyOutcome(button, !!ok);
    }
  }

  function installCopyCommandSupport() {
    if (_copyInstalled || typeof document === 'undefined') return;
    _copyInstalled = true;
    if ('CommandEvent' in window) {
      document.addEventListener('command', (event) => {
        if (event.command && event.command.startsWith('--copy')) {
          handleCopyTarget(event.source, event.target);
        }
      }, true);
    } else {
      document.addEventListener('click', (event) => {
        if (event.defaultPrevented) return;
        const btn = event.target.closest && event.target.closest('button[command^="--copy"]');
        if (!btn) return;
        const target = document.getElementById(btn.getAttribute('commandfor'));
        if (target) handleCopyTarget(btn, target);
      });
    }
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

  function drawCourseWaypoints(ctx, proj, course, pal) {
    if (!ctx || !proj || !course) return;
    const wps = Array.isArray(course.waypoints) && course.waypoints.length > 0
      ? course.waypoints
      : [course.windward, course.leeward].filter(Boolean);
    if (!wps.length) return;
    const actIdx = Number.isFinite(Number(course.active_mark_idx)) ? Number(course.active_mark_idx) : 0;

    let prev = null;
    if (course.pin && course.rc && Number.isFinite(Number(course.pin.lat)) && Number.isFinite(Number(course.rc.lat))) {
      prev = proj((Number(course.pin.lat) + Number(course.rc.lat)) * 0.5, (Number(course.pin.lon) + Number(course.rc.lon)) * 0.5);
    }

    ctx.save();
    wps.forEach((wp, i) => {
      if (!wp || !Number.isFinite(Number(wp.lat)) || !Number.isFinite(Number(wp.lon))) return;
      const mp = proj(Number(wp.lat), Number(wp.lon));
      if (prev) {
        const isAct = i === actIdx;
        ctx.strokeStyle = isAct ? pal.accent : pal.compassTick;
        ctx.lineWidth = isAct ? 1.8 : 1.1;
        ctx.setLineDash(isAct ? [6, 4] : [4, 5]);
        ctx.beginPath();
        ctx.moveTo(prev.x, prev.y);
        ctx.lineTo(mp.x, mp.y);
        ctx.stroke();
      }
      prev = mp;
    });
    ctx.setLineDash([]);

    wps.forEach((wp, i) => {
      if (!wp || !Number.isFinite(Number(wp.lat)) || !Number.isFinite(Number(wp.lon))) return;
      const mp = proj(Number(wp.lat), Number(wp.lon));
      const isAct = i === actIdx;
      const r = isAct ? 7.5 : 5.5;
      ctx.fillStyle = isAct ? pal.accent : pal.mark;
      ctx.strokeStyle = pal.markStroke;
      ctx.lineWidth = 1.5;
      ctx.beginPath();
      ctx.moveTo(mp.x, mp.y - r);
      ctx.lineTo(mp.x + r, mp.y);
      ctx.lineTo(mp.x, mp.y + r);
      ctx.lineTo(mp.x - r, mp.y);
      ctx.closePath();
      ctx.fill();
      ctx.stroke();

      if (!isAct) {
        ctx.font = '600 9.5px ui-monospace, SFMono-Regular, monospace';
        const shortName = String(wp.name || `M${i + 1}`).slice(0, 14);
        drawHaloText(ctx, `M${i + 1} ${shortName}`, mp.x + 10, mp.y + 3, pal.labelPrimary, pal.labelHalo, 3);
      }
    });
    ctx.restore();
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
    calcCpa,
    computeAutoZoom,
    computeTacticalWindShift,
    evalPolarSpeed,
    solvePolarVmgAngles,
    parsePolarCsv,
    serializePolarCsv,
    snapChartTile,
    parseScratchSheetCsv,
    computeTrackDebrief,
    buildGpxXml,
    stepSimulatedFleet,
    renderWindTrendSvg,
    buildAuthHeaders,
    getChartPalette,
    drawHaloText,
    drawBoatLabels,
    drawCourseWaypoints,
    hitTestFleet,
    GOVERNMENT_BUOYS,
    COURSE_PRESETS,
    POLAR_PRESETS,
    REGATTA_VENUES,
    VENUE_CHARTS,
    showToast,
    createChartManager,
    OFFICIAL_PWA_ORIGIN,
    EDGE_ORIGIN,
    fetchLocalWind,
    syncRegattaRoom,
    buildDirectNoaaWmsUrl,
    precacheVenueCharts,
    encodeRaceStateHash,
    decodeRaceStateHash,
    buildPwaBackupUrl,
    probeBoatDisplay,
    installCopyCommandSupport,
    installDialogLightDismissFallback
  };
})(window);
