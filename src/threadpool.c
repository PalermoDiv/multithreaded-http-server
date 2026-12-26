/*
 * threadpool.c — pool fijo de hilos con una cola circular acotada.
 *
 * Sincronización: UN mutex protege TODO el estado compartido (la cola,
 * 'count', 'shutdown'), y dos variables de condición sirven para dormir
 * esperando a que ese estado cambie:
 *
 *   not_empty: "ya hay algo en la cola"  -> la esperan los workers.
 *   not_full:  "ya hay hueco en la cola" -> la espera el productor (submit).
 *
 * Una variable de condición NO guarda estado: es solo un punto de encuentro
 * para dormir/despertar. El estado real es 'count'. Por eso siempre se usa
 * así:
 *
 *     pthread_mutex_lock(&m);
 *     while (!condicion)                  // ¡while, no if!
 *         pthread_cond_wait(&cv, &m);     // suelta m, duerme, recupera m
 *     ... usar el estado ...
 *     pthread_mutex_unlock(&m);
 *
 * ¿Por qué while y no if?
 *   1. Despertares espurios: POSIX permite que pthread_cond_wait vuelva sin
 *      que nadie haya señalizado.
 *   2. Carreras entre despertados: con broadcast (o con un signal que despierta
 *      a uno mientras otro hilo que no dormía se adelanta a coger el mutex),
 *      cuando por fin recuperas el mutex la condición puede volver a ser falsa.
 *   Con while, simplemente se vuelve a comprobar y, si hace falta, a dormir.
 */
#include "threadpool.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>

struct threadpool {
    pthread_mutex_t lock;
    pthread_cond_t  not_empty;
    pthread_cond_t  not_full;

    /* Cola circular (ring buffer): 'head' es el índice del elemento más
     * antiguo y 'count' cuántos hay. El siguiente hueco libre es
     * (head + count) % cap. No hace falta mover elementos nunca. */
    int    *queue;
    size_t  cap;
    size_t  head;
    size_t  count;

    bool shutdown; /* protegido por 'lock' */

    pthread_t    *threads;
    size_t        nthreads; /* hilos creados con éxito */
    threadpool_fn fn;
    void         *arg;
};

/* Bucle de cada worker: sacar un fd, procesarlo, repetir. */
static void *worker_main(void *p)
{
    threadpool_t *pool = p;

    for (;;) {
        pthread_mutex_lock(&pool->lock);

        while (pool->count == 0 && !pool->shutdown)
            pthread_cond_wait(&pool->not_empty, &pool->lock);

        /* Solo salimos cuando nos piden apagar Y no queda trabajo: así las
         * conexiones ya aceptadas se atienden igualmente (apagado ordenado). */
        if (pool->count == 0 && pool->shutdown) {
            pthread_mutex_unlock(&pool->lock);
            break;
        }

        int fd = pool->queue[pool->head];
        pool->head = (pool->head + 1) % pool->cap;
        pool->count--;

        /* Hay un hueco nuevo: si el productor dormía en submit(), que siga. */
        pthread_cond_signal(&pool->not_full);
        pthread_mutex_unlock(&pool->lock);

        /* El trabajo de verdad se hace FUERA del mutex. Si lo hiciéramos
         * dentro, solo un worker podría trabajar a la vez y el pool no
         * serviría para nada. */
        pool->fn(fd, pool->arg);
    }
    return NULL;
}

threadpool_t *threadpool_create(size_t nthreads, size_t qcap,
                                threadpool_fn fn, void *arg)
{
    if (nthreads == 0 || qcap == 0 || fn == NULL)
        return NULL;

    threadpool_t *pool = calloc(1, sizeof *pool);
    if (pool == NULL)
        return NULL;

    pool->queue   = calloc(qcap, sizeof *pool->queue);
    pool->threads = calloc(nthreads, sizeof *pool->threads);
    if (pool->queue == NULL || pool->threads == NULL)
        goto fail_mem;
    pool->cap = qcap;
    pool->fn  = fn;
    pool->arg = arg;

    /* Con los atributos por defecto estas llamadas no fallan en la práctica,
     * pero comprobarlo cuesta poco. El "goto de limpieza" es el modismo
     * clásico de C para deshacer, en orden inverso, lo que ya se hizo. */
    if (pthread_mutex_init(&pool->lock, NULL) != 0)
        goto fail_mem;
    if (pthread_cond_init(&pool->not_empty, NULL) != 0)
        goto fail_mutex;
    if (pthread_cond_init(&pool->not_full, NULL) != 0)
        goto fail_cond;

    for (size_t i = 0; i < nthreads; i++) {
        /* pthread_create NO usa errno: devuelve el código de error. */
        if (pthread_create(&pool->threads[i], NULL, worker_main, pool) != 0) {
            /* Si falla a medias, apagamos los que sí arrancaron. destroy()
             * solo hace join de los 'nthreads' ya contabilizados. */
            threadpool_destroy(pool);
            return NULL;
        }
        pool->nthreads++;
    }
    return pool;

fail_cond:
    pthread_cond_destroy(&pool->not_empty);
fail_mutex:
    pthread_mutex_destroy(&pool->lock);
fail_mem:
    free(pool->queue);
    free(pool->threads);
    free(pool);
    return NULL;
}

/*
 * Decisión de diseño: submit() BLOQUEA cuando la cola está llena.
 *
 *   Mientras el hilo principal duerme aquí, no llama a accept(). Las
 *   conexiones nuevas se acumulan en la cola del kernel (el "backlog" de
 *   listen()) y, cuando esa también se llena, el kernel deja de completar
 *   handshakes y los clientes esperan o reintentan. Es decir, la presión se
 *   propaga hacia atrás hasta el cliente: eso es BACKPRESSURE. El servidor
 *   nunca acepta más trabajo del que puede guardar y la memoria está acotada.
 *
 *   Alternativa: si la cola está llena, responder inmediatamente
 *   "503 Service Unavailable" (con 'Retry-After') y cerrar. El cliente se
 *   entera rápido de que hay sobrecarga en vez de esperar, a cambio de
 *   trabajo extra en el hilo de accept y de errores visibles. Los
 *   balanceadores de carga suelen preferir esto ("fail fast").
 *
 *   Efecto secundario a conocer: si llega SIGTERM mientras estamos dormidos
 *   aquí, el apagado no empieza hasta que un worker libere un hueco.
 */
int threadpool_submit(threadpool_t *pool, int fd)
{
    pthread_mutex_lock(&pool->lock);

    while (pool->count == pool->cap && !pool->shutdown)
        pthread_cond_wait(&pool->not_full, &pool->lock);

    if (pool->shutdown) {
        pthread_mutex_unlock(&pool->lock);
        return -1;
    }

    size_t tail = (pool->head + pool->count) % pool->cap;
    pool->queue[tail] = fd;
    pool->count++;

    /* signal (no broadcast): basta con despertar a UN worker por cada fd. */
    pthread_cond_signal(&pool->not_empty);
    pthread_mutex_unlock(&pool->lock);
    return 0;
}

void threadpool_destroy(threadpool_t *pool)
{
    if (pool == NULL)
        return;

    pthread_mutex_lock(&pool->lock);
    pool->shutdown = true;
    /* broadcast: hay que despertar a TODOS los que duermen, no a uno. */
    pthread_cond_broadcast(&pool->not_empty);
    pthread_cond_broadcast(&pool->not_full);
    pthread_mutex_unlock(&pool->lock);

    /* join espera a que cada worker termine su conexión actual y vacíe la
     * cola. Después de esto ningún hilo toca 'pool' y podemos liberarlo. */
    for (size_t i = 0; i < pool->nthreads; i++)
        pthread_join(pool->threads[i], NULL);

    pthread_cond_destroy(&pool->not_full);
    pthread_cond_destroy(&pool->not_empty);
    pthread_mutex_destroy(&pool->lock);
    free(pool->threads);
    free(pool->queue);
    free(pool);
}

size_t threadpool_queue_len(threadpool_t *pool)
{
    /* Aunque solo sea leer, 'count' lo modifican otros hilos: sin el mutex
     * sería una carrera de datos (y ThreadSanitizer lo marcaría). */
    pthread_mutex_lock(&pool->lock);
    size_t n = pool->count;
    pthread_mutex_unlock(&pool->lock);
    return n;
}
