/*
 * handlers.h — atención de una conexión: bucle keep-alive, enrutado y
 * endpoints (/hello, /stats, archivos estáticos...).
 */
#ifndef HANDLERS_H
#define HANDLERS_H

#include <limits.h> /* PATH_MAX */
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>

#include "threadpool.h"

/* Configuración y estado global del servidor. main() lo rellena antes de
 * aceptar conexiones y lo pasa como 'arg' al pool, que lo entrega a
 * handle_connection(). Los workers solo lo LEEN, salvo 'stopping', que es
 * atómico porque lo escribe el hilo principal mientras los workers lo leen. */
typedef struct {
    char          docroot[PATH_MAX]; /* ruta absoluta y canónica (realpath) */
    size_t        docroot_len;
    int           keepalive_s;       /* timeout de inactividad por conexión */
    bool          verbose;           /* log de acceso por petición */
    size_t        nthreads;
    threadpool_t *pool;              /* para /stats (longitud de la cola) */
    atomic_bool   stopping;          /* apagado en curso: no más keep-alive */
} server_t;

/* Función que ejecuta un worker por cada conexión aceptada. Cierra 'fd'. */
void handle_connection(int fd, void *arg /* server_t* */);

#endif /* HANDLERS_H */
