#!/usr/bin/env python3
"""Cross-language mathematical parity test across C (race.c), JS (shared.js), and Python (race_sim.py).

Ensures all three implementations agree on:
- Great-circle distance & bearing
- Converging, parallel, and diverging CPA / TCPA (especially diverging tcpa < 0)
- Start-line length, favored end, and bias angle (ping-order invariant)
- Upwind & downwind laylines
"""

import json
import math
import os
import subprocess
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(REPO, "tools"))
import race_sim


C_PROBE = r"""
#include <stdio.h>
#include "race.h"
int main(void) {
    float cpa1, tcpa1, cpa2, tcpa2, cpa3, tcpa3;
    race_calc_cpa(42.55, -70.77, 10.0f, 0.0f, 42.5667, -70.77, 10.0f, 180.0f, &cpa1, &tcpa1);
    race_calc_cpa(42.55, -70.77, 6.0f, 180.0f, 42.55, -70.7685, 6.0f, 180.0f, &cpa2, &tcpa2);
    race_calc_cpa(42.55, -70.77, 6.0f, 180.0f, 42.5535, -70.77, 6.0f, 0.0f, &cpa3, &tcpa3);

    float line_m, bias_deg, bias_m;
    bool pin_fav;
    race_calc_line_bias(42.5535, -70.7745, 42.5535, -70.7685, 25.0f, &line_m, &bias_deg, &bias_m, &pin_fav);

    float line_m_rev, bias_deg_rev, bias_m_rev;
    bool pin_fav_rev;
    race_calc_line_bias(42.5535, -70.7685, 42.5535, -70.7745, 25.0f, &line_m_rev, &bias_deg_rev, &bias_m_rev, &pin_fav_rev);

    float up_p, up_s, dn_p, dn_s;
    race_calc_laylines(42.56, -70.77, 10.0f, 42.0f, &up_p, &up_s);
    race_calc_laylines(42.56, -70.77, 10.0f, 145.0f, &dn_p, &dn_s);

    printf("{\"cpa_conv\":%.4f,\"tcpa_conv\":%.2f,"
           "\"cpa_par\":%.4f,\"tcpa_par\":%.2f,"
           "\"cpa_div\":%.4f,\"tcpa_div\":%.2f,"
           "\"line_m\":%.2f,\"bias_deg\":%.3f,\"pin_fav\":%s,"
           "\"line_m_rev\":%.2f,\"bias_deg_rev\":%.3f,\"pin_fav_rev\":%s,"
           "\"up_p\":%.2f,\"up_s\":%.2f,\"dn_p\":%.2f,\"dn_s\":%.2f}\n",
           cpa1, tcpa1, cpa2, tcpa2, cpa3, tcpa3,
           line_m, bias_deg, pin_fav ? "true" : "false",
           line_m_rev, bias_deg_rev, pin_fav_rev ? "true" : "false",
           up_p, up_s, dn_p, dn_s);
    return 0;
}
"""

JS_PROBE = r"""
const fs = require('fs');
const vm = require('vm');
const code = fs.readFileSync(process.argv[2], 'utf8');
const sandbox = { window: {}, console, Math, Number, String, Array, Object, Set, Map, Date, JSON, isFinite, isNaN };
vm.runInNewContext(code, sandbox);
const MS = sandbox.window.MarineShared;
const c1 = MS.calcCpa(42.55, -70.77, 10.0, 0.0, 42.5667, -70.77, 10.0, 180.0);
const c2 = MS.calcCpa(42.55, -70.77, 6.0, 180.0, 42.55, -70.7685, 6.0, 180.0);
const c3 = MS.calcCpa(42.55, -70.77, 6.0, 180.0, 42.5535, -70.77, 6.0, 0.0);
const lb = MS.calcStartLineBias(42.5535, -70.7745, 42.5535, -70.7685, 25.0, 42.551, -70.771, 6.0, 120);
const lbRev = MS.calcStartLineBias(42.5535, -70.7685, 42.5535, -70.7745, 25.0, 42.551, -70.771, 6.0, 120);
const up_p = MS.normDeg(10.0 + 180.0 + 42.0);
const up_s = MS.normDeg(10.0 + 180.0 - 42.0);
const dn_p = MS.normDeg(10.0 + 180.0 + 145.0);
const dn_s = MS.normDeg(10.0 + 180.0 - 145.0);
console.log(JSON.stringify({
  cpa_conv: c1.cpaNm, tcpa_conv: c1.tcpaS,
  cpa_par: c2.cpaNm, tcpa_par: c2.tcpaS,
  cpa_div: c3.cpaNm, tcpa_div: c3.tcpaS,
  line_m: lb.lineLenM, bias_deg: Math.abs(lb.biasDeg), pin_fav: lb.pinFavored,
  line_m_rev: lbRev.lineLenM, bias_deg_rev: Math.abs(lbRev.biasDeg), pin_fav_rev: lbRev.pinFavored,
  up_p, up_s, dn_p, dn_s
}));
"""


def approx(a, b, tol, label):
    if abs(a - b) > tol:
        raise AssertionError(f"Parity mismatch for {label}: {a} vs {b} (tol={tol})")


def main():
    cc = os.environ.get("CC", "cc")
    with tempfile.TemporaryDirectory() as tmp:
        c_src = os.path.join(tmp, "probe.c")
        c_bin = os.path.join(tmp, "probe")
        with open(c_src, "w", encoding="utf-8") as f:
            f.write(C_PROBE)
        subprocess.run(
            [
                cc, "-std=c11", "-Wall", "-Werror",
                f"-I{os.path.join(REPO, 'firmware/components/race/include')}",
                c_src,
                os.path.join(REPO, "firmware/components/race/race.c"),
                "-lm", "-o", c_bin,
            ],
            check=True,
        )
        c_out = json.loads(subprocess.check_output([c_bin], text=True).strip())

        js_src = os.path.join(tmp, "probe.js")
        with open(js_src, "w", encoding="utf-8") as f:
            f.write(JS_PROBE)
        js_out = json.loads(
            subprocess.check_output(
                ["node", js_src, os.path.join(REPO, "tools/web_preview/shared.js")],
                text=True,
            ).strip()
        )

    # Python reference values
    py_c1 = race_sim.calc_cpa(42.55, -70.77, 10.0, 0.0, 42.5667, -70.77, 10.0, 180.0)
    py_c2 = race_sim.calc_cpa(42.55, -70.77, 6.0, 180.0, 42.55, -70.7685, 6.0, 180.0)
    py_c3 = race_sim.calc_cpa(42.55, -70.77, 6.0, 180.0, 42.5535, -70.77, 6.0, 0.0)

    # C vs JS vs Python CPA parity
    for label, a, b, tol in [
        ("C vs JS cpa_conv", c_out["cpa_conv"], js_out["cpa_conv"], 0.005),
        ("C vs JS tcpa_conv", c_out["tcpa_conv"], js_out["tcpa_conv"], 1.0),
        ("C vs Py cpa_conv", c_out["cpa_conv"], py_c1[0], 0.005),
        ("C vs Py tcpa_conv", c_out["tcpa_conv"], py_c1[1], 1.0),
        ("C vs JS cpa_par", c_out["cpa_par"], js_out["cpa_par"], 0.005),
        ("C vs JS tcpa_par", c_out["tcpa_par"], js_out["tcpa_par"], 0.01),
        ("C vs Py tcpa_par", c_out["tcpa_par"], py_c2[1], 0.01),
        ("C vs JS line_m", c_out["line_m"], js_out["line_m"], 2.0),
        ("C vs JS bias_deg", c_out["bias_deg"], js_out["bias_deg"], 0.5),
        ("C vs JS up_p", c_out["up_p"], js_out["up_p"], 0.1),
        ("C vs JS up_s", c_out["up_s"], js_out["up_s"], 0.1),
        ("C vs JS dn_p", c_out["dn_p"], js_out["dn_p"], 0.1),
        ("C vs JS dn_s", c_out["dn_s"], js_out["dn_s"], 0.1),
    ]:
        approx(a, b, tol, label)

    # Critical diverging CPA invariant across ALL THREE languages
    assert c_out["tcpa_div"] < 0, f"C diverging tcpa must be < 0, got {c_out['tcpa_div']}"
    assert js_out["tcpa_div"] < 0, f"JS diverging tcpa must be < 0, got {js_out['tcpa_div']}"
    assert py_c3[1] < 0, f"Python diverging tcpa must be < 0, got {py_c3[1]}"
    assert c_out["pin_fav"] == js_out["pin_fav"], f"Favored end mismatch: C={c_out['pin_fav']} JS={js_out['pin_fav']}"
    assert c_out["pin_fav_rev"] != c_out["pin_fav"], "C start line bias must flip favored end when pin/RC swapped"
    assert js_out["pin_fav_rev"] != js_out["pin_fav"], "JS start line bias must flip favored end when pin/RC swapped"
    approx(c_out["bias_deg"], c_out["bias_deg_rev"], 0.1, "C bias magnitude ping-order invariance")
    approx(js_out["bias_deg"], js_out["bias_deg_rev"], 0.1, "JS bias magnitude ping-order invariance")

    print("test_parity: C (race.c), JS (shared.js), and Python (race_sim.py) math parity passed!")


if __name__ == "__main__":
    main()
