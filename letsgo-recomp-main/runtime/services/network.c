// Network services of a console that is offline (issue #1, from the second patch there): nifm (no internet) and ssl;
// bsd:u and ldn:u started here too and are now real (sockets.c, ldn.c). Before, sm handed the game a logging stub for them,
// which answers without the objects the game asks for (CreateGeneralService, CreateRequest...): the game used a null
// session and closed when opening local wireless, Mystery Gift or internet co-op. Now those screens open and wait;
// local wireless and the GO Park settings leave with B, the Mystery Gift / internet screens keep their spinner (the
// game polls RecvFrom with no timeout and no cancel there: nothing to download without Nintendo's servers).
// Command shapes as in switchbrew (nn::nifm IGeneralService / IRequest, nn::ldn, bsd).
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"

// An event the game can wait on, signalled already: nothing will ever happen, so a wait on it ends at once.
static uint32_t signalled_event(void) {
    uint32_t w, r;
    KEvent *ev = kernel_create_event_pair(&w, &r);
    pthread_mutex_lock(&g_klock);
    kernel_signal(ev);
    pthread_mutex_unlock(&g_klock);
    return r;
}

// ------------------------------------------------------------------ nifm:u
static void nifm_request(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = 1; resp_size(resp, 4); break;  // GetRequestState: free (done, not accepted)
    case 1: {  // GetResult: no internet connection (2110-0300); LARECOMP_NIFM_ERROR=<result> for experiments
        const char *e = getenv("LARECOMP_NIFM_ERROR");
        resp->result = e && *e ? (uint32_t)strtoul(e, NULL, 0) : MAKE_RESULT(110, 300);
        break;
    }
    case 2:  // GetSystemEventReadableHandles: two events
        resp->copy_handles[resp->ncopy++] = signalled_event();
        resp->copy_handles[resp->ncopy++] = signalled_event();
        break;
    case 4: break;  // Submit: done at once (GetRequestState)
    default: LOG("[nifm] IRequest cmd %u (ok)\n", req->cmd);
    }
}

static void nifm_general(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 1: memset(resp->data, 0, 4); resp_size(resp, 4); break;                               // GetClientId
    case 4: ipc_return_object(resp, service_new("IRequest", nifm_request, NULL)); break;      // CreateRequest
    case 18: memset(resp->data, 0, 4); resp_size(resp, 4); break;                              // GetInternetConnectionStatus
    default: LOG("[nifm] IGeneralService cmd %u (ok)\n", req->cmd);
    }
}

SERVICE("nifm:u", nifm_u) {
    (void)s;
    if (req->cmd == 5) ipc_return_object(resp, service_new("IGeneralService", nifm_general, NULL));  // CreateGeneralService
    else LOG("[nifm] nifm:u cmd %u (ok)\n", req->cmd);
}

// ------------------------------------------------------------------ ssl (no TLS)
static void ssl_context(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    LOG("[ssl] ISslContext cmd %u (ok, no TLS)\n", req->cmd);
    memset(resp->data, 0, 0x10);
    resp_size(resp, 0x10);
}

SERVICE("ssl", ssl) {
    (void)s;
    if (req->cmd == 0) ipc_return_object(resp, service_new("ISslContext", ssl_context, NULL));  // CreateContext
    else LOG("[ssl] cmd %u (ok)\n", req->cmd);
}

// bsd:u (sockets) and ldn:u (local wireless) are in sockets.c and ldn.c.

// ------------------------------------------------------------------ test switch: Communicate unlocked
// For testing local wireless on an early save (Eevee and Pikachu 1.0.0): debug.lgpe.commforce=1 at boot (Android) or
// LARECOMP_COMM_FORCE=1. The X menu (f_700092b850) enables its 4th icon, Communicate, as
// [menu+0x2c3] = ([state+0xc88] != 0) & CheckFlag(flags, 0x5a7c7f4806373534) (Pikachu main_230.c, after 0x700092b9e0),
// with CheckFlag = f_70001c3fb0 (Pikachu f_70001c3f80; x0 = the flags, x1 = the flag's hash). The hook answers that flag as set wherever it is read,
// and for the menu's call also turns the first half (kept in the caller's w24) true. Nothing is written to the save.
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#define COMM_FLAG 0x5a7c7f4806373534ull
#define CHECK_FLAG GUEST_ADDRESS(0x70001c3fb0ull)
#define MENU_COMM_RET GUEST_ADDRESS(0x700092b9f0ull)  // the return address of the menu's call for this flag (Eevee addresses)
uint64_t rt_addr(uint64_t eevee);  // runtime/fnhook.c: the running build's address

static int comm_flag_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (c->x[1] != COMM_FLAG) return 0;
    if (c->x[30] == rt_addr(MENU_COMM_RET)) {
        LOG("[ldn] test: Communicate forced on in the X menu (state byte was %s)\n", (uint32_t)c->x[24] ? "set" : "clear");
        c->x[24] = 1;
    }
    c->x[0] = 1;
    return 1;
}

void network_configure(void) {
    extern bool rt_game_build_full(void);
    extern void rt_register_fnhook(uint64_t addr, int (*fn)(Cpu *c, uint64_t addr));
    static bool hooked;
    const char *e = getenv("LARECOMP_COMM_FORCE");
    bool on = e && *e && atoi(e) != 0;
#ifdef __ANDROID__
    char v[92] = "";
    __system_property_get("debug.lgpe.commforce", v);
    if (*v) on = atoi(v) != 0;
#endif
    if (!on || hooked || !rt_game_build_full()) return;
    hooked = true;
    rt_register_fnhook(CHECK_FLAG, comm_flag_hook);
    LOG("[ldn] test switch: Communicate unlocked (commforce)\n");
}
