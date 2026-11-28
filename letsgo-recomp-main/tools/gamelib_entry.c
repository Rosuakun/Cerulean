// Entry of the game code library (runtime/gamelib.h), compiled into it with the generated code: the function
// tables, found by name when the app loads the library. Everything else in it stays hidden.
#include "gamelib.h"

#define MOD(n) extern const uint64_t n##_fn_addrs[], n##_fn_count; extern const GuestFn n##_fn_ptrs[];
MOD(main) MOD(sdk) MOD(subsdk0) MOD(subsdk1)
#undef MOD
#define TAB(n) {#n, n##_fn_addrs, n##_fn_ptrs, &n##_fn_count}

GAMELIB_EXPORT const GameLibTables *lasgame_tables(void) {
    static const GameLibTables t = {GAMELIB_ABI, GAMELIB_ID, 4, {TAB(main), TAB(sdk), TAB(subsdk0), TAB(subsdk1)}};
    return &t;
}

#ifdef GAMELIB_NSO_IDS
GAMELIB_EXPORT const uint8_t (*lasgame_nso_ids(void))[32] {
    static const uint8_t ids[GAMELIB_MAX_MODULES][32] = GAMELIB_NSO_IDS;
    return ids;
}
#endif
