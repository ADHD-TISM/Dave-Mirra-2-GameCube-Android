/* Where the recompiled game code's tables come from. PC: linked into the program.
   Android: the game code is a separate libgame.so (made on the player's PC from their own
   disc, never published); it is loaded here and its tables are looked up by name. */
#include "rt.h"

GameTables game;

#ifdef __ANDROID__
#include <dlfcn.h>
const char *game_lib_path;
const char *game_link(void) {
    void *h = dlopen(game_lib_path, RTLD_NOW | RTLD_GLOBAL);
    if (!h) return dlerror();
    const unsigned *count = dlsym(h, "ppc_func_count");
    game.addr = dlsym(h, "ppc_func_addr");
    game.ptr = dlsym(h, "ppc_func_ptr");
    const unsigned *size = dlsym(h, "ppc_dol_size");
    const unsigned long long *fnv = dlsym(h, "ppc_dol_fnv");
    if (!count || !game.addr || !game.ptr || !size || !fnv) return "libgame.so is missing its tables";
    game.count = *count; game.dol_size = *size; game.dol_fnv = *fnv;
    return NULL;
}
#else
extern const unsigned ppc_func_count, ppc_dol_size;
extern const unsigned ppc_func_addr[];
extern const ppcfn ppc_func_ptr[];
extern const unsigned long long ppc_dol_fnv;
const char *game_link(void) {
    game.count = ppc_func_count; game.addr = ppc_func_addr; game.ptr = ppc_func_ptr;
    game.dol_size = ppc_dol_size; game.dol_fnv = ppc_dol_fnv;
    return NULL;
}
#endif
