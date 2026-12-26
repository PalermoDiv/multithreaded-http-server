/*
 * http.c — parser de peticiones HTTP/1.x, utilidades y E/S de red.
 *
 * Formato de una petición (RFC 7230), cada línea termina en CRLF ("\r\n"):
 *
 *     GET /ruta?x=1 HTTP/1.1\r\n          <- línea de petición
 *     Host: localhost:8080\r\n            <- cabeceras "Nombre: valor"
 *     Content-Length: 5\r\n
 *     \r\n                                <- línea vacía: fin de cabeceras
 *     hola!                               <- cuerpo (Content-Length bytes)
 *
 * Filosofía del parser: ser ESTRICTO. Todo lo que no entendamos se rechaza
 * con 400. Ser "tolerante" con entradas raras es el origen de muchos fallos
 * de seguridad (p. ej. "request smuggling": dos servidores en cadena que
 * interpretan de forma distinta dónde acaba una petición).
 */
#include "http.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

#define SERVER_NAME "httpd-pool/1.0"

/* ======================================================================== */
/* Pequeñas utilidades de caracteres                                        */
/* ======================================================================== */

/* Escribimos nuestras propias versiones en lugar de usar isdigit()/tolower()
 * de <ctype.h>: esas dependen del "locale" y tienen comportamiento indefinido
 * si les pasas un char negativo (bytes >= 0x80 en plataformas donde char es
 * con signo). HTTP es ASCII puro, así que lo hacemos explícito. */
static bool is_digit(char c) { return c >= '0' && c <= '9'; }

static char ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

/* "tchar" de la RFC 7230: caracteres válidos en nombres de método/cabecera. */
static bool is_tchar(char c)
{
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || is_digit(c))
        return true;
    return c != '\0' && strchr("!#$%&'*+-.^_`|~", c) != NULL;
}

/* ¿Los 'n' bytes de 's' son igual a la cadena 'lit', sin mirar mayúsculas?
 * Los nombres de cabecera son case-insensitive: "content-length",
 * "Content-Length" y "CONTENT-LENGTH" son la misma cabecera. */
static bool eq_nocase(const char *s, size_t n, const char *lit)
{
    if (strlen(lit) != n)
        return false;
    for (size_t i = 0; i < n; i++)
        if (ascii_lower(s[i]) != ascii_lower(lit[i]))
            return false;
    return true;
}

static bool is_ows(char c) { return c == ' ' || c == '\t'; } /* "optional whitespace" */

/* Busca "\r\n\r\n" en los n bytes de s. (memmem no es C estándar ni POSIX.) */
static const char *find_header_end(const char *s, size_t n)
{
    for (size_t i = 0; i + 3 < n; i++)
        if (s[i] == '\r' && s[i + 1] == '\n' && s[i + 2] == '\r' && s[i + 3] == '\n')
            return s + i;
    return NULL;
}

/* Copia n bytes a un array de tamaño 'size' terminándolo en '\0'.
 * Devuelve false si no cabe (en vez de truncar en silencio). */
static bool copy_field(char *dst, size_t size, const char *src, size_t n)
{
    if (n >= size)
        return false;
    memcpy(dst, src, n);
    dst[n] = '\0';
    return true;
}

/* ======================================================================== */
/* Parser                                                                   */
/* ======================================================================== */

/* "GET /ruta?q HTTP/1.1" (sin el CRLF). */
static int parse_request_line(const char *line, size_t n, http_request_t *req)
{
    /* --- Método: hasta el primer espacio --- */
    const char *sp1 = memchr(line, ' ', n);
    if (sp1 == NULL || sp1 == line)
        return HTTP_ERR_BAD_REQUEST;
    size_t mlen = (size_t)(sp1 - line);
    for (size_t i = 0; i < mlen; i++)
        if (!is_tchar(line[i]))
            return HTTP_ERR_BAD_REQUEST;
    /* Ningún método que conozcamos es tan largo: "no implementado". */
    if (!copy_field(req->method, sizeof req->method, line, mlen))
        return HTTP_ERR_NOT_IMPLEMENTED;

    /* --- Destino (request-target): hasta el segundo espacio --- */
    const char *target = sp1 + 1;
    size_t rest = n - mlen - 1;
    const char *sp2 = memchr(target, ' ', rest);
    if (sp2 == NULL || sp2 == target)
        return HTTP_ERR_BAD_REQUEST;
    size_t tlen = (size_t)(sp2 - target);

    /* --- Versión: lo que queda, debe ser exactamente "HTTP/d.d" --- */
    const char *ver = sp2 + 1;
    size_t vlen = (size_t)(line + n - ver);
    if (vlen != 8 || memcmp(ver, "HTTP/", 5) != 0 || !is_digit(ver[5]) ||
        ver[6] != '.' || !is_digit(ver[7]))
        return HTTP_ERR_BAD_REQUEST; /* también atrapa espacios de más */
    if (ver[5] != '1')
        return HTTP_ERR_BAD_VERSION; /* HTTP/2.0, HTTP/0.9 -> 505 */
    /* HTTP/1.x con x >= 1 se trata como 1.1 (son compatibles por diseño). */
    req->version_minor = (ver[7] == '0') ? 0 : 1;

    /* Solo aceptamos la "origin-form": empieza por '/'. (Las formas
     * "http://host/..." y "*" son para proxies y OPTIONS; no las soportamos.) */
    if (target[0] != '/')
        return HTTP_ERR_BAD_REQUEST;
    /* Solo caracteres visibles: nada de controles, ni bytes >= 0x80 (tienen
     * que venir codificados con %XX). Esto también impide meter "\r\n" en
     * cabeceras que construyamos con la ruta (p. ej. Location). */
    for (size_t i = 0; i < tlen; i++) {
        unsigned char c = (unsigned char)target[i];
        if (c <= 0x20 || c >= 0x7f)
            return HTTP_ERR_BAD_REQUEST;
    }

    /* Separar ruta y query en el primer '?'. */
    const char *q = memchr(target, '?', tlen);
    size_t plen = q ? (size_t)(q - target) : tlen;
    if (!copy_field(req->path, sizeof req->path, target, plen))
        return HTTP_ERR_URI_TOO_LONG;
    if (q != NULL) {
        size_t qlen = tlen - plen - 1;
        if (!copy_field(req->query, sizeof req->query, q + 1, qlen))
            return HTTP_ERR_URI_TOO_LONG;
    }
    return 0;
}

/* Recorre "close, Upgrade , keep-alive" token a token. */
static void parse_connection(const char *v, size_t n, bool *close, bool *keep)
{
    size_t i = 0;
    while (i < n) {
        while (i < n && (is_ows(v[i]) || v[i] == ','))
            i++;
        size_t start = i;
        while (i < n && v[i] != ',')
            i++;
        size_t end = i;
        while (end > start && is_ows(v[end - 1]))
            end--;
        if (eq_nocase(v + start, end - start, "close"))
            *close = true;
        else if (eq_nocase(v + start, end - start, "keep-alive"))
            *keep = true;
    }
}

/* Content-Length = 1*DIGIT. Nada de signos, espacios ni "0x". Comprobamos el
 * desbordamiento ANTES de multiplicar: si v*10 + d no cabe en size_t, el
 * número es absurdo y la petición es inválida. */
static bool parse_content_length(const char *v, size_t n, size_t *out)
{
    if (n == 0)
        return false;
    size_t val = 0;
    for (size_t i = 0; i < n; i++) {
        if (!is_digit(v[i]))
            return false;
        size_t d = (size_t)(v[i] - '0');
        if (val > (SIZE_MAX - d) / 10)
            return false;
        val = val * 10 + d;
    }
    *out = val;
    return true;
}

int http_parse_request(const char *buf, size_t len, http_request_t *req)
{
    memset(req, 0, sizeof *req);

    /* La RFC recomienda ignorar líneas vacías antes de la petición (algunos
     * clientes mandan un CRLF de más después de un cuerpo). */
    size_t start = 0;
    while (start + 1 < len && buf[start] == '\r' && buf[start + 1] == '\n')
        start += 2;

    /* Sin "\r\n\r\n" todavía no tenemos todas las cabeceras: hay que leer
     * más. Es la forma más simple de parsear: esperar al bloque completo y
     * luego analizarlo de una vez. (Un parser incremental, como el de nginx,
     * va guardando su estado entre lecturas; más rápido, más complejo.) */
    const char *hdr_end = find_header_end(buf + start, len - start);
    if (hdr_end == NULL)
        return HTTP_PARSE_INCOMPLETE;
    size_t consumed = (size_t)(hdr_end - buf) + 4;

    /* 'limit' apunta a la línea vacía final: todas las líneas a analizar
     * están en [p, limit) y cada una termina en CRLF. */
    const char *p = buf + start;
    const char *limit = hdr_end + 2;

    bool first = true, has_host = false;
    bool conn_close = false, conn_keep = false;

    while (p < limit) {
        /* Buscar el fin de esta línea. Un '\r' o '\n' sueltos dentro de una
         * línea son inválidos (otra fuente clásica de smuggling). */
        const char *eol = p;
        while (!(eol[0] == '\r' && eol[1] == '\n')) {
            if (*eol == '\r' || *eol == '\n')
                return HTTP_ERR_BAD_REQUEST;
            eol++;
        }
        size_t n = (size_t)(eol - p);

        if (first) {
            int rc = parse_request_line(p, n, req);
            if (rc < 0)
                return rc;
            first = false;
            p = eol + 2;
            continue;
        }

        /* --- Cabecera "Nombre: valor" --- */
        const char *colon = memchr(p, ':', n);
        if (colon == NULL || colon == p)
            return HTTP_ERR_BAD_REQUEST;
        size_t nlen = (size_t)(colon - p);
        /* El nombre solo puede tener tchars. Esto rechaza también "Host :"
         * (espacio antes de ':') y las líneas de continuación obsoletas que
         * empiezan por espacio ("obs-fold"), como exige la RFC 7230. */
        for (size_t i = 0; i < nlen; i++)
            if (!is_tchar(p[i]))
                return HTTP_ERR_BAD_REQUEST;

        /* Valor: quitar espacios alrededor. */
        const char *v = colon + 1;
        const char *vend = eol;
        while (v < vend && is_ows(*v))
            v++;
        while (vend > v && is_ows(vend[-1]))
            vend--;
        size_t vlen = (size_t)(vend - v);
        for (size_t i = 0; i < vlen; i++) {
            unsigned char c = (unsigned char)v[i];
            if ((c < 0x20 && c != '\t') || c == 0x7f) /* controles (incluye NUL) */
                return HTTP_ERR_BAD_REQUEST;
        }

        if (eq_nocase(p, nlen, "Content-Length")) {
            size_t cl;
            if (!parse_content_length(v, vlen, &cl))
                return HTTP_ERR_BAD_REQUEST;
            /* Dos Content-Length distintos: ¿cuál es el bueno? Ambigüedad =
             * rechazo (defensa contra request smuggling). */
            if (req->has_content_length && req->content_length != cl)
                return HTTP_ERR_BAD_REQUEST;
            req->has_content_length = true;
            req->content_length = cl;
        } else if (eq_nocase(p, nlen, "Transfer-Encoding")) {
            /* No implementamos "chunked": la RFC 7230 dice que un servidor
             * que recibe una codificación que no entiende debe responder 501.
             * (411 Length Required sería para "necesito Content-Length".) */
            return HTTP_ERR_NOT_IMPLEMENTED;
        } else if (eq_nocase(p, nlen, "Connection")) {
            parse_connection(v, vlen, &conn_close, &conn_keep);
        } else if (eq_nocase(p, nlen, "Content-Type")) {
            if (!copy_field(req->content_type, sizeof req->content_type, v, vlen))
                return HTTP_ERR_BAD_REQUEST;
        } else if (eq_nocase(p, nlen, "Host")) {
            if (has_host) /* la RFC exige 400 si hay más de un Host */
                return HTTP_ERR_BAD_REQUEST;
            has_host = true;
        } else if (eq_nocase(p, nlen, "Expect")) {
            /* La única expectativa que existe es 100-continue. Cualquier
             * otra no podemos cumplirla y la RFC 7231 pide 417. */
            if (!eq_nocase(v, vlen, "100-continue"))
                return HTTP_ERR_EXPECTATION;
            req->expect_continue = true;
        }
        /* El resto de cabeceras se ignoran (están permitidas). */

        p = eol + 2;
    }
    if (first) /* no debería pasar (saltamos los CRLF iniciales), pero por si acaso */
        return HTTP_ERR_BAD_REQUEST;

    /* HTTP/1.1 obliga a mandar Host (RFC 7230 §5.4). HTTP/1.0 no lo exige. */
    if (req->version_minor == 1 && !has_host)
        return HTTP_ERR_BAD_REQUEST;

    /* Reglas de keep-alive:
     *   HTTP/1.1: persistente por defecto, salvo "Connection: close".
     *   HTTP/1.0: se cierra por defecto, salvo "Connection: keep-alive". */
    if (req->version_minor == 1)
        req->keep_alive = !conn_close;
    else
        req->keep_alive = conn_keep && !conn_close;

    return (int)consumed; /* cabe en int: el buffer es de 8 KiB */
}

/* ======================================================================== */
/* Utilidades puras                                                         */
/* ======================================================================== */

bool http_headers_complete(const char *buf, size_t len, size_t *scan_from)
{
    size_t from = *scan_from;
    if (from > len)
        from = 0;
    const char *end = find_header_end(buf + from, len - from);
    if (end != NULL) {
        *scan_from = (size_t)(end - buf); /* volver a llamar lo encuentra igual */
        return true;
    }
    /* Los últimos 3 bytes podrían ser el principio de un "\r\n\r\n" que
     * se complete con la siguiente lectura: los volveremos a mirar. */
    *scan_from = len >= 3 ? len - 3 : 0;
    return false;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int http_url_decode(const char *src, char *dst, size_t dstsize)
{
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0'; i++) {
        char c = src[i];
        if (c == '%') {
            /* Si src[i+1] es '\0', hex_value devuelve -1 y paramos antes de
             * mirar src[i+2]: nunca leemos fuera de la cadena. */
            int hi = hex_value(src[i + 1]);
            int lo = (hi < 0) ? -1 : hex_value(src[i + 2]);
            if (hi < 0 || lo < 0)
                return -1;
            c = (char)(hi * 16 + lo);
            if (c == '\0')
                return -1;
            i += 2;
        }
        if (j + 1 >= dstsize) /* +1 para el '\0' final */
            return -1;
        dst[j++] = c;
    }
    if (dstsize == 0)
        return -1;
    dst[j] = '\0';
    return (int)j;
}

int http_query_get_long(const char *query, const char *key, long *out)
{
    size_t klen = strlen(key);
    const char *p = query;
    while (*p != '\0') {
        const char *amp = strchr(p, '&');
        size_t n = amp ? (size_t)(amp - p) : strlen(p);
        if (n > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            /* El valor puede venir codificado ("%35%30" = "50"): copiarlo
             * aparte y decodificarlo antes de convertirlo. */
            char raw[32], val[32];
            size_t vlen = n - klen - 1;
            if (vlen == 0 || vlen >= sizeof raw)
                return -1;
            memcpy(raw, p + klen + 1, vlen);
            raw[vlen] = '\0';
            if (http_url_decode(raw, val, sizeof val) <= 0)
                return -1;
            /* strtol es la forma segura de convertir: atoi() no informa de
             * errores ("abc" -> 0) ni de desbordamientos. */
            char *end;
            errno = 0;
            long v = strtol(val, &end, 10);
            if (errno != 0 || *end != '\0')
                return -1;
            *out = v;
            return 1;
        }
        if (amp == NULL)
            break;
        p = amp + 1;
    }
    return 0;
}

bool http_path_is_safe(const char *path)
{
    if (path[0] != '/')
        return false;
    /* Recorremos segmento a segmento: "/a/../b" -> "a", "..", "b". Ojo: un
     * simple strstr(path, "..") rechazaría nombres legítimos como "v1..2". */
    const char *seg = path + 1;
    for (;;) {
        const char *slash = strchr(seg, '/');
        size_t n = slash ? (size_t)(slash - seg) : strlen(seg);
        if (n == 2 && seg[0] == '.' && seg[1] == '.')
            return false;
        if (slash == NULL)
            return true;
        seg = slash + 1;
    }
}

/*
 * OJO con las redirecciones abiertas ("open redirect"): para un navegador,
 * "Location: //evil.com/" NO es una ruta de nuestro servidor sino una URL
 * "relativa al esquema" que lleva a http://evil.com/. Con barra invertida
 * ("/" seguida de "\" y "evil.com") pasa lo mismo: los navegadores la
 * convierten en '/'. Por eso quitamos todas las barras iniciales, normales
 * e invertidas, y ponemos exactamente una.
 */
int http_dir_redirect(const char *raw_path, const char *query, char *dst, size_t size)
{
    while (*raw_path == '/' || *raw_path == '\\')
        raw_path++;
    int n = snprintf(dst, size, "/%s%s%s%s", raw_path, *raw_path ? "/" : "",
                     query[0] ? "?" : "", query);
    return (n < 0 || (size_t)n >= size) ? -1 : 0;
}

void http_format_date(time_t t, char *buf, size_t size)
{
    /* gmtime_r (con _r de "reentrant") escribe en un struct que le damos.
     * gmtime() a secas devuelve un puntero a un struct estático compartido:
     * dos hilos llamándolo a la vez se pisarían. Los nombres de día y mes
     * salen en inglés porque nunca llamamos a setlocale(): estamos en el
     * locale "C", que es justo lo que pide HTTP. */
    struct tm tm;
    if (gmtime_r(&t, &tm) == NULL ||
        strftime(buf, size, "%a, %d %b %Y %H:%M:%S GMT", &tm) == 0) {
        if (size > 0)
            buf[0] = '\0';
    }
}

const char *http_status_text(int status)
{
    switch (status) {
    case 100: return "Continue";
    case 200: return "OK";
    case 301: return "Moved Permanently";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 413: return "Content Too Large";
    case 414: return "URI Too Long";
    case 417: return "Expectation Failed";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    case 505: return "HTTP Version Not Supported";
    default:  return "Unknown";
    }
}

/* ======================================================================== */
/* E/S de red                                                               */
/* ======================================================================== */

/*
 * write() sobre un socket puede escribir MENOS bytes de los pedidos (una
 * "escritura parcial"): el buffer de envío del kernel tiene un tamaño fijo y
 * write() copia lo que cabe y vuelve. No es un error, es normal con
 * respuestas grandes o clientes lentos. Hay que avanzar y repetir.
 *
 * EINTR: si llega una señal mientras write() está bloqueado, la llamada
 * puede volver con -1/EINTR sin haber hecho nada. Tampoco es un error real:
 * se reintenta.
 *
 * Con SO_SNDTIMEO puesto, si el cliente no lee durante ese tiempo, write()
 * devuelve -1 con EAGAIN/EWOULDBLOCK: eso sí lo tratamos como error.
 */
int write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0) { /* no debería pasar con len > 0; evita un bucle infinito */
            errno = EIO;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/*
 * writev() es "scatter/gather" (dispersar/reunir): escribe en UNA llamada al
 * sistema varios trozos de memoria que no están juntos (aquí, cabeceras y
 * cuerpo), sin tener que copiarlos antes a un buffer común. También puede
 * escribir solo una parte: hay que averiguar cuántos iovec completos salieron
 * y recortar el primero que quedó a medias.
 */
int writev_all(int fd, struct iovec *iov, int iovcnt)
{
    for (;;) {
        /* Saltar los trozos ya enviados (o vacíos). */
        while (iovcnt > 0 && iov->iov_len == 0) {
            iov++;
            iovcnt--;
        }
        if (iovcnt == 0)
            return 0;

        ssize_t n = writev(fd, iov, iovcnt);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        size_t done = (size_t)n;
        while (done > 0) { /* avanzar 'done' bytes a través de los iovec */
            size_t step = done < iov->iov_len ? done : iov->iov_len;
            iov->iov_base = (char *)iov->iov_base + step;
            iov->iov_len -= step;
            done -= step;
            if (iov->iov_len == 0) {
                iov++;
                iovcnt--;
            }
        }
    }
}

ssize_t read_some(int fd, void *buf, size_t len)
{
    for (;;) {
        ssize_t n = read(fd, buf, len);
        if (n < 0 && errno == EINTR)
            continue;
        return n;
    }
}

/* ======================================================================== */
/* Respuestas                                                               */
/* ======================================================================== */

/* Cabe una cabecera Location con ruta + query de tamaño máximo. */
#define RESPONSE_HEADER_MAX 6144

/*
 * La fecha solo cambia una vez por segundo, pero se pide en cada respuesta
 * (cientos de miles por segundo): la guardamos y solo la recalculamos cuando
 * time() cambia. La caché es _Thread_local (C11): cada hilo tiene SU propia
 * copia de estas variables. Así no hay datos compartidos, ni mutex, ni
 * carreras: un hilo nunca puede leer la cadena a medio escribir por otro.
 */
static const char *cached_date(void)
{
    static _Thread_local time_t last = (time_t)-1;
    static _Thread_local char date[64];
    time_t now = time(NULL);
    if (now != last) {
        http_format_date(now, date, sizeof date);
        last = now;
    }
    return date;
}

static int format_headers(char *buf, size_t size, const http_response_t *res,
                          int status, const char *content_type,
                          size_t content_length, const char *extra_headers)
{
    const char *date = cached_date();

    /* Siempre respondemos "HTTP/1.1", también a clientes 1.0: el servidor
     * anuncia la versión más alta que soporta (RFC 7230 §2.6). */
    int n = snprintf(buf, size,
                     "HTTP/1.1 %d %s\r\n"
                     "Server: " SERVER_NAME "\r\n"
                     "Date: %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: %s\r\n"
                     "%s"
                     "\r\n",
                     status, http_status_text(status), date,
                     content_type ? content_type : "application/octet-stream",
                     content_length, res->keep_alive ? "keep-alive" : "close",
                     extra_headers ? extra_headers : "");
    /* snprintf devuelve lo que HABRÍA escrito: si es >= size, se truncó. */
    if (n < 0 || (size_t)n >= size)
        return -1;
    return n;
}

static int send_bytes(http_response_t *res, const void *data, size_t len)
{
    if (write_all(res->fd, data, len) < 0) {
        res->failed = true;
        return -1;
    }
    res->bytes_sent += len;
    return 0;
}

int http_send_headers(http_response_t *res, int status, const char *content_type,
                      size_t content_length, const char *extra_headers)
{
    char hdr[RESPONSE_HEADER_MAX];
    int n = format_headers(hdr, sizeof hdr, res, status, content_type,
                           content_length, extra_headers);
    if (n < 0) {
        res->failed = true;
        return -1;
    }
    res->status = status;
    return send_bytes(res, hdr, (size_t)n);
}

int http_send_body(http_response_t *res, const void *data, size_t len)
{
    if (res->head_only || len == 0)
        return 0;
    return send_bytes(res, data, len);
}

/*
 * Cabeceras y cuerpo salen con UN writev(): un solo segmento TCP si caben,
 * una sola llamada al sistema y sin copiar el cuerpo. Con dos write() y el
 * algoritmo de Nagle activo, el segundo trozo podría esperar al ACK del
 * primero, y el cliente retrasa ese ACK (~40 ms, "delayed ACK"): la
 * combinación clásica que hunde la latencia. Además ponemos TCP_NODELAY en
 * los sockets (ver handlers.c), así que estamos doblemente a salvo.
 */
int http_send_response(http_response_t *res, int status, const char *content_type,
                       const void *body, size_t len, const char *extra_headers)
{
    char hdr[RESPONSE_HEADER_MAX];
    int n = format_headers(hdr, sizeof hdr, res, status, content_type, len,
                           extra_headers);
    if (n < 0) {
        res->failed = true;
        return -1;
    }
    res->status = status;

    size_t body_len = (res->head_only || body == NULL) ? 0 : len;
    /* iov_base no es const (writev sirve para cualquier memoria), pero
     * writev solo LEE de ella: quitar el const aquí es seguro. */
    struct iovec iov[2] = {
        { .iov_base = hdr, .iov_len = (size_t)n },
        { .iov_base = (void *)body, .iov_len = body_len },
    };
    if (writev_all(res->fd, iov, 2) < 0) {
        res->failed = true;
        return -1;
    }
    res->bytes_sent += (size_t)n + body_len;
    return 0;
}

int http_send_error(http_response_t *res, int status, const char *extra_headers)
{
    char body[128];
    int n = snprintf(body, sizeof body, "%d %s\n", status, http_status_text(status));
    if (n < 0 || (size_t)n >= sizeof body)
        n = 0;
    return http_send_response(res, status, "text/plain; charset=utf-8", body,
                              (size_t)n, extra_headers);
}
