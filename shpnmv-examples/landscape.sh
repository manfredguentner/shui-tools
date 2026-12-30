#!/bin/sh
set -eu

export LC_NUMERIC=C

VIEWER="shpnmv"
W=320
H=240
SCALE=2

awk -v w="$W" -v h="$H" '
function abs(v) { return (v < 0) ? -v : v }
function clamp(v) {
    if (v < 0) return 0
    if (v > 255) return 255
    return int(v)
}
function lerp(a, b, t) {
    return a + (b - a) * t
}
# Hintere Bergkette (schneebedeckt)
function ridge_far(x) {
    return 112 - 34 * sin(x * 0.019 + 0.4) \
               - 18 * sin(x * 0.047 + 1.9) \
               -  7 * cos(x * 0.110)
}
# Vordere Bergkette (dunkler, bewaldet)
function ridge_near(x) {
    return 134 - 19 * sin(x * 0.025 + 2.5) \
               - 10 * cos(x * 0.063 + 0.7) \
               -  4 * sin(x * 0.150)
}
# Uferlinie im Vordergrund
function shore(x) {
    return 192 + 12 * sin(x * 0.022 - 0.5) + 4 * cos(x * 0.08)
}

BEGIN {
    sun_x = 242; sun_y = 66; sun_r = 18
    horizon = 148

    printf "P3\n%d %d\n255\n", w, h

    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            in_water = (y >= horizon)
            ry = in_water ? (2 * horizon - y + 2.2 * sin(y * 0.55 + x * 0.08)) : y

            # 1. Himmel (Farbverlauf von tiefblau nach warm-orange am Horizont)
            t = ry / horizon
            if (t < 0) t = 0
            if (t > 1) t = 1
            r = lerp(32, 250, t * t)
            g = lerp(75, 165, t)
            b = lerp(175, 115, t)

            # 2. Sonne & sanfter Glow
            dx = x - sun_x
            dy = ry - sun_y
            dist = sqrt(dx * dx + dy * dy)
            if (dist < sun_r) {
                r = 255; g = 248; b = 195
            } else if (dist < 62) {
                glow = (1 - (dist - sun_r) / (62 - sun_r))
                glow = glow * glow * 0.65
                r = lerp(r, 255, glow)
                g = lerp(g, 215, glow)
                b = lerp(b, 130, glow)
            }

            # 3. Wolken
            c1 = ((x - 75) / 42) ^ 2 + ((ry - 48) / 11) ^ 2
            c2 = ((x - 105) / 28) ^ 2 + ((ry - 42) / 9) ^ 2
            c3 = ((x - 180) / 34) ^ 2 + ((ry - 34) / 8) ^ 2
            if (!in_water && (c1 < 1 || c2 < 1 || c3 < 1)) {
                r = lerp(r, 255, 0.72)
                g = lerp(g, 240, 0.72)
                b = lerp(b, 232, 0.72)
            }

            # 4. Hintere Berge mit Schneekappen & Lichtseite (Sonne rechts)
            rf = ridge_far(x)
            if (ry >= rf) {
                slope = ridge_far(x + 1) - rf
                lit = (slope < 0) ? 1.18 : 0.72
                if (ry < rf + 18) {
                    r = 232 * lit; g = 236 * lit; b = 248 * lit
                } else {
                    r = 92 * lit; g = 88 * lit; b = 128 * lit
                }
            }

            # 5. Vordere Berge (huegelig, waldig)
            rn = ridge_near(x)
            if (ry >= rn) {
                slope = ridge_near(x + 1) - rn
                lit = (slope < 0) ? 1.22 : 0.68
                r = 38 * lit; g = 74 * lit; b = 62 * lit
            }

            # 6. Wasser-Effekt (Spiegelung + Wellen + Glitzern)
            if (in_water) {
                wt = (y - horizon) / (h - horizon)
                r = lerp(r * 0.78, 22, wt * 0.55)
                g = lerp(g * 0.85, 68, wt * 0.45)
                b = lerp(b * 1.05, 132, wt * 0.35)

                # Glitzernde Sonnenbahn auf dem See
                ripple = sin(y * 0.85 + x * 0.05) * 4
                spread = 10 + (y - horizon) * 0.42
                if (abs(x - sun_x + ripple) < spread && sin(y * 1.3 + x * 0.09) > 0.25) {
                    r = lerp(r, 255, 0.75)
                    g = lerp(g, 232, 0.75)
                    b = lerp(b, 145, 0.75)
                }
            }

            # 7. Wiese & Ufer im Vordergrund
            sh = shore(x)
            if (y >= sh) {
                gt = (y - sh) / (h - sh)
                r = lerp(58, 28, gt)
                g = lerp(138, 86, gt)
                b = lerp(46, 32, gt)
            }

            # 8. Zwei kleine Tannen am linken Ufer
            if (x >= 26 && x <= 54 && y >= 156 && y <= 204) {
                tx = x - 40
                ty = y - 156
                if (ty > 40 && abs(tx) <= 2) {
                    r = 62; g = 40; b = 26
                } else if (ty <= 40 && abs(tx) <= (ty * 0.34)) {
                    r = 18; g = 68; b = 34
                }
            }
            if (x >= 56 && x <= 78 && y >= 168 && y <= 206) {
                tx = x - 67
                ty = y - 168
                if (ty > 31 && abs(tx) <= 2) {
                    r = 62; g = 40; b = 26
                } else if (ty <= 31 && abs(tx) <= (ty * 0.35)) {
                    r = 24; g = 82; b = 38
                }
            }

            printf "%d %d %d ", clamp(r), clamp(g), clamp(b)
        }
        printf "\n"
        fflush()
    }
}' | "$VIEWER" -d -l -s "$SCALE" -t "Landschaft 320x240 (P3)"
