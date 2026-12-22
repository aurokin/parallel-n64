/* The default CPU engine, as a build's flags choose it (r4300/bjit/bjit.h).
 * Built once per flag set the core's Makefile gives a platform:
 * BJIT_NATIVE_BACKEND on x86-64 Linux and Windows, with NEW_DYNAREC on
 * AArch64 Linux, NEW_DYNAREC alone on Android arm64-v8a, neither on the rest
 * (i686, armv7). EXPECT_DEFAULT names the engine that build must default to.
 *
 * The frontend offers the CPU option's default value (core_options.h), and
 * config.c turns that value into the R4300Emulator mode the core runs. The
 * value must be the engine the build is meant to default to, and must come
 * out as R4300_EMUMODE_DEFAULT, which main.c uses when the frontend has no
 * value. Every value the option lists must still map to its own mode: saved
 * configs name engines by these values. */
#define M64P_CORE_PROTOTYPES 1
#include "api/config.h"
#include "api/m64p_config.h"
#include "core_options.h"
#include "r4300/bjit/bjit.h"
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

unsigned char rsp_conf[32];
const char* retro_get_system_directory(void) { return "."; }
void DebugMessage(int level, const char* fmt, ...) { (void)level; (void)fmt; }

static const char* selected;
static bool environment(unsigned command, void* data)
{
    struct retro_variable* var = data;
    assert(command == RETRO_ENVIRONMENT_GET_VARIABLE);
    assert(strcmp(var->key, "parallel-n64-cpucore") == 0);
    var->value = selected;
    return selected != NULL;
}
retro_environment_t environ_cb = environment;

static const struct { const char* name; int mode; } engines[] = {
    { "pure_interpreter", 0 },
    { "cached_interpreter", 1 },
    { "dynamic_recompiler", 2 },
    { "block_jit", R4300_EMUMODE_BLOCK_JIT },
};

static int mode_of(m64p_handle core, const char* value)
{
    selected = value;
    return ConfigGetParamInt(core, "R4300Emulator");
}

int main(void)
{
    const struct retro_core_option_v2_definition* option = core_option_definitions;
    const struct retro_core_option_value* value;
    int listed[sizeof(engines) / sizeof(engines[0])] = { 0 };
    m64p_handle core;
    size_t i;

    assert(ConfigInit(NULL, NULL) == M64ERR_SUCCESS);
    assert(ConfigOpenSection("Core", &core) == M64ERR_SUCCESS);
    assert(ConfigSetDefaultInt(core, "R4300Emulator", R4300_EMUMODE_DEFAULT, NULL) == M64ERR_SUCCESS);

    while (option->key && strcmp(option->key, "parallel-n64-cpucore"))
        ++option;
    assert(option->key);

    /* The frontend's default is the engine this build defaults to, and
     * runs as the mode the core falls back to without a frontend value. */
    assert(strcmp(option->default_value, EXPECT_DEFAULT) == 0);
    assert(mode_of(core, option->default_value) == R4300_EMUMODE_DEFAULT);
    assert(mode_of(core, NULL) == R4300_EMUMODE_DEFAULT);

    /* Each listed value keeps its mode. */
    for (value = option->values; value->value; ++value)
    {
        for (i = 0; i < sizeof(engines) / sizeof(engines[0]); i++)
            if (strcmp(value->value, engines[i].name) == 0)
                break;
        assert(i < sizeof(engines) / sizeof(engines[0]));
        assert(!listed[i]);
        listed[i] = 1;
        assert(mode_of(core, value->value) == engines[i].mode);
    }
    /* The block JIT and the interpreters are on every build; the dynamic
     * recompiler stays selectable wherever it is built. */
    assert(listed[0] && listed[1] && listed[3]);
#if defined(NEW_DYNAREC)
    assert(listed[2]);
    assert(r4300_emumode_available(2) == 2);
#else
    assert(!listed[2]);
    /* A config saved where there was a recompiler gets the default engine. */
    assert(r4300_emumode_available(mode_of(core, "dynamic_recompiler")) == R4300_EMUMODE_DEFAULT);
#endif
    for (i = 0; i < sizeof(engines) / sizeof(engines[0]); i++)
        if (listed[i])
            assert(r4300_emumode_available(engines[i].mode) == (unsigned)engines[i].mode);

    assert(ConfigShutdown() == M64ERR_SUCCESS);
    printf("cpu core default: %s\n", option->default_value);
    return 0;
}
