#!/bin/sh
set -eu

VIEWER="shpnmv"
W=80
H=60
SCALE=8
GENS=600

awk -v w="$W" -v h="$H" -v gens="$GENS" '
BEGIN {
    srand()

    # Zufällige Startpopulation (ca. 30 % lebende Zellen; 0 = tot, >= 1 = Alter)
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            age[y, x] = (rand() < 0.30) ? 1 : 0
        }
    }

    for (g = 0; g < gens; g++) {
        # Aktuelle Generation als P3-Frame (RGB) ausgeben
        printf "P3\n%d %d\n255\n", w, h
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                a = age[y, x]
                if (a == 0) {
                    # Dunkler Hintergrund fuer hohen Kontrast
                    printf "12 14 20 "
                } else if (a == 1) {
                    # Neugeborene Zelle: leuchtendes Cyan
                    printf "0 245 255 "
                } else if (a <= 4) {
                    # Jung: Gruen
                    printf "60 230 100 "
                } else if (a <= 10) {
                    # Reifend: Gelb
                    printf "255 215 40 "
                } else if (a <= 25) {
                    # Aelter: Orange
                    printf "255 115 30 "
                } else {
                    # Stabil / sehr alt: Magenta-Rot
                    printf "210 45 120 "
                }
            }
            printf "\n"
        }
        fflush()

        # Nächste Generation berechnen (mit Torus-Wrap an den Rändern)
        for (y = 0; y < h; y++) {
            ym = (y - 1 + h) % h
            yp = (y + 1) % h
            for (x = 0; x < w; x++) {
                xm = (x - 1 + w) % w
                xp = (x + 1) % w

                n = (age[ym, xm] > 0) + (age[ym, x] > 0) + (age[ym, xp] > 0) + \
                    (age[y,  xm] > 0)                    + (age[y,  xp] > 0) + \
                    (age[yp, xm] > 0) + (age[yp, x] > 0) + (age[yp, xp] > 0)

                if (age[y, x] > 0) {
                    next_age[y, x] = (n == 2 || n == 3) ? age[y, x] + 1 : 0
                } else {
                    next_age[y, x] = (n == 3) ? 1 : 0
                }
            }
        }

        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                age[y, x] = next_age[y, x]
            }
        }

        system("sleep 0.06")
    }
}' | "$VIEWER" -l -s "$SCALE" -t "Game of Life (P3)"

