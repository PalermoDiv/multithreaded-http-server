# Makefile — servidor HTTP con thread pool.
#
#   make            compila bin/httpd y bin/bench (release, -O2)
#   make debug      bin/httpd-asan, bin/bench-asan, bin/test_http-asan (ASan + UBSan)
#   make tsan       bin/httpd-tsan, bin/bench-tsan (ThreadSanitizer)
#   make test       tests unitarios del parser + tests de integración con curl
#   make bench      barrido de tamaños de pool (scripts/bench.sh)
#   make clean
#
# Cada variante compila sus .o en su propio directorio (build/release,
# build/asan, build/tsan) para que nunca se mezclen objetos con y sin
# sanitizers.

CC ?= cc

# Flags obligatorias. "override" hace que `make CFLAGS+=-Werror` AÑADA a
# estas en lugar de sustituirlas (por defecto, una variable dada en la línea
# de comandos hace que make ignore la asignación del Makefile).
override CFLAGS := -std=c11 -Wall -Wextra -Wpedantic -Wshadow -O2 -g -pthread $(CFLAGS)
# Macros de "feature test": le dicen a los headers del sistema qué APIs
# exponer. Con -std=c11 los headers solo muestran C estándar; sin estas
# macros no veríamos ni sigaction, ni getaddrinfo, ni realpath...
#   _POSIX_C_SOURCE=200809L  POSIX 2008 (sockets, pthreads, sigaction...).
#   _DEFAULT_SOURCE          glibc: añade extensiones BSD/XSI (realpath, MSG_DONTWAIT...).
#   _DARWIN_C_SOURCE         macOS: al pedir POSIX estricto, macOS OCULTA sus
#                            extensiones (TCP_NODELAY...); esto las devuelve.
# Cada macro es inofensiva en el sistema que no la conoce. Van en CPPFLAGS
# (flags del preprocesador) y se aplican a TODAS las variantes.
override CPPFLAGS := -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE $(CPPFLAGS)
# -MMD -MP: el compilador genera un .d por cada .o con los headers que
# incluye; así, tocar un .h recompila lo que lo usa.
DEPFLAGS = -MMD -MP
LDFLAGS ?=

# Las -O posteriores ganan: -O1 sustituye al -O2 de CFLAGS.
ASAN_FLAGS = -O1 -fno-omit-frame-pointer -fsanitize=address,undefined
TSAN_FLAGS = -O1 -fno-omit-frame-pointer -fsanitize=thread

SERVER_SRCS = src/main.c src/threadpool.c src/http.c src/handlers.c src/stats.c

# $(patsubst ...) convierte src/main.c -> build/release/src/main.o, etc.
REL_SERVER_OBJS  = $(patsubst %.c,build/release/%.o,$(SERVER_SRCS))
ASAN_SERVER_OBJS = $(patsubst %.c,build/asan/%.o,$(SERVER_SRCS))
TSAN_SERVER_OBJS = $(patsubst %.c,build/tsan/%.o,$(SERVER_SRCS))

.PHONY: all debug tsan test unit integration bench clean

all: bin/httpd bin/bench

debug: bin/httpd-asan bin/bench-asan bin/test_http-asan

tsan: bin/httpd-tsan bin/bench-tsan

# ---- release -------------------------------------------------------------
bin/httpd: $(REL_SERVER_OBJS)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

bin/bench: build/release/bench/bench.o
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

bin/test_http: build/release/tests/test_http.o build/release/src/http.o
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

build/release/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

# ---- ASan + UBSan --------------------------------------------------------
bin/httpd-asan: $(ASAN_SERVER_OBJS)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) $^ -o $@ $(LDFLAGS)

bin/bench-asan: build/asan/bench/bench.o
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) $^ -o $@ $(LDFLAGS)

bin/test_http-asan: build/asan/tests/test_http.o build/asan/src/http.o
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) $^ -o $@ $(LDFLAGS)

build/asan/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(ASAN_FLAGS) $(DEPFLAGS) -c $< -o $@

# ---- ThreadSanitizer -----------------------------------------------------
bin/httpd-tsan: $(TSAN_SERVER_OBJS)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(TSAN_FLAGS) $^ -o $@ $(LDFLAGS)

bin/bench-tsan: build/tsan/bench/bench.o
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(TSAN_FLAGS) $^ -o $@ $(LDFLAGS)

build/tsan/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(TSAN_FLAGS) $(DEPFLAGS) -c $< -o $@

# ---- tests y benchmarks --------------------------------------------------
unit: bin/test_http
	./bin/test_http

integration: bin/httpd
	./scripts/test.sh

test: unit integration

bench: all
	./scripts/bench.sh

clean:
	rm -rf build bin

# Incluir los .d generados (el '-' evita error si aún no existen).
ALL_OBJS = $(REL_SERVER_OBJS) $(ASAN_SERVER_OBJS) $(TSAN_SERVER_OBJS) \
           build/release/bench/bench.o build/asan/bench/bench.o build/tsan/bench/bench.o \
           build/release/tests/test_http.o build/asan/tests/test_http.o
-include $(ALL_OBJS:.o=.d)
