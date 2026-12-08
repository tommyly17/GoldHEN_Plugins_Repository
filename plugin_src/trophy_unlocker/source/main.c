#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <Common.h>
#include "plugin_common.h"
#include "web_ui.h"
#include <orbis/NpTrophy.h>
#include <orbis/NetCtl.h>
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>

attr_public const char* g_pluginName = "trophy_unlocker";
attr_public const char* g_pluginDesc = "Web UI Universal Trophy Unlocker (Port 8888)";
attr_public const char* g_pluginAuth = "Custom";
attr_public uint32_t g_pluginVersion = 0x00000200;

volatile int32_t g_context = TROPHY_INVALID_CONTEXT;
volatile int32_t g_notifiedCapture = 0;
volatile int32_t g_abort = 0;

static volatile int g_serverSock = -1;
static OrbisPthread g_webThread = NULL;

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

static void GetLocalIp(char* outIp, size_t maxLen) {
    snprintf(outIp, maxLen, "<PS4-IP>");
    OrbisNetCtlInfo info;
    memset(&info, 0, sizeof(info));
    if (sceNetCtlInit() >= 0) {
        if (sceNetCtlGetInfo(ORBIS_NET_CTL_INFO_IP_ADDRESS, &info) >= 0) {
            snprintf(outIp, maxLen, "%s", info.ip_address);
        }
        sceNetCtlTerm();
    }
}

void* WebServerThread(void* arg) {
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return NULL;

    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(WEB_PORT);

    if (bind(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0 || listen(sock, 4) < 0) {
        close(sock);
        return NULL;
    }

    __atomic_store_n(&g_serverSock, sock, __ATOMIC_SEQ_CST);

    char ipStr[32];
    GetLocalIp(ipStr, sizeof(ipStr));

    while (!__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST)) {
        int32_t ctx = __atomic_load_n(&g_context, __ATOMIC_SEQ_CST);
        if (ctx != TROPHY_INVALID_CONTEXT && !__atomic_load_n(&g_notifiedCapture, __ATOMIC_SEQ_CST)) {
            __atomic_store_n(&g_notifiedCapture, 1, __ATOMIC_SEQ_CST);
            Notify(NOTIFY_ICON, "Trophy Web UI Ready!\nOpen http://%s:%d on your phone.", ipStr, WEB_PORT);
        }

        struct sockaddr_in clientAddr;
        socklen_t clientLen = sizeof(clientAddr);
        int clientSock = accept(sock, (struct sockaddr*)&clientAddr, &clientLen);
        if (clientSock >= 0) {
            if (__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST)) {
                close(clientSock);
                break;
            }
            HandleHttpClient(clientSock);
        } else {
            sceKernelUsleep(100000);
        }
    }

    close(sock);
    __atomic_store_n(&g_serverSock, -1, __ATOMIC_SEQ_CST);
    return NULL;
}

int32_t attr_module_hidden module_start(size_t argc, const void* args) {
    sceSysmoduleLoadModule(ORBIS_SYSMODULE_NP_TROPHY);

    HOOK(sceNpTrophyGetGameInfo);
    HOOK(sceNpTrophyGetTrophyUnlockState);
    HOOK(sceNpTrophyDestroyContext);

    scePthreadCreate(&g_webThread, NULL, WebServerThread, NULL, "TrophyWebUI");
    return 0;
}

int32_t attr_module_hidden module_stop(size_t argc, const void* args) {
    __atomic_store_n(&g_abort, 1, __ATOMIC_SEQ_CST);

    UNHOOK(sceNpTrophyGetGameInfo);
    UNHOOK(sceNpTrophyGetTrophyUnlockState);
    UNHOOK(sceNpTrophyDestroyContext);

    int sock = __atomic_exchange_n(&g_serverSock, -1, __ATOMIC_SEQ_CST);
    if (sock >= 0) {
        shutdown(sock, SHUT_RDWR);
        close(sock);
    }

    if (g_webThread != NULL) {
        scePthreadJoin(g_webThread, NULL);
        g_webThread = NULL;
    }

    return 0;
}
