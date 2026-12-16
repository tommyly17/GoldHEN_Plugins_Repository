// ============================================================================
// HEADERS
// Standard C headers + OpenOrbis / GoldHEN SDK headers for PS4 system libraries:
// - NpTrophy.h    -> Trophy system types and constants
// - Pad.h         -> Reading DualShock 4 controller buttons
// - UserService.h -> Identifying the active PS4 user profile
// - Sysmodule.h   -> Loading PS4 system PRX modules (like libSceNpTrophy)
// - libkernel.h   -> Threads (pthread) and sleep timers (sceKernelUsleep)
// ============================================================================
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <Common.h>
#include "plugin_common.h"
#include <orbis/NpTrophy.h>
#include <orbis/Pad.h>
#include <orbis/UserService.h>
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>

// ============================================================================
// CONSTANTS & SENTINEL VALUES
// ============================================================================
#define TROPHY_INVALID_CONTEXT (-1) // Means "we haven't captured the game's trophy context yet"
#define TROPHY_INVALID_HANDLE  (-1) // Means "no temporary trophy handle allocated yet"
#define TROPHY_INVALID_ID      (-1) // Placeholder output for Platinum ID when unlocking
#define MAX_TROPHY_SCAN        128  // Maximum trophy IDs to loop through (0..127)
#define NOTIFY_ICON            "cxml://psnotification/tex_icon_system"

// ============================================================================
// FORWARD DECLARATIONS FOR LIBSCENPTROPHY FUNCTIONS
// Older OpenOrbis headers omit some of these prototypes. Declaring them here
// gives the compiler their exact parameter types so GoldHEN's HOOK() macro
// can take their addresses and link against libSceNpTrophy cleanly.
// ============================================================================
int32_t sceNpTrophyCreateContext(int32_t* context, int32_t userId, uint32_t serviceLabel, uint64_t options);
int32_t sceNpTrophyRegisterContext(int32_t context, int32_t handle, uint64_t options);
int32_t sceNpTrophyGetGameInfo(int32_t context, int32_t handle, void* details, void* data);
int32_t sceNpTrophyGetTrophyUnlockState(int32_t context, int32_t handle, void* flags, void* count);
int32_t sceNpTrophyDestroyContext(int32_t context);
int32_t sceNpTrophyCreateHandle(int32_t* handle);
int32_t sceNpTrophyDestroyHandle(int32_t handle);
int32_t sceNpTrophyUnlockTrophy(int32_t context, int32_t handle, int32_t trophyId, int32_t* platinumId);

// ============================================================================
// GOLDHEN PLUGIN METADATA
// GoldHEN reads these 4 exported globals to display plugin info in its UI.
// ============================================================================
attr_public const char* g_pluginName = "trophy_unlocker";
attr_public const char* g_pluginDesc = "Universal Trophy Unlocker (Hold L1 + R1 + Triangle)";
attr_public const char* g_pluginAuth = "Custom";
attr_public uint32_t g_pluginVersion = 0x00000100;

// ============================================================================
// SHARED GLOBAL STATE (THREAD-SAFE)
// 'volatile' prevents the compiler from caching these values in CPU registers,
// because the game's main thread (running the hooks) and our BackgroundThread
// read and update them at the same time.
// ============================================================================
static volatile int32_t g_context = TROPHY_INVALID_CONTEXT; // Captured trophy context ID
static volatile int32_t g_notifiedCapture = 0;              // Tracks if we already showed the "Captured!" popup
static volatile int32_t g_abort = 0;                        // Set to 1 in module_stop() to shut down cleanly

static OrbisPthread g_pollThread = NULL;                    // Handle to our background polling thread

// ============================================================================
// GOLDHEN HOOK INITIALIZATION
// HOOK_INIT(FuncName) allocates the internal detour structure used by
// HOOK(), UNHOOK(), and HOOK_CONTINUE().
// ============================================================================
HOOK_INIT(sceNpTrophyCreateContext);
HOOK_INIT(sceNpTrophyRegisterContext);
HOOK_INIT(sceNpTrophyGetGameInfo);
HOOK_INIT(sceNpTrophyGetTrophyUnlockState);
HOOK_INIT(sceNpTrophyDestroyContext);

// ============================================================================
// TROPHY API HOOKS
// Every PS4 game must create and register a "Trophy Context" before unlocking
// trophies. HOOK_CONTINUE() calls Sony's real function first (or after) so the
// game works normally while we quietly record the context integer.
// ============================================================================

// 1. PRIMARY CAPTURE: Persona 4 Golden calls this once at startup to create its context.
//    Note: 'context' is an output pointer (*context), so we MUST call HOOK_CONTINUE()
//    first and read *context AFTER Sony's function fills it in.
int32_t sceNpTrophyCreateContext_hook(int32_t* context, int32_t userId, uint32_t serviceLabel, uint64_t options) {
    int32_t res = HOOK_CONTINUE(sceNpTrophyCreateContext, int32_t (*)(int32_t*, int32_t, uint32_t, uint64_t), context, userId, serviceLabel, options);
    if (res >= 0 && context != NULL && *context != TROPHY_INVALID_CONTEXT) {
        __atomic_store_n(&g_context, *context, __ATOMIC_SEQ_CST);
    }
    return res;
}

// 2. SECONDARY CAPTURE: Called right after CreateContext to mount trophy00.trp.
//    Here 'context' is passed by value, so we can grab it immediately.
int32_t sceNpTrophyRegisterContext_hook(int32_t context, int32_t handle, uint64_t options) {
    if (context != TROPHY_INVALID_CONTEXT) {
        __atomic_store_n(&g_context, context, __ATOMIC_SEQ_CST);
    }
    return HOOK_CONTINUE(sceNpTrophyRegisterContext, int32_t (*)(int32_t, int32_t, uint64_t), context, handle, options);
}

// 3. BACKUP CAPTURE: Catches context if a game queries trophy game metadata.
int32_t sceNpTrophyGetGameInfo_hook(int32_t context, int32_t handle, void* details, void* data) {
    if (context != TROPHY_INVALID_CONTEXT) {
        __atomic_store_n(&g_context, context, __ATOMIC_SEQ_CST);
    }
    return HOOK_CONTINUE(sceNpTrophyGetGameInfo, int32_t (*)(int32_t, int32_t, void*, void*), context, handle, details, data);
}

// 4. BACKUP CAPTURE: Catches context if a game checks existing unlock states.
int32_t sceNpTrophyGetTrophyUnlockState_hook(int32_t context, int32_t handle, void* flags, void* count) {
    if (context != TROPHY_INVALID_CONTEXT) {
        __atomic_store_n(&g_context, context, __ATOMIC_SEQ_CST);
    }
    return HOOK_CONTINUE(sceNpTrophyGetTrophyUnlockState, int32_t (*)(int32_t, int32_t, void*, void*), context, handle, flags, count);
}

// 5. CLEANUP HOOK: Resets g_context if the game tears down its trophy system.
int32_t sceNpTrophyDestroyContext_hook(int32_t context) {
    if (context == __atomic_load_n(&g_context, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&g_context, TROPHY_INVALID_CONTEXT, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_notifiedCapture, 0, __ATOMIC_SEQ_CST);
    }
    return HOOK_CONTINUE(sceNpTrophyDestroyContext, int32_t (*)(int32_t), context);
}

// ============================================================================
// FALLBACK CONTEXT SCANNER (FOR LATE PLUGIN INJECTION)
// If the plugin is loaded AFTER the game has already booted past startup,
// CreateContext/RegisterContext won't fire again. On PS4, trophy contexts are
// small sequential integers (usually 0, 1, or 2). This function probes IDs 0..15
// using sceNpTrophyGetGameInfo() until it finds the valid active context.
// ============================================================================
static int32_t FindActiveContextFallback(void) {
    int32_t handle = TROPHY_INVALID_HANDLE;
    if (sceNpTrophyCreateHandle(&handle) < 0) {
        return TROPHY_INVALID_CONTEXT;
    }

    // Raw byte buffers matching Sony's SceNpTrophyGameDetails & SceNpTrophyGameData.
    // Sony's API checks the first 8 bytes (size_t size) to validate the struct version.
    uint8_t details[2048];
    uint8_t data[64];
    memset(details, 0, sizeof(details));
    memset(data, 0, sizeof(data));
    *(size_t*)details = 1184; // Expected sizeof(SceNpTrophyGameDetails)
    *(size_t*)data = 32;      // Expected sizeof(SceNpTrophyGameData)

    int32_t found = TROPHY_INVALID_CONTEXT;
    for (int32_t candidate = 0; candidate < 16; candidate++) {
        if (sceNpTrophyGetGameInfo(candidate, handle, details, data) >= 0) {
            found = candidate;
            __atomic_store_n(&g_context, found, __ATOMIC_SEQ_CST);
            break;
        }
    }

    sceNpTrophyDestroyHandle(handle);
    return found;
}

// ============================================================================
// TROPHY UNLOCK ROUTINE
// Allocates its own temporary SceNpTrophyHandle (so it never collides with the
// game's own handle) and loops through trophy IDs 0..127. Already-unlocked
// trophies, Platinum (ID 0), and out-of-range IDs simply return an error code
// (< 0) and are skipped automatically.
// ============================================================================
static void UnlockAllTrophies(int32_t ctx) {
    Notify(NOTIFY_ICON, "Unlocking all trophies...");

    int32_t myHandle = TROPHY_INVALID_HANDLE;
    if (sceNpTrophyCreateHandle(&myHandle) >= 0) {
        int32_t platId = TROPHY_INVALID_ID;
        int unlockedCount = 0;

        for (int32_t i = 0; i < MAX_TROPHY_SCAN; i++) {
            // Stop immediately if the game is closing or context was destroyed
            if (__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST) ||
                __atomic_load_n(&g_context, __ATOMIC_SEQ_CST) == TROPHY_INVALID_CONTEXT) {
                break;
            }

            int32_t res = sceNpTrophyUnlockTrophy(ctx, myHandle, i, &platId);
            if (res >= 0) {
                unlockedCount++;
                // Wait 150ms between unlocks so PS4 system notification popups queue smoothly
                sceKernelUsleep(150000);
            }
        }

        if (!__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST)) {
            Notify(NOTIFY_ICON, "Trophy unlock complete! (%d unlocked)", unlockedCount);
        }

        sceNpTrophyDestroyHandle(myHandle);
    } else {
        Notify(NOTIFY_ICON, "Failed to create trophy handle.");
    }
}

// ============================================================================
// BACKGROUND WORKER THREAD
// Runs independently of the game's render/main loop so polling the controller
// and unlocking trophies never causes frame drops or freezes.
// ============================================================================
void* BackgroundThread(void* arg) {
    // Wait 4 seconds (40 * 100ms) on startup to let user services and controller initialize
    for (int i = 0; i < 40 && !__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST); i++) {
        sceKernelUsleep(100000);
    }

    // Get the logged-in user's ID so we can open their DualShock 4 pad handle
    int32_t userId = 0;
    if (sceUserServiceGetInitialUser(&userId) < 0) {
        userId = 0;
    }

    int32_t padHandle = -1;
    OrbisPadData padData;
    const uint32_t combo = ORBIS_PAD_BUTTON_L1 | ORBIS_PAD_BUTTON_R1 | ORBIS_PAD_BUTTON_TRIANGLE;

    while (!__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST)) {
        int32_t ctx = __atomic_load_n(&g_context, __ATOMIC_SEQ_CST);

        // Show a one-time popup the first time we capture a valid trophy context
        if (ctx != TROPHY_INVALID_CONTEXT && !__atomic_load_n(&g_notifiedCapture, __ATOMIC_SEQ_CST)) {
            __atomic_store_n(&g_notifiedCapture, 1, __ATOMIC_SEQ_CST);
            Notify(NOTIFY_ICON, "Trophy Context Captured!\nHold L1 + R1 + Triangle to unlock.");
        }

        // Open the controller handle once it becomes available
        if (padHandle < 0) {
            padHandle = scePadGetHandle(userId, 0, 0);
        }

        // Read controller state (non-intrusive read; does not block game inputs)
        if (padHandle >= 0 && scePadReadState(padHandle, &padData) == 0) {
            if ((padData.buttons & combo) == combo) {
                // If startup hooks missed the context (e.g. late injection), scan 0..15 now
                if (ctx == TROPHY_INVALID_CONTEXT) {
                    ctx = FindActiveContextFallback();
                }

                if (ctx != TROPHY_INVALID_CONTEXT) {
                    UnlockAllTrophies(ctx);
                    sceKernelSleep(3); // Cooldown so holding the combo doesn't immediately re-run
                } else {
                    Notify(NOTIFY_ICON, "Trophy context not ready yet.");
                    sceKernelSleep(2);
                }
            }
        }

        sceKernelUsleep(100000); // Poll every 100ms (10 times/sec)
    }

    return NULL;
}

// ============================================================================
// PRX MODULE LIFECYCLE (ENTRY & EXIT POINTS)
// ============================================================================

// Called by GoldHEN when the PRX loads into the game process
int32_t attr_module_hidden module_start(size_t argc, const void* args) {
    // Ensure libSceNpTrophy.sprx is mapped into memory before placing hooks on it
    sceSysmoduleLoadModule(ORBIS_SYSMODULE_NP_TROPHY);

    // Install detours on Sony's trophy functions
    HOOK(sceNpTrophyCreateContext);
    HOOK(sceNpTrophyRegisterContext);
    HOOK(sceNpTrophyGetGameInfo);
    HOOK(sceNpTrophyGetTrophyUnlockState);
    HOOK(sceNpTrophyDestroyContext);

    // Spawn our background polling thread
    scePthreadCreate(&g_pollThread, NULL, BackgroundThread, NULL, "TrophyUnlockerBG");
    return 0;
}

// Called by GoldHEN when the game exits or the plugin unloads
int32_t attr_module_hidden module_stop(size_t argc, const void* args) {
    // Tell BackgroundThread to exit its loop
    __atomic_store_n(&g_abort, 1, __ATOMIC_SEQ_CST);

    // Restore original trophy functions before unloading our code from memory
    UNHOOK(sceNpTrophyCreateContext);
    UNHOOK(sceNpTrophyRegisterContext);
    UNHOOK(sceNpTrophyGetGameInfo);
    UNHOOK(sceNpTrophyGetTrophyUnlockState);
    UNHOOK(sceNpTrophyDestroyContext);

    // Wait for BackgroundThread to finish so it doesn't crash on unmapped memory
    if (g_pollThread != NULL) {
        scePthreadJoin(g_pollThread, NULL);
        g_pollThread = NULL;
    }

    return 0;
}
