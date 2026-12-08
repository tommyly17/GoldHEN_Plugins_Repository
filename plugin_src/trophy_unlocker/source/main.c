#include <stdbool.h>
#include <string.h>
#include <Common.h>
#include "plugin_common.h"
#include <orbis/NpTrophy.h>
#include <orbis/Pad.h>
#include <orbis/UserService.h>
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>

#define TROPHY_INVALID_CONTEXT (-1)
#define TROPHY_INVALID_HANDLE  (-1)
#define TROPHY_INVALID_ID      (-1)
#define MAX_TROPHY_SCAN        128
#define NOTIFY_ICON            "cxml://psnotification/tex_icon_system"

attr_public const char* g_pluginName = "trophy_unlocker";
attr_public const char* g_pluginDesc = "Universal Trophy Unlocker (Hold L1 + R1 + Triangle)";
attr_public const char* g_pluginAuth = "Custom";
attr_public uint32_t g_pluginVersion = 0x00000100;

static volatile int32_t g_context = TROPHY_INVALID_CONTEXT;
static volatile int32_t g_notifiedCapture = 0;
static volatile int32_t g_abort = 0;

static OrbisPthread g_pollThread = NULL;

HOOK_INIT(sceNpTrophyGetGameInfo);
HOOK_INIT(sceNpTrophyGetTrophyUnlockState);
HOOK_INIT(sceNpTrophyDestroyContext);

int32_t sceNpTrophyGetGameInfo_hook(int32_t context, int32_t handle, void* details, void* data) {
    if (context != TROPHY_INVALID_CONTEXT) {
        __atomic_store_n(&g_context, context, __ATOMIC_SEQ_CST);
    }
    return HOOK_CONTINUE(sceNpTrophyGetGameInfo, int32_t (*)(int32_t, int32_t, void*, void*), context, handle, details, data);
}

int32_t sceNpTrophyGetTrophyUnlockState_hook(int32_t context, int32_t handle, void* flags, void* count) {
    if (context != TROPHY_INVALID_CONTEXT) {
        __atomic_store_n(&g_context, context, __ATOMIC_SEQ_CST);
    }
    return HOOK_CONTINUE(sceNpTrophyGetTrophyUnlockState, int32_t (*)(int32_t, int32_t, void*, void*), context, handle, flags, count);
}

int32_t sceNpTrophyDestroyContext_hook(int32_t context) {
    if (context == __atomic_load_n(&g_context, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&g_context, TROPHY_INVALID_CONTEXT, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_notifiedCapture, 0, __ATOMIC_SEQ_CST);
    }
    return HOOK_CONTINUE(sceNpTrophyDestroyContext, int32_t (*)(int32_t), context);
}

static void UnlockAllTrophies(int32_t ctx) {
    Notify(NOTIFY_ICON, "Unlocking all trophies...");

    int32_t myHandle = TROPHY_INVALID_HANDLE;
    if (sceNpTrophyCreateHandle(&myHandle) >= 0) {
        int32_t platId = TROPHY_INVALID_ID;
        int unlockedCount = 0;

        for (int32_t i = 0; i < MAX_TROPHY_SCAN; i++) {
            if (__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST) ||
                __atomic_load_n(&g_context, __ATOMIC_SEQ_CST) == TROPHY_INVALID_CONTEXT) {
                break;
            }

            int32_t res = sceNpTrophyUnlockTrophy(ctx, myHandle, i, &platId);
            if (res >= 0) {
                unlockedCount++;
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

void* BackgroundThread(void* arg) {
    for (int i = 0; i < 40 && !__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST); i++) {
        sceKernelUsleep(100000);
    }

    int32_t userId = 0;
    if (sceUserServiceGetInitialUser(&userId) < 0) {
        userId = 0;
    }

    int32_t padHandle = -1;
    OrbisPadData padData;
    const uint32_t combo = ORBIS_PAD_BUTTON_L1 | ORBIS_PAD_BUTTON_R1 | ORBIS_PAD_BUTTON_TRIANGLE;

    while (!__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST)) {
        int32_t ctx = __atomic_load_n(&g_context, __ATOMIC_SEQ_CST);

        if (ctx != TROPHY_INVALID_CONTEXT && !__atomic_load_n(&g_notifiedCapture, __ATOMIC_SEQ_CST)) {
            __atomic_store_n(&g_notifiedCapture, 1, __ATOMIC_SEQ_CST);
            Notify(NOTIFY_ICON, "Trophy Context Captured!\nHold L1 + R1 + Triangle to unlock.");
        }

        if (padHandle < 0) {
            padHandle = scePadGetHandle(userId, 0, 0);
        }

        if (padHandle >= 0 && scePadReadState(padHandle, &padData) == 0) {
            if ((padData.buttons & combo) == combo) {
                if (ctx != TROPHY_INVALID_CONTEXT) {
                    UnlockAllTrophies(ctx);
                    sceKernelSleep(3);
                } else {
                    Notify(NOTIFY_ICON, "Trophy context not ready yet.");
                    sceKernelSleep(2);
                }
            }
        }

        sceKernelUsleep(100000);
    }

    return NULL;
}

int32_t attr_module_hidden module_start(size_t argc, const void* args) {
    sceSysmoduleLoadModule(ORBIS_SYSMODULE_NP_TROPHY);

    HOOK(sceNpTrophyGetGameInfo);
    HOOK(sceNpTrophyGetTrophyUnlockState);
    HOOK(sceNpTrophyDestroyContext);

    scePthreadCreate(&g_pollThread, NULL, BackgroundThread, NULL, "TrophyUnlockerBG");
    return 0;
}

int32_t attr_module_hidden module_stop(size_t argc, const void* args) {
    __atomic_store_n(&g_abort, 1, __ATOMIC_SEQ_CST);

    UNHOOK(sceNpTrophyGetGameInfo);
    UNHOOK(sceNpTrophyGetTrophyUnlockState);
    UNHOOK(sceNpTrophyDestroyContext);

    if (g_pollThread != NULL) {
        scePthreadJoin(g_pollThread, NULL);
        g_pollThread = NULL;
    }

    return 0;
}
