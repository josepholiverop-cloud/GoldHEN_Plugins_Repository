#include <stddef.h>
#include <stdint.h>
#include "plugin_common.h"

attr_public const char *g_pluginName = "re4coop";
attr_public const char *g_pluginDesc = "RE4 coop - registro puntual de personajes";
attr_public const char *g_pluginAuth = "re4coop";
attr_public uint32_t g_pluginVersion = 0x00000004;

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
#define REPORT "/data/GoldHEN/re4coop_v004.txt"
#define PENDING REPORT ".part"
#define SCRATCH "/data/GoldHEN/re4coop_v004.tmp"
#define LEON_CLASS  0xd28500u
#define ASH_CLASS   0xd27ef0u
#define KRA_CLASS   0xd28410u
#define PROBE_LIMIT 16000u

extern int file_open(const char *, int, int) __asm__("sceKernelOpen");
extern long file_write(int, const void *, size_t) __asm__("sceKernelWrite");
extern long file_write_at(int, const void *, size_t, int64_t) __asm__("sceKernelPwrite");
extern long file_read_at(int, void *, size_t, int64_t) __asm__("sceKernelPread");
extern int file_close(int) __asm__("sceKernelClose");
extern int rename_file(const char *, const char *) __asm__("sceKernelRename");
extern int unlink_file(const char *) __asm__("sceKernelUnlink");
extern uint64_t process_us(void) __asm__("sceKernelGetProcessTime");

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
static uintptr_t slots[512], seen[16384];
static unsigned probes, unreadable_blocks;
static unsigned hits;
static uint32_t const class_id[] = {LEON_CLASS, ASH_CLASS, KRA_CLASS};
static const char *const label[] = {"Leon/jugador", "Ashley acompanante", "Clase de Krauser"};
typedef struct {
    uintptr_t slot, object;
    int type;
} Match;
static Match matches[12];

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

static void screen_slot(uintptr_t slot)
{
    static char hex[2 * sizeof(slot) + 1];
    size_t start = sizeof(hex) - 1;
    hex[start] = 0;
    do {
        hex[--start] = "0123456789abcdef"[slot & 15];
        slot >>= 4;
    } while (slot);
    screen_add(" ref 0x");
    screen_add(hex + start);
}

static void report_number(uint64_t value, unsigned base)
{
    static char digits[32];
    unsigned end = sizeof(digits) - 1;
    digits[end] = 0;
    do {
        digits[--end] = "0123456789abcdef"[value % base];
        value /= base;
    } while (value);
    report_text(digits + end);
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

static void remember(uintptr_t slot, uintptr_t obj, uintptr_t vt)
{
    unsigned type;
    for (type = 0; type < 3 && class_id[type] != vt; ++type) {}
    if (type == 3 || hits == sizeof(matches)/sizeof(matches[0])) return;
    for (unsigned i = 0; i < hits; ++i)
        if (matches[i].object == obj) return;
    matches[hits++] = (Match){slot, obj, (int)type};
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

static const char *measure_scene(void)
{
    static const uintptr_t player_slots[] = {0xd58ee0, 0xea5b10};
    if (!mapped_game()) {
        return "No se pudo identificar el juego";
    }
    for (unsigned i = 0; i < 2; ++i) {
        uintptr_t p, vt;
        if (snapshot(player_slots[i], &p, sizeof(p)) && actor_pointer(p) &&
            snapshot(p, &vt, sizeof(vt)) && vt == LEON_CLASS)
            remember(player_slots[i], p, vt);
    }
    if (!hits) {
        return "No se pudo identificar a Leon";
    }
    uint64_t start = process_us();
    int limited = 0;
    for (unsigned s = 0; s < game.count && !limited; ++s) {
        const Segment *seg = &game.seg[s];
        if ((seg->prot & 7) != 3 || !seg->address) continue;
        for (size_t off = 0; off < seg->size; off += sizeof(slots)) {
            if (should_stop()) return "Medicion interrumpida";
            if (process_us() - start >= 6000000 || probes >= PROBE_LIMIT) {
                limited = 1;
                break;
            }
            size_t bytes = seg->size - off;
            if (bytes > sizeof(slots)) bytes = sizeof(slots);
            uintptr_t addr = seg->address + off;
            if (!snapshot(addr, slots, bytes)) { ++unreadable_blocks; continue; }
            for (size_t j = 0; j < bytes / sizeof(slots[0]) && probes < PROBE_LIMIT; ++j) {
                uintptr_t obj = slots[j], vt;
                if (!actor_pointer(obj)) continue;
                size_t idx = ((obj >> 4) ^ (obj >> 18)) & 16383;
                if (seen[idx] == obj) continue;
                seen[idx] = obj;
                ++probes;
                if (snapshot(obj, &vt, sizeof(vt))) remember(addr + j * sizeof(obj), obj, vt);
            }
        }
    }
    report_text("Referencias comprobadas: "); report_number(probes, 10);
    report_text("; bloques ilegibles: "); report_number(unreadable_blocks, 10);
    report_text(limited || probes == PROBE_LIMIT ? "; recorrido limitado.\n" : "; fin del recorrido directo.\n");
    report_text("Candidatos distintos: "); report_number(hits, 10);
    report_text(" (capacidad 12).\n");
    static float first[12][3];
    unsigned first_ok = 0;
    int ash_found = -1;
    int ash_moved = 0;
    /* Dos muestras de posicion; se vuelve a verificar referencia y clase cada vez. */
    for (unsigned t = 0; t < 2 && !should_stop(); ++t) {
        report_text(t ? "Muestra B\n" : "Muestra A\n");
        for (unsigned i = 0; i < hits; ++i) {
            Match *m = &matches[i];
            uintptr_t current;
            static union { uint64_t alignment; unsigned char data[0x48]; } image;
            uintptr_t vt = 0;
            report_text(label[m->type]); report_text(" referencia=0x"); report_number(m->slot, 16);
            if (!snapshot(m->slot, &current, sizeof(current)) || current != m->object ||
                !snapshot(current, image.data, sizeof(image.data))) {
                report_text(" referencia cambio o dejo de leerse\n"); continue;
            }
            __builtin_memcpy(&vt, image.data, sizeof(vt));
            if (vt != class_id[m->type]) { report_text(" clase cambio\n"); continue; }
            static const unsigned offsets[] = {0x24, 0x28, 0x44};
            int valid = 1, moved = 0;
            report_text(" xyz=(");
            for (unsigned k = 0; k < 3; ++k) {
                float f;
                __builtin_memcpy(&f, image.data + offsets[k], sizeof(f));
                if (k) report_text(",");
                if (!(f > -1000000.0f && f < 1000000.0f)) { valid = 0; report_text("?"); continue; }
                if (!t) first[i][k] = f;
                else if ((first_ok & (1u << i)) &&
                         (f - first[i][k] > 1.0f || first[i][k] - f > 1.0f)) moved = 1;
                if (f < 0) { report_text("-"); f = -f; }
                report_number((uint32_t)f, 10);
            }
            if (valid && !t) first_ok |= 1u << i;
            if (t && valid && (first_ok & (1u << i)) && m->type == 1 &&
                (ash_found < 0 || (moved && !ash_moved))) {
                ash_found = (int)i;
                ash_moved = moved;
            }
            report_text(")\n");
        }
        if (!t) for (int j = 0; j < 20 && !should_stop(); ++j) wait_us(50000);
    }
    if (ash_found >= 0) {
        screen_add(ash_moved ? "Ashley: movimiento" : "Ashley: sin movimiento medido");
        screen_slot(matches[ash_found].slot);
        return screen;
    }
    return limited || probes >= PROBE_LIMIT || unreadable_blocks || hits == 12
        ? "Ashley sin confirmar (recorrido parcial)" : "Ashley sin confirmar en dos muestras";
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
    report_len = 0;
    overflow = 0;
    screen[0] = 0;
    int triggered = 0;
    probes = unreadable_blocks = hits = 0;
    for (size_t i = 0; i < sizeof(seen)/sizeof(seen[0]); ++i) seen[i] = 0;
    report_text("RE4COOP v0.04 | Campana | esperando R3 del invitado.\n");
    int ready = 0;
    int owned = 0;
    int handle = -1;
    int released = 0;
    int prompted = 0;
    const char *result = "v0.04 - No encontre el mando del invitado";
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
                result = "v0.04 - Se perdio la lectura del mando 2";
            } else {
                const uint32_t r3 = 0x04;
                if (!prompted) {
                    NotifyStatic(TEX_ICON_SYSTEM, "v0.04 - Con Ashley en pantalla, pulsa R3 en mando 2");
                    prompted = 1;
                }
                if (((uint32_t)pad_state[0] & r3) == 0)
                    released = 1;
                else if (released) {
                    triggered = 1;
                    result = capture();
                    break;
                }
                result = "v0.04 - Tiempo terminado sin recibir R3";
            }
        }
        wait_us(50000);
    }
    if (owned && handle >= 0)
        pad_close(handle);
    if (!ready) result = "v0.04 - Servicios de mando no disponibles";
    if (!should_stop()) {
        if (triggered) {
            if (result != screen) screen_add(result);
            report_text(screen);
            report_text("\n");
            screen_add(save_report() ? " | log OK" : " | log no guardado");
            NotifyStatic(TEX_ICON_SYSTEM, screen);
        } else {
            NotifyStatic(TEX_ICON_SYSTEM, result);
        }
    }
    return NULL;
}

int32_t attr_public plugin_load(int32_t argc, const char *argv[])
{
    (void)argc;
    (void)argv;
    if (worker != NULL)
        return 0;
    __atomic_store_n(&stopping, 0, __ATOMIC_RELEASE);
    NotifyStatic(TEX_ICON_SYSTEM, "RE4COOP v0.04 - cargado");
    void *thread = NULL;
    if (start_thread(&thread, NULL, check_guest, NULL, "re4coop_pad") != 0)
        NotifyStatic(TEX_ICON_SYSTEM, "v0.04 - No se pudo iniciar la lectura");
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
