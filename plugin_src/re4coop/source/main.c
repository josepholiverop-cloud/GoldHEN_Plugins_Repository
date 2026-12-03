#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

#include "plugin_common.h"

attr_public const char *g_pluginName = "re4coop";
attr_public const char *g_pluginDesc = "RE4 coop - mando 2 al juego";
attr_public const char *g_pluginAuth = "re4coop";
attr_public uint32_t g_pluginVersion = 0x00000146; // 1.46

// Version en texto: sale en CADA mensaje de pantalla y en la cabecera de los logs.
// Ojo: si cambias la version, cambia tambien el numero de arriba. Nada mas.
#define RE4COOP_VER_STR "1.46"

// v1.19: MODO JUEGO. En vez de hacer el reconocimiento (que tarda minutos y pide cosas por
// pantalla), el plugin abre los mandos, engancha el mando 2 a la entrada del juego y ya esta:
// se juega. Ponlo a 0 solo si algun dia hay que volver a medir cosas.
#ifndef RE4COOP_GAME_MODE
#define RE4COOP_GAME_MODE 1
#endif

// v1.40: MODO LIMPIO. La 1.39 traia dos cosas funcionando de fondo que estorbaban al que
// solo queria medir: un hilo que buscaba a Ashley cada 8 segundos (recorriendo media memoria
// del juego, de ahi los tirones) y el enganche del mando 2 en la entrada del juego. En
// Mercenarios eso se notaba y ademas ensuciaba la prueba.
//
// Con esto a 1 el plugin NO toca el juego para nada:
//   - el mando 1 juega como siempre, el juego recibe lo que manda el mando 1,
//   - no se busca a nadie ni se recorre memoria en segundo plano (nada de tirones),
//   - la sonda solo se lanza cuando TU pulsas el combo, y solo lee,
//   - cada pulsacion empieza un archivo nuevo, sin restos de la anterior.
// Ponlo a 0 solo si algun dia quieres volver al comportamiento de la 1.39.
#ifndef RE4COOP_LIMPIO
#define RE4COOP_LIMPIO 0
#endif

// v1.41: MODO SEGURO. La 1.40 se cayo con CE-34878-0 nada mas entrar al menu, sin que el
// usuario pulsara el combo. Como no hay forma de saber desde aqui que linea fue, esta version
// quita TODO: ni hilos, ni ganchos, ni apertura de mandos, ni lectura de la memoria del juego.
// Lo unico que hace es abrir su log, escribir tres lineas y marcharse.
//
// Sirve para una sola cosa, y es la mas importante ahora: separar de quien es el fallo.
//   - si con esto el juego va bien, el fallo es del plugin y ya sabemos por donde empezar,
//   - si con esto SIGUE fallando, el fallo no es el plugin (partida guardada o consola).
// Con 0 vuelve el modo limpio de la 1.40 (gancho pasivo + hilo de la sonda).
#ifndef RE4COOP_SEGURO
#define RE4COOP_SEGURO 0
#endif

// Archivos de salida: los copias de la PS4 a la PC y me los pasas.
#ifndef RE4COOP_LOG_PATH
#define RE4COOP_LOG_PATH "/data/GoldHEN/re4coop_log.txt"      // lista de clases (al abrir el juego)
#endif
#ifndef RE4COOP_SCAN_PATH
#define RE4COOP_SCAN_PATH "/data/GoldHEN/re4coop_scan.txt"    // objetos en vivo (ya jugando)
#endif
#ifndef RE4COOP_PROBE_PATH
#define RE4COOP_PROBE_PATH "/data/GoldHEN/re4coop_probe.tmp"  // archivo auxiliar, se puede borrar
#endif
#ifndef RE4COOP_FIRST_SCAN_SECS
#define RE4COOP_FIRST_SCAN_SECS 40                            // espera antes de la primera foto (v1.15: 40 s)
#endif

// Identifica esta compilacion (fecha y hora en que GitHub la hizo).
#define BUILD_ID __DATE__ " " __TIME__

// Llamadas de bajo nivel de la PS4 (libkernel). No usan memoria dinamica ni stdio
// (fopen hacia caer el juego al arrancar). Se declaran con otro nombre de C pero
// el mismo simbolo, para no depender de que un header las declare.
extern int  re4_open(const char *path, int flags, int mode) __asm__("sceKernelOpen");
extern long re4_write(int fd, const void *buf, unsigned long nbyte) __asm__("sceKernelWrite");
extern long re4_pwrite(int fd, const void *buf, unsigned long nbyte, long offset) __asm__("sceKernelPwrite");
extern int  re4_close(int fd) __asm__("sceKernelClose");
extern int  re4_module_list(int *array, unsigned long max, unsigned long *count) __asm__("sceKernelGetModuleList");
extern int  re4_module_info(int handle, void *info) __asm__("sceKernelGetModuleInfo");
extern int  re4_thread_create(void **thread, const void *attr, void *(*entry)(void *), void *arg, const char *name) __asm__("scePthreadCreate");
extern unsigned int re4_sleep(unsigned int seconds) __asm__("sceKernelSleep");

#define RE4_O_WRONLY 0x0001
#define RE4_O_CREAT  0x0200
#define RE4_O_TRUNC  0x0400

// Informacion de un modulo (el juego es el modulo 0, "eboot.bin").
typedef struct {
    void *address;
    uint32_t size;
    int32_t prot;      // 1 = lectura, 2 = escritura, 4 = ejecucion
} Re4Segment;

typedef struct {
    unsigned long size;
    char name[256];
    Re4Segment seg[4];
    uint32_t seg_count;
    uint8_t fingerprint[20];
} Re4ModuleInfo;

// ---------------------------------------------------------------- log en archivo

static int g_fd = -1;
static unsigned long g_total = 0;
static char g_buf[8192];
static size_t g_len = 0;

// v1.21: desde que hay dos hilos escribiendo en el mismo archivo (el del mando y el de
// Ashley) hace falta un cerrojo, o las lineas se mezclan y el log queda ilegible.
static volatile int g_log_lock = 0;

static void log_flush_locked(void) {
    if (g_fd >= 0 && g_len > 0) {
        long w = re4_write(g_fd, g_buf, (unsigned long)g_len);
        if (w > 0) {
            g_total += (unsigned long)w;
        }
    }
    g_len = 0;
}

static void log_flush(void) {
    while (__sync_lock_test_and_set(&g_log_lock, 1)) {
    }
    log_flush_locked();
    __sync_lock_release(&g_log_lock);
}

static void log_open(const char *path) {
    g_len = 0;
    g_total = 0;
    g_fd = re4_open(path, RE4_O_WRONLY | RE4_O_CREAT | RE4_O_TRUNC, 0777);
}

static void log_close(void) {
    log_flush();
    if (g_fd >= 0) {
        re4_close(g_fd);
    }
    g_fd = -1;
}

static void log_raw(const char *s, size_t n) {
    if (n > sizeof(g_buf)) {
        n = sizeof(g_buf);
    }
    while (__sync_lock_test_and_set(&g_log_lock, 1)) {
    }
    if (g_len + n > sizeof(g_buf)) {
        log_flush_locked();
    }
    for (size_t i = 0; i < n; i++) {
        g_buf[g_len++] = s[i];
    }
    __sync_lock_release(&g_log_lock);
}

#define LOGF(...) \
    do { \
        char _t[400]; \
        int _n = snprintf(_t, sizeof(_t), __VA_ARGS__); \
        if (_n > 0) { \
            if ((size_t)_n >= sizeof(_t)) { \
                _n = (int)sizeof(_t) - 1; \
            } \
            log_raw(_t, (size_t)_n); \
        } \
    } while (0)

// Mensajes numerados en pantalla: el ultimo numero que veas es hasta donde llego.
static void notify_step(int step, const char *text) {
    char msg[200] = {0};
    snprintf(msg, sizeof(msg), "re4coop v" RE4COOP_VER_STR " #%d: %s", step, text);
    NotifyStatic(TEX_ICON_SYSTEM, msg);
}

// ---------------------------------------------------------------- datos del escaneo

#define MAX_NAMES 4096
#define MAX_CEN   3072
#define MAX_REFS  3

typedef struct { uintptr_t addr; int len; } NameEnt;      // texto del nombre de clase
typedef struct { uintptr_t addr; int name; } TinfoEnt;    // typeinfo -> indice del nombre

// Una "vtable" = tabla de funciones virtuales de una clase. Cada objeto de esa clase
// guarda en su primer campo la direccion de su vtable.
typedef struct {
    uintptr_t addr;           // direccion de la vtable (la que guardan los objetos)
    int nf;                   // cuantas funciones seguidas apuntan al codigo del juego
    int name;                 // indice en g_names, o -1 si el juego no trae el nombre
    uint64_t f[4];            // primeras funciones
    int nrefs;
    uintptr_t refs[MAX_REFS]; // sitios del codigo que la usan (constructores probables)
} CenEnt;

static NameEnt g_names[MAX_NAMES];
static int g_nnames;
static TinfoEnt g_ti[MAX_NAMES];
static int g_nti;
static CenEnt g_cen[MAX_CEN];
static int g_ncen;

typedef struct { const unsigned char *p; size_t n; int prot; } Seg;
static Seg g_seg[4];          // segmentos legibles del juego, ordenados por direccion
static int g_nseg;
static uintptr_t g_base;      // direccion del primer segmento (normalmente 0x400000)
static uintptr_t g_code_lo;   // rango de codigo (segmentos ejecutables)
static uintptr_t g_code_hi;

// ---------------------------------------------------------------- utilidades

static int re4_is_digit(unsigned char c) {
    return c >= '0' && c <= '9';
}

static int re4_is_ident(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static int re4_contains(const char *s, const char *needle) {
    for (; *s != 0; s++) {
        const char *a = s;
        const char *b = needle;
        while (*a != 0 && *b != 0 && *a == *b) {
            a++;
            b++;
        }
        if (*b == 0) {
            return 1;
        }
    }
    return 0;
}

static uint64_t re4_rd64(const unsigned char *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) {
        v = (v << 8) | p[i];
    }
    return v;
}

static int32_t re4_rd32(const unsigned char *p) {
    uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    return (int32_t)v;
}

static int re4_in_code(uint64_t v) {
    return v >= g_code_lo && v < g_code_hi;
}

static int re4_in_code(uint64_t v);
static int re4_in_module(uint64_t v);

// Devuelve a donde apunta un "lea rXX,[rip+desplazamiento]" (bytes 48/4c 8d .. dd dd dd dd).
// La cuenta se hace sobre la direccion REAL de la instruccion. Ese fue el fallo de la 1.36: se
// sumaba el desplazamiento sobre la base del juego, y el resultado caia en el codigo del propio
// ejecutable en vez de en los datos. Al pasarselo a una funcion del juego que hace [rdi+0x10]
// con lo que le dan, el juego se cae sin remedio.
static uintptr_t re4_lea_target(uintptr_t insn) {
    const unsigned char *p;
    int32_t d;
    if (!re4_in_module((uint64_t)insn) || !re4_in_code((uint64_t)insn)) {
        return 0;
    }
    p = (const unsigned char *)insn;
    if ((p[0] != 0x48 && p[0] != 0x4c) || p[1] != 0x8d) {
        return 0;
    }
    d = re4_rd32(p + 3);
    return (uintptr_t)((int64_t)insn + 7 + (int64_t)d);
}

static int re4_in_module(uint64_t v) {
    for (int s = 0; s < g_nseg; s++) {
        uint64_t lo = (uint64_t)(uintptr_t)g_seg[s].p;
        if (v >= lo && v < lo + g_seg[s].n) {
            return 1;
        }
    }
    return 0;
}

// Un float se escribe sin usar printf de coma flotante (algunos libc de PS4 no lo traen).
static float re4_bits_to_float(uint32_t b) {
    union { uint32_t u; float f; } x;
    x.u = b;
    return x.f;
}

static void re4_log_float(const char *label, float f) {
    if (!(f > -1000000.0f && f < 1000000.0f)) {
        LOGF(" %s=?", label);
        return;
    }
    int neg = (f < 0.0f);
    float af = neg ? -f : f;
    int v = (int)(af * 100.0f + 0.5f);
    LOGF(" %s=%s%d.%02d", label, neg ? "-" : "", v / 100, v % 100);
}

// Nombre "mangleado" de clase, como 7cPlayer o N3mtl7CObjectE.
// Devuelve su largo (sin el NUL final) si es valido, o 0 si no lo es.
static size_t re4_parse_mangled(const unsigned char *p, size_t avail) {
    size_t i = 0;
    int nested = 0;
    int segs = 0;

    if (avail < 4) {
        return 0;
    }
    if (p[0] == 'N') {
        nested = 1;
        i = 1;
    }
    for (;;) {
        size_t num = 0;
        size_t digits = 0;
        while (i < avail && re4_is_digit(p[i]) && digits < 4) {
            num = num * 10 + (size_t)(p[i] - '0');
            i++;
            digits++;
        }
        if (digits == 0 || num == 0 || num > 100) {
            return 0;
        }
        if (i + num >= avail) {
            return 0;
        }
        if (re4_is_digit(p[i])) {
            return 0;
        }
        for (size_t k = 0; k < num; k++) {
            if (!re4_is_ident(p[i + k])) {
                return 0;
            }
        }
        i += num;
        segs++;
        if (!nested) {
            break;
        }
        if (p[i] == 'E') {
            i++;
            break;
        }
        if (segs > 8) {
            return 0;
        }
    }
    if (i >= avail || p[i] != 0) {
        return 0;
    }
    return i;
}

static int re4_find_name(uintptr_t v) {
    int lo = 0;
    int hi = g_nnames - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (g_names[mid].addr == v) {
            return mid;
        }
        if (g_names[mid].addr < v) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return -1;
}

static int re4_find_ti(uintptr_t v) {
    int lo = 0;
    int hi = g_nti - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (g_ti[mid].addr == v) {
            return mid;
        }
        if (g_ti[mid].addr < v) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return -1;
}

static int re4_find_cen(uint64_t v) {
    int lo = 0;
    int hi = g_ncen - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (g_cen[mid].addr == v) {
            return mid;
        }
        if (g_cen[mid].addr < v) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return -1;
}

static const char *re4_cen_name(int ci) {
    if (g_cen[ci].name >= 0) {
        return (const char *)g_names[g_cen[ci].name].addr;
    }
    return "?";
}

// ---------------------------------------------------------------- escaneo estatico (al abrir el juego)

// Paso 1: nombres de clase (texto) dentro del juego.
static void re4_collect_names(void) {
    g_nnames = 0;
    for (int s = 0; s < g_nseg; s++) {
        const unsigned char *b = g_seg[s].p;
        size_t n = g_seg[s].n;
        for (size_t off = 1; off + 4 <= n; off++) {
            unsigned char c = b[off];
            if (b[off - 1] != 0) {
                continue;
            }
            if (!(re4_is_digit(c) || c == 'N')) {
                continue;
            }
            size_t avail = n - off;
            if (avail > 140) {
                avail = 140;
            }
            size_t len = re4_parse_mangled(b + off, avail);
            if (len == 0) {
                continue;
            }
            if (g_nnames >= MAX_NAMES) {
                return;
            }
            g_names[g_nnames].addr = (uintptr_t)(b + off);
            g_names[g_nnames].len = (int)len;
            g_nnames++;
            off += len;
        }
    }
}

// Paso 2: "typeinfo" = estructura que apunta al nombre de la clase (puntero en el offset 8).
static void re4_collect_typeinfos(void) {
    g_nti = 0;
    if (g_nnames == 0) {
        return;
    }
    uintptr_t lo = g_names[0].addr;
    uintptr_t hi = g_names[g_nnames - 1].addr;
    for (int s = 0; s < g_nseg; s++) {
        const unsigned char *b = g_seg[s].p;
        size_t n = g_seg[s].n;
        for (size_t off = 8; off + 8 <= n; off += 8) {
            uint64_t v = re4_rd64(b + off);
            if (v < lo || v > hi) {
                continue;
            }
            int idx = re4_find_name((uintptr_t)v);
            if (idx < 0) {
                continue;
            }
            if (re4_rd64(b + off - 8) == 0) {
                continue;
            }
            if (g_nti >= MAX_NAMES) {
                return;
            }
            g_ti[g_nti].addr = (uintptr_t)(b + off - 8);
            g_ti[g_nti].name = idx;
            g_nti++;
        }
    }
}

// Paso 3: censo de TODAS las vtables, tengan nombre o no. Una vtable es una tira de
// punteros al codigo del juego, precedida de [offset_to_top = 0] y [typeinfo o 0].
static void re4_collect_census(void) {
    g_ncen = 0;
    for (int s = 0; s < g_nseg; s++) {
        if (g_seg[s].prot & 4) {
            continue;   // el codigo no guarda vtables
        }
        const unsigned char *b = g_seg[s].p;
        size_t n = g_seg[s].n;
        for (size_t off = 16; off + 16 <= n; off += 8) {
            uint64_t f0 = re4_rd64(b + off);
            if (!re4_in_code(f0)) {
                continue;
            }
            uint64_t f1 = re4_rd64(b + off + 8);
            if (!re4_in_code(f1)) {
                continue;
            }
            uint64_t prev = re4_rd64(b + off - 8);
            if (re4_in_code(prev)) {
                continue;   // no es el inicio de la tira
            }
            uint64_t ott = re4_rd64(b + off - 16);
            if (!(ott == 0 || ((int64_t)ott < 0 && (int64_t)ott > -0x10000))) {
                continue;
            }
            if (prev != 0 && !re4_in_module(prev)) {
                continue;
            }
            int nf = 0;
            while (nf < 256 && off + (size_t)(nf + 1) * 8 <= n && re4_in_code(re4_rd64(b + off + (size_t)nf * 8))) {
                nf++;
            }
            if (g_ncen >= MAX_CEN) {
                return;
            }
            CenEnt *c = &g_cen[g_ncen++];
            c->addr = (uintptr_t)(b + off);
            c->nf = nf;
            c->name = -1;
            int ti = re4_find_ti((uintptr_t)prev);
            if (ti >= 0) {
                c->name = g_ti[ti].name;
            }
            for (int k = 0; k < 4; k++) {
                c->f[k] = (k < nf) ? re4_rd64(b + off + (size_t)k * 8) : 0;
            }
            c->nrefs = 0;
        }
    }
}

// Paso 4: en el codigo, buscar instrucciones "lea reg, [rip+X]" que apuntan a una vtable.
// Quien guarda una vtable en un objeto casi siempre es su constructor.
static void re4_find_code_refs(void) {
    if (g_ncen == 0) {
        return;
    }
    for (int s = 0; s < g_nseg; s++) {
        if (!(g_seg[s].prot & 4)) {
            continue;
        }
        const unsigned char *b = g_seg[s].p;
        size_t n = g_seg[s].n;
        for (size_t off = 0; off + 7 <= n; off++) {
            if ((b[off] != 0x48 && b[off] != 0x4C) || b[off + 1] != 0x8D || (b[off + 2] & 0xC7) != 0x05) {
                continue;
            }
            uintptr_t target = (uintptr_t)(b + off + 7) + (intptr_t)re4_rd32(b + off + 3);
            int ci = re4_find_cen(target);
            if (ci < 0) {
                ci = re4_find_cen(target + 16);   // a veces apuntan al inicio del bloque (vtable - 16)
            }
            if (ci >= 0 && g_cen[ci].nrefs < MAX_REFS) {
                g_cen[ci].refs[g_cen[ci].nrefs++] = (uintptr_t)(b + off);
            }
        }
    }
}

// Segmentos legibles del juego, ordenados por direccion.
static int re4_load_segments(const Re4ModuleInfo *mi) {
    g_nseg = 0;
    g_code_lo = (uintptr_t)-1;
    g_code_hi = 0;
    g_base = 0;
    for (uint32_t i = 0; i < mi->seg_count && i < 4; i++) {
        if (mi->seg[i].address == NULL || mi->seg[i].size == 0 || !(mi->seg[i].prot & 1)) {
            continue;
        }
        g_seg[g_nseg].p = (const unsigned char *)mi->seg[i].address;
        g_seg[g_nseg].n = (size_t)mi->seg[i].size;
        g_seg[g_nseg].prot = mi->seg[i].prot;
        g_nseg++;
    }
    for (int a = 0; a < g_nseg; a++) {
        for (int b = a + 1; b < g_nseg; b++) {
            if (g_seg[b].p < g_seg[a].p) {
                Seg t = g_seg[a];
                g_seg[a] = g_seg[b];
                g_seg[b] = t;
            }
        }
    }
    for (int a = 0; a < g_nseg; a++) {
        if (a == 0) {
            g_base = (uintptr_t)g_seg[a].p;
        }
        if (g_seg[a].prot & 4) {
            uintptr_t lo = (uintptr_t)g_seg[a].p;
            uintptr_t hi = lo + g_seg[a].n;
            if (lo < g_code_lo) {
                g_code_lo = lo;
            }
            if (hi > g_code_hi) {
                g_code_hi = hi;
            }
        }
    }
    return g_nseg;
}

// ---------------------------------------------------------------- sonda del constructor (v1.34)
//
// PARA QUE SIRVE ESTO. El objetivo es meter al Krauser de Mercenarios en el prologo, al lado
// de Leon. Con escribir la posicion a mano no se consigue: se desliza sin animaciones porque
// el juego no lo esta moviendo el, solo le cambiamos el sitio. Para que tenga animaciones de
// verdad, el objeto tiene que crearlo EL JUEGO.
//
// Afortunadamente el escaneo estatico ya sabe donde esta el codigo que fabrica a cada
// personaje: es la instruccion que carga la vtable de esa clase (cPlKlauser, cPlAshley,
// cPlAda, cPlWesker...) en un registro, justo antes de llamar al constructor. En este log
// esas direcciones ya salian como "codigo que la usa".
//
// Esta sonda vuelca los bytes de alrededor de ese sitio y resuelve las llamadas relativas
// (0xE8 = call) que encuentra: en el log sale ya el destino de la llamada, que es la funcion
// con la que el juego crea ese personaje. Con ese destino se puede pedir un Krauser de
// verdad, con su esqueleto y sus animaciones, sin adivinar nada.
#define RE4_PROBE_NAMES  14
#define RE4_PROBE_BEFORE 64
#define RE4_PROBE_AFTER  112

typedef struct { const char *name; uintptr_t vt; } ProbeEnt;

// Las vtables salen del reconocimiento de esta misma version del juego (CUSA04885 v01.01).
// Si alguna no apareciera, se busca por nombre de clase como respaldo.
static const ProbeEnt g_probe[RE4_PROBE_NAMES] = {
    { "cPlKlauser",  0xd28410 },
    { "cPlLeon",     0xd28500 },
    { "cPlAshley",   0xd28140 },
    { "cPlAda",      0xd28050 },
    { "cPlWesker",   0xd2a8d0 },
    { "cPl0e",       0xd27cd8 },
    { "cPl0f",       0xd27da8 },
    { "cSubAshley",  0xd27ef0 },
    { "cSubAda",     0xd27fa0 },
    { "cSubLuis",    0xd285f0 },
    { "cSubChar",    0xd28800 },
    { "cSubSubLeon", 0xd28a70 },
    { "cSubWep",     0xd27620 },
    { "cEm10",       0xd20de0 }
};

static void re4_probe_one(const char *label, uintptr_t site) {
    uintptr_t lo = site - RE4_PROBE_BEFORE;
    uintptr_t hi = site + RE4_PROBE_AFTER;
    LOGF("\n   %s: el codigo que carga su vtable esta en +0x%llx\n", label,
         (unsigned long long)(site - g_base));
    if (!re4_in_code(lo) || !re4_in_code(hi)) {
        LOGF("      (fuera del codigo del juego: no se vuelca)\n");
        return;
    }
    for (uintptr_t a = lo; a < hi; a += 16) {
        LOGF("      %+5ld:", (long)(a - site));
        for (int k = 0; k < 16; k++) {
            LOGF(" %02x", (unsigned int)*(const unsigned char *)(a + (uintptr_t)k));
        }
        LOGF("\n");
    }
    // Las llamadas que hay alrededor, ya resueltas.
    for (uintptr_t a = lo; a + 5 < hi; a++) {
        const unsigned char *p = (const unsigned char *)a;
        if (p[0] == 0xE8) {
            int32_t rel = re4_rd32(p + 1);
            uintptr_t t = (uintptr_t)((int64_t)a + 5 + (int64_t)rel);
            LOGF("      llamada (0xE8) desde %+ld -> +0x%llx\n", (long)(a - site),
                 (unsigned long long)(t - g_base));
        } else if (p[0] == 0xFF && p[1] == 0x15) {
            // call [rip+desplazamiento]: se lee el puntero de la tabla, si esta a la vista.
            int32_t rel = re4_rd32(p + 2);
            uintptr_t slot = (uintptr_t)((int64_t)a + 6 + (int64_t)rel);
            if (re4_in_module(slot) && re4_in_code((uint64_t)a + 6)) {
                uint64_t v = re4_rd64((const unsigned char *)slot);
                LOGF("      llamada indirecta (0xFF15) desde %+ld -> +0x%llx\n",
                     (long)(a - site), (unsigned long long)((uintptr_t)v - g_base));
            }
        }
    }
}

static void re4_probe_ctor_sites(void) {
    if (g_ncen == 0) {
        return;
    }
    LOGF("\n== SONDA v" RE4COOP_VER_STR ": como fabrica el juego a cada personaje ==\n");
    LOGF("   Se vuelca el codigo de alrededor del sitio que carga la vtable de la clase. Las\n");
    LOGF("   lineas \"llamada\" son los destinos ya calculados: ahi esta el creador.\n");
    for (int pi = 0; pi < RE4_PROBE_NAMES; pi++) {
        int ci = -1;
        for (int i = 0; i < g_ncen; i++) {
            if (g_cen[i].addr == g_probe[pi].vt) {
                ci = i;
                break;
            }
        }
        if (ci < 0) {
            for (int i = 0; i < g_ncen && ci < 0; i++) {
                if (g_cen[i].name >= 0 &&
                    re4_contains((const char *)g_names[g_cen[i].name].addr, g_probe[pi].name)) {
                    ci = i;
                }
            }
        }
        if (ci < 0 || g_cen[ci].nrefs == 0) {
            LOGF("\n   %s: no encontrada, o el juego no la usa desde el codigo\n", g_probe[pi].name);
            continue;
        }
        re4_probe_one(g_probe[pi].name, g_cen[ci].refs[0]);
        log_flush();
    }
}

// ---- v1.35: QUIEN LLAMA AL CREADOR ----
//
// La sonda de la 1.34 dio el CONSTRUCTOR de cada personaje, y al leer sus bytes salio una cosa
// muy buena: solo quiere UNA cosa, en rdi (el primer registro de argumentos): la direccion del
// trozo de memoria donde va el objeto. No pide ancho, ni alto, ni numero de personaje: el
// constructor rellena ese bloque, le pone su tabla de clase y ya esta.
//
// Lo que falta es saber QUIEN le da ese bloque: el sitio del juego que llama al constructor.
// Ese sitio es el "fabricante" del personaje, y ahi se ve de donde saca la memoria (que funcion
// reserva) y como elige la clase. Para eso esta este rastreo: se recorre TODO el codigo del
// juego buscando llamadas (0xE8 = call relativo) y saltos (0xE9) cuyo destino sea el
// constructor de Krauser. Donde aparezcan, se vuelcan los bytes de alrededor con las llamadas
// ya resueltas, y ahi esta el que reserva la memoria.
//
// Direccion del constructor de cPlKlauser en esta version del juego (CUSA04885 v01.01):
// el sitio que carga su vtable es +0x37064f y la funcion empieza justo antes, con el
// clasico "55 48 89 e5" (push rbp / mov rbp,rsp).
#define RE4_KLAUSER_CTOR  0x000370640ULL
// v1.37: el fabricante y la tabla de clases, ya bien leidos (ver re4_registry_report).
#define RE4_KLAUSER_SPAWN   0x0003718a0ULL   // la funcion del juego que PIDE el personaje
#define RE4_KLAUSER_WRAPPER 0x0003718beULL   // un punto dentro de ella (empieza el "test")
#define RE4_KLAUSER_FACTORY 0x0002ffd70ULL   // recorre la tabla de clases y fabrica el objeto
#define RE4_KLAUSER_ATTACH  0x0002ffe60ULL   // engancha el objeto nuevo al que lo pidio
#define RE4_KLAUSER_PREP    0x000301a40ULL   // lo que hace el juego antes de pedirlo
#define RE4_REG_LEA         0x0003718d2ULL   // el "lea rdi,[tabla]" que hay antes del fabricante
#define RE4_CTOR_MGR_LEA    0x000370670ULL   // el "lea r14,[gestor]" del propio constructor
#define RE4_CALLERS_MAX   6
#define RE4_CALLER_BEFORE 96
#define RE4_CALLER_AFTER  48

static void re4_dump_window(uintptr_t lo, uintptr_t hi, uintptr_t ref) {
    for (uintptr_t a = lo; a < hi; a += 16) {
        LOGF("      %+6ld:", (long)(a - ref));
        for (int k = 0; k < 16; k++) {
            LOGF(" %02x", (unsigned int)*(const unsigned char *)(a + (uintptr_t)k));
        }
        LOGF("\n");
    }
    for (uintptr_t a = lo; a + 5 < hi; a++) {
        const unsigned char *p = (const unsigned char *)a;
        if (p[0] != 0xE8 && p[0] != 0xE9) {
            continue;
        }
        int32_t rel = re4_rd32(p + 1);
        uintptr_t t = (uintptr_t)((int64_t)a + 5 + (int64_t)rel);
        LOGF("      %s desde %+ld -> +0x%llx\n", p[0] == 0xE8 ? "llamada" : "salto",
             (long)(a - ref), (unsigned long long)(t - g_base));
    }
}

static void re4_scan_callers(uintptr_t target_off, const char *label) {
    uintptr_t target = g_base + target_off;
    LOGF("\n== QUIEN LLAMA AL CREADOR de %s (+0x%llx) ==\n", label,
         (unsigned long long)target_off);
    LOGF("   Aqui se ve el fabricante: el que reserva la memoria y elige la clase.\n");
    int found = 0;
    for (uintptr_t a = g_code_lo; a + 5 < g_code_hi; a++) {
        const unsigned char *p = (const unsigned char *)a;
        if (p[0] != 0xE8 && p[0] != 0xE9) {
            continue;
        }
        int32_t rel = re4_rd32(p + 1);
        uintptr_t t = (uintptr_t)((int64_t)a + 5 + (int64_t)rel);
        if (t != target) {
            continue;
        }
        found++;
        if (found > RE4_CALLERS_MAX) {
            continue;
        }
        LOGF("   %s al creador desde +0x%llx\n", p[0] == 0xE8 ? "llamada" : "salto",
             (unsigned long long)(a - g_base));
        uintptr_t lo = (a > g_code_lo + RE4_CALLER_BEFORE) ? a - RE4_CALLER_BEFORE : g_code_lo;
        uintptr_t hi = (a + RE4_CALLER_AFTER < g_code_hi) ? a + RE4_CALLER_AFTER : g_code_hi;
        re4_dump_window(lo, hi, a);
        log_flush();
    }
    LOGF("   total: %d sitio(s) que llaman al creador de %s\n", found, label);
    if (found == 0) {
        LOGF("   (ninguno directo: puede llamarse a traves de la tabla de la clase)\n");
    }
}

// ---- v1.36: EL FABRICANTE ----
//
// El rastreo de la 1.35 encontro UN solo sitio que llega al constructor de cPlKlauser, y al
// leer sus bytes ya se ve el camino entero. La funcion que pide el personaje esta en
// +0x3718be y hace esto, en este orden:
//
//      mov rdi,rbx                     ; el que pide (un gestor del juego)
//      call +0x301a40                  ; 1) lo prepara
//      mov rax,[rbx+0x920]
//      lea rdi,[tabla de clases]       ; 2) NO es un texto: es la TABLA DE CLASES del juego
//                                      ;    (vive en +0xa8f6f8; ver la 1.37)
//      mov rsi,r15
//      mov rdx,r14
//      call +0x2ffd70                  ;    recorre la tabla y fabrica el objeto (en rax)
//      test rax,rax / jz salir         ; 3) si no devolvio nada, se va sin hacer nada
//      mov rdi,rbx / mov rsi,rax
//      jmp +0x2ffe60                   ; 4) y engancha el objeto nuevo al que lo pidio
//
// La 1.36 supuso que eso era el TEXTO de la clase y le paso una direccion calculada a mano. La
// cuenta estaba mal (hay que sumar el desplazamiento sobre la direccion REAL de la instruccion,
// no sobre la base del juego), asi que le paso una direccion de CODIGO. Como el fabricante hace
// [rdi+0x10] con lo que le dan, ahi se acabo: CE-34878-0. Con la cuenta bien, lo que recibe es la
// tabla de clases del juego, que es lo que de verdad hay que leer.
//
// Esta funcion solo escribe en el log: la tabla, el codigo del fabricante y el del constructor.
// No toca nada del juego.
static int re4_safe_str(uintptr_t a, char *out, int max) {
    if (!re4_in_module(a)) {
        out[0] = 0;
        return 0;
    }
    int i = 0;
    for (; i < max - 1; i++) {
        unsigned char c = *(const unsigned char *)(a + (uintptr_t)i);
        if (c == 0) {
            break;
        }
        if (c < 32 || c > 126) {
            out[0] = 0;
            return 0;
        }
        out[i] = (char)c;
    }
    out[i] = 0;
    return 1;
}

static void re4_factory_report(void) {
    uintptr_t reg = re4_lea_target(g_base + RE4_REG_LEA);
    LOGF("\n== FABRICANTE v1.37: la tabla de datos que recibe (+0x%llx) ==\n",
         (unsigned long long)RE4_KLAUSER_FACTORY);
    LOGF("   ojo: lo que le da el juego no es un texto, es una TABLA (y esa fue la caida de la\n");
    LOGF("   v1.36: el lea se sumo sobre la base del juego en vez de sobre su propia direccion).\n");
    LOGF("   el lea de +0x%llx apunta a 0x%llx (+0x%llx desde la base)\n",
         (unsigned long long)RE4_REG_LEA, (unsigned long long)reg,
         (unsigned long long)(reg ? (uint64_t)(reg - g_base) : (uint64_t)0));
    LOGF("   el fabricante recibe la tabla en rdi y dos datos mas en rsi/rdx. Codigo:\n");
    re4_dump_window(g_base + RE4_KLAUSER_FACTORY, g_base + RE4_KLAUSER_FACTORY + 0xc0,
                    g_base + RE4_KLAUSER_FACTORY);
    log_flush();
    LOGF("   quien se lo pide (+0x%llx):\n", (unsigned long long)RE4_KLAUSER_WRAPPER);
    re4_dump_window(g_base + 0x371840, g_base + 0x371930, g_base + RE4_KLAUSER_WRAPPER);
    log_flush();
    LOGF("   el constructor (+0x%llx), por si hay que usarlo a mano:\n",
         (unsigned long long)RE4_KLAUSER_CTOR);
    re4_dump_window(g_base + RE4_KLAUSER_CTOR, g_base + RE4_KLAUSER_CTOR + 0x120,
                    g_base + RE4_KLAUSER_CTOR);
    LOGF("   (con esto se ve que hace el constructor y por que se cayo con memoria del plugin)\n");
}

static void re4_write_static_report(void) {
    int named = 0;
    for (int i = 0; i < g_ncen; i++) {
        if (g_cen[i].name >= 0) {
            named++;
        }
    }
    LOGF("== resumen ==\nnombres=%d typeinfos=%d vtables=%d (con nombre=%d, sin nombre=%d)\n",
         g_nnames, g_nti, g_ncen, named, g_ncen - named);
    LOGF("(funciones y codigo = desplazamiento desde la base 0x%llx)\n", (unsigned long long)g_base);

    LOGF("== vtables SIN nombre: vtable | n | f0 f1 f2 f3 | codigo que la usa ==\n");
    for (int i = 0; i < g_ncen; i++) {
        const CenEnt *c = &g_cen[i];
        if (c->name >= 0) {
            continue;
        }
        LOGF("0x%llx | %d |", (unsigned long long)c->addr, c->nf);
        for (int k = 0; k < 4 && k < c->nf; k++) {
            LOGF(" +0x%llx", (unsigned long long)(c->f[k] - g_base));
        }
        LOGF(" |");
        for (int k = 0; k < c->nrefs; k++) {
            LOGF(" +0x%llx", (unsigned long long)(c->refs[k] - g_base));
        }
        LOGF("\n");
    }

    LOGF("== vtables CON nombre: nombre | vtable | n | codigo que la usa ==\n");
    for (int i = 0; i < g_ncen; i++) {
        const CenEnt *c = &g_cen[i];
        if (c->name < 0) {
            continue;
        }
        LOGF("%s | 0x%llx | %d |", re4_cen_name(i), (unsigned long long)c->addr, c->nf);
        for (int k = 0; k < c->nrefs; k++) {
            LOGF(" +0x%llx", (unsigned long long)(c->refs[k] - g_base));
        }
        LOGF("\n");
    }

    // v1.34: la sonda. Va al final para que el log siga teniendo arriba lo de siempre.
    re4_probe_ctor_sites();
    // v1.35: y quien llama al creador de Krauser (el que le da la memoria).
    re4_scan_callers(RE4_KLAUSER_CTOR, "cPlKlauser");
    // v1.36: y el fabricante entero, ya desmontado.
    re4_factory_report();
    log_flush();
}

// ---------------------------------------------------------------- escaneo en vivo (ya jugando)

static int g_probe_fd = -1;

// Comprueba sin riesgo de que se caiga el juego si se pueden leer n bytes en esa direccion:
// el sistema intenta copiarlos a un archivo y avisa con un error si no estan mapeados.
static int re4_readable(uint64_t addr, size_t n) {
    if (g_probe_fd < 0) {
        return 0;
    }
    long w = re4_pwrite(g_probe_fd, (const void *)(uintptr_t)addr, (unsigned long)n, 0);
    return w == (long)n;
}

// ---- deteccion por movimiento: quien se mueve cuando tu te mueves, ese es Leon ----
//
// No hace falta saber como se llama la clase. Se guarda una foto de los primeros bytes
// de cada objeto vivo, se te pide que camines, y se compara: los objetos que cambiaron
// son los que se mueven (Leon, su camara, los enemigos cercanos). Con una segunda fase
// (girar la camara sin caminar) se separa la camara del personaje.

#define DET_MAX        640
#define DET_BYTES      0x100
#define DET_WORDS      (DET_BYTES / 8)
#define DET_MAX_PRINT  64      // objetos distintos que se detallan en el archivo
#define DET_WORDS_PRINT 12     // palabras (8 bytes) que se detallan por objeto

typedef struct {
    uintptr_t slot;   // direccion global que guarda el puntero al objeto
    uintptr_t obj;    // el objeto
    uintptr_t vt;     // su vtable
    int name;         // indice en g_names, o -1
    int nf;
} DetEnt;

static DetEnt g_det[DET_MAX];
static int g_ndet;
static unsigned char g_img[DET_MAX * DET_BYTES];

// ---------------------------------------------------------------- Leon, ya localizado
//
// Datos de la prueba de la v1.05: entre las clases SIN nombre del juego hay exactamente
// UNA con 23 funciones virtuales, y 23 es justo lo que tienen cPlAda, cPlAshley,
// cPlKlauser y cPlWesker. Esa es Leon (vtable 0xd28500 en esta version del juego).
// Dos globales apuntan al mismo objeto: 0xd58ee0 y 0xea5b10.

static uint32_t re4_float_to_bits(float f) {
    union { uint32_t u; float f; } x;
    x.f = f;
    return x.u;
}

static int re4_find_leon(void) {
    for (int i = 0; i < g_ndet; i++) {
        const DetEnt *d = &g_det[i];
        if (d->name >= 0 || d->nf != 23) {
            continue;
        }
        if (!re4_readable((uint64_t)d->obj, DET_BYTES)) {
            continue;
        }
        uint64_t own = re4_rd64((const unsigned char *)(uintptr_t)d->obj);
        if (own == (uint64_t)d->vt) {
            return i;
        }
    }
    return -1;
}

// La camara: sin nombre y con 3 funciones (22CameraAttachedToMotion tiene 3 tambien,
// pero esa si trae nombre).
static int re4_find_cam(void) {
    for (int i = 0; i < g_ndet; i++) {
        const DetEnt *d = &g_det[i];
        if (d->name >= 0 || d->nf != 3) {
            continue;
        }
        if (re4_readable((uint64_t)d->obj, DET_BYTES)) {
            return i;
        }
    }
    return -1;
}

// Vuelca los 0x100 bytes del objeto palabra a palabra, para deducir el formato.
static void re4_dump_full(uintptr_t obj, const char *label) {
    LOGF("\n== %s  obj=0x%llx ==\n", label, (unsigned long long)obj);
    for (int w = 0; w < DET_WORDS; w++) {
        uint64_t v = re4_rd64((const unsigned char *)(uintptr_t)(obj + (uintptr_t)w * 8));
        LOGF("   +%03x %016llx", w * 8, (unsigned long long)v);
        re4_log_float("l", re4_bits_to_float((uint32_t)v));
        re4_log_float("h", re4_bits_to_float((uint32_t)(v >> 32)));
        LOGF("\n");
    }
}

// Cual de los campos que cambiaron al caminar tiene mas pinta de coordenada.
typedef struct {
    int off;      // byte dentro del objeto (-1 si no hay candidato)
    int valid;
    float before;
    float after;
    float delta;
} BestMove;

static BestMove re4_leon_moved(uintptr_t obj, const unsigned char *img, BestMove *second) {
    BestMove best;
    best.off = -1;
    best.valid = 0;
    best.before = 0.0f;
    best.after = 0.0f;
    best.delta = 0.0f;
    float bestabs = 0.0f;

    // El segundo mejor, para probar tambien la otra componente horizontal.
    second->off = -1;
    second->valid = 0;
    second->before = 0.0f;
    second->after = 0.0f;
    second->delta = 0.0f;
    float secondabs = 0.0f;

    LOGF("\n== LEON: campos que cambiaron al caminar (mitad por mitad) ==\n");
    for (int w = 0; w < DET_WORDS; w++) {
        uint64_t a = re4_rd64(img + (size_t)w * 8);
        uint64_t c = re4_rd64((const unsigned char *)(uintptr_t)(obj + (uintptr_t)w * 8));
        if (a == c) {
            continue;
        }
        for (int half = 0; half < 2; half++) {
            uint32_t ab = half ? (uint32_t)(a >> 32) : (uint32_t)a;
            uint32_t cb = half ? (uint32_t)(c >> 32) : (uint32_t)c;
            float af = re4_bits_to_float(ab);
            float cf = re4_bits_to_float(cb);
            float d = cf - af;
            LOGF("   +%03x%s %08x -> %08x", w * 8 + half * 4, half ? "H" : "L",
                 (unsigned int)ab, (unsigned int)cb);
            re4_log_float("antes", af);
            re4_log_float("ahora", cf);
            re4_log_float("dif", d);
            LOGF("\n");
            if (!(af > -100000.0f && af < 100000.0f)) {
                continue;   // infinito, NaN o basura
            }
            if (!(cf > -100000.0f && cf < 100000.0f)) {
                continue;
            }
            float ad = d < 0.0f ? -d : d;
            // Una coordenada vale cientos o miles y se movio bastante. Un angulo
            // (seno/coseno) esta entre -7 y 7 y casi no cambia al caminar recto.
            if (!(af > 50.0f || af < -50.0f) || ad < 5.0f) {
                continue;
            }
            // El mismo valor suele estar copiado en varios sitios del objeto: se
            // guarda una sola vez para no probar dos veces la misma coordenada.
            uint32_t cb_bits = re4_float_to_bits(cf);
            if (best.valid && re4_float_to_bits(best.after) == cb_bits) {
                continue;
            }
            if (second->valid && re4_float_to_bits(second->after) == cb_bits) {
                continue;
            }
            BestMove cand;
            cand.off = w * 8 + half * 4;
            cand.valid = 1;
            cand.before = af;
            cand.after = cf;
            cand.delta = d;
            if (!best.valid || ad > bestabs) {
                if (best.valid) {
                    *second = best;
                    secondabs = bestabs;
                }
                best = cand;
                bestabs = ad;
            } else if (!second->valid || ad > secondabs) {
                *second = cand;
                secondabs = ad;
            }
        }
    }
    return best;
}

// Suma delta a todos los campos del objeto que valgan exactamente match_bits (la
// posicion suele estar copiada en varios sitios), y guarda lo original para deshacerlo.
#define PAT_MAX 16
typedef struct { int off; uint32_t bits; } PatEnt;
static PatEnt g_pat[PAT_MAX];
static int g_pat_n;

static int re4_patch_delta(uintptr_t obj, uint32_t match_bits, float delta) {
    int hits = 0;
    g_pat_n = 0;
    for (int w = 0; w < DET_WORDS; w++) {
        uintptr_t a = obj + (uintptr_t)w * 8;
        uint64_t v = re4_rd64((const unsigned char *)(uintptr_t)a);
        int dirty = 0;
        for (int half = 0; half < 2; half++) {
            uint32_t b = half ? (uint32_t)(v >> 32) : (uint32_t)v;
            if (b != match_bits || g_pat_n >= PAT_MAX) {
                continue;
            }
            uint32_t nb = re4_float_to_bits(re4_bits_to_float(b) + delta);
            g_pat[g_pat_n].off = w * 8 + half * 4;
            g_pat[g_pat_n].bits = b;
            g_pat_n++;
            hits++;
            if (half) {
                v = (v & 0x00000000FFFFFFFFULL) | ((uint64_t)nb << 32);
            } else {
                v = (v & 0xFFFFFFFF00000000ULL) | (uint64_t)nb;
            }
            dirty = 1;
        }
        if (dirty) {
            *(volatile uint64_t *)(void *)a = v;
        }
    }
    return hits;
}

// Lee los 4 bytes de un campo del objeto (off dice cual de las dos mitades de la palabra).
static uint32_t re4_field_bits(uintptr_t obj, int off) {
    uintptr_t addr = obj + (uintptr_t)off;
    uintptr_t base = addr & ~(uintptr_t)7;
    uint64_t v = re4_rd64((const unsigned char *)(uintptr_t)base);
    return (addr - base) >= 4 ? (uint32_t)(v >> 32) : (uint32_t)v;
}

// Escribe 4 bytes en un campo del objeto (la mitad de una palabra de 8 bytes).
// Se usa para mover la camara a mano, igual que se mueve a Leon.
static void re4_set_field(uintptr_t obj, int off, uint32_t bits) {
    uintptr_t addr = obj + (uintptr_t)off;
    uintptr_t base = addr & ~(uintptr_t)7;
    uint64_t v = re4_rd64((const unsigned char *)(uintptr_t)base);
    if ((addr - base) >= 4) {
        v = (v & 0x00000000FFFFFFFFULL) | ((uint64_t)bits << 32);
    } else {
        v = (v & 0xFFFFFFFF00000000ULL) | (uint64_t)bits;
    }
    *(volatile uint64_t *)(void *)base = v;
}

// El nodo que SE DIBUJA es cParts, y guarda su propia copia de la posicion. Si al mover
// a Leon esa copia se queda atras, el juego dibuja desde ahi y habra que escribir ahi:
// por eso la v1.08 anota cParts antes y despues de cada escritura.
static uintptr_t re4_find_parts(uintptr_t leon, int off) {
    uint32_t want = re4_field_bits(leon, off);
    for (int i = 0; i < g_ndet; i++) {
        const DetEnt *d = &g_det[i];
        if (d->name < 0) {
            continue;
        }
        const char *nm = (const char *)g_names[d->name].addr;
        if (!re4_contains(nm, "cParts") || re4_contains(nm, "Mgr")) {
            continue;
        }
        for (int w = 0x8; w <= 0x14; w++) {
            uint64_t v = re4_rd64((const unsigned char *)(uintptr_t)(d->obj + (uintptr_t)w * 8));
            if ((uint32_t)v == want || (uint32_t)(v >> 32) == want) {
                return d->obj;
            }
        }
    }
    return 0;
}

static void re4_log_parts(uintptr_t parts, const char *label) {
    LOGF("   cParts %s:", label);
    for (int w = 0x0f; w <= 0x13; w++) {
        uint64_t v = re4_rd64((const unsigned char *)(uintptr_t)(parts + (uintptr_t)w * 8));
        LOGF(" +%02x", w * 8);
        re4_log_float("l", re4_bits_to_float((uint32_t)v));
        re4_log_float("h", re4_bits_to_float((uint32_t)(v >> 32)));
    }
    LOGF("\n");
}

// ---------------------------------------------------------------- mando 2 (libScePad)
//
// Para leer el mando 2 hay que hablar con libScePad, que el juego ya trae cargado
// (libScePad.sprx). En vez de enlazar la libreria (eso obligaria a tocar el Makefile)
// se pide cada funcion por su nombre al modulo que ya esta en memoria. Si algo de
// esto falla, queda anotado en el log y el plugin no hace nada mas: nada de cierres.

extern int re4_dlsym(int handle, const char *symbol, void **address) __asm__("sceKernelDlsym");
extern int re4_load_module(const char *path, int argc, const void *argv, int flags,
                          const void *opt, int *handle) __asm__("sceKernelLoadStartModule");

// La espera entre pasos va en microsegundos: sceKernelSleep solo cuenta segundos.
extern int re4_usleep(unsigned int useconds) __asm__("sceKernelUsleep");

typedef int (*Re4PadInit)(void);
typedef int (*Re4PadOpen)(int user_id, int type, int index, const void *param);
typedef int (*Re4PadReadState)(int handle, void *data);
typedef int (*Re4PadReadMany)(int handle, void *data, int num);
typedef int (*Re4PadClose)(int handle);
typedef int (*Re4PadGetHandle)(int user_id, int type, int index);
typedef int (*Re4UserInitial)(int *user_id);

static Re4PadInit      g_pad_init;
static Re4PadOpen      g_pad_open;
static Re4PadReadState g_pad_read;
static Re4PadReadMany  g_pad_read_many;
static Re4PadClose     g_pad_close;
static Re4PadGetHandle g_pad_gethandle;

// Handles de los modulos que el juego ya tiene cargados (los rellena plugin_load).
static int g_mod_pad = -1;
static int g_mod_user = -1;

#define RE4_PAD_MAX 16
static int g_pad_handle[RE4_PAD_MAX];
static int g_pad_which[RE4_PAD_MAX];   // indice del mando dentro de la cuenta
static int g_pad_owned[RE4_PAD_MAX];   // 1 = lo abrio el plugin (hay que cerrarlo)
static int g_pad_user[RE4_PAD_MAX];    // cuenta de la consola (usuario o invitado) del mando
static int g_pad_n;

// El informe del mando se lee crudo y se interpreta por offsets, para no depender de
// acertar con la estructura exacta del SDK.
#define RE4_PAD_BYTES 0x60
#define RE4_PAD_BTN   0x00
#define RE4_PAD_LX    0x04
#define RE4_PAD_LY    0x05
#define RE4_PAD_RX    0x06
#define RE4_PAD_RY    0x07
#define RE4_PAD_L2    0x08  // gatillo izquierdo, de 0 a 255 (apuntar)
#define RE4_PAD_R2    0x09  // gatillo derecho, de 0 a 255 (disparar)

static unsigned char g_pad_buf[RE4_PAD_MAX][RE4_PAD_BYTES];

static int re4_pad_load_module(void) {
    if (g_mod_pad >= 0) {
        return g_mod_pad;
    }
    int h = -1;
    int r = re4_load_module("libScePad.sprx", 0, NULL, 0, NULL, &h);
    if (r != 0 || h < 0) {
        LOGF("   no pude cargar libScePad (0x%08X)\n", (unsigned int)r);
        return -1;
    }
    g_mod_pad = h;
    return g_mod_pad;
}

static int re4_pad_resolve(void) {
    if (g_pad_read != NULL) {
        return 0;
    }
    int h = re4_pad_load_module();
    if (h < 0) {
        return -1;
    }
    void *fn = NULL;
    int r;

    r = re4_dlsym(h, "scePadInit", &fn);
    if (r == 0 && fn != NULL) {
        g_pad_init = (Re4PadInit)(uintptr_t)fn;
    } else {
        LOGF("   scePadInit: 0x%08X\n", (unsigned int)r);
    }

    fn = NULL;
    r = re4_dlsym(h, "scePadOpen", &fn);
    if (r == 0 && fn != NULL) {
        g_pad_open = (Re4PadOpen)(uintptr_t)fn;
    } else {
        LOGF("   scePadOpen: 0x%08X\n", (unsigned int)r);
    }

    fn = NULL;
    r = re4_dlsym(h, "scePadReadState", &fn);
    if (r == 0 && fn != NULL) {
        g_pad_read = (Re4PadReadState)(uintptr_t)fn;
    } else {
        LOGF("   scePadReadState: 0x%08X\n", (unsigned int)r);
    }

    fn = NULL;
    r = re4_dlsym(h, "scePadRead", &fn);
    if (r == 0 && fn != NULL) {
        g_pad_read_many = (Re4PadReadMany)(uintptr_t)fn;
    }

    fn = NULL;
    r = re4_dlsym(h, "scePadClose", &fn);
    if (r == 0 && fn != NULL) {
        g_pad_close = (Re4PadClose)(uintptr_t)fn;
    } else {
        LOGF("   scePadClose: 0x%08X\n", (unsigned int)r);
    }

    fn = NULL;
    r = re4_dlsym(h, "scePadGetHandle", &fn);
    if (r == 0 && fn != NULL) {
        g_pad_gethandle = (Re4PadGetHandle)(uintptr_t)fn;
    } else {
        LOGF("   scePadGetHandle: 0x%08X\n", (unsigned int)r);
    }

    if (g_pad_open == NULL || g_pad_read == NULL) {
        LOGF("   sin funciones del mando: no puedo seguir\n");
        return -1;
    }
    if (g_pad_init != NULL) {
        int ir = g_pad_init();
        LOGF("   scePadInit = 0x%08X\n", (unsigned int)ir);
    }
    return 0;
}

static int re4_pad_user(void) {
    int user = 0x1000000;
    if (g_mod_user >= 0) {
        void *fn = NULL;
        if (re4_dlsym(g_mod_user, "sceUserServiceGetInitialUser", &fn) == 0 && fn != NULL) {
            Re4UserInitial get = (Re4UserInitial)(uintptr_t)fn;
            int u = 0;
            if (get(&u) == 0 && u != 0) {
                user = u;
            }
        }
    }
    return user;
}

// Lista de cuentas con sesion abierta en la consola. Es lo que hace falta desde la v1.13:
// la PS4 no deja dos mandos en el mismo usuario (apaga el segundo), asi que el mando 2 va
// en otra cuenta o en el invitado, y hay que abrirlo con ESA cuenta, no con la del juego.
// La funcion rellena 4 enteros y -1 significa hueco vacio. Devuelve cuantas cuentas hay
// (-1 si esa funcion no existe en esta consola).
static int re4_pad_login_users(int *out, int max) {
    if (g_mod_user < 0 || out == NULL || max <= 0) {
        return -1;
    }
    void *fn = NULL;
    if (re4_dlsym(g_mod_user, "sceUserServiceGetLoginUserIdList", &fn) != 0 || fn == NULL) {
        LOGF("   lista de cuentas: esa funcion no esta en libSceUserService\n");
        return -1;
    }
    typedef int (*Re4UserList)(void *);
    Re4UserList get = (Re4UserList)(uintptr_t)fn;
    unsigned char raw[0x20];
    for (int k = 0; k < 0x20; k++) {
        raw[k] = 0;
    }
    int r = get(raw);
    if (r != 0) {
        LOGF("   lista de cuentas: 0x%08X (pruebo a inicializar el servicio)\n", (unsigned int)r);
        void *ini = NULL;
        if (re4_dlsym(g_mod_user, "sceUserServiceInitialize", &ini) == 0 && ini != NULL) {
            typedef int (*Re4UserInit)(const void *);
            Re4UserInit init = (Re4UserInit)(uintptr_t)ini;
            LOGF("   sceUserServiceInitialize = 0x%08X\n", (unsigned int)init(NULL));
            r = get(raw);
        }
    }
    if (r != 0) {
        LOGF("   lista de cuentas: 0x%08X (fallo, sigo con lo que haya)\n", (unsigned int)r);
    }
    LOGF("   cuentas con sesion:");
    int n = 0;
    for (int j = 0; j < 4; j++) {
        int v = 0;
        __builtin_memcpy(&v, raw + j * 4, 4);
        LOGF(" 0x%x", v);
        if (v != 0 && v != -1 && n < max) {
            int dup = 0;
            for (int k = 0; k < n; k++) {
                if (out[k] == v) {
                    dup = 1;
                }
            }
            if (!dup) {
                out[n++] = v;
            }
        }
    }
    LOGF("\n");
    return n;
}

static void re4_pad_add(int handle, int which, int owned, int user) {
    if (handle < 0 || g_pad_n >= RE4_PAD_MAX) {
        return;
    }
    g_pad_handle[g_pad_n] = handle;
    g_pad_which[g_pad_n] = which;
    g_pad_owned[g_pad_n] = owned;
    g_pad_user[g_pad_n] = user;
    g_pad_n++;
}

// Un intento con una cuenta y un indice. Primero pregunta si ese mando YA esta abierto
// (el que usa el juego lo esta, y abrirlo otra vez da error) y, si no, lo abre el plugin.
// verbose=0 en los reintentos: solo se anota lo que sale bien, para no llenar el log.
static int re4_pad_try_one(int user, int idx, unsigned char *prm, int verbose) {
    if (g_pad_n >= RE4_PAD_MAX) {
        return 0;
    }
    int h = -1;
    if (g_pad_gethandle != NULL) {
        h = g_pad_gethandle(user, 0, idx);
    }
    if (h >= 0) {
        for (int j = 0; j < g_pad_n; j++) {
            if (g_pad_handle[j] == h) {
                return 0;
            }
        }
        LOGF("   GetHandle(cuenta=0x%x, idx=%d) = %d (ya estaba abierto)\n", user, idx, h);
        re4_pad_add(h, idx, 0, user);
        return 1;
    }
    int r = g_pad_open(user, 0, idx, prm);
    if (r >= 0) {
        for (int j = 0; j < g_pad_n; j++) {
            if (g_pad_handle[j] == r) {
                return 0;
            }
        }
        LOGF("   Open(cuenta=0x%x, idx=%d) = %d (lo abri yo)\n", user, idx, r);
        re4_pad_add(r, idx, 1, user);
        return 1;
    }
    if (verbose) {
        LOGF("   cuenta=0x%x idx=%d: GetHandle=-1, Open=0x%08X\n", user, idx, (unsigned int)r);
    }
    return 0;
}

static void re4_add_user(int *users, int *nu, int max, int v) {
    if (v == 0 || v == -1 || *nu >= max) {
        return;
    }
    for (int j = 0; j < *nu; j++) {
        if (users[j] == v) {
            return;
        }
    }
    users[(*nu)++] = v;
}

// Barre las cuentas y los indices posibles. Devuelve cuantos mandos hay en la lista.
// Primero las cuentas que la consola tiene con sesion ahora mismo (aqui entra el invitado,
// que es donde suele ir el mando 2), despues la cuenta del juego y, por si acaso, unas
// cuentas tipicas. Abrir una cuenta que no existe solo da error: no rompe nada.
static int re4_pad_scan(int verbose) {
    unsigned char prm[16];
    for (int k = 0; k < 16; k++) {
        prm[k] = 0;
    }
    int users[16];
    int nu = 0;
    int logins[4];
    int nl = re4_pad_login_users(logins, 4);
    for (int k = 0; k < nl && k < 4; k++) {
        re4_add_user(users, &nu, 16, logins[k]);
    }
    int base = re4_pad_user();
    re4_add_user(users, &nu, 16, base);
    re4_add_user(users, &nu, 16, base + 1);
    re4_add_user(users, &nu, 16, base + 2);
    re4_add_user(users, &nu, 16, base + 3);
    re4_add_user(users, &nu, 16, 0x1000000);
    re4_add_user(users, &nu, 16, 0x1000001);
    re4_add_user(users, &nu, 16, 0x1000002);
    re4_add_user(users, &nu, 16, 0x1000003);
    if (verbose) {
        LOGF("   cuentas a probar:");
        for (int j = 0; j < nu; j++) {
            LOGF(" 0x%x", users[j]);
        }
        LOGF("\n");
    }
    for (int j = 0; j < nu; j++) {
        for (int k = 0; k < 4; k++) {
            re4_pad_try_one(users[j], k, prm, verbose);
        }
    }
    return g_pad_n;
}

static int re4_pad_open_all(void) {
    g_pad_n = 0;
    LOGF("\n== mando 2: preparando libScePad (modulo=0x%x) ==\n", g_mod_pad);
    if (re4_pad_resolve() != 0) {
        return -1;
    }
    LOGF("   userId=0x%x\n", re4_pad_user());
    int n = re4_pad_scan(1);
    LOGF("   mandos en la lista: %d\n", n);
    log_flush();
    return n;
}

// v1.20: el mando 2 es el de la OTRA cuenta (el invitado). Se abre SOLO ese y no se toca el
// mando 1, que es el que el juego usa para todo. En la 1.19 se abrian todas las cuentas y
// ademas se elegia el mando "que mas se movia": bastaba rozar el mando 1 en la sonda para
// quedarse con el, y entonces el juego leia su propio mando y el 2 no hacia nada.
static int re4_pad_open_guest(void) {
    unsigned char prm[16];
    for (int k = 0; k < 16; k++) {
        prm[k] = 0;
    }
    int logins[4];
    int nl = re4_pad_login_users(logins, 4);
    int main_user = re4_pad_user();
    if (nl > 0) {
        main_user = logins[0];
    }
    LOGF("   cuenta del juego (mando 1): 0x%x\n", main_user);
    log_flush();
    for (int j = 0; j < nl; j++) {
        if (logins[j] == main_user || logins[j] == 0 || logins[j] == -1) {
            continue;
        }
        for (int idx = 0; idx < 4 && g_pad_n == 0; idx++) {
            re4_pad_try_one(logins[j], idx, prm, 1);
        }
        if (g_pad_n > 0) {
            break;
        }
    }
    LOGF("   mandos abiertos: %d\n", g_pad_n);
    log_flush();
    return g_pad_n;
}

static int re4_pad_read_one(int slot) {
    if (slot < 0 || slot >= g_pad_n) {
        return -1;
    }
    unsigned char *d = g_pad_buf[slot];
    for (int k = 0; k < RE4_PAD_BYTES; k++) {
        d[k] = 0;
    }
    return g_pad_read(g_pad_handle[slot], d);
}

static int re4_pad_stick(int v) {
    int d = v - 128;
    if (d > 127) {
        d = 127;
    }
    if (d < -128) {
        d = -128;
    }
    return d;
}

// Fase de sondeo: 8 s mirando todos los mandos de la lista mientras tu mueves SOLO el
// mando 2. El que se mueva, ese es. La sonda corre SIEMPRE (aunque no haya ningun mando
// abierto) y cada segundo vuelve a intentar abrir uno, por si enciendes el mando 2 ahora.
static int re4_pad_probe(int step_no, int seconds) {
    notify_step(step_no, "SONDA: suelta el mando 1 y mueve SOLO el mando 2 (stick izq. en circulos)");
    re4_sleep(3);

    int us = re4_usleep(1000);
    int fast = (us == 0) ? 1 : 0;

    LOGF("\n== SONDEO DE MANDOS (%d s): mueve solo el mando 2 ==\n", seconds);
    LOGF("   espera corta sceKernelUsleep(1000) = 0x%08X (%s)\n",
         (unsigned int)us, fast ? "bien" : "falla: usare segundos");
    LOGF("   mandos en la lista: %d\n", g_pad_n);
    log_flush();

    int activ[RE4_PAD_MAX];
    uint32_t prev_btn[RE4_PAD_MAX];
    int fails[RE4_PAD_MAX];
    int known = 0;
    for (int j = 0; j < RE4_PAD_MAX; j++) {
        activ[j] = 0;
        fails[j] = 0;
        prev_btn[j] = 0;
    }

    int ticks = fast ? seconds * 4 : seconds;
    for (int t = 0; t < ticks; t++) {
        int retry = fast ? ((t % 4) == 0) : 1;
        if (retry && g_pad_n < RE4_PAD_MAX) {
            int before = g_pad_n;
            if (re4_pad_scan(0) != before) {
                LOGF("   ahora hay %d mandos en la lista\n", g_pad_n);
                log_flush();
            }
        }
        if (g_pad_n > known) {
            for (int j = known; j < g_pad_n; j++) {
                activ[j] = 0;
                fails[j] = 0;
                prev_btn[j] = 0;
                if (re4_pad_read_one(j) == 0) {
                    prev_btn[j] = (uint32_t)re4_rd32(g_pad_buf[j] + RE4_PAD_BTN);
                }
            }
            known = g_pad_n;
        }

        for (int j = 0; j < g_pad_n; j++) {
            if (re4_pad_read_one(j) != 0) {
                fails[j]++;
                continue;
            }
            const unsigned char *d = g_pad_buf[j];
            int a = re4_pad_stick((int)d[RE4_PAD_LX]);
            int b = re4_pad_stick((int)d[RE4_PAD_LY]);
            int c = re4_pad_stick((int)d[RE4_PAD_RX]);
            int e = re4_pad_stick((int)d[RE4_PAD_RY]);
            int m = (a < 0 ? -a : a) + (b < 0 ? -b : b) + (c < 0 ? -c : c) + (e < 0 ? -e : e);
            uint32_t btn = (uint32_t)re4_rd32(d + RE4_PAD_BTN);
            if (btn != prev_btn[j]) {
                m += 300;
                prev_btn[j] = btn;
            }
            activ[j] += m;
        }

        if ((t % 4) == 3 || !fast) {
            int sec = fast ? ((t + 1) / 4) : (t + 1);
            LOGF("   t=%ds", sec);
            if (g_pad_n == 0) {
                LOGF("  (ningun mando en la lista)");
            }
            for (int j = 0; j < g_pad_n; j++) {
                const unsigned char *d = g_pad_buf[j];
                LOGF("  [u=0x%x h=%d idx=%d act=%d fallos=%d lx=%d ly=%d btn=%08x]",
                     g_pad_user[j], g_pad_handle[j], g_pad_which[j], activ[j], fails[j],
                     (int)d[RE4_PAD_LX], (int)d[RE4_PAD_LY],
                     (unsigned int)re4_rd32(d + RE4_PAD_BTN));
            }
            LOGF("\n");
            log_flush();
        }

        if (fast) {
            re4_usleep(250000);
        } else {
            re4_sleep(1);
        }
    }

    int best = -1;
    int bestv = 0;
    for (int j = 0; j < g_pad_n; j++) {
        if (activ[j] > bestv) {
            bestv = activ[j];
            best = j;
        }
    }
    if (best < 0 || bestv < 400) {
        LOGF("   elegido: ninguno (actividad maxima %d, mandos en la lista %d)\n", bestv, g_pad_n);
        if (g_pad_n == 0) {
            LOGF("   no hay ningun mando abierto. El mando 2 tiene que estar ENCENDIDO y con\n"
                 "   sesion en OTRA cuenta o en el INVITADO (la PS4 apaga el segundo mando\n"
                 "   si eliges el mismo usuario que el mando 1). Pulsa su boton PS antes de\n"
                 "   la sonda y elige \"Jugador invitado\".\n");
        }
        log_flush();
        return -1;
    }
    LOGF("   elegido: cuenta 0x%x, handle %d, indice %d, actividad %d\n",
         g_pad_user[best], g_pad_handle[best], g_pad_which[best], bestv);
    log_flush();
    return best;
}

#define RE4COOP_PAD_HZ    120
#define RE4COOP_PAD_SPEED 1500.0f
#define RE4COOP_PAD_SECS  8
#define RE4COOP_PAD_DEAD  30

// Mover a Leon con el stick izquierdo del mando 2, en empujones pequenos y continuos
// (los mismos 120 pasos por segundo de la v1.10). El stick arriba mueve en un eje del
// mapa y el stick a los lados en el otro: todavia no giramos segun la camara.
static void re4_pad_drive(uintptr_t obj, int offx, int offz, uintptr_t parts, int slot, int step_no) {
    char msg[200];
    snprintf(msg, sizeof(msg), "AHORA el stick IZQUIERDO del mando 2: %d s", RE4COOP_PAD_SECS);
    notify_step(step_no, msg);
    re4_sleep(3);

    LOGF("\n== MANDO 2: %d s con el stick izquierdo (%.0f u/s a %d Hz) ==\n",
         RE4COOP_PAD_SECS, RE4COOP_PAD_SPEED, RE4COOP_PAD_HZ);
    LOGF("   campo x=+0x%x campo z=+0x%x\n", offx, offz);
    re4_log_float("x_inicio", re4_bits_to_float(re4_field_bits(obj, offx)));
    if (offz >= 0) {
        re4_log_float("z_inicio", re4_bits_to_float(re4_field_bits(obj, offz)));
    }
    LOGF("\n");
    log_flush();

    float start_x = re4_bits_to_float(re4_field_bits(obj, offx));
    float start_z = (offz >= 0) ? re4_bits_to_float(re4_field_bits(obj, offz)) : 0.0f;
    float want_x = 0.0f;
    float want_z = 0.0f;
    int misses = 0;
    int fails = 0;
    int steps = RE4COOP_PAD_HZ * RE4COOP_PAD_SECS;
    float per_step = RE4COOP_PAD_SPEED / (float)RE4COOP_PAD_HZ;
    int fast = (re4_usleep(1000) == 0) ? 1 : 0;
    if (!fast) {
        LOGF("   aviso: la espera corta no funciona; ire en golpes de 1 s\n");
        log_flush();
    }

    for (int i = 0; i < steps; i++) {
        int lx = 128;
        int ly = 128;
        if (re4_pad_read_one(slot) == 0) {
            lx = (int)g_pad_buf[slot][RE4_PAD_LX];
            ly = (int)g_pad_buf[slot][RE4_PAD_LY];
        } else {
            fails++;
            ly = 128;   // si no hay lectura, se queda quieto
            lx = 128;
        }
        int ax = re4_pad_stick(lx);
        int ay = re4_pad_stick(ly);
        float dx = 0.0f;
        float dz = 0.0f;
        if (ax > RE4COOP_PAD_DEAD || ax < -RE4COOP_PAD_DEAD) {
            dx = ((float)ax / 127.0f) * per_step;
        }
        if (ay > RE4COOP_PAD_DEAD || ay < -RE4COOP_PAD_DEAD) {
            dz = ((float)ay / 127.0f) * per_step;    // v1.14: arriba y abajo al derecho
        }
        if (dx != 0.0f) {
            uint32_t cur = re4_field_bits(obj, offx);
            if (re4_patch_delta(obj, cur, dx) == 0) {
                misses++;
            }
            g_pat_n = 0;
        }
        if (offz >= 0 && dz != 0.0f) {
            uint32_t cur = re4_field_bits(obj, offz);
            if (re4_patch_delta(obj, cur, dz) == 0) {
                misses++;
            }
            g_pat_n = 0;
        }
        want_x += dx;
        want_z += dz;

        if ((i + 1) % RE4COOP_PAD_HZ == 0) {
            float nowx = re4_bits_to_float(re4_field_bits(obj, offx));
            LOGF("   t=%ds stick lx=%d ly=%d real_x=%.1f queria_x=%.1f desvio_x=%.1f",
                 (i + 1) / RE4COOP_PAD_HZ, lx, ly, nowx - start_x, want_x,
                 (nowx - start_x) - want_x);
            if (offz >= 0) {
                float nowz = re4_bits_to_float(re4_field_bits(obj, offz));
                LOGF(" real_z=%.1f queria_z=%.1f desvio_z=%.1f",
                     nowz - start_z, want_z, (nowz - start_z) - want_z);
            }
            LOGF(" sin_copias=%d sin_lectura=%d", misses, fails);
            re4_log_float(" giro(+0xb4)", re4_bits_to_float(re4_field_bits(obj, 0xb4)));
            LOGF("\n");
            log_flush();
        }
        if (fast) {
            re4_usleep(1000000u / (unsigned int)RE4COOP_PAD_HZ);
        } else if (((i + 1) % RE4COOP_PAD_HZ) == 0) {
            re4_sleep(1);
        }
    }

    re4_log_float("x_final", re4_bits_to_float(re4_field_bits(obj, offx)));
    if (offz >= 0) {
        re4_log_float("z_final", re4_bits_to_float(re4_field_bits(obj, offz)));
    }
    if (parts) {
        re4_log_parts(parts, "final");
    }
    LOGF("\n");
    log_flush();
}

   // "foto" de los objetos

// ---------------------------------------------------------------- camara (v1.15)
//
// Pantalla dividida = dos camaras. Antes de escribir nada hay que saber dos cosas:
//   1) en que campo guarda el juego la posicion y el giro de la camara,
//   2) que trozo del codigo del juego los lee (es lo que habria que enganchar para
//      dibujar la escena dos veces, una por cada mitad de la pantalla).
// Esta version mide las dos cosas en un solo pase: una traza compacta de los campos
// de la camara que cambian, y una busqueda en el codigo de quien usa esos datos.

#define CAM_MAX    10
#define CAM_BYTES  0x140
#define CAM_LINES  40

static uintptr_t g_cam_slot[CAM_MAX];
static uintptr_t g_cam_obj[CAM_MAX];
static int g_cam_n;
static unsigned char g_cam_a[CAM_MAX * CAM_BYTES];   // al empezar a caminar
static unsigned char g_cam_b[CAM_MAX * CAM_BYTES];   // segundo anterior
static unsigned char g_cam_c[CAM_MAX * CAM_BYTES];   // al dejar de caminar

// Los objetos de la camara viven todos juntos en los datos del juego. En la v1.14
// el bloque estaba en 0x147bc00; se busca por ese margen relativo a la base para
// que siga valiendo aunque la consola cargue el juego en otra direccion.
#define RE4_CAM_BLOCK_LO 0x107bc00u
#define RE4_CAM_BLOCK_HI 0x107c400u

static int re4_cam_collect(void) {
    g_cam_n = 0;
    uintptr_t lo = g_base + RE4_CAM_BLOCK_LO;
    uintptr_t hi = g_base + RE4_CAM_BLOCK_HI;
    for (int i = 0; i < g_ndet && g_cam_n < CAM_MAX; i++) {
        const DetEnt *d = &g_det[i];
        if (d->slot < lo || d->slot >= hi) {
            continue;
        }
        if (!re4_readable((uint64_t)d->obj, CAM_BYTES)) {
            continue;
        }
        g_cam_slot[g_cam_n] = d->slot;
        g_cam_obj[g_cam_n] = d->obj;
        g_cam_n++;
    }
    if (g_cam_n == 0) {
        int c = re4_find_cam();
        if (c >= 0) {
            g_cam_slot[0] = g_det[c].slot;
            g_cam_obj[0] = g_det[c].obj;
            g_cam_n = 1;
        }
    }
    return g_cam_n;
}

static void re4_cam_snap(unsigned char *dst) {
    for (int c = 0; c < g_cam_n; c++) {
        const unsigned char *p = (const unsigned char *)(uintptr_t)g_cam_obj[c];
        unsigned char *d = dst + (size_t)c * CAM_BYTES;
        for (int k = 0; k < CAM_BYTES; k++) {
            d[k] = p[k];
        }
    }
}

static uint32_t re4_cam_img_bits(const unsigned char *img, int c, int off) {
    const unsigned char *p = img + (size_t)c * CAM_BYTES + (size_t)off;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// Solo escribe lo que cambio: si un campo se mueve al caminar es una posicion; si se
// mueve al girar la camara es el giro. Con eso se localiza todo sin adivinar.
static void re4_cam_diff(const unsigned char *base, const char *label) {
    LOGF("== %s ==\n", label);
    for (int c = 0; c < g_cam_n; c++) {
        int shown = 0;
        for (int off = 0; off + 4 <= CAM_BYTES; off += 4) {
            uint32_t a = re4_cam_img_bits(base, c, off);
            uint32_t n = re4_field_bits(g_cam_obj[c], off);
            if (a == n || shown >= CAM_LINES) {
                continue;
            }
            shown++;
            LOGF("   c%d +%03x %08x -> %08x", c, off, (unsigned int)a, (unsigned int)n);
            re4_log_float("antes", re4_bits_to_float(a));
            re4_log_float("ahora", re4_bits_to_float(n));
            LOGF("\n");
        }
        if (shown == 0) {
            LOGF("   c%d slot=0x%llx: sin cambios\n", c, (unsigned long long)g_cam_slot[c]);
        }
    }
    log_flush();
}

typedef struct {
    int cam;
    int off;
    float value;
    float delta;
    float ad;
} CamMove;

// Los 3 campos que mas se movieron al caminar y que tienen pinta de coordenada
// (cientos o miles de unidades), descartando los que son angulos o factores.
static int re4_cam_movers(CamMove *out, int max) {
    int n = 0;
    for (int c = 0; c < g_cam_n; c++) {
        for (int off = 0; off + 4 <= CAM_BYTES; off += 4) {
            uint32_t ba = re4_cam_img_bits(g_cam_a, c, off);
            uint32_t bc = re4_cam_img_bits(g_cam_c, c, off);
            if (ba == bc) {
                continue;
            }
            float fa = re4_bits_to_float(ba);
            float fc = re4_bits_to_float(bc);
            if (!(fa > -100000.0f && fa < 100000.0f) || !(fc > -100000.0f && fc < 100000.0f)) {
                continue;
            }
            if (!(fa > 50.0f || fa < -50.0f)) {
                continue;
            }
            float d = fc - fa;
            float ad = d < 0.0f ? -d : d;
            if (ad < 20.0f) {
                continue;
            }
            CamMove nw;
            nw.cam = c;
            nw.off = off;
            nw.value = fc;
            nw.delta = d;
            nw.ad = ad;
            int dup = 0;
            for (int k = 0; k < n; k++) {
                if (re4_float_to_bits(out[k].value) == re4_float_to_bits(fc)) {
                    dup = 1;
                }
            }
            if (dup) {
                continue;
            }
            int pos = n < max ? n : max - 1;
            while (pos > 0 && out[pos - 1].ad < ad) {
                pos--;
            }
            for (int k = (n < max ? n : max - 1); k > pos; k--) {
                out[k] = out[k - 1];
            }
            out[pos] = nw;
            if (n < max) {
                n++;
            }
        }
    }
    return n;
}

// El empujon: suma 300 unidades al campo, espera 2 s y lo deja como estaba. Si la
// imagen se va y vuelve, ese campo es la camara y ya la controlamos (opcion 2).
static void re4_cam_nudge(int step_no) {
    CamMove mv[3];
    int n = re4_cam_movers(mv, 3);
    LOGF("\n== empujon de camara: %d campo(s) candidato(s) ==\n", n);
    log_flush();
    if (n == 0) {
        LOGF("   ninguno: al caminar no se movio ningun campo con pinta de posicion\n");
        log_flush();
        return;
    }
    notify_step(step_no, "QUIETO 12 s: muevo la camara 2 s y la devuelvo (3 veces)");
    re4_sleep(2);
    for (int i = 0; i < n; i++) {
        uintptr_t obj = g_cam_obj[mv[i].cam];
        uint32_t bits = re4_field_bits(obj, mv[i].off);
        LOGF("   prueba %d: c%d obj=0x%llx campo=+0x%x", i + 1, mv[i].cam,
             (unsigned long long)obj, mv[i].off);
        re4_log_float("valor", re4_bits_to_float(bits));
        LOGF(" empujo 300\n");
        log_flush();
        int hits = re4_patch_delta(obj, bits, 300.0f);
        LOGF("      copias escritas=%d, esperando 2 s\n", hits);
        log_flush();
        re4_sleep(2);
        uint32_t now = re4_field_bits(obj, mv[i].off);
        LOGF("      ahora");
        re4_log_float("cam", re4_bits_to_float(now));
        if (now == re4_float_to_bits(re4_bits_to_float(bits) + 300.0f)) {
            LOGF(" -> sigue donde lo puse: lo devuelvo\n");
            re4_patch_delta(obj, now, -300.0f);
        } else {
            LOGF(" -> el juego lo reescribio: no toco nada (buena senal)\n");
        }
        log_flush();
        re4_sleep(1);
    }
}

// Busca en el codigo del juego quien usa una direccion concreta. Son las tres formas
// normales de cargar un dato global: lea reg,[rip+X], mov reg,[rip+X] y mov reg,dir64.
// Cada acierto se anota como desplazamiento desde la base, junto con los 12 bytes
// anteriores (asi se ve si empieza una funcion justo ahi: 55 48 89 e5 ...).
static void re4_find_refs(uintptr_t target, const char *label) {
    int hits = 0;
    int shown = 0;
    LOGF("== codigo que usa %s (0x%llx) ==\n", label, (unsigned long long)target);
    for (int s = 0; s < g_nseg; s++) {
        if (!(g_seg[s].prot & 4)) {
            continue;
        }
        const unsigned char *b = g_seg[s].p;
        size_t n = g_seg[s].n;
        for (size_t off = 0; off + 10 <= n; off++) {
            const char *kind = NULL;
            if ((b[off] == 0x48 || b[off] == 0x4C) && (b[off + 1] == 0x8D || b[off + 1] == 0x8B) &&
                (b[off + 2] & 0xC7) == 0x05) {
                uintptr_t t = (uintptr_t)(b + off + 7) + (intptr_t)re4_rd32(b + off + 3);
                if (t == target) {
                    kind = (b[off + 1] == 0x8D) ? "lea" : "mov";
                }
            }
            if (kind == NULL && b[off] == 0x48 && b[off + 1] >= 0xB8 && b[off + 1] <= 0xBF) {
                if ((uintptr_t)re4_rd64(b + off + 2) == target) {
                    kind = "mov64";
                }
            }
            if (kind == NULL) {
                continue;
            }
            hits++;
            if (shown >= 12) {
                continue;
            }
            shown++;
            LOGF("   +0x%llx %s", (unsigned long long)((uintptr_t)(b + off) - g_base), kind);
            if (off >= 12) {
                LOGF(" (antes:");
                for (size_t k = off - 12; k < off; k++) {
                    LOGF(" %02x", (unsigned int)b[k]);
                }
                LOGF(")");
            }
            LOGF("\n");
        }
    }
    LOGF("   total %d\n", hits);
    log_flush();
}

static int re4_det_want(const char *nm) {
    return re4_contains(nm, "cPl") || re4_contains(nm, "Player") ||
           re4_contains(nm, "Camera") || re4_contains(nm, "cSub") ||
           re4_contains(nm, "cCtrl") || re4_contains(nm, "Enemy") ||
           re4_contains(nm, "Chara") || re4_contains(nm, "Pl0");
}

// Recorre la memoria de datos del juego y guarda los objetos vivos (primero los de
// clases que suenan interesantes, para que no se llenen los huecos con basura).
static void re4_det_collect(void) {
    g_ndet = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (int s = 0; s < g_nseg; s++) {
            if (!(g_seg[s].prot & 2) || (g_seg[s].prot & 4)) {
                continue;   // solo memoria de datos escribible
            }
            const unsigned char *b = g_seg[s].p;
            size_t n = g_seg[s].n;
            for (size_t off = 0; off + 8 <= n; off += 8) {
                if (g_ndet >= DET_MAX) {
                    return;
                }
                uint64_t v = re4_rd64(b + off);
                if (v == 0 || re4_in_code(v)) {
                    continue;
                }
                int ci = re4_find_cen(v);
                uint64_t obj = 0;
                uint64_t vt = 0;
                if (ci >= 0) {
                    // el campo es directamente una vtable: objeto incrustado en los datos
                    obj = (uint64_t)(uintptr_t)(b + off);
                    vt = v;
                } else {
                    if ((v & 7) != 0 || v >= 0x0000800000000000ULL) {
                        continue;
                    }
                    if (!re4_in_module(v) && v < 0x100000000ULL) {
                        continue;
                    }
                    if (!re4_in_module(v) && !re4_readable(v, 8)) {
                        continue;
                    }
                    uint64_t q = re4_rd64((const unsigned char *)(uintptr_t)v);
                    ci = re4_find_cen(q);
                    if (ci < 0) {
                        continue;
                    }
                    obj = v;
                    vt = q;
                }
                int want = (g_cen[ci].name >= 0) && re4_det_want(re4_cen_name(ci));
                if (pass == 0 && !want) {
                    continue;
                }
                if (pass == 1 && want) {
                    continue;   // ya se guardo en la primera pasada
                }
                if (!re4_readable(obj, DET_BYTES)) {
                    continue;
                }
                DetEnt *d = &g_det[g_ndet];
                d->slot = (uintptr_t)(b + off);
                d->obj = (uintptr_t)obj;
                d->vt = (uintptr_t)vt;
                d->name = g_cen[ci].name;
                d->nf = g_cen[ci].nf;
                const unsigned char *p = (const unsigned char *)(uintptr_t)obj;
                unsigned char *img = &g_img[(size_t)g_ndet * DET_BYTES];
                for (int k = 0; k < DET_BYTES; k++) {
                    img[k] = p[k];
                }
                g_ndet++;
            }
        }
    }
}

static void re4_det_list(void) {
    LOGF("== candidatos guardados: %d ==\n", g_ndet);
    for (int i = 0; i < g_ndet; i++) {
        const DetEnt *d = &g_det[i];
        LOGF("C%03d slot=0x%llx obj=0x%llx vt=0x%llx n=%d %s\n",
             i, (unsigned long long)d->slot, (unsigned long long)d->obj,
             (unsigned long long)d->vt, d->nf,
             d->name >= 0 ? (const char *)g_names[d->name].addr : "?");
    }
}

// Compara la foto guardada con la memoria actual y escribe que objetos cambiaron.
static int re4_det_report(const char *label) {
    unsigned char now[DET_BYTES];
    int moved = 0;
    int printed = 0;
    int truncated = 0;

    LOGF("\n== %s ==\n", label);
    for (int i = 0; i < g_ndet; i++) {
        DetEnt *d = &g_det[i];
        unsigned char *img = &g_img[(size_t)i * DET_BYTES];

        if (!re4_readable((uint64_t)d->obj, DET_BYTES)) {
            LOGF("GONE obj=0x%llx (ya no se puede leer)\n", (unsigned long long)d->obj);
            continue;
        }
        const unsigned char *p = (const unsigned char *)(uintptr_t)d->obj;
        for (int k = 0; k < DET_BYTES; k++) {
            now[k] = p[k];
        }

        int ch = 0;
        int first = -1;
        int last = -1;
        for (int w = 0; w < DET_WORDS; w++) {
            uint64_t a = re4_rd64(img + (size_t)w * 8);
            uint64_t c = re4_rd64(now + (size_t)w * 8);
            if (a != c) {
                ch++;
                if (first < 0) {
                    first = w;
                }
                last = w;
            }
        }
        if (ch == 0) {
            continue;
        }
        moved++;

        if (printed >= DET_MAX_PRINT) {
            truncated = 1;
        } else {
            printed++;
            LOGF("M slot=0x%llx obj=0x%llx vt=0x%llx n=%d %s ch=%d first=+0x%x last=+0x%x\n",
                 (unsigned long long)d->slot, (unsigned long long)d->obj,
                 (unsigned long long)d->vt, d->nf,
                 d->name >= 0 ? (const char *)g_names[d->name].addr : "?",
                 ch, first * 8, last * 8);
            int shown = 0;
            for (int w = 0; w < DET_WORDS && shown < DET_WORDS_PRINT; w++) {
                uint64_t a = re4_rd64(img + (size_t)w * 8);
                uint64_t c = re4_rd64(now + (size_t)w * 8);
                if (a == c) {
                    continue;
                }
                shown++;
                LOGF("   +%03x %016llx -> %016llx",
                     w * 8, (unsigned long long)a, (unsigned long long)c);
                re4_log_float("l", re4_bits_to_float((uint32_t)c));
                re4_log_float("h", re4_bits_to_float((uint32_t)(c >> 32)));
                LOGF("\n");
            }
            if (ch > DET_WORDS_PRINT) {
                LOGF("   ... (%d palabras mas)\n", ch - DET_WORDS_PRINT);
            }
        }

        // La foto se actualiza al estado actual: la siguiente fase compara contra esto.
        for (int k = 0; k < DET_BYTES; k++) {
            img[k] = now[k];
        }
    }
    if (truncated) {
        LOGF("(solo se detallaron %d objetos; los demas solo cuentan)\n", DET_MAX_PRINT);
    }
    LOGF("-- %s: objetos que cambiaron = %d de %d candidatos --\n", label, moved, g_ndet);
    return moved;
}

// Mover la camara a mano con el stick derecho del mando 2 (opcion "camara propia").
// Se escribe sobre los dos campos que mas se movieron al girar la camara (+0x50 y +0x54)
// a 120 pasos por segundo, igual que se hace con la posicion de Leon. Si la imagen en
// pantalla sigue al stick, ya controlamos la camara; si no, el juego la reescribe cada
// fotograma y habra que enganchar el codigo que la lee (ver los +0x... del log).
static void re4_cam_drive(int cam_idx, int slot, int step_no) {
    if (cam_idx < 0 || cam_idx >= g_cam_n) {
        LOGF("   camara %d no disponible (solo %d)\n", cam_idx, g_cam_n);
        log_flush();
        return;
    }
    uintptr_t obj = g_cam_obj[cam_idx];
    char msg[200];
    snprintf(msg, sizeof(msg), "AHORA stick DERECHO del mando 2: %d s (camara propia)", RE4COOP_PAD_SECS);
    notify_step(step_no, msg);
    re4_sleep(3);

    LOGF("\n== CAMARA PROPIA: %d s con stick derecho (c%d obj=0x%llx) ==\n",
         RE4COOP_PAD_SECS, cam_idx, (unsigned long long)obj);
    LOGF("   campos: +0x50 (rx) y +0x54 (ry)\n");
    re4_log_float("inicio +0x50", re4_bits_to_float(re4_field_bits(obj, 0x50)));
    re4_log_float("inicio +0x54", re4_bits_to_float(re4_field_bits(obj, 0x54)));
    LOGF("\n");
    log_flush();

    int steps = RE4COOP_PAD_HZ * RE4COOP_PAD_SECS;
    int fast = (re4_usleep(1000) == 0) ? 1 : 0;
    if (!fast) {
        LOGF("   aviso: la espera corta no funciona; ire en golpes de 1 s\n");
        log_flush();
    }
    int fails = 0;
    for (int i = 0; i < steps; i++) {
        int rx = 0;
        int ry = 0;
        if (re4_pad_read_one(slot) == 0) {
            rx = re4_pad_stick((int)g_pad_buf[slot][RE4_PAD_RX]);
            ry = re4_pad_stick((int)g_pad_buf[slot][RE4_PAD_RY]);
        } else {
            fails++;
        }
        if (rx > RE4COOP_PAD_DEAD || rx < -RE4COOP_PAD_DEAD ||
            ry > RE4COOP_PAD_DEAD || ry < -RE4COOP_PAD_DEAD) {
            float d0 = ((float)rx / 127.0f) * 0.05f;
            float d1 = ((float)ry / 127.0f) * 0.05f;
            uint32_t cur0 = re4_field_bits(obj, 0x50);
            uint32_t cur1 = re4_field_bits(obj, 0x54);
            re4_set_field(obj, 0x50, re4_float_to_bits(re4_bits_to_float(cur0) + d0));
            re4_set_field(obj, 0x54, re4_float_to_bits(re4_bits_to_float(cur1) + d1));
        }
        if ((i + 1) % RE4COOP_PAD_HZ == 0) {
            uint32_t now0 = re4_field_bits(obj, 0x50);
            uint32_t now1 = re4_field_bits(obj, 0x54);
            LOGF("   t=%ds rx=%d ry=%d +0x50=", (i + 1) / RE4COOP_PAD_HZ, rx, ry);
            re4_log_float("v", re4_bits_to_float(now0));
            LOGF(" +0x54=");
            re4_log_float("v", re4_bits_to_float(now1));
            LOGF(" sin_lectura=%d\n", fails);
            log_flush();
            fails = 0;
        }
        if (fast) {
            re4_usleep(1000000u / (unsigned int)RE4COOP_PAD_HZ);
        } else if (((i + 1) % RE4COOP_PAD_HZ) == 0) {
            re4_sleep(1);
        }
    }
    LOGF("   final +0x50=");
    re4_log_float("v", re4_bits_to_float(re4_field_bits(obj, 0x50)));
    LOGF(" +0x54=");
    re4_log_float("v", re4_bits_to_float(re4_field_bits(obj, 0x54)));
    LOGF("\n");
    log_flush();
}

// ---------------------------------------------------------------- entrada del juego (v1.18)
//
// Hasta ahora se movia a Leon escribiendo su posicion: anda, pero se desliza, no gira y
// la camara no lo sigue, porque el juego no se entera de nada. Su entrada viene de libScePad
// (scePadReadState): si esa funcion devuelve los datos del mando 2, es el propio juego el
// que mueve a Leon, con su animacion, su giro y su camara.
//
// Para meterse en medio sin tocar codigo del juego: en los datos del juego esta guardado el
// puntero a scePadReadState (la tabla de importaciones). Se cambia ese puntero por el de
// nuestra funcion, que llama a la de verdad y despues cambia los cuatro ejes y los botones.
// Es un puntero, no una instruccion: si algo fuera mal, se puede volver a dejar como estaba.

extern int re4_mprotect(void *addr, size_t len, int prot) __asm__("sceKernelMprotect");

#define RE4_HOOK_LOG_MAX 8

static int g_hook_handle = -1;      // handle del mando 2 (el que manda ahora)
static int g_game_handle = -1;      // v1.40: con que mando lee el juego (lo aprende el gancho)
static unsigned long g_hook_calls;  // veces que el juego pidio el mando
static unsigned long g_hook_used;   // veces que fueron los datos del mando 2
static unsigned char g_hook_p2[RE4_PAD_BYTES];
// v1.28: lo que empuja el mando 1, para aprender el giro de la camara (ver re4_cam_calib_tick).
static int g_p1_lx;
static int g_p1_ly;
static int g_hook_btn_logs;         // unas pocas lineas con los botones del mando 2
static int g_hook_seen;             // unas pocas lineas diciendo con que handle lee el juego

// ---- Ashley (v1.21): el mando 2 lleva a Ashley cuando ella esta en la escena ----
// Mientras g_ash_on valga 1, el mando 2 deja de sumarse al de Leon: cada mando lleva a
// su personaje. Si Ashley no esta (principio del juego o escena sin ella), g_ash_on vale
// 0 y todo funciona como en la 1.20.
static int g_ash_on;

// ¿El mando 2 esta tocando algo? Si esta quieto se deja pasar el mando 1 tal cual, asi
// el mando 1 no se queda sin respuesta cuando no se usa el segundo.
static int re4_hook_active(const unsigned char *d) {
    int lx = re4_pad_stick(d[RE4_PAD_LX]);
    int ly = re4_pad_stick(d[RE4_PAD_LY]);
    int rx = re4_pad_stick(d[RE4_PAD_RX]);
    int ry = re4_pad_stick(d[RE4_PAD_RY]);
    if (lx > RE4COOP_PAD_DEAD || lx < -RE4COOP_PAD_DEAD ||
        ly > RE4COOP_PAD_DEAD || ly < -RE4COOP_PAD_DEAD ||
        rx > RE4COOP_PAD_DEAD || rx < -RE4COOP_PAD_DEAD ||
        ry > RE4COOP_PAD_DEAD || ry < -RE4COOP_PAD_DEAD) {
        return 1;
    }
    uint32_t b = 0;
    __builtin_memcpy(&b, d + RE4_PAD_BTN, 4);
    return b != 0;
}

// Lo que hacen las dos funciones-gancho: leer el mando 2 y, si se esta usando, poner sus
// ejes y sus botones encima de lo que acaba de leer el juego.
static void re4_hook_merge(int handle, void *data) {
    if (data == NULL) {
        return;
    }
#if RE4COOP_LIMPIO
    // v1.40 MODO LIMPIO: el gancho no cambia NI UN BYTE. Solo apunta con que mando lee el
    // juego (para poder lanzar la sonda tambien desde el mando 1) y se aparta. Asi el juego
    // recibe su mando tal cual, como si el plugin no estuviera instalado.
    g_hook_calls++;
    if (handle >= 0 && (g_hook_handle < 0 || handle != g_hook_handle)) {
        g_game_handle = handle;
    }
    return;
#endif
    g_hook_calls++;
    // v1.28: se apunta lo que empuja el mando 1 (solo se apunta, no se cambia nada). Con eso
    // se aprende hacia donde queda "adelante" en la camara: ver re4_cam_calib_tick.
    if (g_ash_on && (g_hook_handle < 0 || handle != g_hook_handle)) {
        const unsigned char *d1 = (const unsigned char *)data;
        g_p1_lx = re4_pad_stick(d1[RE4_PAD_LX]);
        g_p1_ly = re4_pad_stick(d1[RE4_PAD_LY]);
    }
    // v1.21: si el mando 2 esta llevando a Ashley, a Leon no le llega nada suyo.
    if (g_ash_on) {
        return;
    }
    if (g_hook_seen < 12) {
        g_hook_seen++;
        LOGF("   el juego pide el mando: handle %d (el 2 es %d)\n", handle, g_hook_handle);
    }
    if (g_hook_handle < 0 || handle == g_hook_handle) {
        return;
    }
    if (g_pad_read == NULL || g_pad_read(g_hook_handle, g_hook_p2) != 0) {
        return;
    }
    if (!re4_hook_active(g_hook_p2)) {
        return;
    }
    unsigned char *d = (unsigned char *)data;
    d[RE4_PAD_LX] = g_hook_p2[RE4_PAD_LX];
    d[RE4_PAD_LY] = g_hook_p2[RE4_PAD_LY];
    d[RE4_PAD_RX] = g_hook_p2[RE4_PAD_RX];
    d[RE4_PAD_RY] = g_hook_p2[RE4_PAD_RY];
    uint32_t b1 = 0;
    uint32_t b2 = 0;
    __builtin_memcpy(&b1, d + RE4_PAD_BTN, 4);
    __builtin_memcpy(&b2, g_hook_p2 + RE4_PAD_BTN, 4);
    b1 |= b2;
    __builtin_memcpy(d + RE4_PAD_BTN, &b1, 4);
    // Los gatillos van aparte de los botones (+0x08 y +0x09, de 0 a 255) y RE4 los usa para
    // apuntar y disparar: sin copiarlos se podia andar pero no apuntar. Se coge el que este
    // mas apretado de los dos mandos.
    if (g_hook_p2[RE4_PAD_L2] > d[RE4_PAD_L2]) {
        d[RE4_PAD_L2] = g_hook_p2[RE4_PAD_L2];
    }
    if (g_hook_p2[RE4_PAD_R2] > d[RE4_PAD_R2]) {
        d[RE4_PAD_R2] = g_hook_p2[RE4_PAD_R2];
    }
    if (b2 != 0 && g_hook_btn_logs < 8) {
        g_hook_btn_logs++;
        LOGF("   botones del mando 2: 0x%08x (L2=%d R2=%d)\n", (unsigned int)b2,
             (int)g_hook_p2[RE4_PAD_L2], (int)g_hook_p2[RE4_PAD_R2]);
    }
    g_hook_used++;
}

// Misma firma que scePadReadState: (handle, datos) -> 0 si va bien.
static int re4_pad_hook(int handle, void *data) {
    if (g_pad_read == NULL) {
        return -1;
    }
    int r = g_pad_read(handle, data);
    if (r == 0) {
        re4_hook_merge(handle, data);
    }
    return r;
}

// Misma firma que scePadRead: (handle, datos, cuantos).
static int re4_pad_hook_many(int handle, void *data, int num) {
    if (g_pad_read_many == NULL) {
        return -1;
    }
    int r = g_pad_read_many(handle, data, num);
    if (r == 0 && num > 0) {
        re4_hook_merge(handle, data);
    }
    return r;
}

// Busca un puntero en los datos del juego y lo cambia por el nuestro. Si el puntero cae en
// una zona de solo lectura se abre esa pagina un momento, se cambia y se deja como estaba.
static int re4_hook_patch(uintptr_t want, uintptr_t mine, const char *label) {
    int found = 0;
    int done = 0;
    for (int s = 0; s < g_nseg; s++) {
        Seg *sg = &g_seg[s];
        if (sg->p == NULL || sg->n < 8) {
            continue;
        }
        uint64_t lo = (uint64_t)(uintptr_t)sg->p;
        uint64_t hi = lo + (uint64_t)sg->n;
        for (uint64_t a = lo; a + 8 <= hi; a += 8) {
            if (*(volatile uint64_t *)(uintptr_t)a != (uint64_t)want) {
                continue;
            }
            found++;
            if ((sg->prot & 2) == 0) {
                uintptr_t page = (uintptr_t)(a & ~(uintptr_t)0x3fff);
                if (re4_mprotect((void *)page, 0x4000, 7) != 0) {
                    if (found <= RE4_HOOK_LOG_MAX) {
                        LOGF("   %s: 0x%llx es de solo lectura y no pude abrirla\n",
                             label, (unsigned long long)a);
                    }
                    continue;
                }
                *(volatile uint64_t *)(uintptr_t)a = (uint64_t)mine;
                re4_mprotect((void *)page, 0x4000, sg->prot);
            } else {
                *(volatile uint64_t *)(uintptr_t)a = (uint64_t)mine;
            }
            done++;
            if (done <= RE4_HOOK_LOG_MAX) {
                LOGF("   %s: cambiado en 0x%llx (proteccion %d)\n",
                     label, (unsigned long long)a, sg->prot);
            }
        }
    }
    LOGF("   %s: aparece %d vez(ces), cambiado %d\n", label, found, done);
    return done;
}

// Cuenta en cuantos sitios del juego sigue estando el puntero original (sin tocar nada).
static int re4_hook_count(uintptr_t want) {
    int found = 0;
    for (int s = 0; s < g_nseg; s++) {
        Seg *sg = &g_seg[s];
        if (sg->p == NULL || sg->n < 8) {
            continue;
        }
        uint64_t lo = (uint64_t)(uintptr_t)sg->p;
        uint64_t hi = lo + (uint64_t)sg->n;
        for (uint64_t a = lo; a + 8 <= hi; a += 8) {
            if (*(volatile uint64_t *)(uintptr_t)a == (uint64_t)want) {
                found++;
            }
        }
    }
    return found;
}

// v1.19: mientras juegas, cada 20 s mira si el juego ha vuelto a poner su puntero (al cargar
// una partida o al reiniciar el nivel puede pasar). Si lo ha hecho, se engancha otra vez.
// No molesta con avisos en pantalla: solo escribe en el log una linea de vez en cuando.
// v1.20: aqui ya NO se vuelve a escribir nada en el juego. En la 1.19 se re-enganchaba cada
// 20 s; con el juego recien arrancado eso era un cambio mas en marcha y esta version lo
// quita para dejar solo lo que ya funcionaba en la 1.18. Solo cuenta y apunta en el log.
static void re4_hook_keep(void) {
    int fast = (re4_usleep(1000) == 0) ? 1 : 0;
    int checked = 0;
    for (int t = 0; t < 900; t++) {          // media hora de partida
        if (fast) {
            re4_usleep(20000000u);
        } else {
            re4_sleep(20);
        }
        if (g_pad_read == NULL) {
            continue;
        }
        if (!checked) {
            checked = 1;
            LOGF("   comprobacion: el puntero original del juego esta en %d sitio(s)\n",
                 re4_hook_count((uintptr_t)g_pad_read));
            log_flush();
        }
        if ((t % 3) == 2) {
            LOGF("   sigue en pie: el juego ha leido el mando %lu vez(ces), %lu con el 2\n",
                 g_hook_calls, g_hook_used);
            log_flush();
        }
    }
}

// ---------------------------------------------------------------- Ashley (v1.21, arreglada en la v1.22)
//
// Hasta la 1.20 los dos mandos movian al mismo Leon: lo que hacia el mando 2 se sumaba a lo
// que leia el juego. Esto es el paso siguiente: que el mando 2 lleve a **otro** personaje.
//
// No se crea ningun muñeco nuevo (eso es la parte imposible: el juego reserva un solo
// jugador por nivel). Se usa el que el juego YA tiene: **Ashley**. Su clase, cPlAshley,
// tiene las mismas 23 funciones que la de Leon, asi que sus datos estan colocados igual:
//   +0x24 = x   +0x28 = y   +0x44 = z   +0xb4 = giro (radianes)
// Eso es lo mismo que se midio para Leon en la v1.10.
//
// El truco: mientras el mando 2 mueve el stick izquierdo, se le suma a la posicion de
// Ashley 120 veces por segundo (los mismos empujones pequeños que se usaban con Leon en la
// v1.10). Si el mando 2 esta quieto NO se escribe nada, asi Ashley sigue haciendo lo suyo
// (seguir a Leon, agacharse, etc.) y no hay tirones ni peleas con su comportamiento.
//
// Si en la escena no hay Ashley, el hilo no engancha nada y el mando 2 sigue jugando con
// Leon como en la 1.20. Cuando Ashley desaparece (cambio de nivel, escena con ella aparte)
// se suelta sola y el mando 2 vuelve a Leon.
//
// LO QUE SALIO MAL EN LA v1.21 y EN LA v1.22 (esto es lo que arregla la 1.23):
//   - La 1.21 se quedo con el PRIMER sitio donde aparecia la vtable de cPlAshley, y ese sitio
//     era una copia muerta metida dentro del propio eboot (obj=0xd380a0, x=0 y=1000 z=1550).
//   - La 1.22 lo intento buscar "solo en la memoria de trabajo" del juego, pero el plugin solo
//     conoce los trozos de memoria del eboot: no tiene forma de recorrer esa memoria de
//     trabajo, asi que no encontraba NADA (el log lo dice: "ninguna candidata").
//     Y como Ashley nunca aparecia, el mando 2 seguia sumandose a Leon: por eso movias a Leon.
// La 1.23 da la vuelta al problema: no se busca a Ashley en su memoria, se buscan los PUNTEROS
// del juego que apuntan a ella (esas ranuras si estan en el eboot). Se prueba cada puntero,
// se mira si su objeto empieza por la tabla de cPlAshley y, entre las que salgan, se queda con
// la que CAMBIA sola en 150 ms (un muñeco vivo respira y se anima; una copia muerta no).

// LO QUE SALIO MAL EN LA v1.23 (esto es lo que arregla la 1.24):
//   - Encontro un objeto con la tabla de cPlAshley, si, pero DORMIDO: el log dice "cambia=0",
//     ni un byte cambiado en 150 ms. Y como el codigo, cuando ninguna candidata se movia, se
//     quedaba con la primera de todas, se engancho esa. Esa es la razon de que el mando 2
//     dejara de tocar a Leon y de que no apareciera nadie: se estaban dando empujones a un
//     objeto que el juego no simula, y la camara temblaba al leerlo.
//   - Tampoco se sabia donde estaba Leon en modo juego ("Leon d=-1"), asi que no habia ninguna
//     comprobacion de sentido: la Ashley buena va SIEMPRE al lado de Leon.
// La 1.24: Leon se localiza tambien en modo juego (sus dos ranuras conocidas), solo se acepta
// un muñeco que se mueva solo o que este pegado a Leon, y un vigilante suelta a Ashley y
// devuelve el mando 2 a Leon si en 3 s de empujones no se ha movido.
//
// LO QUE SALIO MAL EN LA v1.24 (esto es lo que arregla la 1.25):
//   - El log de la 1.24 es el de la 1.23 en lo que importa: SIEMPRE la misma candidata
//     (slot=0xeb90e8 obj=0x20d0040a0, x=0 y=0 z=448, cambia=0) en todas las busquedas, y
//     d_leon entre 81.000 y 116.000. Quieta, sin cambiar ni un byte y a mas de 80.000 de
//     Leon: eso no es "una Ashley dormida", es el MOLDE de la clase guardado en el eboot.
//     La Ashley que anda por la escena NO es de la clase cPlAshley: en RE4 cPlAshley es la
//     Ashley JUGABLE (la parte en la que la llevas tu sola) y la que te sigue todo el juego
//     es un personaje "sub", de la familia cSub (cSubAshley / cSubChar).
//   - Como el buscador solo aceptaba la tabla de cPlAshley, a la de verdad no la podia ver
//     por mucho que la tuviera delante. Y sin candidata viva, el mando 2 se quedaba con Leon.
// La 1.25: se aceptan TODAS las clases con "Ashley" en el nombre (cPlAshley, cSubAshley y las
// que salgan), se apunta en el log que personajes hay de verdad en la escena (censo, con su
// direccion) y, para no volver a ciegas, se vuelca la memoria del objeto cuando las
// coordenadas no tienen sentido.
//
// LO QUE SALIO MAL EN LA v1.25 (esto es lo que arregla la 1.26):
//   - El censo YA veia a Ashley. En el log de la 1.25 sale, una y otra vez, un personaje de
//     clase cSubAshley al lado de Leon (d_leon entre 400 y 750) que cambia de sitio entre
//     busqueda y busqueda: esta vivo, se mueve y es ella. Y sin embargo la misma busqueda
//     terminaba con "0 candidatas": el objeto estaba delante, el censo lo apuntaba, y la
//     comprobacion de la vuelta principal no lo reconocia como clase "Ashley".
//   - O sea: la 1.25 arreglaba la mitad (saber cual es) y dejaba la otra mitad rota (darla por
//     buena). Por eso no salia ni el aviso de Ashley ni se movia nada.
// La 1.26: la comprobacion se hace mirando el NOMBRE de la clase en ese mismo momento (no una
// lista hecha al arrancar), y ademas lo que el censo ve como clase "Ashley" se prueba como
// candidato por su cuenta, sin depender de ninguna lista. Cada objeto que se descarta escribe
// en el log por que, y cada objeto que vale escribe una linea "Ashley vista en la escena".
// LO QUE DIJO LA PRUEBA DE LA 1.26: el mando 2 la GIRA (el campo del angulo +0xb4 obedece y
// se queda girado) pero NO la MUEVE. Se escribio +0x24/+0x44 miles de veces, el juego
// reescribio casi la mitad, y en un segundo de empujones se movio entre 0.4 y 15 unidades en
// vez de 1100. O sea: esas dos no son "su sitio", son una copia que el juego recalcula en
// cada frame; el sitio de verdad esta en otro campo del mismo objeto. La 1.27 vuelca el
// objeto, busca copias exactas de su X y su Z, y las prueba una por una.
#define RE4_ASH_HZ    120
// v1.32: margen de espera antes de empezar a buscar. La pelea de Krauser se prueba desde
// la maquina de guardado que hay antes de su zona, asi que hay que dar tiempo a llegar
// andando con el mando 1. Durante la espera el mando 2 sigue jugando con Leon, como siempre,
// y el plugin no busca nada (asi no se engancha a un muñeco de la escena anterior ni gasta
// tiempo en los menus). Cumplido el plazo, busca cada 8 s sin parar hasta encontrarlo.
#define RE4_ASH_WAIT_SEC 20    // v1.33: en Mercenarios ya estas jugando a los 10 s
#define RE4_ASH_SPEED 1100.0f
// v1.34: LOS DOS GIROS. Van en radianes POR VUELTA, y una vuelta es cada 1/RE4_ASH_HZ
// segundos: por eso un numero que parece pequeñisimo es un giro disparatado.
//   - RE4_ASH_TURN: lo que gira por unidad de stick derecho y por vuelta. A tope:
//     0,00022 x 127 x 120 = 3,35 rad/s, o sea ~192 grados por segundo.
//   - RE4_ASH_TURN_MOVE: lo maximo que puede girar el cuerpo en una vuelta mientras anda,
//     para irse colocando hacia donde camina sin cambiar de cara de golpe.
#define RE4_ASH_TURN      0.00022f
#define RE4_ASH_TURN_MOVE 0.09f
#define RE4_ASH_DEAD  30
#define RE4_ASH_MAXC     8
#define RE4_ASH_HEAP_MIN 0x100000000ULL   // por debajo de eso es el eboot, no un objeto vivo
#define RE4_ASH_Y_MAX    300.0f           // la copia muerta tenia y=1000: se cae sola
#define RE4_ASH_XY_MAX   100000.0f

static uintptr_t g_ash_obj;        // el objeto de Ashley
static uintptr_t g_ash_vt;         // vtable de su clase
static uintptr_t g_leon_live;      // el objeto de Leon, para saber cual es la Ashley buena
static float g_ash_want_x;         // donde la dejo el ultimo empujon
static float g_ash_want_z;
static int g_ash_have_want;
static unsigned long g_ash_writes;
static unsigned long g_ash_rewritten;
static int g_ash_pushing;          // el mando 2 esta empujando ahora mismo
static long g_ash_push_ticks;      // frames que lleva empujando sin parar
static float g_ash_push_x0;        // donde empezo el tramo de empujones
static float g_ash_push_z0;
static int g_ash_push_fails;       // tramos de 1 s en los que no se movio nada
static int g_ash_drop_now;         // hay que soltarla al principio de la vuelta

// ---- v1.28: movimiento referido a la CAMARA y destino que se mantiene ----
// El stick ya no se lee como "arriba = +Z del mundo" (por eso al darle a la izquierda se
// iba hacia delante). Se lee como "arriba = hacia donde mira la camara de Leon". El giro de
// la camara no se adivina: se aprende mirando como anda Leon con SU mando (misma direccion
// de stick, misma direccion en el mundo) y se corrige solo cada medio segundo.
#define RE4_CAM_WIN 60                  // 0,5 s de ventana para medir a Leon
static int g_cam_ok;                    // ya se sabe el desfase de la camara
static float g_cam_yaw;                 // radianes de giro de la camara sobre los ejes del mundo
static int g_cam_win;
static float g_cam_lx0;
static float g_cam_lz0;
static float g_cam_sx0;
static float g_cam_sy0;
// v1.30: en vez de fiar la camara a UNA sola medida (que podia salir ruidosa y dejar
// los ejes cruzados para siempre), se guardan varias medidas y se fija cuando 3 de ellas
// coinciden (dentro de 20 grados). Si no coinciden, se sigue midiendo hasta acertar.
#define RE4_CAM_BUF 8
static float g_cam_buf[RE4_CAM_BUF];
static int g_cam_nbuf;
static int g_cam_bufpos;
static int g_ash_tgt_ok;                // hay una posicion de destino viva
static float g_ash_tgt_x;
static float g_ash_tgt_z;

// ---- v1.25: todas las clases "Ashley" y un censo de los personajes de la escena ----
#define RE4_ASH_VT_MAX 8
static uintptr_t g_ash_vts[RE4_ASH_VT_MAX];   // cPlAshley, cSubAshley, ...
static int g_ash_nvts;
static uintptr_t g_ash_pick_vt;               // la clase de la candidata elegida

#define RE4_PC_MAX 40
#define RE4_PC_OBJ 3
static uintptr_t g_pc_vt[RE4_PC_MAX];         // tablas de las clases de personaje
static int g_pc_n;
static uintptr_t g_pc_obj[RE4_PC_MAX][RE4_PC_OBJ];
static int g_pc_cnt[RE4_PC_MAX];
static int g_scan_n;                          // v1.33: cuantas busquedas se llevan hechas

// v1.33: memoria corta para saber si un objeto SE MUEVE (su sitio en la vuelta anterior).
// Un muñeco vivo cambia de sitio; una plantilla dormida no. Asi se distingue al jugador
// (o a Krauser andando) de un objeto de pega sin tener que adivinar.
#define RE4_MOV_MAX 24
static uintptr_t g_mov_obj[RE4_MOV_MAX];
static float g_mov_x[RE4_MOV_MAX];
static float g_mov_z[RE4_MOV_MAX];
static int g_mov_n;
static int g_mov_i;

static int re4_ash_ok(uintptr_t a, size_t len);
static float re4_distf(float dx, float dz);

static const char *re4_ash_vt_name(uintptr_t vt) {
    int ci = re4_find_cen((uint64_t)vt);
    if (ci < 0 || g_cen[ci].name < 0) {
        return "?";
    }
    return re4_cen_name(ci);
}

// Todas las clases cuyo nombre lleva "Ashley" (cPlAshley y cSubAshley, normalmente).
static void re4_ash_vts_init(void) {
    g_ash_nvts = 0;
    for (int i = 0; i < g_ncen && g_ash_nvts < RE4_ASH_VT_MAX; i++) {
        if (g_cen[i].name < 0) {
            continue;
        }
        if (!re4_contains(re4_cen_name(i), "Klaus")) {
            continue;
        }
        uintptr_t a = g_cen[i].addr;
        int dup = 0;
        for (int k = 0; k < g_ash_nvts; k++) {
            if (g_ash_vts[k] == a) {
                dup = 1;
            }
        }
        if (!dup) {
            g_ash_vts[g_ash_nvts++] = a;
        }
    }
}

static int re4_ash_vt_index(uint64_t vt) {
    for (int i = 0; i < g_ash_nvts; i++) {
        if ((uint64_t)g_ash_vts[i] == vt) {
            return i;
        }
    }
    return -1;
}

// Censo: las clases de personaje (cPl* y cSub*) que este juego tiene de verdad.
static void re4_pc_init(void) {
    g_pc_n = 0;
    for (int i = 0; i < g_ncen && g_pc_n < RE4_PC_MAX; i++) {
        if (g_cen[i].name < 0) {
            continue;
        }
        const char *nm = re4_cen_name(i);
        if (!re4_contains(nm, "cPl") && !re4_contains(nm, "cSub") &&
            !re4_contains(nm, "cEm")) {
            continue;
        }
        // v1.33: gestores y cachivaches de daño no son muñecos (no tienen su posicion).
        if (re4_contains(nm, "Mgr") || re4_contains(nm, "Box") || re4_contains(nm, "Hit") ||
            re4_contains(nm, "Item") || re4_contains(nm, "Mark") ||
            re4_contains(nm, "Window") || re4_contains(nm, "Obj")) {
            continue;
        }
        uintptr_t a = g_cen[i].addr;
        int dup = 0;
        for (int k = 0; k < g_pc_n; k++) {
            if (g_pc_vt[k] == a) {
                dup = 1;
            }
        }
        if (dup) {
            continue;
        }
        g_pc_vt[g_pc_n] = a;
        g_pc_cnt[g_pc_n] = 0;
        for (int k = 0; k < RE4_PC_OBJ; k++) {
            g_pc_obj[g_pc_n][k] = 0;
        }
        g_pc_n++;
    }
}

static void re4_pc_reset(void) {
    for (int i = 0; i < g_pc_n; i++) {
        g_pc_cnt[i] = 0;
        for (int k = 0; k < RE4_PC_OBJ; k++) {
            g_pc_obj[i][k] = 0;
        }
    }
}

// Indice de la clase de personaje (censo) a la que pertenece esa tabla, o -1.
static int re4_pc_index(uint64_t vt) {
    for (int i = 0; i < g_pc_n; i++) {
        if ((uint64_t)g_pc_vt[i] == vt) {
            return i;
        }
    }
    return -1;
}

// v1.26: ¿esa tabla es de una clase "Ashley"? Se mira el NOMBRE de la clase en el momento,
// no una lista hecha antes. En la 1.25 el censo veia a la cSubAshley pero la lista de tablas
// no la reconocia, y por eso el objeto estaba delante y no se enganchaba nunca.
static int re4_ash_class(uint64_t vt) {
    if (re4_ash_vt_index(vt) >= 0) {
        return 1;
    }
    int pc = re4_pc_index(vt);
    if (pc >= 0 && re4_contains(re4_ash_vt_name(g_pc_vt[pc]), "Klaus")) {
        return 1;
    }
    int ci = re4_find_cen(vt);
    if (ci >= 0 && g_cen[ci].name >= 0 && re4_contains(re4_cen_name(ci), "Klaus")) {
        return 1;
    }
    return 0;
}

static void re4_pc_note(uint64_t vt, uintptr_t obj) {
    for (int i = 0; i < g_pc_n; i++) {
        if ((uint64_t)g_pc_vt[i] != vt) {
            continue;
        }
        for (int k = 0; k < RE4_PC_OBJ && k < g_pc_cnt[i]; k++) {
            if (g_pc_obj[i][k] == obj) {
                return;     // ya visto
            }
        }
        if (g_pc_cnt[i] < RE4_PC_OBJ) {
            g_pc_obj[i][g_pc_cnt[i]] = obj;
        }
        g_pc_cnt[i]++;
        return;
    }
}

static void re4_pc_classes_log(void) {
    LOGF("   clases de personaje que vigilo (%d):", g_pc_n);
    for (int i = 0; i < g_pc_n; i++) {
        LOGF(" %s", re4_ash_vt_name(g_pc_vt[i]));
    }
    LOGF("\n");
}

// v1.33: EL RADAR.
//
// La 1.32 buscaba una clase con "Klaus" en el nombre y en la pelea de jefe no encontraba
// nada, ni siquiera con Krauser disparando a la cara: en su pelea Krauser NO es cPlKlauser
// (esa es su clase jugable, la de Mercenarios), sino un ENEMIGO de clase cEm*. Por eso el
// buscador por nombre pasaba de largo.
// Esto ya no busca ningun nombre: apunta todos los muñecos de la escena (cPl, cSub y los
// cEm), con su clase, su sitio, lo lejos que estan de Leon y lo que se han movido desde la
// vuelta anterior. En Mercenarios saldra cPlKlauser moviendose (el jugador); en la pelea de
// jefe saldra la clase cEm que sea Krauser, cerca de Leon. Con ese nombre se remata.
#define RE4_RADAR_LINES 12

// Cuanto se ha movido ese objeto desde la ultima vuelta (-1 si es la primera vez que se ve).
static float re4_mov_note(uintptr_t o, float x, float z) {
    int slot = -1;
    for (int i = 0; i < g_mov_n; i++) {
        if (g_mov_obj[i] == o) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        if (g_mov_n < RE4_MOV_MAX) {
            slot = g_mov_n++;
        } else {
            slot = g_mov_i;
            g_mov_i = (g_mov_i + 1) % RE4_MOV_MAX;
        }
        g_mov_obj[slot] = o;
        g_mov_x[slot] = x;
        g_mov_z[slot] = z;
        return -1.0f;
    }
    float m = re4_distf(x - g_mov_x[slot], z - g_mov_z[slot]);
    g_mov_x[slot] = x;
    g_mov_z[slot] = z;
    return m;
}

static void re4_pc_report(int have_leon, float lx, float lz, int verbose) {
    int any = 0;
    int total = 0;
    int classes = 0;
    int lines = 0;
    for (int i = 0; i < g_pc_n; i++) {
        if (g_pc_cnt[i] == 0) {
            continue;
        }
        any = 1;
        classes++;
        total += g_pc_cnt[i];
    }
    if (!any) {
        LOGF("   radar: ningun personaje (cPl/cSub/cEm) apuntado por el juego ahora mismo\n");
        return;
    }
    if (!verbose) {
        // Vuelta rapida: solo el recuento por clase, para no llenar el archivo.
        LOGF("   radar: %d objeto(s) de personaje;", total);
        for (int i = 0; i < g_pc_n; i++) {
            if (g_pc_cnt[i] != 0) {
                LOGF(" %s(%d)", re4_ash_vt_name(g_pc_vt[i]), g_pc_cnt[i]);
            }
        }
        LOGF("\n");
        return;
    }
    LOGF("   radar: %d objeto(s) en %d clase(s); se listan hasta %d clases\n", total, classes,
         RE4_RADAR_LINES);
    for (int i = 0; i < g_pc_n && lines < RE4_RADAR_LINES; i++) {
        if (g_pc_cnt[i] == 0) {
            continue;
        }
        lines++;
        LOGF("      %s: %d objeto(s)\n", re4_ash_vt_name(g_pc_vt[i]), g_pc_cnt[i]);
        for (int k = 0; k < RE4_PC_OBJ && k < g_pc_cnt[i]; k++) {
            uintptr_t o = g_pc_obj[i][k];
            float x = 0.0f;
            float y = 0.0f;
            float z = 0.0f;
            float d = -1.0f;
            float mv = -1.0f;
            if (re4_ash_ok(o, 0x48)) {
                x = re4_bits_to_float(re4_field_bits(o, 0x24));
                y = re4_bits_to_float(re4_field_bits(o, 0x28));
                z = re4_bits_to_float(re4_field_bits(o, 0x44));
                if (have_leon) {
                    d = re4_distf(x - lx, z - lz);
                }
                mv = re4_mov_note(o, x, z);
            }
            LOGF("         0x%llx x=%.0f y=%.0f z=%.0f d_leon=%.0f mov=%.0f\n",
                 (unsigned long long)o, x, y, z, d, mv);
        }
    }
}

static float re4_absf(float v) {
    return v < 0.0f ? -v : v;
}

// atan2 sin libreria matematica (no esta enlazada). Error menor de 0.01 rad: de sobra para
// girar a un muñeco hacia donde anda.
static float re4_atan_small(float z) {
    float zz = z * z;
    return z * (0.995354f + zz * (-0.288679f + zz * 0.079331f));
}

static float re4_atan2f(float y, float x) {
    float ax = re4_absf(x);
    float ay = re4_absf(y);
    if (ax == 0.0f && ay == 0.0f) {
        return 0.0f;
    }
    if (ax >= ay) {
        float a = re4_atan_small(y / x);
        if (x < 0.0f) {
            a += (y >= 0.0f) ? 3.14159265f : -3.14159265f;
        }
        return a;
    }
    float a = 1.57079633f - re4_atan_small(x / y);
    if (y < 0.0f) {
        a -= 3.14159265f;
    }
    return a;
}

// Deja un angulo entre -pi y pi.
static float re4_wrapf(float a) {
    while (a > 3.14159265f) {
        a -= 6.28318531f;
    }
    while (a < -3.14159265f) {
        a += 6.28318531f;
    }
    return a;
}

// seno y coseno sin libreria matematica (no esta enlazada). Polinomio de sobra para apuntar
// un paso de caminar: el error es menor de una milesima.
static float re4_sinf(float a) {
    a = re4_wrapf(a);
    float a2 = a * a;
    return a * (1.0f + a2 * (-0.16666667f + a2 * (0.00833333f + a2 * -0.00019841f)));
}

static float re4_cosf(float a) {
    return re4_sinf(a + 1.57079633f);
}

// Direccion de la vtable de una clase por su nombre (la tabla de clases se armó al cargar
// el plugin: es la misma que sale en re4coop_log.txt).
static uintptr_t re4_vtable_of_class(const char *want) {
    for (int i = 0; i < g_ncen; i++) {
        if (g_cen[i].name < 0) {
            continue;
        }
        if (!re4_contains(re4_cen_name(i), want)) {
            continue;
        }
        return g_cen[i].addr;
    }
    return 0;
}

// Distancia sin libreria matematica (no hay sqrt enlazada): Newton desde la distancia al
// cuadrado da la raiz de sobra para comparar y para escribirla en el log.
static float re4_distf(float dx, float dz) {
    float d2 = dx * dx + dz * dz;
    if (d2 <= 0.0f) {
        return 0.0f;
    }
    float r = d2 > 1.0f ? d2 : 1.0f;
    for (int i = 0; i < 14; i++) {
        r = 0.5f * (r + d2 / r);
    }
    return r;
}

// Posicion de Leon, si se sabe: sirve para reconocer a la Ashley buena (va pegada a el).
static int re4_leon_pos(float *px, float *pz) {
    if (g_leon_live == 0 || !re4_readable((uint64_t)g_leon_live, 0x48)) {
        return 0;
    }
    float x = re4_bits_to_float(re4_field_bits(g_leon_live, 0x24));
    float z = re4_bits_to_float(re4_field_bits(g_leon_live, 0x44));
    if (re4_absf(x) >= RE4_ASH_XY_MAX || re4_absf(z) >= RE4_ASH_XY_MAX) {
        return 0;
    }
    *px = x;
    *pz = z;
    return 1;
}

// v1.28: cuanto esta girada la camara respecto a los ejes del mundo. No se sabe de antemano
// y no hace falta: en una ventana de medio segundo se compara hacia donde empujo el mando 1
// con hacia donde se fue Leon de verdad. La diferencia es el giro de la camara, y se va
// refrescando sola (si Leon gira la camara, el desfase se actualiza).
static void re4_cam_calib_tick(void) {
    float lxp = 0.0f;
    float lzp = 0.0f;
    if (!re4_leon_pos(&lxp, &lzp)) {
        g_cam_win = 0;
        return;
    }
    float sx = (float)g_p1_lx / 127.0f;
    float sy = (float)g_p1_ly / 127.0f;
    if (g_cam_win == 0) {
        g_cam_win = 1;
        g_cam_lx0 = lxp;
        g_cam_lz0 = lzp;
        g_cam_sx0 = sx;
        g_cam_sy0 = sy;
        return;
    }
    g_cam_win++;
    if (g_cam_win < RE4_CAM_WIN) {
        return;
    }
    float s1 = re4_distf(sx, sy);
    float s0 = re4_distf(g_cam_sx0, g_cam_sy0);
    float ddx = lxp - g_cam_lx0;
    float ddz = lzp - g_cam_lz0;
    float mv = re4_distf(ddx, ddz);
    int same = (g_cam_sx0 * sx + g_cam_sy0 * sy) > (0.85f * s0 * s1);
    if (s0 > 0.5f && s1 > 0.5f && same && mv > 100.0f && mv < 1200.0f) {
        float yaw = re4_wrapf(re4_atan2f(ddx, -ddz) - re4_atan2f(g_cam_sx0, g_cam_sy0));
        if (!g_cam_ok) {
            // v1.30: acumular la medida y fijar solo cuando 3 medidas coinciden (dentro de
            // 20 grados). Una sola medida puede salir ruidosa (Leon choca con una pared, la
            // camara se movio a medias...) y dejar los ejes cruzados para siempre. Con 3
            // medidas en direcciones distintas el ruido se cancela y el desfase queda bien.
            if (g_cam_nbuf < RE4_CAM_BUF) {
                g_cam_buf[g_cam_nbuf++] = yaw;
            } else {
                g_cam_buf[g_cam_bufpos] = yaw;
                g_cam_bufpos = (g_cam_bufpos + 1) % RE4_CAM_BUF;
            }
            // calcular media circular y dispersion de las medidas acumuladas
            float C = 0.0f, S = 0.0f;
            for (int ci = 0; ci < g_cam_nbuf; ci++) {
                C += re4_cosf(g_cam_buf[ci]);
                S += re4_sinf(g_cam_buf[ci]);
            }
            float mean = re4_atan2f(S, C);
            float maxdev = 0.0f;
            for (int ci = 0; ci < g_cam_nbuf; ci++) {
                float dev = re4_absf(re4_wrapf(g_cam_buf[ci] - mean));
                if (dev > maxdev) maxdev = dev;
            }
            int n = g_cam_nbuf;
            if (n >= 3 && maxdev < 0.349f) {   // 20 grados en radianes
                g_cam_yaw = mean;
                g_cam_ok = 1;
                LOGF("   camara: desfase aprendido %.0f grados (%d medidas, dispersion %.0f grados)\n",
                     mean * 57.2958f, n, maxdev * 57.2958f);
                LOGF("   camara FIJADA: ya no se actualiza mas\n");
                log_flush();
            } else if (n >= RE4_CAM_BUF) {
                // no se ponen de acuerdo: fijar en la mediana de lo acumulado como mejor
                // esfuerzo y seguir (mejor esto que quedarse sin camara).
                g_cam_yaw = mean;
                g_cam_ok = 1;
                LOGF("   camara: desfase aproximado %.0f grados (%d medidas, dispersion %.0f grados) FIJADO por mejor esfuerzo\n",
                     mean * 57.2958f, n, maxdev * 57.2958f);
                LOGF("   camara FIJADA: ya no se actualiza mas\n");
                log_flush();
            } else {
                LOGF("   camara: medida %.0f grados acumulada (%d/%d, dispersion %.0f grados)\n",
                     yaw * 57.2958f, n, 3, maxdev * 57.2958f);
                log_flush();
            }
        }
        // v1.30: una vez aprendido, el desfase queda FIJO. Para recalibrar (si giras mucho
        // la camara del juego) basta con salir y entrar al nivel.
    }
    g_cam_win = 1;
    g_cam_lx0 = lxp;
    g_cam_lz0 = lzp;
    g_cam_sx0 = sx;
    g_cam_sy0 = sy;
}

// Busca el objeto VIVO de Ashley: la memoria de trabajo del juego (heap) que tenga delante la
// vtable de cPlAshley (el objeto mismo, o un puntero a el).
// La v1.21 se bastaba con el primer acierto y acerto en una copia muerta del eboot. Ahora:
//   - solo se mira memoria >= 0x100000000 (Leon vive en 0x2xxxxxxxx; 0xd380a0 es el eboot),
//   - se exige una posicion con sentido (y de 1000, o x y z a la vez casi cero = no),
//   - si se sabe donde esta Leon gana la Ashley mas cercana a el (va pegada),
//   - se apuntan TODAS las candidatas en el log con su distancia a Leon.
#define RE4_ASH_PAGE_MAX 512
#define RE4_ASH_PTR_MAX  2000000L
#define RE4_ASH_LOOKUPS  400L
#define RE4_ASH_MGR_BYTES 0x400

static uintptr_t g_ash_pages[RE4_ASH_PAGE_MAX];
static int g_ash_npages;
static long g_ash_probes;

// ¿Se puede leer esta pagina de memoria? Se pregunta al sistema UNA vez por pagina y se
// apunta, asi no se hacen cientos de miles de preguntas en cada busqueda.
static int re4_ash_page_ok(uintptr_t page) {
    for (int i = 0; i < g_ash_npages; i++) {
        if (g_ash_pages[i] == page) {
            return 1;
        }
    }
    if (g_probe_fd < 0) {
        return 0;
    }
    if (g_ash_npages >= RE4_ASH_PAGE_MAX) {
        g_ash_npages = 0;      // se recicla (la memoria del juego cambia al cambiar de nivel)
    }
    if (!re4_readable((uint64_t)page, 0x1000)) {
        return 0;
    }
    g_ash_probes++;
    g_ash_pages[g_ash_npages++] = page;
    return 1;
}

// ¿Se puede leer un trozo que empieza en "a" y mide "len" bytes? (puede cruzar de pagina)
static int re4_ash_ok(uintptr_t a, size_t len) {
    uintptr_t first = a & ~(uintptr_t)0xfff;
    uintptr_t last = (a + (uintptr_t)len - 1) & ~(uintptr_t)0xfff;
    if (!re4_ash_page_ok(first)) {
        return 0;
    }
    if (last != first && !re4_ash_page_ok(last)) {
        return 0;
    }
    return 1;
}

// Motivo por el que un objeto no vale como candidato. Se escribe en el log para que una
// busqueda que falla diga POR QUE falla, en vez de callarse.
static const char *re4_ash_why(int why) {
    switch (why) {
        case 1:  return "no se puede leer su memoria";
        case 2:  return "la clase no coincide";
        case 3:  return "repetida o ya hay demasiadas";
        case 4:  return "coordenadas sin sentido";
        default: return "vale";
    }
}

// Apunta una candidata si su objeto empieza por una tabla de clase "Ashley" y su posicion
// tiene sentido (descarta valores de relleno y copias rotas). "why" dice el motivo si no vale.
static int re4_ash_add(uintptr_t obj, uintptr_t slot, uintptr_t vt, uintptr_t *cand,
                       uintptr_t *cslot, float *cx, float *cy, float *cz, int *nc, int *why) {
    if (why != NULL) {
        *why = 0;
    }
    if (obj == 0 || !re4_ash_ok(obj, DET_BYTES)) {
        if (why != NULL) {
            *why = 1;
        }
        return 0;
    }
    if (*(volatile uint64_t *)obj != (uint64_t)vt) {
        if (why != NULL) {
            *why = 2;
        }
        return 0;
    }
    for (int i = 0; i < *nc; i++) {
        if (cand[i] == obj) {
            if (why != NULL) {
                *why = 3;
            }
            return 0;
        }
    }
    if (*nc >= RE4_ASH_MAXC) {
        if (why != NULL) {
            *why = 3;
        }
        return 0;
    }
    float x = re4_bits_to_float(*(volatile uint32_t *)(obj + 0x24));
    float y = re4_bits_to_float(*(volatile uint32_t *)(obj + 0x28));
    float z = re4_bits_to_float(*(volatile uint32_t *)(obj + 0x44));
    if (!(re4_absf(x) < RE4_ASH_XY_MAX) || !(re4_absf(z) < RE4_ASH_XY_MAX) ||
        !(re4_absf(y) < RE4_ASH_Y_MAX)) {
        if (why != NULL) {
            *why = 4;
        }
        return 0;
    }
    if (re4_absf(x) < 1.0f && re4_absf(z) < 1.0f) {
        if (why != NULL) {
            *why = 4;
        }
        return 0;    // eso no es una posicion en el mapa
    }
    cand[*nc] = obj;
    cslot[*nc] = slot;
    cx[*nc] = x;
    cy[*nc] = y;
    cz[*nc] = z;
    (*nc)++;
    return 1;
}

// ---- v1.24: comprobar que el muñeco esta VIVO antes de engancharlo ----
//
// La 1.23 se quedaba con la primera candidata aunque no se moviera ("cambia=0") y ahi estuvo
// el fallo de la prueba: ese objeto era una plantilla dormida del juego. Se le empujaba la
// posicion 120 veces por segundo, el juego no la movia por su cuenta, no aparecia nadie... y
// la camara temblaba porque algo la estaba leyendo. Ahora, antes de aceptar a nadie, se mira
// si su memoria cambia sola (un personaje vivo respira y se anima cada frame) y se comprueba
// que este cerca de Leon, que ya se sabe donde esta tambien en modo juego.
#define RE4_ASH_LIFE_BYTES 0x200
#define RE4_VT_LEON       0x0000000000d28500ULL   // la de Leon (medida en la v1.05)
#define RE4_LEON_SLOT_A   0x0000000000d58ee0ULL   // las dos ranuras que lo tienen (v1.05)
#define RE4_LEON_SLOT_B   0x0000000000ea5b10ULL
#define RE4_ASH_NEAR      6000.0f    // Ashley nunca esta a mas de esto de Leon
#define RE4_ASH_NEAREST   1500.0f    // dormida solo se acepta si esta pegada a el
#define RE4_ASH_PUSH_MIN  20.0f      // en 1 s de empujones tiene que moverse al menos esto

static uintptr_t g_ash_banned;      // objeto que ya se demostro que no obedece
static long g_ash_ticks;            // vuelta del hilo (para contar el minuto de castigo)
static long g_ash_ban_tick = -1;    // cuando se castigo a ese objeto
#define RE4_ASH_BAN_TICKS ((long)RE4_ASH_HZ * 60L)   // 1 minuto de castigo, luego se reintenta

// Cuantos bytes de su memoria cambian solos en 150 ms. Un muñeco vivo nunca da 0.
static int re4_ash_alive(uintptr_t obj, int fast) {
    unsigned char a0[RE4_ASH_LIFE_BYTES];
    unsigned char a1[RE4_ASH_LIFE_BYTES];
    int diff = 0;
    if (!re4_ash_ok(obj, RE4_ASH_LIFE_BYTES)) {
        return -1;
    }
    for (int k = 0; k < RE4_ASH_LIFE_BYTES; k++) {
        a0[k] = *(volatile unsigned char *)(obj + (uintptr_t)k);
    }
    if (fast) {
        re4_usleep(150000u);
    } else {
        re4_sleep(1);
    }
    for (int k = 0; k < RE4_ASH_LIFE_BYTES; k++) {
        a1[k] = *(volatile unsigned char *)(obj + (uintptr_t)k);
        if (a1[k] != a0[k]) {
            diff++;
        }
    }
    return diff;
}

// ¿El objeto es de esa clase y su posicion tiene sentido?
static int re4_ash_obj_ok(uintptr_t obj, uintptr_t vt, float *px, float *pz) {
    if (obj == 0 || !re4_ash_ok(obj, 0x48)) {
        return 0;
    }
    if (*(volatile uint64_t *)obj != (uint64_t)vt) {
        return 0;
    }
    float x = re4_bits_to_float(*(volatile uint32_t *)(obj + 0x24));
    float y = re4_bits_to_float(*(volatile uint32_t *)(obj + 0x28));
    float z = re4_bits_to_float(*(volatile uint32_t *)(obj + 0x44));
    if (!(re4_absf(x) < RE4_ASH_XY_MAX) || !(re4_absf(z) < RE4_ASH_XY_MAX)) {
        return 0;
    }
    if (!(re4_absf(y) < RE4_ASH_Y_MAX)) {
        return 0;
    }
    if (re4_absf(x) < 1.0f && re4_absf(z) < 1.0f) {
        return 0;
    }
    if (px != NULL) {
        *px = x;
    }
    if (pz != NULL) {
        *pz = z;
    }
    return 1;
}

// Leon en modo juego, sin reconocimiento: se leen las dos ranuras del juego que lo tienen
// (apuntadas en la v1.05) y se comprueba que el objeto es de su clase. Si no estan, se barre
// por ultimo recurso buscando un objeto de su clase. Sirve para descartar Ashleys de pega:
// la de verdad va al lado de el.
static uintptr_t re4_leon_known(void) {
    if (g_leon_live != 0 && re4_ash_obj_ok(g_leon_live, (uintptr_t)RE4_VT_LEON, NULL, NULL)) {
        return g_leon_live;
    }
    uintptr_t slots[2];
    slots[0] = (uintptr_t)RE4_LEON_SLOT_A;
    slots[1] = (uintptr_t)RE4_LEON_SLOT_B;
    for (int i = 0; i < 2; i++) {
        if (!re4_ash_ok(slots[i], 8)) {
            continue;
        }
        uint64_t v = *(volatile uint64_t *)slots[i];
        if (v < 0x100000000ULL || re4_in_module(v)) {
            continue;
        }
        if (re4_ash_obj_ok((uintptr_t)v, (uintptr_t)RE4_VT_LEON, NULL, NULL)) {
            g_leon_live = (uintptr_t)v;
            return g_leon_live;
        }
    }
    long left = 60000;
    for (int s = 0; s < g_nseg && left > 0; s++) {
        Seg *sg = &g_seg[s];
        if (sg->p == NULL || sg->n < 8 || !(sg->prot & 2) || (sg->prot & 4)) {
            continue;
        }
        const unsigned char *b = sg->p;
        for (size_t off = 0; off + 8 <= sg->n; off += 8) {
            if (--left <= 0) {
                break;
            }
            uint64_t v = re4_rd64(b + off);
            if ((v & 7) != 0 || v < 0x100000000ULL || v >= 0x0000080000000000ULL) {
                continue;
            }
            if (re4_in_module(v)) {
                continue;
            }
            if (!re4_ash_obj_ok((uintptr_t)v, (uintptr_t)RE4_VT_LEON, NULL, NULL)) {
                continue;
            }
            g_leon_live = (uintptr_t)v;
            return g_leon_live;
        }
    }
    return 0;
}

// Busca el objeto VIVO de Ashley mirando los punteros del propio juego: cada ranura del eboot
// que apunta a la memoria de trabajo se prueba, y si el objeto al que apunta empieza por la
// tabla de cPlAshley, es una candidata. Despues se queda con la que cambia sola (la viva).
// Segunda vuelta: si el objeto es un gestor del juego (cMgr, cPlayer, cSub...), se mira dentro
// de el por si Ashley esta apuntada ahi y no en una ranura suelta.
// Cuando una clase nueva aparece con coordenadas que no cuadran, se vuelca tal cual lo que
// hay en los campos que usamos como posicion. Asi el log dice donde esta de verdad x, y, z
// sin tener que adivinar en otra version.
static void re4_ash_dump(uintptr_t obj) {
    if (!re4_ash_ok(obj, 0x60) || !re4_ash_ok(obj, 0xb8)) {
        LOGF(" (no se puede leer)\n");
        return;
    }
    LOGF(" +0x20=%.2f +0x24=%.2f +0x28=%.2f +0x2c=%.2f +0x40=%.2f +0x44=%.2f +0x48=%.2f +0x4c=%.2f +0xb4=%.3f\n",
         re4_bits_to_float(re4_field_bits(obj, 0x20)),
         re4_bits_to_float(re4_field_bits(obj, 0x24)),
         re4_bits_to_float(re4_field_bits(obj, 0x28)),
         re4_bits_to_float(re4_field_bits(obj, 0x2c)),
         re4_bits_to_float(re4_field_bits(obj, 0x40)),
         re4_bits_to_float(re4_field_bits(obj, 0x44)),
         re4_bits_to_float(re4_field_bits(obj, 0x48)),
         re4_bits_to_float(re4_field_bits(obj, 0x4c)),
         re4_bits_to_float(re4_field_bits(obj, 0xb4)));
}

// ---- v1.27: buscar OTRA copia de su posicion y probarlas ----
//
// La 1.26 demostro dos cosas a la vez: el mando 2 GIRA a Ashley (el angulo +0xb4 obedece y
// se queda) pero no la mueve. Se escribio +0x24/+0x44 miles de veces, el juego reescribio
// casi la mitad, y en un segundo de empujones se movio entre 0.4 y 15 unidades en vez de
// 1100. Conclusion: +0x24/+0x44 no son "su sitio", son una copia que el juego recalcula en
// cada frame; el sitio de verdad esta en otro campo del mismo objeto.
// Lo que hace la 1.27: vuelca el objeto, busca campos que valgan exactamente lo mismo que su
// X y su Z (con la misma separacion que la pareja conocida) y los prueba uno por uno mientras
// el stick izquierdo del mando 2 este empujando. Si una copia obedece, Ashley anda.
// Ademas deja en el log que campos cambian solos mientras ella anda: con eso se ve donde
// guarda el juego su velocidad y su destino, sin tener que adivinar en otra version.
#define RE4_ASH_MAP_BYTES 0x200
#define RE4_ASH_COPY_MAX  4

static uint32_t g_ash_map[RE4_ASH_MAP_BYTES / 4];
static int g_ash_map_ok;
static uintptr_t g_ash_copy_off[RE4_ASH_COPY_MAX];
static int g_ash_copy_str[RE4_ASH_COPY_MAX];
static int g_ash_ncopies;
static int g_ash_copy_i;
static unsigned long g_ash_copy_writes;
static unsigned long g_ash_copy_moves;    // veces que la copia movio a Ashley de verdad

static float re4_ash_f(uintptr_t obj, int off) {
    return re4_bits_to_float(re4_field_bits(obj, off));
}

// Vuelca los primeros 0x200 bytes del objeto, en hexadecimal y en float, para poder leer a
// mano en el log donde esta cada cosa.
static void re4_ash_map_log(uintptr_t obj) {
    if (!re4_ash_ok(obj, RE4_ASH_MAP_BYTES)) {
        LOGF("   (el mapa de campos de Ashley no se puede leer)\n");
        return;
    }
    LOGF("   mapa de Ashley: +0x000 a +0x%03x, 8 campos por linea (hex(float))\n",
         RE4_ASH_MAP_BYTES - 4);
    for (int base = 0; base < RE4_ASH_MAP_BYTES; base += 0x20) {
        LOGF("   +0x%03x:", base);
        for (int k = 0; k < 8; k++) {
            uint32_t v = re4_field_bits(obj, base + k * 4);
            LOGF(" %08x(%.1f)", v, re4_bits_to_float(v));
        }
        LOGF("\n");
    }
}

// Busca campos que valgan lo mismo que su X y, separados por la misma distancia que la pareja
// conocida, lo mismo que su Z. Cada uno es una copia de la posicion y se probara al empujar.
static void re4_ash_map_scan(uintptr_t obj, float cx, float cz) {
    static const int strides[3] = {0x20, 0x18, 0x08};
    g_ash_ncopies = 0;
    g_ash_copy_i = 0;
    if (!re4_ash_ok(obj, RE4_ASH_MAP_BYTES)) {
        LOGF("   copias: no se puede leer el objeto\n");
        return;
    }
    for (int s = 0; s < 3; s++) {
        int st = strides[s];
        for (int off = 0; off + st < RE4_ASH_MAP_BYTES; off += 4) {
            if (off == 0x24 && st == 0x20) {
                continue;                  // esta es la de siempre
            }
            float v = re4_ash_f(obj, off);
            if (!(re4_absf(v - cx) <= 1.5f)) {
                continue;
            }
            float w = re4_ash_f(obj, off + st);
            if (!(re4_absf(w - cz) <= 1.5f)) {
                continue;
            }
            LOGF("   COPIA de la posicion: +0x%03x=%.1f  +0x%03x=%.1f\n", off, v, off + st, w);
            if (g_ash_ncopies < RE4_ASH_COPY_MAX) {
                g_ash_copy_off[g_ash_ncopies] = (uintptr_t)off;
                g_ash_copy_str[g_ash_ncopies] = st;
                g_ash_ncopies++;
            }
        }
    }
    if (g_ash_ncopies == 0) {
        LOGF("   copias: ninguna en los primeros 0x%x bytes (la de siempre es +0x24/+0x44)\n",
             RE4_ASH_MAP_BYTES);
    } else {
        LOGF("   copias: %d. Se probaran una por una al empujar el stick izquierdo\n",
             g_ash_ncopies);
    }
}

// La copia que se esta probando ahora. Devuelve 0 si no hay ninguna.
static int re4_ash_copy_now(uintptr_t *px, uintptr_t *pz) {
    if (g_ash_ncopies <= 0) {
        return 0;
    }
    if (g_ash_copy_i < 0 || g_ash_copy_i >= g_ash_ncopies) {
        g_ash_copy_i = 0;
    }
    if (px != NULL) {
        *px = g_ash_copy_off[g_ash_copy_i];
    }
    if (pz != NULL) {
        *pz = g_ash_copy_off[g_ash_copy_i] + (uintptr_t)g_ash_copy_str[g_ash_copy_i];
    }
    return 1;
}

// Cada 5 s: que campos del objeto han cambiado solos. Ahi se ve donde lleva el juego su
// movimiento (velocidad, destino, estado) sin tener que adivinarlo.
static void re4_ash_map_diff(uintptr_t obj) {
    if (!re4_ash_ok(obj, RE4_ASH_MAP_BYTES)) {
        return;
    }
    if (!g_ash_map_ok) {
        for (int i = 0; i < RE4_ASH_MAP_BYTES / 4; i++) {
            g_ash_map[i] = re4_field_bits(obj, i * 4);
        }
        g_ash_map_ok = 1;
        return;
    }
    int n = 0;
    int shown = 0;
    for (int i = 0; i < RE4_ASH_MAP_BYTES / 4; i++) {
        uint32_t v = re4_field_bits(obj, i * 4);
        if (v == g_ash_map[i]) {
            continue;
        }
        n++;
        if (shown < 6) {
            LOGF("   cambia +0x%03x: %08x(%.1f) -> %08x(%.1f)\n", i * 4,
                 g_ash_map[i], re4_bits_to_float(g_ash_map[i]), v, re4_bits_to_float(v));
            shown++;
        }
        g_ash_map[i] = v;
    }
    if (n > 0) {
        LOGF("   %d campo(s) de Ashley cambiados solos desde la ultima vez\n", n);
    }
}

static uintptr_t re4_ashley_find(uintptr_t vt, int fast) {
    (void)vt;
    g_scan_n++;
    uintptr_t cand[RE4_ASH_MAXC];
    uintptr_t cslot[RE4_ASH_MAXC];
    uintptr_t cvt[RE4_ASH_MAXC];
    float c_x[RE4_ASH_MAXC];
    float c_y[RE4_ASH_MAXC];
    float c_z[RE4_ASH_MAXC];
    int nc = 0;
    int dumps = 0;
    long tried = 0;
    re4_pc_reset();
    long lookups = 0;
    long probes0 = g_ash_probes;
    int in_mgr = 0;
    int have_leon = 0;
    float lx = 0.0f;
    float lz = 0.0f;
    re4_leon_known();          // v1.24: Leon tambien en modo juego
    have_leon = re4_leon_pos(&lx, &lz);

    for (int s = 0; s < g_nseg; s++) {
        Seg *sg = &g_seg[s];
        if (sg->p == NULL || sg->n < 8 || !(sg->prot & 2) || (sg->prot & 4)) {
            continue;   // solo los datos escribibles del juego (donde estan las ranuras)
        }
        const unsigned char *b = sg->p;
        size_t n = sg->n;
        for (size_t off = 0; off + 8 <= n; off += 8) {
            uint64_t v = re4_rd64(b + off);
            if ((v & 7) != 0 || v < 0x100000000ULL || v >= 0x0000080000000000ULL) {
                continue;   // alineado y fuera del eboot: puede ser un objeto de la partida
            }
            if (re4_in_module(v)) {
                continue;   // dentro del propio eboot: copias plantilla, no muñecos vivos
            }
            if (tried >= RE4_ASH_PTR_MAX) {
                break;
            }
            tried++;
            if (((uintptr_t)v & 0xfff) > 0xff8) {
                continue;   // justo en el borde de una pagina: no me arriesgo
            }
            if (!re4_ash_page_ok((uintptr_t)v & ~(uintptr_t)0xfff)) {
                continue;
            }
            uint64_t q = *(volatile uint64_t *)(uintptr_t)v;
            re4_pc_note(q, (uintptr_t)v);
            if (re4_ash_class(q)) {
                // v1.26: vale cualquier clase con "Ashley" en el nombre, y se comprueba en el
                // momento mirando el NOMBRE de la clase (no una lista hecha antes).
                int why = 0;
                if (re4_ash_add((uintptr_t)v, (uintptr_t)(b + off), (uintptr_t)q, cand, cslot,
                                c_x, c_y, c_z, &nc, &why)) {
                    cvt[nc - 1] = (uintptr_t)q;
                    LOGF("   Ashley vista en la escena: clase=%s obj=0x%llx slot=0x%llx x=%.1f z=%.1f\n",
                         re4_ash_vt_name((uintptr_t)q), (unsigned long long)v,
                         (unsigned long long)(b + off), c_x[nc - 1], c_z[nc - 1]);
                } else if (dumps < 6) {
                    dumps++;
                    LOGF("   Ashley: objeto 0x%llx de la clase %s no vale (%s):",
                         (unsigned long long)v, re4_ash_vt_name((uintptr_t)q), re4_ash_why(why));
                    re4_ash_dump((uintptr_t)v);
                }
                continue;
            }
            // Segunda vuelta: ¿el objeto es un gestor? Entonces se mira dentro de el.
            if (lookups >= RE4_ASH_LOOKUPS || q < (uint64_t)g_base || q >= 0x100000000ULL ||
                re4_in_code(q)) {
                continue;
            }
            lookups++;
            int ci = re4_find_cen(q);
            if (ci < 0 || g_cen[ci].name < 0) {
                continue;
            }
            const char *nm = re4_cen_name(ci);
            if (!re4_contains(nm, "Mgr") && !re4_contains(nm, "Manager") &&
                !re4_contains(nm, "Player") && !re4_contains(nm, "cSub")) {
                continue;
            }
            if (!re4_ash_ok((uintptr_t)v, RE4_ASH_MGR_BYTES)) {
                continue;
            }
            for (uintptr_t k = 0; k + 8 <= (uintptr_t)RE4_ASH_MGR_BYTES; k += 8) {
                uint64_t w = *(volatile uint64_t *)((uintptr_t)v + k);
                if ((w & 7) != 0 || w < 0x100000000ULL || w >= 0x0000080000000000ULL) {
                    continue;
                }
                if (re4_in_module(w) || ((uintptr_t)w & 0xfff) > 0xff8) {
                    continue;
                }
                if (!re4_ash_page_ok((uintptr_t)w & ~(uintptr_t)0xfff)) {
                    continue;
                }
                uint64_t wq = *(volatile uint64_t *)(uintptr_t)w;
                if (re4_ash_class(wq)) {
                    int why = 0;
                    if (re4_ash_add((uintptr_t)w, (uintptr_t)v + k, (uintptr_t)wq, cand, cslot,
                                    c_x, c_y, c_z, &nc, &why)) {
                        cvt[nc - 1] = (uintptr_t)wq;
                        in_mgr++;
                        LOGF("   Ashley vista dentro de un gestor: clase=%s obj=0x%llx x=%.1f z=%.1f\n",
                             re4_ash_vt_name((uintptr_t)wq), (unsigned long long)w,
                             c_x[nc - 1], c_z[nc - 1]);
                    }
                }
            }
        }
    }
    // v1.26: red de seguridad. Lo que el censo ha visto como clase "Ashley" tambien cuenta,
    // aunque la vuelta de arriba se lo haya saltado. Asi, si el censo dice que hay una
    // cSubAshley delante, esa cSubAshley es candidata SIEMPRE, sin depender de ninguna lista.
    for (int i = 0; i < g_pc_n; i++) {
        if (!re4_contains(re4_ash_vt_name(g_pc_vt[i]), "Klaus")) {
            continue;
        }
        for (int k = 0; k < RE4_PC_OBJ && k < g_pc_cnt[i]; k++) {
            uintptr_t o = g_pc_obj[i][k];
            int why = 0;
            if (re4_ash_add(o, 0, g_pc_vt[i], cand, cslot, c_x, c_y, c_z, &nc, &why)) {
                cvt[nc - 1] = g_pc_vt[i];
                LOGF("   Ashley (del censo): clase=%s obj=0x%llx x=%.1f z=%.1f\n",
                     re4_ash_vt_name(g_pc_vt[i]), (unsigned long long)o,
                     c_x[nc - 1], c_z[nc - 1]);
            } else if (why != 3) {
                LOGF("   Ashley (del censo): obj=0x%llx no vale (%s)\n",
                     (unsigned long long)o, re4_ash_why(why));
            }
        }
    }
    LOGF("   Ashley: %ld punteros mirados, %ld gestores, %ld paginas probadas, %d candidatas (%d dentro de un gestor)\n",
         tried, lookups, g_ash_probes - probes0, nc, in_mgr);
    re4_pc_report(have_leon, lx, lz, (g_scan_n % 4) == 1);
    if (nc == 0) {
        return 0;
    }

    // v1.24: la de verdad es la que se mueve SOLA. Se mira su memoria (0x200 bytes) con 150 ms
    // de diferencia: un muñeco vivo respira y se anima; una plantilla dormida no cambia ni un
    // byte. En la 1.23, cuando ninguna cambiaba, se elegia la primera de todas: ese fue el
    // fallo (Ashley de pega, camara temblando y nadie a los mandos).
    int best = -1;
    float best_d = 0.0f;
    int best_diff = 0;
    int alive = 0;
    int asleep = 0;
    for (int i = 0; i < nc; i++) {
        if (cand[i] == g_ash_banned) {
            // v1.26: el castigo dura un minuto. Si la escena cambia (o el objeto cambia de
            // comportamiento) se vuelve a probar, en vez de perder a Ashley para siempre.
            if (g_ash_ban_tick >= 0 && (g_ash_ticks - g_ash_ban_tick) >= RE4_ASH_BAN_TICKS) {
                LOGF("   Ashley candidata: obj=0x%llx ya paso su minuto de castigo, se prueba otra vez\n",
                     (unsigned long long)cand[i]);
                g_ash_banned = 0;
                g_ash_ban_tick = -1;
            } else {
                LOGF("   Ashley candidata: obj=0x%llx ya se probo y no obedece (se salta)\n",
                     (unsigned long long)cand[i]);
                continue;
            }
        }
        int diff = re4_ash_alive(cand[i], fast);
        if (diff < 0) {
            continue;
        }
        float d = have_leon ? re4_distf(c_x[i] - lx, c_z[i] - lz) : -1.0f;
        LOGF("   Ashley candidata: clase=%s slot=0x%llx obj=0x%llx x=%.1f y=%.1f z=%.1f cambia=%d d_leon=%.0f\n",
             re4_ash_vt_name(cvt[i]), (unsigned long long)cslot[i],
             (unsigned long long)cand[i], c_x[i], c_y[i], c_z[i], diff, d);
        if (have_leon && d > RE4_ASH_NEAR) {
            LOGF("      descartada: a %.0f de Leon, demasiado lejos para ser ella\n", d);
            continue;
        }
        if (diff >= 2) {
            alive++;
            if (best < 0 || (have_leon && d < best_d) || (!have_leon && diff > best_diff)) {
                best = i;
                best_d = d;
                best_diff = diff;
            }
        } else {
            asleep++;
        }
    }
    LOGF("   Ashley: %d vivas, %d dormidas, %d candidatas\n", alive, asleep, nc);
    if (best < 0 && have_leon) {
        // Ninguna se mueve sola: solo se prueba una dormida si esta PEGADA a Leon (puede ser
        // ella en una pose quieta). El vigilante de los empujones la suelta en 3 s si no
        // obedece, asi que no hay peligro de quedarse sin controlar a nadie.
        float bd = 0.0f;
        for (int i = 0; i < nc; i++) {
            if (cand[i] == g_ash_banned) {
                continue;
            }
            float d = re4_distf(c_x[i] - lx, c_z[i] - lz);
            if (d > RE4_ASH_NEAREST) {
                continue;
            }
            if (best < 0 || d < bd) {
                best = i;
                bd = d;
            }
        }
        if (best >= 0) {
            best_d = bd;
            LOGF("   Ashley dormida: pruebo la que esta pegada a Leon (d=%.0f); si no obedece la suelto\n",
                 bd);
        }
    }
    if (best < 0) {
        LOGF("   Ashley: ninguna utilizable ahora (el mando 2 sigue con Leon, como en la 1.20)\n");
        return 0;
    }
    LOGF("   Ashley elegida: clase=%s slot=0x%llx obj=0x%llx (d_leon=%.0f)\n",
         re4_ash_vt_name(cvt[best]), (unsigned long long)cslot[best],
         (unsigned long long)cand[best], best_d);
    g_ash_pick_vt = cvt[best];
    return cand[best];
}

static int re4_ashley_valid(void) {
    if (g_ash_obj == 0) {
        return 0;
    }
    if (!re4_ash_ok(g_ash_obj, 8)) {
        return g_probe_fd < 0;   // si ya no se puede comprobar, no se suelta
    }
    return *(volatile uint64_t *)(uintptr_t)g_ash_obj == (uint64_t)g_ash_vt;
}

// ---- v1.35/1.36: CREAR A KRAUSER EN EL PROLOGO (modo laboratorio) ----
//
// El constructor, leido en la sonda de la 1.34, es de lo mas simple:
//
//     55                  push rbp
//     48 89 e5            mov  rbp,rsp
//     41 56               push r14
//     53                  push rbx
//     48 89 fb            mov  rbx,rdi        <- rdi = el bloque de memoria del objeto
//     e8 ...              call +0x361da0      <- preparar lo comun a todos los personajes
//     48 8d 05 ...        lea  rax,[vtable]
//     48 83 c0 10         add  rax,0x10
//     48 89 03            mov  [rbx],rax      <- su tabla de clase
//     ...
//
// O sea: `void crear_krauser(void *memoria)`. La 1.35 le dio un bloque del PROPIO PLUGIN y el
// juego se cayo al instante dentro de esa llamada. La 1.36, en vez de llamarlo, le paso al
// fabricante una direccion mal calculada y el juego se cayo igual. Dos caidas seguidas por el
// mismo motivo de fondo: llamar a ciegas a funciones del juego cuyo argumento no se conoce bien.
//
// La 1.37 cambia de metodo: NO LLAMA A NADA. Solo lee la tabla de clases del juego (la que el
// fabricante recorre) y la escribe en el log, entrada por entrada y con cada valor puesto nombre.
// Asi se ve cual es la entrada de cPlKlauser, cuanto mide y quien la crea, sin ningun riesgo.
//
// AVISO: se pulsa a mano con el combo, no sale solo.
#define RE4_BTN_L3 0x00000002u   // clic del stick izquierdo
#define RE4_BTN_L1 0x00000400u
#define RE4_BTN_R1 0x00000800u

static int g_spawn_done;      // ya se intento una vez (no se repite)
static int g_combo_prev;      // el combo estaba pulsado en la comprobacion anterior
static int g_combo2_prev;     // lo mismo para el combo de deshacer (v1.38)

// v1.36: un personaje del juego vive en la memoria del juego, asi que su tabla de clase (su
// primer campo) tiene que caer dentro del propio juego. Si no cae ahi, no es un personaje y no
// se toca: mejor quedarse sin Krauser que romper la partida.
static int re4_looks_like_object(uint64_t vt) {
    return vt >= (uint64_t)g_base && vt < (uint64_t)g_base + 0x00a00000ULL;
}

// ---- v1.37: EL MAPA DE LA CLASE (solo lectura, no se llama a nada del juego) ----
//
// La 1.36 se cayo al instante. El motivo estaba en la cuenta de una direccion: al "lea" hay que
// sumarle el desplazamiento sobre la direccion REAL de la instruccion, no sobre la base del
// juego. Con la cuenta mal, el fabricante recibio una direccion de CODIGO en vez de la tabla de
// datos que espera, hizo [rdi+0x10] y el juego se cayo.
//
// Con la cuenta bien, la tabla de clases del juego es un dato que se puede LEER: dice cuantas
// clases hay, cuanto mide cada entrada y donde empiezan. Cada entrada es una clase, con lo que
// la crea y lo que mide. Todo eso se vuelca aqui, entrada por entrada y con cada valor puesto
// nombre (si es una tabla de clase conocida, si es codigo, si es un dato). Con ese mapa se ve la
// entrada de cPlKlauser sin tocar nada y sin riesgo de caida.
#define RE4_KLAUSER_VTABLE 0x000d28410ULL
#define RE4_LEON_VTABLE    0x000d28500ULL
#define RE4_KLAUSER_THUNK  0x000371920ULL
#define RE4_MAP_MAX        48
#define RE4_MAP_SITES      6

// Lee 8 bytes si esa direccion se puede leer (se prueba copiandolos a un archivo, sin riesgo).
static int re4_qword(uintptr_t a, uint64_t *out) {
    if (!re4_readable((uint64_t)a, 8)) {
        return 0;
    }
    *out = re4_rd64((const unsigned char *)a);
    return 1;
}

static uint32_t re4_dword(uintptr_t a) {
    return (uint32_t)re4_rd32((const unsigned char *)a);
}

static void re4_hex_dump(uintptr_t a, int n, const char *label) {
    int ok = re4_readable((uint64_t)a, (size_t)n);
    LOGF("   %s: 0x%llx (%d bytes)%s\n", label, (unsigned long long)a, n,
         ok ? "" : "  <- NO SE PUEDE LEER");
    if (!ok) {
        return;
    }
    for (int i = 0; i < n; i += 16) {
        LOGF("      +%03x:", i);
        for (int k = 0; k < 16 && i + k < n; k++) {
            LOGF(" %02x", (unsigned int)*(const unsigned char *)(a + (uintptr_t)(i + k)));
        }
        LOGF("\n");
    }
}

// Le pone nombre a un dato de la tabla: la clase si es una tabla de clase conocida, el
// desplazamiento si es codigo, y si es un dato del juego su desplazamiento.
static void re4_tag_value(uint64_t v) {
    if (v == (uint64_t)g_base + RE4_KLAUSER_VTABLE) {
        LOGF(" KRAUSER(tabla)");
        return;
    }
    if (v == (uint64_t)g_base + RE4_LEON_VTABLE) {
        LOGF(" LEON(tabla)");
        return;
    }
    if (v == (uint64_t)g_base + RE4_KLAUSER_THUNK) {
        LOGF(" CREADOR");
        return;
    }
    for (int i = 0; i < g_ncen; i++) {
        if ((uint64_t)g_cen[i].addr == v) {
            LOGF(" tabla:%s", re4_cen_name(i));
            return;
        }
    }
    if (re4_in_code(v)) {
        LOGF(" codigo:+0x%llx", (unsigned long long)(v - (uint64_t)g_base));
        return;
    }
    if (re4_in_module(v)) {
        LOGF(" datos:+0x%llx", (unsigned long long)(v - (uint64_t)g_base));
    }
}

// Vuelca la tabla de clases: cabecera, y luego sus entradas con cada dato puesto nombre.
static void re4_registry_report(uintptr_t leon) {
    uintptr_t reg = re4_lea_target(g_base + RE4_REG_LEA);
    uintptr_t arr = 0;
    uint64_t vt = 0;
    uint64_t arrv = 0;
    uint32_t cnt = 0;
    uint32_t step = 0;

    LOGF("\n== REGISTRO DE CLASES v1.37: la tabla que recibe el fabricante ==\n");
    if (reg == 0) {
        LOGF("   no pude leer el lea de +0x%llx: nada que hacer\n",
             (unsigned long long)RE4_REG_LEA);
        return;
    }
    LOGF("   el lea de +0x%llx apunta a 0x%llx (+0x%llx desde la base)\n",
         (unsigned long long)RE4_REG_LEA, (unsigned long long)reg,
         (unsigned long long)(reg - g_base));
    if (!re4_qword(reg, &vt) || !re4_qword(reg + 8, &arrv)) {
        LOGF("   no puedo leer la tabla; me quedo aqui\n");
        return;
    }
    arr = (uintptr_t)arrv;
    cnt = re4_dword(reg + 0x10);
    step = re4_dword(reg + 0x14);
    LOGF("   vtable de la tabla=0x%llx", (unsigned long long)vt);
    re4_tag_value(vt);
    LOGF("\n   entradas=0x%llx  cuantas=%u  cuanto mide cada una=%u\n",
         (unsigned long long)arr, cnt, step);
    re4_hex_dump(reg, 0x40, "la tabla entera");
    log_flush();
    if (arr == 0 || cnt == 0 || cnt > 4096 || step < 0x10 || step > 0x400 ||
        !re4_readable((uint64_t)arr, (size_t)step)) {
        LOGF("   (esos numeros no me cuadran para recorrerla; me quedo con el volcado)\n");
    } else {
        LOGF("\n   entradas de la tabla (cada valor, con su nombre si lo tiene):\n");
        for (uint32_t i = 0; i < cnt && i < RE4_MAP_MAX; i++) {
            uintptr_t e = arr + (uintptr_t)((uint64_t)i * (uint64_t)step);
            uint64_t q[4];
            if (!re4_readable((uint64_t)e, (size_t)step)) {
                LOGF("   [%02u] 0x%llx (no se puede leer); paro\n", i,
                     (unsigned long long)(e - g_base));
                break;
            }
            for (int k = 0; k < 4; k++) {
                q[k] = 0;
                re4_qword(e + (uintptr_t)(k * 8), &q[k]);
            }
            LOGF("   [%02u] +0x%llx:", i, (unsigned long long)(e - g_base));
            for (int k = 0; k < 4; k++) {
                LOGF(" %016llx", (unsigned long long)q[k]);
            }
            for (int k = 0; k < 4; k++) {
                re4_tag_value(q[k]);
            }
            LOGF("\n");
            if ((i % 8) == 7) {
                log_flush();
            }
        }
        if (cnt > RE4_MAP_MAX) {
            LOGF("   (solo las %d primeras de %u)\n", RE4_MAP_MAX, cnt);
        }
    }
    log_flush();

    // El gestor que mira el constructor. Si esta vacio, el prologo todavia no lo tiene, y por eso
    // el constructor se cayo en la 1.35: no habia donde darse de alta.
    {
        uintptr_t mg = re4_lea_target(g_base + RE4_CTOR_MGR_LEA);
        uint64_t m1 = 0;
        uint64_t m2 = 0;
        uint64_t off = 0;
        LOGF("\n   el constructor mira un gestor global en 0x%llx", (unsigned long long)mg);
        if (mg == 0) {
            LOGF(" (no pude leer el lea)\n");
        } else {
            LOGF(" (+0x%llx)\n", (unsigned long long)(mg - g_base));
            if (re4_qword(mg, &m1)) {
                LOGF("      su contenido = 0x%llx%s\n", (unsigned long long)m1,
                     m1 == 0 ? "  <- VACIO: el juego aun no ha creado el gestor" : "");
                if (m1 != 0 && re4_qword((uintptr_t)m1 + 0x70, &m2)) {
                    LOGF("      [+0x70] = 0x%llx%s\n", (unsigned long long)m2,
                         m2 == 0 ? "  <- VACIO" : "");
                    if (m2 != 0 && re4_qword((uintptr_t)m2 + 0x68, &off)) {
                        LOGF("      [+0x68] = 0x%llx (lo usa como desplazamiento)\n",
                             (unsigned long long)off);
                    }
                }
            }
        }
    }

    // El gestor de Leon, y el hueco que la funcion del juego mira antes de crear a nadie.
    if (leon != 0) {
        uint64_t mm = 0;
        uint64_t slot = 0;
        LOGF("\n   Leon: su [obj+0x920]");
        if (re4_qword(leon + 0x920, &mm) && mm != 0) {
            LOGF(" = 0x%llx (+0x%llx)\n", (unsigned long long)mm,
                 (unsigned long long)((uintptr_t)mm - g_base));
            if (re4_qword((uintptr_t)mm + 0x48, &slot)) {
                LOGF("      [eso+0x48] = 0x%llx  <- el hueco que el juego mira antes de crear\n",
                     (unsigned long long)slot);
                re4_tag_value(slot);
                LOGF("\n");
            }
            re4_hex_dump((uintptr_t)mm, 0x60, "el gestor de Leon");
        } else {
            LOGF(" no se puede leer\n");
        }
    }
    log_flush();
}

// Busca en TODO el juego los sitios que guardan ese numero (una direccion del juego). Son las
// tablas donde el juego apunta "esta clase se crea asi". Solo lee.
static void re4_ptr_sites(uint64_t val, const char *label, int maxsites) {
    int found = 0;
    LOGF("   donde guarda el juego %s (0x%llx):\n", label, (unsigned long long)val);
    for (int s = 0; s < g_nseg && found < maxsites; s++) {
        uintptr_t lo = (uintptr_t)g_seg[s].p;
        uintptr_t hi = lo + g_seg[s].n;
        for (uintptr_t a = lo; a + 8 <= hi && found < maxsites; a += 4) {
            if (re4_rd64((const unsigned char *)a) != val) {
                continue;
            }
            found++;
            LOGF("      en +0x%llx\n", (unsigned long long)(a - g_base));
            for (int k = -4; k <= 4; k++) {
                uintptr_t x = a + (uintptr_t)(k * 8);
                uint64_t w = 0;
                if (x < lo || x + 8 > hi || !re4_qword(x, &w)) {
                    continue;
                }
                LOGF("        %+4d: %016llx", k * 8, (unsigned long long)w);
                re4_tag_value(w);
                LOGF("\n");
            }
            log_flush();
        }
    }
    if (found == 0) {
        LOGF("      (ninguno: el juego lo calcula al vuelo, no lo guarda como numero suelto)\n");
    }
}

// ---- v1.38: EL CATALOGO DE MODELOS Y EL CAMBIO DE PIEL ----
//
// La 1.37 demostro, leyendo sin tocar nada, que +0x2ffd70 no fabrica a nadie: recorre una
// tabla de 500 fichas de 424 bytes cada una (la clase 11cModInfoMgr). Cada ficha dice cuantas
// PARTES tiene un modelo y lleva un puntero a sus datos. O sea: no es el creador de personajes,
// es el CATALOGO DE MODELOS del juego (las "pieles"). Por eso la 1.35 y la 1.36 se cayeron: le
// estabamos pidiendo un personaje nuevo a la lista de modelos.
//
// Y el propio juego dice cual lleva puesta cada personaje: en [obj+0x920]+0x48 hay un puntero a
// una de esas fichas. Esta comprobado con el log de la 1.37: el hueco de Leon valia
// 0x200fc0c00, que es exactamente la ficha numero 4 de la tabla (0x200fc0560 + 4*0x1a8).
//
// Asi que "ver a Krauser" no es crear un personaje (eso pide memoria del juego y su creador, y
// ahi nos caemos): es cambiar la ficha del modelo. La 1.38 hace dos cosas:
//
//   1. Escribe el catalogo entero (numero, partes y el texto que lleva dentro cada ficha) para
//      localizar la ficha de Krauser por su nombre. Solo lee.
//   2. Si la encuentra, pone esa ficha en el hueco del modelo de Leon. Es UN numero escrito en
//      un sitio donde ya habia un numero igual: no se llama a nada del juego, no se reserva
//      memoria, no hay forma de caerse. Y antes de escribir se comprueba que el hueco de verdad
//      tenia una ficha del catalogo (si no, no se toca).
//
// Si el modelo no cambia hasta cambiar de escena, tampoco pasa nada: el numero queda puesto y
// al cargar la siguiente escena el juego monta a Krauser. Con el combo B se devuelve a Leon.
#define RE4_BTN_R3        0x00000004u   // clic del stick derecho
#define RE4_CAT_MAX       600
#define RE4_MODELO_MGR    0x920ULL      // [obj+0x920] = la ficha viva del personaje
#define RE4_MODELO_HUECO  0x48ULL       // [eso+0x48] = que modelo lleva puesto

static uintptr_t g_modelo_krauser;      // ficha del modelo de Krauser (0 = no encontrada)
static uintptr_t g_modelo_leon;         // la que llevaba Leon antes del cambio
static uintptr_t g_cat_arr;             // donde empieza la tabla de fichas
static uint32_t  g_cat_cnt;
static uint32_t  g_cat_step;
static int       g_dial_paso;           // v1.44: cuantas fichas nos hemos alejado de la de Leon

// v1.46: EL BARRIDO. En la prueba de la 1.44 el dial se quedo clavado en la ficha 6 y no
// habia forma de pasar a la siguiente (siete intentos, todos con el mismo numero). En vez de
// pelearse con el contador y con el combo, un solo L1+R1+R3 arranca un barrido automatico:
// prueba las fichas 1, 2, 3... hasta 12, una cada 3 segundos, el solo. Asi da tiempo a mirar
// a Leon entre ficha y ficha y no hace falta pulsar nada mas.
#define RE4_BARRIDO_MAX 12
static int  g_barrido;          // 1 = barrido en marcha
static int  g_barrido_paso;     // ficha que toca ahora
static long g_barrido_tick;     // vuelta del bucle en la que toca la siguiente
static int re4_catalogo_prep(void);     // v1.44: la tabla de fichas se lee mas abajo

static int re4_letra(int c) {
    return c >= 0x20 && c < 0x7f;
}

// Junta hasta 3 trozos de texto legible (4 letras seguidas o mas) que haya en [a, a+n).
static void re4_texto_en(uintptr_t a, int n, char *out, int outsz) {
    out[0] = 0;
    if (n <= 0 || outsz < 16 || !re4_readable((uint64_t)a, (size_t)n)) {
        return;
    }
    const unsigned char *p = (const unsigned char *)a;
    int olen = 0;
    int runs = 0;
    for (int i = 0; i < n && runs < 3; ) {
        if (!re4_letra(p[i])) {
            i++;
            continue;
        }
        int j = i;
        while (j < n && re4_letra(p[j])) {
            j++;
        }
        if (j - i >= 4) {
            if (olen > 0 && olen < outsz - 4) {
                out[olen++] = ' ';
                out[olen++] = '|';
                out[olen++] = ' ';
            }
            for (int k = i; k < j && olen < outsz - 1; k++) {
                out[olen++] = (char)p[k];
            }
            out[olen] = 0;
            runs++;
        }
        i = j;
    }
}

// ¿Esta el trozo "ndl" dentro de "hay", sin mirar mayusculas?
static int re4_contiene(const char *hay, const char *ndl) {
    int hl = 0;
    int nl = 0;
    while (hay[hl]) {
        hl++;
    }
    while (ndl[nl]) {
        nl++;
    }
    if (nl == 0 || hl < nl) {
        return 0;
    }
    for (int i = 0; i + nl <= hl; i++) {
        int k = 0;
        while (k < nl) {
            char a = hay[i + k];
            char b = ndl[k];
            if (a >= 'A' && a <= 'Z') {
                a = (char)(a - 'A' + 'a');
            }
            if (b >= 'A' && b <= 'Z') {
                b = (char)(b - 'A' + 'a');
            }
            if (a != b) {
                break;
            }
            k++;
        }
        if (k == nl) {
            return 1;
        }
    }
    return 0;
}

// La ficha del modelo que lleva puesto ese objeto (0 si no se puede leer).
static uintptr_t re4_ficha_de(uintptr_t obj) {
    uint64_t mm = 0;
    uint64_t ficha = 0;
    if (obj == 0) {
        return 0;
    }
    if (!re4_qword(obj + (uintptr_t)RE4_MODELO_MGR, &mm) || mm == 0) {
        return 0;
    }
    if (!re4_qword((uintptr_t)mm + (uintptr_t)RE4_MODELO_HUECO, &ficha)) {
        return 0;
    }
    return (uintptr_t)ficha;
}

// ¿Ese numero es una de las fichas del catalogo? (para no escribir en un sitio que no toca)
static int re4_es_ficha(uint64_t v) {
    uint64_t d;
    if (g_cat_arr == 0 || g_cat_step == 0 || v < (uint64_t)g_cat_arr) {
        return 0;
    }
    d = v - (uint64_t)g_cat_arr;
    if ((d % (uint64_t)g_cat_step) != 0) {
        return 0;
    }
    return ((d / (uint64_t)g_cat_step) < (uint64_t)g_cat_cnt) ? 1 : 0;
}

// Escribe el catalogo (solo lee) y devuelve la ficha de Krauser si la reconoce por el texto.
static uintptr_t re4_catalogo(uintptr_t leon) {
    uintptr_t reg = re4_lea_target(g_base + RE4_REG_LEA);
    uint64_t arrv = 0;
    uint32_t cnt = 0;
    uint32_t step = 0;
    uintptr_t ficha_leon = re4_ficha_de(leon);
    uintptr_t encontrada = 0;

    LOGF("\n== CATALOGO DE MODELOS v1.38: las fichas del juego (solo lectura) ==\n");
    LOGF("   la ficha que lleva Leon ahora mismo: 0x%llx\n", (unsigned long long)ficha_leon);
    if (reg == 0 || !re4_qword(reg + 8, &arrv) || arrv == 0) {
        LOGF("   no pude llegar a la tabla de fichas; aqui me quedo\n");
        log_flush();
        return 0;
    }
    cnt = re4_dword(reg + 0x10);
    step = re4_dword(reg + 0x14);
    if (cnt == 0 || cnt > 2000 || step < 0x20 || step > 0x1000) {
        LOGF("   la tabla no cuadra (%u fichas de %u bytes); aqui me quedo\n", cnt, step);
        log_flush();
        return 0;
    }
    g_cat_arr = (uintptr_t)arrv;
    g_cat_cnt = cnt;
    g_cat_step = step;
    LOGF("   %u fichas de %u bytes, desde 0x%llx\n", cnt, step,
         (unsigned long long)(g_cat_arr - g_base));
    LOGF("   cada linea: numero | partes | texto que hay dentro\n");
    log_flush();
    for (uint32_t i = 0; i < cnt && i < RE4_CAT_MAX; i++) {
        uintptr_t e = g_cat_arr + (uintptr_t)((uint64_t)i * (uint64_t)step);
        uint64_t partes = 0;
        uint64_t datos = 0;
        char t1[96];
        char t2[96];
        char todo[224];
        if (!re4_readable((uint64_t)e, 0x20)) {
            LOGF("   [%03u] no se puede leer; paro el catalogo\n", i);
            break;
        }
        re4_qword(e + 8, &partes);
        re4_qword(e + 0x18, &datos);
        t1[0] = 0;
        t2[0] = 0;
        if (datos != 0) {
            re4_texto_en((uintptr_t)datos, 0x80, t1, (int)sizeof t1);
        }
        re4_texto_en(e + 0x20, 0x60, t2, (int)sizeof t2);
        LOGF("   [%03u] partes=%02llu", i, (unsigned long long)(partes & 0xffULL));
        if (e == ficha_leon) {
            LOGF("  <- LA DE LEON");
        }
        if (t1[0]) {
            LOGF("  \"%s\"", t1);
        }
        if (t2[0]) {
            LOGF("  [ficha: %s]", t2);
        }
        LOGF("\n");
        if ((i % 40) == 39) {
            log_flush();
        }
        if (encontrada == 0 && (t1[0] || t2[0])) {
            snprintf(todo, sizeof todo, "%s %s", t1, t2);
            if (re4_contiene(todo, "klaus") || re4_contiene(todo, "kraus")) {
                encontrada = e;
                LOGF("   ^^^ esa es la de KRAUSER\n");
            }
        }
    }
    LOGF("\n   fin del catalogo: %u fichas vistas\n", (cnt < RE4_CAT_MAX) ? cnt : RE4_CAT_MAX);
    if (encontrada == 0) {
        LOGF("   ninguna ficha tiene \"Klaus\" ni \"Kraus\" en el texto.\n");
        LOGF("   (si todas salen sin texto, el nombre no esta ahi: hay que fijarse en la ficha\n");
        LOGF("    de Leon, marcada arriba, y probar las de al lado)\n");
    }
    log_flush();
    return encontrada;
}

// Pone una ficha en el hueco del modelo de ese objeto. No llama a nada del juego.
static int re4_modelo_poner(uintptr_t obj, uintptr_t ficha) {
    uint64_t mm = 0;
    uint64_t ahora = 0;
    if (obj == 0) {
        LOGF("   no se donde esta Leon: no le cambio el modelo\n");
        return 0;
    }
    if (!re4_qword(obj + (uintptr_t)RE4_MODELO_MGR, &mm) || mm == 0) {
        LOGF("   Leon no tiene ficha viva en +0x920; no toco nada\n");
        return 0;
    }
    if (!re4_qword((uintptr_t)mm + (uintptr_t)RE4_MODELO_HUECO, &ahora)) {
        LOGF("   no puedo leer el hueco del modelo; no toco nada\n");
        return 0;
    }
    LOGF("   el hueco del modelo de Leon vale 0x%llx", (unsigned long long)ahora);
    if (!re4_es_ficha(ahora)) {
        LOGF("  <- NO es una ficha del catalogo: aqui no esta el modelo, no toco nada\n");
        return 0;
    }
    LOGF("  (si es una ficha del catalogo)\n");
    if (g_modelo_leon == 0) {
        g_modelo_leon = (uintptr_t)ahora;
    }
    *(volatile uint64_t *)((uintptr_t)mm + (uintptr_t)RE4_MODELO_HUECO) = (uint64_t)ficha;
    return 1;
}

// Devuelve a Leon el modelo que tenia (combo de deshacer).
static void re4_klauser_quitar(void) {
    uintptr_t leon = re4_leon_known();
    uint64_t mm = 0;
    if (g_modelo_leon == 0) {
        LOGF("   no hay ningun cambio que deshacer\n");
        log_flush();
        notify_step(7, "nada que deshacer: Leon sigue con su modelo");
        return;
    }
    if (leon == 0 || !re4_qword(leon + (uintptr_t)RE4_MODELO_MGR, &mm) || mm == 0) {
        LOGF("   no encuentro a Leon para devolverle el modelo\n");
        log_flush();
        return;
    }
    if (!re4_readable((uint64_t)((uintptr_t)mm + (uintptr_t)RE4_MODELO_HUECO), 8)) {
        LOGF("   no puedo escribir en el hueco del modelo\n");
        log_flush();
        return;
    }
    *(volatile uint64_t *)((uintptr_t)mm + (uintptr_t)RE4_MODELO_HUECO) = (uint64_t)g_modelo_leon;
    LOGF("   devuelto: el hueco de Leon vuelve a 0x%llx\n", (unsigned long long)g_modelo_leon);
    log_flush();
    notify_step(7, "Leon tiene otra vez su modelo");
}

// ==============================================================================
// v1.44: EL DIAL DE FICHAS
//
// La 1.43 buscaba la ficha de Krauser por el TEXTO que lleva dentro. En la prueba no cambio
// nada: o no habia ninguna ficha con la palabra "Klaus" dentro, o la que habia no era la que
// el juego usa para dibujar al personaje. Esta version deja de depender de los nombres y tira
// por los NUMEROS, que es lo unico seguro.
//
// Que hace cada pulsacion del combo L1+R1+R3 (mando 2):
//   1. coge la ficha que lleva Leon, lee SU numero de la tabla y le suma 1 (2, 3, 4...),
//   2. comprueba que ese numero es una ficha de verdad y que se puede leer,
//   3. la escribe en el hueco del modelo y REPITE la escritura 15 veces (una cada 100 ms,
//      o sea durante 1,5 s). Si el juego reescribe ese hueco a cada frame, la repeticion lo
//      pisa: asi el cambio tiene ocasión de llegar a pantalla,
//   4. vuelve a leer el hueco y lo apunta en el log. Esa lectura es el dato importante:
//      - si se quedo con nuestro numero, el sitio es el bueno y lo que falla es otra cosa,
//      - si ha vuelto al de Leon, el juego reescribe ese hueco y el modelo no se cambia ahi.
//
// Con L1+R1+L3 (clic del stick izquierdo) se vuelve a la ficha de Leon y el dial a cero.
// No se llama a NADA del juego: solo se leen dos punteros y se escribe un numero donde ya
// habia otro numero de la misma tabla.
// ==============================================================================
// ==============================================================================
// v1.45: LOS HUECOS CON FICHA
//
// La prueba de la 1.44 dejo un dato claro en el log:
//   VEREDICTO: el hueco SE QUEDO con la ficha 6.
// El juego NO devuelve ese hueco a la ficha de Leon: nuestra escritura se queda. Y aun asi
// Leon no cambia de aspecto. Conclusion: ese hueco guarda la ficha, pero no es el que el
// juego mira para dibujar al personaje; tiene que haber OTRA casilla con una ficha dentro.
//
// Asi que la 1.45 deja de adivinar el sitio: busca en el objeto de Leon (y en su gestor de
// modelos) TODAS las casillas que tengan dentro una ficha del catalogo, las apunta en el log
// y escribe la ficha nueva en todas a la vez. Sigue sin llamar a nada del juego: solo lee y
// escribe numeros donde ya habia numeros del mismo tipo.
//
// Y arregla un fallo que salio al cargar tu partida del guardado de Krauser: la tabla de
// fichas se leia UNA vez al arrancar y luego se quedaba vieja, asi que el dial decia cosas
// como "el hueco de Leon vale 0x200fc0c00 y NO es una ficha de la tabla" (si lo era: es la
// ficha 4). Ahora se relee en cada pulsacion.
// ==============================================================================
#define RE4_HUECOS_MAX 24

typedef struct {
    uintptr_t base;         // objeto donde esta la casilla (Leon o su gestor)
    uintptr_t off;          // a que altura del objeto
    uint64_t  antes;        // lo que valia antes de que la tocasemos nosotros
    int       es_gestor;    // 1 si esta en [Leon+0x920]
} Re4Hueco;

static Re4Hueco g_huecos[RE4_HUECOS_MAX];
static int      g_nhuecos;
static int      g_huecos_guardados;   // los "antes" ya son los buenos (los de Leon)

// Relee la tabla de fichas desde el juego. Al cambiar de sala o cargar partida el juego
// cambia de sitio su gestor de modelos, y la tabla de antes deja de valer.
static void re4_catalogo_refrescar(void) {
    uintptr_t reg = re4_lea_target(g_base + RE4_REG_LEA);
    uint64_t arrv = 0;
    uint32_t cnt = 0;
    uint32_t step = 0;

    if (reg == 0 || !re4_qword(reg + 8, &arrv) || arrv == 0) {
        return;
    }
    cnt = re4_dword(reg + 0x10);
    step = re4_dword(reg + 0x14);
    if (cnt == 0 || cnt > 2000 || step < 0x20 || step > 0x1000) {
        return;
    }
    if ((uintptr_t)arrv == g_cat_arr && cnt == g_cat_cnt && step == g_cat_step) {
        return;
    }
    LOGF("   tabla de fichas: %u fichas de %u bytes desde 0x%llx (antes tenia 0x%llx)\n",
         cnt, step, (unsigned long long)((uintptr_t)arrv - g_base),
         (unsigned long long)(g_cat_arr ? (g_cat_arr - g_base) : 0));
    g_cat_arr = (uintptr_t)arrv;
    g_cat_cnt = cnt;
    g_cat_step = step;
}

// Busca en Leon y en su gestor todas las casillas que lleven una ficha del catalogo.
static void re4_huecos_buscar(uintptr_t leon, uintptr_t mm) {
    uintptr_t bases[2];
    int gestor[2];

    g_nhuecos = 0;
    bases[0] = leon;
    gestor[0] = 0;
    bases[1] = mm;
    gestor[1] = 1;
    for (int b = 0; b < 2; b++) {
        uintptr_t fin = (b == 0) ? (uintptr_t)0x1200 : (uintptr_t)0x200;
        for (uintptr_t off = 0; off < fin && g_nhuecos < RE4_HUECOS_MAX; off += 8) {
            uint64_t v = 0;
            if (!re4_readable((uint64_t)(bases[b] + off), 8)) {
                break;
            }
            if (!re4_qword(bases[b] + off, &v)) {
                break;
            }
            if (!re4_es_ficha(v)) {
                continue;
            }
            g_huecos[g_nhuecos].base = bases[b];
            g_huecos[g_nhuecos].off = off;
            g_huecos[g_nhuecos].antes = v;
            g_huecos[g_nhuecos].es_gestor = gestor[b];
            // si ya lo teniamos apuntado, el "antes" bueno es el de la primera vez
            if (g_huecos_guardados) {
                for (int k = 0; k < g_nhuecos; k++) {
                    if (g_huecos[k].base == bases[b] && g_huecos[k].off == off) {
                        g_huecos[g_nhuecos].antes = g_huecos[k].antes;
                        break;
                    }
                }
            }
            g_nhuecos++;
        }
    }
    LOGF("   casillas con ficha dentro: %d", g_nhuecos);
    for (int i = 0; i < g_nhuecos; i++) {
        LOGF("%s%s+0x%llx=0x%llx", (i == 0) ? " " : ", ",
             g_huecos[i].es_gestor ? "gestor" : "leon",
             (unsigned long long)g_huecos[i].off,
             (unsigned long long)g_huecos[i].antes);
    }
    LOGF("\n");
}

static void re4_dial_aplicar(int paso) {
    uintptr_t leon = re4_leon_known();
    uint64_t mm = 0;
    uint64_t ahora = 0;
    uintptr_t base_ficha;
    uintptr_t objetivo;
    long idx;
    long idx_obj;
    char msg[120];

    if (leon == 0) {
        LOGF("\n   dial: no encuentro a Leon; nada tocado\n");
        log_flush();
        notify_step(7, "dial: no encontre a Leon; nada tocado");
        return;
    }
    if (!re4_qword(leon + (uintptr_t)RE4_MODELO_MGR, &mm) || mm == 0) {
        LOGF("\n   dial: Leon no tiene el gestor en +0x920; nada tocado\n");
        log_flush();
        notify_step(7, "dial: Leon sin gestor; nada tocado");
        return;
    }
    if (!re4_qword((uintptr_t)mm + (uintptr_t)RE4_MODELO_HUECO, &ahora)) {
        LOGF("\n   dial: no puedo leer el hueco del modelo; nada tocado\n");
        log_flush();
        notify_step(7, "dial: no pude leer el modelo; nada tocado");
        return;
    }
    re4_catalogo_refrescar();
    if (g_cat_arr == 0 || g_cat_step == 0) {
        re4_catalogo_prep();
        re4_catalogo_refrescar();
    }
    if (g_cat_arr == 0 || g_cat_step == 0 || g_cat_cnt == 0) {
        LOGF("\n   dial: no llego a la tabla de fichas; nada tocado\n");
        log_flush();
        notify_step(7, "dial: sin tabla de fichas; nada tocado");
        return;
    }
    if (!re4_es_ficha(ahora)) {
        LOGF("\n   dial: el hueco de Leon vale 0x%llx y NO es una ficha de la tabla; nada tocado\n",
             (unsigned long long)ahora);
        log_flush();
        notify_step(7, "dial: el modelo de Leon no es ficha; nada tocado");
        return;
    }
    if (g_modelo_leon == 0) {
        g_modelo_leon = (uintptr_t)ahora;
    }
    base_ficha = g_modelo_leon;
    idx = (long)(((uintptr_t)base_ficha - g_cat_arr) / (uintptr_t)g_cat_step);
    idx_obj = idx + (long)paso;
    if (paso <= 0 || idx_obj < 0 || idx_obj >= (long)g_cat_cnt) {
        objetivo = base_ficha;      // volver a Leon
        idx_obj = idx;
    } else {
        objetivo = g_cat_arr + (uintptr_t)((uint64_t)idx_obj * (uint64_t)g_cat_step);
    }
    if (!re4_readable((uint64_t)objetivo, 0x40)) {
        LOGF("\n   dial: la ficha %ld (0x%llx) no se puede leer; nada tocado\n", idx_obj,
             (unsigned long long)objetivo);
        log_flush();
        notify_step(7, "dial: esa ficha no se puede leer; nada tocado");
        return;
    }
    re4_huecos_buscar(leon, (uintptr_t)mm);
    if (paso > 0) {
        g_huecos_guardados = 1;    // ya tenemos los "antes" de Leon apuntados
    }
    {
        uint64_t partes = 0;
        char t1[96];
        re4_qword(objetivo + 8, &partes);
        t1[0] = 0;
        re4_texto_en(objetivo, 0x1a8, t1, (int)sizeof t1);
        LOGF("\n== DIAL v" RE4COOP_VER_STR " paso %d: Leon lleva la ficha %ld (0x%llx); "
             "pruebo la %ld (0x%llx, partes=%llu) ==\n",
             paso, idx, (unsigned long long)base_ficha, idx_obj, (unsigned long long)objetivo,
             (unsigned long long)(partes & 0xffULL));
        if (t1[0]) {
            LOGF("   texto dentro de esa ficha: \"%s\"\n", t1);
        }
        LOGF("   el hueco del modelo vale 0x%llx antes de escribir\n", (unsigned long long)ahora);
        log_flush();
    }
    snprintf(msg, sizeof msg, "prueba de modelo: ficha %ld (mira el log)", idx_obj);
    notify_step(7, msg);
    for (int v = 0; v < 15; v++) {
        for (int i = 0; i < g_nhuecos; i++) {
            uint64_t pon = (uint64_t)objetivo;
            if (paso <= 0 && g_huecos_guardados) {
                pon = g_huecos[i].antes;   // al volver, cada casilla recupera lo suyo
            }
            *(volatile uint64_t *)(g_huecos[i].base + g_huecos[i].off) = pon;
        }
        re4_usleep(100000);
        if ((v % 5) == 4) {
            int nuestras = 0;
            int otras = 0;
            for (int i = 0; i < g_nhuecos; i++) {
                uint64_t v2 = 0;
                uint64_t quiero = (paso <= 0 && g_huecos_guardados)
                                      ? g_huecos[i].antes : (uint64_t)objetivo;
                if (!re4_qword(g_huecos[i].base + g_huecos[i].off, &v2)) {
                    continue;
                }
                if (v2 == quiero) {
                    nuestras++;
                } else {
                    otras++;
                }
            }
            LOGF("   +%d ms: %d de %d casillas con lo nuestro, %d cambiadas por el juego\n",
                 (v + 1) * 100, nuestras, g_nhuecos, otras);
            log_flush();
        }
    }
    {
        int nuestras = 0;
        int otras = 0;
        for (int i = 0; i < g_nhuecos; i++) {
            uint64_t v2 = 0;
            uint64_t quiero = (paso <= 0 && g_huecos_guardados)
                                  ? g_huecos[i].antes : (uint64_t)objetivo;
            if (!re4_qword(g_huecos[i].base + g_huecos[i].off, &v2)) {
                continue;
            }
            LOGF("   %s+0x%llx vale 0x%llx%s\n", g_huecos[i].es_gestor ? "gestor" : "leon",
                 (unsigned long long)g_huecos[i].off, (unsigned long long)v2,
                 (v2 == quiero) ? "  (lo nuestro)" : "  (EL JUEGO LA CAMBIA)");
            if (v2 == quiero) {
                nuestras++;
            } else {
                otras++;
            }
        }
        LOGF("   VEREDICTO: %d de %d casillas se quedaron con lo nuestro", nuestras, g_nhuecos);
        if (otras == 0) {
            LOGF(".\n");
            LOGF("   Si Leon no cambia de aspecto, la ficha no esta en Leon: hay que buscarla en\n");
            LOGF("   el objeto que de verdad lo dibuja (la lista de entidades).\n");
        } else {
            LOGF("; el juego reescribio %d.\n", otras);
        }
    }
    log_flush();
}

// ==============================================================================
// v1.39: LAS DOS SONDAS
//
// El mod coop de PC (RE4 Coop - Mercenaries Edition) se compilo con sus mensajes de
// registro dentro, y leyendolos se ve como lo hace. Dos cosas de las que dice:
//
//   1) El personaje del jugador NO se elige creando una clase: el juego guarda un NUMERO
//      (0 Leon, 1 Ashley, 2 Ada, 3 HUNK, 4 Krauser, 5 Wesker) y lo aplica al cargar la sala.
//   2) El cuerpo del companero nace en la LISTA DE ENTIDADES (cManager<cEm>::create), y
//      despues se le dice que personaje y que traje lleva.
//
// Esta version busca las dos cosas en NUESTRO juego. En la primera pulsacion solo LEE (log);
// en la segunda, si encontro un candidato claro, escribe el numero del tipo de jugador.
// ==============================================================================

// ---- SONDA A: el tipo de jugador ----
//
// No se sabe donde esta ese numero en la version de PS4, asi que se busca por el codigo: el
// reparto "segun el tipo, este personaje" es la unica funcion que tiene que cargar la tabla de
// clase de Krauser Y la de Leon cerca la una de la otra. Alrededor de ese reparto se leen los
// datos que toca; si alguno vale entre 0 y 8 y es el unico, ese es el tipo de jugador.
#define RE4_VT_LEON_DIR    0x000d28500ULL   // tabla de clase de Leon (medida en la v1.05)
#define RE4_VT_KRAUSER_DIR 0x000d28410ULL   // tabla de clase de cPlKlauser (v1.37)
#define RE4_TIPO_SITIOS    16
#define RE4_TIPO_VENTANA   0x600
#define RE4_TIPO_CAND      8

static uintptr_t g_tipo_addr;      // donde vive el tipo de jugador (0 = no encontrado)
static uint32_t  g_tipo_valor;     // lo que valia antes de tocarlo
static int       g_tipo_conf;      // hay UN candidato claro
static int       g_tipo_puesto;    // ya se escribio el 4
static int       g_sonda_done;     // la primera pulsacion ya se hizo

// ¿La instruccion que empieza en "a" carga esa direccion? (lea reg,[rip+x], mov reg,[rip+x]
// o mov reg,dir64). Solo mira; la ventana de lectura la garantiza quien llama.
static int re4_carga_dato(uintptr_t a, uintptr_t target) {
    const unsigned char *b = (const unsigned char *)a;
    if ((b[0] == 0x48 || b[0] == 0x4C) && (b[1] == 0x8D || b[1] == 0x8B) &&
        (b[2] & 0xC7) == 0x05) {
        uintptr_t t = (uintptr_t)((int64_t)a + 7 + (int64_t)re4_rd32(b + 3));
        return t == target;
    }
    if (b[0] == 0x48 && b[1] >= 0xB8 && b[1] <= 0xBF) {
        return (uintptr_t)re4_rd64(b + 2) == target;
    }
    return 0;
}

// La direccion de datos que carga esa instruccion (0 si no carga ninguna).
static uintptr_t re4_dato_de(uintptr_t a) {
    const unsigned char *b = (const unsigned char *)a;
    if ((b[0] == 0x48 || b[0] == 0x4C) && (b[1] == 0x8D || b[1] == 0x8B) &&
        (b[2] & 0xC7) == 0x05) {
        return (uintptr_t)((int64_t)a + 7 + (int64_t)re4_rd32(b + 3));
    }
    if (b[0] == 0x48 && b[1] >= 0xB8 && b[1] <= 0xBF) {
        return (uintptr_t)re4_rd64(b + 2);
    }
    return 0;
}

// ¿Hay una lista de tablas de clase (una "tabla de personajes") con Leon y Krauser juntos?
// Si existe, el orden de esa lista ES el orden de los tipos de jugador. Solo lee.
static void re4_tabla_personajes(void) {
    uintptr_t vleon = g_base + (uintptr_t)RE4_VT_LEON_DIR;
    uintptr_t vkra = g_base + (uintptr_t)RE4_VT_KRAUSER_DIR;
    int vistos = 0;

    LOGF("\n   -- ¿hay una tabla de personajes (Leon y Krauser en la misma lista)? --\n");
    for (int s = 0; s < g_nseg && vistos < 3; s++) {
        Seg *sg = &g_seg[s];
        if (sg->p == NULL || sg->n < 64 || (sg->prot & 4)) {
            continue;   // solo datos (nada ejecutable)
        }
        uintptr_t lo = (uintptr_t)sg->p;
        uintptr_t hi = lo + sg->n;
        for (uintptr_t a = lo; a + 64 <= hi && vistos < 3; a += 8) {
            if (re4_rd64((const unsigned char *)a) != (uint64_t)vleon) {
                continue;
            }
            int cerca = 0;
            long su = 0;
            for (long k = -1; k <= 1 && cerca == 0; k += 2) {
                for (long j = 1; j <= 8; j++) {
                    uintptr_t x = a + (uintptr_t)(k * j * 8);
                    if (x < lo || x + 8 > hi || !re4_readable((uint64_t)x, 8)) {
                        break;
                    }
                    if (re4_rd64((const unsigned char *)x) == (uint64_t)vkra) {
                        cerca = 1;
                        su = k * j;
                        break;
                    }
                }
            }
            if (!cerca) {
                continue;
            }
            vistos++;
            LOGF("      encontrada en +0x%llx: Krauser esta %ld palabra(s) %s de Leon\n",
                 (unsigned long long)(a - g_base), su < 0 ? -su : su, su < 0 ? "antes" : "despues");
            re4_hex_dump(a - (uintptr_t)((su < 0 ? -su : 8) * 8), 0x80, "la lista alrededor");
            log_flush();
        }
    }
    if (vistos == 0) {
        LOGF("      (no: el juego no guarda las dos tablas juntas; el reparto esta en el codigo)\n");
    }
}

// Busca el tipo de jugador. NO ESCRIBE NADA: solo lee y apunta.
static void re4_tipo_buscar(void) {
    uintptr_t vleon = g_base + (uintptr_t)RE4_VT_LEON_DIR;
    uintptr_t vkra = g_base + (uintptr_t)RE4_VT_KRAUSER_DIR;
    uintptr_t sitios[RE4_TIPO_SITIOS];
    int nsit = 0;

    LOGF("\n-- SONDA A: el tipo de jugador (solo lectura) --\n");
    LOGF("   sitios del codigo que cargan la tabla de Krauser (0x%llx):\n",
         (unsigned long long)RE4_VT_KRAUSER_DIR);
    for (uintptr_t a = g_code_lo; a + 10 < g_code_hi && nsit < RE4_TIPO_SITIOS; a++) {
        if (!re4_carga_dato(a, vkra)) {
            continue;
        }
        sitios[nsit++] = a;
        LOGF("      +0x%llx\n", (unsigned long long)(a - g_base));
    }
    if (nsit == 0) {
        LOGF("   ninguno: en esta version el reparto por tipo no esta en el codigo. Paro aqui.\n");
        log_flush();
        return;
    }
    log_flush();

    for (int i = 0; i < nsit; i++) {
        uintptr_t lo = (sitios[i] > g_code_lo + RE4_TIPO_VENTANA)
                           ? sitios[i] - RE4_TIPO_VENTANA : g_code_lo;
        uintptr_t hi = (sitios[i] + RE4_TIPO_VENTANA < g_code_hi)
                           ? sitios[i] + RE4_TIPO_VENTANA : g_code_hi;
        int leon_cerca = 0;
        for (uintptr_t a = lo; a + 10 < hi; a++) {
            if (re4_carga_dato(a, vleon)) {
                leon_cerca = 1;
                break;
            }
        }
        LOGF("\n   sitio +0x%llx: %s\n", (unsigned long long)(sitios[i] - g_base),
             leon_cerca ? "carga TAMBIEN la tabla de Leon  <- este es el reparto por tipo"
                        : "solo carga la de Krauser");
        if (!leon_cerca) {
            continue;
        }
        re4_dump_window(lo, hi, sitios[i]);
        log_flush();

        // Los datos que carga ese trozo de codigo y que son numeros pequenos: uno de ellos es
        // el tipo de jugador (Leon = 0).
        {
            uintptr_t cand[RE4_TIPO_CAND];
            uint32_t candv[RE4_TIPO_CAND];
            int nc = 0;
            for (uintptr_t a = lo; a + 10 < hi; a++) {
                uintptr_t d = re4_dato_de(a);
                if (d == 0 || d == vleon || d == vkra) {
                    continue;
                }
                if (re4_in_code(d) || !re4_in_module(d)) {
                    continue;
                }
                if (!re4_readable((uint64_t)d, 4)) {
                    continue;
                }
                uint32_t v = re4_dword(d);
                if (v > 8u) {
                    continue;
                }
                int dup = 0;
                for (int k = 0; k < nc; k++) {
                    if (cand[k] == d) {
                        dup = 1;
                        break;
                    }
                }
                if (dup || nc >= RE4_TIPO_CAND) {
                    continue;
                }
                cand[nc] = d;
                candv[nc] = v;
                nc++;
                LOGF("      dato +0x%llx = %u  (lo carga +0x%llx)\n",
                     (unsigned long long)(d - g_base), v,
                     (unsigned long long)(a - g_base));
            }
            if (nc == 1 && !g_tipo_conf) {
                g_tipo_addr = cand[0];
                g_tipo_valor = candv[0];
                g_tipo_conf = 1;
                LOGF("      -> CANDIDATO UNICO: el tipo de jugador esta en +0x%llx y vale %u\n",
                     (unsigned long long)(g_tipo_addr - g_base), g_tipo_valor);
            } else if (nc > 1) {
                LOGF("      -> %d numeros pequenos: no elijo a ciegas. Se quedan en el log.\n", nc);
            } else {
                LOGF("      -> ningun numero pequeno en esa ventana\n");
            }
        }
        log_flush();
    }
    re4_tabla_personajes();
    LOGF("\n   resumen sonda A: %s\n",
         g_tipo_conf ? "candidato encontrado (pulsa L1+R1+L3 otra vez para ponerlo a 4)"
                     : "sin candidato claro; no se toca nada");
    log_flush();
}

// Pone el tipo de jugador a 4 (Krauser). Solo si la sonda dio UN candidato claro.
static void re4_tipo_poner(void) {
    uint32_t ahora;
    if (!g_tipo_conf || g_tipo_addr == 0) {
        LOGF("   no hay candidato claro: no escribo nada\n");
        log_flush();
        notify_step(8, "sonda sin candidato claro: no toco el tipo de jugador");
        return;
    }
    if (g_tipo_puesto) {
        LOGF("   el tipo de jugador ya estaba puesto a 4\n");
        log_flush();
        return;
    }
    if (!re4_readable((uint64_t)g_tipo_addr, 8)) {
        LOGF("   el sitio del tipo de jugador ya no se puede leer: no escribo nada\n");
        log_flush();
        return;
    }
    ahora = re4_dword(g_tipo_addr);
    if (ahora > 8u) {
        LOGF("   +0x%llx ahora vale %u: ya no parece el tipo de jugador, no escribo\n",
             (unsigned long long)(g_tipo_addr - g_base), ahora);
        log_flush();
        return;
    }
    g_tipo_valor = ahora;
    *(volatile uint32_t *)(void *)g_tipo_addr = 4u;
    g_tipo_puesto = 1;
    LOGF("   PUESTO: +0x%llx pasa de %u a 4 (Krauser)\n",
         (unsigned long long)(g_tipo_addr - g_base), g_tipo_valor);
    LOGF("   el juego lo aplica al cargar la sala: pasa por una puerta, o guarda y carga.\n");
    LOGF("   para deshacerlo: L1+R1+R3.\n");
    log_flush();
    notify_step(8, "tipo de jugador = KRAUSER: cruza una puerta");
}

// Devuelve el tipo de jugador a lo que valia (combo de deshacer).
static void re4_tipo_quitar(void) {
    if (!g_tipo_puesto || g_tipo_addr == 0) {
        return;
    }
    if (!re4_readable((uint64_t)g_tipo_addr, 8)) {
        LOGF("   no puedo devolver el tipo de jugador: esa memoria ya no esta\n");
        log_flush();
        return;
    }
    *(volatile uint32_t *)(void *)g_tipo_addr = g_tipo_valor;
    g_tipo_puesto = 0;
    LOGF("   tipo de jugador devuelto a %u en +0x%llx\n", g_tipo_valor,
         (unsigned long long)(g_tipo_addr - g_base));
    log_flush();
}

// ---- SONDA B: el carné de cada bicho (el pool de entidades) ----
//
// En el mod de PC el cuerpo del companero nace en la lista de entidades y luego se le dice
// "personaje N, traje M". Aqui se recorren los muñecos vivos de la escena y se vuelca, de cada
// uno, su clase, su sitio y los numeros pequeños que lleva dentro (que es donde tienen que
// estar el personaje y el traje). Los que llevan un modelo del catalogo dicen cual.
#define RE4_POOL_MAX   24
#define RE4_POOL_BYTES 0x400
#define RE4_POOL_NUMS  48
#define RE4_POOL_PTRS  400000L

static uintptr_t g_pool_obj[RE4_POOL_MAX];
static uintptr_t g_pool_vt[RE4_POOL_MAX];
static uintptr_t g_pool_ord[RE4_POOL_MAX];   // indices, ordenados por cercania a Leon
static float     g_pool_dis[RE4_POOL_MAX];
static int       g_pool_n;

// Solo lee el catalogo de modelos (lo mismo que re4_catalogo, pero sin volcarlo).
static int re4_catalogo_prep(void) {
    uintptr_t reg = re4_lea_target(g_base + RE4_REG_LEA);
    uint64_t arrv = 0;
    uint32_t cnt = 0;
    uint32_t step = 0;
    if (reg == 0 || !re4_qword(reg + 8, &arrv) || arrv == 0) {
        return 0;
    }
    cnt = re4_dword(reg + 0x10);
    step = re4_dword(reg + 0x14);
    if (cnt == 0 || cnt > 2000 || step < 0x20 || step > 0x1000) {
        return 0;
    }
    g_cat_arr = (uintptr_t)arrv;
    g_cat_cnt = cnt;
    g_cat_step = step;
    return 1;
}

// ¿Esa clase entra en el pool? Muñecos, personajes y subs (no gestores ni armas).
static int re4_pool_clase(const char *nm) {
    return re4_contiene(nm, "cEm") || re4_contiene(nm, "cPl") ||
           re4_contiene(nm, "cSub") || re4_contiene(nm, "Ganado") ||
           re4_contiene(nm, "Krauser");
}

static int re4_pool_add(uintptr_t obj, uintptr_t vt) {
    for (int i = 0; i < g_pool_n; i++) {
        if (g_pool_obj[i] == obj) {
            return 0;
        }
    }
    if (g_pool_n >= RE4_POOL_MAX) {
        return 0;
    }
    g_pool_obj[g_pool_n] = obj;
    g_pool_vt[g_pool_n] = vt;
    g_pool_n++;
    return 1;
}

// Recorre la memoria de trabajo del juego y apunta los muñecos vivos (los mismos punteros que
// usa el buscador de Ashley: un objeto del juego se reconoce por su primera palabra).
static void re4_pool_recolectar(uintptr_t leon) {
    long probados = 0;
    g_pool_n = 0;
    if (leon != 0 && re4_ash_ok(leon, 0x48)) {
        re4_pool_add(leon, (uintptr_t)*(volatile uint64_t *)leon);   // Leon siempre el primero
    }
    for (int s = 0; s < g_nseg && g_pool_n < RE4_POOL_MAX; s++) {
        Seg *sg = &g_seg[s];
        if (sg->p == NULL || sg->n < 8 || !(sg->prot & 2) || (sg->prot & 4)) {
            continue;
        }
        const unsigned char *b = sg->p;
        size_t n = sg->n;
        for (size_t off = 0; off + 8 <= n && g_pool_n < RE4_POOL_MAX; off += 8) {
            uint64_t v = re4_rd64(b + off);
            if ((v & 7) != 0 || v < 0x100000000ULL || v >= 0x0000080000000000ULL) {
                continue;
            }
            if (re4_in_module(v)) {
                continue;
            }
            if (((uintptr_t)v & 0xfff) > 0xff8) {
                continue;
            }
            if (probados >= RE4_POOL_PTRS) {
                break;
            }
            probados++;
            if (!re4_ash_ok((uintptr_t)v, 0x48)) {
                continue;
            }
            uint64_t q = *(volatile uint64_t *)(uintptr_t)v;
            if (q < (uint64_t)g_base || q >= (uint64_t)g_base + 0x00a00000ULL) {
                continue;
            }
            int ci = re4_find_cen(q);
            if (ci < 0) {
                continue;
            }
            if (g_cen[ci].name >= 0) {
                if (!re4_pool_clase(re4_cen_name(ci))) {
                    continue;
                }
            } else if (g_cen[ci].nf != 23) {
                continue;   // sin nombre solo interesa el jugador (23 funciones, como Leon)
            }
            if (!re4_ash_obj_ok((uintptr_t)v, (uintptr_t)q, NULL, NULL)) {
                continue;
            }
            re4_pool_add((uintptr_t)v, (uintptr_t)q);
        }
    }
    LOGF("\n   pool: %d muñeco(s) vivos de %ld punteros mirados\n", g_pool_n, probados);
}

static void re4_pool_volcar(uintptr_t leon) {
    float lx = 0.0f;
    float lz = 0.0f;
    int have_leon = re4_leon_pos(&lx, &lz);
    uint32_t leon_bits[RE4_POOL_BYTES / 4];
    int leon_map = 0;

    if (leon != 0 && re4_ash_ok(leon, RE4_POOL_BYTES)) {
        for (int off = 0; off < RE4_POOL_BYTES; off += 4) {
            leon_bits[off / 4] = re4_field_bits(leon, off);
        }
        leon_map = 1;
    }
    re4_pool_recolectar(leon);
    LOGF("   Leon en x=%.0f z=%.0f\n", lx, lz);

    // Ordenar por cercania (el primero, Leon).
    for (int i = 0; i < g_pool_n; i++) {
        float x = re4_bits_to_float(re4_field_bits(g_pool_obj[i], 0x24));
        float z = re4_bits_to_float(re4_field_bits(g_pool_obj[i], 0x44));
        g_pool_dis[i] = (have_leon ? re4_distf(x - lx, z - lz) : 0.0f);
        if (g_pool_obj[i] == leon) {
            g_pool_dis[i] = -1.0f;
        }
        g_pool_ord[i] = (uintptr_t)i;
    }
    for (int i = 0; i < g_pool_n; i++) {
        for (int k = i + 1; k < g_pool_n; k++) {
            if (g_pool_dis[g_pool_ord[k]] < g_pool_dis[g_pool_ord[i]]) {
                uintptr_t t = g_pool_ord[i];
                g_pool_ord[i] = g_pool_ord[k];
                g_pool_ord[k] = t;
            }
        }
    }

    for (int k = 0; k < g_pool_n; k++) {
        int i = (int)g_pool_ord[k];
        uintptr_t o = g_pool_obj[i];
        uintptr_t vt = g_pool_vt[i];
        int ci = re4_find_cen(vt);
        const char *nm = (ci >= 0 && g_cen[ci].name >= 0) ? re4_cen_name(ci) : "(sin nombre)";
        float x = re4_bits_to_float(re4_field_bits(o, 0x24));
        float y = re4_bits_to_float(re4_field_bits(o, 0x28));
        float z = re4_bits_to_float(re4_field_bits(o, 0x44));
        uintptr_t f = re4_ficha_de(o);
        int fichai = -1;
        int nums = 0;
        char texto[120];

        if (f != 0 && re4_es_ficha((uint64_t)f) && g_cat_step != 0) {
            fichai = (int)((f - g_cat_arr) / (uintptr_t)g_cat_step);
        }
        texto[0] = 0;
        if (fichai >= 0) {
            uintptr_t e = g_cat_arr + (uintptr_t)((uint64_t)fichai * (uint64_t)g_cat_step);
            uint64_t datos = 0;
            if (re4_qword(e + 0x18, &datos) && datos != 0) {
                re4_texto_en((uintptr_t)datos, 0x60, texto, (int)sizeof texto);
            }
            if (texto[0] == 0) {
                re4_texto_en(e, 0x60, texto, (int)sizeof texto);
            }
        }
        LOGF("\n   [%02d] %s  obj=0x%llx  vt=0x%llx\n", k, nm, (unsigned long long)o,
             (unsigned long long)(vt - g_base));
        LOGF("        x=%.0f y=%.0f z=%.0f  d_leon=%.0f  ficha=%d", x, y, z,
             g_pool_dis[i] < 0.0f ? 0.0f : g_pool_dis[i], fichai);
        if (texto[0]) {
            LOGF("  \"%s\"", texto);
        }
        LOGF("\n");
        if (!re4_ash_ok(o, RE4_POOL_BYTES)) {
            LOGF("        (no se puede leer su memoria)\n");
            continue;
        }
        LOGF("        numeros <=0x40 (campo=valor; * = distinto de Leon):");
        for (int off = 0; off < RE4_POOL_BYTES; off += 4) {
            uint32_t v = re4_field_bits(o, off);
            if (v > 0x40u) {
                continue;
            }
            nums++;
            if (nums > RE4_POOL_NUMS) {
                continue;
            }
            LOGF(" +%x=%u%s", off, v,
                 (leon_map && leon_bits[off / 4] != v) ? "*" : "");
        }
        LOGF("   (%d en total)\n", nums);
        if (k == 0) {
            // v1.40: del jugador se vuelca un bloque mas grande. Dos partidas distintas (Leon
            // en la campana contra Krauser en Mercenarios) se comparan byte a byte y se ve
            // QUE cambia al cambiar de personaje: eso es "quien soy".
            re4_hex_dump(o, 0x100, "el jugador, 0x100 bytes");
        } else if (k < 6) {
            re4_hex_dump(o, 0x90, "los primeros 0x90 bytes");
        }
        log_flush();
    }
    LOGF("\n   fin del pool. Lo que se busca: un campo pequeno que en Leon valga 0 y en los\n");
    LOGF("   enemigos otra cosa (el personaje) y otro al lado (el traje).\n");
    log_flush();
}

// ---------------------------------------------------------------- v1.40: modo limpio
//
// Todo lo de aqui abajo es para poder medir sin que el plugin estorbe. Nada de esto escribe
// en la memoria del juego ni cambia lo que recibe el juego: solo lee y apunta en el scan.

static int g_sonda_n;   // cuantas sondas se han lanzado en esta partida

// El boton que hay pulsado en un mando, leido por nosotros (no por el juego).
static int re4_botones_de(int handle, uint32_t *out) {
    unsigned char pb[RE4_PAD_BYTES];
    if (out == NULL || g_pad_read == NULL || handle < 0) {
        return 0;
    }
    for (int k = 0; k < RE4_PAD_BYTES; k++) {
        pb[k] = 0;
    }
    if (g_pad_read(handle, pb) != 0) {
        return 0;
    }
    *out = 0;
    __builtin_memcpy(out, pb + RE4_PAD_BTN, 4);
    return 1;
}

// v1.40: EL ARBOL del jugador. El objeto del jugador (los primeros 0x100 bytes) se mira
// palabra a palabra; cada puntero que apunte a memoria de trabajo del juego se sigue UN paso
// y se vuelca lo que hay al otro lado, con su texto si lo tiene. Es donde tiene que estar
// "quien soy": la ficha del modelo, el traje y el archivo de personaje.
static void re4_arbol(uintptr_t obj, const char *quien) {
    char texto[64];
    LOGF("\n== EL ARBOL de %s (obj=0x%llx) ==\n", quien, (unsigned long long)obj);
    LOGF("   cada puntero del objeto y lo que hay al otro lado (0x20 bytes y su texto)\n");
    for (int off = 0; off < 0x100; off += 8) {
        uint64_t v = *(volatile uint64_t *)(obj + (uintptr_t)off);
        if (v < 0x100000000ULL || (v & 7) != 0 || v >= 0x0000080000000000ULL) {
            continue;
        }
        if (re4_in_module((uintptr_t)v)) {
            continue;
        }
        if (!re4_ash_ok((uintptr_t)v, 0x40)) {
            continue;
        }
        LOGF("   +%03x -> 0x%llx:", off, (unsigned long long)v);
        for (int k = 0; k < 0x20; k++) {
            LOGF(" %02x", (unsigned int)*(const unsigned char *)((uintptr_t)v + (uintptr_t)k));
        }
        LOGF("\n");
        texto[0] = 0;
        re4_texto_en((uintptr_t)v, 0x40, texto, (int)sizeof texto);
        if (texto[0] != 0) {
            LOGF("        texto: \"%s\"\n", texto);
        }
    }
    log_flush();
}

// v1.40: la ficha del modelo del jugador, entera y con su texto. Si al cambiar de personaje
// cambia el numero de ficha, aqui se ve; y si no cambia, tambien se ve (y eso ya dice algo).
static void re4_ficha_volcar(uintptr_t obj) {
    uintptr_t f = re4_ficha_de(obj);
    char texto[96];
    int idx;
    uint64_t datos = 0;
    if (f == 0 || !re4_es_ficha((uint64_t)f) || g_cat_step == 0) {
        LOGF("\n   (el jugador no tiene ficha en el catalogo de modelos)\n");
        log_flush();
        return;
    }
    idx = (int)((f - g_cat_arr) / (uintptr_t)g_cat_step);
    LOGF("\n== LA FICHA del jugador: numero %d de 0x%x ==\n", idx, (unsigned int)g_cat_cnt);
    LOGF("   0x%llx:", (unsigned long long)f);
    for (int k = 0; k < 0x40; k++) {
        LOGF(" %02x", (unsigned int)*(const unsigned char *)(f + (uintptr_t)k));
    }
    LOGF("\n");
    texto[0] = 0;
    if (re4_qword(f + 0x18, &datos) && datos != 0) {
        re4_texto_en((uintptr_t)datos, 0x60, texto, (int)sizeof texto);
    }
    if (texto[0] == 0) {
        re4_texto_en(f, 0x60, texto, (int)sizeof texto);
    }
    LOGF("   texto de la ficha: \"%s\"\n", texto);
    log_flush();
}

static void re4_sonda_40(void) {
    uintptr_t jugador;
    LOGF("\n== SONDA v" RE4COOP_VER_STR ": modo limpio, SOLO LECTURA ==\n");
    LOGF("   El juego no se toca: ni el mando, ni la memoria, ni nada. Solo se mira.\n");
    log_flush();
    jugador = re4_leon_known();
    LOGF("   el jugador (la clase de Leon): obj=0x%llx\n", (unsigned long long)jugador);
    if (!re4_catalogo_prep()) {
        LOGF("   no pude leer el catalogo de modelos: las fichas saldran sin nombre\n");
    }
    log_flush();
    re4_tipo_buscar();
    re4_pool_volcar(jugador);
    if (jugador != 0) {
        re4_ficha_volcar(jugador);
        re4_arbol(jugador, "el jugador");
    }
    notify_step(8, "sonda limpia hecha: el scan esta en /data/GoldHEN");
    log_flush();
}

// Mira los dos mandos (el del invitado y el del juego) buscando el combo. En cuanto aparece,
// EMPIEZA UN ARCHIVO NUEVO y lanza la sonda. Nada de esto escribe en el juego.
static void re4_combo_poll(void) {
    uint32_t b2 = 0;
    uint32_t b1 = 0;
    int ok2 = 0;
    int ok1 = 0;
    int pad1 = 0;
    int combo = 0;

    if (g_pad_n > 0) {
        ok2 = re4_botones_de(g_pad_handle[0], &b2);
    }
    if (g_game_handle >= 0 && (g_pad_n == 0 || g_game_handle != g_pad_handle[0])) {
        ok1 = re4_botones_de(g_game_handle, &b1);
    }
    if (ok2 && (b2 & RE4_BTN_L1) && (b2 & RE4_BTN_R1) && (b2 & RE4_BTN_L3)) {
        combo = 1;
    }
    if (ok1 && (b1 & RE4_BTN_L1) && (b1 & RE4_BTN_R1) && (b1 & RE4_BTN_L3)) {
        combo = 1;
        pad1 = 1;
    }
    if (combo && !g_combo_prev) {
        g_combo_prev = 1;
        log_close();                    // lo anterior ya esta escrito
        log_open(RE4COOP_SCAN_PATH);    // v1.40: cada pulsacion = un scan nuevo y limpio
        g_sonda_n++;
        LOGF("==== re4coop v" RE4COOP_VER_STR " sonda #%d (pulsada con el %s) ====\n",
             g_sonda_n, pad1 ? "MANDO 1" : "MANDO 2");
        LOGF("build: %s\n   modo limpio: el juego queda intacto\n", BUILD_ID);
        log_flush();
        re4_sonda_40();
    } else if (!combo) {
        g_combo_prev = 0;
    }
}

// Hilo de la sonda en modo limpio: no busca nada por su cuenta, solo espera a que pulses.
static void *re4_sonda_thread(void *arg) {
    (void)arg;
    int fast = (re4_usleep(1000) == 0) ? 1 : 0;
    long total = (long)(60 * 45) * 30L;
    LOGF("\n== MODO LIMPIO v" RE4COOP_VER_STR ": el juego queda intacto ==\n");
    LOGF("   el mando 1 juega como siempre; el 2 solo sirve para lanzar la sonda.\n");
    LOGF("   combo: L1 + R1 + L3 (clic del stick izquierdo), en cualquiera de los dos mandos.\n");
    LOGF("   cada pulsacion empieza un archivo nuevo: re4coop_scan.txt\n");
    log_flush();
    notify_step(7, "L1+R1+L3 (en cualquier mando) = sonda nueva");
    for (long i = 0; i < total; i++) {
        re4_combo_poll();
        if (fast) {
            re4_usleep(1000000u / 30u);
        } else if (((i + 1) % 30) == 0) {
            re4_sleep(1);
        }
    }
    LOGF("   fin del hilo de la sonda (45 minutos)\n");
    log_flush();
    return NULL;
}

static void re4_sonda_39(void) {
    uintptr_t leon;
    LOGF("\n== SONDA v1.39: el tipo de jugador y el carnet de cada bicho ==\n");
    LOGF("   En esta pulsacion NO se escribe nada: solo se lee y se apunta.\n");
    log_flush();
    leon = re4_leon_known();
    LOGF("   Leon: obj=0x%llx\n", (unsigned long long)leon);
    if (!re4_catalogo_prep()) {
        LOGF("   no pude leer el catalogo de modelos: las fichas saldran sin nombre\n");
    }
    log_flush();
    re4_tipo_buscar();
    re4_pool_volcar(leon);
    if (g_tipo_conf) {
        notify_step(8, "sonda hecha: candidato al tipo de jugador (mira el log)");
    } else {
        notify_step(8, "sonda hecha: el pool esta en el log");
    }
    log_flush();
}

static uintptr_t re4_spawn_klauser(void) {
    uintptr_t leon;
    if (g_spawn_done) {
        return 0;
    }
    g_spawn_done = 1;
    leon = re4_leon_known();
    LOGF("\n== LABORATORIO v1.39: la ficha de Krauser para Leon (combo R3) ==\n");
    LOGF("   aqui no se llama a NADA del juego. Solo se lee y se escribe el log; despues,\n");
    LOGF("   si la ficha aparece, se cambia un numero en la ficha del personaje.\n");
    LOGF("   Leon: obj=0x%llx\n", (unsigned long long)leon);
    log_flush();
    re4_registry_report(leon);
    g_modelo_krauser = re4_catalogo(leon);
    if (g_modelo_krauser == 0) {
        LOGF("\n   sin ficha de Krauser no cambio nada. El juego sigue entero.\n");
        log_flush();
        notify_step(7, "catalogo escrito; no encontre la ficha de Krauser");
        return 0;
    }
    LOGF("\n   ficha de Krauser = 0x%llx. Se la pongo a Leon...\n",
         (unsigned long long)g_modelo_krauser);
    log_flush();
    if (!re4_modelo_poner(leon, g_modelo_krauser)) {
        LOGF("   no era seguro: nada tocado.\n");
        log_flush();
        notify_step(7, "catalogo escrito; el hueco de Leon no era el modelo");
        return 0;
    }
    LOGF("   hecho: Leon lleva la ficha de Krauser (0x%llx)\n",
         (unsigned long long)g_modelo_krauser);
    LOGF("   si sale raro o no cambia, se deshace con L1+R1+clic derecho (R3).\n");
    log_flush();
    notify_step(7, "modelo de KRAUSER puesto en Leon (L1+R1+R3 lo quita)");
    return 0;
}

// ---- v1.43: el laboratorio seguro, en su propio hilo ----
//
// La v1.42 dejaba el plugin sin nada mas que el gancho del mando. Esta version trae de
// vuelta UNA cosa, la unica que no llama a ninguna funcion del juego: el cambio de modelo
// de Leon (la ficha del catalogo, v1.38). Se pulsa a mano con el combo L1+R1+R3 en el
// mando 2. La primera pulsacion pone la ficha de Krauser en Leon; la segunda devuelve la
// suya. No se toca ningun otro byte y no se crea ningun personaje.
//
// El hilo solo mira el mando 2 diez veces por segundo para ver si esta el combo: nada de
// recorrer memoria, nada de buscar a nadie. Eso es lo que se cayo en la 1.40.
static void *re4_lab_thread(void *arg) {
    (void)arg;
    int fast = (re4_usleep(1000) == 0) ? 1 : 0;
    unsigned char pb[RE4_PAD_BYTES];
    long total = 10L * 60L * 60L;   // una hora a 10 vueltas por segundo
    LOGF("\n== LABORATORIO v" RE4COOP_VER_STR ": L1+R1+R3 = barrido de fichas (12, una "
         "cada 3 s); L1+R1+L3 = parar y volver a Leon ==\n");
    log_flush();
    for (long i = 0; i < total; i++) {
        if (g_hook_handle >= 0 && g_pad_read != NULL &&
            g_pad_read(g_hook_handle, pb) == 0) {
            uint32_t b = re4_rd32(pb + RE4_PAD_BTN);
            int combo = ((b & RE4_BTN_L1) && (b & RE4_BTN_R1) && (b & RE4_BTN_R3)) ? 1 : 0;
            int combo3 = ((b & RE4_BTN_L1) && (b & RE4_BTN_R1) && (b & RE4_BTN_L3)) ? 1 : 0;
            if (combo && !g_combo2_prev) {
                g_combo2_prev = 1;
                LOGF("\n   combo L1+R1+R3 (botones 0x%08x)\n", (unsigned int)b);
                log_flush();
                g_barrido = 1;              // v1.46: a partir de aqui va solo
                g_barrido_paso = 0;
                g_barrido_tick = i;
                g_dial_paso = 0;
                notify_step(7, "barrido: voy a probar 12 fichas, una cada 3 s");
            } else if (!combo) {
                g_combo2_prev = 0;
            }
            if (combo3 && !g_combo_prev) {
                g_combo_prev = 1;
                LOGF("\n   combo L1+R1+L3 (botones 0x%08x): paro el barrido y vuelvo a Leon\n",
                     (unsigned int)b);
                log_flush();
                g_barrido = 0;
                g_dial_paso = 0;
                re4_dial_aplicar(0);
            } else if (!combo3) {
                g_combo_prev = 0;
            }
        }
        // v1.46: el barrido va solo. Cada 30 vueltas (3 s a 10 vueltas por segundo) pasa a la
        // ficha siguiente; al terminar la 12, devuelve a Leon la suya.
        if (g_barrido && (i - g_barrido_tick) >= 30) {
            g_barrido_tick = i;
            g_barrido_paso++;
            g_dial_paso = g_barrido_paso;
            if (g_barrido_paso > RE4_BARRIDO_MAX) {
                g_barrido = 0;
                LOGF("\n   barrido: se acabo, devuelvo a Leon su ficha\n");
                log_flush();
                re4_dial_aplicar(0);
                notify_step(7, "barrido terminado: Leon con su modelo otra vez");
            } else {
                LOGF("\n   barrido: ficha %d de %d\n", g_barrido_paso, RE4_BARRIDO_MAX);
                log_flush();
                re4_dial_aplicar(g_barrido_paso);
            }
        }
        if (fast) {
            re4_usleep(100000);
        } else if ((i % 10) == 0) {
            re4_sleep(1);
        }
    }
    LOGF("   laboratorio: fin del hilo (1 hora)\n");
    log_flush();
    return NULL;
}

// Hilo propio: busca a Ashley cada 8 s hasta que aparece, y desde ahi la mueve con el mando 2.
// Deja una linea cada 5 s en el log, para saber si anda, hacia donde y si el juego se la
// queda reescribiendo (las "reescrituras").
static void *re4_ashley_thread(void *arg) {
    (void)arg;
    int fast = (re4_usleep(1000) == 0) ? 1 : 0;
    g_ash_vt = re4_vtable_of_class("cPlKlauser");
    re4_ash_vts_init();
    re4_pc_init();
    LOGF("\n== KRAUSER: %d clase(s) con \"Klaus\" en el nombre (objetivo 0x%llx) ==\n",
         g_ash_nvts, (unsigned long long)g_ash_vt);
    for (int i = 0; i < g_ash_nvts; i++) {
        LOGF("   objetivo: clase %s vtable 0x%llx\n",
             re4_ash_vt_name(g_ash_vts[i]), (unsigned long long)g_ash_vts[i]);
    }
    LOGF("   en su pelea de jefe Krauser es un ENEMIGO (clase cEm*), no cPlKlauser: por eso\n");
    LOGF("   la busqueda por nombre no lo ve. El radar de abajo lista todas las clases de\n");
    LOGF("   personaje de la escena con su distancia a Leon y lo que se mueven.\n");
    re4_pc_classes_log();
    log_flush();
    if (g_ash_nvts == 0) {
        LOGF("   Ashley: este juego no tiene ninguna clase con ese nombre\n");
        log_flush();
        return NULL;
    }
    if (g_ash_vt == 0) {
        g_ash_vt = g_ash_vts[0];
    }
    // v1.24: Leon tambien se busca en modo juego (sus dos ranuras conocidas). Saber donde
    // esta sirve para no enganchar una Ashley de pega que este en la otra punta del mapa.
    if (re4_leon_known() != 0) {
        LOGF("   Leon para comparar: obj=0x%llx\n", (unsigned long long)g_leon_live);
    } else {
        LOGF("   Leon: todavia no lo veo; mientras tanto no puedo comparar distancias\n");
    }
    log_flush();

    unsigned char pad[RE4_PAD_BYTES];
    int ash_tries = 0;
    long last_log = -100000;
    long total = (long)RE4_ASH_HZ * 60L * 35L;      // 35 minutos de partida
    // v1.32: la cuenta del margen empieza cuando el mando 2 ya esta enganchado, no al
    // arrancar el plugin (asi no se gasta en el logo ni en los menus).
    long search_start = -1;
    int search_announced = 0;
    for (long i = 0; i < total; i++) {
        g_ash_ticks = i;
        // v1.32: margen para llegar andando hasta Krauser desde la maquina de guardado.
        // Durante la espera NO se busca nada: el mando 2 sigue jugando con Leon como siempre.
        if (search_start < 0 && g_hook_handle >= 0 && g_pad_read != NULL) {
            search_start = i;
            LOGF("\n== KRAUSER: %d s de margen para llegar hasta el (el mando 2 sigue con Leon) ==\n",
                 RE4_ASH_WAIT_SEC);
            log_flush();
            notify_step(7, "margen de 20 s; el mando 2 sigue con Leon mientras tanto");
        }
        int search_ok = (search_start >= 0) &&
                        (i >= search_start + (long)RE4_ASH_HZ * (long)RE4_ASH_WAIT_SEC);
        if (search_start >= 0 && !search_ok && (i - search_start) > 0 &&
            ((i - search_start) % ((long)RE4_ASH_HZ * 20L)) == 0) {
            long left = (search_start + (long)RE4_ASH_HZ * (long)RE4_ASH_WAIT_SEC - i) /
                        (long)RE4_ASH_HZ;
            char wmsg[96];
            snprintf(wmsg, sizeof(wmsg), "faltan %ld s para empezar a buscar a Krauser", left);
            notify_step(7, wmsg);
        }
        if (search_ok && !search_announced) {
            search_announced = 1;
            LOGF("== KRAUSER: se acabo el margen, buscando ya en la escena ==\n");
            log_flush();
            notify_step(7, "tiempo cumplido: buscando a KRAUSER ahora mismo...");
        }
        // v1.24: si el vigilante ha visto que ese objeto no obedece, se suelta aqui (antes de
        // escribir nada mas) y el mando 2 vuelve a Leon en el acto.
        if (g_ash_drop_now) {
            g_ash_drop_now = 0;
            LOGF("\n== ASHLEY: ese objeto no obedece a los empujones. Lo suelto ==\n");
            LOGF("   escrituras=%lu, de ellas el juego me las reescribio %lu veces\n",
                 g_ash_writes, g_ash_rewritten);
            LOGF("   copias de la posicion: %d; se probaron hasta la %d; escrituras en copias=%lu; obedecieron %lu vez(ces)\n",
                 g_ash_ncopies, g_ash_copy_i + 1, g_ash_copy_writes, g_ash_copy_moves);
            LOGF("   (si las reescrituras son casi todas, el juego devuelve a Ashley a su sitio\n");
            LOGF("    y el siguiente paso es engancharle el mando dentro de su controlador)\n");
            LOGF("   el mando 2 vuelve a Leon como en la 1.20; sigo buscando otra Ashley cada 8 s\n");
            log_flush();
            notify_step(7, "esa Ashley no responde: mando 2 = Leon otra vez, sigo buscando");
            g_ash_banned = g_ash_obj;
            g_ash_ban_tick = i;
            g_ash_obj = 0;
            g_ash_on = 0;
            g_ash_have_want = 0;
            g_ash_tgt_ok = 0;
            g_ash_pushing = 0;
            g_ash_push_ticks = 0;
            g_ash_push_fails = 0;
        }
        // v1.35: EL LABORATORIO. Combo en el MANDO 2: L1 + R1 + L3 (clic del stick izquierdo).
        // Solo se mira mientras el mando 2 no lleva a nadie, o sea en el prologo. Al pulsarlo se
        // le pide al juego un Krauser nuevo y, si sale, el mando 2 pasa a llevarlo.
        if (!g_ash_on && g_pad_read != NULL && g_hook_handle >= 0 && (i % 4) == 0) {
            unsigned char pb[RE4_PAD_BYTES];
            if (g_pad_read(g_hook_handle, pb) == 0) {
                uint32_t b = re4_rd32(pb + RE4_PAD_BTN);
                int combo = ((b & RE4_BTN_L1) && (b & RE4_BTN_R1) && (b & RE4_BTN_L3)) ? 1 : 0;
                int combo2 = ((b & RE4_BTN_L1) && (b & RE4_BTN_R1) && (b & RE4_BTN_R3)) ? 1 : 0;
                if (combo && !g_combo_prev) {
                    g_combo_prev = 1;
                    LOGF("\n   combo L1+R1+L3 (botones 0x%08x)\n", (unsigned int)b);
                    log_flush();
                    if (!g_sonda_done) {
                        // v1.39: primera pulsacion = solo mirar (tipo de jugador y pool).
                        g_sonda_done = 1;
                        re4_sonda_39();
                    } else {
                        // Segunda pulsacion = poner el tipo de jugador, si hay candidato.
                        re4_tipo_poner();
                    }
                } else if (!combo) {
                    g_combo_prev = 0;
                }
                // v1.39: el combo de deshacer. Devuelve el tipo de jugador a su valor y a Leon
                // su modelo (si alguna vez se le cambio).
                if (combo2 && !g_combo2_prev) {
                    g_combo2_prev = 1;
                    LOGF("\n   combo L1+R1+R3 (botones 0x%08x)\n", (unsigned int)b);
                    log_flush();
                    re4_tipo_quitar();
                    if (!g_spawn_done) {
                        re4_spawn_klauser();   // la ficha de Krauser para Leon (v1.38)
                    } else {
                        re4_klauser_quitar();
                    }
                } else if (!combo2) {
                    g_combo2_prev = 0;
                }
            }
        }
        if ((i % ((long)RE4_ASH_HZ * 8L)) == 0) {
            if (g_ash_obj != 0 && !re4_ashley_valid()) {
                LOGF("   Ashley ya no esta (cambio de escena): el mando 2 vuelve a Leon\n");
                log_flush();
                g_ash_obj = 0;
                g_ash_on = 0;
                g_ash_have_want = 0;
                g_ash_pushing = 0;
                g_ash_push_ticks = 0;
                g_ash_push_fails = 0;
            }
            if (g_ash_obj == 0 && search_ok) {
                uintptr_t o = re4_ashley_find(g_ash_vt, fast);
                if (o != 0) {
                    g_ash_obj = o;
                    g_ash_vt = g_ash_pick_vt;
                    g_ash_on = 1;
                    g_ash_have_want = 0;
                    float x = re4_bits_to_float(re4_field_bits(o, 0x24));
                    float z = re4_bits_to_float(re4_field_bits(o, 0x44));
                    LOGF("\n== ASHLEY ENCONTRADA: obj=0x%llx x=%.1f z=%.1f ==\n",
                         (unsigned long long)o, x, z);
                    LOGF("   desde ahora el mando 2 NO toca a Leon: Leon es solo del mando 1\n");
                    if (g_cam_ok) {
                        LOGF("   camara ya medida: %.0f grados (el stick va referido a ella)\n",
                             g_cam_yaw * 57.2958f);
                    } else {
                        LOGF("   camara sin medir todavia: anda un momento con el mando 1\n");
                    }
                    log_flush();
                    re4_ash_map_log(o);
                    re4_ash_map_scan(o, x, z);
                    g_ash_map_ok = 0;
                    re4_ash_map_diff(o);          // foto inicial para ver que cambia luego
                    log_flush();
                    notify_step(7, "KRAUSER ya es tuyo: muevelo con el stick IZQUIERDO del mando 2");
                } else {
                    LOGF("   Krauser: todavia no lo veo en la escena (miro otra vez en 8 s)\n");
                    log_flush();
                    ash_tries++;
                    if ((ash_tries % 4) == 1) {
                        notify_step(7, "aun no veo a KRAUSER en la escena: sigo buscando");
                    }
                }
            }
        }

        if (g_ash_on && g_hook_handle >= 0) {
            re4_cam_calib_tick();
        }

        if (g_ash_on && g_pad_read != NULL && g_hook_handle >= 0) {
            if (g_pad_read(g_hook_handle, pad) == 0) {
                int lx = re4_pad_stick(pad[RE4_PAD_LX]);
                int ly = re4_pad_stick(pad[RE4_PAD_LY]);
                int rx = re4_pad_stick(pad[RE4_PAD_RX]);
                if (lx > RE4_ASH_DEAD) {
                    lx -= RE4_ASH_DEAD;
                } else if (lx < -RE4_ASH_DEAD) {
                    lx += RE4_ASH_DEAD;
                } else {
                    lx = 0;
                }
                if (ly > RE4_ASH_DEAD) {
                    ly -= RE4_ASH_DEAD;
                } else if (ly < -RE4_ASH_DEAD) {
                    ly += RE4_ASH_DEAD;
                } else {
                    ly = 0;
                }
                if (rx > RE4_ASH_DEAD) {
                    rx -= RE4_ASH_DEAD;
                } else if (rx < -RE4_ASH_DEAD) {
                    rx += RE4_ASH_DEAD;
                } else {
                    rx = 0;
                }

                float cx = re4_bits_to_float(re4_field_bits(g_ash_obj, 0x24));
                float cz = re4_bits_to_float(re4_field_bits(g_ash_obj, 0x44));

                // Si el juego la ha movido por su cuenta desde el ultimo empujon, se apunta.
                if (g_ash_have_want) {
                    if (re4_absf(cx - g_ash_want_x) > 2.0f || re4_absf(cz - g_ash_want_z) > 2.0f) {
                        g_ash_rewritten++;
                    }
                }

                // v1.24: vigilante. Se mide cuanto se ha movido de verdad en cada segundo de
                // empujones. Si el juego no la mueve, ese objeto no se puede llevar y se suelta
                // (era lo que hacia temblar la camara en la 1.23).
                if (lx != 0 || ly != 0) {
                    if (!g_ash_pushing) {
                        g_ash_pushing = 1;
                        g_ash_push_ticks = 0;
                        g_ash_push_x0 = cx;
                        g_ash_push_z0 = cz;
                    }
                    g_ash_push_ticks++;
                    if (g_ash_push_ticks >= (long)RE4_ASH_HZ) {
                        float mv = re4_distf(cx - g_ash_push_x0, cz - g_ash_push_z0);
                        g_ash_push_ticks = 0;
                        g_ash_push_x0 = cx;
                        g_ash_push_z0 = cz;
                        if (mv < RE4_ASH_PUSH_MIN) {
                            // v1.29: ahora se escribe en TODAS las copias a la vez (no se
                            // prueba una por una). Si aun asi no se mueve, es que este objeto
                            // no se puede llevar: se suelta.
                            g_ash_push_fails++;
                            LOGF("   Ashley: solo se movio %.1f en 1 s de empujones (aviso %d de 3)\n",
                                 mv, g_ash_push_fails);
                            if (g_ash_push_fails >= 3) {
                                g_ash_drop_now = 1;
                            }
                            log_flush();
                        } else {
                            if (g_ash_ncopies > 0) {
                                g_ash_copy_moves++;
                            }
                            g_ash_push_fails = 0;
                        }
                    }
                } else {
                    g_ash_pushing = 0;
                }

                if (g_ash_drop_now) {
                    // este frame ya no se escribe nada: se suelta al principio de la vuelta
                    g_ash_have_want = 0;
                } else if (lx != 0 || ly != 0) {
                    // v1.28: el stick se lee respecto a la camara de Leon. Antes "arriba" era
                    // el +Z del mundo, y por eso al darle a la izquierda se iba hacia delante
                    // (la camara estaba girada 90 grados y nadie lo tenia en cuenta).
                    float dx = (float)lx / 127.0f;
                    float dz = (float)ly / 127.0f;
                    float mag = re4_distf(dx, dz);
                    if (mag > 1.0f) {
                        mag = 1.0f;
                    }
                    float ang = re4_atan2f(dx, dz);
                    if (g_cam_ok) {
                        ang = re4_wrapf(ang + g_cam_yaw);
                    }
                    float step = (RE4_ASH_SPEED / (float)RE4_ASH_HZ) * mag;
                    // El destino se guarda y se mantiene frame a frame. Antes cada empujon
                    // partia de donde estuviera en ese momento, asi que cuando el juego la
                    // devolvia hacia Leon se perdia todo lo andado (por eso no te podias
                    // alejar). Ahora, si el juego la mueve, el siguiente empujon la devuelve.
                    if (!g_ash_tgt_ok ||
                        re4_distf(g_ash_tgt_x - cx, g_ash_tgt_z - cz) > 2500.0f) {
                        g_ash_tgt_x = cx;
                        g_ash_tgt_z = cz;
                        g_ash_tgt_ok = 1;
                    }
                    g_ash_tgt_x += re4_sinf(ang) * step;
                    g_ash_tgt_z -= re4_cosf(ang) * step;
                    g_ash_want_x = g_ash_tgt_x;
                    g_ash_want_z = g_ash_tgt_z;
                    g_ash_have_want = 1;
                    uint32_t bx = re4_float_to_bits(g_ash_want_x);
                    uint32_t bz = re4_float_to_bits(g_ash_want_z);
                    re4_set_field(g_ash_obj, 0x24, bx);
                    re4_set_field(g_ash_obj, 0x44, bz);
                    // v1.29: se escribe en TODAS las copias a la vez. Antes se probaba una por
                    // una y el juego podia leer de otra, por eso "no obedecia".
                    for (int ci = 0; ci < g_ash_ncopies; ci++) {
                        re4_set_field(g_ash_obj, (int)g_ash_copy_off[ci], bx);
                        re4_set_field(g_ash_obj, (int)(g_ash_copy_off[ci] + (uintptr_t)g_ash_copy_str[ci]), bz);
                        g_ash_copy_writes++;
                    }
                    // v1.34: EL GIRO AL ANDAR, SIN TIRONES. Antes el angulo se ponia de un
                    // golpe en la direccion del stick; si el juego escribe su propio angulo en
                    // esa misma vuelta, los dos se pelean y el muñeco gira de mas o vibra.
                    // Ahora siempre se ACERCA el angulo que hay al que se pide, con un tope
                    // por vuelta: no hay pelea posible.
                    float cur = re4_bits_to_float(re4_field_bits(g_ash_obj, 0xb4));
                    float dif = re4_wrapf(ang - cur);
                    if (dif > RE4_ASH_TURN_MOVE) {
                        dif = RE4_ASH_TURN_MOVE;
                    } else if (dif < -RE4_ASH_TURN_MOVE) {
                        dif = -RE4_ASH_TURN_MOVE;
                    }
                    re4_set_field(g_ash_obj, 0xb4, re4_float_to_bits(re4_wrapf(cur + dif)));
                    g_ash_writes++;
                } else if (rx != 0) {
                    // Stick derecho: girarla en el sitio.
                    // v1.34: ESTE ERA EL "GIRA HIPER RAPIDO". Se sumaba 0,0035 rad por vuelta
                    // y las vueltas van a 120 por segundo: 0,0035 x 120 = 0,42 rad/s por unidad
                    // de stick, o sea ~3000 grados por segundo con el stick a tope (ocho
                    // vueltas completas cada segundo). Ahora son ~192 grados/s a tope.
                    float a = re4_bits_to_float(re4_field_bits(g_ash_obj, 0xb4));
                    a = re4_wrapf(a + (float)rx * RE4_ASH_TURN);
                    re4_set_field(g_ash_obj, 0xb4, re4_float_to_bits(a));
                    g_ash_have_want = 0;
                    g_ash_tgt_ok = 0;
                    g_ash_writes++;
                } else {
                    g_ash_have_want = 0;
                    g_ash_tgt_ok = 0;
                }

                if ((i - last_log) >= (long)RE4_ASH_HZ * 5L) {
                    last_log = i;
                    re4_ash_map_diff(g_ash_obj);
                    float gx = 0.0f;
                    float gz = 0.0f;
                    float gd = -1.0f;
                    re4_leon_known();
                    if (re4_leon_pos(&gx, &gz)) {
                        gd = re4_distf(cx - gx, cz - gz);
                    }
                    LOGF("   Ashley x=%.1f z=%.1f | Leon x=%.1f z=%.1f d=%.0f | stick izq=%d,%d der=%d | escrituras=%lu reescrituras=%lu | camara %s %.0f grados\n",
                         cx, cz, gx, gz, gd, lx, ly, rx, g_ash_writes, g_ash_rewritten,
                         g_cam_ok ? "fija" : "sin medir", g_cam_yaw * 57.2958f);
                    log_flush();
                }
            }
        }

        if (fast) {
            re4_usleep(1000000u / (unsigned int)RE4_ASH_HZ);
        } else if (((i + 1) % (long)RE4_ASH_HZ) == 0) {
            re4_sleep(1);
        }
    }
    LOGF("   Ashley: fin del hilo (35 minutos)\n");
    log_flush();
    return NULL;
}

// Engancha el mando 2 a la entrada del juego. Devuelve cuantos punteros se cambiaron.
static int re4_inp_redirect(int slot, int step_no) {
    if (slot < 0 || slot >= g_pad_n || g_pad_read == NULL) {
        LOGF("\n== ENTRADA: no hay mando 2 o no hay libScePad ==\n");
        log_flush();
        return -1;
    }
    notify_step(step_no, "conectando el mando 2 con la entrada del juego...");
    g_hook_handle = g_pad_handle[slot];
    g_hook_calls = 0;
    g_hook_used = 0;
    LOGF("\n== ENTRADA: el mando 2 (handle %d) pasa a ser el mando del juego ==\n", g_hook_handle);
#if RE4COOP_LIMPIO
    LOGF("   MODO LIMPIO: el gancho se pone solo para saber con que mando lee el juego.\n");
    LOGF("   No cambia nada de lo que devuelve: el juego recibe su mando tal cual.\n");
#endif
    LOGF("   scePadReadState 0x%llx -> nuestra 0x%llx\n",
         (unsigned long long)(uintptr_t)g_pad_read, (unsigned long long)(uintptr_t)&re4_pad_hook);
    int n = re4_hook_patch((uintptr_t)g_pad_read, (uintptr_t)&re4_pad_hook, "scePadReadState");
    if (g_pad_read_many != NULL) {
        LOGF("   scePadRead 0x%llx -> nuestra 0x%llx\n",
             (unsigned long long)(uintptr_t)g_pad_read_many, (unsigned long long)(uintptr_t)&re4_pad_hook_many);
        n += re4_hook_patch((uintptr_t)g_pad_read_many, (uintptr_t)&re4_pad_hook_many, "scePadRead");
    } else {
        LOGF("   scePadRead: esta consola no la tiene (no hace falta)\n");
    }
    if (n <= 0) {
        LOGF("   NO lo enganche: el juego no guarda ese puntero a la vista.\n");
        LOGF("   Con esto no se rompe nada: el mando 1 sigue igual que siempre.\n");
    } else {
        LOGF("   enganchado. El juego ya recibe el mando 2 como si fuera el 1.\n");
    }
    log_flush();
    return n;
}

// 20 s jugando con el mando 2, apuntando en el log lo que pasa. Un vistazo a estas lineas
// dice si el juego esta leyendo el mando 2 y si Leon se mueve.
static void re4_inp_monitor(int slot, uintptr_t leon_obj, int step_no, int seconds) {
    char msg[240];
    snprintf(msg, sizeof(msg), "AHORA todo con el MANDO 2: anda y gira la camara (%d s)", seconds);
    notify_step(step_no, msg);
    re4_sleep(3);

    float x0 = 0.0f;
    float z0 = 0.0f;
    if (leon_obj != 0) {
        x0 = re4_bits_to_float(re4_field_bits(leon_obj, 0x24));
        z0 = re4_bits_to_float(re4_field_bits(leon_obj, 0x44));
    }
    unsigned long c0 = g_hook_calls;
    unsigned long u0 = g_hook_used;

    LOGF("\n== MANDO 2 EN LA ENTRADA DEL JUEGO (%d s) ==\n", seconds);
    LOGF("   Leon antes: x=%.1f z=%.1f\n", x0, z0);
    log_flush();

    int fast = (re4_usleep(1000) == 0) ? 1 : 0;
    for (int t = 0; t < seconds; t++) {
        int ok = (re4_pad_read_one(slot) == 0);
        int lx = ok ? re4_pad_stick(g_pad_buf[slot][RE4_PAD_LX]) : 0;
        int ly = ok ? re4_pad_stick(g_pad_buf[slot][RE4_PAD_LY]) : 0;
        int rx = ok ? re4_pad_stick(g_pad_buf[slot][RE4_PAD_RX]) : 0;
        int ry = ok ? re4_pad_stick(g_pad_buf[slot][RE4_PAD_RY]) : 0;
        float x = x0;
        float z = z0;
        if (leon_obj != 0) {
            x = re4_bits_to_float(re4_field_bits(leon_obj, 0x24));
            z = re4_bits_to_float(re4_field_bits(leon_obj, 0x44));
        }
        LOGF("   t=%ds mando2 izq=%d,%d der=%d,%d | el juego leyo el mando %lu vez(ces), %lu con el 2 | Leon x=%.1f z=%.1f\n",
             t + 1, lx, ly, rx, ry, g_hook_calls, g_hook_used, x, z);
        log_flush();
        if (fast) {
            re4_usleep(1000000);
        } else {
            re4_sleep(1);
        }
    }

    if (leon_obj != 0) {
        float x1 = re4_bits_to_float(re4_field_bits(leon_obj, 0x24));
        float z1 = re4_bits_to_float(re4_field_bits(leon_obj, 0x44));
        LOGF("   Leon despues: x=%.1f z=%.1f (movimiento %.1f, %.1f)\n", x1, z1, x1 - x0, z1 - z0);
    }
    LOGF("== RESULTADO: %lu lecturas del mando, %lu con el mando 2 (en esta prueba %lu de %lu) ==\n",
         g_hook_calls, g_hook_used, g_hook_used - u0, g_hook_calls - c0);
    log_flush();
}

// Hilo aparte: mide la camara y el codigo que la usa (v1.16).
static void *re4_scan_thread(void *arg) {
    (void)arg;

    g_probe_fd = re4_open(RE4COOP_PROBE_PATH, RE4_O_WRONLY | RE4_O_CREAT | RE4_O_TRUNC, 0777);
    log_open(RE4COOP_SCAN_PATH);
    LOGF("==== re4coop v" RE4COOP_VER_STR " modo juego: el mando 2 juega ====\nbuild: %s\nprobe_fd=%d scan_fd=%d\n",
         BUILD_ID, g_probe_fd, g_fd);
    log_flush();

#if RE4COOP_GAME_MODE
    // v1.20: nada de fases, como en la 1.19, pero con dos cambios importantes:
    //   - se abre SOLO el mando del invitado (el mando 1 no se toca),
    //   - se espera a que el juego arranque antes de enganchar nada.
    // El reconocimiento de abajo sigue en el archivo (por si hace falta medir algo), pero ya
    // no se ejecuta.
    {
        notify_step(2, "re4coop v" RE4COOP_VER_STR ": esperando a que arranque el juego...");
        re4_sleep(8);
        notify_step(3, "re4coop v" RE4COOP_VER_STR ": buscando el mando 2 (el invitado)...");
        LOGF("\n== MODO JUEGO: mando 2 = el de la otra cuenta; el mando 1 no se toca ==\n");
        if (re4_pad_resolve() != 0) {
            LOGF("   libScePad no aparece\n");
        }
        log_flush();
        g_pad_n = 0;
        int slot = -1;
        for (int tries = 0; tries < 6 && slot < 0; tries++) {
            re4_pad_open_guest();
            if (g_pad_n > 0) {
                slot = 0;
            } else {
                LOGF("   intento %d: todavia no vi el mando del invitado\n", tries + 1);
                log_flush();
                re4_sleep(2);
            }
        }
        if (slot < 0) {
            LOGF("   no hay invitado: barro todas las cuentas, como antes\n");
            log_flush();
            re4_pad_open_all();
            slot = re4_pad_probe(3, 5);
        }
        if (slot >= 0) {
            LOGF("\n== MODO JUEGO: mando 2 = cuenta 0x%x, handle %d ==\n",
                 g_pad_user[slot], g_pad_handle[slot]);
            log_flush();
        }
        if (slot >= 0 && re4_inp_redirect(slot, 4) > 0) {
#if RE4COOP_LIMPIO
            // v1.40: modo limpio. Nada de buscar a Ashley ni a Krauser de fondo (eso era lo
            // que hacia tirones y lo que te movia al personaje). Solo el hilo de la sonda,
            // que espera a que pulses y no toca el juego.
            notify_step(5, "MODO LIMPIO: el juego intacto; L1+R1+L3 = sonda");
            {
                void *th = NULL;
                int r = re4_thread_create(&th, NULL, re4_sonda_thread, NULL, "re4coop_sonda");
                if (r != 0) {
                    LOGF("   no pude arrancar el hilo de la sonda (0x%08X)\n", (unsigned int)r);
                } else {
                    LOGF("   hilo de la sonda en marcha (modo limpio, sin buscar nada)\n");
                }
                log_flush();
            }
#else
            notify_step(5, "LISTO: mando 2 mueve a Leon; L1+R1+R3 = probar modelo");
            // v1.43: el gancho pasivo de la 1.42 sigue igual (mando 2 suma sus botones y
            // ejes al mando del juego, como la v1.20 que funciono sin caidas). Se anade un
            // unico hilo ligero que solo mira el mando 2 para el combo del modelo.
            LOGF("   v1.44: gancho pasivo + dial de fichas de modelo (sin busquedas)\n");
            {
                void *th = NULL;
                int r = re4_thread_create(&th, NULL, re4_lab_thread, NULL, "re4coop_lab");
                if (r != 0) {
                    LOGF("   no pude arrancar el hilo del laboratorio (0x%08X)\n",
                         (unsigned int)r);
                } else {
                    LOGF("   hilo del laboratorio en marcha (solo mira el mando 2)\n");
                }
            }
            log_flush();
#endif
            re4_hook_keep();
        } else if (slot >= 0) {
            notify_step(6, "no pude enganchar el mando 2: queda anotado en el log");
            re4_sleep(3);
        } else {
            notify_step(6, "no vi el mando 2: queda anotado en el log");
            re4_sleep(3);
        }
        log_close();
        if (g_probe_fd >= 0) {
            re4_close(g_probe_fd);
            g_probe_fd = -1;
        }
        return NULL;
    }
#endif

    notify_step(7, "entra a tu partida: empiezo en cuanto te vea");
    re4_sleep(RE4COOP_FIRST_SCAN_SECS);

    // Foto de todos los objetos vivos. Si todavia no estas jugando, se repite.
    int leon = -1;
    for (int tries = 0; tries < 4; tries++) {
        re4_det_collect();
        leon = re4_find_leon();
        if (leon >= 0) {
            break;
        }
        LOGF("== intento %d: todavia no hay partida cargada ==\n", tries + 1);
        log_flush();
        notify_step(7, "no te veo todavia: sigo esperando 10 s mas");
        re4_sleep(10);
    }
    re4_det_list();
    log_flush();

    uintptr_t leon_obj = 0;
    unsigned char leon_img[DET_BYTES];
    for (int k = 0; k < DET_BYTES; k++) {
        leon_img[k] = 0;
    }
    if (leon >= 0) {
        leon_obj = (uintptr_t)g_det[leon].obj;
        g_leon_live = leon_obj;   // v1.22: la Ashley buena es la que va al lado de Leon
        LOGF("\n== LEON: candidato C%03d slot=0x%llx obj=0x%llx vt=0x%llx (sin nombre, 23 funciones)\n",
             leon, (unsigned long long)g_det[leon].slot, (unsigned long long)leon_obj,
             (unsigned long long)g_det[leon].vt);
        const unsigned char *lp = (const unsigned char *)(uintptr_t)leon_obj;
        for (int k = 0; k < DET_BYTES; k++) {
            leon_img[k] = lp[k];
        }
        re4_dump_full(leon_obj, "LEON quieto");
    } else {
        LOGF("\n== LEON: no encontrado: no podre medir el movimiento ==\n");
    }

    int ncam = re4_cam_collect();
    LOGF("\n== CAMARA: %d objetos en el bloque de la camara ==\n", ncam);
    for (int i = 0; i < ncam; i++) {
        uint64_t vt = re4_rd64((const unsigned char *)(uintptr_t)g_cam_obj[i]);
        LOGF("   c%d slot=0x%llx obj=0x%llx vt=0x%llx\n", i,
             (unsigned long long)g_cam_slot[i], (unsigned long long)g_cam_obj[i],
             (unsigned long long)vt);
        re4_dump_full(g_cam_obj[i], "CAMARA");
    }
    log_flush();

    // Fase 1: caminar. La camara sigue a Leon, asi que su posicion tambien se mueve.
    notify_step(8, "AHORA camina recto y sin parar: cuento 10 s desde YA");
    re4_sleep(3);
    re4_cam_snap(g_cam_a);
    re4_cam_snap(g_cam_b);
    for (int s = 0; s < 10; s++) {
        char lab[40];
        snprintf(lab, sizeof(lab), "caminando T%02d", s);
        re4_cam_diff(g_cam_b, lab);
        re4_cam_snap(g_cam_b);
        re4_sleep(1);
    }
    re4_det_report("fase 1: caminaste");
    BestMove best;
    BestMove second;
    best.off = -1;
    best.valid = 0;
    best.before = 0.0f;
    best.after = 0.0f;
    best.delta = 0.0f;
    second = best;
    if (leon >= 0) {
        best = re4_leon_moved(leon_obj, leon_img, &second);
        re4_dump_full(leon_obj, "LEON despues de caminar");
        re4_log_float("giro(+0xb4)", re4_bits_to_float(re4_field_bits(leon_obj, 0xb4)));
        LOGF("\n");
    }
    re4_cam_snap(g_cam_c);   // foto al dejar de caminar: sirve para el empujon
    log_flush();

    // Fase 2: girar la camara sin caminar. Aqui se ve el giro y no la posicion.
    notify_step(9, "AHORA gira la camara con el STICK DERECHO: 8 s");
    re4_sleep(3);
    for (int s = 0; s < 8; s++) {
        char lab[40];
        snprintf(lab, sizeof(lab), "girando camara T%02d", s);
        re4_cam_diff(g_cam_b, lab);
        re4_cam_snap(g_cam_b);
        re4_sleep(1);
    }
    log_flush();

    // Fase 3: el empujon controlado.
    re4_cam_nudge(10);

    // Fase 4: quien usa esos datos en el codigo del juego.
    LOGF("\n== QUIEN USA LA CAMARA EN EL CODIGO ==\n");
    for (int i = 0; i < ncam; i++) {
        char lab[48];
        snprintf(lab, sizeof(lab), "la ranura de la camara c%d", i);
        re4_find_refs(g_cam_slot[i], lab);
        snprintf(lab, sizeof(lab), "el objeto de la camara c%d", i);
        re4_find_refs(g_cam_obj[i], lab);
    }
    if (leon >= 0) {
        re4_find_refs(g_det[leon].slot, "la ranura de Leon");
        re4_find_refs((uintptr_t)g_det[leon].vt, "la vtable de Leon");
    }
    log_flush();

    // Fase 5: el mando 2, solo para confirmar que sigue funcionando igual.
    uintptr_t parts = 0;
    if (leon >= 0 && best.valid) {
        parts = re4_find_parts(leon_obj, best.off);
        LOGF("\n== cParts (el nodo que se dibuja): 0x%llx ==\n", (unsigned long long)parts);
        log_flush();
        int npads = re4_pad_open_all();
        LOGF("\n== mandos abiertos: %d ==\n", npads);
        log_flush();
        int slot = re4_pad_probe(11, 6);
        if (slot >= 0) {
            char m2[120];
            snprintf(m2, sizeof(m2), "mando 2 en handle %d. Ahora lo mueves tu", g_pad_handle[slot]);
            notify_step(12, m2);
            re4_pad_drive(leon_obj, best.off, second.valid ? second.off : -1, parts, slot, 13);
            int cam_idx = (g_cam_n >= 7) ? 6 : (g_cam_n - 1);
            re4_cam_drive(cam_idx, slot, 14);
            // v1.18: la via limpia. El juego recibe el mando 2 como si fuera el 1, asi que
            // es el quien mueve a Leon con su animacion y quien mueve la camara.
            if (slot >= 0 && re4_inp_redirect(slot, 15) > 0) {
                re4_inp_monitor(slot, leon_obj, 16, 20);
            } else {
                notify_step(16, "no pude enganchar el mando 2: queda anotado en el log");
                re4_sleep(3);
            }
            // v1.18: el mando 2 se queda abierto a proposito. Si se cerrara al terminar,
            // el juego dejaria de recibirlo. Los demas (si hubiera) se cierran igual.
            if (g_pad_close != NULL) {
                for (int k = 0; k < g_pad_n; k++) {
                    if (g_pad_owned[k] && k != slot) {
                        g_pad_close(g_pad_handle[k]);
                    }
                }
            }
            LOGF("   el mando 2 queda abierto: puedes seguir jugando con el\n");
            log_flush();
        } else {
            notify_step(12, "no vi el mando 2: queda anotado en el log");
            re4_sleep(2);
        }
    }

    log_close();
    if (g_probe_fd >= 0) {
        re4_close(g_probe_fd);
        g_probe_fd = -1;
    }
    notify_step(18, "terminado. Copia re4coop_scan.txt y re4coop_log.txt");
    return NULL;
}

// ---------------------------------------------------------------- plugin

int32_t attr_public plugin_load(int32_t argc, const char* argv[]) {
    char msg[200] = {0};

    final_printf("[GoldHEN] <%s\\Ver.0x%08x> %s\n", g_pluginName, g_pluginVersion, __func__);

    // 1: lo primero que se ve. Si no sale, el plugin ni cargo.
    snprintf(msg, sizeof(msg), "plugin_load inicio (%s)", BUILD_ID);
    notify_step(1, msg);

    log_open(RE4COOP_LOG_PATH);
    LOGF("==== re4coop v" RE4COOP_VER_STR " reconocimiento ====\nbuild: %s\n", BUILD_ID);
#if RE4COOP_SEGURO
    // v1.41: aqui se acaba todo. Nada de listar modulos, nada de buscar clases, nada de
    // hilos, nada de mandos. Se escribe el archivo y el plugin se queda dormido.
    LOGF("\n== MODO SEGURO (v" RE4COOP_VER_STR "): el plugin no toca el juego ==\n");
    LOGF("   cero hilos, cero ganchos, cero mandos, cero memoria del juego.\n");
    LOGF("   es una prueba para saber si el fallo CE-34878-0 es del plugin o no.\n");
    LOGF("   si el juego va bien con esto, el fallo era nuestro.\n");
    log_flush();
    log_close();
    snprintf(msg, sizeof(msg), "v" RE4COOP_VER_STR " MODO SEGURO: no toco el juego");
    notify_step(2, msg);
    return 0;
#endif

    // 2: modulos cargados (el juego es el primero de la lista).
    static int handles[256];
    unsigned long count = 0;
    int r = re4_module_list(handles, 256, &count);
    if (r != 0 || count == 0) {
        snprintf(msg, sizeof(msg), "no pude listar los modulos (error 0x%08X)", (unsigned int)r);
        notify_step(2, msg);
        LOGF("error: sceKernelGetModuleList = 0x%08X\n", (unsigned int)r);
        log_close();
        return 0;
    }
    if (count > 256) {
        count = 256;
    }

    static Re4ModuleInfo main_info;
    int main_ok = 0;
    LOGF("== modulos (%lu) ==\n", count);
    for (unsigned long i = 0; i < count; i++) {
        Re4ModuleInfo mi;
        mi.size = sizeof(mi);
        int rr = re4_module_info(handles[i], &mi);
        if (rr != 0) {
            LOGF("[%lu] handle=%d error=0x%08X\n", i, handles[i], (unsigned int)rr);
            continue;
        }
        mi.name[sizeof(mi.name) - 1] = 0;
        LOGF("[%lu] %s", i, mi.name);
        for (uint32_t k = 0; k < mi.seg_count && k < 4; k++) {
            LOGF(" | 0x%llx+0x%x p%d", (unsigned long long)(uintptr_t)mi.seg[k].address, (unsigned int)mi.seg[k].size, (int)mi.seg[k].prot);
        }
        LOGF("\n");
        if (re4_contains(mi.name, "libScePad")) {
            g_mod_pad = handles[i];
        }
        if (re4_contains(mi.name, "libSceUserService")) {
            g_mod_user = handles[i];
        }
        if (i == 0) {
            main_info = mi;
            main_ok = 1;
        }
    }
    if (!main_ok) {
        notify_step(2, "no pude leer los datos del modulo principal");
        log_close();
        return 0;
    }
    main_info.name[sizeof(main_info.name) - 1] = 0;
    LOGF("== modulo principal ==\nnombre=%s fingerprint=", main_info.name);
    for (int k = 0; k < 20; k++) {
        LOGF("%02X", (unsigned int)main_info.fingerprint[k]);
    }
    LOGF("\n");
    re4_load_segments(&main_info);
    snprintf(msg, sizeof(msg), "modulos: %lu. Principal: %.60s base 0x%llx", count, main_info.name, (unsigned long long)g_base);
    notify_step(2, msg);

    // 3: escaneo estatico (puede tardar un momento).
    notify_step(3, "buscando clases y vtables en el juego...");
    re4_collect_names();
    re4_collect_typeinfos();
    re4_collect_census();
    re4_find_code_refs();

    // 4: resultado del escaneo.
    snprintf(msg, sizeof(msg), "nombres de clase: %d, vtables: %d", g_nnames, g_ncen);
    notify_step(4, msg);
    re4_write_static_report();

    // 5: el log.
    log_flush();
    if (g_fd < 0) {
        snprintf(msg, sizeof(msg), "no pude abrir el log (error 0x%08X)", (unsigned int)g_fd);
    } else {
        snprintf(msg, sizeof(msg), "log escrito (%lu bytes)", g_total);
    }
    log_close();
    notify_step(5, msg);

    // 6: hilo que mide en vivo cuando ya estes jugando.
    void *thread = NULL;
    int tr = re4_thread_create(&thread, NULL, re4_scan_thread, NULL, "re4coop_scan");
    if (tr != 0) {
        snprintf(msg, sizeof(msg), "no pude crear el hilo de escaneo (error 0x%08X)", (unsigned int)tr);
    } else {
        snprintf(msg, sizeof(msg), "listo. Entra a tu partida YA: la medicion empieza en %d s", RE4COOP_FIRST_SCAN_SECS);
    }
    notify_step(6, msg);
    return 0;
}

int32_t attr_public plugin_unload(int32_t argc, const char* argv[]) {
    final_printf("[GoldHEN] <%s\\Ver.0x%08x> %s\n", g_pluginName, g_pluginVersion, __func__);
    return 0;
}

s32 attr_module_hidden module_start(s64 argc, const void *args)
{
    return 0;
}

s32 attr_module_hidden module_stop(s64 argc, const void *args)
{
    return 0;
}
