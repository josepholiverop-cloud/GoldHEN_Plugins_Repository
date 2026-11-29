#include <stdint.h>
#include "plugin_common.h"

attr_public const char *g_pluginName = "re4coop";
attr_public const char *g_pluginDesc = "RE4 coop - prueba de carga";
attr_public const char *g_pluginAuth = "re4coop";
attr_public uint32_t g_pluginVersion = 0x00000001;

int32_t attr_public plugin_load(int32_t argc, const char *argv[])
{
    static char mensaje[] = "RE4COOP NUEVO v0.01 - cargado";
    (void)argc;
    (void)argv;
    NotifyStatic(TEX_ICON_SYSTEM, mensaje);
    return 0;
}

int32_t attr_public plugin_unload(int32_t argc, const char *argv[])
{
    (void)argc;
    (void)argv;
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
