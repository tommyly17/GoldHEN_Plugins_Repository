#include <stdbool.h>
#include <string.h>
#include <Common.h>
#include "plugin_common.h"
#include <orbis/NpTrophy.h>
#include <orbis/Pad.h>
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>

#define TROPHY_INVALID_CONTEXT (-1)
#define TROPHY_INVALID_HANDLE  (-1)
#define TROPHY_INVALID_ID      (-1)
#define NOTIFY_ICON            "cxml://psnotification/tex_icon_system"

attr_public const char* g_pluginName = "trophy_unlocker";
attr_public const char* g_pluginDesc = "Universal Trophy Unlocker (Hold L1 + R1 + Touchpad)";
attr_public const char* g_pluginAuth = "Custom";
attr_public uint32_t g_pluginVersion = 0x00000100; // 1.00

static volatile int32_t g_context = TROPHY_INVALID_CONTEXT;
static volatile int32_t g_unlocking = 0;
static volatile int32_t g_abort = 0;
static volatile int32_t g_threadActive = 0;

static OrbisPthread g_workerThread = NULL;
static OrbisPthreadMutex g_threadMutex = NULL;

static void JoinWorkerThreadSafe(void) {
    if (g_threadMutex != NULL) {
        scePthreadMutexLock(&g_threadMutex);
    }
    if (g_workerThread != NULL) {
        scePthreadJoin(g_workerThread, NULL);
        g_workerThread = NULL;
    }
    if (g_threadMutex != NULL) {
        scePthreadMutexUnlock(&g_threadMutex);
    }
}

void* UnlockWorkerThread(void* arg) {
    __atomic_store_n(&g_threadActive, 1, __ATOMIC_SEQ_CST);
    OrbisNpTrophyContext ctx = (OrbisNpTrophyContext)__atomic_load_n(&g_context, __ATOMIC_SEQ_CST);

    if (ctx == TROPHY_INVALID_CONTEXT) {
        Notify(NOTIFY_ICON, "Trophy context not ready yet.\nWait until the title screen.");
        for (int s = 0; s < 20 && !__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST); s++) {
            sceKernelUsleep(100000);
        }
        __atomic_store_n(&g_unlocking, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_threadActive, 0, __ATOMIC_SEQ_CST);
        return NULL;
    }

    Notify(NOTIFY_ICON, "Unlocking all trophies...");

    OrbisNpTrophyHandle myHandle = TROPHY_INVALID_HANDLE;
    if (sceNpTrophyCreateHandle(&myHandle) >= 0) {
        OrbisNpTrophyGameDetails details;
        OrbisNpTrophyGameData data;
        memset(&details, 0, sizeof(details));
        memset(&data, 0, sizeof(data));
        details.size = sizeof(details);
        data.size = sizeof(data);

        if (sceNpTrophyGetGameInfo(ctx, myHandle, &details, &data) >= 0) {
            OrbisNpTrophyId platId = TROPHY_INVALID_ID;

            for (uint32_t i = 0; i < details.numTrophies; i++) {
                if (__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST) ||
                    __atomic_load_n(&g_context, __ATOMIC_SEQ_CST) == TROPHY_INVALID_CONTEXT) {
                    break;
                }

                int res = sceNpTrophyUnlockTrophy(ctx, myHandle, (OrbisNpTrophyId)i, &platId);
                if (res >= 0) {
                    sceKernelUsleep(150000); // 150ms delay so system popups queue smoothly
                }
            }

            if (!__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST)) {
                Notify(NOTIFY_ICON, "Trophy unlock sequence complete!");
            }
        } else {
            Notify(NOTIFY_ICON, "Failed to read game trophy info.");
        }

        sceNpTrophyDestroyHandle(myHandle);
    } else {
        Notify(NOTIFY_ICON, "Failed to create trophy handle.");
    }

    for (int s = 0; s < 20 && !__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST); s++) {
        sceKernelUsleep(100000);
    }

    __atomic_store_n(&g_unlocking, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_threadActive, 0, __ATOMIC_SEQ_CST);
    return NULL;
}

static inline void CheckTriggerCombo(uint32_t buttons) {
    if (__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST)) {
        return;
    }

    const uint32_t combo = ORBIS_PAD_BUTTON_L1 | ORBIS_PAD_BUTTON_R1 | ORBIS_PAD_BUTTON_TOUCH_PAD;
    if ((buttons & combo) == combo) {
        int32_t expected = 0;
        if (__atomic_compare_exchange_n(&g_unlocking, &expected, 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            if (!__atomic_load_n(&g_threadActive, __ATOMIC_SEQ_CST)) {
                JoinWorkerThreadSafe();
            }

            if (g_threadMutex != NULL) {
                scePthreadMutexLock(&g_threadMutex);
            }
            if (scePthreadCreate(&g_workerThread, NULL, UnlockWorkerThread, NULL, "TrophyUnlockWorker") != 0) {
                g_workerThread = NULL;
                __atomic_store_n(&g_unlocking, 0, __ATOMIC_SEQ_CST);
            }
            if (g_threadMutex != NULL) {
                scePthreadMutexUnlock(&g_threadMutex);
            }
        }
    }
}

HOOK_INIT(sceNpTrophyRegisterContext);
HOOK_INIT(sceNpTrophyDestroyContext);
HOOK_INIT(scePadReadState);
HOOK_INIT(scePadRead);

int sceNpTrophyRegisterContext_hook(OrbisNpTrophyContext context, OrbisNpTrophyHandle handle, OrbisNpTrophyFlagMask options) {
    int ret = HOOK_CONTINUE(sceNpTrophyRegisterContext, int (*)(OrbisNpTrophyContext, OrbisNpTrophyHandle, OrbisNpTrophyFlagMask), context, handle, options);

    if (ret >= 0 && context != TROPHY_INVALID_CONTEXT) {
        __atomic_store_n(&g_context, (int32_t)context, __ATOMIC_SEQ_CST);
        Notify(NOTIFY_ICON, "Trophy Context Captured!\nHold L1 + R1 + Touchpad to unlock.");
    }
    return ret;
}

int sceNpTrophyDestroyContext_hook(OrbisNpTrophyContext context) {
    if ((int32_t)context == __atomic_load_n(&g_context, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&g_context, TROPHY_INVALID_CONTEXT, __ATOMIC_SEQ_CST);
    }
    return HOOK_CONTINUE(sceNpTrophyDestroyContext, int (*)(OrbisNpTrophyContext), context);
}

int scePadReadState_hook(int32_t handle, OrbisPadData* pData) {
    int ret = HOOK_CONTINUE(scePadReadState, int (*)(int32_t, OrbisPadData*), handle, pData);

    if (ret == 0 && pData != NULL) {
        CheckTriggerCombo(pData->buttons);
    }
    return ret;
}

int scePadRead_hook(int32_t handle, OrbisPadData* pData, int32_t count) {
    int ret = HOOK_CONTINUE(scePadRead, int (*)(int32_t, OrbisPadData*, int32_t), handle, pData, count);

    if (ret > 0 && pData != NULL) {
        for (int32_t i = 0; i < ret; i++) {
            CheckTriggerCombo(pData[i].buttons);
        }
    }
    return ret;
}

int32_t attr_module_hidden module_start(size_t argc, const void* args) {
    scePthreadMutexInit(&g_threadMutex, NULL, "TrophyMutex");

    sceSysmoduleLoadModule(ORBIS_SYSMODULE_NP_TROPHY);
    sceSysmoduleLoadModule(ORBIS_SYSMODULE_PAD);

    HOOK(sceNpTrophyRegisterContext);
    HOOK(sceNpTrophyDestroyContext);
    HOOK(scePadReadState);
    HOOK(scePadRead);

    return 0;
}

int32_t attr_module_hidden module_stop(size_t argc, const void* args) {
    __atomic_store_n(&g_abort, 1, __ATOMIC_SEQ_CST);

    UNHOOK(sceNpTrophyRegisterContext);
    UNHOOK(sceNpTrophyDestroyContext);
    UNHOOK(scePadReadState);
    UNHOOK(scePadRead);

    JoinWorkerThreadSafe();

    if (g_threadMutex != NULL) {
        scePthreadMutexDestroy(&g_threadMutex);
        g_threadMutex = NULL;
    }

    return 0;
}
