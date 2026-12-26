/*
 * main.c — punto de entrada: argumentos, señales, socket de escucha, bucle
 * de accept y apagado ordenado.
 *
 * Arquitectura:
 *
 *    hilo principal                cola acotada               workers (N)
 *   ┌──────────────┐  submit(fd)  ┌─────────────┐  fd   ┌─────────────────────┐
 *   │ poll+accept  │ ───────────► │ fd fd fd .. │ ────► │ handle_connection() │
 *   └──────────────┘ (bloquea si  └─────────────┘       └─────────────────────┘
 *                     está llena)
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "handlers.h"
#include "stats.h"
#include "threadpool.h"

/* ======================================================================== */
/* Señales                                                                  */
/* ======================================================================== */

/*
 * Un manejador de señales puede ejecutarse en CUALQUIER punto del programa
 * (en mitad de un malloc, de un printf...). Por eso dentro solo se puede
 * hacer muy poco: lo seguro es escribir en una variable
 * 'volatile sig_atomic_t' y volver. 'volatile' impide que el compilador
 * guarde el valor en un registro y no vea el cambio; 'sig_atomic_t'
 * garantiza que la escritura no se queda "a medias".
 * El trabajo de verdad (cerrar, liberar...) lo hace el bucle principal
 * cuando ve la bandera.
 */
static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static int install_signal_handlers(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);

    /* SIGPIPE: escribir en un socket que el cliente ya cerró envía SIGPIPE,
     * cuya acción por defecto es MATAR el proceso. Un cliente que cierra
     * pronto tumbaría el servidor entero. Ignorándola, write() devuelve -1
     * con errno = EPIPE y lo tratamos como un error más. (En Linux existe
     * send(..., MSG_NOSIGNAL) para esto mismo, pero no existe en macOS.) */
    sa.sa_handler = SIG_IGN;
    if (sigaction(SIGPIPE, &sa, NULL) < 0)
        return -1;

    /* Sin SA_RESTART a propósito: queremos que poll() se interrumpa con
     * EINTR al llegar la señal y así reaccionar al instante. */
    sa.sa_handler = on_signal;
    sa.sa_flags = 0;
    if (sigaction(SIGINT, &sa, NULL) < 0 || sigaction(SIGTERM, &sa, NULL) < 0)
        return -1;
    return 0;
}

/* ======================================================================== */
/* Socket de escucha                                                        */
/* ======================================================================== */

/*
 * El ciclo de vida de un servidor TCP:
 *   socket()  crea el "enchufe" (un fd, como un archivo).
 *   bind()    le asigna una dirección IP:puerto.
 *   listen()  lo convierte en socket pasivo: el kernel completa handshakes
 *             TCP por su cuenta y deja las conexiones listas en una cola
 *             (el "backlog").
 *   accept()  saca una conexión de esa cola y devuelve un fd NUEVO solo para
 *             ese cliente. El socket de escucha sigue escuchando.
 */
static int create_listen_socket(int port, int *bound_port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }

    /* SO_REUSEADDR: al reiniciar el servidor, el puerto puede seguir
     * "ocupado" unos segundos por conexiones viejas en TIME_WAIT y bind()
     * fallaría con EADDRINUSE. Esta opción permite reutilizarlo. */
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0) {
        perror("setsockopt(SO_REUSEADDR)");
        close(fd);
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY); /* todas las interfaces */
    addr.sin_port = htons((unsigned short)port); /* htons: orden de bytes de red */

    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        perror("bind");
        close(fd);
        return -1;
    }
    /* SOMAXCONN: el máximo que permite el sistema (128 en macOS, 4096 en
     * Linux moderno). El kernel puede recortarlo. */
    if (listen(fd, SOMAXCONN) < 0) {
        perror("listen");
        close(fd);
        return -1;
    }

    /* No bloqueante: poll() nos dice "hay conexiones", pero entre poll() y
     * accept() el cliente puede abortar y la conexión desaparecer. Con un
     * socket bloqueante, accept() se quedaría colgado esperando la
     * siguiente y no veríamos la señal de apagado. Así devuelve EAGAIN. */
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        perror("fcntl(O_NONBLOCK)");
        close(fd);
        return -1;
    }

    /* Con -p 0 el kernel elige un puerto libre; preguntamos cuál. */
    socklen_t alen = sizeof addr;
    if (getsockname(fd, (struct sockaddr *)&addr, &alen) < 0) {
        perror("getsockname");
        close(fd);
        return -1;
    }
    *bound_port = ntohs(addr.sin_port);
    return fd;
}

/* En macOS/BSD el fd que devuelve accept() HEREDA O_NONBLOCK del socket de
 * escucha (en Linux no). Los workers usan E/S bloqueante con timeouts
 * (SO_RCVTIMEO), que no funcionan sobre un socket no bloqueante: read()
 * devolvería EAGAIN al instante. Lo dejamos explícitamente en bloqueante. */
static int set_blocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return -1;
    return fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
}

/* ======================================================================== */
/* Argumentos                                                               */
/* ======================================================================== */

static void usage(const char *prog)
{
    fprintf(stderr,
            "uso: %s [-p puerto=8080] [-t hilos=8] [-q cola=1024] [-r docroot=./www]\n"
            "          [-k keepalive_s=5] [-v]\n"
            "  -p 0 elige un puerto libre (se imprime al arrancar)\n"
            "  -v   log de acceso por petición en stderr (reduce el rendimiento)\n",
            prog);
}

/* strtol con validación completa: todo el texto debe ser un número y estar
 * en [min, max]. atoi() no sirve: "abc" -> 0 sin avisar. */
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

/* ======================================================================== */
/* main                                                                     */
/* ======================================================================== */

/* Estático (no en la pila de main) porque es grande (PATH_MAX) y porque los
 * workers lo usan durante toda la vida del programa. */
static server_t g_srv;

int main(int argc, char **argv)
{
    long port = 8080, threads = 8, qcap = 1024, keepalive = 5;
    const char *docroot = "./www";
    bool verbose = false;

    int opt;
    while ((opt = getopt(argc, argv, "p:t:q:r:k:vh")) != -1) {
        switch (opt) {
        case 'p':
            if (parse_long(optarg, 0, 65535, &port) < 0) {
                fprintf(stderr, "puerto inválido: %s\n", optarg);
                return 2;
            }
            break;
        case 't':
            if (parse_long(optarg, 1, 1024, &threads) < 0) {
                fprintf(stderr, "número de hilos inválido (1..1024): %s\n", optarg);
                return 2;
            }
            break;
        case 'q':
            if (parse_long(optarg, 1, 1000000, &qcap) < 0) {
                fprintf(stderr, "tamaño de cola inválido: %s\n", optarg);
                return 2;
            }
            break;
        case 'k':
            /* 0 no se admite: SO_RCVTIMEO = 0 significa "sin timeout". */
            if (parse_long(optarg, 1, 3600, &keepalive) < 0) {
                fprintf(stderr, "keepalive inválido (1..3600 s): %s\n", optarg);
                return 2;
            }
            break;
        case 'r':
            docroot = optarg;
            break;
        case 'v':
            verbose = true;
            break;
        default:
            usage(argv[0]);
            return opt == 'h' ? 0 : 2;
        }
    }
    if (optind != argc) {
        usage(argv[0]);
        return 2;
    }

    stats_init();

    /* Canonicalizar el docroot una vez: los handlers comparan contra esta
     * ruta absoluta para saber si un archivo está dentro. */
    if (realpath(docroot, g_srv.docroot) == NULL) {
        perror(docroot);
        return 1;
    }
    struct stat sb;
    if (stat(g_srv.docroot, &sb) < 0 || !S_ISDIR(sb.st_mode)) {
        fprintf(stderr, "%s no es un directorio\n", g_srv.docroot);
        return 1;
    }
    g_srv.docroot_len = strlen(g_srv.docroot);
    g_srv.keepalive_s = (int)keepalive;
    g_srv.verbose = verbose;
    g_srv.nthreads = (size_t)threads;
    atomic_init(&g_srv.stopping, false);

    if (install_signal_handlers() < 0) {
        perror("sigaction");
        return 1;
    }

    int bound_port;
    int lfd = create_listen_socket((int)port, &bound_port);
    if (lfd < 0)
        return 1;

    /*
     * ¿Qué hilo recibe SIGINT/SIGTERM? En un proceso multihilo el kernel la
     * entrega a CUALQUIER hilo que no la tenga bloqueada. Si cae en un worker
     * que está en read(), ese read() devuelve EINTR y el hilo principal ni se
     * entera hasta su próximo timeout de poll.
     *
     * Truco: bloquear las señales ANTES de crear los hilos (los hilos heredan
     * la máscara de quien los crea) y desbloquearlas luego solo en el hilo
     * principal. Resultado: las señales siempre llegan al hilo principal.
     */
    sigset_t mask, oldmask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    /* pthread_sigmask devuelve el código de error (no usa errno). */
    int err = pthread_sigmask(SIG_BLOCK, &mask, &oldmask);
    if (err != 0) {
        fprintf(stderr, "pthread_sigmask: %s\n", strerror(err));
        close(lfd);
        return 1;
    }

    threadpool_t *pool = threadpool_create((size_t)threads, (size_t)qcap,
                                           handle_connection, &g_srv);
    if (pool == NULL) {
        fprintf(stderr, "no se pudo crear el thread pool\n");
        close(lfd);
        return 1;
    }
    /* Ningún worker lee g_srv.pool hasta recibir su primera conexión, y eso
     * pasa por el mutex de la cola: esta escritura es visible para ellos. */
    g_srv.pool = pool;

    err = pthread_sigmask(SIG_SETMASK, &oldmask, NULL);
    if (err != 0) {
        fprintf(stderr, "pthread_sigmask: %s\n", strerror(err));
        threadpool_destroy(pool);
        close(lfd);
        return 1;
    }

    fprintf(stderr,
            "httpd: escuchando en puerto=%d hilos=%ld cola=%ld keepalive=%lds docroot=%s%s\n",
            bound_port, threads, qcap, keepalive, g_srv.docroot,
            verbose ? " (log activado)" : "");

    /*
     * Bucle de accept. Esperamos con poll() y un timeout de 500 ms en lugar
     * de bloquearnos en accept() para siempre. Aunque la señal interrumpe
     * poll() (EINTR), hay una carrera inevitable: si la señal llega justo
     * entre comprobar g_stop y entrar en poll(), nadie nos despertaría. Con
     * el timeout, en el peor caso reaccionamos medio segundo tarde.
     * (Soluciones sin esa ventana: ppoll()/pselect() con máscara de señales,
     * o el "self-pipe trick": el manejador escribe un byte en un pipe que
     * también vigila poll().)
     */
    int exit_code = 0;
    while (!g_stop) {
        struct pollfd pfd = { .fd = lfd, .events = POLLIN, .revents = 0 };
        int r = poll(&pfd, 1, 500);
        if (r < 0) {
            if (errno == EINTR)
                continue; /* probablemente nuestra señal: el while lo mira */
            /* Error inesperado y permanente: salimos con código de error,
             * pero haciendo igualmente el apagado ordenado. */
            perror("poll");
            exit_code = 1;
            break;
        }
        if (r == 0)
            continue; /* timeout: volver a mirar g_stop */

        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ||
                errno == ECONNABORTED)
                continue;
            /* Cualquier otro error (EMFILE/ENFILE = sin descriptores libres,
             * ENOBUFS/ENOMEM...) suele persistir: poll() volvería a avisar al
             * instante y el bucle quemaría CPU llenando el log. Esperamos un
             * poco (p. ej. a que los workers cierren conexiones). */
            perror("accept");
            struct timespec ts = { 0, 50 * 1000000L };
            nanosleep(&ts, NULL);
            continue;
        }
        stats_connection_accepted();

        if (set_blocking(cfd) < 0) {
            close(cfd);
            continue;
        }
        /* A partir de aquí el fd es responsabilidad del worker que lo saque
         * de la cola (él hará el close). Si submit falla, sigue siendo nuestro. */
        if (threadpool_submit(pool, cfd) < 0)
            close(cfd);
    }

    /* --- Apagado ordenado --------------------------------------------------
     * 1. Dejar de aceptar: cerrar el socket de escucha. Las conexiones que
     *    estaban en el backlog del kernel sin aceptar se rechazan.
     * 2. Avisar a los workers de que no ofrezcan más keep-alive: la próxima
     *    respuesta de cada conexión llevará "Connection: close".
     * 3. threadpool_destroy(): los workers terminan su conexión actual,
     *    vacían la cola y salen; esperamos (join) a todos.
     * Las conexiones keep-alive OCIOSAS (atendidas o aún en la cola) se
     * cierran al momento: el worker se despierta de read() cada 200 ms,
     * ve 'stopping' y cierra (ver conn_read en handlers.c). Solo esperamos
     * a las peticiones que estén a medias. */
    fprintf(stderr, "\nhttpd: apagando (esperando a los workers)...\n");
    close(lfd);
    atomic_store(&g_srv.stopping, true);
    threadpool_destroy(pool);

    stats_snapshot_t s;
    stats_snapshot(&s);
    fprintf(stderr,
            "httpd: fin. uptime=%.1fs conexiones=%llu peticiones=%llu bytes=%llu "
            "2xx=%llu 3xx=%llu 4xx=%llu 5xx=%llu\n",
            s.uptime_s, s.connections_total, s.requests_total, s.bytes_sent,
            s.status_2xx, s.status_3xx, s.status_4xx, s.status_5xx);
    return exit_code;
}
