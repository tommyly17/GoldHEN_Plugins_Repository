#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <Common.h>
#include "plugin_common.h"
#include "web_ui.h"
#include <orbis/NpTrophy.h>
#include <orbis/libkernel.h>

static int UnlockTrophyList(int32_t ctx, const bool* selected, bool unlockAll) {
    int unlocked = 0;
    int32_t myHandle = TROPHY_INVALID_HANDLE;

    if (sceNpTrophyCreateHandle(&myHandle) >= 0) {
        int32_t platId = TROPHY_INVALID_ID;
        for (int32_t i = 0; i < MAX_TROPHY_SCAN; i++) {
            if (__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST)) break;
            if (unlockAll || selected[i]) {
                if (sceNpTrophyUnlockTrophy(ctx, myHandle, i, &platId) >= 0) {
                    unlocked++;
                    sceKernelUsleep(150000);
                }
            }
        }
        sceNpTrophyDestroyHandle(myHandle);
    }
    return unlocked;
}

static void SendHttpResponse(int clientSock, const char* status, const char* body) {
    char header[512];
    int bodyLen = (int)strlen(body);
    int headerLen = snprintf(header, sizeof(header),
        "HTTP/1.1 %s\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n\r\n",
        status, bodyLen);
    send(clientSock, header, headerLen, 0);
    send(clientSock, body, bodyLen, 0);
}

void HandleHttpClient(int clientSock) {
    char req[4096];
    int received = recv(clientSock, req, sizeof(req) - 1, 0);
    if (received <= 0) {
        close(clientSock);
        return;
    }
    req[received] = '\0';

    int32_t ctx = __atomic_load_n(&g_context, __ATOMIC_SEQ_CST);

    if (strncmp(req, "GET /unlock?", 12) == 0) {
        if (ctx == TROPHY_INVALID_CONTEXT) {
            SendHttpResponse(clientSock, "200 OK",
                "<html><body style='font-family:sans-serif;background:#111;color:#fff;padding:20px;'>"
                "<h2>Trophy context not ready yet!</h2><p>Wait until the game main menu, then refresh.</p>"
                "<a href='/' style='color:#4da6ff;'>Back</a></body></html>");
            close(clientSock);
            return;
        }

        bool selected[MAX_TROPHY_SCAN] = { false };
        bool unlockAll = (strstr(req, "all=1") != NULL);

        if (!unlockAll) {
            char* idsParam = strstr(req, "ids=");
            if (idsParam) {
                idsParam += 4;
                char* end = strpbrk(idsParam, " &\r\n");
                if (end) *end = '\0';

                char* token = strtok(idsParam, ",");
                while (token != NULL) {
                    int id = atoi(token);
                    if (id >= 0 && id < MAX_TROPHY_SCAN) selected[id] = true;
                    token = strtok(NULL, ",");
                }
            }
        }

        Notify(NOTIFY_ICON, "Unlocking selected trophies via Web UI...");
        int count = UnlockTrophyList(ctx, selected, unlockAll);
        Notify(NOTIFY_ICON, "Web UI Unlock Complete! (%d unlocked)", count);

        char resp[512];
        snprintf(resp, sizeof(resp),
            "<html><head><meta name='viewport' content='width=device-width,initial-scale=1'></head>"
            "<body style='font-family:sans-serif;background:#111;color:#fff;padding:20px;text-align:center;'>"
            "<h2>Unlocked %d Trophies!</h2>"
            "<p><a href='/' style='display:inline-block;padding:12px 24px;background:#0070d1;color:#fff;text-decoration:none;border-radius:8px;'>Back</a></p>"
            "</body></html>", count);
        SendHttpResponse(clientSock, "200 OK", resp);
        close(clientSock);
        return;
    }

    static char html[32768];
    int pos = snprintf(html, sizeof(html),
        "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>PS4 Trophy Unlocker</title><style>"
        "body{font-family:sans-serif;background:#0f1115;color:#e6e6e6;margin:0;padding:16px;}"
        ".status{padding:10px;border-radius:8px;margin-bottom:12px;background:%s;font-weight:bold;}"
        ".bar{display:flex;gap:8px;margin-bottom:12px;position:sticky;top:0;background:#0f1115;padding:8px 0;}"
        "button{flex:1;padding:12px;border:none;border-radius:8px;font-size:14px;font-weight:bold;color:#fff;}"
        ".item{display:flex;align-items:center;padding:12px;background:#161b22;border-radius:8px;margin-bottom:8px;border:1px solid #30363d;}"
        "input[type=checkbox]{width:22px;height:22px;margin-right:12px;}"
        "</style></head><body><h2>PS4 Trophy Unlocker</h2><div class='status'>%s</div>"
        "<div class='bar'>"
        "<button style='background:#30363d' onclick='tog()'>Select All</button>"
        "<button style='background:#0070d1' onclick='go()'>Unlock Ticked</button>"
        "<button style='background:#2ea043' onclick='location.href=\"/unlock?all=1\"'>Unlock All</button>"
        "</div>",
        (ctx != TROPHY_INVALID_CONTEXT) ? "#1b4721" : "#5c2b29",
        (ctx != TROPHY_INVALID_CONTEXT) ? "Status: Game Trophy Context Ready" : "Status: Waiting for Game Context...");

    int32_t myHandle = TROPHY_INVALID_HANDLE;
    OrbisNpTrophyDetails details;
    OrbisNpTrophyData data;
    int validFound = 0;

    if (ctx != TROPHY_INVALID_CONTEXT && sceNpTrophyCreateHandle(&myHandle) >= 0) {
        for (int32_t i = 0; i < MAX_TROPHY_SCAN && pos < (int)(sizeof(html) - 1024); i++) {
            memset(&details, 0, sizeof(details));
            memset(&data, 0, sizeof(data));
            if (sceNpTrophyGetTrophyInfo(ctx, myHandle, i, &details, &data) >= 0) {
                validFound++;
                const char* badge = data.IsUnlocked ? " <span style='color:#3fb950'>[UNLOCKED]</span>" : "";
                const char* note = (i == 0) ? " (Platinum)" : "";
                pos += snprintf(html + pos, sizeof(html) - pos,
                    "<label class='item'><input type='checkbox' class='cb' value='%d' %s>"
                    "<div><strong>Trophy #%d</strong>%s%s</div></label>",
                    i, (i == 0 || data.IsUnlocked) ? "disabled" : "", i, note, badge);
            }
        }
        sceNpTrophyDestroyHandle(myHandle);
    }

    if (validFound == 0) {
        for (int32_t i = 1; i <= 60 && pos < (int)(sizeof(html) - 1024); i++) {
            pos += snprintf(html + pos, sizeof(html) - pos,
                "<label class='item'><input type='checkbox' class='cb' value='%d'>"
                "<div><strong>Trophy #%d</strong></div></label>", i, i);
        }
    }

    pos += snprintf(html + pos, sizeof(html) - pos,
        "<script>let a=false;function tog(){a=!a;document.querySelectorAll('.cb:not(:disabled)').forEach(c=>c.checked=a);}"
        "function go(){const s=[...document.querySelectorAll('.cb:checked')].map(c=>c.value);"
        "if(!s.length){alert('Tick at least one trophy!');return;}location.href='/unlock?ids='+s.join(',');}</script></body></html>");

    SendHttpResponse(clientSock, "200 OK", html);
    close(clientSock);
}
