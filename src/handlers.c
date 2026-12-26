/*
 * handlers.c — lo que hace un worker con cada conexión.
 *
 * Organización del archivo (si lo lees por primera vez, empieza por el
 * final, handle_connection(), y sube):
 *   1. Endpoints: /hello, /health, /stats, /sleep, /cpu, /echo, estáticos.
 *   2. Enrutado: elegir endpoint según ruta y método (405/501).
 *   3. Una conexión: handle_connection() repite serve_request() mientras
 *      haya keep-alive; serve_request() = read_request_head() + read_body()
 *      + handler. Ahí viven pipelining, timeouts, apagado y cierre.
 *
 * LIMITACIÓN CLÁSICA de este modelo (pool de hilos + E/S bloqueante):
 *   un worker se dedica a UNA conexión desde que la saca de la cola hasta que
 *   se cierra. Con keep-alive, una conexión inactiva (el navegador la deja
 *   abierta "por si acaso") tiene a un hilo entero dormido en read() hasta
 *   el timeout. Con 8 hilos, 8 clientes ociosos bloquean el servidor y el
 *   resto espera en la cola. Es "un hilo por conexión mientras está activa".
 *
 *   Los servidores modernos (nginx, Node, Go por dentro) usan un bucle de
 *   eventos: epoll (Linux) o kqueue (BSD/macOS) avisan de QUÉ sockets tienen
 *   datos, y un solo hilo atiende miles de conexiones porque nunca se
 *   bloquea esperando a una concreta. Las conexiones ociosas solo cuestan
 *   memoria, no hilos. El precio: el código se vuelve una máquina de estados
 *   (hay que guardar "por dónde iba" cada conexión entre lecturas).
 */
#include "handlers.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h> /* strcasecmp */
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "http.h"
#include "stats.h"

/* Tras este número de peticiones cerramos la conexión aunque el cliente
 * quiera seguir. Así ningún cliente acapara un worker para siempre y las
 * conexiones que esperan en la cola acaban teniendo turno. */
#define MAX_REQUESTS_PER_CONN 1000

/* Todo lo que un endpoint necesita saber de la petición en curso. */
typedef struct {
    server_t             *srv;
    const http_request_t *req;
    const char           *path;     /* ruta ya decodificada (%XX -> bytes) */
    const char           *body;     /* cuerpo de la petición (puede ser NULL) */
    size_t                body_len;
    http_response_t      *res;
} ctx_t;

typedef void (*handler_fn)(const ctx_t *c);

static const char TEXT_PLAIN[] = "text/plain; charset=utf-8";
static const char APP_JSON[]   = "application/json";

/* ======================================================================== */
/* 1. Endpoints                                                             */
/* ======================================================================== */

static long clamp(long v, long lo, long hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* GET /hello — el endpoint más barato posible: mide el coste del propio
 * servidor (parsear, escribir, cambiar de contexto) sin trabajo extra. */
static void handle_hello(const ctx_t *c)
{
    static const char msg[] = "Hello, World!\n";
    http_send_response(c->res, 200, TEXT_PLAIN, msg, sizeof msg - 1, NULL);
}

static void handle_health(const ctx_t *c)
{
    static const char msg[] = "{\"status\":\"ok\"}\n";
    http_send_response(c->res, 200, APP_JSON, msg, sizeof msg - 1, NULL);
}

static void handle_stats(const ctx_t *c)
{
    stats_snapshot_t s;
    stats_snapshot(&s);
    char body[1024];
    int n = snprintf(body, sizeof body,
                     "{\"uptime_s\":%.3f,"
                     "\"requests_total\":%llu,"
                     "\"connections_total\":%llu,"
                     "\"active_connections\":%llu,"
                     "\"bytes_sent\":%llu,"
                     "\"status\":{\"2xx\":%llu,\"3xx\":%llu,\"4xx\":%llu,\"5xx\":%llu},"
                     "\"queue_len\":%zu,"
                     "\"threads\":%zu}\n",
                     s.uptime_s, s.requests_total, s.connections_total,
                     s.active_connections, s.bytes_sent, s.status_2xx,
                     s.status_3xx, s.status_4xx, s.status_5xx,
                     threadpool_queue_len(c->srv->pool), c->srv->nthreads);
    if (n < 0 || (size_t)n >= sizeof body) {
        http_send_error(c->res, 500, NULL);
        return;
    }
    http_send_response(c->res, 200, APP_JSON, body, (size_t)n, NULL);
}

/*
 * GET /sleep?ms=N — simula trabajo LIMITADO POR E/S (esperar a una base de
 * datos, a otro servicio HTTP, al disco...). El hilo no usa CPU: solo espera.
 *
 * Aquí se ve por qué importa el tamaño del pool: cada worker atiende como
 * mucho 1000/ms peticiones por segundo, así que
 *
 *     throughput máximo ≈ hilos × 1000 / ms
 *
 * Con ms=10: 1 hilo -> ~100 req/s, 8 hilos -> ~800, 32 hilos -> ~3200.
 * Para cargas de E/S conviene tener MUCHOS más hilos que núcleos.
 */
static void handle_sleep(const ctx_t *c)
{
    long ms = 100;
    if (http_query_get_long(c->req->query, "ms", &ms) < 0) {
        http_send_error(c->res, 400, NULL);
        return;
    }
    ms = clamp(ms, 0, 5000);

    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    /* nanosleep deja en 'ts' lo que faltaba si una señal lo interrumpe. */
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
        ;

    char body[64];
    int n = snprintf(body, sizeof body, "slept %ld ms\n", ms);
    http_send_response(c->res, 200, TEXT_PLAIN, body, (size_t)n, NULL);
}

/*
 * GET /cpu?n=N — trabajo LIMITADO POR CPU: N iteraciones de un hash FNV-1a.
 * Cada iteración depende de la anterior, así que el compilador no puede
 * saltárselas ni paralelizarlas, y como devolvemos el resultado tampoco puede
 * eliminar el bucle.
 *
 * Aquí más hilos NO ayudan pasado cierto punto: el throughput escala hasta
 * el número de núcleos (8 en un M1/M2) y luego se estanca; con más hilos solo
 * añadimos cambios de contexto. (Y si el cliente de benchmark corre en la
 * misma máquina, también compite por esos núcleos.)
 */
static void handle_cpu(const ctx_t *c)
{
    long n = 1000000;
    if (http_query_get_long(c->req->query, "n", &n) < 0) {
        http_send_error(c->res, 400, NULL);
        return;
    }
    n = clamp(n, 1, 100000000);

    uint64_t h = 1469598103934665603ULL; /* FNV offset basis */
    for (long i = 0; i < n; i++) {
        h ^= (uint64_t)i;
        h *= 1099511628211ULL;           /* FNV prime */
    }

    char body[96];
    int len = snprintf(body, sizeof body, "n=%ld hash=%016llx\n", n,
                       (unsigned long long)h);
    http_send_response(c->res, 200, TEXT_PLAIN, body, (size_t)len, NULL);
}

/* POST /echo — devuelve el cuerpo tal cual, con el mismo Content-Type. */
static void handle_echo(const ctx_t *c)
{
    const char *ctype = c->req->content_type[0] != '\0'
                            ? c->req->content_type
                            : "application/octet-stream";
    http_send_response(c->res, 200, ctype, c->body, c->body_len, NULL);
}

/* --- Archivos estáticos --------------------------------------------------- */

static const char *mime_type(const char *path)
{
    static const struct { const char *ext, *type; } types[] = {
        { "html", "text/html; charset=utf-8" },
        { "htm",  "text/html; charset=utf-8" },
        { "css",  "text/css; charset=utf-8" },
        { "js",   "text/javascript; charset=utf-8" },
        { "json", "application/json" },
        { "png",  "image/png" },
        { "jpg",  "image/jpeg" },
        { "jpeg", "image/jpeg" },
        { "svg",  "image/svg+xml" },
        { "txt",  "text/plain; charset=utf-8" },
        { "ico",  "image/x-icon" },
    };
    const char *dot = strrchr(path, '.');
    const char *slash = strrchr(path, '/');
    if (dot == NULL || (slash != NULL && dot < slash)) /* "/dir.d/archivo" */
        return "application/octet-stream";
    for (size_t i = 0; i < sizeof types / sizeof types[0]; i++)
        if (strcasecmp(dot + 1, types[i].ext) == 0)
            return types[i].type;
    return "application/octet-stream";
}

/* ¿'real' (ya canónica) está dentro del docroot? Comparar solo el prefijo no
 * basta: con docroot "/srv/www", la ruta "/srv/www-secreto/x" empieza igual.
 * Por eso exigimos que después del prefijo venga '/' o el final. */
static bool inside_root(const server_t *srv, const char *real)
{
    size_t n = srv->docroot_len;
    if (n == 1) /* docroot = "/" : todo está dentro */
        return true;
    return strncmp(real, srv->docroot, n) == 0 &&
           (real[n] == '/' || real[n] == '\0');
}

/* Canonicaliza 'path', comprueba que sigue dentro del docroot y lo abre.
 * Devuelve 0 (y rellena *fd_out y *sb) o el status HTTP de error.
 *
 * realpath() resuelve "..", "." y TODOS los enlaces simbólicos, y devuelve la
 * ruta absoluta real. Es la segunda línea de defensa: aunque alguien cuele
 * algo raro, o haya un symlink dentro de www que apunte a /etc, la ruta
 * final no empezará por el docroot y daremos 403.
 * (Queda una pequeña ventana TOCTOU entre realpath() y open(): si un atacante
 * puede crear symlinks dentro del docroot podría cambiar uno justo entre
 * medias. En Linux, openat2() con RESOLVE_BENEATH lo cierra del todo.) */
static int open_in_root(const server_t *srv, const char *path, int *fd_out,
                        struct stat *sb)
{
    char real[PATH_MAX];
    if (realpath(path, real) == NULL)
        return (errno == EACCES) ? 403 : 404;
    if (!inside_root(srv, real))
        return 403;

    /* O_NONBLOCK por si 'real' es una FIFO (tubería con nombre): abrir una
     * FIFO para leer BLOQUEA hasta que aparezca alguien que escriba, y el
     * worker se quedaría colgado para siempre. Mirar antes con stat() no
     * basta: entre stat() y open() alguien podría cambiar el archivo por una
     * FIFO. Así que abrimos sin bloquear y comprobamos el tipo con fstat()
     * sobre el fd YA abierto: eso es exactamente lo que vamos a leer. */
    int fd = open(real, O_RDONLY | O_NONBLOCK);
    if (fd < 0)
        return (errno == EACCES) ? 403 : 404;
    if (fstat(fd, sb) < 0) {
        close(fd);
        return 500;
    }
    if (!S_ISREG(sb->st_mode) && !S_ISDIR(sb->st_mode)) {
        close(fd); /* FIFOs, sockets, dispositivos... no se sirven */
        return 403;
    }
    if (S_ISREG(sb->st_mode)) {
        /* Para archivos normales O_NONBLOCK no cambia nada en la práctica,
         * pero lo quitamos para que el fd se comporte como uno normal. */
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0) {
            close(fd);
            return 500;
        }
    }
    *fd_out = fd;
    return 0;
}

/* Envía el archivo por trozos con un buffer fijo: la memoria usada es la
 * misma para un archivo de 1 KB que de 1 GB. (sendfile() haría la copia
 * dentro del kernel, sin pasar por este buffer; ver README.) */
static void send_file(http_response_t *res, int filefd, size_t size,
                      const char *ctype)
{
    if (http_send_headers(res, 200, ctype, size, NULL) < 0 || res->head_only)
        return;

    char chunk[16384];
    size_t left = size;
    while (left > 0) {
        size_t want = left < sizeof chunk ? left : sizeof chunk;
        ssize_t n = read_some(filefd, chunk, want);
        if (n <= 0) {
            /* El archivo encogió mientras lo enviábamos: ya prometimos
             * Content-Length bytes y no podemos cumplirlo. La única salida
             * honesta es cerrar la conexión. */
            res->failed = true;
            return;
        }
        if (http_send_body(res, chunk, (size_t)n) < 0)
            return;
        left -= (size_t)n;
    }
}

static void handle_static(const ctx_t *c)
{
    const server_t *srv = c->srv;

    /* Primera defensa: rechazar cualquier segmento ".." (también los que
     * llegaron codificados como %2e%2e, porque 'path' ya está decodificada). */
    if (!http_path_is_safe(c->path)) {
        http_send_error(c->res, 403, NULL);
        return;
    }

    char full[PATH_MAX];
    int n = snprintf(full, sizeof full, "%s%s", srv->docroot, c->path);
    if (n < 0 || (size_t)n >= sizeof full) {
        http_send_error(c->res, 414, NULL);
        return;
    }

    int fd = -1;
    struct stat sb;
    int status = open_in_root(srv, full, &fd, &sb);
    if (status != 0) {
        http_send_error(c->res, status, NULL);
        return;
    }

    if (S_ISDIR(sb.st_mode)) {
        close(fd);
        /* "/docs" -> redirigimos a "/docs/" (conservando la query): si no,
         * los enlaces relativos del index.html ("style.css") se resolverían
         * mal. Usamos la ruta original (codificada); el parser ya rechazó
         * CR/LF en ella, así que no se pueden inyectar cabeceras. Ver
         * http_dir_redirect() para el peligro de "//evil.com". */
        if (c->path[strlen(c->path) - 1] != '/') {
            char loc[HTTP_PATH_MAX + HTTP_QUERY_MAX + 16];
            char hdr[sizeof loc + 16];
            if (http_dir_redirect(c->req->path, c->req->query, loc, sizeof loc) < 0) {
                http_send_error(c->res, 414, NULL);
                return;
            }
            snprintf(hdr, sizeof hdr, "Location: %s\r\n", loc);
            http_send_error(c->res, 301, hdr);
            return;
        }
        n = snprintf(full, sizeof full, "%s%sindex.html", srv->docroot, c->path);
        if (n < 0 || (size_t)n >= sizeof full) {
            http_send_error(c->res, 414, NULL);
            return;
        }
        status = open_in_root(srv, full, &fd, &sb);
        if (status != 0) {
            http_send_error(c->res, status, NULL);
            return;
        }
    }

    if (S_ISREG(sb.st_mode))
        send_file(c->res, fd, (size_t)sb.st_size, mime_type(full));
    else
        http_send_error(c->res, 403, NULL); /* p. ej. un directorio "index.html" */
    close(fd);
}


/* ======================================================================== */
/* 2. Enrutado                                                              */
/* ======================================================================== */

typedef struct {
    const char *path;
    const char *method; /* "GET" implica también HEAD */
    handler_fn  fn;
} route_t;

static const route_t ROUTES[] = {
    { "/hello",  "GET",  handle_hello  },
    { "/health", "GET",  handle_health },
    { "/stats",  "GET",  handle_stats  },
    { "/sleep",  "GET",  handle_sleep  },
    { "/cpu",    "GET",  handle_cpu    },
    { "/echo",   "POST", handle_echo   },
};

/* Métodos estándar. Si llega uno de estos a una ruta que no lo admite ->
 * 405 Method Not Allowed. Si llega uno desconocido ("BREW") -> 501. */
static bool is_known_method(const char *m)
{
    static const char *const known[] = {
        "GET", "HEAD", "POST", "PUT", "DELETE", "PATCH", "OPTIONS", "CONNECT", "TRACE",
    };
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++)
        if (strcmp(m, known[i]) == 0)
            return true;
    return false;
}

/* Resultado del enrutado: o un handler, o un error (405/501) a responder. */
typedef struct {
    handler_fn  fn;     /* NULL si la petición se rechaza */
    int         status; /* si fn == NULL: 405 o 501 */
    const char *allow;  /* cabecera "Allow" que DEBE llevar un 405 (RFC 7231) */
} dispatch_t;

/* Decide quién atiende la petición SIN ejecutar nada. Separarlo de la
 * ejecución permite decidir antes de leer el cuerpo (ver read_body). */
static dispatch_t resolve_route(const char *method, const char *path)
{
    if (!is_known_method(method))
        return (dispatch_t){ NULL, 501, NULL };
    bool get_or_head = strcmp(method, "GET") == 0 || strcmp(method, "HEAD") == 0;

    for (size_t i = 0; i < sizeof ROUTES / sizeof ROUTES[0]; i++) {
        const route_t *r = &ROUTES[i];
        if (strcmp(path, r->path) != 0)
            continue;
        if (strcmp(r->method, "GET") == 0)
            return get_or_head ? (dispatch_t){ r->fn, 0, NULL }
                               : (dispatch_t){ NULL, 405, "Allow: GET, HEAD\r\n" };
        return strcmp(method, r->method) == 0
                   ? (dispatch_t){ r->fn, 0, NULL }
                   : (dispatch_t){ NULL, 405, "Allow: POST\r\n" };
    }
    /* Ninguna ruta dinámica: archivo estático. */
    if (!get_or_head)
        return (dispatch_t){ NULL, 405, "Allow: GET, HEAD\r\n" };
    return (dispatch_t){ handle_static, 0, NULL };
}

/* ======================================================================== */
/* 3. Una conexión                                                          */
/* ======================================================================== */

/* SO_RCVTIMEO: cada read() bloqueante vuelve como mucho tras este tiempo
 * aunque no llegue nada. No es el timeout de keep-alive (ese lo lleva
 * conn_read() con un plazo propio), sino un "despertador" para revisar si el
 * servidor se está apagando. */
#define READ_SLICE_MS 200

/* Cierre con espera: como mucho este tiempo y estos bytes (ver drain_before_close). */
#define LINGER_MS        500
#define LINGER_MAX_BYTES (64 * 1024)

/* Estado de una conexión. 'buf' contiene 'used' bytes recibidos y aún no
 * procesados: puede ser media petición (lectura parcial) o más de una
 * (pipelining). */
typedef struct {
    server_t *srv;
    int       fd;
    char      peer[INET_ADDRSTRLEN];
    char      buf[HTTP_MAX_HEADER_SIZE];
    size_t    used;
} conn_t;

/* Qué hacer con la conexión tras una petición. */
typedef enum {
    CONN_KEEP,   /* keep-alive: a por la siguiente petición */
    CONN_CLOSE,  /* cerrar ya */
    CONN_LINGER, /* cerrar tras un "cierre con espera" (hubo un error) */
} conn_action_t;

/* El cuerpo de la petición: o dentro de conn->buf, o en el heap si no cabía. */
typedef struct {
    const char *data;
    char       *heap;     /* != NULL si hay que liberarlo */
    size_t      consumed; /* bytes de conn->buf que pertenecían a esta petición */
} body_t;

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

/* Opciones por socket. Devuelve -1 si alguna falla. */
static int configure_client_socket(int fd, int timeout_s)
{
    struct timeval slice = { .tv_sec = 0, .tv_usec = READ_SLICE_MS * 1000 };
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &slice, sizeof slice) < 0)
        return -1;
    /* SO_SNDTIMEO: un write() que lleve 'timeout_s' sin poder enviar nada
     * (cliente que no lee) devuelve error en vez de bloquear para siempre. */
    struct timeval tv = { .tv_sec = timeout_s, .tv_usec = 0 };
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) < 0)
        return -1;
    /* TCP_NODELAY desactiva el algoritmo de Nagle (que retiene paquetes
     * pequeños esperando a juntar más). En un servidor de petición/respuesta
     * queremos que cada respuesta salga ya. */
    int one = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) < 0)
        return -1;
    return 0;
}

/* Resultados especiales de conn_read (los positivos son bytes leídos). */
enum { READ_CLOSED = 0, READ_ERROR = -1, READ_TIMEOUT = -2 };

/*
 * read() con plazo de inactividad ("keep-alive timeout"): si en
 * keepalive_s segundos no llega NADA, READ_TIMEOUT. El plazo se reinicia en
 * cada llamada, así que un cliente que manda 1 byte cada pocos segundos
 * ("slowloris") sí puede retener al worker. Ver README.
 *
 * 'idle' = no hay ninguna petición a medias (entre peticiones keep-alive o
 * recién sacada de la cola). Si el servidor se está apagando y la conexión
 * está ociosa, no tiene sentido esperar: miramos sin bloquear
 * (MSG_DONTWAIT) por si el cliente YA envió una petición, y si no hay nada,
 * cerramos. Gracias a READ_SLICE_MS, un worker dormido aquí se entera del
 * apagado en como mucho 200 ms, en vez de esperar todo el keep-alive.
 */
static ssize_t conn_read(conn_t *c, void *dst, size_t len, bool idle)
{
    double deadline = now_ms() + c->srv->keepalive_s * 1000.0;
    for (;;) {
        bool stop = idle && atomic_load(&c->srv->stopping);
        ssize_t n = stop ? recv(c->fd, dst, len, MSG_DONTWAIT)
                         : read(c->fd, dst, len);
        if (n >= 0)
            return n; /* datos, o 0 = el cliente cerró */
        if (errno == EINTR)
            continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            return READ_ERROR;
        if (stop)
            return READ_CLOSED;
        if (now_ms() >= deadline)
            return READ_TIMEOUT;
        /* Pasó una "rodaja" de READ_SLICE_MS sin datos: volver a mirar. */
    }
}

/*
 * Lee hasta tener un bloque de cabeceras completo y lo parsea.
 * Devuelve: > 0 bytes de cabeceras; 0 = cerrar sin responder (el cliente se
 * fue, timeout o apagado estando ociosa); < 0 = -status de error.
 *
 * Ojo al orden: PRIMERO miramos lo que ya hay en el buffer. Con pipelining el
 * cliente puede habernos mandado varias peticiones seguidas sin esperar
 * respuesta; la segunda ya está en 'buf' y no hay que leer nada del socket.
 */
static int read_request_head(conn_t *c, http_request_t *req)
{
    memset(req, 0, sizeof *req); /* el log lo usa aunque no se llegue a parsear */
    size_t scan = 0;             /* hasta dónde ya buscamos "\r\n\r\n" */
    for (;;) {
        if (http_headers_complete(c->buf, c->used, &scan)) {
            int rc = http_parse_request(c->buf, c->used, req);
            if (rc != HTTP_PARSE_INCOMPLETE)
                return rc;
        }
        if (c->used == sizeof c->buf)
            return -431; /* cabeceras más grandes que el buffer */

        ssize_t n = conn_read(c, c->buf + c->used, sizeof c->buf - c->used,
                              c->used == 0);
        if (n > 0) {
            c->used += (size_t)n;
            continue;
        }
        /* Timeout con media petición recibida: se merece un 408. Si no había
         * nada (conexión ociosa) o el cliente cerró, no hay a quién responder. */
        if (n == READ_TIMEOUT && c->used > 0)
            return -408;
        return 0;
    }
}

/*
 * Consigue el cuerpo (Content-Length bytes tras las cabeceras).
 * Devuelve 0 si todo bien, o el status con el que contabilizar el fallo.
 */
static int read_body(conn_t *c, const http_request_t *req, size_t hdr_len,
                     body_t *body)
{
    size_t clen = req->content_length;
    size_t have = c->used - hdr_len;
    body->heap = NULL;

    if (have >= clen) { /* el cuerpo entero ya está en buf */
        body->data = c->buf + hdr_len;
        body->consumed = hdr_len + clen;
        return 0;
    }

    /* Falta cuerpo por llegar. Si el cliente pidió "Expect: 100-continue"
     * está esperando permiso antes de enviarlo (curl lo hace con cuerpos
     * grandes). Llegamos aquí solo si YA decidimos aceptar la petición
     * (ruta y método válidos, tamaño permitido): no tiene sentido pedirle
     * que envíe un cuerpo que vamos a rechazar. */
    if (req->expect_continue && req->version_minor == 1) {
        static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
        if (write_all(c->fd, cont, sizeof cont - 1) < 0)
            return 400; /* el cliente se fue */
    }

    char *p = malloc(clen);
    if (p == NULL)
        return 500;
    memcpy(p, c->buf + hdr_len, have);
    while (have < clen) {
        ssize_t n = conn_read(c, p + have, clen - have, false);
        if (n <= 0) {
            free(p);
            return n == READ_TIMEOUT ? 408 : 400;
        }
        have += (size_t)n;
    }
    body->data = body->heap = p;
    body->consumed = c->used; /* todo lo que había en buf era de este cuerpo */
    return 0;
}

static void access_log(const char *peer, const http_request_t *req,
                       const http_response_t *res, double ms)
{
    /* stdio bloquea internamente el FILE en cada fprintf, así que las líneas
     * de distintos hilos no se mezclan. Pero ese lock es compartido por
     * TODOS los workers y stderr no tiene buffer (cada línea = un write()):
     * con -v el throughput cae notablemente. Por eso es opcional. */
    fprintf(stderr, "%s \"%s %s%s%s HTTP/1.%d\" %d %zu %.3fms\n", peer,
            req->method[0] ? req->method : "-", req->path,
            req->query[0] ? "?" : "", req->query, req->version_minor,
            res->status, res->bytes_sent, ms);
}

/* Toda petición termina aquí: estadísticas y, con -v, línea de log. */
static void finish_request(const conn_t *c, const http_request_t *req,
                           const http_response_t *res, double t0)
{
    stats_request_done(res->status, res->bytes_sent);
    if (c->srv->verbose)
        access_log(c->peer, req, res, now_ms() - t0);
}

/*
 * Responde un error y marca la conexión para cerrarse: tras un error ya no
 * sabemos dónde empezaría la siguiente petición (o hay un cuerpo sin leer).
 * Si el cliente ya se fue, la escritura falla sin más (SIGPIPE ignorada),
 * pero la petición se contabiliza igualmente con el status que le habríamos
 * respondido (408 timeout, 400 cliente desaparecido a mitad...).
 */
static conn_action_t reject(conn_t *c, const http_request_t *req, int status,
                            const char *extra_headers, double t0)
{
    http_response_t res = {
        .fd = c->fd,
        .keep_alive = false,
        /* Si el método llegó a parsearse como HEAD, tampoco hay cuerpo. */
        .head_only = strcmp(req->method, "HEAD") == 0,
    };
    http_send_error(&res, status, extra_headers);
    finish_request(c, req, &res, t0);
    return CONN_LINGER;
}

/* Atiende UNA petición completa: cabeceras, cuerpo, handler, respuesta. */
static conn_action_t serve_request(conn_t *c, int served)
{
    http_request_t req;
    int rc = read_request_head(c, &req);
    if (rc == 0)
        return CONN_CLOSE;
    double t0 = c->srv->verbose ? now_ms() : 0.0;
    if (rc < 0)
        return reject(c, &req, -rc, NULL, t0);
    size_t hdr_len = (size_t)rc;

    char path[HTTP_PATH_MAX];
    if (http_url_decode(req.path, path, sizeof path) < 0)
        return reject(c, &req, 400, NULL, t0);

    /* Decidir ANTES de leer el cuerpo: si vamos a rechazar la petición,
     * respondemos ya y cerramos sin leerlo (ni pedirlo con 100 Continue). */
    dispatch_t d = resolve_route(req.method, path);
    if (d.fn == NULL && req.content_length > 0)
        return reject(c, &req, d.status, d.allow, t0);
    if (req.content_length > HTTP_MAX_BODY_SIZE)
        return reject(c, &req, 413, NULL, t0);

    body_t body;
    int st = read_body(c, &req, hdr_len, &body);
    if (st != 0)
        return reject(c, &req, st, NULL, t0);

    http_response_t res = {
        .fd = c->fd,
        .head_only = strcmp(req.method, "HEAD") == 0,
        /* Tras MAX_REQUESTS_PER_CONN, o si nos estamos apagando, avisamos
         * con "Connection: close" de que esta es la última respuesta. */
        .keep_alive = req.keep_alive && served < MAX_REQUESTS_PER_CONN &&
                      !atomic_load(&c->srv->stopping),
    };
    if (d.fn != NULL) {
        ctx_t ctx = { c->srv, &req, path,
                      req.content_length ? body.data : NULL, req.content_length, &res };
        d.fn(&ctx);
    } else {
        http_send_error(&res, d.status, d.allow); /* 405/501 sin cuerpo */
    }
    if (res.status == 0 && !res.failed) /* un handler que no respondió */
        http_send_error(&res, 500, NULL);
    free(body.heap);
    finish_request(c, &req, &res, t0);

    if (res.failed || !res.keep_alive)
        return CONN_CLOSE;

    /* Pipelining: los bytes tras esta petición (si los hay) son el principio
     * de la siguiente. Los movemos al inicio del buffer. memmove, no memcpy:
     * origen y destino pueden solaparse. */
    memmove(c->buf, c->buf + body.consumed, c->used - body.consumed);
    c->used -= body.consumed;
    return CONN_KEEP;
}

/*
 * "Cierre con espera" (lingering close). Si hacemos close() con datos del
 * cliente aún sin leer en el buffer de recepción, el kernel envía un RST en
 * vez de un FIN, y el RST puede hacer que el cliente descarte nuestra
 * respuesta de error (413, 431...) antes de leerla. Solución: cerrar solo
 * nuestra mitad de escritura (el cliente recibe la respuesta y un FIN) y
 * tirar lo que siga llegando.
 *
 * Compromiso: cuanto más esperemos, más probable es que un cliente legítimo
 * reciba bien el error; pero mientras tanto el worker no atiende a nadie, y
 * un cliente malicioso podría provocar errores a propósito para retenerlo.
 * Por eso lo acotamos a LINGER_MS y LINGER_MAX_BYTES.
 */
static void drain_before_close(int fd)
{
    if (shutdown(fd, SHUT_WR) < 0)
        return;
    char junk[4096];
    size_t total = 0;
    double deadline = now_ms() + LINGER_MS;
    while (total < LINGER_MAX_BYTES && now_ms() < deadline) {
        ssize_t n = read_some(fd, junk, sizeof junk);
        if (n > 0)
            total += (size_t)n;
        else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            break; /* el cliente cerró (lo normal) o error */
    }
}

/* Lo que ejecuta un worker por cada conexión que saca de la cola. */
void handle_connection(int fd, void *arg)
{
    conn_t c = { .srv = arg, .fd = fd, .peer = "-" };
    stats_connection_started();

    if (c.srv->verbose) {
        struct sockaddr_in addr;
        socklen_t alen = sizeof addr;
        if (getpeername(fd, (struct sockaddr *)&addr, &alen) == 0)
            inet_ntop(AF_INET, &addr.sin_addr, c.peer, sizeof c.peer);
    }

    conn_action_t act = CONN_CLOSE;
    if (configure_client_socket(fd, c.srv->keepalive_s) == 0) {
        int served = 1;
        while ((act = serve_request(&c, served)) == CONN_KEEP)
            served++;
    }

    if (act == CONN_LINGER)
        drain_before_close(fd);
    close(fd); /* el único close() de este fd: lo abrió accept() en main */
    stats_connection_finished();
}
