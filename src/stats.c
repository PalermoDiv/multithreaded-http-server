/*
 * stats.c — contadores globales con <stdatomic.h>.
 *
 * ¿Por qué atómicos y no un mutex?
 *
 *   Cada petición incrementa varios contadores. Con un mutex, todos los
 *   workers tendrían que hacer cola para sumar 1 a un número: la sección
 *   crítica es minúscula, pero el coste de bloquear/desbloquear (y de dormir
 *   si el mutex está ocupado) no lo es cuando hay decenas de miles de
 *   peticiones por segundo.
 *
 *   Un atomic_fetch_add se traduce en una única instrucción atómica de la CPU
 *   (en ARM64: LDADD; en x86: LOCK XADD). Nunca duerme, nunca hay "dueño" y
 *   no hay riesgo de deadlock. La CPU garantiza que dos incrementos
 *   simultáneos no se pisan (con un "x++" normal sí podrían: leer-sumar-
 *   escribir son tres pasos y otro hilo puede colarse entre ellos).
 *
 *   Usamos memory_order_relaxed: solo necesitamos que cada suma sea
 *   indivisible, no que ordene otros accesos a memoria. Los contadores no se
 *   usan para sincronizar nada, solo para informar.
 *
 *   Cuándo SÍ haría falta un mutex: si hubiera que actualizar varias
 *   variables de forma conjunta y consistente (p. ej. "mover un elemento de
 *   una lista a otra"). Eso es justo lo que hace la cola del thread pool.
 */
#include "stats.h"

#include <stdatomic.h>
#include <time.h>

static atomic_ullong g_requests_total;
static atomic_ullong g_connections_total;
static atomic_ullong g_active_connections;
static atomic_ullong g_bytes_sent;
static atomic_ullong g_status[6]; /* índice = status / 100 (1xx..5xx) */

/* Solo se escribe en stats_init(), antes de crear hilos: no necesita ser atómico. */
static struct timespec g_start;

/* CLOCK_MONOTONIC no salta si alguien cambia la hora del sistema (NTP,
 * cambio manual...). Es el reloj correcto para medir intervalos. */
static double elapsed_since(const struct timespec *t0)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)(now.tv_sec - t0->tv_sec) +
           (double)(now.tv_nsec - t0->tv_nsec) / 1e9;
}

void stats_init(void)
{
    clock_gettime(CLOCK_MONOTONIC, &g_start);
}

void stats_connection_accepted(void)
{
    atomic_fetch_add_explicit(&g_connections_total, 1, memory_order_relaxed);
}

void stats_connection_started(void)
{
    atomic_fetch_add_explicit(&g_active_connections, 1, memory_order_relaxed);
}

void stats_connection_finished(void)
{
    atomic_fetch_sub_explicit(&g_active_connections, 1, memory_order_relaxed);
}

void stats_request_done(int status, size_t bytes)
{
    atomic_fetch_add_explicit(&g_requests_total, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_bytes_sent, bytes, memory_order_relaxed);
    int cls = status / 100;
    if (cls >= 1 && cls <= 5)
        atomic_fetch_add_explicit(&g_status[cls], 1, memory_order_relaxed);
}

void stats_snapshot(stats_snapshot_t *out)
{
    out->uptime_s           = elapsed_since(&g_start);
    out->requests_total     = atomic_load_explicit(&g_requests_total, memory_order_relaxed);
    out->connections_total  = atomic_load_explicit(&g_connections_total, memory_order_relaxed);
    out->active_connections = atomic_load_explicit(&g_active_connections, memory_order_relaxed);
    out->bytes_sent         = atomic_load_explicit(&g_bytes_sent, memory_order_relaxed);
    out->status_2xx         = atomic_load_explicit(&g_status[2], memory_order_relaxed);
    out->status_3xx         = atomic_load_explicit(&g_status[3], memory_order_relaxed);
    out->status_4xx         = atomic_load_explicit(&g_status[4], memory_order_relaxed);
    out->status_5xx         = atomic_load_explicit(&g_status[5], memory_order_relaxed);
}
