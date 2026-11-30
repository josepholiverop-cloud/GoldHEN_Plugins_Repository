#include <stddef.h>
#include <stdint.h>
#include "plugin_common.h"

attr_public const char *g_pluginName = "re4coop";
attr_public const char *g_pluginDesc = "RE4 coop - fichas de Leon y Ashley";
attr_public const char *g_pluginAuth = "re4coop";
attr_public uint32_t g_pluginVersion = 0x00000006;

extern int list_modules(int *, size_t, size_t *) __asm__("sceKernelGetModuleList");
extern int get_symbol(int, const char *, void **) __asm__("sceKernelDlsym");
extern int start_thread(void **, const void *, void *(*)(void *), void *, const char *)
    __asm__("scePthreadCreate");
extern int join_thread(void *, void **) __asm__("scePthreadJoin");
extern int wait_us(unsigned int) __asm__("sceKernelUsleep");

typedef int (*GetInitialUser)(int *);
typedef int (*GetUsers)(int *);
typedef int (*GetHandle)(int, int, int);
typedef int (*OpenPad)(int, int, int, const void *);
typedef int (*ReadPad)(int, void *);
typedef int (*ClosePad)(int);

static GetInitialUser initial_user;
static GetUsers logged_users;
static GetHandle pad_handle;
static OpenPad pad_open;
static ReadPad pad_read;
static ClosePad pad_close;

static int modules[256];
static size_t module_count;
static int users[4];
static const uint64_t open_params[2];
/* El primer campo son los botones. Se reserva espacio alineado para el estado completo. */
static uint64_t pad_state[32];
static void *worker;
static int stopping;

static int should_stop(void)
{
    return __atomic_load_n(&stopping, __ATOMIC_ACQUIRE);
}

static void *find_service(const char *name)
{
    for (size_t i = 0; i < module_count; ++i) {
        void *fn = NULL;
        if (get_symbol(modules[i], name, &fn) == 0 && fn != NULL)
            return fn;
    }
    return NULL;
}

static int load_services(void)
{
    module_count = 0;
    if (list_modules(modules, 256, &module_count) != 0 || module_count > 256)
        return 0;
    initial_user = (GetInitialUser)find_service("sceUserServiceGetInitialUser");
    logged_users = (GetUsers)find_service("sceUserServiceGetLoginUserIdList");
    pad_handle = (GetHandle)find_service("scePadGetHandle");
    pad_open = (OpenPad)find_service("scePadOpen");
    pad_read = (ReadPad)find_service("scePadReadState");
    pad_close = (ClosePad)find_service("scePadClose");
    return initial_user && logged_users && pad_handle && pad_open && pad_read && pad_close;
}

/* Para esta prueba solo se usan dos sesiones: la principal y la del invitado. */
static int open_guest(int *owned)
{
    int main_user;
    if (initial_user(&main_user) != 0 || main_user <= 0 || logged_users(users) != 0)
        return -1;
    int guest = -1;
    int main_present = 0;
    for (size_t i = 0; i < 4; ++i) {
        if (users[i] == main_user)
            main_present = 1;
        else if (users[i] != 0 && users[i] != -1) {
            if (guest != -1 && guest != users[i])
                return -1;
            guest = users[i];
        }
    }
    if (!main_present || guest == -1)
        return -1;
    for (int index = 0; index < 4; ++index) {
        int h = pad_handle(guest, 0, index);
        if (h >= 0) {
            *owned = 0;
            return h;
        }
        h = pad_open(guest, 0, index, open_params);
        if (h >= 0) {
            *owned = 1;
            return h;
        }
    }
    return -1;
}

/* Medición puntual para CUSA04885 01.01. Solo guarda resultados de personajes. */
#define REPORT "/data/GoldHEN/re4coop_v006.txt"
#define PENDING REPORT ".part"
#define SCRATCH "/data/GoldHEN/re4coop_v006.tmp"
#define LEON_CLASS  0xd28500u
#define ASH_CLASS   0xd27ef0u
#define ASH_SLOT 0xea5b18u
#define CATALOG_ADDRESS 0xe8f6f8u
#define CATALOG_CLASS 0xd25c58u
#define RECORD_CLASS 0xd315a8u

extern int file_open(const char *, int, int) __asm__("sceKernelOpen");
extern long file_write(int, const void *, size_t) __asm__("sceKernelWrite");
extern long file_write_at(int, const void *, size_t, int64_t) __asm__("sceKernelPwrite");
extern long file_read_at(int, void *, size_t, int64_t) __asm__("sceKernelPread");
extern int file_close(int) __asm__("sceKernelClose");
extern int rename_file(const char *, const char *) __asm__("sceKernelRename");
extern int unlink_file(const char *) __asm__("sceKernelUnlink");

typedef struct {
    uintptr_t address;
    uint32_t size;
    int32_t prot;
} Segment;
typedef struct {
    size_t size;
    char name[256];
    Segment seg[4];
    uint32_t count;
    uint8_t fingerprint[20];
} GameInfo;
extern int module_info(int, GameInfo *) __asm__("sceKernelGetModuleInfo");

static GameInfo game;
static char report[8192];
static size_t report_len;
static int temp_fd = -1;
static int overflow;
static char screen[192];
static void report_text(const char *s)
{
    while (*s && report_len < sizeof(report))
        report[report_len++] = *s++;
    if (*s) overflow = 1;
}

/* Conservar el ultimo informe completo si la escritura o lectura falla. */
static int save_report(void)
{
    if (overflow || report_len == 0) return 0;
    int fd = file_open(PENDING, 0x602, 0644);
    if (fd < 0) return 0;
    size_t written = 0;
    while (written < report_len) {
        long n = file_write(fd, report + written, report_len - written);
        if (n <= 0 || (size_t)n > report_len - written) break;
        written += (size_t)n;
    }
    static char check[256];
    size_t pos = 0;
    while (written == report_len && pos < report_len) {
        size_t count = report_len - pos;
        if (count > sizeof(check)) count = sizeof(check);
        long n = file_read_at(fd, check, count, (int64_t)pos);
        if (n <= 0 || (size_t)n > count) break;
        for (long i = 0; i < n; ++i) {
            if (check[i] != report[pos + (size_t)i]) goto done;
        }
        pos += (size_t)n;
    }
done:
    if (file_close(fd) == 0 && pos == report_len && rename_file(PENDING, REPORT) == 0)
        return 1;
    unlink_file(PENDING);
    return 0;
}

static void screen_add(const char *s)
{
    size_t i = 0;
    while (screen[i]) ++i;
    while (*s && i + 1 < sizeof(screen)) screen[i++] = *s++;
    screen[i] = 0;
}

/* La copia la hace libkernel; nunca se dereferencia un puntero de la partida. */
static int snapshot(uintptr_t address, void *out, size_t n)
{
    return file_write_at(temp_fd, (const void *)address, n, 0) == (long)n &&
           file_read_at(temp_fd, out, n, 0) == (long)n;
}

static int actor_pointer(uintptr_t p)
{
    return p >= 0x100000000ULL && p < 0x80000000000ULL && (p & 7) == 0;
}

static int mapped_game(void)
{
    game.size = sizeof(game);
    if (!module_count || module_info(modules[0], &game) != 0 ||
        !game.count || game.count > 4) return 0;
    uintptr_t base = UINTPTR_MAX;
    for (unsigned s = 0; s < game.count; ++s) {
        const Segment *seg = &game.seg[s];
        if ((seg->prot & 1) && seg->size && seg->address && seg->address < base)
            base = seg->address;
    }
    return base == 0x400000;
}

/* El formato del catalogo es el registrado en CUSA04885 01.01. */
typedef struct {
    uintptr_t type, records;
    uint32_t count, stride;
} Catalog;

static int read_catalog(Catalog *c)
{
    return snapshot(CATALOG_ADDRESS, c, sizeof(*c)) && c->type == CATALOG_CLASS &&
           actor_pointer(c->records) && c->count > 0 && c->count <= 2000 && c->stride == 424;
}

static int catalog_index(const Catalog *c, uintptr_t record, unsigned *index)
{
    uintptr_t vt;
    if (record < c->records) return 0;
    uintptr_t diff = record - c->records;
    if (diff % c->stride || diff / c->stride >= c->count ||
        !snapshot(record, &vt, sizeof(vt)) || vt != RECORD_CLASS) return 0;
    *index = (unsigned)(diff / c->stride);
    return 1;
}

/* Devuelve un indice solo si el objeto, el enlace y la ficha pasan sus comprobaciones. */
static const char *model_index(uintptr_t slot, uintptr_t type, const Catalog *c, unsigned *index)
{
    uintptr_t obj, vt, link, record;
    if (!snapshot(slot, &obj, sizeof(obj)) || !actor_pointer(obj) ||
        !snapshot(obj, &vt, sizeof(vt)) || vt != type) return "sin actor";
    if (!snapshot(obj + 0x920, &link, sizeof(link)) || !actor_pointer(link)) return "sin enlace";
    if (!snapshot(link + 0x48, &record, sizeof(record)) || !actor_pointer(record) ||
        record < c->records) return "sin ficha";
    if (!catalog_index(c, record, index)) return "fuera de catalogo";
    uintptr_t current;
    if (!snapshot(slot, &current, sizeof(current)) || current != obj ||
        !snapshot(obj + 0x920, &current, sizeof(current)) || current != link ||
        !snapshot(link + 0x48, &current, sizeof(current)) || current != record)
        return "lectura cambio";
    return NULL;
}

static const char *decimal(unsigned index)
{
    static char digits[12];
    unsigned i = sizeof(digits) - 1;
    digits[i] = 0;
    do {
        digits[--i] = (char)('0' + index % 10);
        index /= 10;
    } while (index);
    return digits + i;
}

/* Solo los primeros 0xb8 bytes: hasta el campo de giro documentado en el proyecto.
   Se buscan referencias directas al catalogo y enlaces con ficha en +0x48. */
static void ashley_candidates(const Catalog *c)
{
    static uintptr_t fields[0xb8 / sizeof(uintptr_t)];
    uintptr_t obj, vt;
    if (!snapshot(ASH_SLOT, &obj, sizeof(obj)) || !actor_pointer(obj) ||
        !snapshot(obj, fields, sizeof(fields)) || fields[0] != ASH_CLASS) {
        screen_add("actor ilegible");
        return;
    }
    unsigned matches = 0;
    for (size_t i = 1; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        uintptr_t field = fields[i];
        if (!actor_pointer(field)) continue;
        uintptr_t indirect_record = 0;
        int indirect_read = snapshot(field + 0x48, &indirect_record, sizeof(indirect_record));
        for (unsigned indirect = 0; indirect <= 1; ++indirect) {
            if (indirect && !indirect_read) continue;
            uintptr_t record = indirect ? indirect_record : field;
            unsigned index;
            if (!catalog_index(c, record, &index)) continue;
            uintptr_t current;
            if (!snapshot(ASH_SLOT, &current, sizeof(current)) || current != obj ||
                !snapshot(obj, &vt, sizeof(vt)) || vt != ASH_CLASS ||
                !snapshot(obj + i * sizeof(field), &current, sizeof(current)) || current != field ||
                (indirect && (!snapshot(field + 0x48, &current, sizeof(current)) ||
                              current != record))) continue;
            static const char hex[] = "0123456789abcdef";
            unsigned off = (unsigned)(i * sizeof(field));
            static char path[] = "+0x00";
            path[3] = hex[off >> 4];
            path[4] = hex[off & 15];
            if (!matches) {
                screen_add("candidata ");
                screen_add(decimal(index));
                screen_add(" en ");
                screen_add(path);
                if (indirect) screen_add("/+0x48");
            }
            report_text("Candidata Ashley ");
            report_text(path);
            if (indirect) report_text("/+0x48");
            report_text(" ficha ");
            report_text(decimal(index));
            report_text("\n");
            ++matches;
        }
    }
    if (!matches) screen_add("sin candidata en zona leida");
    else if (matches > 1) { screen_add(" (rutas: "); screen_add(decimal(matches)); screen_add(")"); }
}

static const char *measure_scene(void)
{
    static Catalog before, after;
    if (!mapped_game()) return "No se pudo identificar el juego";
    if (!read_catalog(&before)) return "Catalogo sin confirmar";
    unsigned leon = 0, ashley = 0;
    const char *leon_error = model_index(0xea5b10u, LEON_CLASS, &before, &leon);
    if (leon_error)
        leon_error = model_index(0xd58ee0u, LEON_CLASS, &before, &leon);
    const char *ashley_error = model_index(ASH_SLOT, ASH_CLASS, &before, &ashley);
    screen_add("Leon: ");
    screen_add(leon_error ? leon_error : decimal(leon));
    screen_add(" | Ashley: ");
    if (!ashley_error) screen_add(decimal(ashley));
    else if (leon_error) screen_add(ashley_error);
    else ashley_candidates(&before);
    if (!read_catalog(&after) || before.records != after.records || before.count != after.count) {
        screen[0] = 0;
        return "Catalogo cambio durante la lectura";
    }
    return screen;
}

static const char *capture(void)
{
    report_text("R3 del invitado recibido. Inicio de la lectura.\n");
    temp_fd = file_open(SCRATCH, 0x602, 0600);
    if (temp_fd < 0) return "No se pudo abrir el auxiliar de lectura";
    const char *result;
    if (unlink_file(SCRATCH) != 0) {
        result = "Auxiliar de lectura bloqueado";
    } else {
        static const uint64_t marker = 0x524534u;
        uint64_t copy = 0;
        if (snapshot((uintptr_t)&marker, &copy, sizeof(copy)) && copy == marker)
            result = measure_scene();
        else
            result = "Fallo al copiar datos al auxiliar";
    }
    file_close(temp_fd);
    temp_fd = -1;
    return result;
}

static void *check_guest(void *arg)
{
    (void)arg;
    unsigned samples = 0;
    int ready = 0;
    int owned = 0;
    int handle = -1;
    int released = 0;
    int prompted = 0;
    const char *result = "v0.06 - No encontre el mando del invitado";
    /* Reintentar mientras el juego inicia sus servicios o se conecta el invitado. */
    for (unsigned tick = 0; tick < 3600 && !should_stop(); ++tick) {
        if (handle < 0 && tick % 20 == 0) {
            if (!ready)
                ready = load_services();
            if (ready)
                handle = open_guest(&owned);
        }
        if (handle >= 0) {
            if (pad_read(handle, pad_state) != 0) {
                if (owned)
                    pad_close(handle);
                handle = -1;
                owned = 0;
                released = 0;
                prompted = 0;
                result = "v0.06 - Se perdio la lectura del mando 2";
            } else {
                const uint32_t r3 = 0x04;
                if (!prompted) {
                    NotifyStatic(TEX_ICON_SYSTEM, "v0.06 - Con Ashley en pantalla, pulsa R3 en mando 2");
                    prompted = 1;
                }
                if (((uint32_t)pad_state[0] & r3) == 0)
                    released = 1;
                else if (released) {
                    released = 0;
                    ++samples;
                    report_len = 0;
                    overflow = 0;
                    screen[0] = 0;
                    report_text("RE4COOP v0.06 | Campana\n");
                    const char *outcome = capture();
                    if (outcome != screen) screen_add(outcome);
                    report_text(screen);
                    report_text("\n");
                    screen_add(save_report() ? " | log OK" : " | log no guardado");
                    NotifyStatic(TEX_ICON_SYSTEM, screen);
                    tick = 0;
                }
                result = "v0.06 - Tiempo terminado sin recibir R3";
            }
        }
        wait_us(50000);
    }
    if (owned && handle >= 0)
        pad_close(handle);
    if (!ready) result = "v0.06 - Servicios de mando no disponibles";
    if (!should_stop() && !samples) NotifyStatic(TEX_ICON_SYSTEM, result);
    return NULL;
}

int32_t attr_public plugin_load(int32_t argc, const char *argv[])
{
    (void)argc;
    (void)argv;
    if (worker != NULL)
        return 0;
    __atomic_store_n(&stopping, 0, __ATOMIC_RELEASE);
    NotifyStatic(TEX_ICON_SYSTEM, "RE4COOP v0.06 - cargado");
    void *thread = NULL;
    if (start_thread(&thread, NULL, check_guest, NULL, "re4coop_pad") != 0)
        NotifyStatic(TEX_ICON_SYSTEM, "v0.06 - No se pudo iniciar la lectura");
    else
        worker = thread;
    return 0;
}

int32_t attr_public plugin_unload(int32_t argc, const char *argv[])
{
    (void)argc;
    (void)argv;
    __atomic_store_n(&stopping, 1, __ATOMIC_RELEASE);
    if (worker != NULL) {
        int rc = join_thread(worker, NULL);
        if (rc != 0)
            return rc;
        worker = NULL;
    }
    return 0;
}

s32 attr_module_hidden module_start(s64 argc, const void *args)
{
    (void)argc;
    (void)args;
    return 0;
}

s32 attr_module_hidden module_stop(s64 argc, const void *args)
{
    (void)argc;
    (void)args;
    return 0;
}
