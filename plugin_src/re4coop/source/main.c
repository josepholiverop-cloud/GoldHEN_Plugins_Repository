#include <stddef.h>
#include <stdint.h>
#include "plugin_common.h"

attr_public const char *g_pluginName = "re4coop";
attr_public const char *g_pluginDesc = "RE4 coop - giro y lectura del recorrido de Ashley";
attr_public const char *g_pluginAuth = "re4coop";
attr_public uint32_t g_pluginVersion = 0x00000011;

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

/* Informes de Ashley para CUSA04885 01.01. */
#define REPORT "/data/GoldHEN/re4coop_v011.txt"
#define TURN_REPORT "/data/GoldHEN/re4coop_v011_giro.txt"
#define SCRATCH "/data/GoldHEN/re4coop_v011.tmp"
#define LEON_CLASS  0xd28500u
#define ASH_CLASS   0xd27ef0u
#define ASH_SLOT 0xea5b18u
#define ASH_YAW 0xb4u
#define ASH_X 0x24u
#define ASH_Z 0x44u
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
static int save_report(const char *path, const char *pending)
{
    if (overflow || report_len == 0) return 0;
    int fd = file_open(pending, 0x602, 0644);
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
    if (file_close(fd) == 0 && pos == report_len && rename_file(pending, path) == 0)
        return 1;
    unlink_file(pending);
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

/* Comprobar la identidad en las ranuras de la partida. */
static uintptr_t actor_in_slot(uintptr_t slot, uintptr_t expected)
{
    uintptr_t object, type;
    if (!snapshot(slot, &object, sizeof(object)) || !actor_pointer(object) ||
        !snapshot(object, &type, sizeof(type)) || type != expected) return 0;
    return object;
}

/* El descriptor y los dos personajes pertenecen a un solo gesto del invitado. */
static uintptr_t leon_slot;
static uintptr_t leon;
static uintptr_t ashley;
static unsigned confirmed_steps;
static unsigned angle_changes;

static const char *begin_gesture(void)
{
    confirmed_steps = 0;
    angle_changes = 0;
    if (!mapped_game()) return "Juego sin confirmar";
    temp_fd = file_open(SCRATCH, 0x602, 0600);
    if (temp_fd < 0) return "No se pudo abrir el auxiliar";
    if (unlink_file(SCRATCH) != 0) return "Auxiliar de lectura bloqueado";
    static const uint64_t marker = 0x524534u;
    uint64_t copy = 0;
    if (!snapshot((uintptr_t)&marker, &copy, sizeof(copy)) || copy != marker)
        return "Fallo al comprobar la lectura";

    leon_slot = 0xea5b10u;
    leon = actor_in_slot(leon_slot, LEON_CLASS);
    if (!leon) {
        leon_slot = 0xd58ee0u;
        leon = actor_in_slot(leon_slot, LEON_CLASS);
    }
    if (!leon) return "Leon sin confirmar";
    ashley = actor_in_slot(ASH_SLOT, ASH_CLASS);
    if (!ashley || ashley == leon) return "Ashley sin confirmar";
    return NULL;
}

static const char *turn_step(float radians, int single)
{
    if (actor_in_slot(ASH_SLOT, ASH_CLASS) != ashley)
        return "Cambio de escena; suelta la palanca";
    float angle;
    const uintptr_t yaw = ashley + ASH_YAW;
    const float pi = 3.14159265f;
    if (!snapshot(yaw, &angle, sizeof(angle)) || !(angle >= -2*pi && angle <= 2*pi))
        return "Angulo de Ashley sin confirmar";

    float next = angle + radians;
    if (next > pi) next -= 2*pi;
    if (next < -pi) next += 2*pi;
    /* Los snapshots ocupan el inicio del auxiliar. Reservar otra zona para el giro. */
    const int64_t turn_offset = 4096;
    if (file_write_at(temp_fd, &next, sizeof(next), turn_offset) != (long)sizeof(next))
        return "No se pudo preparar el giro";
    float current;
    if (actor_in_slot(leon_slot, LEON_CLASS) != leon ||
        actor_in_slot(ASH_SLOT, ASH_CLASS) != ashley ||
        !snapshot(yaw, &current, sizeof(current)) || should_stop())
        return "Cambio de escena; suelta la palanca";
    if (current != angle) {
        /* El juego ha girado a Ashley entre lecturas. La siguiente muestra parte
           del nuevo ángulo y solo se usa si sigue siendo la misma Ashley. */
        if (!single && ++angle_changes < 5) return NULL;
        return "El juego cambio el angulo; suelta la palanca";
    }

    /* Un solo cambio en el campo de giro documentado; se usa la copia de libkernel
       para que un destino ya inaccesible devuelva un error durante la transferencia. */
    if (file_read_at(temp_fd, (void *)yaw, sizeof(next), turn_offset) != (long)sizeof(next))
        return "La consola no completo el giro";
    if (actor_in_slot(ASH_SLOT, ASH_CLASS) != ashley ||
        !snapshot(yaw, &current, sizeof(current)) || current != next)
        return "Giro enviado; lectura inmediata distinta";
    if (confirmed_steps < UINT32_MAX) ++confirmed_steps;
    angle_changes = 0;
    return NULL;
}

static void start_report(void)
{
    report_len = 0;
    overflow = 0;
    report_text("RE4COOP v0.11 | Campana\n");
}

static void report_uint(unsigned n)
{
    static char digits[11];
    size_t end = sizeof(digits) - 1;
    do {
        digits[--end] = (char)('0' + n % 10);
        n /= 10;
    } while (n);
    report_text(digits + end);
}

static void finish_report(const char *result, const char *path, const char *pending)
{
    if (temp_fd >= 0) {
        file_close(temp_fd);
        temp_fd = -1;
    }
    screen[0] = 0;
    screen_add(result);
    report_text(screen);
    report_text("\n");
    screen_add(save_report(path, pending) ? " | log OK" : " | log no guardado");
    NotifyStatic(TEX_ICON_SYSTEM, screen);
}

static void finish_turn(const char *result)
{
    start_report();
    report_text("Pasos de giro confirmados: ");
    report_uint(confirmed_steps);
    report_text("\n");
    finish_report(result, TURN_REPORT, TURN_REPORT ".part");
}

/* Pares X/Z en bytes decimales del informe de v0.10. Un solo bloque por
   muestra limita el tiempo que separa la lectura de los tres pares. */
typedef struct { float x, z; } FloorPosition;
typedef struct {
    FloorPosition reference;
    FloorPosition candidate[2];
} PositionSample;

#define TRACE_SAMPLES 101
static PositionSample trace[TRACE_SAMPLES];
static float actor_fields[304 / sizeof(float) + 1];

static const char *sample_position(PositionSample *sample)
{
    if (actor_in_slot(ASH_SLOT, ASH_CLASS) != ashley ||
        !snapshot(ashley, actor_fields, sizeof(actor_fields)) ||
        actor_in_slot(ASH_SLOT, ASH_CLASS) != ashley ||
        actor_in_slot(leon_slot, LEON_CLASS) != leon)
        return "Lectura interrumpida: cambio de escena o de personaje";

    sample->reference = (FloorPosition){actor_fields[ASH_X / 4], actor_fields[ASH_Z / 4]};
    sample->candidate[0] = (FloorPosition){actor_fields[164 / 4], actor_fields[172 / 4]};
    sample->candidate[1] = (FloorPosition){actor_fields[296 / 4], actor_fields[304 / 4]};
    if (!(sample->reference.x > -100000 && sample->reference.x < 100000 &&
          sample->reference.z > -100000 && sample->reference.z < 100000))
        return "Lectura interrumpida: posicion fuera de rango";
    return NULL;
}

static int near_position(FloorPosition a, FloorPosition b, float limit)
{
    float dx = a.x - b.x, dz = a.z - b.z;
    return dx >= -limit && dx <= limit && dz >= -limit && dz <= limit;
}

static void report_count(const char *label, unsigned n)
{
    report_text(label);
    report_uint(n);
    report_text("\n");
}

static const char *compare_walk(void)
{
    unsigned moving = 0;
    unsigned matches[2] = {0, 0};
    unsigned lagging[2] = {0, 0};
    FloorPosition anchor = trace[0].reference;
    FloorPosition low = anchor, high = anchor;
    for (unsigned i = 1; i < TRACE_SAMPLES; ++i) {
        FloorPosition ref = trace[i].reference;
        FloorPosition prev = trace[i-1].reference;
        if (!near_position(ref, prev, 2500))
            return "Medicion inconclusa: salto grande de posicion";
        if (ref.x < low.x) low.x = ref.x;
        if (ref.x > high.x) high.x = ref.x;
        if (ref.z < low.z) low.z = ref.z;
        if (ref.z > high.z) high.z = ref.z;
        if (near_position(ref, anchor, 4.0f)) continue;
        anchor = ref;
        ++moving;
        for (unsigned c = 0; c < 2; ++c) {
            FloorPosition value = trace[i].candidate[c];
            if (near_position(value, ref, 1.5f))
                ++matches[c];
            else if (!near_position(ref, prev, 3.0f) && near_position(value, prev, 1.5f))
                ++lagging[c];
        }
    }
    report_count("Recorrido X (amplitud redondeada): ", (unsigned)(high.x-low.x+0.5f));
    report_count("Recorrido Z (amplitud redondeada): ", (unsigned)(high.z-low.z+0.5f));
    report_count("Muestras en movimiento: ", moving);
    report_count("A (164/172), coincide ahora: ", matches[0]);
    report_count("A, solo coincide con la muestra anterior: ", lagging[0]);
    report_count("B (296/304), coincide ahora: ", matches[1]);
    report_count("B, solo coincide con la muestra anterior: ", lagging[1]);
    if (moving < 5 || near_position(low, high, 40.0f))
        return "Poco recorrido de Ashley; medicion inconclusa";
    int a_tracks = 10 * matches[0] >= 9 * moving;
    int b_tracks = 10 * matches[1] >= 9 * moving;
    if (a_tracks && b_tracks) return "A y B siguen la posicion de Ashley";
    if (a_tracks) return "A sigue la posicion; B por debajo del umbral";
    if (b_tracks) return "B sigue la posicion; A por debajo del umbral";
    return "Ninguna sigue al 90 por ciento; ver recuentos";
}

static const char *trace_walk(void)
{
    const char *error = begin_gesture();
    if (error) return error;
    NotifyStatic(TEX_ICON_SYSTEM, "v0.11 - Ahora camina con Leon y cambia de direccion");
    for (unsigned i = 0; i < TRACE_SAMPLES; ++i) {
        if (i && wait_us(50000) != 0) return "Medicion interrumpida: temporizador";
        if (should_stop()) return "Medicion interrumpida";
        error = sample_position(&trace[i]);
        if (error) return error;
    }
    return compare_walk();
}

/* Con el stick a tope, pedir tres grados por lectura. Cerca del centro, cero. */
static float stick_turn(int rx)
{
    const int dead = 26;
    const float max_step = 0.05235988f;
    int deflection = rx - 128;
    if (deflection > dead) return max_step * (deflection - dead) / (127 - dead);
    if (deflection < -dead) return max_step * (deflection + dead) / (128 - dead);
    return 0.0f;
}

static void *check_guest(void *arg)
{
    (void)arg;
    int handle = -1;
    int owned = 0;
    int ready = 0;
    int armed = 0;
    int r3_was_down = 0;
    int left_centered = 0;
    while (!should_stop()) {
        if (handle < 0) {
            if (!ready) ready = load_services();
            if (ready) handle = open_guest(&owned);
            if (handle < 0) {
                wait_us(250000);
                continue;
            }
            NotifyStatic(TEX_ICON_SYSTEM, "v0.11 - Ashley: palanca izquierda a la derecha para medir a Ashley");
        }
        if (pad_read(handle, pad_state) != 0) {
            if (temp_fd >= 0) finish_turn("Giro detenido: mando 2 desconectado");
            if (owned) pad_close(handle);
            handle = -1;
            owned = 0;
            armed = 0;
            left_centered = 0;
            wait_us(250000);
            continue;
        }

        const unsigned char *state = (const unsigned char *)pad_state;
        const int rx = state[6];
        const int ry = state[7];
        const int r3 = (state[0] & 0x04) != 0;
        const float radians = stick_turn(rx);
        const int lx = state[4];
        const int ly = state[5];
        const int trace_requested = left_centered && lx >= 208 && ly >= 80 && ly <= 176;
        if (lx >= 96 && lx <= 160 && ly >= 96 && ly <= 160) left_centered = 1;
        else if (trace_requested) left_centered = 0;
        const int single = r3 && !r3_was_down && radians == 0.0f && temp_fd < 0;
        r3_was_down = r3;
        if ((state[4] | state[5] | rx | ry) == 0) {
            if (temp_fd >= 0) finish_turn("Giro detenido: mando sin datos");
            armed = 0;
            left_centered = 0;
        } else if (!armed) {
            if (!r3 && radians == 0.0f && ry >= 96 && ry <= 160) armed = 1;
        } else if (trace_requested && !r3 && radians == 0.0f && temp_fd < 0) {
            start_report();
            report_text("Marcha natural de Ashley, solo lectura.\n");
            const char *outcome = trace_walk();
            if (!should_stop()) finish_report(outcome, REPORT, REPORT ".part");
            armed = 0;
        } else if (radians == 0.0f && !single) {
            if (temp_fd >= 0) finish_turn("Ashley: fin del giro de palanca");
        } else {
            /* R3 conserva el giro unico de 45 grados si se pulsa en el centro. */
            const char *error = NULL;
            if (temp_fd < 0) error = begin_gesture();
            if (!error) error = turn_step(single ? 0.78539816f : radians, single);
            if (error || single) {
                finish_turn(error ? error : "R3: giro de 45 grados confirmado");
                armed = 0;
            }
        }
        wait_us(25000);
    }
    if (temp_fd >= 0) {
        file_close(temp_fd);
        temp_fd = -1;
    }
    if (owned && handle >= 0) pad_close(handle);
    return NULL;
}

int32_t attr_public plugin_load(int32_t argc, const char *argv[])
{
    (void)argc;
    (void)argv;
    if (worker != NULL)
        return 0;
    __atomic_store_n(&stopping, 0, __ATOMIC_RELEASE);
    NotifyStatic(TEX_ICON_SYSTEM, "RE4COOP v0.11 - cargado");
    void *thread = NULL;
    if (start_thread(&thread, NULL, check_guest, NULL, "re4coop_pad") != 0)
        NotifyStatic(TEX_ICON_SYSTEM, "v0.11 - No se pudo iniciar la lectura");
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
