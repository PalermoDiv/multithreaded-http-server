#!/usr/bin/env bash
# scripts/test.sh — tests de integración: arranca el servidor en un puerto
# libre, le lanza peticiones con curl/nc y comprueba códigos y cuerpos.
#
#   ./scripts/test.sh                          # usa ./bin/httpd
#   HTTPD_BIN=./bin/httpd-asan ./scripts/test.sh
#   HTTPD_BIN=./bin/httpd-tsan ./scripts/test.sh
#
# Compatible con el bash 3.2 de macOS.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

HTTPD_BIN="${HTTPD_BIN:-./bin/httpd}"
BENCH_BIN="${BENCH_BIN:-./bin/bench}"
if [[ ! -x "$BENCH_BIN" ]]; then
    make bin/bench
fi
if [[ ! -x "$HTTPD_BIN" ]]; then
    if [[ "$HTTPD_BIN" == "./bin/httpd" ]]; then
        make bin/httpd
    else
        echo "no existe $HTTPD_BIN (¿make debug / make tsan?)" >&2
        exit 1
    fi
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/httpd-test.XXXXXX")"
LOG="$WORK/server.log"
DOCROOT="$WORK/www"
SERVER_PID=""

cleanup() {
    if [[ -n "$SERVER_PID" ]] && kill -0 "$SERVER_PID" 2>/dev/null; then
        kill -KILL "$SERVER_PID" 2>/dev/null || true
        wait "$SERVER_PID" 2>/dev/null || true
    fi
    rm -rf "$WORK"
}
trap cleanup EXIT

# Docroot temporal: copia de www + un subdirectorio + un symlink que apunta
# FUERA del docroot (para comprobar que realpath() lo detecta) + una FIFO
# (abrirla para leer bloquearía al worker) + un directorio llamado como un
# dominio (para la redirección abierta "//evil.com").
mkdir -p "$DOCROOT/sub" "$DOCROOT/evil.com"
cp www/* "$DOCROOT/"
echo '<h1>sub</h1>' > "$DOCROOT/sub/index.html"
ln -s /etc "$DOCROOT/escape"
mkfifo "$DOCROOT/pipe"

# -p 0: el kernel elige un puerto libre y el servidor lo imprime.
# -t 4 -k 5: pocos hilos y un keep-alive largo, para que el test de apagado
# rápido distinga "cierra al momento" de "espera el timeout".
THREADS=4
"$HTTPD_BIN" -p 0 -t "$THREADS" -k 5 -r "$DOCROOT" 2>"$LOG" &
SERVER_PID=$!

PORT=""
for _ in $(seq 1 100); do
    PORT="$(sed -n 's/.*puerto=\([0-9][0-9]*\).*/\1/p' "$LOG" | head -n 1)"
    [[ -n "$PORT" ]] && break
    if ! kill -0 "$SERVER_PID" 2>/dev/null; then
        echo "el servidor murió al arrancar:" >&2
        cat "$LOG" >&2
        exit 1
    fi
    sleep 0.1
done
if [[ -z "$PORT" ]]; then
    echo "el servidor no arrancó a tiempo" >&2
    cat "$LOG" >&2
    exit 1
fi
B="http://127.0.0.1:$PORT"
echo "Tests de integración: $HTTPD_BIN en el puerto $PORT"

# --- helpers --------------------------------------------------------------
PASS=0
FAIL=0
ok()  { PASS=$((PASS + 1)); printf '  ok     %s\n' "$1"; }
bad() {
    FAIL=$((FAIL + 1))
    printf '  FALLO  %s\n' "$1"
    if [[ $# -gt 1 ]]; then printf '         %s\n' "$2"; fi
}
expect_eq() { # nombre esperado obtenido
    if [[ "$3" == "$2" ]]; then ok "$1"; else bad "$1" "esperado [$2], obtenido [$3]"; fi
}
expect_match() { # nombre regex texto
    if printf '%s' "$3" | grep -Eq -- "$2"; then ok "$1"; else bad "$1" "no contiene /$2/"; fi
}
expect_in() { # nombre obtenido valor1 valor2...
    local name=$1 got=$2
    shift 2
    for v in "$@"; do
        if [[ "$got" == "$v" ]]; then ok "$name ($got)"; return; fi
    done
    bad "$name" "obtenido [$got], esperado uno de: $*"
}
# '|| true': un fallo de curl no debe abortar el script (set -e); el test
# correspondiente fallará por el valor devuelto.
code() { curl -s -o /dev/null -w '%{http_code}' --max-time 10 "$@" || true; }
body() { curl -s --max-time 10 "$@" || true; }
# Petición "a mano" con nc. %b interpreta los \r\n del argumento.
raw()  { printf '%b' "$1" | nc -w 5 127.0.0.1 "$PORT" || true; }

# --- endpoints ------------------------------------------------------------
expect_eq    "GET / -> 200" 200 "$(code "$B/")"
expect_match "GET / sirve index.html" '<title>httpd-pool</title>' "$(body "$B/")"
expect_eq    "GET /style.css Content-Type" "text/css; charset=utf-8" \
             "$(curl -s -o /dev/null -w '%{content_type}' "$B/style.css")"
expect_eq    "GET /hello" "Hello, World!" "$(body "$B/hello")"
expect_eq    "GET /health" '{"status":"ok"}' "$(body "$B/health")"

stats="$(body "$B/stats")"
for f in uptime_s requests_total connections_total active_connections bytes_sent \
         2xx 3xx 4xx 5xx queue_len threads; do
    expect_match "GET /stats contiene \"$f\"" "\"$f\":" "$stats"
done

read -r c t <<<"$(curl -s -o /dev/null -w '%{http_code} %{time_total}' "$B/sleep?ms=50" || true)"
if [[ "$c" == 200 ]] && awk -v t="$t" 'BEGIN { exit !(t >= 0.05) }'; then
    ok "GET /sleep?ms=50 -> 200 y tarda >= 50 ms (${t}s)"
else
    bad "GET /sleep?ms=50" "code=$c time=$t"
fi
expect_eq    "GET /sleep?ms=abc -> 400" 400 "$(code "$B/sleep?ms=abc")"
expect_eq    "GET /sleep?ms=%35%30 (query codificada)" "slept 50 ms" \
             "$(body "$B/sleep?ms=%35%30")"
expect_match "GET /cpu?n=1000" '^n=1000 hash=[0-9a-f]{16}$' "$(body "$B/cpu?n=1000")"

expect_eq "POST /echo devuelve el cuerpo" "hola mundo" \
          "$(body -H 'Content-Type: text/plain' --data-binary 'hola mundo' "$B/echo")"
expect_eq "POST /echo conserva el Content-Type" "application/x-test" \
          "$(curl -s -o /dev/null -w '%{content_type}' -H 'Content-Type: application/x-test' \
             --data-binary 'x' "$B/echo")"
# Cuerpo binario de 300 KB: no cabe en el buffer de cabeceras, llega en
# muchos trozos y curl usa "Expect: 100-continue".
head -c 300000 /dev/urandom > "$WORK/blob"
curl -s --max-time 10 --data-binary @"$WORK/blob" -H 'Content-Type: application/octet-stream' \
     "$B/echo" -o "$WORK/blob.out" || true
if cmp -s "$WORK/blob" "$WORK/blob.out"; then
    ok "POST /echo con 300 KB binarios llega intacto"
else
    bad "POST /echo con 300 KB binarios"
fi

hdrs="$(curl -s -I --max-time 10 "$B/" || true)"
size="$(wc -c < www/index.html | tr -d ' ')"
expect_match "HEAD / -> 200" '^HTTP/1.1 200' "$hdrs"
expect_match "HEAD / Content-Length = tamaño de index.html" "Content-Length: $size" "$hdrs"
# Con HEAD la respuesta debe terminar justo en la línea vacía de las cabeceras.
raw 'HEAD / HTTP/1.0\r\n\r\n' > "$WORK/head.out"
if tail -c 4 "$WORK/head.out" | cmp -s - <(printf '\r\n\r\n'); then
    ok "HEAD / no envía cuerpo"
else
    bad "HEAD / no envía cuerpo" "la respuesta no termina en CRLF CRLF"
fi
expect_match "HTTP/1.0 sin keep-alive -> Connection: close" 'Connection: close' \
             "$(cat "$WORK/head.out")"
# Un HEAD que falla al parsear tampoco debe llevar cuerpo.
raw 'HEAD / HTTP/2.0\r\nHost: x\r\n\r\n' > "$WORK/head505.out"
expect_match "HEAD con versión mala -> 505" '^HTTP/1.1 505' "$(cat "$WORK/head505.out")"
if tail -c 4 "$WORK/head505.out" | cmp -s - <(printf '\r\n\r\n'); then
    ok "HEAD con error de parseo no envía cuerpo"
else
    bad "HEAD con error de parseo no envía cuerpo"
fi

# --- errores ----------------------------------------------------------------
expect_eq "GET /no-existe -> 404" 404 "$(code "$B/no-existe.html")"

hdrs="$(curl -s -i --max-time 10 -X POST "$B/hello" || true)"
expect_match "POST /hello -> 405" '^HTTP/1.1 405' "$hdrs"
expect_match "405 lleva 'Allow: GET, HEAD'" 'Allow: GET, HEAD' "$hdrs"
expect_eq "GET /echo -> 405" 405 "$(code "$B/echo")"
expect_eq "DELETE / -> 405" 405 "$(code -X DELETE "$B/")"
expect_eq "BREW / -> 501" 501 "$(code -X BREW "$B/")"
expect_eq "Transfer-Encoding: chunked -> 501" 501 \
          "$(code -H 'Transfer-Encoding: chunked' --data-binary 'x' "$B/echo")"

out="$(raw 'GET / HTTP/2.0\r\nHost: x\r\n\r\n')"
expect_match "HTTP/2.0 -> 505" '^HTTP/1.1 505' "$out"
out="$(raw 'esto no es http\r\n\r\n')"
expect_match "basura -> 400" '^HTTP/1.1 400' "$out"
out="$(raw 'GET / HTTP/1.1\r\n\r\n')"
expect_match "HTTP/1.1 sin Host -> 400" '^HTTP/1.1 400' "$out"

expect_eq "Expect desconocido -> 417" 417 "$(code -H 'Expect: tea' "$B/hello")"

# Una petición que vamos a rechazar no debe recibir "100 Continue": hay que
# responder el error directamente sin pedir el cuerpo.
out="$(curl -s -i --max-time 5 -H 'Expect: 100-continue' --data-binary @"$WORK/blob" \
        "$B/hello" || true)"
expect_match "POST de 300 KB a /hello -> 405" '^HTTP/1.1 405' "$out"
if printf '%s' "$out" | grep -q '100 Continue'; then
    bad "petición rechazada no recibe '100 Continue'"
else
    ok "petición rechazada no recibe '100 Continue'"
fi

# Cliente que promete 10 bytes de cuerpo, manda 3 y se va: no hay a quién
# responder, pero la petición debe contar en las estadísticas (como 4xx).
before="$(body "$B/stats" | sed -n 's/.*"4xx":\([0-9]*\).*/\1/p')"
raw 'POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\nabc' > /dev/null
after="$before"
for _ in $(seq 1 30); do
    after="$(body "$B/stats" | sed -n 's/.*"4xx":\([0-9]*\).*/\1/p')"
    [[ "$after" -gt "$before" ]] && break
    sleep 0.1
done
if [[ "$after" -gt "$before" ]]; then
    ok "cuerpo incompleto se contabiliza en /stats (4xx: $before -> $after)"
else
    bad "cuerpo incompleto se contabiliza en /stats" "4xx: $before -> $after"
fi

big="$(head -c 9000 /dev/zero | tr '\0' 'a')"
expect_eq "cabecera de 9 KB -> 431" 431 "$(code -H "X-Big: $big" "$B/hello")"
head -c 2000000 /dev/zero > "$WORK/big"
expect_eq "cuerpo de 2 MB -> 413" 413 "$(code --data-binary @"$WORK/big" "$B/echo")"

# --- seguridad de rutas ------------------------------------------------------
expect_in "/../../etc/passwd (--path-as-is)" \
          "$(code --path-as-is "$B/../../etc/passwd")" 403 404
expect_in "/%2e%2e/%2e%2e/etc/passwd" \
          "$(code --path-as-is "$B/%2e%2e/%2e%2e/etc/passwd")" 403 404
expect_in "/..%2f..%2fetc%2fpasswd" \
          "$(code --path-as-is "$B/..%2f..%2fetc%2fpasswd")" 403 404
expect_eq "symlink que sale del docroot -> 403" 403 "$(code "$B/escape/passwd")"
expect_eq "%00 en la ruta -> 400" 400 "$(code "$B/index.html%00.txt")"
# FIFO: sin O_NONBLOCK, open() se quedaría bloqueado para siempre.
expect_eq "FIFO en el docroot -> 403 (sin colgarse)" 403 "$(code -m 2 "$B/pipe")"

# --- directorios ---------------------------------------------------------------
hdrs="$(curl -s -i --max-time 10 "$B/sub" || true)"
expect_match "/sub -> 301" '^HTTP/1.1 301' "$hdrs"
expect_match "/sub -> Location: /sub/" 'Location: /sub/' "$hdrs"
expect_eq "/sub/ -> index.html del subdirectorio" "<h1>sub</h1>" "$(body "$B/sub/")"
hdrs="$(curl -s -i --max-time 10 "$B/sub?x=1" || true)"
expect_match "/sub?x=1 -> Location: /sub/?x=1 (conserva la query)" 'Location: /sub/\?x=1' "$hdrs"
hdrs="$(curl -s -i --max-time 10 --path-as-is "$B//evil.com" || true)"
expect_match "//evil.com -> 301" '^HTTP/1.1 301' "$hdrs"
expect_match "//evil.com -> Location: /evil.com/" 'Location: /evil.com/' "$hdrs"
if printf '%s' "$hdrs" | grep -q '^Location: //'; then
    bad "Location nunca empieza por '//' (open redirect)"
else
    ok "Location nunca empieza por '//' (open redirect)"
fi

# --- keep-alive y pipelining ---------------------------------------------------
# %{num_connects} = conexiones NUEVAS que abrió cada transferencia: la
# segunda URL debe reutilizar la conexión de la primera (0).
conns="$(curl -s -o /dev/null -o /dev/null -w '%{num_connects} ' "$B/hello" "$B/health" || true)"
expect_eq "keep-alive: 2 URLs, 1 sola conexión" "1 0 " "$conns"

out="$(raw 'GET /hello HTTP/1.1\r\nHost: x\r\n\r\nGET /health HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n')"
expect_eq "pipelining: 2 peticiones en un write -> 2 respuestas" 2 \
          "$(printf '%s' "$out" | grep -c '^HTTP/1.1 200')"
expect_match "pipelining: respuestas en orden" 'Hello, World!.*HTTP/1.1 200.*"status":"ok"' \
          "$(printf '%s' "$out" | tr -d '\r\n')"

stats="$(body "$B/stats")"
expect_match "/stats cuenta errores 4xx" '"4xx":[1-9]' "$stats"
expect_match "/stats cuenta 3xx" '"3xx":[1-9]' "$stats"

# --- cliente de benchmark ---------------------------------------------------------
# "localhost" suele resolver primero a ::1 (IPv6) y el servidor solo escucha
# en IPv4: bench debe probar las direcciones hasta encontrar una que funcione.
res="$("$BENCH_BIN" -H localhost -p "$PORT" -c 2 -d 1 -P /hello | grep '^RESULT' || true)"
expect_match "bench -H localhost: sin errores" ' errors=0 ' "$res"
expect_match "bench -H localhost: completa peticiones" ' requests=[1-9]' "$res"

# Servidor falso con nc que responde un Content-Length inválido ("0x5"): bench
# debe contarlo como error de lectura (strtoull lo leería como un 0 válido).
# Cada nc atiende UNA conexión; lanzamos varios seguidos porque bench abre
# primero una conexión de prueba (para elegir dirección) y luego reconecta.
FAKE_PORT=$(( 40000 + RANDOM % 20000 ))
( for _ in 1 2 3; do
      printf 'HTTP/1.1 200 OK\r\nContent-Length: 0x5\r\n\r\n' | nc -l "$FAKE_PORT" > /dev/null
  done ) &
FAKE_PID=$!
sleep 0.3
out="$("$BENCH_BIN" -p "$FAKE_PORT" -c 1 -d 1 -k 0 -P / || true)"
kill "$FAKE_PID" 2>/dev/null || true
pkill -f "nc -l $FAKE_PORT" 2>/dev/null || true
wait "$FAKE_PID" 2>/dev/null || true
expect_match "bench: Content-Length inválido -> error de lectura" 'read=[1-9]' "$out"

# --- apagado ordenado ------------------------------------------------------------
# Abrimos más conexiones keep-alive ociosas que hilos: unas las atiende un
# worker (dos de ellas tras una petición), las demás esperan en la cola. Con
# -k 5, si el apagado esperase al timeout de cada una tardaría >= 5 s.
exec 3<>"/dev/tcp/127.0.0.1/$PORT" 4<>"/dev/tcp/127.0.0.1/$PORT" \
     5<>"/dev/tcp/127.0.0.1/$PORT" 6<>"/dev/tcp/127.0.0.1/$PORT" \
     7<>"/dev/tcp/127.0.0.1/$PORT" 8<>"/dev/tcp/127.0.0.1/$PORT"
printf 'GET /hello HTTP/1.1\r\nHost: x\r\n\r\n' >&3
printf 'GET /hello HTTP/1.1\r\nHost: x\r\n\r\n' >&4
sleep 0.5
kill -TERM "$SERVER_PID"
for _ in $(seq 1 20); do # hasta 2 s
    kill -0 "$SERVER_PID" 2>/dev/null || break
    sleep 0.1
done
if kill -0 "$SERVER_PID" 2>/dev/null; then
    bad "SIGTERM con 6 conexiones ociosas ($THREADS hilos) -> apagado en < 2 s"
else
    ok "SIGTERM con 6 conexiones ociosas ($THREADS hilos) -> apagado en < 2 s"
fi
rc=0
wait "$SERVER_PID" || rc=$?
SERVER_PID=""
exec 3>&- 4>&- 5>&- 6>&- 7>&- 8>&-
expect_eq "SIGTERM -> el servidor sale con código 0" 0 "$rc"
expect_match "imprime estadísticas finales" 'httpd: fin\.' "$(cat "$LOG")"

if grep -Eq 'AddressSanitizer|ThreadSanitizer|LeakSanitizer|runtime error' "$LOG"; then
    bad "sin informes de sanitizers" "ver log:"
    sed -n '1,120p' "$LOG"
else
    ok "sin informes de sanitizers en el log del servidor"
fi

echo
echo "Resultado: $PASS ok, $FAIL fallos"
[[ "$FAIL" -eq 0 ]]
