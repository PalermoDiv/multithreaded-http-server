#!/usr/bin/env bash
# scripts/bench.sh — barrido de tamaños de pool. Para cada número de hilos
# arranca el servidor, mide /hello (coste puro del servidor), /sleep (E/S
# simulada) y /cpu (CPU), y al final imprime una tabla en Markdown.
#
# Variables de entorno (con sus valores por defecto):
#   THREADS="1 2 4 8 16 32"  CONNS=64  DURATION=5  WARMUP=1
#   SLEEP_MS=10  CPU_N=1000000  BENCH_CPU=1 (0 para saltarse /cpu)
#   HTTPD_BIN=./bin/httpd  BENCH_BIN=./bin/bench
#
# Ejemplo rápido:  THREADS="1 8" DURATION=2 ./scripts/bench.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

THREADS="${THREADS:-1 2 4 8 16 32}"
CONNS="${CONNS:-64}"
DURATION="${DURATION:-5}"
WARMUP="${WARMUP:-1}"
SLEEP_MS="${SLEEP_MS:-10}"
CPU_N="${CPU_N:-1000000}"
BENCH_CPU="${BENCH_CPU:-1}"
HTTPD_BIN="${HTTPD_BIN:-./bin/httpd}"
BENCH_BIN="${BENCH_BIN:-./bin/bench}"

if ! [[ "$SLEEP_MS" =~ ^[0-9]+$ ]]; then
    echo "SLEEP_MS debe ser un entero >= 0" >&2
    exit 2
fi

if [[ ! -x "$HTTPD_BIN" || ! -x "$BENCH_BIN" ]]; then
    make -s all
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/httpd-bench.XXXXXX")"
LOG="$WORK/server.log"
SERVER_PID=""
PORT=""

cleanup() {
    if [[ -n "$SERVER_PID" ]] && kill -0 "$SERVER_PID" 2>/dev/null; then
        kill -KILL "$SERVER_PID" 2>/dev/null || true
        wait "$SERVER_PID" 2>/dev/null || true
    fi
    rm -rf "$WORK"
}
trap cleanup EXIT

start_server() { # hilos
    : > "$LOG"
    "$HTTPD_BIN" -p 0 -t "$1" 2>"$LOG" &
    SERVER_PID=$!
    PORT=""
    for _ in $(seq 1 50); do
        PORT="$(sed -n 's/.*puerto=\([0-9][0-9]*\).*/\1/p' "$LOG" | head -n 1)"
        [[ -n "$PORT" ]] && return 0
        if ! kill -0 "$SERVER_PID" 2>/dev/null; then
            echo "el servidor murió al arrancar:" >&2
            cat "$LOG" >&2
            SERVER_PID=""
            exit 1
        fi
        sleep 0.1
    done
    echo "el servidor no arrancó" >&2
    cat "$LOG" >&2
    exit 1
}

stop_server() {
    kill -TERM "$SERVER_PID"
    wait "$SERVER_PID" || true
    SERVER_PID=""
}

# Ejecuta bench y devuelve solo la línea "RESULT ..." (la salida completa
# queda en $WORK/last.txt por si hay que mirarla).
run_bench() { # ruta duración
    "$BENCH_BIN" -p "$PORT" -c "$CONNS" -d "$2" -P "$1" > "$WORK/last.txt"
    grep '^RESULT' "$WORK/last.txt"
}

# Extrae un campo "clave=valor" de una línea RESULT.
field() { # línea clave
    printf '%s\n' "$1" | sed -n "s/.* $2=\([^ ]*\).*/\1/p"
}

us_to_ms() { awk -v us="$1" 'BEGIN { printf "%.2f", us / 1000 }'; }

NCPU="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo '?')"
echo "Barrido: hilos=[$THREADS] conexiones=$CONNS duración=${DURATION}s núcleos=$NCPU" >&2

ROWS=""
for t in $THREADS; do
    echo "== $t hilo(s)" >&2
    start_server "$t"

    # Calentamiento: caches, páginas de memoria, predictores... la primera
    # medición en frío siempre sale peor.
    "$BENCH_BIN" -p "$PORT" -c "$CONNS" -d "$WARMUP" -P /hello > /dev/null

    hello="$(run_bench /hello "$DURATION")"
    echo "   /hello    $hello" >&2
    sleep_res="$(run_bench "/sleep?ms=$SLEEP_MS" "$DURATION")"
    echo "   /sleep    $sleep_res" >&2
    cpu_cols="| - | - "
    if [[ "$BENCH_CPU" == 1 ]]; then
        cpu="$(run_bench "/cpu?n=$CPU_N" "$DURATION")"
        echo "   /cpu      $cpu" >&2
        cpu_cols="| $(field "$cpu" rps) | $(us_to_ms "$(field "$cpu" p99_us)") "
    fi
    stop_server

    # Máximo teórico de /sleep: cada hilo hace como mucho 1000/ms peticiones
    # por segundo, y nunca hay más hilos ocupados que conexiones.
    # Con SLEEP_MS=0 no hay límite teórico (y no se puede dividir por 0).
    busy=$(( t < CONNS ? t : CONNS ))
    if [[ "$SLEEP_MS" -gt 0 ]]; then
        theory=$(( busy * 1000 / SLEEP_MS ))
    else
        theory="-"
    fi

    ROWS="$ROWS| $t | $(field "$hello" rps) | $(us_to_ms "$(field "$hello" p99_us)") "
    ROWS="$ROWS| $(field "$sleep_res" rps) | $theory | $(us_to_ms "$(field "$sleep_res" p99_us)") "
    ROWS="$ROWS| $(field "$sleep_res" starved) ${cpu_cols}|"$'\n'
done

echo
echo "Conexiones: $CONNS, duración: ${DURATION}s por prueba, /sleep?ms=$SLEEP_MS, /cpu?n=$CPU_N, núcleos: $NCPU"
echo
echo "| hilos | /hello req/s | /hello p99 ms | /sleep req/s | /sleep teórico | /sleep p99 ms | /sleep conexiones sin respuesta | /cpu req/s | /cpu p99 ms |"
echo "|------:|-------------:|--------------:|-------------:|---------------:|--------------:|-------------------------------:|-----------:|------------:|"
printf '%s' "$ROWS"
