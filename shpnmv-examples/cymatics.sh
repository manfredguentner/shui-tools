#!/bin/sh
set -eu

export LC_NUMERIC=C

VIEWER="shpnmv"
W=200
H=200
SCALE=2

# Start-Moden (klassische Chladni-Platte)
n="1.0"
m="4.0"
base_freq=110
audio_on=1
audio_pid=""

# Temporaere FIFOs fuer bidirektionale Pipe zu shpnmv
tmpdir=$(mktemp -d)
in_fifo="$tmpdir/to_viewer"
out_fifo="$tmpdir/from_viewer"
mkfifo "$in_fifo" "$out_fifo"

stop_audio() {
    if [ -n "$audio_pid" ] && kill -0 "$audio_pid" 2>/dev/null; then
        kill "$audio_pid" 2>/dev/null || true
        wait "$audio_pid" 2>/dev/null || true
    fi
    audio_pid=""
}

start_audio() {
    stop_audio
    [ "$audio_on" -eq 1 ] || return 0

    # Frequenz nach Chladni-Naeherung fuer quadratische Platten: f ~ n^2 + m^2
    freq=$(awk -v n="$n" -v m="$m" -v bf="$base_freq" '
        BEGIN {
            f = bf * (n*n + m*m) / 5.0
            if (f < 80) f = 80
            if (f > 2000) f = 2000
            printf "%.1f\n", f
        }')

    if command -v ffplay >/dev/null 2>&1; then
        ffplay -nodisp -autoexit -loglevel quiet \
            -f lavfi -i "sine=frequency=${freq}" -af "volume=0.15" >/dev/null 2>&1 &
        audio_pid=$!
    elif command -v play >/dev/null 2>&1; then
        play -q -n synth sin "$freq" vol 0.15 >/dev/null 2>&1 &
        audio_pid=$!
    elif command -v speaker-test >/dev/null 2>&1; then
        speaker-test -t sine -f "$freq" -l 0 >/dev/null 2>&1 &
        audio_pid=$!
    fi
}

viewer_pid=""
cleanup() {
    stop_audio
    if [ -n "$viewer_pid" ] && kill -0 "$viewer_pid" 2>/dev/null; then
        kill "$viewer_pid" 2>/dev/null || true
    fi
    rm -rf "$tmpdir"
}
trap cleanup EXIT INT TERM

"$VIEWER" -s "$SCALE" -t "Chladni / Cymatics (+/- m, Pfeile n/m, 1-5 Presets, a Audio, q Quit)" \
    -e key <"$in_fifo" >"$out_fifo" &
viewer_pid=$!

exec 3>"$in_fifo"
exec 4<"$out_fifo"

render_chladni() {
    awk -v w="$W" -v h="$H" -v n="$n" -v m="$m" '
    function abs(v) { return (v < 0) ? -v : v }
    BEGIN {
        pi = atan2(0, -1)
        printf "P3\n%d %d\n255\n", w, h
        for (y = 0; y < h; y++) {
            ny = y / (h - 1)
            for (x = 0; x < w; x++) {
                nx = x / (w - 1)
                val = cos(n * pi * nx) * cos(m * pi * ny) - \
                      cos(m * pi * nx) * cos(n * pi * ny)
                a = abs(val)

                # Scharfe Sand-Knotenlinie + sanfter Halo
                if (a < 0.08) {
                    r = 250; g = 235; b = 170
                } else if (a < 0.22) {
                    t = 1 - (a - 0.08) / 0.14
                    r = int(20 + 185 * t)
                    g = int(28 + 160 * t)
                    b = int(45 + 95 * t)
                } else {
                    t = a / 2.0
                    if (t > 1) t = 1
                    r = int(12 + 25 * t)
                    g = int(18 + 38 * t)
                    b = int(32 + 65 * t)
                }
                printf "%d %d %d ", r, g, b
            }
            printf "\n"
        }
        fflush()
    }' >&3
}

print_status() {
    freq=$(awk -v n="$n" -v m="$m" -v bf="$base_freq" '
        BEGIN { printf "%.1f", bf * (n*n + m*m) / 5.0 }')
    printf "\rChladni: n=%s  m=%s  f=%s Hz  Audio=%s   " "$n" "$m" "$freq" \
        "$([ "$audio_on" -eq 1 ] && echo AN || echo AUS)"
}

# Startzustand rendern
render_chladni || exit 0
start_audio
print_status

while read -r ev key _ <&4; do
    case "$ev" in
        CLOSE)
            break
            ;;
        KEY)
            changed=1
            case "$key" in
                q|Escape)
                    break
                    ;;
                # Stufenlos (0.1er Schritte) auf m
                plus|equal|KP_Add)
                    m=$(awk -v m="$m" 'BEGIN { printf "%.1f", m + 0.1 }')
                    ;;
                minus|KP_Subtract)
                    m=$(awk -v m="$m" 'BEGIN { v = m - 0.1; if (v < 0.5) v = 0.5; printf "%.1f", v }')
                    ;;
                # Ganze Schritte per Pfeiltasten
                Up)
                    m=$(awk -v m="$m" 'BEGIN { printf "%.1f", m + 1.0 }')
                    ;;
                Down)
                    m=$(awk -v m="$m" 'BEGIN { v = m - 1.0; if (v < 1.0) v = 1.0; printf "%.1f", v }')
                    ;;
                Right)
                    n=$(awk -v n="$n" 'BEGIN { printf "%.1f", n + 1.0 }')
                    ;;
                Left)
                    n=$(awk -v n="$n" 'BEGIN { v = n - 1.0; if (v < 1.0) v = 1.0; printf "%.1f", v }')
                    ;;
                # Klassische Chladni-Presets
                1) n="1.0"; m="2.0" ;;
                2) n="1.0"; m="4.0" ;;
                3) n="2.0"; m="5.0" ;;
                4) n="3.0"; m="5.0" ;;
                5) n="4.0"; m="7.0" ;;
                a)
                    if [ "$audio_on" -eq 1 ]; then
                        audio_on=0
                        stop_audio
                    else
                        audio_on=1
                        start_audio
                    fi
                    print_status
                    changed=0
                    ;;
                *)
                    changed=0
                    ;;
            esac

            if [ "$changed" -eq 1 ]; then
                render_chladni || break
                start_audio
                print_status
            fi
            ;;
    esac
done
printf "\n"

