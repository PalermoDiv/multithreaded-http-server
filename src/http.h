/*
 * http.h — todo lo que es "HTTP/1.1" pero no es lógica de la aplicación:
 *
 *   1. Parser de peticiones: función PURA (sin E/S) sobre un buffer. Se puede
 *      probar con tests unitarios sin abrir ningún socket.
 *   2. Utilidades puras: decodificar %XX, leer la query, comprobar rutas,
 *      construir redirecciones, formatear la fecha.
 *   3. Ayudas de red: write_all/writev_all/read_some (escrituras parciales, EINTR).
 *   4. Ayudas para enviar respuestas (línea de estado + cabeceras + cuerpo).
 */
#ifndef HTTP_H
#define HTTP_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h> /* ssize_t */
#include <sys/uio.h>   /* struct iovec */
#include <time.h>

/* Límites. Ponerlos explícitos es parte de la seguridad: un cliente nunca
 * debería poder hacer que reservemos memoria sin límite. */
#define HTTP_MAX_HEADER_SIZE  8192          /* línea de petición + cabeceras */
#define HTTP_MAX_BODY_SIZE    (1024 * 1024) /* 1 MiB, si no -> 413 */
#define HTTP_METHOD_MAX       16
#define HTTP_PATH_MAX         2048          /* si no -> 414 */
#define HTTP_QUERY_MAX        2048
#define HTTP_CTYPE_MAX        128

/*
 * Valores de retorno de http_parse_request():
 *   > 0  : petición completa; es el número de bytes que ocupan la línea de
 *          petición + cabeceras + la línea vacía final (el cuerpo, si lo hay,
 *          empieza justo ahí).
 *   == 0 : incompleta, hay que leer más bytes del socket.
 *   < 0  : error. Truco: el valor es MENOS el código de estado que hay que
 *          responder (-400 -> "400 Bad Request"). Así quien llama solo hace
 *          status = -ret.
 */
enum {
    HTTP_PARSE_INCOMPLETE    = 0,
    HTTP_ERR_BAD_REQUEST     = -400,
    HTTP_ERR_URI_TOO_LONG    = -414,
    HTTP_ERR_EXPECTATION     = -417, /* "Expect:" distinto de 100-continue */
    HTTP_ERR_NOT_IMPLEMENTED = -501, /* método demasiado largo, Transfer-Encoding */
    HTTP_ERR_BAD_VERSION     = -505, /* HTTP/2.0, HTTP/0.9... */
};

/*
 * Petición ya analizada. Guardamos COPIAS en arrays de tamaño fijo en vez de
 * punteros al buffer de lectura: el buffer se reutiliza (memmove al hacer
 * pipelining) y unos punteros a él quedarían colgando. Las copias siempre
 * terminan en '\0' y nunca se desbordan (se comprueba la longitud antes).
 */
typedef struct {
    char   method[HTTP_METHOD_MAX];   /* "GET", "POST"... (sensible a mayúsculas) */
    char   path[HTTP_PATH_MAX];       /* "/a/b%20c" SIN la query, aún codificado */
    char   query[HTTP_QUERY_MAX];     /* "x=1&y=2" (sin el '?'), "" si no hay */
    int    version_minor;             /* 0 -> HTTP/1.0, 1 -> HTTP/1.1 */
    bool   keep_alive;                /* ¿se puede reutilizar la conexión? */
    bool   has_content_length;
    size_t content_length;            /* 0 si no hay cuerpo */
    char   content_type[HTTP_CTYPE_MAX]; /* "" si no vino */
    bool   expect_continue;           /* "Expect: 100-continue" */
} http_request_t;

/* --- Funciones puras (testeables sin red) -------------------------------- */

/* Analiza 'len' bytes de 'buf' (NO hace falta que termine en '\0'). */
int http_parse_request(const char *buf, size_t len, http_request_t *req);

/*
 * ¿Hay ya un "\r\n\r\n" (fin de cabeceras) en los 'len' bytes de 'buf'?
 * '*scan_from' es una pista que se conserva entre llamadas: hasta dónde ya
 * miramos sin encontrarlo. Así, si las cabeceras llegan en muchos trozos,
 * cada byte se examina una vez y no en cada lectura (O(n) en vez de O(n²)).
 * Empieza con *scan_from = 0 para cada petición nueva.
 */
bool http_headers_complete(const char *buf, size_t len, size_t *scan_from);

/* Decodifica "%2Fa%20b" -> "/a b" en 'dst' (tamaño 'dstsize', incluye '\0').
 * Devuelve la longitud, o -1 si hay un %XX inválido, si aparece %00 (un NUL
 * en medio de una ruta permite trucos al pasarla a funciones de C) o si no
 * cabe. '+' NO se convierte en espacio: eso solo aplica a formularios. */
int http_url_decode(const char *src, char *dst, size_t dstsize);

/* Busca "clave=valor" en la query ("a=1&ms=50"), decodifica el valor (%XX) y
 * lo convierte a long. 1 = encontrado y válido, 0 = no está, -1 = inválido. */
int http_query_get_long(const char *query, const char *key, long *out);

/* true si la ruta (ya decodificada) empieza por '/' y no tiene ningún
 * segmento "..". Primera línea de defensa contra "path traversal". */
bool http_path_is_safe(const char *path);

/* Valor de "Location" para redirigir un directorio sin '/' final:
 * ("/docs", "x=1") -> "/docs/?x=1". Siempre empieza por UNA sola '/'.
 * Devuelve 0, o -1 si no cabe en 'size'. */
int http_dir_redirect(const char *raw_path, const char *query, char *dst, size_t size);

/* Fecha en formato HTTP (RFC 7231, "IMF-fixdate"):
 *   "Sun, 06 Nov 1994 08:49:37 GMT" */
void http_format_date(time_t t, char *buf, size_t size);

/* "Not Found" para 404, etc. */
const char *http_status_text(int status);

/* --- E/S de red ---------------------------------------------------------- */

/* Escribe exactamente 'len' bytes (reintenta escrituras parciales y EINTR).
 * 0 si todo bien, -1 si error (errno indica cuál; EPIPE = el cliente cerró). */
int write_all(int fd, const void *buf, size_t len);

/* Igual, pero para varios trozos a la vez (writev). OJO: modifica el array
 * 'iov' a medida que avanza. */
int writev_all(int fd, struct iovec *iov, int iovcnt);

/* Un read() que reintenta si lo interrumpe una señal (EINTR).
 * >0 bytes leídos, 0 = el otro extremo cerró, -1 = error/timeout. */
ssize_t read_some(int fd, void *buf, size_t len);

/* --- Envío de respuestas ------------------------------------------------- */

/* Estado de la respuesta en curso. Lo rellena quien atiende la conexión y los
 * helpers lo actualizan (status y bytes, para estadísticas y el log). */
typedef struct {
    int    fd;
    bool   head_only;   /* petición HEAD: cabeceras sí, cuerpo no */
    bool   keep_alive;  /* qué anunciamos en "Connection:" */
    int    status;      /* status enviado (0 = aún no se envió nada) */
    size_t bytes_sent;
    bool   failed;      /* falló una escritura: hay que cerrar la conexión */
} http_response_t;

/* Envía línea de estado + cabeceras. 'extra_headers' (puede ser NULL) son
 * líneas completas terminadas en "\r\n", p. ej. "Allow: GET, HEAD\r\n".
 * Devuelve 0 o -1 (y marca res->failed). */
int http_send_headers(http_response_t *res, int status, const char *content_type,
                      size_t content_length, const char *extra_headers);

/* Envía (parte del) cuerpo. No hace nada si res->head_only. */
int http_send_body(http_response_t *res, const void *data, size_t len);

/* Cabeceras + cuerpo completo con una sola llamada al sistema (writev). */
int http_send_response(http_response_t *res, int status, const char *content_type,
                       const void *body, size_t len, const char *extra_headers);

/* Respuesta de error en texto plano: "404 Not Found\n". */
int http_send_error(http_response_t *res, int status, const char *extra_headers);

#endif /* HTTP_H */
