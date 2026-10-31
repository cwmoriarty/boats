# Sailing Handicap Monitor & Local Race Tracker

## Overview
This feature set adapts the 800×800 round display for **tactical sailing regattas** and **handicap fleet tracking** (PHRF Time-on-Distance / Time-on-Time, Portsmouth Yardstick, and ORC/IRC ratings).

Instead of functioning only as a static shore station, the display transforms into a live cockpit instrument that:
1. **Tracks "Own Ship"** dynamically using incoming GPS (`$GPRMC`) or AIS own-ship (`!AIVDO`) reports.
2. **Monitors Competitors in Real Time**: Evaluates who is ahead or behind along the course axis.
3. **Calculates Projected Handicap Deltas**: Continuously computes whether you are saving your time against competitor boats or losing time on corrected handicap.
4. **Visualizes Race Tactics on an 800×800 Round Display**:
   - **Course-Up Mode**: Boat heading points straight up.
   - **Color-Coded Hulls**: Green = you are saving your time (+ lead); Red = competitor is winning on handicap; Yellow = tight margin (±15s).
   - **Laylines & Wind Shifts**: Dynamic laylines projected from marks based on True Wind Direction (TWD).
   - **Start Line / Pre-Start Mode**: 5-4-1-0 countdown timer, line bias indicator (port vs starboard favored end in degrees and meters), and time-to-burn.
   - **Handicap Leaderboard Table**: Real-time standings showing boat, sail number, PHRF, DTM, SOG, VMC, and corrected time delta.

---

## Testing & Simulating Without Real Hardware

You do **not** need the physical ESP32-P4 hardware or an RTL-SDR dongle to test and develop these features. We have provided two simulation environments:

### 1. Interactive 800×800 Web Cockpit Simulator
A standalone browser-based simulation that renders the exact round touchscreen display:
* Open `tools/web_preview/index.html` in any browser:
  ```sh
  open tools/web_preview/index.html
  ```
* **Features**:
  * Tap **"COURSE-UP"** / **"NORTH-UP"** to toggle map orientation.
  * Tap the top pill (**"START -04:32"**) to view the Pre-Start sequence, countdown timer, and line bias advantage.
  * Tap the left pill (**"FLEET"**) to open the full Live Handicap Leaderboard table.
  * Watch competitor hulls tack upwind and bear away downwind, with hulls color-coded green, red, or yellow based on real-time handicap status.

### 2. Sailing Regatta & NMEA Stream Simulator (`tools/race_sim.py`)
A Python regatta simulator that models a sailing race with start line, windward mark, and five competing yachts with realistic polar speeds:
* **Run**:
  ```sh
  python3 tools/race_sim.py
  ```
* **Capabilities**:
  * Serves standard NMEA 0183 sentences over **TCP port 10110** (compatible with the display's `nmea_client`).
  * Broadcasts NMEA 0183 over **UDP port 10110**.
  * Emits `!AIVDO` and `$GPRMC` for own ship, `!AIVDM` for competitors, and Type 21 AtoN messages for the windward buoy.
  * Displays a live ASCII leaderboard in your terminal updated every second.
  * Serves the web simulator dashboard on `http://localhost:8088/`.

### 3. Native Host Unit Tests
Run the C unit test suite directly on macOS or Linux:
```sh
firmware/test/host/run_tests.sh
```
Covers:
* AIS `!AIVDM` vs `!AIVDO` own-ship decoding and `$GPRMC` parsing.
* VMC (Velocity Made Good to Course/Mark) trigonometry.
* Starboard vs Port tack classification.
* PHRF Time-on-Distance and Time-on-Time handicap formulas.
* Start line bias and time-to-burn countdown calculations.

---

## Mathematical Formulation

### 1. PHRF Time-on-Distance (ToD)
* Base formula:
  $$\text{Corrected Time} = \text{Elapsed Time} - (\text{PHRF} \times D_{\text{rem}})$$
* Between Own Ship ($A$) and Competitor ($B$):
  $$\text{Time Allowance} = (\text{PHRF}_B - \text{PHRF}_A) \times D_{\text{rem}}$$
  * If $\text{PHRF}_B > \text{PHRF}_A$, $B$ is a slower boat; Own Ship owes $B$ time.
* Real-time projected time to mark:
  $$t_{\text{own}} = \frac{\text{DTM}_{\text{own}}}{\text{SOG}_{\text{own}}} \times 3600, \quad t_{\text{comp}} = \frac{\text{DTM}_{\text{comp}}}{\text{SOG}_{\text{comp}}} \times 3600$$
* **Live Corrected Margin**:
  $$\Delta T_{\text{corr}} = (t_{\text{comp}} - t_{\text{own}}) - \text{Time Allowance}$$
  * $\Delta T_{\text{corr}} > +15\text{ s} \implies$ **Saving Time (Winning)** (Green hull)
  * $\Delta T_{\text{corr}} < -15\text{ s} \implies$ **Losing Time** (Red hull)
  * $|\Delta T_{\text{corr}}| \le 15\text{ s} \implies$ **Tight Match** (Yellow hull)

### 2. Velocity Made Good to Course/Mark (VMC)
$$\text{VMC} = \text{SOG} \times \cos(\text{COG} - \text{BearingToMark})$$

### 3. Tack Determination (Starboard vs. Port)
Relative wind angle:
$$\theta_{\text{rel}} = (\text{COG} - \text{TWD} + 360^\circ) \bmod 360^\circ$$
* If $180^\circ \le \theta_{\text{rel}} < 360^\circ$: Wind is over the starboard bow $\implies$ **Starboard Tack** (Right of way).
* If $0^\circ < \theta_{\text{rel}} < 180^\circ$: Wind is over the port bow $\implies$ **Port Tack** (Give-way boat).

### 4. Start Line Bias & Time-to-Burn
* Let line vector point from Committee Boat to Pin.
* Line bias angle:
  $$\Delta \theta_{\text{bias}} = \text{TWD} - (\text{Bearing}_{\text{line}} + 90^\circ)$$
  * Positive bias: Pin end is favored.
  * Negative bias: Committee Boat end is favored.
* Distance advantage:
  $$D_{\text{adv}} = \text{Length}_{\text{line}} \times \sin(\Delta \theta_{\text{bias}})$$
* Time to burn before start gun:
  $$\text{Time to Burn} = t_{\text{countdown}} - \frac{d_{\text{line}}}{\text{Speed}_{\text{m/s}}}$$
