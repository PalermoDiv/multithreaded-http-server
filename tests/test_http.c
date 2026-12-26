/*
 * test_http.c — tests unitarios del parser y utilidades de http.c.
 *
 * Como http_parse_request() es una función pura (buffer de entrada ->
 * struct de salida, sin sockets), se puede probar exhaustivamente sin
 * arrancar ningún servidor. Esa es la gran ventaja de separar "parsear" de
 * "hacer E/S".
 *
 * Mini framework: CHECK(cond) cuenta y, si falla, imprime archivo:línea y la
 * condición. Al final, resumen y código de salida != 0 si algo falló.
 */
#include <stdio.h>
#include <string.h>

#include "../src/http.h"

static int g_checks, g_failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        g_checks++;                                                          \
        if (!(cond)) {                                                       \
            g_failures++;                                                    \
            fprintf(stderr, "  FALLO %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                    \
    } while (0)

#define RUN(test)                    \
    do {                             \
        printf("- %s\n", #test);     \
        test();                      \
    } while (0)

/* Atajo: parsear una cadena C (los tests usan literales). */
static int parse(const char *s, http_request_t *req)
{
    return http_parse_request(s, strlen(s), req);
}

/* ------------------------------------------------------------------------ */

static void test_simple_get(void)
{
    http_request_t r;
    const char *s = "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n";
    CHECK(parse(s, &r) == (int)strlen(s));
    CHECK(strcmp(r.method, "GET") == 0);
    CHECK(strcmp(r.path, "/hello") == 0);
    CHECK(strcmp(r.query, "") == 0);
    CHECK(r.version_minor == 1);
    CHECK(r.keep_alive);
    CHECK(!r.has_content_length);
    CHECK(r.content_length == 0);
}

static void test_query_split(void)
{
    http_request_t r;
    CHECK(parse("GET /sleep?ms=50&x=1 HTTP/1.1\r\nHost: x\r\n\r\n", &r) > 0);
    CHECK(strcmp(r.path, "/sleep") == 0);
    CHECK(strcmp(r.query, "ms=50&x=1") == 0);

    /* '?' vacío y segundo '?' dentro de la query */
    CHECK(parse("GET /a? HTTP/1.1\r\nHost: x\r\n\r\n", &r) > 0);
    CHECK(strcmp(r.path, "/a") == 0 && strcmp(r.query, "") == 0);
    CHECK(parse("GET /a?b?c HTTP/1.1\r\nHost: x\r\n\r\n", &r) > 0);
    CHECK(strcmp(r.query, "b?c") == 0);
}

static void test_keepalive_defaults(void)
{
    http_request_t r;
    /* 1.1: persistente por defecto */
    CHECK(parse("GET / HTTP/1.1\r\nHost: x\r\n\r\n", &r) > 0);
    CHECK(r.version_minor == 1 && r.keep_alive);
    /* 1.0: se cierra por defecto (y Host no es obligatorio) */
    CHECK(parse("GET / HTTP/1.0\r\n\r\n", &r) > 0);
    CHECK(r.version_minor == 0 && !r.keep_alive);
    /* 1.0 + keep-alive explícito */
    CHECK(parse("GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n", &r) > 0);
    CHECK(r.keep_alive);
    /* HTTP/1.1 sin Host -> 400 */
    CHECK(parse("GET / HTTP/1.1\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
}

static void test_connection_header_case(void)
{
    http_request_t r;
    CHECK(parse("GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n", &r) > 0);
    CHECK(!r.keep_alive);
    CHECK(parse("GET / HTTP/1.1\r\nHost: x\r\nconnection: CLOSE\r\n\r\n", &r) > 0);
    CHECK(!r.keep_alive);
    CHECK(parse("GET / HTTP/1.1\r\nHost: x\r\nCONNECTION:   Close  \r\n\r\n", &r) > 0);
    CHECK(!r.keep_alive);
    /* lista de tokens */
    CHECK(parse("GET / HTTP/1.1\r\nHost: x\r\nConnection: Upgrade, close\r\n\r\n", &r) > 0);
    CHECK(!r.keep_alive);
    CHECK(parse("GET / HTTP/1.0\r\nConnection: Keep-Alive\r\n\r\n", &r) > 0);
    CHECK(r.keep_alive);
    /* "closed" no es "close" */
    CHECK(parse("GET / HTTP/1.1\r\nHost: x\r\nConnection: closed\r\n\r\n", &r) > 0);
    CHECK(r.keep_alive);
}

static void test_incomplete(void)
{
    http_request_t r;
    const char *s = "GET /hello HTTP/1.1\r\nHost: x\r\nUser-Agent: t\r\n\r\n";
    size_t n = strlen(s);
    /* TODOS los prefijos estrictos deben dar "incompleta" (0), nunca error:
     * es exactamente lo que pasa cuando la petición llega en trozos. */
    int bad = 0;
    for (size_t i = 0; i < n; i++)
        if (http_parse_request(s, i, &r) != HTTP_PARSE_INCOMPLETE)
            bad++;
    CHECK(bad == 0);
    CHECK(http_parse_request(s, n, &r) == (int)n);
}

static void test_not_nul_terminated(void)
{
    /* El parser debe respetar 'len' y no depender de un '\0' final. */
    char buf[64];
    const char *s = "GET /x HTTP/1.1\r\nHost: x\r\n\r\n";
    size_t n = strlen(s);
    memcpy(buf, s, n);
    memset(buf + n, 'Z', sizeof buf - n); /* basura después, sin '\0' */
    http_request_t r;
    CHECK(http_parse_request(buf, n, &r) == (int)n);
    CHECK(http_parse_request(buf, n - 1, &r) == HTTP_PARSE_INCOMPLETE);
}

static void test_pipelined(void)
{
    http_request_t r;
    const char *one = "GET /a HTTP/1.1\r\nHost: x\r\n\r\n";
    const char *two = "GET /b HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    char buf[256];
    snprintf(buf, sizeof buf, "%s%s", one, two);

    int n1 = parse(buf, &r);
    CHECK(n1 == (int)strlen(one)); /* solo consume la primera */
    CHECK(strcmp(r.path, "/a") == 0 && r.keep_alive);

    int n2 = parse(buf + n1, &r); /* lo que sobra es la segunda */
    CHECK(n2 == (int)strlen(two));
    CHECK(strcmp(r.path, "/b") == 0 && !r.keep_alive);

    /* Petición con cuerpo seguida de otra: devuelve solo las cabeceras. */
    const char *post = "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\n\r\n";
    snprintf(buf, sizeof buf, "%sabcd%s", post, one);
    CHECK(parse(buf, &r) == (int)strlen(post));
    CHECK(r.content_length == 4);
}

static void test_leading_crlf(void)
{
    http_request_t r;
    const char *s = "\r\n\r\nGET / HTTP/1.1\r\nHost: x\r\n\r\n";
    CHECK(parse(s, &r) == (int)strlen(s));
    CHECK(strcmp(r.path, "/") == 0);
}

static void test_malformed_request_line(void)
{
    http_request_t r;
    CHECK(parse("GET\r\nHost: x\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    CHECK(parse("GET /\r\nHost: x\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    CHECK(parse("GET  / HTTP/1.1\r\nHost: x\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    CHECK(parse("GET / HTTP/1.1 \r\nHost: x\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    CHECK(parse(" GET / HTTP/1.1\r\nHost: x\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    CHECK(parse("GET hello HTTP/1.1\r\nHost: x\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    CHECK(parse("GET http://x/ HTTP/1.1\r\nHost: x\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    CHECK(parse("G(T / HTTP/1.1\r\nHost: x\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    CHECK(parse("hola\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    /* bytes de control en la ruta */
    CHECK(parse("GET /a\tb HTTP/1.1\r\nHost: x\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    /* '\n' suelto (sin '\r') dentro del bloque */
    CHECK(parse("GET / HTTP/1.1\nHost: x\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    /* método larguísimo -> no implementado */
    CHECK(parse("ABCDEFGHIJKLMNOPQRSTUVWXYZ / HTTP/1.1\r\nHost: x\r\n\r\n", &r) ==
          HTTP_ERR_NOT_IMPLEMENTED);
    /* métodos desconocidos pero bien formados los acepta el PARSER (el 501
     * lo decide el router) */
    CHECK(parse("BREW /pot HTTP/1.1\r\nHost: x\r\n\r\n", &r) > 0);
    CHECK(strcmp(r.method, "BREW") == 0);
}

static void test_bad_version(void)
{
    http_request_t r;
    CHECK(parse("GET / HTTP/2.0\r\nHost: x\r\n\r\n", &r) == HTTP_ERR_BAD_VERSION);
    CHECK(parse("GET / HTTP/0.9\r\nHost: x\r\n\r\n", &r) == HTTP_ERR_BAD_VERSION);
    CHECK(parse("GET / HTTP/1\r\nHost: x\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    CHECK(parse("GET / HTTP/1.10\r\nHost: x\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    CHECK(parse("GET / FOO/1.1\r\nHost: x\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    CHECK(parse("GET / http/1.1\r\nHost: x\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    /* 1.x con x > 1 se trata como 1.1 */
    CHECK(parse("GET / HTTP/1.2\r\nHost: x\r\n\r\n", &r) > 0);
    CHECK(r.version_minor == 1);
}

static void test_content_length(void)
{
    http_request_t r;
    CHECK(parse("POST /e HTTP/1.1\r\nHost: x\r\nContent-Length: 42\r\n\r\n", &r) > 0);
    CHECK(r.has_content_length && r.content_length == 42);
    CHECK(parse("POST /e HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\n\r\n", &r) > 0);
    CHECK(r.has_content_length && r.content_length == 0);

    const char *bad[] = {
        "abc", "-5", "+5", "", "12a", "1 2", "0x10", "1.5",
        "99999999999999999999999999", /* desborda size_t */
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char req[256];
        snprintf(req, sizeof req,
                 "POST /e HTTP/1.1\r\nHost: x\r\nContent-Length: %s\r\n\r\n", bad[i]);
        int rc = parse(req, &r);
        if (rc != HTTP_ERR_BAD_REQUEST)
            fprintf(stderr, "  Content-Length '%s' -> %d\n", bad[i], rc);
        CHECK(rc == HTTP_ERR_BAD_REQUEST);
    }
    /* Dos Content-Length: iguales se toleran, distintos no. */
    CHECK(parse("POST /e HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n"
                "Content-Length: 3\r\n\r\n", &r) > 0);
    CHECK(parse("POST /e HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n"
                "Content-Length: 4\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    /* Valor muy grande pero representable: lo acepta el parser (el 413 lo
     * decide quien llama comparando con HTTP_MAX_BODY_SIZE). */
    CHECK(parse("POST /e HTTP/1.1\r\nHost: x\r\nContent-Length: 2000000\r\n\r\n", &r) > 0);
    CHECK(r.content_length == 2000000);
}

static void test_transfer_encoding(void)
{
    http_request_t r;
    CHECK(parse("POST /e HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n", &r) ==
          HTTP_ERR_NOT_IMPLEMENTED);
}

static void test_header_names_case_insensitive(void)
{
    http_request_t r;
    CHECK(parse("POST /e HTTP/1.1\r\nhost: x\r\ncontent-length: 7\r\n"
                "content-type: text/plain\r\n\r\n", &r) > 0);
    CHECK(r.content_length == 7);
    CHECK(strcmp(r.content_type, "text/plain") == 0);
    CHECK(parse("POST /e HTTP/1.1\r\nHOST: x\r\nCONTENT-LENGTH: 9\r\n\r\n", &r) > 0);
    CHECK(r.content_length == 9);
    CHECK(parse("POST /e HTTP/1.1\r\nHoSt: x\r\nCoNtEnT-lEnGtH: 1\r\n"
                "EXPECT: 100-Continue\r\n\r\n", &r) > 0);
    CHECK(r.content_length == 1 && r.expect_continue);
}

static void test_malformed_headers(void)
{
    http_request_t r;
    /* sin ':' */
    CHECK(parse("GET / HTTP/1.1\r\nHost x\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    /* espacio antes de ':' */
    CHECK(parse("GET / HTTP/1.1\r\nHost : x\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    /* nombre vacío */
    CHECK(parse("GET / HTTP/1.1\r\nHost: x\r\n: v\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    /* obs-fold (línea de continuación) */
    CHECK(parse("GET / HTTP/1.1\r\nHost: x\r\nX-A: 1\r\n  2\r\n\r\n", &r) ==
          HTTP_ERR_BAD_REQUEST);
    /* '\r' suelto dentro de un valor */
    CHECK(parse("GET / HTTP/1.1\r\nHost: x\rY\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    /* dos Host */
    CHECK(parse("GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n", &r) == HTTP_ERR_BAD_REQUEST);
    /* NUL dentro de un valor (usando la longitud explícita) */
    const char s[] = "GET / HTTP/1.1\r\nHost: a\0b\r\n\r\n";
    CHECK(http_parse_request(s, sizeof s - 1, &r) == HTTP_ERR_BAD_REQUEST);
    /* Content-Type demasiado largo para el array: error, no truncado */
    char req[512], ct[300];
    memset(ct, 'a', sizeof ct - 1);
    ct[sizeof ct - 1] = '\0';
    snprintf(req, sizeof req, "POST / HTTP/1.1\r\nHost: x\r\nContent-Type: %s\r\n\r\n", ct);
    CHECK(parse(req, &r) == HTTP_ERR_BAD_REQUEST);
}

static void test_long_path(void)
{
    http_request_t r;
    static char req[HTTP_PATH_MAX + 128];
    char path[HTTP_PATH_MAX + 16];

    /* Justo en el límite (HTTP_PATH_MAX - 1 caracteres + '\0'): cabe. */
    memset(path, 'a', sizeof path);
    path[0] = '/';
    path[HTTP_PATH_MAX - 1] = '\0';
    snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: x\r\n\r\n", path);
    CHECK(parse(req, &r) > 0);
    CHECK(strlen(r.path) == HTTP_PATH_MAX - 1);

    /* Un carácter más: 414. */
    memset(path, 'a', sizeof path);
    path[0] = '/';
    path[HTTP_PATH_MAX] = '\0';
    snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: x\r\n\r\n", path);
    CHECK(parse(req, &r) == HTTP_ERR_URI_TOO_LONG);

    /* Query demasiado larga: también 414. */
    memset(path, 'q', sizeof path);
    path[HTTP_PATH_MAX + 5] = '\0';
    snprintf(req, sizeof req, "GET /?%s HTTP/1.1\r\nHost: x\r\n\r\n", path);
    CHECK(parse(req, &r) == HTTP_ERR_URI_TOO_LONG);
}

static void test_url_decode(void)
{
    char out[32];
    CHECK(http_url_decode("/a%20b", out, sizeof out) == 4 && strcmp(out, "/a b") == 0);
    CHECK(http_url_decode("/%2e%2E/x", out, sizeof out) == 5 && strcmp(out, "/../x") == 0);
    CHECK(http_url_decode("/a+b", out, sizeof out) == 4 && strcmp(out, "/a+b") == 0);
    CHECK(http_url_decode("/%zz", out, sizeof out) == -1);
    CHECK(http_url_decode("/%2", out, sizeof out) == -1);   /* truncado */
    CHECK(http_url_decode("/%", out, sizeof out) == -1);
    CHECK(http_url_decode("/a%00b", out, sizeof out) == -1); /* NUL */
    char tiny[4];
    CHECK(http_url_decode("/abc", tiny, sizeof tiny) == -1); /* no cabe */
    CHECK(http_url_decode("/ab", tiny, sizeof tiny) == 3);   /* justo cabe */
}

static void test_path_is_safe(void)
{
    CHECK(http_path_is_safe("/"));
    CHECK(http_path_is_safe("/index.html"));
    CHECK(http_path_is_safe("/a/b/c.txt"));
    CHECK(http_path_is_safe("/v1..2/x"));
    CHECK(http_path_is_safe("/..."));
    CHECK(http_path_is_safe("/./a"));
    CHECK(!http_path_is_safe("/.."));
    CHECK(!http_path_is_safe("/../etc/passwd"));
    CHECK(!http_path_is_safe("/a/../../b"));
    CHECK(!http_path_is_safe("/a/.."));
    CHECK(!http_path_is_safe("relative"));
}

static void test_expect(void)
{
    http_request_t r;
    /* Bug 8: una expectativa desconocida -> 417 (antes se ignoraba). */
    CHECK(parse("GET / HTTP/1.1\r\nHost: x\r\nExpect: tea\r\n\r\n", &r) ==
          HTTP_ERR_EXPECTATION);
    CHECK(parse("GET / HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\n\r\n", &r) > 0);
    CHECK(r.expect_continue);
    CHECK(strcmp(http_status_text(417), "Expectation Failed") == 0);
}

static void test_headers_complete(void)
{
    /* Simula una petición que llega byte a byte: la pista 'scan' avanza y
     * nunca retrocede más de 3 bytes, así que cada byte se mira ~1 vez. */
    const char *s = "GET / HTTP/1.1\r\nHost: x\r\n\r\nGET /b";
    size_t end = strlen("GET / HTTP/1.1\r\nHost: x\r\n\r\n");
    size_t scan = 0, prev = 0;
    int found_at = -1, went_back = 0;
    for (size_t len = 0; len <= strlen(s); len++) {
        if (http_headers_complete(s, len, &scan)) {
            if (found_at < 0)
                found_at = (int)len;
        } else if (scan + 3 < prev) {
            went_back++;
        }
        prev = scan;
    }
    CHECK(found_at == (int)end); /* se detecta justo al llegar el último '\n' */
    CHECK(went_back == 0);
    /* Una vez encontrado, volver a llamar lo encuentra igual. */
    scan = 0;
    CHECK(http_headers_complete(s, strlen(s), &scan));
    CHECK(http_headers_complete(s, strlen(s), &scan));
    CHECK(scan == end - 4);
    /* Pista fuera de rango (p. ej. tras un memmove): se ignora. */
    scan = 1000;
    CHECK(http_headers_complete(s, strlen(s), &scan));
}

static void test_query_get_long(void)
{
    long v = -1;
    CHECK(http_query_get_long("ms=50", "ms", &v) == 1 && v == 50);
    CHECK(http_query_get_long("a=1&ms=7&b=2", "ms", &v) == 1 && v == 7);
    /* Bug 7: el valor llega codificado con %XX. */
    CHECK(http_query_get_long("ms=%35%30", "ms", &v) == 1 && v == 50);
    CHECK(http_query_get_long("ms=-%33", "ms", &v) == 1 && v == -3);
    CHECK(http_query_get_long("", "ms", &v) == 0);
    CHECK(http_query_get_long("xms=5", "ms", &v) == 0);  /* otra clave */
    CHECK(http_query_get_long("ms", "ms", &v) == 0);     /* sin '=' */
    CHECK(http_query_get_long("ms=", "ms", &v) == -1);
    CHECK(http_query_get_long("ms=abc", "ms", &v) == -1);
    CHECK(http_query_get_long("ms=5x", "ms", &v) == -1);
    CHECK(http_query_get_long("ms=%zz", "ms", &v) == -1);
    CHECK(http_query_get_long("ms=%00", "ms", &v) == -1);
    CHECK(http_query_get_long("ms=99999999999999999999999", "ms", &v) == -1);
}

static void test_dir_redirect(void)
{
    char loc[64];
    CHECK(http_dir_redirect("/docs", "", loc, sizeof loc) == 0);
    CHECK(strcmp(loc, "/docs/") == 0);
    /* Bug 2: conservar la query. */
    CHECK(http_dir_redirect("/docs", "x=1", loc, sizeof loc) == 0);
    CHECK(strcmp(loc, "/docs/?x=1") == 0);
    /* Bug 2: "//evil.com" no puede acabar en un Location que empiece por "//". */
    CHECK(http_dir_redirect("//evil.com", "", loc, sizeof loc) == 0);
    CHECK(strcmp(loc, "/evil.com/") == 0);
    CHECK(http_dir_redirect("///a/b", "", loc, sizeof loc) == 0);
    CHECK(strcmp(loc, "/a/b/") == 0);
    CHECK(http_dir_redirect("/\\evil.com", "", loc, sizeof loc) == 0);
    CHECK(strcmp(loc, "/evil.com/") == 0);
    CHECK(http_dir_redirect("/\\/", "q", loc, sizeof loc) == 0);
    CHECK(strcmp(loc, "/?q") == 0);
    /* Sin espacio suficiente: error, no truncado. */
    char tiny[6];
    CHECK(http_dir_redirect("/docs", "", tiny, sizeof tiny) == -1);
}

static void test_date(void)
{
    char buf[64];
    http_format_date(0, buf, sizeof buf);
    CHECK(strcmp(buf, "Thu, 01 Jan 1970 00:00:00 GMT") == 0);
    http_format_date(784111777, buf, sizeof buf); /* ejemplo de la RFC 7231 */
    CHECK(strcmp(buf, "Sun, 06 Nov 1994 08:49:37 GMT") == 0);
}

int main(void)
{
    printf("Tests unitarios de http.c\n");
    RUN(test_simple_get);
    RUN(test_query_split);
    RUN(test_keepalive_defaults);
    RUN(test_connection_header_case);
    RUN(test_incomplete);
    RUN(test_not_nul_terminated);
    RUN(test_pipelined);
    RUN(test_leading_crlf);
    RUN(test_malformed_request_line);
    RUN(test_bad_version);
    RUN(test_content_length);
    RUN(test_transfer_encoding);
    RUN(test_header_names_case_insensitive);
    RUN(test_malformed_headers);
    RUN(test_long_path);
    RUN(test_url_decode);
    RUN(test_path_is_safe);
    RUN(test_expect);
    RUN(test_headers_complete);
    RUN(test_query_get_long);
    RUN(test_dir_redirect);
    RUN(test_date);

    printf("\n%d comprobaciones, %d fallos\n", g_checks, g_failures);
    if (g_failures == 0)
        printf("OK\n");
    return g_failures == 0 ? 0 : 1;
}
