#include <stddef.h>
#include <stdint.h>
#include "plugin_common.h"

attr_public const char *g_pluginName = "re4coop";
attr_public const char *g_pluginDesc = "RE4 coop - entrada independiente del invitado";
attr_public const char *g_pluginAuth = "re4coop";
attr_public uint32_t g_pluginVersion = 0x00000002;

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

static void *check_guest(void *arg)
{
    (void)arg;
    int ready = 0;
    int owned = 0;
    int handle = -1;
    int released = 0;
    int prompted = 0;
    const char *result = "v0.02 - No encontre el mando del invitado";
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
                result = "v0.02 - Se perdio la lectura del mando 2";
            } else {
                const uint32_t r3 = 0x04;
                if (!prompted) {
                    NotifyStatic(TEX_ICON_SYSTEM, "v0.02 - En campana pulsa R3 en el mando 2");
                    prompted = 1;
                }
                if (((uint32_t)pad_state[0] & r3) == 0)
                    released = 1;
                else if (released) {
                    result = "v0.02 - Mando 2 confirmado";
                    break;
                }
                result = "v0.02 - Tiempo terminado sin recibir R3";
            }
        }
        wait_us(50000);
    }
    if (owned && handle >= 0)
        pad_close(handle);
    if (!should_stop())
        NotifyStatic(TEX_ICON_SYSTEM, ready ? result : "v0.02 - Servicios de mando no disponibles");
    return NULL;
}

int32_t attr_public plugin_load(int32_t argc, const char *argv[])
{
    (void)argc;
    (void)argv;
    if (worker != NULL)
        return 0;
    __atomic_store_n(&stopping, 0, __ATOMIC_RELEASE);
    NotifyStatic(TEX_ICON_SYSTEM, "RE4COOP v0.02 - cargado");
    void *thread = NULL;
    if (start_thread(&thread, NULL, check_guest, NULL, "re4coop_pad") != 0)
        NotifyStatic(TEX_ICON_SYSTEM, "v0.02 - No se pudo iniciar la lectura");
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
