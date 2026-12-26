/*
 * threadpool.h — pool fijo de hilos + cola acotada de descriptores (fds).
 *
 * Es el patrón productor/consumidor:
 *   - productor:   el hilo principal, que hace accept() y mete el fd en la cola.
 *   - consumidores: N workers que sacan fds de la cola y llaman a 'fn(fd, arg)'.
 *
 * El pool no sabe nada de HTTP: solo reparte enteros. Por eso es reutilizable
 * para cualquier servidor (o cualquier trabajo identificable con un int).
 */
#ifndef THREADPOOL_H
#define THREADPOOL_H

#include <stddef.h>

/* Tipo opaco: los campos solo se conocen dentro de threadpool.c. Así nadie de
 * fuera puede tocar la cola sin pasar por el mutex. */
typedef struct threadpool threadpool_t;

/* Función que ejecuta cada worker por cada fd. Es responsable de cerrar el fd. */
typedef void (*threadpool_fn)(int fd, void *arg);

/* Crea 'nthreads' workers y una cola de capacidad 'qcap'.
 * Devuelve NULL si algo falla (memoria, pthread_create...). */
threadpool_t *threadpool_create(size_t nthreads, size_t qcap,
                                threadpool_fn fn, void *arg);

/* Encola un fd. BLOQUEA si la cola está llena (backpressure, ver .c).
 * Devuelve 0 si se encoló, -1 si el pool se está apagando (el fd NO se
 * encola y sigue siendo responsabilidad de quien llama). */
int threadpool_submit(threadpool_t *pool, int fd);

/* Apagado ordenado: no admite más trabajo, deja que los workers vacíen la
 * cola, espera (join) a todos y libera la memoria. No usar 'pool' después. */
void threadpool_destroy(threadpool_t *pool);

/* Número de fds esperando en la cola ahora mismo (para /stats). */
size_t threadpool_queue_len(threadpool_t *pool);

#endif /* THREADPOOL_H */
