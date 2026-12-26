/*
 * bench.c — generador de carga HTTP minimalista (un "wrk" de juguete).
 *
 *   ./bin/bench [-H host=127.0.0.1] [-p puerto=8080] [-c conexiones=50]
 *               [-d segundos=10] [-P ruta=/hello] [-k 1|0 keepalive=1]
 *
 * Modelo: UN hilo por conexión, en "bucle cerrado": cada hilo envía una
 * petición, espera la respuesta completa, la mide y envía la siguiente. Así
 * hay como mucho 'c' peticiones en vuelo a la vez.
 *
 * (Aviso: el bucle cerrado sufre "coordinated omission": si el servidor se
 *  atasca, el cliente deja de enviar y no mide las peticiones que "habría"
 *  enviado. wrk2 corrige esto con una tasa fija. Para aprender, basta.)
 *
 * Cada hilo guarda SUS resultados (contadores e histograma) en su propia
 * estructura: en el camino caliente no hay locks ni atómicos. main() lo
 * suma todo al final, después de pthread_join (que garantiza que vemos
 * todas las escrituras de cada hilo).
 */
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* ======================================================================== */
/* Histograma log-lineal de latencias (en microsegundos)                    */
/* ======================================================================== */
/*
 * Guardar cada latencia para ordenarlas al final costaría memoria
 * proporcional al número de peticiones (millones). Un histograma usa memoria
 * fija y permite calcular percentiles aproximados.
 *
 * Buckets lineales de 1 µs hasta 1 s serían 1 millón de buckets. En su lugar,
 * "log-lineal" (la idea de HdrHistogram):
 *   - de 0 a 127 µs: un bucket por µs (exacto).
 *   - por encima, cada potencia de 2 [2^e, 2^(e+1)) se parte en 64 buckets
 *     iguales. El error relativo es como mucho 1/64 ≈ 1.6% a cualquier escala.
 * 128 + 64 * 33 buckets cubren hasta 2^40 µs (~12 días) en ~18 KB por hilo.
 */
#define HIST_SUB_BITS 6
#define HIST_SUB      (1u << HIST_SUB_BITS)  /* 64 */
#define HIST_LINEAR   (2u * HIST_SUB)        /* 128 */
#define HIST_MAX_EXP  40
#define HIST_BUCKETS  (HIST_LINEAR + HIST_SUB * (HIST_MAX_EXP - 7))

static unsigned hist_index(uint64_t v)
{
    if (v < HIST_LINEAR)
        return (unsigned)v;
    if (v >= (1ULL << HIST_MAX_EXP))
        v = (1ULL << HIST_MAX_EXP) - 1;
    unsigned e = 7; /* posición del bit más alto (v >= 128 -> e >= 7) */
    while ((v >> (e + 1)) != 0)
        e++;
    unsigned shift = e - HIST_SUB_BITS;
    unsigned sub = (unsigned)(v >> shift) - HIST_SUB; /* 0..63 */
    return HIST_LINEAR + (e - 7) * HIST_SUB + sub;
}

/* Valor representativo (punto medio) de un bucket. */
static uint64_t hist_value(unsigned idx)
{
    if (idx < HIST_LINEAR)
        return idx;
    unsigned k = idx - HIST_LINEAR;
    unsigned e = 7 + k / HIST_SUB;
    unsigned shift = e - HIST_SUB_BITS;
    uint64_t lower = (uint64_t)(HIST_SUB + k % HIST_SUB) << shift;
    return lower + ((1ULL << shift) >> 1);
}

/* ======================================================================== */
/* Configuración y resultados                                               */
/* ======================================================================== */

typedef struct {
    struct sockaddr_storage addr;
    socklen_t addrlen;
    char      request[1024];
    size_t    request_len;
    bool      keepalive;
    double    deadline; /* segundos, reloj monotónico */
} config_t;

typedef struct {
    pthread_t      tid;
    const config_t *cfg;
    uint64_t       requests, bytes;
    uint64_t       err_connect, err_write, err_read, err_status;
    uint64_t       lat_sum_us, lat_max_us;
    uint64_t       hist[HIST_BUCKETS];
} worker_t;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ======================================================================== */
/* E/S                                                                      */
/* ======================================================================== */

/*
 * connect() con plazo. Un connect() bloqueante puede tardar mucho (el kernel
 * reintenta el SYN durante decenas de segundos si nadie contesta), y
 * pasaríamos de largo el deadline. Truco clásico:
 *   1. poner el socket en no bloqueante: connect() vuelve al momento con
 *      EINPROGRESS mientras el handshake sigue en segundo plano;
 *   2. poll() esperando POLLOUT ("se puede escribir" = handshake terminado,
 *      bien o mal) con el tiempo que quede;
 *   3. leer el resultado real con getsockopt(SO_ERROR);
 *   4. volver a modo bloqueante.
 */
static int connect_with_deadline(int fd, const struct sockaddr *addr,
                                 socklen_t len, double deadline)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        return -1;

    if (connect(fd, addr, len) < 0) {
        if (errno != EINPROGRESS)
            return -1;
        for (;;) {
            double left = deadline - now_s();
            if (left <= 0) {
                errno = ETIMEDOUT;
                return -1;
            }
            /* +1: redondear hacia arriba. Truncar 0.4 ms a 0 haría que poll()
             * volviera al instante y daríamos por fallido un connect al que
             * aún le quedaba tiempo. */
            int ms = (int)(left * 1000.0) + 1;
            struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
            int r = poll(&pfd, 1, ms);
            if (r > 0)
                break;
            if (r < 0 && errno != EINTR)
                return -1;
        }
        int err = 0;
        socklen_t elen = sizeof err;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) < 0)
            return -1;
        if (err != 0) {
            errno = err;
            return -1;
        }
    }
    return fcntl(fd, F_SETFL, flags); /* de vuelta a bloqueante */
}

static int connect_to_server(const config_t *cfg)
{
    int fd = socket(cfg->addr.ss_family, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    if (connect_with_deadline(fd, (const struct sockaddr *)&cfg->addr, cfg->addrlen,
                              cfg->deadline) < 0) {
        close(fd);
        return -1;
    }
    int one = 1;
    /* TCP_NODELAY: enviar la petición ya, sin esperar a juntar más datos. */
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    /* Timeout de 1 s en lecturas/escrituras: no es un límite para la
     * respuesta, sino una forma de despertar periódicamente para mirar si
     * ya pasó el deadline (si el servidor tiene esta conexión en su cola, la
     * respuesta puede tardar mucho). */
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    return fd;
}

static int write_all(int fd, const char *p, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

enum { READ_OK = 0, READ_ERR = -1, READ_DEADLINE = 1, READ_EOF = 2 };

/* read() que distingue: datos, EOF, error, o "pasó el deadline". */
static int read_chunk(int fd, char *buf, size_t cap, size_t *got, double deadline)
{
    for (;;) {
        ssize_t n = read(fd, buf, cap);
        if (n > 0) {
            *got = (size_t)n;
            return READ_OK;
        }
        if (n == 0)
            return READ_EOF;
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            /* Timeout de 1 s: si queda tiempo, seguimos esperando. */
            if (now_s() >= deadline)
                return READ_DEADLINE;
            continue;
        }
        return READ_ERR;
    }
}

typedef struct {
    int    status;
    bool   close;     /* el servidor dijo "Connection: close" */
    size_t bytes;     /* cabeceras + cuerpo */
} response_t;

/* Busca la cabecera 'name' (sin mayúsculas) en el bloque [hdr, end). */
static const char *find_header(const char *hdr, const char *end, const char *name,
                               size_t *vlen)
{
    size_t nlen = strlen(name);
    const char *p = hdr;
    while (p < end) {
        const char *eol = p;
        while (eol + 1 < end && !(eol[0] == '\r' && eol[1] == '\n'))
            eol++;
        if ((size_t)(eol - p) > nlen && strncasecmp(p, name, nlen) == 0 &&
            p[nlen] == ':') {
            const char *v = p + nlen + 1;
            while (v < eol && (*v == ' ' || *v == '\t'))
                v++;
            *vlen = (size_t)(eol - v);
            return v;
        }
        p = eol + 2;
    }
    return NULL;
}

/*
 * Lee una respuesta completa: cabeceras (pueden llegar en varios trozos) y
 * exactamente Content-Length bytes de cuerpo. El cuerpo se lee y se tira.
 */
static int read_response(int fd, char *buf, size_t cap, double deadline,
                         response_t *out)
{
    size_t used = 0;
    const char *hdr_end = NULL;

    while (hdr_end == NULL) {
        if (used == cap)
            return READ_ERR; /* cabeceras absurdamente grandes */
        size_t got;
        int rc = read_chunk(fd, buf + used, cap - used, &got, deadline);
        if (rc != READ_OK)
            return rc == READ_EOF ? READ_ERR : rc;
        used += got;
        for (size_t i = 0; i + 3 < used; i++)
            if (memcmp(buf + i, "\r\n\r\n", 4) == 0) {
                hdr_end = buf + i;
                break;
            }
    }
    size_t hlen = (size_t)(hdr_end - buf) + 4;

    /* "HTTP/1.1 200 OK": versión, espacio, exactamente 3 dígitos y luego
     * espacio o fin de línea. Cualquier otra cosa es una respuesta rota. */
    if (hlen < 13 || memcmp(buf, "HTTP/1.", 7) != 0 || buf[8] != ' ')
        return READ_ERR;
    for (int i = 9; i < 12; i++)
        if (buf[i] < '0' || buf[i] > '9')
            return READ_ERR;
    if (buf[12] != ' ' && buf[12] != '\r')
        return READ_ERR;
    out->status = (buf[9] - '0') * 100 + (buf[10] - '0') * 10 + (buf[11] - '0');

    size_t vlen;
    const char *v = find_header(buf, hdr_end + 2, "connection", &vlen);
    out->close = v != NULL && vlen >= 5 && strncasecmp(v, "close", 5) == 0;

    v = find_header(buf, hdr_end + 2, "content-length", &vlen);
    size_t have = used - hlen;
    if (v != NULL) {
        /* Solo dígitos y sin desbordar (strtoull aceptaría "-1" o " 12"). */
        size_t clen = 0;
        if (vlen == 0)
            return READ_ERR;
        for (size_t i = 0; i < vlen; i++) {
            if (v[i] < '0' || v[i] > '9')
                return READ_ERR;
            size_t d = (size_t)(v[i] - '0');
            if (clen > (SIZE_MAX - d) / 10)
                return READ_ERR;
            clen = clen * 10 + d;
        }
        if (have > clen)
            return READ_ERR; /* bytes de más: no hacemos pipelining */
        size_t left = clen - have;
        while (left > 0) {
            size_t got;
            int rc = read_chunk(fd, buf, left < cap ? left : cap, &got, deadline);
            if (rc != READ_OK)
                return rc == READ_EOF ? READ_ERR : rc;
            left -= got;
        }
        out->bytes = hlen + clen;
    } else {
        /* Sin Content-Length: el cuerpo acaba cuando el servidor cierra. */
        size_t total = have;
        for (;;) {
            size_t got;
            int rc = read_chunk(fd, buf, cap, &got, deadline);
            if (rc == READ_EOF)
                break;
            if (rc != READ_OK)
                return rc;
            total += got;
        }
        out->close = true;
        out->bytes = hlen + total;
    }
    return READ_OK;
}

/* ======================================================================== */
/* Hilo de carga                                                            */
/* ======================================================================== */

static void *worker_main(void *p)
{
    worker_t *w = p;
    const config_t *cfg = w->cfg;
    char buf[65536];
    int fd = -1;

    while (now_s() < cfg->deadline) {
        if (fd < 0) {
            fd = connect_to_server(cfg);
            if (fd < 0) {
                if (now_s() >= cfg->deadline)
                    break; /* el plazo acabó durante el connect: no es un error */
                w->err_connect++;
                /* Pausa breve: si el servidor rechaza, no queremos un bucle
                 * que consuma CPU y llene el contador de errores. */
                struct timespec ts = { 0, 10 * 1000000L };
                nanosleep(&ts, NULL);
                continue;
            }
        }

        double t0 = now_s();
        if (write_all(fd, cfg->request, cfg->request_len) < 0) {
            w->err_write++;
            close(fd);
            fd = -1;
            continue;
        }

        response_t resp = { 0 };
        int rc = read_response(fd, buf, sizeof buf, cfg->deadline, &resp);
        double t1 = now_s();
        if (rc == READ_DEADLINE || t1 > cfg->deadline)
            break; /* acabó el tiempo con la petición en vuelo: no cuenta */
        if (rc != READ_OK) {
            w->err_read++;
            close(fd);
            fd = -1;
            continue;
        }

        uint64_t us = (uint64_t)((t1 - t0) * 1e6);
        w->requests++;
        w->bytes += resp.bytes;
        w->lat_sum_us += us;
        if (us > w->lat_max_us)
            w->lat_max_us = us;
        w->hist[hist_index(us)]++;
        if (resp.status < 200 || resp.status > 299)
            w->err_status++;

        if (!cfg->keepalive || resp.close) {
            close(fd);
            fd = -1;
        }
    }
    if (fd >= 0)
        close(fd);
    return NULL;
}

/* ======================================================================== */
/* main                                                                     */
/* ======================================================================== */

static void usage(const char *prog)
{
    fprintf(stderr,
            "uso: %s [-H host=127.0.0.1] [-p puerto=8080] [-c conexiones=50]\n"
            "          [-d segundos=10] [-P ruta=/hello] [-k 1|0]\n",
            prog);
}

static int parse_long(const char *s, long min, long max, long *out)
{
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < min || v > max)
        return -1;
    *out = v;
    return 0;
}

static uint64_t percentile(const uint64_t *hist, uint64_t total, double pct)
{
    if (total == 0)
        return 0;
    uint64_t target = (uint64_t)((double)total * pct / 100.0);
    if (target == 0)
        target = 1;
    uint64_t acc = 0;
    for (unsigned i = 0; i < HIST_BUCKETS; i++) {
        acc += hist[i];
        if (acc >= target)
            return hist_value(i);
    }
    return hist_value(HIST_BUCKETS - 1);
}

int main(int argc, char **argv)
{
    const char *host = "127.0.0.1", *path = "/hello";
    long port = 8080, conns = 50, duration = 10, keepalive = 1;

    int opt;
    while ((opt = getopt(argc, argv, "H:p:c:d:P:k:h")) != -1) {
        switch (opt) {
        case 'H': host = optarg; break;
        case 'P': path = optarg; break;
        case 'p':
            if (parse_long(optarg, 1, 65535, &port) < 0) { usage(argv[0]); return 2; }
            break;
        case 'c':
            if (parse_long(optarg, 1, 10000, &conns) < 0) { usage(argv[0]); return 2; }
            break;
        case 'd':
            if (parse_long(optarg, 1, 3600, &duration) < 0) { usage(argv[0]); return 2; }
            break;
        case 'k':
            if (parse_long(optarg, 0, 1, &keepalive) < 0) { usage(argv[0]); return 2; }
            break;
        default:
            usage(argv[0]);
            return opt == 'h' ? 0 : 2;
        }
    }
    if (path[0] != '/') {
        fprintf(stderr, "la ruta debe empezar por '/'\n");
        return 2;
    }

    /* Si el servidor cierra mientras escribimos, que write() devuelva EPIPE
     * en vez de matar el proceso. */
    signal(SIGPIPE, SIG_IGN);

    static config_t cfg; /* estático: lo leen todos los hilos */

    /*
     * getaddrinfo resuelve "localhost", "127.0.0.1", "::1"... y puede
     * devolver VARIAS direcciones. "localhost" suele dar primero ::1 (IPv6),
     * y si el servidor solo escucha en IPv4 todas las conexiones fallarían.
     * Así que probamos cada dirección con un connect() de prueba y nos
     * quedamos con la primera que funcione (es lo que hacen curl o los
     * navegadores).
     */
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char portstr[16];
    snprintf(portstr, sizeof portstr, "%ld", port);
    int gai = getaddrinfo(host, portstr, &hints, &res);
    if (gai != 0) {
        fprintf(stderr, "getaddrinfo(%s): %s\n", host, gai_strerror(gai));
        return 1;
    }
    bool found = false;
    for (struct addrinfo *ai = res; ai != NULL && !found; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;
        if (connect_with_deadline(fd, ai->ai_addr, ai->ai_addrlen, now_s() + 2.0) == 0) {
            memcpy(&cfg.addr, ai->ai_addr, ai->ai_addrlen);
            cfg.addrlen = ai->ai_addrlen;
            found = true;
        }
        close(fd);
    }
    freeaddrinfo(res);
    if (!found) {
        fprintf(stderr, "no se pudo conectar a %s:%ld (¿está el servidor arrancado?)\n",
                host, port);
        return 1;
    }

    /* En la cabecera Host, una IPv6 literal va entre corchetes: "[::1]:8080"
     * (si no, los ':' de la dirección se confundirían con el del puerto). */
    bool ipv6_literal = strchr(host, ':') != NULL;

    int n = snprintf(cfg.request, sizeof cfg.request,
                     "GET %s HTTP/1.1\r\n"
                     "Host: %s%s%s:%ld\r\n"
                     "User-Agent: bench/1.0\r\n"
                     "Connection: %s\r\n"
                     "\r\n",
                     path, ipv6_literal ? "[" : "", host, ipv6_literal ? "]" : "",
                     port, keepalive ? "keep-alive" : "close");
    if (n < 0 || (size_t)n >= sizeof cfg.request) {
        fprintf(stderr, "ruta demasiado larga\n");
        return 2;
    }
    cfg.request_len = (size_t)n;
    cfg.keepalive = keepalive != 0;

    worker_t *workers = calloc((size_t)conns, sizeof *workers);
    if (workers == NULL) {
        perror("calloc");
        return 1;
    }

    printf("Ejecutando %lds contra http://%s%s%s:%ld%s\n", duration,
           ipv6_literal ? "[" : "", host, ipv6_literal ? "]" : "", port, path);
    printf("  %ld conexiones, keep-alive=%ld\n", conns, keepalive);

    double start = now_s();
    cfg.deadline = start + (double)duration;

    long started = 0;
    for (long i = 0; i < conns; i++) {
        workers[i].cfg = &cfg;
        int err = pthread_create(&workers[i].tid, NULL, worker_main, &workers[i]);
        if (err != 0) {
            fprintf(stderr, "pthread_create: %s (seguimos con %ld hilos)\n",
                    strerror(err), started);
            break;
        }
        started++;
    }

    /* Sumar resultados de todos los hilos. */
    uint64_t requests = 0, bytes = 0;
    uint64_t e_conn = 0, e_write = 0, e_read = 0, e_status = 0;
    uint64_t lat_sum = 0, lat_max = 0;
    long starved = 0; /* conexiones que no completaron NI UNA petición */
    static uint64_t hist[HIST_BUCKETS];
    for (long i = 0; i < started; i++) {
        worker_t *w = &workers[i];
        pthread_join(w->tid, NULL);
        requests += w->requests;
        bytes += w->bytes;
        e_conn += w->err_connect;
        e_write += w->err_write;
        e_read += w->err_read;
        e_status += w->err_status;
        lat_sum += w->lat_sum_us;
        if (w->lat_max_us > lat_max)
            lat_max = w->lat_max_us;
        if (w->requests == 0)
            starved++;
        for (unsigned b = 0; b < HIST_BUCKETS; b++)
            hist[b] += w->hist[b];
    }
    free(workers);

    /* Solo contamos respuestas completadas antes del deadline, así que la
     * duración es exactamente la configurada. */
    double secs = (double)duration;
    double rps = (double)requests / secs;
    double avg = requests ? (double)lat_sum / (double)requests : 0.0;
    uint64_t p50 = percentile(hist, requests, 50);
    uint64_t p90 = percentile(hist, requests, 90);
    uint64_t p99 = percentile(hist, requests, 99);
    uint64_t errors = e_conn + e_write + e_read + e_status;

    printf("Peticiones:      %llu\n", (unsigned long long)requests);
    printf("Errores:         connect=%llu write=%llu read=%llu status=%llu\n",
           (unsigned long long)e_conn, (unsigned long long)e_write,
           (unsigned long long)e_read, (unsigned long long)e_status);
    printf("Duración:        %.2f s\n", secs);
    printf("Peticiones/s:    %.1f\n", rps);
    printf("Transferencia/s: %.1f KB\n", (double)bytes / 1024.0 / secs);
    printf("Latencia (µs):   avg=%.0f p50=%llu p90=%llu p99=%llu max=%llu\n", avg,
           (unsigned long long)p50, (unsigned long long)p90,
           (unsigned long long)p99, (unsigned long long)lat_max);
    if (starved > 0)
        printf("AVISO: %ld conexiones no recibieron ninguna respuesta (¿pool "
               "ocupado por conexiones keep-alive?)\n", starved);
    printf("RESULT rps=%.1f avg_us=%.0f p50_us=%llu p90_us=%llu p99_us=%llu "
           "max_us=%llu requests=%llu errors=%llu starved=%ld write_errors=%llu\n",
           rps, avg, (unsigned long long)p50, (unsigned long long)p90,
           (unsigned long long)p99, (unsigned long long)lat_max,
           (unsigned long long)requests, (unsigned long long)errors, starved,
           (unsigned long long)e_write);
    return 0;
}
