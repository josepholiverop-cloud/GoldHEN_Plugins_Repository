#include <stddef.h>
#include <stdint.h>
#include "plugin_common.h"

attr_public const char *g_pluginName = "re4coop";
attr_public const char *g_pluginDesc = "RE4 coop - eleccion de plaza en historia";
attr_public const char *g_pluginAuth = "re4coop";
attr_public uint32_t g_pluginVersion = 0x00000030;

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
#define REPORT "/data/GoldHEN/re4coop_v030.txt"
#define PARTIAL_REPORT "/data/GoldHEN/re4coop_v030_parcial.txt"
#define TURN_REPORT "/data/GoldHEN/re4coop_v030_giro.txt"
#define SCRATCH "/data/GoldHEN/re4coop_v030.tmp"
#define KRAUSER_CLASS 0xd28410u
#define ACTOR_SLOT_A 0xea5b10u
#define ACTOR_SLOT_B 0xd58ee0u
#define LEON_CLASS  0xd28500u
#define ASH_CLASS   0xd27ef0u
#define ASH_SLOT 0xea5b18u
#define ASH_YAW 0xb4u
#define REQUEST_REPORT "/data/GoldHEN/re4coop_v030_plaza.txt"
#define MANAGER_REPORT "/data/GoldHEN/re4coop_v030_ruta_leon.txt"
#define PRIMARY_REPORT "/data/GoldHEN/re4coop_v030_detalle_jugador.txt"
#define ROSTER_REPORT "/data/GoldHEN/re4coop_v030_actividad.txt"
#define TABLE_REPORT "/data/GoldHEN/re4coop_v030_dos_cuerpos.txt"
#define LOAD_REPORT "/data/GoldHEN/re4coop_v030_carga_leon.txt"
#define CAMPAIGN_REPORT "/data/GoldHEN/re4coop_v030_campana.txt"
#define KRAUSER_REPORT "/data/GoldHEN/re4coop_v030_krauser.txt"
#define LEON_REPORT "/data/GoldHEN/re4coop_v030_leon.txt"
#define STEP_REPORT "/data/GoldHEN/re4coop_v030_paso.txt"
#define SLIDE_REPORT "/data/GoldHEN/re4coop_v030_deslizamiento.txt"
#define CANDIDATE_A_X 164u
#define CANDIDATE_A_Z 172u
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
static char report[96 * 1024];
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

static const char *begin_read_session(void)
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

    return NULL;
}

static const char *begin_player_read(void)
{
    const char *error = begin_read_session();
    if (error) return error;
    leon_slot = ACTOR_SLOT_A;
    leon = actor_in_slot(leon_slot, LEON_CLASS);
    if (!leon) {
        leon_slot = ACTOR_SLOT_B;
        leon = actor_in_slot(leon_slot, LEON_CLASS);
    }
    if (!leon) return "Jugador principal sin confirmar";
    return NULL;
}

static const char *begin_gesture(void)
{
    const char *error = begin_player_read();
    if (error) return error;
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

static void start_report(const char *title)
{
    report_len = 0;
    overflow = 0;
    report_text("RE4COOP v0.30 | ");
    report_text(title); report_text("\n");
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

/* CUSA04885 01.01. Valores absolutos de la ficha y el catalogo
   documentados en la captura historica de v1.37. */
typedef struct {
    uintptr_t live_model, card, data;
    uint32_t index, parts, signature[3];
} ModelSample;

static int possible_address(uint64_t value)
{
    if (value >= 0x100000000ULL && value < 0x80000000000ULL) return 1;
    for (unsigned i = 0; i < game.count; ++i) {
        uintptr_t start = game.seg[i].address;
        if (value >= start && value - start < game.seg[i].size) return 1;
    }
    return 0;
}

typedef struct {
    uintptr_t slot, object, type;
    uint32_t label;
    int has_model;
    ModelSample first;
} ModelCandidate;

typedef struct {
    uintptr_t type, first;
    uint32_t count, stride;
} ModelCatalog;

typedef struct {
    uintptr_t type;
    uint32_t parts, reserved;
    uint64_t unused;
    uintptr_t data;
} CardHeader;

_Static_assert(sizeof(ModelCatalog) == 24 && offsetof(ModelCatalog, count) == 16,
               "Formato del catalogo PS4");
_Static_assert(sizeof(CardHeader) == 32 && offsetof(CardHeader, parts) == 8 &&
               offsetof(CardHeader, data) == 24, "Formato de la ficha PS4");

static int read_catalog(ModelCatalog *catalog)
{
    return snapshot(0xe8f6f8u, catalog, sizeof(*catalog)) &&
           catalog->type == 0xd25c58u && actor_pointer(catalog->first) &&
           catalog->count > 0 && catalog->count <= 2000 && catalog->stride == 424;
}

static int same_catalog(const ModelCatalog *a, const ModelCatalog *b)
{
    return a->first == b->first && a->count == b->count && a->stride == b->stride;
}

static int fingerprint(uintptr_t data, uint32_t signature[3])
{
    /* Una huella por bloque de 32 bytes. Normalizar posibles direcciones
       para facilitar comparaciones y escribir solo las huellas en el TXT. */
    static uint64_t words[12];
    if (!snapshot(data, words, sizeof(words))) return 0;
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t hash = 2166136261u;
        for (unsigned j = 0; j < 4; ++j) {
            uint64_t word = words[i * 4 + j];
            if (possible_address(word)) word = UINT64_MAX;
            for (unsigned byte = 0; byte < 8; ++byte) {
                hash = (hash ^ (uint8_t)word) * 16777619u;
                word >>= 8;
            }
        }
        signature[i] = hash;
    }
    return 1;
}

/* La misma comprobacion sirve para la ficha activa y para las del catalogo. */
static int card_fingerprint(uintptr_t card, const CardHeader *header, uint32_t signature[3])
{
    CardHeader after;
    return header->type == 0xd315a8u && actor_pointer(header->data) &&
           fingerprint(header->data, signature) && snapshot(card, &after, sizeof(after)) &&
           after.type == header->type && after.parts == header->parts && after.data == header->data;
}

static const char *read_model_sample(const ModelCandidate *c, ModelSample *sample)
{
    ModelCatalog catalog, after;
    CardHeader header;
    if (actor_in_slot(c->slot, c->type) != c->object) return "Cambio de jugador";
    if (!read_catalog(&catalog)) return "Catalogo sin confirmar";
    uintptr_t live, card, check;
    if (!snapshot(c->object + 0x920, &live, sizeof(live)) || !actor_pointer(live) ||
        !snapshot(live + 0x48, &card, sizeof(card)) || card < catalog.first)
        return "Ficha del jugador sin confirmar";
    uintptr_t delta = card - catalog.first;
    if (delta % catalog.stride || delta / catalog.stride >= catalog.count ||
        !snapshot(card, &header, sizeof(header)) || header.type != 0xd315a8u)
        return "Ficha fuera del catalogo esperado";
    if (!card_fingerprint(card, &header, sample->signature))
        return "Datos de modelo ilegibles o inestables";
    if (!snapshot(live + 0x48, &check, sizeof(check)) || check != card ||
        !snapshot(c->object + 0x920, &check, sizeof(check)) || check != live ||
        actor_in_slot(c->slot, c->type) != c->object ||
        !read_catalog(&after) || !same_catalog(&catalog, &after))
        return "El modelo cambio durante la lectura";
    sample->live_model = live;
    sample->card = card;
    sample->data = header.data;
    sample->parts = header.parts;
    sample->index = (uint32_t)(delta / catalog.stride);
    return NULL;
}

/* Dos referencias de campana y ocho celdas a cada lado (pasos de 8 bytes).
   Cada referencia es solo una pista; no se exportan direcciones de la partida. */
enum { SLOT_RADIUS = 8, MAX_MODEL_CANDIDATES = 2 * (1 + 2 * SLOT_RADIUS) };
static ModelCandidate model_candidates[MAX_MODEL_CANDIDATES];

static const char *inspect_model_slot(uintptr_t slot, int primary, unsigned *count)
{
    uintptr_t obj, type;
    if (!snapshot(slot, &obj, sizeof(obj))) return "referencia ilegible";
    if (!obj) return "vacia";
    if (!actor_pointer(obj)) return "valor fuera del rango o alineacion esperados";
    if (!snapshot(obj, &type, sizeof(type))) return "tipo ilegible";
    if (type != LEON_CLASS && type != KRAUSER_CLASS) {
        if (primary && type >= 0x400000u) {
            for (unsigned i = 0; i < game.count; ++i) {
                const Segment *seg = &game.seg[i];
                if (type >= seg->address && type - seg->address < seg->size) {
                    report_text("tipo dentro del juego, desplazamiento decimal ");
                    report_uint((unsigned)(type - 0x400000u));
                    report_text(" | ");
                    break;
                }
            }
        }
        return "otro tipo";
    }
    if (actor_in_slot(slot, type) != obj) return "cambio durante la lectura";
    for (unsigned i = 0; i < *count; ++i)
        if (model_candidates[i].object == obj) return "misma candidata que otra referencia";
    if (*count >= MAX_MODEL_CANDIDATES) return "lista llena";
    ModelCandidate *c = &model_candidates[*count];
    *c = (ModelCandidate){.slot=slot, .object=obj, .type=type, .label=*count + 1};
    ++*count;
    report_text("candidata "); report_uint(c->label);
    report_text(" en referencia del juego +"); report_uint((unsigned)(slot - 0x400000u));
    report_text(type == KRAUSER_CLASS ? " tipo cPlKlauser | " : " tipo de jugador comun | ");
    return "reconocida";
}

static unsigned locate_model_candidates(void)
{
    static const uintptr_t slots[] = {ACTOR_SLOT_A, ACTOR_SLOT_B};
    unsigned count = 0;
    for (unsigned i = 0; i < 2; ++i) {
        report_text(i ? "Referencia B: " : "Referencia A: ");
        const char *status = inspect_model_slot(slots[i], 1, &count);
        report_text(status); report_text("\n");
    }
    for (unsigned i = 0; i < 2; ++i) {
        for (int off = -SLOT_RADIUS; off <= SLOT_RADIUS && !should_stop(); ++off) {
            if (!off) continue;
            unsigned before = count;
            inspect_model_slot((uintptr_t)((intptr_t)slots[i] + 8 * off), 0, &count);
            if (count != before) report_text("referencia vecina\n");
        }
    }
    report_text("Candidatas distintas: "); report_uint(count); report_text("\n");
    return count;
}

static void report_value(float value);

static void report_model_numbers(unsigned index, unsigned parts, const uint32_t sig[3])
{
    report_uint(index); report_text(","); report_uint(parts);
    for (unsigned j = 0; j < 3; ++j) { report_text(","); report_uint(sig[j]); }
    report_text("\n");
}

static int sample_candidate(ModelCandidate *c, unsigned round)
{
    report_text("Muestra "); report_uint(round); report_text(" candidata "); report_uint(c->label);
    float x, z;
    if (actor_in_slot(c->slot, c->type) != c->object ||
        !snapshot(c->object + ASH_X, &x, sizeof(x)) || !snapshot(c->object + ASH_Z, &z, sizeof(z)) ||
        actor_in_slot(c->slot, c->type) != c->object) {
        report_text(" | referencia o posicion no disponible\n");
        return 0;
    }
    report_text(" | X,Z en centesimas: "); report_value(x); report_text(","); report_value(z);
    ModelSample m;
    const char *error = read_model_sample(c, &m);
    if (error) { report_text(" | "); report_text(error); report_text("\n"); return 0; }
    if (c->has_model && (m.live_model != c->first.live_model || m.card != c->first.card ||
        m.data != c->first.data || m.index != c->first.index))
        report_text(" | enlaces distintos de la primera lectura completa");
    if (!c->has_model) { c->first = m; c->has_model = 1; }
    report_text(" | ficha,partes,huellas: ");
    report_model_numbers(m.index, m.parts, m.signature);
    return 1;
}

static int same_signature(const uint32_t a[3], const uint32_t b[3])
{
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2];
}

static const uint32_t leon_sig[] = {1532065317u, 1889262320u, 3961234954u};

static const char *campaign_models(void)
{
    static const uint32_t krauser_sig[] = {1532065317u, 4192886454u, 3215749882u};
    const char *error = begin_player_read();
    if (error) return error;

    ModelCandidate player = {.slot = leon_slot, .object = leon, .type = LEON_CLASS};
    ModelSample active, final;
    ModelCatalog catalog, check;
    if (!read_catalog(&catalog)) return "Catalogo sin confirmar";
    error = read_model_sample(&player, &active);
    if (error) return error;
    if (active.index >= catalog.count || active.card != catalog.first + active.index * catalog.stride)
        return "Catalogo del jugador distinto";
    report_text("Jugador activo (ficha,partes,huellas): ");
    report_model_numbers(active.index, active.parts, active.signature);
    report_text("Entradas previstas: "); report_uint(catalog.count); report_text("\n");

    unsigned compared = 0, no_data = 0, other = 0, uncertain = 0;
    unsigned hits_k = 0, hits_l = 0;
    for (unsigned i = 0; i < catalog.count; ++i) {
        if (should_stop()) return "Lectura parcial: descarga del plugin";
        if (i % 32 == 0) {
            if (i && wait_us(1000) != 0) return "Lectura parcial: espera interrumpida";
            if (!read_catalog(&check) || !same_catalog(&catalog, &check) ||
                actor_in_slot(player.slot, player.type) != player.object)
                return "Lectura parcial: cambio de jugador o catalogo";
        }
        uintptr_t card = catalog.first + (uintptr_t)i * catalog.stride;
        CardHeader header;
        if (!snapshot(card, &header, sizeof(header))) { ++uncertain; continue; }
        if (!header.type || (header.type == 0xd315a8u && !header.data)) { ++no_data; continue; }
        if (header.type != 0xd315a8u) { ++uncertain; continue; }
        if (header.parts != 9) { ++other; continue; }

        uint32_t sig[3];
        if (!card_fingerprint(card, &header, sig)) { ++uncertain; continue; }
        int krauser_match = same_signature(sig, krauser_sig);
        int leon_match = same_signature(sig, leon_sig);
        if (krauser_match || leon_match) {
            uint32_t repeat[3];
            if (!card_fingerprint(card, &header, repeat) || !same_signature(sig, repeat)) {
                ++uncertain;
                continue;
            }
        }
        ++compared;
        if (krauser_match) ++hits_k;
        if (leon_match) ++hits_l;
        if (i == 1 || i == active.index || (krauser_match && hits_k <= 12) ||
            (leon_match && hits_l <= 12)) {
            report_text(krauser_match ? "Huellas de Krauser: " :
                        leon_match ? "Huellas de Leon: " : "Ficha de referencia: ");
            report_model_numbers(i, header.parts, sig);
        }
    }

    error = read_model_sample(&player, &final);
    if (error || !read_catalog(&check) || !same_catalog(&catalog, &check) ||
        active.live_model != final.live_model || active.card != final.card || active.data != final.data ||
        active.parts != final.parts || !same_signature(active.signature, final.signature))
        return "Lectura parcial: cambio de jugador, ficha activa o catalogo";

    report_text("Comparadas con nueve partes: "); report_uint(compared);
    report_text("\nCon otras partes: "); report_uint(other);
    report_text("\nSin tipo o sin datos: "); report_uint(no_data);
    report_text("\nSin poder verificar: "); report_uint(uncertain);
    report_text("\nCoincidencias Krauser: "); report_uint(hits_k);
    report_text("\nCoincidencias Leon: "); report_uint(hits_l); report_text("\n");
    if (hits_k) return "Campana: coinciden los datos de Krauser";
    if (!compared || uncertain) return "Campana: sin coincidencia, cobertura parcial";
    return "Campana: sin coincidencia en las fichas comparadas";
}

static const char *trace_krauser(ModelCandidate *candidate);

static const char *record_model(int krauser)
{
    const char *error = begin_read_session();
    if (error) return error;
    unsigned count = locate_model_candidates();
    if (!count) {
        if (should_stop() || wait_us(250000) != 0) return "Lectura interrumpida";
        report_text("Segunda comprobacion de referencias\n");
        count = locate_model_candidates();
        if (!count) return "Sin candidatas en las referencias observadas";
    }
    if (krauser && count == 1 && model_candidates[0].type == KRAUSER_CLASS)
        return trace_krauser(&model_candidates[0]);
    if (krauser)
        report_text("Marcha detallada omitida: se esperaba una sola candidata de tipo cPlKlauser.\n");
    unsigned complete = 0;
    for (unsigned round = 1; round <= 3; ++round) {
        if (round == 2) NotifyStatic(TEX_ICON_SYSTEM, "Ahora camina unos pasos con el mando 1");
        if (round > 1 && wait_us(1000000) != 0) return "Lectura interrumpida";
        for (unsigned i = 0; i < count; ++i) {
            if (should_stop()) return "Lectura interrumpida";
            complete += (unsigned)sample_candidate(&model_candidates[i], round);
        }
    }
    if (!complete) return "Referencias medidas; modelo pendiente";
    return "Fin de la captura del modelo";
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
    if (!should_stop()) NotifyStatic(TEX_ICON_SYSTEM, screen);
}

static void finish_turn(const char *result)
{
    start_report("Campana");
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
    FloorPosition player;
    float yaw;
    unsigned elapsed_ms;
} PositionSample;

#define WALK_START 100
#define STOP_START 350
#define TRACE_SAMPLES 501
static unsigned captured;
typedef uint64_t (*ProcessClock)(void);
static int clock_valid;
static float player_fields[ASH_Z / sizeof(float) + 1];
static PositionSample trace[TRACE_SAMPLES];
static float actor_fields[304 / sizeof(float) + 1];

static void unpack_floor_pairs(PositionSample *sample)
{
    sample->reference = (FloorPosition){actor_fields[ASH_X / 4], actor_fields[ASH_Z / 4]};
    sample->candidate[0] = (FloorPosition){actor_fields[CANDIDATE_A_X / 4], actor_fields[CANDIDATE_A_Z / 4]};
    sample->candidate[1] = (FloorPosition){actor_fields[296 / 4], actor_fields[304 / 4]};
}

static const char *sample_position(PositionSample *sample)
{
    if (actor_in_slot(ASH_SLOT, ASH_CLASS) != ashley ||
        actor_in_slot(leon_slot, LEON_CLASS) != leon ||
        !snapshot(ashley, actor_fields, sizeof(actor_fields)) ||
        !snapshot(leon, player_fields, sizeof(player_fields)) ||
        actor_in_slot(ASH_SLOT, ASH_CLASS) != ashley ||
        actor_in_slot(leon_slot, LEON_CLASS) != leon)
        return "Lectura interrumpida: cambio de escena o de personaje";

    unpack_floor_pairs(sample);
    sample->player = (FloorPosition){player_fields[ASH_X / 4], player_fields[ASH_Z / 4]};
    sample->yaw = actor_fields[ASH_YAW / sizeof(float)];
    if (!(sample->player.x > -100000 && sample->player.x < 100000 &&
          sample->player.z > -100000 && sample->player.z < 100000))
        return "Lectura interrumpida: posicion de Leon fuera de rango";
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

static unsigned phase(unsigned i)
{
    if (i < WALK_START) return 0;
    if (i < STOP_START) return 1;
    return 2;
}

static int valid_position(FloorPosition p)
{
    return p.x > -100000 && p.x < 100000 && p.z > -100000 && p.z < 100000;
}

static const char *compare_walk(void)
{
    if (!captured) return "Sin muestras validas";
    unsigned moving = 0, disagree = 0;
    unsigned matches[2] = {0}, lagging[2] = {0}, leading[2] = {0}, invalid[2] = {0};
    unsigned player_motion[3] = {0}, ashley_motion[3] = {0};
    unsigned first_leon = 0, first_ashley = 0;
    FloorPosition anchor = trace[0].reference;
    FloorPosition low = anchor, high = anchor;
    int jump = 0;
    for (unsigned i = 0; i < captured; ++i) {
        const PositionSample *s = &trace[i];
        FloorPosition ref = s->reference;
        for (unsigned c = 0; c < 2; ++c)
            if (!valid_position(s->candidate[c])) ++invalid[c];
        if (i == 0) continue;
        const PositionSample *prev = &trace[i-1];
        if (!near_position(ref, prev->reference, 2500) ||
            !near_position(s->player, prev->player, 2500)) jump = 1;

        if (ref.x < low.x) low.x = ref.x;
        if (ref.x > high.x) high.x = ref.x;
        if (ref.z < low.z) low.z = ref.z;
        if (ref.z > high.z) high.z = ref.z;
        unsigned ph = phase(i);
        if (ph == phase(i-1)) {
            if (!near_position(ref, prev->reference, 1.5f)) {
                ++ashley_motion[ph];
                if (ph == 1 && !first_ashley) first_ashley = i;
            }
            if (!near_position(s->player, prev->player, 1.5f)) {
                ++player_motion[ph];
                if (ph == 1 && !first_leon) first_leon = i;
            }
        }

        if (near_position(ref, anchor, 4.0f)) continue;
        anchor = ref;
        ++moving;
        if (valid_position(s->candidate[0]) && valid_position(s->candidate[1]) &&
            !near_position(s->candidate[0], s->candidate[1], 1.5f)) ++disagree;
        for (unsigned c = 0; c < 2; ++c) {
            FloorPosition v = s->candidate[c];
            if (!valid_position(v)) continue;
            if (near_position(v, ref, 1.5f)) {
                ++matches[c];
                continue;
            }
            if (!near_position(ref, prev->reference, 3.0f) && near_position(v, prev->reference, 1.5f))
                ++lagging[c];
            if (i + 1 < captured && !near_position(ref, trace[i+1].reference, 3.0f) &&
                near_position(v, trace[i+1].reference, 1.5f)) ++leading[c];
        }
    }
    report_count("Recorrido X Ashley (amplitud redondeada): ", (unsigned)(high.x-low.x+0.5f));
    report_count("Recorrido Z Ashley (amplitud redondeada): ", (unsigned)(high.z-low.z+0.5f));
    report_count("Muestras en movimiento usadas para A/B: ", moving);
    report_count("A y B difieren en esas muestras: ", disagree);
    for (unsigned c = 0; c < 2; ++c) {
        report_text(c ? "B (296/304): " : "A (164/172): ");
        report_uint(matches[c]); report_text(" actuales, ");
        report_uint(lagging[c]); report_text(" coinciden con la anterior, ");
        report_uint(leading[c]); report_text(" con la siguiente. Fuera de rango en toda la toma: ");
        report_uint(invalid[c]); report_text("\n");
    }
    for (unsigned ph = 0; ph < 3; ++ph) {
        report_text("Fase "); report_uint(ph+1); report_text(" | intervalos en movimiento: Leon ");
        report_uint(player_motion[ph]); report_text(", Ashley "); report_uint(ashley_motion[ph]); report_text("\n");
    }
    if (first_leon) report_count("Primera fila con movimiento de Leon en fase 2: ", first_leon);
    if (first_ashley) report_count("Primera fila con movimiento de Ashley en fase 2: ", first_ashley);
    if (jump) return "Lectura inconclusa: salto grande de posicion";
    if (captured < TRACE_SAMPLES) return "Lectura parcial";
    if (moving < 5 || near_position(low, high, 40)) return "Poco recorrido de Ashley";
    int a_tracks = 10 * matches[0] >= 9 * moving;
    int b_tracks = 10 * matches[1] >= 9 * moving;
    if (a_tracks && b_tracks) return "A y B siguen la posicion de Ashley";
    if (a_tracks) return "Solo A alcanza el 90 por ciento";
    if (b_tracks) return "Solo B alcanza el 90 por ciento";
    return "Ningun par alcanza el 90 por ciento";
}

static void report_value(float value)
{
    if (!(value >= -100000 && value <= 100000)) {
        report_text("NA"); return;
    }
    if (value < 0) { report_text("-"); value = -value; }
    report_uint((unsigned)(value * 100.0f + 0.5f));
}

static void report_position(FloorPosition p)
{
    report_text(","); report_value(p.x);
    report_text(","); report_value(p.z);
}

/* Se observa un mando principal ya abierto por el juego. Su ausencia solo
   deja vacias las columnas de entrada, sin impedir medir al personaje. */
static int primary_pad_handle(void)
{
    int user;
    if (initial_user(&user) != 0 || user <= 0) return -1;
    for (int index = 0; index < 4; ++index) {
        int handle = pad_handle(user, 0, index);
        if (handle >= 0) return handle;
    }
    return -1;
}

static const char *trace_krauser(ModelCandidate *candidate)
{
    enum { WALK = 20, STOP = 80, LAST = 110, PERIOD_MS = 100 };
    static uint64_t main_pad[32];
    const int handle = primary_pad_handle();
    ProcessClock clock_fn = (ProcessClock)find_service("sceKernelGetProcessTime");
    if (should_stop()) return "Lectura interrumpida";
    sample_candidate(candidate, 1);
    report_text("Fases indicadas: 1=quieto, 2=caminar, 3=soltar. ");
    report_text("Posiciones en centesimas. Mando 1: centro cerca de 128; NA=sin dato.\n");
    report_text("fila,fase,ms_reales,LX1,LY1,refX,refZ,AX,AZ,BX,BZ\n");
    uint64_t start = clock_fn ? clock_fn() : 0;
    uint64_t last_stamp = start;
    for (unsigned i = 0; i <= LAST; ++i) {
        if ((i && wait_us(PERIOD_MS * 1000u) != 0) || should_stop())
            return "Marcha interrumpida";
        if (i == WALK) NotifyStatic(TEX_ICON_SYSTEM, "CAMINA recto con Krauser (mando 1)");
        if (i == STOP) NotifyStatic(TEX_ICON_SYSTEM, "SUELTA la palanca del mando 1");
        if (actor_in_slot(candidate->slot, candidate->type) != candidate->object ||
            !snapshot(candidate->object, actor_fields, sizeof(actor_fields)) ||
            actor_in_slot(candidate->slot, candidate->type) != candidate->object)
            return "Marcha interrumpida: cambio de referencia o lectura incompleta";

        PositionSample sample;
        unpack_floor_pairs(&sample);
        report_uint(i); report_text(",");
        report_uint(i < WALK ? 1u : i < STOP ? 2u : 3u); report_text(",");
        if (clock_fn) {
            uint64_t stamp = clock_fn();
            if (stamp < last_stamp || (stamp - start) / 1000u > UINT32_MAX) clock_fn = NULL;
            else report_uint((unsigned)((stamp - start) / 1000u));
            last_stamp = stamp;
        }
        if (!clock_fn) report_text("NA");
        const unsigned char *pad = (const unsigned char *)main_pad;
        if (handle >= 0 && pad_read(handle, main_pad) == 0 && (pad[4] | pad[5] | pad[6] | pad[7])) {
            report_text(","); report_uint(pad[4]); report_text(","); report_uint(pad[5]);
        } else {
            report_text(",NA,NA");
        }
        report_position(sample.reference);
        report_position(sample.candidate[0]);
        report_position(sample.candidate[1]);
        report_text("\n");
    }
    sample_candidate(candidate, 2);
    return "Fin de la marcha de Krauser";
}

/* Cada orden cambia una sola coordenada de A. Las muestras vuelven a
   validar los dos personajes y conservan el otro eje para comparar. */
/* En el paso puntual Leon sigue quieto. En el deslizamiento puede caminar.
   2500 por eje es el umbral de salto que ya usa la captura de marcha. */
#define LEON_STILL 0.5f
#define LEON_WALK_DELTA 2500.0f

static int resting_sample(const PositionSample *s, const PositionSample *base, float leon_delta)
{
    return near_position(s->reference, s->candidate[0], 1.5f) &&
           near_position(s->reference, s->candidate[1], 1.5f) &&
           near_position(s->reference, base->reference, 0.5f) &&
           near_position(s->player, base->player, leon_delta) &&
           near_position(s->candidate[0], base->candidate[0], 0.5f) &&
           near_position(s->candidate[1], base->candidate[1], 0.5f);
}

static void report_step_row(unsigned wait_ms, const PositionSample *s)
{
    report_uint(wait_ms);
    report_position(s->candidate[0]); report_position(s->reference);
    report_position(s->candidate[1]); report_position(s->player); report_text("\n");
}

static const char *prepare_position_gesture(PositionSample *base, float leon_delta)
{
    const char *error = begin_gesture();
    if (error) return error;
    PositionSample check;
    error = sample_position(base);
    if (error) return error;
    if (!resting_sample(base, base, leon_delta)) return "Paso omitido: A, B y la referencia difieren";
    for (unsigned n = 0; n < 3; ++n) {
        if (should_stop() || wait_us(50000) != 0) return "Preparacion interrumpida";
        error = sample_position(&check);
        if (error) return error;
        if (!resting_sample(&check, base, leon_delta)) return "Paso omitido: posiciones inestables al empezar";
    }
    *base = check;
    return NULL;
}

typedef enum { AXIS_X, AXIS_Z } FloorAxis;

static float coordinate(FloorPosition p, FloorAxis axis)
{
    return axis == AXIS_X ? p.x : p.z;
}

static const char *set_ashley_coordinate(const PositionSample *before, FloorAxis axis, float target,
                                         float leon_delta)
{
    if (!(target > -100000.0f && target < 100000.0f)) return "Destino fuera de rango";
    const int64_t stage = 4096;
    if (file_write_at(temp_fd, &target, sizeof(target), stage) != (long)sizeof(target))
        return "No se pudo preparar el paso";
    PositionSample check;
    const char *error = sample_position(&check);
    if (error) return error;
    if (!resting_sample(&check, before, leon_delta) || should_stop() ||
        coordinate(check.candidate[0], axis) != coordinate(before->candidate[0], axis))
        return "Paso omitido: cambio antes de la orden";
    const uintptr_t field = ashley + (axis == AXIS_X ? CANDIDATE_A_X : CANDIDATE_A_Z);
    if (file_read_at(temp_fd, (void *)field, sizeof(target), stage) != (long)sizeof(target))
        return "Transferencia incompleta; sin reintento";
    return NULL;
}

static const char *try_candidate_step(void)
{
    PositionSample base, check;
    const char *error = prepare_position_gesture(&base, LEON_STILL);
    if (error) return error;
    const float target = base.candidate[0].x + 80.0f;
    report_text("Base; coordenadas en centesimas. La espera indicada es nominal.\n");
    report_text("espera_ms,AX,AZ,refX,refZ,BX,BZ,LeonX,LeonZ\n");
    report_step_row(0, &base);
    report_text("Orden unica: X de A +80. Lecturas posteriores:\n");
    error = set_ashley_coordinate(&base, AXIS_X, target, LEON_STILL);
    if (error) return error;
    static const unsigned at_ms[] = {0, 20, 50, 100, 200, 500};
    int seen_a = 0, seen_ref = 0;
    for (unsigned i = 0; i < sizeof(at_ms) / sizeof(at_ms[0]); ++i) {
        if (should_stop() || (i && wait_us(1000u * (at_ms[i] - at_ms[i-1])) != 0))
            return "Orden enviada; observacion interrumpida";
        error = sample_position(&check);
        if (error) return "Orden enviada; lectura interrumpida";
        report_step_row(at_ms[i], &check);
        if (!valid_position(check.candidate[0]) || !valid_position(check.candidate[1]))
            return "Orden enviada; lectura fuera de rango";
        if (near_position(check.candidate[0], (FloorPosition){target, base.candidate[0].z}, 1.5f)) seen_a = 1;
        if (near_position(check.reference, (FloorPosition){target, base.reference.z}, 2.0f)) seen_ref = 1;
    }
    if (near_position(check.reference, (FloorPosition){target, base.reference.z}, 2.0f))
        return "Referencia en destino tras 0.5 s; comprueba los pies";
    if (near_position(check.reference, base.reference, 2.0f)) {
        if (seen_ref) return "La referencia llego al destino y volvio";
        if (seen_a) return "A llego al destino; referencia al inicio al final";
        return "Destino no observado; referencia al inicio al final";
    }
    return "Referencia en otra posicion a los 0.5 s; ver informe";
}

/* Cada gesto usa una sola direccion del escenario. */
typedef enum { SLIDE_NONE, SLIDE_RIGHT, SLIDE_LEFT, SLIDE_UP, SLIDE_DOWN } SlideDirection;

static SlideDirection slide_direction(const unsigned char *pad)
{
    if ((pad[1] & 0x0cu) != 0x08u || (pad[0] & 0x04u) ||
        pad[6] < 104 || pad[6] > 152 || pad[7] < 96 || pad[7] > 160)
        return SLIDE_NONE;
    if (pad[5] >= 80 && pad[5] <= 176) {
        if (pad[4] >= 208) return SLIDE_RIGHT;
        if (pad[4] <= 48) return SLIDE_LEFT;
    }
    if (pad[4] >= 80 && pad[4] <= 176) {
        if (pad[5] <= 48) return SLIDE_UP;
        if (pad[5] >= 208) return SLIDE_DOWN;
    }
    return SLIDE_NONE;
}

static void report_slide_input(const char *label, const unsigned char *pad)
{
    report_text(label);
    report_text(" R1="); report_uint((pad[1] & 0x08u) != 0);
    report_text(" LX="); report_uint(pad[4]);
    report_text(" LY="); report_uint(pad[5]);
    report_text("\n");
}

static int slide_at_target(const PositionSample *s, FloorPosition expected)
{
    return near_position(s->candidate[0], expected, 0.5f) &&
           near_position(s->reference, expected, 1.5f) &&
           near_position(s->candidate[1], expected, 1.5f);
}

static const char *slide_ashley(int handle, SlideDirection direction)
{
    PositionSample base, current;
    const char *error = prepare_position_gesture(&base, LEON_WALK_DELTA);
    if (error) return error;
    current = base;
    unsigned sent = 0, confirmed = 0, moving_together = 0;
    const FloorAxis axis = (direction == SLIDE_UP || direction == SLIDE_DOWN) ? AXIS_Z : AXIS_X;
    const float step = axis == AXIS_Z ? 4.0f : 8.0f;
    const unsigned limit = axis == AXIS_Z ? 64 : 32;
    const int sign = (direction == SLIDE_RIGHT || direction == SLIDE_UP) ? 1 : -1;
    const unsigned char *pad = (const unsigned char *)pad_state;
    const char *stop = "Limite corto del gesto alcanzado";
    report_text(sign > 0 ? "Sentido: +" : "Sentido: -");
    report_text(axis == AXIS_X ? "X\n" : "Z\n");
    report_text("Coordenadas en centesimas. Esperas nominales.\n");
    report_text("fase,orden,espera_ms,AX,AZ,refX,refZ,BX,BZ,LeonX,LeonZ\nbase,0,");
    report_step_row(0, &base);
    while (sent < limit) {
        if (should_stop()) return "Medicion interrumpida";
        if (pad_read(handle, pad_state) != 0) {
            stop = "Mando 2 sin lectura";
            break;
        }
        if (!sent) report_slide_input("Primera lectura tras preparar:", pad);
        if (slide_direction(pad) != direction) {
            report_slide_input("Entrada que termino la orden:", pad);
            stop = "Fin de la orden del mando 2";
            break;
        }
        const float target = coordinate(base.candidate[0], axis) + sign * step * (sent + 1);
        FloorPosition expected = base.candidate[0];
        if (axis == AXIS_Z) expected.z = target;
        else expected.x = target;
        const FloorPosition leon_before = current.player;
        error = set_ashley_coordinate(&current, axis, target, LEON_WALK_DELTA);
        if (error) { stop = error; break; }
        ++sent;
        error = sample_position(&current);
        if (error) return error;
        report_text("inmediata,"); report_uint(sent); report_text(",");
        report_step_row(0, &current);
        if (!near_position(current.player, leon_before, LEON_WALK_DELTA)) {
            stop = "Salto de posicion de Leon";
            break;
        }
        if (coordinate(current.candidate[0], axis) != target) {
            stop = "El juego cambio la coordenada inmediata";
            break;
        }
        /* No se envia el incremento siguiente hasta verlo en las tres lecturas. */
        stop = "Las posiciones no confirmaron el ultimo incremento";
        for (unsigned attempt = 1; attempt <= 3; ++attempt) {
            if (should_stop() || wait_us(25000) != 0) return "Medicion interrumpida";
            error = sample_position(&current);
            if (error) return error;
            report_text("lectura,"); report_uint(sent); report_text(",");
            report_step_row(attempt * 25, &current);
            if (!near_position(current.player, leon_before, LEON_WALK_DELTA)) {
                stop = "Salto de posicion de Leon";
                break;
            }
            if (slide_at_target(&current, expected)) {
                ++confirmed;
                if (!near_position(current.player, leon_before, 1.5f)) ++moving_together;
                break;
            }
        }
        if (confirmed != sent) break;
        stop = "Limite corto del gesto alcanzado";
    }
    report_count("Incrementos enviados: ", sent);
    report_count("Incrementos confirmados: ", confirmed);
    report_count("Incrementos con desplazamiento de Leon en el mismo intervalo: ", moving_together);
    report_text("Fin de las ordenes: "); report_text(stop); report_text("\n");
    if (sent) {
        static const unsigned after_ms[] = {0, 100, 250, 500, 750, 1000, 1250, 1500, 1750, 2000};
        for (unsigned i = 0; i < sizeof(after_ms) / sizeof(after_ms[0]); ++i) {
            if (should_stop() || (i && wait_us(1000u * (after_ms[i] - after_ms[i-1])) != 0))
                return "Observacion final interrumpida";
            error = sample_position(&current);
            if (error) return error;
            report_text("reposo,"); report_uint(sent); report_text(",");
            report_step_row(after_ms[i], &current);
            if (pad_read(handle, pad_state) == 0) report_slide_input("Mando en reposo del personaje:", pad);
            else report_text("Mando sin lectura en reposo del personaje\n");
        }
    }
    return stop;
}

static void write_samples(void)
{
    report_text("Fase indicada: 1=reposo, 2=marcha, 3=frenada. NA=dato no disponible. Coordenadas en centesimas.\n");
    report_text("fila,fase,ms,LeonX,LeonZ,AshleyX,AshleyZ,AX,AZ,BX,BZ,giro_rad_x100\n");
    for (unsigned i = 0; i < captured; ++i) {
        const PositionSample *s = &trace[i];
        report_uint(i); report_text(","); report_uint(1 + phase(i)); report_text(",");
        if (clock_valid) report_uint(s->elapsed_ms); else report_text("NA");
        report_position(s->player); report_position(s->reference);
        report_position(s->candidate[0]); report_position(s->candidate[1]);
        report_text(","); report_value(s->yaw); report_text("\n");
    }
}

static const char *trace_walk(void)
{
    captured = 0;
    clock_valid = 0;
    const char *error = begin_gesture();
    if (error) return error;
    ProcessClock clock_fn = (ProcessClock)find_service("sceKernelGetProcessTime");
    clock_valid = clock_fn != NULL;
    NotifyStatic(TEX_ICON_SYSTEM, "1/3 - Ashley en seguir. Deja a Leon quieto.");
    uint64_t start = clock_valid ? clock_fn() : 0;
    uint64_t last = start;
    for (unsigned i = 0; i < TRACE_SAMPLES; ++i) {
        if (i && wait_us(20000) != 0) { error = "Fallo del temporizador"; break; }
        if (should_stop()) { error = "Medicion interrumpida al descargar"; break; }
        if (i == WALK_START) NotifyStatic(TEX_ICON_SYSTEM, "2/3 - Camina con Leon y cambia de direccion.");
        if (i == STOP_START) NotifyStatic(TEX_ICON_SYSTEM, "3/3 - Deten a Leon y deja que Ashley lo alcance.");
        error = sample_position(&trace[i]);
        if (error) break;
        if (clock_valid) {
            uint64_t stamp = clock_fn();
            if (stamp < last || (stamp - start) / 1000 > UINT32_MAX) clock_valid = 0;
            else trace[i].elapsed_ms = (unsigned)((stamp - start) / 1000);
            last = stamp;
        }
        ++captured;
    }
    report_count("Muestras validas: ", captured);
    const char *result = compare_walk();
    report_text("Resumen: "); report_text(result); report_text("\n");
    if (error) { report_text("Interrupcion: "); report_text(error); report_text("\n"); }
    write_samples();
    return error ? error : result;
}

/* Se siguen las dos referencias documentadas del jugador durante una carga.
   Los numeros de objeto solo identifican direcciones en esta captura. */
enum { LOAD_SAMPLES = 181, LOAD_INTERVAL_US = 250000 };
typedef struct {
    uintptr_t raw;
    const char *state;
    int got_slot, player_class, got_model, leon_model, got_xz;
    ModelSample model;
    float x, z;
} LoadRef;

static void read_load_ref(uintptr_t slot, LoadRef *r)
{
    *r = (LoadRef){.state = "ilegible"};
    r->got_slot = snapshot(slot, &r->raw, sizeof(r->raw));
    if (!r->got_slot) return;
    if (!r->raw) { r->state = "vacia"; return; }
    if (!actor_pointer(r->raw)) { r->state = "valor_invalido"; return; }
    uintptr_t type;
    if (!snapshot(r->raw, &type, sizeof(type))) return;
    if (type != LEON_CLASS) { r->state = "otro_tipo"; return; }
    r->player_class = 1;
    ModelCandidate c = {.slot = slot, .object = r->raw, .type = type};
    r->got_model = read_model_sample(&c, &r->model) == NULL;
    r->leon_model = r->got_model && r->model.parts == 9 &&
                    same_signature(r->model.signature, leon_sig);
    r->state = r->leon_model ? "Leon" : r->got_model ? "otra_huella" : "sin_ficha";
    r->got_xz = snapshot(r->raw + ASH_X, &r->x, sizeof(r->x)) &&
                snapshot(r->raw + ASH_Z, &r->z, sizeof(r->z));
}

static void check_load_ref(uintptr_t slot, LoadRef *r)
{
    uintptr_t now;
    if (!r->got_slot) return;
    if (!snapshot(slot, &now, sizeof(now)) || now != r->raw ||
        (r->player_class && actor_in_slot(slot, LEON_CLASS) != r->raw))
        *r = (LoadRef){.state = "inestable"};
}

static void report_load_ref(const LoadRef *r, uintptr_t *seen, unsigned *count)
{
    report_text(","); report_text(r->state); report_text(",");
    if (r->player_class) {
        unsigned i = 0;
        while (i < *count && seen[i] != r->raw) ++i;
        /* Maximo dos direcciones nuevas por fila. */
        if (i == *count) seen[(*count)++] = r->raw;
        report_uint(i + 1);
    } else report_text("NA");
    report_text(",");
    if (r->got_model) report_uint(r->model.index); else report_text("NA");
    if (r->got_xz) report_position((FloorPosition){r->x, r->z});
    else report_text(",NA,NA");
}

static const char *trace_leon_load(void)
{
    const char *error = begin_read_session();
    if (error) return error;
    static uintptr_t seen[2 * LOAD_SAMPLES];
    static LoadRef refs[2];
    unsigned count = 0, samples = 0, one_or_more = 0, shared = 0, distinct = 0;
    ProcessClock clock_fn = (ProcessClock)find_service("sceKernelGetProcessTime");
    uint64_t start = clock_fn ? clock_fn() : 0, last = start;
    report_text("Carga manual de historia. Identidad local por direccion; coordenadas en centesimas.\n");
    report_text("fila,ms,A_estado,A_id,A_ficha,A_X,A_Z,B_estado,B_id,B_ficha,B_X,B_Z\n");
    for (unsigned i = 0; i < LOAD_SAMPLES; ++i) {
        if ((i && wait_us(LOAD_INTERVAL_US) != 0) || should_stop()) break;
        read_load_ref(ACTOR_SLOT_A, &refs[0]);
        read_load_ref(ACTOR_SLOT_B, &refs[1]);
        check_load_ref(ACTOR_SLOT_A, &refs[0]);
        check_load_ref(ACTOR_SLOT_B, &refs[1]);
        report_uint(i); report_text(",");
        if (clock_fn) {
            uint64_t stamp = clock_fn();
            if (stamp < last || (stamp - start) / 1000u > UINT32_MAX) clock_fn = NULL;
            else report_uint((unsigned)((stamp - start) / 1000u));
            last = stamp;
        }
        if (!clock_fn) report_text("NA");
        report_load_ref(&refs[0], seen, &count);
        report_load_ref(&refs[1], seen, &count);
        report_text("\n");
        ++samples;
        if (refs[0].leon_model || refs[1].leon_model) ++one_or_more;
        if (refs[0].leon_model && refs[1].leon_model) {
            if (refs[0].raw == refs[1].raw) ++shared;
            else ++distinct;
        }
        if (i == 0) NotifyStatic(TEX_ICON_SYSTEM, "AHORA carga la partida de Leon con el mando 1");
    }
    report_count("Muestras: ", samples);
    report_count("Muestras con la huella de Leon: ", one_or_more);
    report_count("Ambas referencias con huella de Leon, mismo objeto: ", shared);
    report_count("Ambas referencias con huella de Leon, objetos distintos: ", distinct);
    if (samples < LOAD_SAMPLES) return "Carga: lectura parcial";
    if (!one_or_more) return "Carga: sin huella de Leon en estas referencias";
    return "Fin de la captura de carga de Leon";
}

/* La cabecera de 24 bytes esta verificada para el catalogo de modelos.
   Se ensaya ese formato con dos actores conocidos; un encaje es una pista. */
enum { TABLE_STEP_BYTES = 16384, TABLE_MAX_BYTES = 16 * 1024 * 1024, KEEP_PER_KIND = 8 };
typedef struct {
    uintptr_t address;
    ModelCatalog header;
} ActorTableHit;

static int actor_table_index(const ModelCatalog *h, uintptr_t actor)
{
    if (actor < h->first) return -1;
    uintptr_t delta = actor - h->first;
    if (delta % h->stride || delta / h->stride >= h->count) return -1;
    return (int)(delta / h->stride);
}

static int table_bytes_in_game(uintptr_t p, size_t n)
{
    for (unsigned i = 0; i < game.count; ++i) {
        const Segment *seg = &game.seg[i];
        if ((seg->prot & 1) && n <= seg->size && p >= seg->address &&
            p - seg->address <= seg->size - n) return 1;
    }
    return 0;
}

/* La etiqueta se lee unicamente desde segmentos del juego. */
static int read_type_label(uintptr_t type, char *out, size_t n)
{
    uintptr_t info, name;
    return type >= 8 && table_bytes_in_game(type - 8, 8) && snapshot(type - 8, &info, 8) &&
           table_bytes_in_game(info, 16) && snapshot(info + 8, &name, 8) &&
           table_bytes_in_game(name, n) && snapshot(name, out, n);
}

static const char *table_kind(uintptr_t type)
{
    static const char *const names[] = {"6cEmMgr", "8cManagerI3cEmE", "11cModInfoMgr"};
    static char observed[24];
    if (!read_type_label(type, observed, sizeof(observed))) return "sin etiqueta";
    for (unsigned i = 0; i < sizeof(names)/sizeof(names[0]); ++i) {
        unsigned j = 0;
        while (names[i][j] && names[i][j] == observed[j]) ++j;
        if (!names[i][j] && !observed[j]) return names[i];
    }
    return "sin etiqueta conocida";
}

static int actors_still_present(void)
{
    return actor_in_slot(leon_slot, LEON_CLASS) == leon &&
           actor_in_slot(ASH_SLOT, ASH_CLASS) == ashley;
}

static const char *compare_actor_tables(void)
{
    const char *error = begin_gesture();
    if (error) return error;
    ModelCatalog control;
    if (!read_catalog(&control)) return "Catalogo de referencia sin confirmar";
    static uint64_t words[TABLE_STEP_BYTES / 8 + 2];
    static ActorTableHit hits[3][KEEP_PER_KIND];
    unsigned totals[3] = {0, 0, 0};
    unsigned tried = 0, readable = 0, missed = 0, both_confirmed = 0;
    int capped = 0, saw_control = 0;
    report_text("Etiqueta del catalogo de referencia: "); report_text(table_kind(control.type)); report_text("\n");
    report_text("Leon y Ashley en dos direcciones distintas. Formato ensayado: inicio, cantidad, paso.\n");
    for (unsigned s = 0; s < game.count; ++s) {
        const Segment *seg = &game.seg[s];
        if ((seg->prot & 7) != 3 || seg->size < sizeof(ModelCatalog) || (seg->address & 7u))
            continue;
        /* Posiciones de cabecera de 8 en 8; 16 bytes extra unen dos bloques. */
        size_t span = ((seg->size - sizeof(ModelCatalog)) / 8u + 1u) * 8u;
        for (size_t off = 0; off < span;) {
            if (tried >= TABLE_MAX_BYTES) { capped = 1; break; }
            if (should_stop()) return "Lectura parcial: descarga del plugin";
            if ((off % (16u * TABLE_STEP_BYTES)) == 0 &&
                (!actors_still_present() || wait_us(1000) != 0))
                return "Lectura parcial: cambio de escena o espera interrumpida";
            size_t step = span - off;
            if (step > TABLE_STEP_BYTES) step = TABLE_STEP_BYTES;
            if (step > TABLE_MAX_BYTES - tried) step = TABLE_MAX_BYTES - tried;
            uintptr_t start = seg->address + off;
            tried += (unsigned)step;
            off += step;
            if (!snapshot(start, words, step + 16u)) { ++missed; continue; }
            readable += (unsigned)step;
            for (size_t j = 0; j < step / 8u; ++j) {
                ModelCatalog h = {.type = words[j], .first = words[j+1],
                                  .count = (uint32_t)words[j+2], .stride = (uint32_t)(words[j+2] >> 32)};
                uintptr_t address = start + j * 8u;
                if (address == 0xe8f6f8u && h.type == control.type && same_catalog(&h, &control))
                    saw_control = 1;
                if (!h.count || h.count > 4096 || h.stride < 0x134u || h.stride > 0x10000u ||
                    (h.stride & 7u) || !actor_pointer(h.first)) continue;
                int li = actor_table_index(&h, leon);
                int ai = actor_table_index(&h, ashley);
                if ((li < 0 && ai < 0) || (li >= 0 && h.stride < 0x928u) ||
                    (h.type & 7u) || !table_bytes_in_game(h.type, sizeof(uintptr_t))) continue;
                unsigned kind = li < 0 ? 1u : ai < 0 ? 0u : 2u;
                if (totals[kind] < KEEP_PER_KIND)
                    hits[kind][totals[kind]] = (ActorTableHit){address, h};
                ++totals[kind];
            }
        }
        if (capped) break;
    }
    report_count("Posiciones de cabecera intentadas: ", tried / 8u);
    report_count("Posiciones de cabecera leidas: ", readable / 8u);
    report_count("Bloques ilegibles: ", missed);
    report_count("Quedo zona tras el limite: ", (unsigned)capped);
    report_count("Catalogo de referencia reconocido dentro del recorrido: ", (unsigned)saw_control);
    if (!readable) return "Sin bloques de datos comparables";
    if (wait_us(100000) != 0 || should_stop() || !actors_still_present())
        return "Lectura parcial: identidades sin confirmar al repetir";

    for (unsigned k = 0; k < 3; ++k) {
        report_text(k == 0 ? "Solo Leon" : k == 1 ? "Solo Ashley" : "Ambos cuerpos");
        report_text(" | candidatas: "); report_uint(totals[k]); report_text("\n");
        unsigned stable = 0;
        for (unsigned n = 0; n < totals[k] && n < KEEP_PER_KIND; ++n) {
            const ActorTableHit *hit = &hits[k][n];
            ModelCatalog h;
            if (!snapshot(hit->address, &h, sizeof(h)) || h.type != hit->header.type ||
                !same_catalog(&h, &hit->header)) continue;
            ++stable;
            report_text("  tabla+"); report_uint((unsigned)(hit->address - 0x400000u));
            report_text(" tipo+"); report_uint((unsigned)(h.type - 0x400000u));
            report_text(" etiqueta="); report_text(table_kind(h.type));
            report_text(" cantidad,paso="); report_uint(h.count); report_text(","); report_uint(h.stride);
            if (k != 1) { report_text(" Leon="); report_uint((unsigned)actor_table_index(&h, leon)); }
            if (k != 0) { report_text(" Ashley="); report_uint((unsigned)actor_table_index(&h, ashley)); }
            report_text("\n");
        }
        report_count("  Estables entre las primeras ocho: ", stable);
        if (k == 2) both_confirmed = stable;
    }
    if (!actors_still_present()) return "Lectura parcial: los actores cambiaron al finalizar";
    if (both_confirmed) return "Hay una tabla candidata para los dos cuerpos";
    return "Sin tabla comun confirmada en la zona leida";
}

/* Cabecera observada en el registro v0.22 de CUSA04885 v01.01.
   El campo first es tambien la referencia historica ACTOR_SLOT_B. */
#define EM_HEADER (ACTOR_SLOT_B - offsetof(ModelCatalog, first))
#define EM_TYPE (0x400000u + 9571440u)
enum { EM_COUNT = 60, EM_STRIDE = 4128, EM_OTHER = 1, EM_UNREAD = 2 };
_Static_assert(EM_HEADER == 0x400000u + 9801432u, "Cabecera del registro v0.22");
_Static_assert(ACTOR_SLOT_A + sizeof(uintptr_t) == ASH_SLOT, "Referencias contiguas");

typedef struct {
    uintptr_t first_type, last_type;
    unsigned reads, first_row, last_row, changes, gaps;
    unsigned first_leon_row_plus_one, first_ashley_row_plus_one;
} EntryHistory;
static EntryHistory roster_history[EM_COUNT];
static uintptr_t roster_types[EM_COUNT];

static const char *read_roster_header(ModelCatalog *h)
{
    if (!snapshot(EM_HEADER, h, sizeof(*h))) return "ilegible";
    if (h->type != EM_TYPE) return "tipo_distinto";
    if (!h->first) return "sin_lista";
    if (h->count != EM_COUNT || h->stride != EM_STRIDE) return "formato_distinto";
    /* Todo el intervalo debe caber dentro del rango de cuerpos conocido. */
    if (!actor_pointer(h->first) ||
        h->first > 0x80000000000ULL - (uintptr_t)EM_STRIDE * EM_COUNT) return "inicio_fuera";
    return NULL;
}

static uintptr_t normalized_entry_type(uintptr_t type)
{
    if (!type) return 0;
    if ((type & 7u) || !table_bytes_in_game(type, sizeof(type))) return EM_OTHER;
    return type;
}

static uintptr_t read_entry_type(uintptr_t entry)
{
    uintptr_t type;
    return snapshot(entry, &type, sizeof(type)) ? normalized_entry_type(type) : EM_UNREAD;
}

/* Publicar solo nombres simples de clase del juego (p. ej. 3cEm). */
static void report_simple_class(uintptr_t type)
{
    static char name[32];
    if (!read_type_label(type, name, sizeof(name)) || name[0] < '1' || name[0] > '9') return;
    unsigned start = 1, n = (unsigned)(name[0] - '0');
    if (name[1] >= '0' && name[1] <= '9') {
        n = n * 10 + (unsigned)(name[1] - '0');
        ++start;
    }
    if (n < 2 || start + n >= sizeof(name) || name[start] != 'c' || name[start+n] != 0) return;
    for (unsigned i = start + 1; i < start + n; ++i) {
        char c = name[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_')) return;
    }
    report_text("/"); report_text(name + start);
}

static void report_entry_type(uintptr_t type)
{
    if (type == 0) report_text("cero");
    else if (type == EM_OTHER) report_text("otro_valor");
    else if (type == LEON_CLASS) report_text("clase_Leon");
    else if (type == ASH_CLASS) report_text("clase_Ashley");
    else if (type == KRAUSER_CLASS) report_text("clase_Krauser");
    else {
        report_text("juego+"); report_uint((unsigned)(type - 0x400000u)); report_simple_class(type);
    }
}

/* Una referencia conocida solo identifica al personaje cuando coincide con el
   inicio de una plaza y con el tipo leido en esa misma plaza. */
static int report_roster_ref(int refs_ok, uintptr_t object, uintptr_t expected, const ModelCatalog *h)
{
    report_text(",");
    if (!refs_ok) { report_text("inestable_o_ilegible"); return -1; }
    if (!object) { report_text("sin_ref"); return -1; }
    int index = actor_table_index(h, object);
    if (index < 0) { report_text("fuera"); return -1; }
    if (roster_types[index] != expected) { report_text("sin_tipo@"); report_uint((unsigned)index); return -1; }
    report_uint((unsigned)index);
    return index;
}

static void record_roster_entries(unsigned row)
{
    enum { LEON, ASHLEY, ZERO, GAME_TYPE, OTHER, UNREAD, NCOUNTS };
    static unsigned counts[NCOUNTS];
    for (unsigned i = 0; i < NCOUNTS; ++i) counts[i] = 0;
    for (unsigned k = 0; k < EM_COUNT; ++k) {
        EntryHistory *entry = &roster_history[k];
        uintptr_t type = roster_types[k];
        if (type == EM_UNREAD) {
            ++counts[UNREAD];
            ++entry->gaps;
            continue;
        }
        if (!entry->reads) {
            entry->first_type = type;
            entry->first_row = row;
        } else if (entry->last_type != type) ++entry->changes;
        ++entry->reads;
        entry->last_type = type;
        entry->last_row = row;
        if (type == LEON_CLASS) {
            if (!entry->first_leon_row_plus_one) entry->first_leon_row_plus_one = row + 1;
            ++counts[LEON];
        } else if (type == ASH_CLASS) {
            if (!entry->first_ashley_row_plus_one) entry->first_ashley_row_plus_one = row + 1;
            ++counts[ASHLEY];
        } else if (!type) ++counts[ZERO];
        else if (type == EM_OTHER) ++counts[OTHER];
        else ++counts[GAME_TYPE];
    }
    for (unsigned i = 0; i < NCOUNTS; ++i) {
        report_text(","); report_uint(counts[i]);
    }
    report_text("\n");
}

static void report_roster_history(unsigned generation)
{
    report_count("Detalle de la ultima serie con cabecera comprobada: ", generation);
    report_text("plaza,primera_fila,primer_tipo,ultima_fila,ultimo_tipo,cambios_observados,lecturas,ilegibles,primera_clase_Leon,primera_clase_Ashley\n");
    for (unsigned k = 0; k < EM_COUNT; ++k) {
        const EntryHistory *entry = &roster_history[k];
        report_uint(k); report_text(",");
        if (entry->reads) {
            report_uint(entry->first_row); report_text(","); report_entry_type(entry->first_type);
            report_text(","); report_uint(entry->last_row); report_text(","); report_entry_type(entry->last_type);
        } else report_text("NA,NA,NA,NA");
        report_text(","); report_uint(entry->changes); report_text(","); report_uint(entry->reads);
        report_text(","); report_uint(entry->gaps); report_text(",");
        if (entry->first_leon_row_plus_one) report_uint(entry->first_leon_row_plus_one - 1);
        else report_text("NA");
        report_text(",");
        if (entry->first_ashley_row_plus_one) report_uint(entry->first_ashley_row_plus_one - 1);
        else report_text("NA");
        report_text("\n");
    }
}

/* Hipotesis de la disposicion de cUnit/cManager en PS4. Solo se copian las
   plazas del intervalo validado; los enlaces se recorren en la copia local. */
typedef struct {
    uintptr_t type;
    uint32_t flags, padding;
    uintptr_t next;
} UnitPrefix;
_Static_assert(offsetof(UnitPrefix, flags) == 8 && offsetof(UnitPrefix, next) == 16 &&
               sizeof(UnitPrefix) == 24 && EM_COUNT < 64, "Campos ensayados");
enum { ROOT_OFFSET = 32, STATE_MASK = 0x601, MAX_JOIN_REPORTS = 40, PAIRED_ROWS_TO_FINISH = 17 };
static UnitPrefix unit_prefix[EM_COUNT];
static unsigned char prefix_ok[EM_COUNT];
static uintptr_t roots[2];
static unsigned unread_prefixes, changed_prefixes;
static int head_ok, second_root_ok;

static void read_roster_links(const ModelCatalog *h)
{
    static uintptr_t roots_after[2];
    int roots_read = table_bytes_in_game(EM_HEADER + ROOT_OFFSET, sizeof(roots)) &&
                     snapshot(EM_HEADER + ROOT_OFFSET, roots, sizeof(roots));
    unread_prefixes = changed_prefixes = 0;
    for (unsigned k = 0; k < EM_COUNT; ++k) {
        uintptr_t p = h->first + (uintptr_t)k * h->stride;
        UnitPrefix *u = &unit_prefix[k];
        prefix_ok[k] = (unsigned char)snapshot(p, u, sizeof(*u));
        if (!prefix_ok[k]) { roster_types[k] = read_entry_type(p); continue; }
        roster_types[k] = normalized_entry_type(u->type);
    }
    for (unsigned k = 0; k < EM_COUNT; ++k) {
        UnitPrefix second;
        if (!prefix_ok[k] || !snapshot(h->first + (uintptr_t)k * h->stride, &second, sizeof(second)))
            ++unread_prefixes;
        else if (second.type != unit_prefix[k].type || second.next != unit_prefix[k].next ||
                 ((second.flags ^ unit_prefix[k].flags) & STATE_MASK) != 0) ++changed_prefixes;
    }
    roots_read = roots_read && snapshot(EM_HEADER + ROOT_OFFSET, roots_after, sizeof(roots_after));
    head_ok = roots_read && roots[0] == roots_after[0];
    second_root_ok = roots_read && roots[1] == roots_after[1];
}

static void report_link_index(const ModelCatalog *h, uintptr_t p)
{
    if (!p) { report_text("nulo"); return; }
    int k = actor_table_index(h, p);
    if (k < 0) report_text("fuera");
    else report_uint((unsigned)k);
}

static unsigned mask_count(uint64_t bits)
{
    unsigned n = 0;
    while (bits) { bits &= bits - 1; ++n; }
    return n;
}

static const char *walk_roster_links(const ModelCatalog *h, uint64_t *linked, int *tail)
{
    if (!head_ok) return "cabecera_inestable_o_ilegible";
    uintptr_t current = roots[0];
    if (!current) return "sin_cabeza";
    while (current) {
        int index = actor_table_index(h, current);
        if (index < 0) return "enlace_fuera";
        uint64_t bit = UINT64_C(1) << index;
        if (*linked & bit) return "ciclo";
        *linked |= bit;
        *tail = index;
        current = unit_prefix[index].next;
    }
    return "completa";
}

typedef struct {
    int row_valid;
    uint64_t linked;
    unsigned joined_lines, omitted, comparable, paired;
} LinkHistory;

static void compare_joins(LinkHistory *old, uint64_t linked)
{
    uint64_t entered = linked & ~old->linked;
    if (!entered) return;
    unsigned first = 0;
    while (first < EM_COUNT && (old->linked & (UINT64_C(1) << first))) ++first;
    /* entered garantiza al menos una plaza ausente en la fila anterior. */
    unsigned last = EM_COUNT - 1;
    while (last > 0 && (old->linked & (UINT64_C(1) << last))) --last;
    report_text("Altas entre filas comparables: "); report_uint(mask_count(entered));
    report_text(" primera_y_ultima_sin_marca_previas="); report_uint(first);
    report_text(","); report_uint(last); report_text("\n");
    for (unsigned i = 0; i < EM_COUNT; ++i) {
        if (!(entered & (UINT64_C(1) << i))) continue;
        if (old->joined_lines >= MAX_JOIN_REPORTS) { ++old->omitted; continue; }
        ++old->joined_lines;
        report_text(" alta_plaza="); report_uint(i); report_text(" tipo=");
        report_entry_type(roster_types[i]); report_text("\n");
    }
}

static void report_links_row(const ModelCatalog *h, int li, int ai, LinkHistory *history)
{
    report_text("Enlaces ");
    if (unread_prefixes || changed_prefixes) {
        report_text("sin comparar | plazas ilegibles,cambiantes=");
        report_uint(unread_prefixes); report_text(","); report_uint(changed_prefixes); report_text("\n");
        history->row_valid = 0;
        return;
    }
    uint64_t marked = 0, linked = 0;
    for (unsigned i = 0; i < EM_COUNT; ++i)
        if (unit_prefix[i].flags & STATE_MASK) marked |= UINT64_C(1) << i;
    int tail = -1;
    const char *state = walk_roster_links(h, &linked, &tail);
    report_text(state); report_text(" | cabeza,segundo_campo,ultimo=");
    if (head_ok) report_link_index(h, roots[0]); else report_text("NA");
    report_text(",");
    if (second_root_ok) report_link_index(h, roots[1]); else report_text("NA");
    report_text(",");
    if (tail < 0) report_text("NA"); else report_uint((unsigned)tail);
    report_text(" | marcadas,recorridas="); report_uint(mask_count(marked));
    report_text(","); report_uint(mask_count(linked));
    int complete = head_ok && tail >= 0 && unit_prefix[tail].next == 0;
    if (complete) {
        report_text(" | solo_marca,solo_enlace="); report_uint(mask_count(marked & ~linked));
        report_text(","); report_uint(mask_count(linked & ~marked));
    }
    report_text("\n");
    /* El recuento solo es comparable si se conoce a Leon y concuerdan los
       conjuntos enteros. Si Ashley tiene referencia estable, se exige su plaza. */
    int good = complete && linked == marked && li >= 0 && (linked & (UINT64_C(1) << li)) &&
               (ai < 0 || (linked & (UINT64_C(1) << ai)));
    if (good) {
        ++history->comparable;
        if (ai >= 0) ++history->paired;
        if (history->row_valid) compare_joins(history, linked);
        history->linked = linked;
    }
    history->row_valid = good;
}

static void report_link_detail(const ModelCatalog *h, const UnitPrefix *detail)
{
    report_text("Ultima doble lectura estable de las plazas: indice,marca_0x601,enlace_a\n");
    for (unsigned k = 0; k < EM_COUNT; ++k) {
        report_uint(k); report_text(","); report_uint(detail[k].flags & STATE_MASK);
        report_text(","); report_link_index(h, detail[k].next); report_text("\n");
    }
}

static const char *trace_actor_roster(void)
{
    const char *error = begin_read_session();
    if (error) return error;
    LinkHistory links = {0};
    unsigned last_detail_row = LOAD_SAMPLES;
    static UnitPrefix detail[EM_COUNT];
    ModelCatalog detail_header = {0};
    unsigned generation = 0, rows = 0, stable = 0, pair_rows = 0, valid_rows = 0;
    int continuous = 0, previous_leon = -1, previous_ashley = -1;
    uintptr_t previous_first = 0;
    ProcessClock clock_fn = (ProcessClock)find_service("sceKernelGetProcessTime");
    uint64_t start = clock_fn ? clock_fn() : 0;
    report_text("Hipotesis: cabeza +32, segundo campo +40, marca +8, siguiente +16.\n");
    report_text("Primer valor de cada plaza. Cero o un tipo repetido no demuestran que la plaza este libre.\n");
    report_text("fila,ms,estado,serie,ref_Leon,ref_Ashley,tipos_Leon,tipos_Ashley,ceros,otros_en_juego,otros_valores,ilegibles\n");
    for (unsigned i = 0; i < LOAD_SAMPLES; ++i) {
        if (should_stop() || (i && wait_us(LOAD_INTERVAL_US) != 0)) break;
        report_uint(i); report_text(",");
        uint64_t now = clock_fn ? clock_fn() : 0;
        if (clock_fn && now >= start && (now - start) / 1000u <= UINT32_MAX)
            report_uint((unsigned)((now - start) / 1000u));
        else report_text("NA");
        report_text(",");
        ++rows;
        ModelCatalog h, end;
        static uintptr_t refs[2], after[2];
        int refs_ok = 0;
        const char *state = read_roster_header(&h);
        if (!state) {
            refs_ok = snapshot(ACTOR_SLOT_A, refs, sizeof(refs));
            read_roster_links(&h);
            int last_read = snapshot(ACTOR_SLOT_A, after, sizeof(after));
            refs_ok = refs_ok && last_read;
            if (read_roster_header(&end) || !same_catalog(&h, &end)) state = "lista_cambio";
        }
        if (state) {
            report_text(state); report_text(",NA,NA,NA,NA,NA,NA,NA,NA,NA\n");
            continuous = 0;
            links.row_valid = 0;
            stable = 0;
        } else {
            if (!continuous || h.first != previous_first) {
                ++generation;
                last_detail_row = LOAD_SAMPLES;
                links.row_valid = 0;
                stable = 0;
                for (unsigned k = 0; k < EM_COUNT; ++k) roster_history[k] = (EntryHistory){0};
            }
            continuous = 1;
            previous_first = h.first;
            ++valid_rows;
            report_text("ok,"); report_uint(generation);
            int li = report_roster_ref(refs_ok && refs[0] == after[0], refs[0], LEON_CLASS, &h);
            int ai = report_roster_ref(refs_ok && refs[1] == after[1], refs[1], ASH_CLASS, &h);
            record_roster_entries(i);
            report_links_row(&h, li, ai, &links);
            if (!unread_prefixes && !changed_prefixes) {
                detail_header = h;
                for (unsigned k = 0; k < EM_COUNT; ++k) detail[k] = unit_prefix[k];
                last_detail_row = i;
            }
            if (li >= 0 && ai >= 0 && li != ai) {
                ++pair_rows;
                if (li != previous_leon || ai != previous_ashley) stable = 0;
                ++stable;
            } else stable = 0;
            previous_leon = li;
            previous_ashley = ai;
        }
        if (!i) NotifyStatic(TEX_ICON_SYSTEM, "AHORA carga la partida con Ashley usando el mando 1");
        if (stable >= PAIRED_ROWS_TO_FINISH) break;
    }
    if (generation) report_roster_history(generation);
    if (last_detail_row != LOAD_SAMPLES) {
        report_count("Detalle de actividad correspondiente a la fila: ", last_detail_row);
        report_link_detail(&detail_header, detail);
    }
    report_count("Filas con Leon en cadena y concordancia completa de marcas: ", links.comparable);
    report_count("De esas filas, con Ashley confirmada en cadena: ", links.paired);
    report_count("Altas omitidas por limite de detalle: ", links.omitted);
    report_count("Filas totales: ", rows);
    report_count("Filas con cabecera comprobada antes y despues: ", valid_rows);
    report_count("Filas con ambos personajes identificados por su referencia: ", pair_rows);
    if (stable >= PAIRED_ROWS_TO_FINISH) {
        if (links.paired) return "Listo: hubo concordancia con Leon y Ashley";
        return "Listo: ambos vistos; revisar marcas y enlaces";
    }
    if (rows < LOAD_SAMPLES) return "Carga interrumpida: captura parcial";
    if (pair_rows) return "Carga: ambos vistos sin completar la espera";
    return valid_rows ? "Carga: plazas leidas; pareja sin confirmar" : "Carga: sin lista confirmada";
}

/* Hitos especificos del informe v1.34 de CUSA04885 01.01, relativos a 0x400000.
   El gesto compara copias de texto del juego. Nunca se invocan esos destinos. */
enum {
    LEON_CLASS_SITE = 0x400000 + 0x373ebf, KRAUSER_CLASS_SITE = 0x400000 + 0x37064f,
    HISTORIC_PLAYER_INIT = 0x400000 + 0x361da0, PRIMARY_WINDOW = 768
};
static uint8_t primary_bytes[PRIMARY_WINDOW], primary_check[PRIMARY_WINDOW];

static int game_text(uintptr_t p, size_t n)
{
    for (unsigned i = 0; i < game.count; ++i) {
        const Segment *s = &game.seg[i];
        if ((s->prot & 5) == 5 && n <= s->size && p >= s->address &&
            p - s->address <= s->size - n) return 1;
    }
    return 0;
}

static int same_text_copy(uintptr_t start, size_t size)
{
    if (size > PRIMARY_WINDOW || !game_text(start, size) ||
        !snapshot(start, primary_bytes, size) || !snapshot(start, primary_check, size)) return 0;
    for (size_t i = 0; i < size; ++i)
        if (primary_bytes[i] != primary_check[i]) return 0;
    return 1;
}

static int64_t relative_word(const uint8_t *p)
{
    uint32_t w = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
    return w < UINT32_C(0x80000000) ? (int64_t)w : (int64_t)w - INT64_C(0x100000000);
}

/* Solo con LEA de la clase adecuada (o tabla-16 seguida de ADD al mismo registro).
   Se distingue la llamada inmediatamente anterior de una simple proximidad. */
static int class_landmark(const char *name, uintptr_t site, uintptr_t type, uintptr_t *preceding)
{
    *preceding = 0;
    report_text(name);
    if (!same_text_copy(site - 5, 16)) { report_text(" | ilegible o cambiante\n"); return 0; }
    const uint8_t *p = primary_bytes + 5;
    uintptr_t target = (uintptr_t)((int64_t)site + 7 + relative_word(p + 3));
    if ((p[0] & 0xfbu) != 0x48u || p[1] != 0x8d || (p[2] & 0xc7u) != 0x05u) {
        report_text(" | forma de carga distinta\n"); return 0;
    }
    unsigned reg = ((p[2] >> 3) & 7u) + ((p[0] & 4u) ? 8u : 0u);
    int adds_header = p[7] == (reg < 8 ? 0x48 : 0x49) && p[8] == 0x83 &&
                      p[9] == (0xc0 | (reg & 7)) && p[10] == 16;
    if (target != type && !(target == type - 16 && adds_header)) {
        report_text(" | tabla de clase sin confirmar\n"); return 0;
    }
    report_text(" | clase comprobada");
    if (primary_bytes[0] == 0xe8) {
        uintptr_t dest = (uintptr_t)((int64_t)site + relative_word(primary_bytes + 1));
        if (game_text(dest, 1)) *preceding = dest;
    }
    report_text(*preceding ? " | llamada previa directa" : " | llamada previa sin resolver");
    if (*preceding == HISTORIC_PLAYER_INIT) report_text(" al inicio historico");
    report_text("\n");
    return 1;
}

static const char *campaign_slot_label(uintptr_t p)
{
    if (p == ACTOR_SLOT_A) return "A_jugador";
    if (p == ACTOR_SLOT_B) return "B_inicio_de_plazas";
    if (p == ASH_SLOT) return "referencia_Ashley";
    return NULL;
}

/* Seguir solo copias del primer argumento en un prefijo lineal reconocido.
   Tras una llamada solo cuentan las copias en registros preservados. Cualquier
   instruccion desconocida o salto termina el seguimiento, sin inferir el valor. */
static int source_is_entry_arg(const uint8_t *code, size_t limit, unsigned source)
{
    unsigned copies = 1u << 7; /* RDI al entrar por la llamada observada. */
    size_t i = 0;
    while (i < limit && copies) {
        uint8_t rex = 0;
        if ((code[i] & 0xf0u) == 0x40) rex = code[i++];
        if (i == limit) return 0;
        uint8_t op = code[i++];
        if (op >= 0x50 && op <= 0x57) continue;
        if (op == 0x90 && !rex) continue;
        if (op == 0xe8 && !rex && limit - i >= 4) {
            i += 4;
            copies &= 0xf028u; /* RBX, RBP, R12..R15 */
            continue;
        }
        if (i == limit) return 0;
        uint8_t m = code[i++];
        unsigned mode = m >> 6, rm = m & 7u, rr = (m >> 3) & 7u;
        unsigned base = rm + ((rex & 1u) ? 8u : 0u);
        unsigned reg = rr + ((rex & 4u) ? 8u : 0u);
        if (op == 0x83 || op == 0x81) {
            if (rex != 0x48 || (m != 0xec && m != 0xc4)) return 0;
            i += op == 0x83 ? 1u : 4u; /* ajuste de RSP */
            continue;
        }
        if (op != 0x89 && op != 0x8b && op != 0x8d && op != 0xc7 && op != 0x31) return 0;
        if ((op == 0xc7 && rr != 0) || (op == 0x8d && mode == 3)) return 0;
        if (mode == 3) {
            unsigned dst = op == 0x8b ? reg : base, src = op == 0x8b ? base : reg;
            int keeps_value = (op == 0x89 || op == 0x8b) && (rex & 8u) && (copies & (1u << src));
            copies &= ~(1u << dst);
            if (keeps_value && dst != 4) copies |= 1u << dst;
        } else {
            unsigned displacement_base = rm;
            if (rm == 4) {
                if (i >= limit) return 0;
                displacement_base = code[i++] & 7u;
            }
            i += mode == 1 ? 1u : (mode == 2 || displacement_base == 5) ? 4u : 0u;
            if (op == 0x8b || op == 0x8d) copies &= ~(1u << reg);
        }
        if (op == 0xc7) i += 4;
    }
    return i == limit && (copies & (1u << source)) != 0;
}

static void report_access(size_t offset, const char *form, const char *slot, const uint8_t *op, int at_entry)
{
    report_text(" byte="); report_uint((unsigned)offset); report_text(" ");
    report_text(form); report_text(" "); report_text(slot);
    if (op[1] != 0x89) { report_text(op[1] == 0x8b ? " posible_lectura64\n" : " forma_direccion\n"); return; }
    static const char *const reg_names[] = {"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi",
                                           "r8","r9","r10","r11","r12","r13","r14","r15"};
    unsigned source = ((op[2] >> 3) & 7u) + ((op[0] & 4u) ? 8u : 0u);
    report_text(" posible_escritura64 desde="); report_text(reg_names[source]);
    report_text(at_entry && source_is_entry_arg(primary_bytes, offset, source) ?
                " origen=argumento_segun_prefijo_lineal\n" : " origen=sin_verificar\n");

}

/* Formas RIP-relativas y dos operaciones contiguas unidas por el mismo registro.
   Los patrones de bytes no establecen limites de funcion ni ejecucion de la rama. */
static unsigned scan_primary_window(const char *name, uintptr_t start, int at_entry, unsigned *windows)
{
    report_text(name); report_text(" | ");
    if (!same_text_copy(start, PRIMARY_WINDOW)) { report_text("sin copia estable\n"); return 0; }
    ++*windows;
    report_text("ventana estable de 768 bytes\n");
    unsigned hits = 0, writes = 0;
    const uint8_t *buf = primary_bytes;
    for (size_t i = 0; i + 7 <= PRIMARY_WINDOW; ++i) {
        const uint8_t *p = buf + i;
        uint8_t op = p[1];
        if ((p[0] != 0x48 && p[0] != 0x4c) || (op != 0x8d && op != 0x89 && op != 0x8b) ||
            (p[2] & 0xc7u) != 5u) continue;
        uintptr_t target = (uintptr_t)((int64_t)(start + i + 7) + relative_word(p + 3));
        const char *slot = campaign_slot_label(target);
        if (slot) {
            ++hits;
            if (op == 0x89 && target == ACTOR_SLOT_A) ++writes;
            report_access(i, "directa", slot, p, at_entry);
        }
        if (op == 0x89 || i + 10 > PRIMARY_WINDOW) continue;
        const uint8_t *q = p + 7;
        if ((q[0] & 0xf8u) != 0x48u || (q[1] != 0x89 && q[1] != 0x8b)) continue;
        unsigned reg = ((p[2] >> 3) & 7u) + ((p[0] & 4u) ? 8u : 0u);
        unsigned base_reg = (q[2] & 7u) + ((q[0] & 1u) ? 8u : 0u);
        unsigned mode = q[2] >> 6;
        if (reg != base_reg || mode == 3 || (q[2] & 7u) == 4 || (!mode && (q[2] & 7u) == 5)) continue;
        size_t len = mode == 2 ? 4u : mode == 1 ? 1u : 0u;
        if (i + 10 + len > PRIMARY_WINDOW) continue;
        int64_t disp = mode == 2 ? relative_word(q + 3) :
                       mode == 1 ? (q[3] >= 128 ? (int)q[3] - 256 : (int)q[3]) : 0;
        uintptr_t base = target;
        if (op == 0x8b) {
            /* Resolver solo un puntero estatico que a su vez apunte a datos del juego. */
            uintptr_t check;
            if ((target & 7u) || !table_bytes_in_game(target, sizeof(base)) ||
                !snapshot(target, &base, sizeof(base)) || !table_bytes_in_game(base, 1) ||
                !snapshot(target, &check, sizeof(check)) || check != base) continue;
        } else if (!table_bytes_in_game(target, 1)) continue;
        uintptr_t destination = (uintptr_t)((int64_t)base + disp);
        slot = campaign_slot_label(destination);
        if (!slot) continue;
        ++hits;
        if (q[1] == 0x89 && destination == ACTOR_SLOT_A) ++writes;
        report_access(i + 7, op == 0x8d ? "direccion_y_acceso" : "puntero_y_acceso", slot, q, at_entry);
    }
    report_count(" Coincidencias con A, B o Ashley: ", hits);
    report_count(" Formas de escritura dirigidas a A: ", writes);
    return writes;
}

static void report_code_rows(const uint8_t *bytes, size_t n, unsigned first)
{
    static const char hex[] = "0123456789abcdef";
    enum { ROW = 16 };
    static char line[ROW * 3];
    for (size_t off = 0; off < n; off += ROW) {
        size_t len = n - off < ROW ? n - off : ROW;
        for (size_t j = 0; j < len; ++j) {
            uint8_t value = bytes[off + j];
            line[3 * j] = hex[value >> 4];
            line[3 * j + 1] = hex[value & 15u];
            line[3 * j + 2] = j + 1 == len ? 0 : ' ';
        }
        report_uint(first + (unsigned)off); report_text(" | "); report_text(line); report_text("\n");
    }
}

/* Fragmento fijo alrededor de la referencia A observada en v0.25. Incluir
   el inicio permite leer instrucciones desde un limite conocido en el PC. */
static int report_primary_context(void)
{
    enum { CONTEXT_BYTES = 256, PLAYER_ADDRESS_OFFSET = 32 };
    if (!same_text_copy(HISTORIC_PLAYER_INIT, CONTEXT_BYTES)) {
        report_text("Detalle: las dos copias del fragmento no se pudieron confirmar.\n");
        return 0;
    }
    const uint8_t *p = primary_bytes + PLAYER_ADDRESS_OFFSET;
    uintptr_t next = HISTORIC_PLAYER_INIT + PLAYER_ADDRESS_OFFSET + 7u;
    if ((p[0] != 0x48 && p[0] != 0x4c) || p[1] != 0x8d || (p[2] & 0xc7u) != 5u ||
        (int64_t)next + relative_word(p + 3) != (int64_t)ACTOR_SLOT_A) {
        report_text("Detalle: la forma de direccion hacia A en el byte 32 no coincide.\n");
        return 0;
    }
    report_count("Inicio relativo a la base del juego (decimal): ", HISTORIC_PLAYER_INIT - 0x400000u);
    report_count("Bytes de codigo en doble copia: ", CONTEXT_BYTES);
    report_count("Numero de registro destino, forma LEA en byte 32: ",
                 ((p[2] >> 3) & 7u) + ((p[0] & 4u) ? 8u : 0u));
    report_text("Detalle: desplazamiento decimal | bytes hexadecimales\n");
    report_code_rows(primary_bytes, CONTEXT_BYTES, 0);
    report_text("Fin del detalle del jugador.\n");
    return 1;
}

static const char *inspect_primary_registration(void)
{
    const char *err = begin_player_read();
    if (err) return err;
    ModelCatalog h, after;
    if (leon_slot != ACTOR_SLOT_A || read_roster_header(&h) || actor_table_index(&h, leon) != 0)
        return "Leon sin confirmar en A y en la plaza cero";
    report_text("Referencia A confirmada con Leon en plaza 0. B indica el inicio de la tabla.\n");
    uintptr_t leon_call, krauser_call;
    int leon_ok = class_landmark("Hito Leon", LEON_CLASS_SITE, LEON_CLASS, &leon_call);
    int krauser_ok = class_landmark("Hito Krauser", KRAUSER_CLASS_SITE, KRAUSER_CLASS, &krauser_call);
    int shared = leon_ok && krauser_ok && leon_call && leon_call == krauser_call;
    report_count("Mismo destino previo en los dos hitos: ", (unsigned)shared);
    unsigned signs = 0, windows = 0;
    if (leon_ok) signs += scan_primary_window("Desde la carga de clase de Leon", LEON_CLASS_SITE, 0, &windows);
    if (leon_ok && leon_call)
        signs += scan_primary_window("Desde el destino previo de Leon", leon_call, 1, &windows);
    report_count("Ventanas de Leon con doble copia estable: ", windows);
    if (krauser_ok && krauser_call == HISTORIC_PLAYER_INIT && leon_call != krauser_call) {
        unsigned comparison_windows = 0;
        scan_primary_window("Comparacion historica de Krauser sin enlace demostrado con Leon",
                            krauser_call, 1, &comparison_windows);
        report_count("Ventanas adicionales de comparacion: ", comparison_windows);
    }
    int detail = 0;
    if (shared && leon_call == HISTORIC_PLAYER_INIT)
        detail = report_primary_context();
    else
        report_text("Detalle: las dos clases no confirman el inicio observado en v0.25.\n");
    if (read_roster_header(&after) || !same_catalog(&h, &after) ||
        actor_in_slot(ACTOR_SLOT_A, LEON_CLASS) != leon)
        return "Lectura parcial: cambio de jugador o sala";
    report_text("Coincidencias estaticas; sin traza de ejecucion ni comprobacion del valor almacenado.\n");
    if (detail) return "Detalle del jugador listo para analizar";
    if (!leon_ok) return "Hito de Leon sin confirmar; revisar informe";
    if (!windows) return "Sin ventanas legibles; revisar informe";
    if (signs) return "Hay indicios de acceso de escritura a la referencia principal";
    return "Sin indicio de escritura a A en las formas leidas";
}

/* La posicion de la operacion que construye una entidad es una hipotesis.
   Solo se leen dos entradas del gestor real de la sala; no se invocan. */
enum { METHOD_SLOTS = 12, METHOD_LIMIT = 3072, METHOD_STEP = 512, METHOD_PREFIX = 384 };

static int actor_manager_name(uintptr_t type)
{
    static const char expected[] = "6cEmMgr";
    static char name[sizeof(expected)];
    if (!read_type_label(type, name, sizeof(name))) return 0;
    for (size_t i = 0; i < sizeof(name); ++i)
        if (name[i] != expected[i]) return 0;
    return 1;
}

static const char *known_scene_type(uintptr_t table)
{
    static const struct { uintptr_t address; const char *label; } types[] = {
        {LEON_CLASS, "Leon"}, {ASH_CLASS, "Ashley"}, {KRAUSER_CLASS, "Krauser"},
        {0x400000u + 9577464u, "puerta"}, {0x400000u + 9577296u, "caja"},
        {0x400000u + 9578672u, "antorcha"}, {0x400000u + 9579056u, "ventana"}
    };
    for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]); ++i)
        if (table == types[i].address || table == types[i].address - 16u) return types[i].label;
    return NULL;
}

static size_t method_span(uintptr_t start, const uintptr_t *methods, unsigned count)
{
    size_t span = 0;
    for (unsigned i = 0; i < game.count; ++i) {
        const Segment *s = &game.seg[i];
        if ((s->prot & 5) == 5 && start >= s->address && start - s->address < s->size) {
            span = s->size - (start - s->address);
            break;
        }
    }
    if (span > METHOD_LIMIT) span = METHOD_LIMIT;
    for (unsigned i = 0; i < count; ++i)
        if (methods[i] > start && methods[i] - start < span) span = methods[i] - start;
    return span;
}

static int inspect_method(unsigned index, const uintptr_t *methods, unsigned count)
{
    uintptr_t start = methods[index];
    size_t span = method_span(start, methods, count);
    unsigned copies = 0, matches = 0, details = 0;
    report_count("Entrada candidata: ", index);
    report_count("Inicio relativo al ejecutable: ", (unsigned)(start - 0x400000u));
    report_count("Limite de lectura en bytes: ", (unsigned)span);
    for (size_t off = 0; off < span; off += METHOD_STEP) {
        if (should_stop()) return 0;
        size_t remaining = span - off;
        size_t step = remaining < METHOD_STEP ? remaining : METHOD_STEP;
        size_t n = remaining < METHOD_STEP + 6u ? remaining : METHOD_STEP + 6u;
        if (!same_text_copy(start + off, n)) {
            report_count(" Sin copia estable en el desplazamiento: ", (unsigned)off);
            continue;
        }
        copies += (unsigned)step;
        if (off == 0) report_code_rows(primary_bytes, n < METHOD_PREFIX ? n : METHOD_PREFIX, 0);
        for (size_t j = 0; j < step; ++j) {
            const uint8_t *p = primary_bytes + j;
            uintptr_t pc = start + off + j, target;
            const char *label;
            if (j + 5 <= n && (p[0] == 0xe8 || p[0] == 0xe9)) {
                target = (uintptr_t)((int64_t)pc + 5 + relative_word(p + 1));
                if (target > LEON_CLASS_SITE || LEON_CLASS_SITE - target > 48) continue;
                label = "destino_cerca_del_hito_Leon";
            } else if (j + 7 <= n && (p[0] == 0x48 || p[0] == 0x4c) &&
                       p[1] == 0x8d && (p[2] & 0xc7u) == 5) {
                target = (uintptr_t)((int64_t)pc + 7 + relative_word(p + 3));
                label = known_scene_type(target);
                if (!label) continue;
            } else continue;
            ++matches;
            if (matches > 24) continue;
            report_text(" patron="); report_text(label);
            report_text(" byte="); report_uint((unsigned)(off + j));
            report_text(" destino_rel="); report_uint((unsigned)(target - 0x400000u)); report_text("\n");
            if (off + j >= METHOD_PREFIX && details < 2) {
                size_t from = j < 16 ? 0 : j - 16;
                size_t len = n - from < 48 ? n - from : 48;
                report_code_rows(primary_bytes + from, len, (unsigned)(off + from));
                ++details;
            }
        }
    }
    report_count(" Bytes de inicio cubiertos: ", copies);
    report_count(" Coincidencias de patrones: ", matches);
    return span && copies == span;
}

/* Direcciones y limites del TXT de la v0.27 para CUSA04885 01.01. */
enum {
    ROOM_METHOD = 0x493b20, SYSTEM_SLOT = 0xe9aa88, SELECTOR_FIELD = 0x502c,
    ALT_SLOT = 0xea5b30, ROUTE_BEGIN = 0x585, ROUTE_END = 0x634,
    LEON_TRANSFER = 1575, LEON_DEST = LEON_CLASS_SITE - 15
};

static int read_room_selector(uintptr_t *system, uint8_t *value)
{
    return table_bytes_in_game(SYSTEM_SLOT, sizeof(*system)) &&
           snapshot(SYSTEM_SLOT, system, sizeof(*system)) &&
           *system >= 0x400000u && *system < 0x80000000000ULL - SELECTOR_FIELD &&
           (*system & 7u) == 0 && snapshot(*system + SELECTOR_FIELD, value, sizeof(*value));
}

static int report_room_selector(void)
{
    /* Bloque del tipo cero en +61, incluidos ambos destinos de la decision. */
    static const uint8_t expected[] = {
        0x48,0x8d,0x05,0x24,0x6f,0xa0,0x00, 0x48,0x8b,0x00,
        0x0f,0xb6,0x80,0x2c,0x50,0x00,0x00, 0x8d,0x48,0xfe, 0x83,0xf9,0x04,
        0x0f,0x83,0xb0,0x05,0x00,0x00, 0x48,0x8d,0x05,0xaf,0x1f,0xa1,0x00,
        0xe9,0xdd,0x00,0x00,0x00
    };
    if (!same_text_copy(ROOM_METHOD + 61, sizeof(expected))) {
        report_text("Bloque del selector ilegible.\n"); return 0;
    }
    for (size_t i = 0; i < sizeof(expected); ++i) {
        if (primary_bytes[i] != expected[i]) {
            report_text("El bloque del selector difiere del TXT anterior.\n"); return 0;
        }
    }
    uintptr_t system_a, system_b;
    uint8_t a, b;
    if (!read_room_selector(&system_a, &a)) {
        report_text("Primera lectura del selector incompleta.\n"); return 0;
    }
    report_count("Selector en partida, primera lectura = ", a);
    if (wait_us(50000) != 0 || should_stop() || !read_room_selector(&system_b, &b)) {
        report_text("Segunda lectura del selector incompleta.\n"); return 0;
    }
    report_count("Selector en partida, segunda lectura = ", b);
    if (a != b || system_a != system_b) {
        report_text("El valor o su origen cambio entre las dos lecturas.\n"); return 0;
    }
    if (a < 2 || a > 5) {
        report_text("Con ese valor, el tipo cero saltaria al byte 1546.\n"); return 1;
    }
    report_text("Con ese valor, el tipo cero seguiria el camino indirecto.\n");
    uintptr_t target, check;
    if (!table_bytes_in_game(ALT_SLOT, sizeof(target)) ||
        !snapshot(ALT_SLOT, &target, sizeof(target)) || !same_text_copy(target, 48) ||
        !snapshot(ALT_SLOT, &check, sizeof(check)) || target != check) {
        report_text("Destino indirecto sin confirmar.\n"); return 0;
    }
    report_count("Destino indirecto relativo al ejecutable = ", (unsigned)(target - 0x400000u));
    report_code_rows(primary_bytes, 48, 0);
    return 1;
}

static int report_leon_route(size_t span)
{
    enum { DEST_BYTES = 128 };
    if (span < ROUTE_END) { report_text("Tramo fuera de los limites de la entrada.\n"); return 0; }
    int selection_ok = report_room_selector();
    if (should_stop() || !same_text_copy(ROOM_METHOD + ROUTE_BEGIN, ROUTE_END - ROUTE_BEGIN)) {
        report_text("Tramo cercano a Leon ilegible o cambiante.\n"); return 0;
    }
    report_text("Tramo final, posiciones desde la entrada 7\n");
    report_code_rows(primary_bytes, ROUTE_END - ROUTE_BEGIN, ROUTE_BEGIN);
    const uint8_t *p = primary_bytes + (LEON_TRANSFER - ROUTE_BEGIN);
    if ((p[0] != 0xe8 && p[0] != 0xe9) ||
        ROOM_METHOD + LEON_TRANSFER + 5 + relative_word(p + 1) != LEON_DEST) {
        report_text("El patron de destino del byte 1575 difiere del TXT anterior.\n"); return 0;
    }
    report_text(p[0] == 0xe8 ? "Patron en 1575 = E8\n" : "Patron en 1575 = E9\n");
    if (!same_text_copy(LEON_DEST, DEST_BYTES)) {
        report_text("Comienzo del destino ilegible o cambiante.\n"); return 0;
    }
    report_count("Destino relativo al ejecutable = ", LEON_DEST - 0x400000u);
    report_text("Comienzo del destino, posiciones desde el byte cero\n");
    report_code_rows(primary_bytes, DEST_BYTES, 0);
    return selection_ok;
}

static const char *inspect_actor_manager(void)
{
    const char *error = begin_player_read();
    if (error) return error;
    ModelCatalog h, end;
    if (leon_slot != ACTOR_SLOT_A || read_roster_header(&h) || actor_table_index(&h, leon) != 0 ||
        !actor_manager_name(h.type)) return "Gestor o jugador principal sin confirmar";
    uintptr_t previous_call;
    if (!class_landmark("Hito Leon", LEON_CLASS_SITE, LEON_CLASS, &previous_call) ||
        previous_call != HISTORIC_PLAYER_INIT) return "Referencia de clase de Leon sin confirmar";

    static uintptr_t methods[METHOD_SLOTS], check[METHOD_SLOTS];
    if (!table_bytes_in_game(h.type, sizeof(methods)) || !snapshot(h.type, methods, sizeof(methods)))
        return "Tabla de metodos ilegible";
    unsigned count = 0, attempted = 0, complete = 0;
    while (count < METHOD_SLOTS && game_text(methods[count], 1)) {
        report_text("entrada="); report_uint(count);
        report_text(" inicio_rel="); report_uint((unsigned)(methods[count] - 0x400000u)); report_text("\n");
        ++count;
    }
    for (unsigned i = 6; i < count && i <= 7; ++i) {
        if (i == 7 && methods[i] == methods[6]) { report_text("6 y 7 comparten destino.\n"); continue; }
        ++attempted;
        complete += (unsigned)inspect_method(i, methods, count);
    }
    int route_ok = 0;
    if (count > 7 && methods[7] == ROOM_METHOD && !should_stop())
        route_ok = report_leon_route(method_span(ROOM_METHOD, methods, count));
    else
        report_text("Entrada 7 de la captura anterior sin confirmar.\n");
    if (read_roster_header(&end) || !same_catalog(&h, &end) || actor_in_slot(ACTOR_SLOT_A, LEON_CLASS) != leon ||
        !snapshot(h.type, check, sizeof(check))) return "Captura parcial: cambio de sala o gestor";
    for (unsigned i = 0; i < METHOD_SLOTS; ++i)
        if (methods[i] != check[i]) return "Captura parcial: la tabla cambio";
    if (!attempted) return "Sin entradas candidatas en la tabla comprobada";
    if (complete != attempted || !route_ok) return "Lectura parcial de la ruta de Leon";
    return "Lista la lectura de la ruta de Leon";
}

/* Rastreo acotado de la entrada 7. Todo el texto se copia como datos. */
enum { REQ_BLOCK = 32768, REQ_LOOK = 192, REQ_LIMIT = 16 * 1024 * 1024 };
enum { MAX_REFS = 1024, MAX_TARGETS = 192, MAX_EXAMPLES = 5, LOOK_NEAR = 448 };
enum SlotOrigin { PAIR_IN_TEXT, BY_MANAGER, IN_TARGET, ORIGINS };
typedef struct { uintptr_t site, source; } SlotAnchor;
typedef struct {
    uintptr_t site, start, source;
    unsigned score, distance, paired;
} SlotExample;
static uint8_t request_bytes[REQ_BLOCK + REQ_LOOK];
static uintptr_t manager_refs[MAX_REFS];
static SlotAnchor manager_targets[MAX_TARGETS];
static SlotExample examples[ORIGINS][MAX_EXAMPLES];
static unsigned refs, targets, used[ORIGINS], seen[ORIGINS], lost_refs, lost_targets, gaps;

static int has_room_mask(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i + 1 < n; ++i)
        if (p[i] == 0x01 && p[i+1] == 0x06) return 1;
    return 0;
}

/* FF /2 con desplazamiento corto, o MOV de la entrada seguido del patron
   CALL al mismo registro. Una coincidencia requiere revisar las instrucciones. */
static int slot_form(const uint8_t *p, size_t n, uint8_t offset)
{
    if (n < 3) return 0;
    if (p[0] == 0xff && (p[1] & 0xf8) == 0x50 && (p[1] & 7) != 4 && p[2] == offset) return 1;
    if (n < 6 || (p[0] & 0xf8) != 0x48 || p[1] != 0x8b ||
        (p[2] & 0xc0) != 0x40 || (p[2] & 7) == 4 || p[3] != offset) return 0;
    unsigned reg = ((p[2] >> 3) & 7u) + ((p[0] & 4u) ? 8u : 0u);
    size_t end = n < 24 ? n : 24;
    for (size_t j = 4; j + 1 < end; ++j) {
        if (p[j] == 0xff && p[j+1] == (0xd0u | (reg & 7u))) {
            int extended = (p[j-1] & 0xf0) == 0x40 && (p[j-1] & 1);
            if ((reg >= 8) == extended) return 1;
        }
    }
    return 0;
}

static void keep_example(enum SlotOrigin kind, SlotExample example)
{
    ++seen[kind];
    SlotExample *list = examples[kind];
    unsigned n = used[kind], at = 0;
    while (at < n && list[at].site != example.site) ++at;
    if (at < n && list[at].score >= example.score) return;
    if (at == n) {
        if (n == MAX_EXAMPLES) {
            if (list[n-1].score >= example.score) return;
            at = n-1;
        } else ++used[kind];
    }
    while (at && list[at-1].score < example.score) { list[at] = list[at-1]; --at; }
    list[at] = example;
}

static void record_target(uintptr_t pc, uintptr_t target)
{
    for (unsigned j = 0; j < targets; ++j)
        if (manager_targets[j].site == target) return;
    if (targets == MAX_TARGETS) { ++lost_targets; return; }
    manager_targets[targets++] = (SlotAnchor){target, pc};
}

static uintptr_t request_target(uintptr_t pc, const uint8_t *p, size_t n, int *zero)
{
    for (size_t i = 7; i < n;) {
        unsigned rex = 0;
        if ((p[i] & 0xf0) == 0x40) rex = p[i++];
        if (i == n) break;
        unsigned op = p[i++];
        if (op == 0xe8 && !rex && n - i >= 4) {
            uintptr_t target = (uintptr_t)((int64_t)(pc + i + 4) + relative_word(p + i));
            return game_text(target, 1) ? target : 0;
        }
        if (op >= 0xb8 && op <= 0xbf && !(rex & 8) && n - i >= 4) {
            unsigned dst = (op - 0xb8) + ((rex & 1) ? 8u : 0u);
            if (dst == 7) break;
            if ((dst == 6 || dst == 2) && relative_word(p + i) == 0) *zero = 1;
            i += 4;
            continue;
        }
        if (i == n || (p[i] & 0xc0) != 0xc0 ||
            (op != 0x31 && op != 0x33 && op != 0x89 && op != 0x8b)) break;
        unsigned m = p[i++];
        unsigned reg = ((m >> 3) & 7) + ((rex & 4) ? 8u : 0u);
        unsigned rm = (m & 7) + ((rex & 1) ? 8u : 0u);
        unsigned dst = op == 0x31 || op == 0x89 ? rm : reg;
        if (dst == 7) break;
        if ((op == 0x31 || op == 0x33) && reg == rm && (dst == 2 || dst == 6)) *zero = 1;
    }
    return 0;
}

static int manager_ref_at(uintptr_t pc, const uint8_t *p)
{
    return (p[0] == 0x48 || p[0] == 0x4c) && p[1] == 0x8d && (p[2] & 0xc7) == 5 &&
           (int64_t)(pc+7) + relative_word(p+3) == (int64_t)EM_HEADER;
}

static void collect_slot_sites(uintptr_t start, size_t step, size_t n)
{
    for (size_t i = 0; i < step; ++i) {
        const uint8_t *p = request_bytes + i;
        size_t left = n-i;
        uintptr_t pc = start+i;
        if (left >= 7 && manager_ref_at(pc, p)) {
            if (refs < MAX_REFS) manager_refs[refs++] = pc; else ++lost_refs;
            if (p[0] == 0x48 && p[2] == 0x3d) {
                int zero = 0;
                uintptr_t t = request_target(pc, p, left < 48 ? left : 48, &zero);
                if (t) record_target(pc, t);
            }
        }
        if (!slot_form(p, left, 0x20)) continue;
        size_t end = left < REQ_LOOK ? left : REQ_LOOK;
        for (size_t j = 3; j + 3 <= end; ++j) {
            if (!slot_form(p+j, end-j, 0x38)) continue;
            size_t back = i < 128 ? i : 128;
            unsigned score = (unsigned)(REQ_LOOK-j);
            if (has_room_mask(p-back, back+j)) score += 500;
            SlotExample e = {pc+j, pc, 0, score, (unsigned)j, 1};
            keep_example(PAIR_IN_TEXT, e);
            break;
        }
    }
}

static void inspect_slot_window(enum SlotOrigin kind, uintptr_t start, uintptr_t source)
{
    if (kind == IN_TARGET) {
        int zero = 0;
        if (!same_text_copy(source,48) || !manager_ref_at(source,primary_bytes) ||
            primary_bytes[0] != 0x48 || primary_bytes[2] != 0x3d ||
            request_target(source,primary_bytes,48,&zero) != start) { ++gaps; return; }
    }
    if (!same_text_copy(start, LOOK_NEAR) ||
        (kind == BY_MANAGER && !manager_ref_at(start,primary_bytes))) { ++gaps; return; }
    size_t last_clear = LOOK_NEAR;
    for (size_t i = 0; i + 3 <= LOOK_NEAR; ++i) {
        const uint8_t *p = primary_bytes+i;
        if (slot_form(p, LOOK_NEAR-i, 0x20)) last_clear = i;
        if (!slot_form(p, LOOK_NEAR-i, 0x38)) continue;
        unsigned paired = last_clear < i && i-last_clear < REQ_LOOK;
        unsigned mask = (unsigned)has_room_mask(primary_bytes, i);
        unsigned score = 1000u * paired + 500u * mask + (unsigned)(LOOK_NEAR-i);
        keep_example(kind, (SlotExample){start+i,start,source,score,(unsigned)i,paired});
    }
}

/* Los comienzos y el sitio de la coincidencia quedan identificados en el TXT.
   Las ventanas largas dan contexto para distinguir una reserva de una baja. */
static int report_slot_examples(void)
{
    static const char *const label[] = {
        "Dos entradas cercanas en el texto (gestor por verificar)",
        "Ventana desde una referencia al gestor", "Ventana desde un destino que recibe el gestor"
    };
    unsigned printed = 0;
    for (unsigned k = 0; k < ORIGINS; ++k) {
        report_text(label[k]); report_count(" | coincidencias antes de agrupar = ", seen[k]);
        for (unsigned i = 0; i < used[k]; ++i) {
            const SlotExample *e = &examples[k][i];
            size_t before = k == PAIR_IN_TEXT && game_text(e->start-128, 128) ? 128 : 0;
            uintptr_t first = e->start-before;
            size_t n = k == PAIR_IN_TEXT ? before+e->distance+64 : LOOK_NEAR;
            if (!same_text_copy(first,n) || !slot_form(primary_bytes+(e->site-first),
                    n-(size_t)(e->site-first),0x38) ||
                (k == PAIR_IN_TEXT && !slot_form(primary_bytes+before,n-before,0x20))) {
                ++gaps; report_text(" Ejemplo sin reconfirmar.\n"); continue;
            }
            report_count(" Inicio relativo = ", (unsigned)(first-0x400000u));
            report_count(" Coincidencia dentro de la ventana = ", (unsigned)(e->site-first));
            if (e->source) report_count(" Referencia al gestor relativa = ", (unsigned)(e->source-0x400000u));
            report_count(" Con indicio de entrada +32 anterior = ", e->paired);
            report_count(" Bytes 01 06 antes de la coincidencia = ",
                        (unsigned)has_room_mask(primary_bytes,(size_t)(e->site-first)));
            report_code_rows(primary_bytes,n,0);
            ++printed;
        }
    }
    return (int)printed;
}

static const char *inspect_manager_requests(void)
{
    const char *error = begin_player_read();
    if (error) return error;
    ModelCatalog h, end;
    uintptr_t method, check;
    if (leon_slot != ACTOR_SLOT_A || read_roster_header(&h) || actor_table_index(&h, leon) != 0 ||
        !actor_manager_name(h.type) || !table_bytes_in_game(h.type, 8*sizeof(method)) ||
        !snapshot(h.type+7*sizeof(method), &method,sizeof(method)) || method != ROOM_METHOD)
        return "Gestor o Leon de la plaza cero sin confirmar";
    refs = targets = lost_refs = lost_targets = gaps = 0;
    for (unsigned k = 0; k < ORIGINS; ++k) used[k] = seen[k] = 0;
    size_t attempted = 0, read = 0;
    int capped = 0;
    for (unsigned s = 0; s < game.count; ++s) {
        const Segment *seg = &game.seg[s];
        if ((seg->prot & 5) != 5) continue;
        size_t limit = seg->size;
        if (limit > REQ_LIMIT-attempted) { limit = REQ_LIMIT-attempted; capped = 1; }
        for (size_t off = 0; off < limit;) {
            if (should_stop()) return "Lectura interrumpida";
            size_t remaining = limit-off;
            size_t step = remaining < REQ_BLOCK ? remaining : REQ_BLOCK;
            size_t n = remaining < sizeof(request_bytes) ? remaining : sizeof(request_bytes);
            if (snapshot(seg->address+off,request_bytes,n)) {
                collect_slot_sites(seg->address+off,step,n);
                read += step;
            }
            off += step;
            if (off % (8*REQ_BLOCK) == 0 && wait_us(1000) != 0) return "Lectura interrumpida";
        }
        attempted += limit;
    }
    report_count("Bytes previstos = ", (unsigned)attempted);
    report_count("Bytes leidos = ", (unsigned)read);
    if (capped) report_text("Limite de texto alcanzado.\n");
    report_count("Referencias conservadas = ",refs);
    report_count("Destinos directos distintos conservados = ",targets);
    for (unsigned i = 0; i < targets; ++i) {
        if (should_stop()) return "Lectura interrumpida";
        report_count(" Destino relativo = ", (unsigned)(manager_targets[i].site-0x400000u));
        inspect_slot_window(IN_TARGET,manager_targets[i].site,manager_targets[i].source);
    }
    for (unsigned i = 0; i < refs; ++i) {
        if (should_stop()) return "Lectura interrumpida";
        inspect_slot_window(BY_MANAGER,manager_refs[i],manager_refs[i]);
        if (i % 64 == 63 && wait_us(1000) != 0) return "Lectura interrumpida";
    }
    int details = report_slot_examples();
    if (!used[BY_MANAGER] && !used[IN_TARGET]) {
        unsigned extra = 0;
        for (unsigned i = 0; i < targets && extra < 3; ++i) {
            uintptr_t t = manager_targets[i].site;
            /* Los cuatro destinos ya leidos y explicados en la v0.29. */
            if (t == 0x4945a0 || t == 0x4944e0 || t == 0x494620 || t == 0x494260) continue;
            int ignored = 0;
            uintptr_t source = manager_targets[i].source;
            if (!same_text_copy(source,48) || !manager_ref_at(source,primary_bytes) ||
                primary_bytes[0] != 0x48 || primary_bytes[2] != 0x3d ||
                request_target(source,primary_bytes,48,&ignored) != t || !same_text_copy(t,320)) {
                ++gaps; continue;
            }
            report_count(" Otro destino directo para revisar, relativo = ", (unsigned)(t-0x400000u));
            report_code_rows(primary_bytes,320,0);
            ++extra;
        }
    }
    report_count("Referencias omitidas por limite = ",lost_refs);
    report_count("Destinos omitidos por limite (ocurrencias) = ",lost_targets);
    report_count("Ventanas ilegibles o distintas = ",gaps);
    if (read_roster_header(&end) || !same_catalog(&h,&end) ||
        actor_in_slot(ACTOR_SLOT_A,LEON_CLASS) != leon ||
        !snapshot(h.type+7*sizeof(method),&check,sizeof(check)) || check != method)
        return "Lectura parcial por cambio de sala o protagonista";
    if (gaps || lost_refs || lost_targets || !attempted || read != attempted || capped)
        return "Lectura parcial de los usos de la tabla";
    return details ? "Lista la lectura de los usos de la tabla" : "Sin coincidencias en las formas buscadas";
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
    unsigned previous_vertical = 0, previous_horizontal = 0;
    int model_combo_was_down = 0;
    int left_centered = 0;
    while (!should_stop()) {
        if (handle < 0) {
            if (!ready) ready = load_services();
            if (ready) handle = open_guest(&owned);
            if (handle < 0) {
                wait_us(250000);
                continue;
            }
            NotifyStatic(TEX_ICON_SYSTEM, "v0.30 - Con Leon en pantalla: pulsa izquierda en la cruceta del mando 2");
        }
        if (pad_read(handle, pad_state) != 0) {
            if (temp_fd >= 0) finish_turn("Giro detenido: mando 2 desconectado");
            if (owned) pad_close(handle);
            handle = -1;
            previous_vertical = 0;
            previous_horizontal = 0;
            owned = 0;
            armed = 0;
            left_centered = 0;
            wait_us(250000);
            continue;
        }

        const unsigned char *state = (const unsigned char *)pad_state;
        const int rx = state[6];
        const int ry = state[7];
        const unsigned vertical = state[0] & 0x50u;
        const int right = (state[0] & 0xf0u) == 0x20u;
        const int left = (state[0] & 0xf0u) == 0x80u;
        const int right_tap = right && !(previous_horizontal & 0x20u);
        const int left_tap = left && !(previous_horizontal & 0x80u);
        previous_horizontal = state[0] & 0xa0u;
        const int up = vertical == 0x10u;
        const int down = vertical == 0x40u;
        const int vertical_tap = (previous_vertical & vertical) == 0;
        previous_vertical = vertical;
        const int r3 = (state[0] & 0x04) != 0;
        const unsigned shoulders = state[1] & 0x0cu;
        const int l3 = (state[0] & 0x02u) != 0;
        const int model_combo = l3 && !r3 && shoulders != 0;
        if (!l3) model_combo_was_down = 0;
        const int request_model = model_combo && !model_combo_was_down;
        const float radians = stick_turn(rx);
        const int lx = state[4];
        const int ly = state[5];
        const SlideDirection slide = slide_direction(state);
        const int slide_requested = left_centered && slide;
        const int trace_requested = left_centered && lx >= 208 && ly >= 80 && ly <= 176;
        if (lx >= 96 && lx <= 160 && ly >= 96 && ly <= 160) left_centered = 1;
        else if (trace_requested || slide_requested) left_centered = 0;
        const int load_combo = r3 && !l3 && shoulders == 0x0cu;
        const int request_load = load_combo && !r3_was_down;
        const int single = !load_combo && r3 && !r3_was_down && radians == 0.0f && temp_fd < 0;
        r3_was_down = r3;
        if ((state[4] | state[5] | rx | ry) == 0) {
            if (temp_fd >= 0) finish_turn("Giro detenido: mando sin datos");
            armed = 0;
            left_centered = 0;
        } else if (!armed) {
            if (!r3 && radians == 0.0f && ry >= 96 && ry <= 160) armed = 1;
        } else if ((up || down || right || left) && !r3 && !l3 && !shoulders && radians == 0.0f &&
                   lx >= 96 && lx <= 160 && ly >= 96 && ly <= 160 && ry >= 96 && ry <= 160) {
            if (temp_fd >= 0) finish_turn("Giro terminado");
            if (left_tap) {
                start_report("Uso de la tabla para elegir una plaza");
                const char *result = inspect_manager_requests();
                finish_report(result, REQUEST_REPORT, REQUEST_REPORT ".part");
            } else if (right_tap) {
                start_report("Referencia del jugador principal");
                const char *result = inspect_primary_registration();
                finish_report(result, PRIMARY_REPORT, PRIMARY_REPORT ".part");
            } else if (vertical_tap && down) {
                start_report("Actividad de las plazas durante la carga");
                const char *result = trace_actor_roster();
                finish_report(result, ROSTER_REPORT, ROSTER_REPORT ".part");
            } else if (vertical_tap && up) {
                start_report("Dos cuerpos en historia");
                const char *result = compare_actor_tables();
                finish_report(result, TABLE_REPORT, TABLE_REPORT ".part");
            }
            left_centered = 0;
        } else if (load_combo) {
            if (temp_fd >= 0) finish_turn("Giro terminado");
            if (request_load) {
                start_report("Carga de Leon en historia");
                const char *result = trace_leon_load();
                finish_report(result, LOAD_REPORT, LOAD_REPORT ".part");
            }
            armed = 0;
            left_centered = 0;
        } else if (model_combo) {
            if (temp_fd >= 0) finish_turn("Giro terminado");
            if (request_model && shoulders == 0x0cu) {
                model_combo_was_down = 1;
                start_report("Comparacion de modelos en historia");
                const char *result = campaign_models();
                finish_report(result, CAMPAIGN_REPORT, CAMPAIGN_REPORT ".part");
            } else if (request_model) {
                model_combo_was_down = 1;
                const int krauser = shoulders == 0x08u;
                start_report("Modelo del jugador");
                report_text(krauser ? "Etiqueta manual: Krauser (R1 + L3)\n"
                                   : "Etiqueta manual: Leon (L1 + L3)\n");
                const char *result = record_model(krauser);
                finish_report(result, krauser ? KRAUSER_REPORT : LEON_REPORT,
                              krauser ? KRAUSER_REPORT ".part" : LEON_REPORT ".part");
            }
            armed = 0;
            left_centered = 0;
        } else if (slide_requested && temp_fd < 0) {
            start_report("Campana");
            const char *result = slide_ashley(handle, slide);
            finish_report(result, SLIDE_REPORT, SLIDE_REPORT ".part");
            armed = 0;
        } else if (trace_requested && !r3 && radians == 0.0f && temp_fd < 0 &&
                   (state[1] & 0x08u) == 0 &&
                   (state[1] & 0x04u) != 0) { /* L1 = 0x0400 */
            start_report("Campana");
            const char *result = try_candidate_step();
            finish_report(result, STEP_REPORT, STEP_REPORT ".part");
            armed = 0;
        } else if (trace_requested && !r3 && radians == 0.0f && temp_fd < 0 &&
                   (state[1] & 0x0cu) == 0) {
            start_report("Campana");
            report_text("Marcha natural de Ashley, solo lectura.\n");
            const char *outcome = trace_walk();
            if (captured == TRACE_SAMPLES) {
                finish_report(outcome, REPORT, REPORT ".part");
            } else {
                report_text("Destino: re4coop_v030_parcial.txt\n");
                finish_report(outcome, PARTIAL_REPORT, PARTIAL_REPORT ".part");
            }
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
    NotifyStatic(TEX_ICON_SYSTEM, "RE4COOP v0.30 - cargado");
    void *thread = NULL;
    if (start_thread(&thread, NULL, check_guest, NULL, "re4coop_pad") != 0)
        NotifyStatic(TEX_ICON_SYSTEM, "v0.30 - No se pudo iniciar la lectura");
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
