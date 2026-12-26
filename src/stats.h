/*
 * stats.h — contadores globales del servidor.
 *
 * Todos los hilos (el que acepta conexiones y los workers) actualizan estos
 * contadores a la vez. Ver stats.c para la explicación de por qué usamos
 * operaciones atómicas en lugar de un mutex.
 */
#ifndef STATS_H
#define STATS_H

#include <stddef.h>

/* Copia "congelada" de los contadores, para leerla sin prisas (p. ej. /stats). */
typedef struct {
    double             uptime_s;
    unsigned long long requests_total;
    unsigned long long connections_total;
    unsigned long long active_connections;
    unsigned long long bytes_sent;
    unsigned long long status_2xx;
    unsigned long long status_3xx;
    unsigned long long status_4xx;
    unsigned long long status_5xx;
} stats_snapshot_t;

/* Guarda el instante de arranque. Llamar una vez al principio de main(). */
void stats_init(void);

/* El hilo principal aceptó una conexión nueva. */
void stats_connection_accepted(void);

/* Un worker empieza / termina de atender una conexión. */
void stats_connection_started(void);
void stats_connection_finished(void);

/* Se respondió una petición con 'status' y se escribieron 'bytes' al socket. */
void stats_request_done(int status, size_t bytes);

/* Lee todos los contadores. Cada lectura individual es atómica, pero el
 * conjunto no es una "foto" perfectamente consistente: entre dos lecturas
 * otro hilo puede incrementar algo. Para estadísticas es suficiente. */
void stats_snapshot(stats_snapshot_t *out);

#endif /* STATS_H */
