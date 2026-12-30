#!/bin/sh
set -eu

export LC_NUMERIC=C

VIEWER="shpnmv"
W=640
H=480
SCALE=1

# Startbereich in der komplexen Ebene (4:3 passend zu 640x480)
INIT_XMIN="-2.4"
INIT_XMAX="1.2"
INIT_YMIN="-1.35"
INIT_YMAX="1.35"
INIT_ITER=150

xmin="$INIT_XMIN"
xmax="$INIT_XMAX"
ymin="$INIT_YMIN"
ymax="$INIT_YMAX"
max_iter="$INIT_ITER"

# Temporaeres Verzeichnis mit zwei FIFOs anlegen
tmpdir=$(mktemp -d)
in_fifo="$tmpdir/to_viewer"
out_fifo="$tmpdir/from_viewer"
mkfifo "$in_fifo" "$out_fifo"

viewer_pid=""
cleanup() {
    if [ -n "$viewer_pid" ] && kill -0 "$viewer_pid" 2>/dev/null; then
        kill "$viewer_pid" 2>/dev/null || true
    fi
    rm -rf "$tmpdir"
}
trap cleanup EXIT INT TERM

# pnmview im Hintergrund starten
"$VIEWER" -d -s "$SCALE" -t "Mandelbrot Zoom (r=Reset, q=Quit)" -e rect,key \
    <"$in_fifo" >"$out_fifo" &
viewer_pid=$!

# Erst Schreib-Ende, dann Lese-Ende oeffnen (passend zum Kindprozess)
exec 3>"$in_fifo"
exec 4<"$out_fifo"

render_mandelbrot() {
    awk -v w="$W" -v h="$H" \
        -v xmin="$xmin" -v xmax="$xmax" \
        -v ymin="$ymin" -v ymax="$ymax" \
        -v max_iter="$max_iter" '
    BEGIN {
        dx = (xmax - xmin) / w
        dy = (ymax - ymin) / h
        log2 = log(2)
        twopi = 2 * atan2(0, -1)

        printf "P3\n%d %d\n255\n", w, h
        fflush()

        for (py = 0; py < h; py++) {
            cy = ymin + py * dy
            for (px = 0; px < w; px++) {
                cx = xmin + px * dx
                zx = 0; zy = 0; iter = 0

                # Groesserer Escape-Radius (256) fuer sauberes Smooth Coloring
                while (zx*zx + zy*zy <= 256 && iter < max_iter) {
                    tmp = zx*zx - zy*zy + cx
                    zy = 2 * zx * zy + cy
                    zx = tmp
                    iter++
                }

                if (iter == max_iter) {
                    printf "0 0 0 "
                } else {
                    zn = sqrt(zx*zx + zy*zy)
                    nu = iter + 1 - log(log(zn)) / log2
                    t  = nu / max_iter

                    # Harmonische Sinus-Palette ohne Farbspruenge
                    r = int(127.5 * (1 + sin(twopi * (t * 3.0 + 0.0))))
                    g = int(127.5 * (1 + sin(twopi * (t * 3.0 + 0.33))))
                    b = int(127.5 * (1 + sin(twopi * (t * 3.0 + 0.67))))

                    if (r < 0) r = 0; else if (r > 255) r = 255
                    if (g < 0) g = 0; else if (g > 255) g = 255
                    if (b < 0) b = 0; else if (b > 255) b = 255

                    printf "%d %d %d ", r, g, b
                }
            }
            printf "\n"
            fflush()
        }
    }' >&3
}

# Erstes Bild zeichnen
render_mandelbrot || exit 0

# Events zeilenweise von pnmview lesen
while read -r ev a b c d <&4; do
    case "$ev" in
        CLOSE)
            break
            ;;
        RECT)
            bounds=$(awk -v w="$W" -v h="$H" \
                -v xmin="$xmin" -v xmax="$xmax" \
                -v ymin="$ymin" -v ymax="$ymax" \
                -v x1="$a" -v y1="$b" -v x2="$c" -v y2="$d" '
            BEGIN {
                nx1 = xmin + (x1 / w) * (xmax - xmin)
                nx2 = xmin + ((x2 + 1) / w) * (xmax - xmin)
                ny1 = ymin + (y1 / h) * (ymax - ymin)
                ny2 = ymin + ((y2 + 1) / h) * (ymax - ymin)

                # Seitenverhaeltnis (w:h) um das Zentrum des Rahmens erhalten
                cx = (nx1 + nx2) / 2
                cy = (ny1 + ny2) / 2
                span_x = nx2 - nx1
                span_y = ny2 - ny1
                target = w / h

                if (span_y > 0 && span_x / span_y > target) {
                    span_y = span_x / target
                } else {
                    span_x = span_y * target
                }

                nx1 = cx - span_x / 2
                nx2 = cx + span_x / 2
                ny1 = cy - span_y / 2
                ny2 = cy + span_y / 2

                # Volle 64-Bit-double-Praezision fuer tiefe Zooms
                printf "%.17g %.17g %.17g %.17g\n", nx1, nx2, ny1, ny2
            }')
            set -- $bounds
            xmin="$1"
            xmax="$2"
            ymin="$3"
            ymax="$4"
            max_iter=$((max_iter + 60))
            render_mandelbrot || break
            ;;
        KEY)
            case "$a" in
                q|Escape)
                    break
                    ;;
                r)
                    xmin="$INIT_XMIN"
                    xmax="$INIT_XMAX"
                    ymin="$INIT_YMIN"
                    ymax="$INIT_YMAX"
                    max_iter="$INIT_ITER"
                    render_mandelbrot || break
                    ;;
            esac
            ;;
    esac
done

