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

typedef struct {
    size_t size;
    int32_t trophyId;
    int32_t trophyGrade;
    uint8_t raw[1160];
} Ps4TrophyDetails;

static void ExtractTrophyStrings(const Ps4TrophyDetails* d, char* outName, size_t nameMax, char* outDesc, size_t descMax) {
    outName[0] = '\0';
    outDesc[0] = '\0';
    const uint8_t* buf = d->raw;
    size_t maxBuf = sizeof(d->raw);
    size_t i = 0;

    // Find first printable string (Name)
    while (i < maxBuf) {
        if (buf[i] >= 0x20 && buf[i] <= 0x7E) {
            size_t len = 0;
            while (i + len < maxBuf && buf[i + len] >= 0x20 && buf[i + len] != 0x7F) {
                len++;
            }
            if (len >= 2 && (i + len < maxBuf) && buf[i + len] == '\0') {
                size_t copyLen = (len < nameMax - 1) ? len : (nameMax - 1);
                memcpy(outName, &buf[i], copyLen);
                outName[copyLen] = '\0';
                i += len + 1;
                break;
            }
        }
        i++;
    }

    // Find second printable string (Description)
    while (i < maxBuf) {
        if (buf[i] >= 0x20 && buf[i] <= 0x7E) {
            size_t len = 0;
            while (i + len < maxBuf && buf[i + len] >= 0x20 && buf[i + len] != 0x7F) {
                len++;
            }
            if (len >= 3 && (i + len < maxBuf) && buf[i + len] == '\0') {
                size_t copyLen = (len < descMax - 1) ? len : (descMax - 1);
                memcpy(outDesc, &buf[i], copyLen);
                outDesc[copyLen] = '\0';
                break;
            }
        }
        i++;
    }
}

typedef struct {
    size_t size;
    int32_t trophyId;
    bool unlocked;
    uint8_t pad[3];
    uint64_t timestamp;
} Ps4TrophyData;

typedef int32_t (*GetTrophyInfoFn)(int32_t ctx, int32_t handle, int32_t trophyId, Ps4TrophyDetails* details, Ps4TrophyData* data);
typedef int32_t (*GetTrophyIconFn)(int32_t ctx, int32_t handle, int32_t trophyId, void* buffer, size_t* size);

static void SendBinaryResponse(int clientSock, const char* contentType, const void* data, size_t dataLen) {
    char header[512];
    int headerLen = snprintf(header, sizeof(header),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n",
        contentType, dataLen);
    send(clientSock, header, headerLen, 0);
    send(clientSock, data, dataLen, 0);
}

static void HtmlEscape(const char* src, char* dst, size_t maxLen) {
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 6 < maxLen; i++) {
        switch (src[i]) {
            case '&':  memcpy(dst + j, "&amp;", 5);  j += 5; break;
            case '<':  memcpy(dst + j, "&lt;", 4);   j += 4; break;
            case '>':  memcpy(dst + j, "&gt;", 4);   j += 4; break;
            case '"':  memcpy(dst + j, "&quot;", 6); j += 6; break;
            case '\'': memcpy(dst + j, "&#39;", 5);  j += 5; break;
            default:   dst[j++] = src[i]; break;
        }
    }
    dst[j] = '\0';
}

static const char* GetGradeInfo(int32_t grade, const char** outColor) {
    switch (grade) {
        case 1: *outColor = "#7b9acc"; return "PLATINUM";
        case 2: *outColor = "#d4af37"; return "GOLD";
        case 3: *outColor = "#b4b8bc"; return "SILVER";
        case 4: *outColor = "#cd7f32"; return "BRONZE";
        default: *outColor = "#6e7681"; return "TROPHY";
    }
}

static bool LookupHiddenTrophyFromTrp(int32_t id, int32_t* outGrade, char* outName, size_t nameMax, char* outDesc, size_t descMax) {
    static char trpBuf[262144];
    static size_t trpLen = 0;
    static int32_t cachedCtx = -2;

    int32_t ctx = __atomic_load_n(&g_context, __ATOMIC_SEQ_CST);
    if (ctx != cachedCtx) {
        cachedCtx = ctx;
        trpLen = 0;
        FILE* f = fopen("/app0/sce_sys/trophy/trophy00.trp", "rb");
        if (!f) f = fopen("/app0/sce_sys/trophy/TROPHY00.TRP", "rb");
        if (f) {
            trpLen = fread(trpBuf, 1, sizeof(trpBuf) - 1, f);
            trpBuf[trpLen] = '\0';
            fclose(f);
        }
    }

    if (trpLen == 0) return false;

    char needle[32];
    snprintf(needle, sizeof(needle), "id=\"%03d\"", id);

    const char* p = trpBuf;
    const char* end = trpBuf + trpLen;
    while (p < end) {
        const char* found = (const char*)memmem(p, end - p, needle, strlen(needle));
        if (!found) return false;

        const char* tagStart = found;
        while (tagStart > trpBuf && *tagStart != '<') tagStart--;
        if (strncmp(tagStart, "<trophy", 7) == 0) {
            const char* tagEnd = strchr(found, '>');
            const char* closeTrophy = strstr(found, "</trophy>");
            if (tagEnd && closeTrophy && tagEnd < closeTrophy) {
                const char* ttype = strstr(tagStart, "ttype=\"");
                if (ttype && ttype < tagEnd) {
                    switch (ttype[7]) {
                        case 'P': *outGrade = 1; break;
                        case 'G': *outGrade = 2; break;
                        case 'S': *outGrade = 3; break;
                        case 'B': *outGrade = 4; break;
                    }
                }

                const char* nStart = strstr(tagEnd, "<name>");
                const char* nEnd = nStart ? strstr(nStart + 6, "</name>") : NULL;
                if (nStart && nEnd && nEnd < closeTrophy) {
                    size_t len = (size_t)(nEnd - (nStart + 6));
                    if (len >= nameMax) len = nameMax - 1;
                    memcpy(outName, nStart + 6, len);
                    outName[len] = '\0';
                }

                const char* dStart = strstr(tagEnd, "<detail>");
                const char* dEnd = dStart ? strstr(dStart + 8, "</detail>") : NULL;
                if (dStart && dEnd && dEnd < closeTrophy) {
                    size_t len = (size_t)(dEnd - (dStart + 8));
                    if (len >= descMax) len = descMax - 1;
                    memcpy(outDesc, dStart + 8, len);
                    outDesc[len] = '\0';
                }
                return (outName[0] != '\0');
            }
        }
        p = found + strlen(needle);
    }
    return false;
}

static bool LookupHiddenTrophyFromTrp(int32_t id, int32_t* outGrade, char* outName, size_t nameMax, char* outDesc, size_t descMax) {
    static char trpBuf[262144];
    static size_t trpLen = 0;
    static int32_t cachedCtx = -2;

    int32_t ctx = __atomic_load_n(&g_context, __ATOMIC_SEQ_CST);
    if (ctx != cachedCtx) {
        cachedCtx = ctx;
        trpLen = 0;
        FILE* f = fopen("/app0/sce_sys/trophy/trophy00.trp", "rb");
        if (!f) f = fopen("/app0/sce_sys/trophy/TROPHY00.TRP", "rb");
        if (f) {
            trpLen = fread(trpBuf, 1, sizeof(trpBuf) - 1, f);
            trpBuf[trpLen] = '\0';
            fclose(f);
        }
    }

    if (trpLen == 0) return false;

    char needle[32];
    snprintf(needle, sizeof(needle), "id=\"%03d\"", id);

    // Search for the matching <trophy id="00X" ...> tag inside the TRP's embedded XML
    const char* p = trpBuf;
    const char* end = trpBuf + trpLen;
    while (p < end) {
        const char* found = (const char*)memmem(p, end - p, needle, strlen(needle));
        if (!found) return false;

        // Walk backward to the opening '<trophy' tag
        const char* tagStart = found;
        while (tagStart > trpBuf && *tagStart != '<') tagStart--;
        if (strncmp(tagStart, "<trophy", 7) == 0) {
            const char* tagEnd = strchr(found, '>');
            const char* closeTrophy = strstr(found, "</trophy>");
            if (tagEnd && closeTrophy && tagEnd < closeTrophy) {
                const char* ttype = strstr(tagStart, "ttype=\"");
                if (ttype && ttype < tagEnd) {
                    switch (ttype[7]) {
                        case 'P': *outGrade = 1; break;
                        case 'G': *outGrade = 2; break;
                        case 'S': *outGrade = 3; break;
                        case 'B': *outGrade = 4; break;
                    }
                }

                const char* nStart = strstr(tagEnd, "<name>");
                const char* nEnd = nStart ? strstr(nStart + 6, "</name>") : NULL;
                if (nStart && nEnd && nEnd < closeTrophy) {
                    size_t len = (size_t)(nEnd - (nStart + 6));
                    if (len >= nameMax) len = nameMax - 1;
                    memcpy(outName, nStart + 6, len);
                    outName[len] = '\0';
                }

                const char* dStart = strstr(tagEnd, "<detail>");
                const char* dEnd = dStart ? strstr(dStart + 8, "</detail>") : NULL;
                if (dStart && dEnd && dEnd < closeTrophy) {
                    size_t len = (size_t)(dEnd - (dStart + 8));
                    if (len >= descMax) len = descMax - 1;
                    memcpy(outDesc, dStart + 8, len);
                    outDesc[len] = '\0';
                }
                return (outName[0] != '\0');
            }
        }
        p = found + strlen(needle);
    }
    return false;
}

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
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(clientSock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    char req[4096];
    int received = recv(clientSock, req, sizeof(req) - 1, 0);
    if (received <= 0) {
        close(clientSock);
        return;
    }
    req[received] = '\0';

    int32_t ctx = __atomic_load_n(&g_context, __ATOMIC_SEQ_CST);

    if (strncmp(req, "GET /icon?", 10) == 0) {
        int id = 0;
        char* idParam = strstr(req, "id=");
        if (idParam) id = atoi(idParam + 3);

        int32_t myHandle = TROPHY_INVALID_HANDLE;
        if (ctx != TROPHY_INVALID_CONTEXT && id >= 0 && id < MAX_TROPHY_SCAN && sceNpTrophyCreateHandle(&myHandle) >= 0) {
            GetTrophyIconFn getIconFn = (GetTrophyIconFn)(void*)sceNpTrophyGetTrophyIcon;
            size_t iconSize = 0;
            if (getIconFn(ctx, myHandle, id, NULL, &iconSize) >= 0 && iconSize > 0 && iconSize <= 262144) {
                void* pngBuf = malloc(iconSize);
                if (pngBuf != NULL) {
                    if (getIconFn(ctx, myHandle, id, pngBuf, &iconSize) >= 0) {
                        SendBinaryResponse(clientSock, "image/png", pngBuf, iconSize);
                        free(pngBuf);
                        sceNpTrophyDestroyHandle(myHandle);
                        close(clientSock);
                        return;
                    }
                    free(pngBuf);
                }
            }
            sceNpTrophyDestroyHandle(myHandle);
        }
        SendHttpResponse(clientSock, "404 Not Found", "");
        close(clientSock);
        return;
    }

    if (strncmp(req, "GET /unlock?", 12) == 0) {
        if (ctx == TROPHY_INVALID_CONTEXT) {
            SendHttpResponse(clientSock, "200 OK",
                "<html><body style='font-family:sans-serif;background:#0a192f;color:#fff;padding:24px;text-align:center;'>"
                "<h2>Trophy context not ready yet</h2><p>Wait until the game main menu, then refresh.</p>"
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
            "<body style='font-family:sans-serif;background:linear-gradient(180deg,#081b33,#040d1a);color:#fff;padding:30px;text-align:center;'>"
            "<h2>Unlocked %d Trophies!</h2>"
            "<p><a href='/' style='display:inline-block;padding:12px 28px;background:#0070d1;color:#fff;text-decoration:none;border-radius:8px;font-weight:bold;'>Return to Trophies</a></p>"
            "</body></html>", count);
        SendHttpResponse(clientSock, "200 OK", resp);
        close(clientSock);
        return;
    }

    static char html[65536];
    static char rows[56000];
    int rpos = 0;
    int totalCount = 0;
    int unlockedCount = 0;

    int32_t myHandle = TROPHY_INVALID_HANDLE;
    Ps4TrophyDetails details;
    Ps4TrophyData data;
    char safeName[256];
    char safeDesc[1200];

        GetTrophyInfoFn getInfoFn = (GetTrophyInfoFn)(void*)sceNpTrophyGetTrophyInfo;
    int consecutiveMisses = 0;

    if (ctx != TROPHY_INVALID_CONTEXT && sceNpTrophyCreateHandle(&myHandle) >= 0) {
        for (int32_t i = 0; i < MAX_TROPHY_SCAN && rpos < (int)(sizeof(rows) - 2048); i++) {
            memset(&details, 0, sizeof(details));
            memset(&data, 0, sizeof(data));
            details.size = sizeof(details);
            data.size = sizeof(data);

            if (getInfoFn(ctx, myHandle, i, &details, &data) >= 0) {
                consecutiveMisses = 0;
                totalCount++;
                if (data.unlocked) unlockedCount++;

                const char* gradeColor = "#6e7681";
                const char* gradeLabel = GetGradeInfo(details.trophyGrade, &gradeColor);

                char rawName[128];
                char rawDesc[1024];
                ExtractTrophyStrings(&details, rawName, sizeof(rawName), rawDesc, sizeof(rawDesc));

                if (rawName[0] == '\0') {
                    LookupHiddenTrophyFromTrp(i, &details.trophyGrade, rawName, sizeof(rawName), rawDesc, sizeof(rawDesc));
                    gradeLabel = GetGradeInfo(details.trophyGrade, &gradeColor);
                }

                if (rawName[0] == '\0') {
                    LookupHiddenTrophyFromTrp(i, &details.trophyGrade, rawName, sizeof(rawName), rawDesc, sizeof(rawDesc));
                    gradeLabel = GetGradeInfo(details.trophyGrade, &gradeColor);
                }

                if (rawName[0] != '\0') {
                    HtmlEscape(rawName, safeName, sizeof(safeName));
                } else {
                    snprintf(safeName, sizeof(safeName), "Trophy #%d", i);
                }

                if (rawDesc[0] != '\0') {
                    HtmlEscape(rawDesc, safeDesc, sizeof(safeDesc));
                } else {
                    snprintf(safeDesc, sizeof(safeDesc), "Hidden or no description available.");
                }

                const char* stateClass = data.unlocked ? "unlocked" : "locked";
                const char* statusTag = data.unlocked
                    ? "<span class='pill done'>EARNED</span>"
                    : (i == 0 ? "<span class='pill plat'>PLATINUM</span>" : "<span class='pill'>LOCKED</span>");

                rpos += snprintf(rows + rpos, sizeof(rows) - rpos,
                    "<label class='card %s' data-state='%s'>"
                    "<input type='checkbox' class='cb' value='%d' %s>"
                    "<div class='cup' style='border-color:%s;'>"
                    "<img class='tico' data-src='/icon?id=%d&ctx=%d' style='width:100%%;height:100%%;object-fit:cover;border-radius:8px;'>"
                    "</div>"
                    "<div class='meta'><div class='title'>%s</div><div class='desc'>%s</div></div>"
                    "<div style='display:flex;flex-direction:column;align-items:center;justify-content:center;gap:4px;min-width:56px;color:%s;flex-shrink:0;'>"
                    "<svg width='24' height='24' viewBox='0 0 24 24' fill='currentColor'><path d='M19 5h-2V3H7v2H5c-1.1 0-2 .9-2 2v1c0 2.55 1.92 4.63 4.39 4.94.63 1.5 1.98 2.63 3.61 2.96V19H7v2h10v-2h-4v-3.1c1.63-.33 2.98-1.46 3.61-2.96C19.08 12.63 21 10.55 21 8V7c0-1.1-.9-2-2-2zM5 8V7h2v3.82C5.84 10.4 5 9.3 5 8zm14 0c0 1.3-.84 2.4-2 2.82V7h2v1z'/></svg>"
                    "<span style='font-size:9px;font-weight:bold;letter-spacing:0.4px;'>%s</span>%s"
                    "</div></label>",
                    stateClass, stateClass, i, (i == 0 || data.unlocked) ? "disabled" : "",
                    gradeColor, i, ctx, safeName, safeDesc, gradeColor, gradeLabel, statusTag);

            } else {
                if (++consecutiveMisses >= 3) break;
            }
        }
        sceNpTrophyDestroyHandle(myHandle);
    }

    if (totalCount == 0 && ctx != TROPHY_INVALID_CONTEXT) {
        for (int32_t i = 1; i <= 60 && rpos < (int)(sizeof(rows) - 1024); i++) {
            totalCount++;
            rpos += snprintf(rows + rpos, sizeof(rows) - rpos,
                "<label class='card locked' data-state='locked'><input type='checkbox' class='cb' value='%d'>"
                "<div class='cup' style='border-color:#6e7681;color:#6e7681;'>&#127942;<small>#%d</small></div>"
                "<div class='meta'><div class='top'><span class='title'>Trophy #%d</span><span class='pill'>LOCKED</span></div>"
                "<div class='desc'>Metadata unavailable — tick to unlock by ID</div></div></label>", i, i, i);
        }
    }

    int pct = (totalCount > 0) ? (unlockedCount * 100) / totalCount : 0;
    int pos = snprintf(html, sizeof(html),
        "<!DOCTYPE html><html><head>"
        "<meta name='viewport' content='width=device-width,initial-scale=1,maximum-scale=1,user-scalable=no'>"
        "<title>PS4 Trophies</title><style>"
        "*{box-sizing:border-box;-webkit-tap-highlight-color:transparent;}"
        "body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;background:linear-gradient(180deg,#081b33 0%%,#040d1a 100%%);color:#fff;margin:0;padding:12px;min-height:100vh;user-select:none;}"
        ".hdr{background:rgba(255,255,255,0.06);border:1px solid rgba(255,255,255,0.12);border-radius:12px;padding:14px;margin-bottom:10px;}"
        ".hdr h2{margin:0 0 4px;font-size:18px;}"
        ".sub{font-size:13px;color:#b0c4de;}"
        ".prog-bg{background:rgba(255,255,255,0.12);height:8px;border-radius:4px;overflow:hidden;margin-top:8px;}"
        ".prog-fill{background:#2ea043;height:100%%;width:%d%%;}"
        ".bar{display:flex;gap:8px;margin-bottom:10px;position:sticky;top:0;background:#07172c;padding:8px 0;z-index:10;}"
        "button{flex:1;min-height:44px;padding:10px 6px;border:none;border-radius:10px;font-size:13px;font-weight:bold;color:#fff;cursor:pointer;}"
        ".tabs{display:flex;gap:6px;margin-bottom:10px;overflow-x:auto;}"
        ".tab{flex:1;text-align:center;background:rgba(255,255,255,0.08);padding:8px 10px;border-radius:18px;font-size:12px;font-weight:600;cursor:pointer;white-space:nowrap;}"
        ".card{display:flex;align-items:center;gap:10px;padding:12px;background:rgba(255,255,255,0.05);border:1px solid rgba(255,255,255,0.1);border-radius:12px;margin-bottom:8px;}"
        ".card.unlocked{border-left:4px solid #2ea043;background:rgba(46,160,67,0.08);}"
        "input[type=checkbox]{width:22px;height:22px;accent-color:#0070d1;flex-shrink:0;}"
        ".cup{width:48px;height:48px;border:2px solid;border-radius:10px;display:flex;flex-direction:column;align-items:center;justify-content:center;font-size:18px;flex-shrink:0;}"
        ".cup small{font-size:7px;font-weight:bold;margin-top:2px;letter-spacing:0.3px;}"
        ".meta{flex:1;min-width:0;}.top{display:flex;flex-wrap:wrap;justify-content:space-between;align-items:center;gap:4px;}"
        ".title{font-weight:bold;font-size:14px;word-break:break-word;}.desc{font-size:12px;color:#b0c4de;margin-top:4px;line-height:1.35;word-break:break-word;}"
        ".pill{font-size:10px;padding:2px 7px;border-radius:10px;background:rgba(255,255,255,0.12);white-space:nowrap;}"
        ".pill.done{background:#2ea043;color:#fff;}.pill.plat{background:#3b5998;}"
        "</style></head><body>"
        "<div class='hdr'><h2>Trophy List</h2>"
        "<div class='sub'>%s &bull; %d / %d Earned (%d%%)</div>"
        "<div class='prog-bg'><div class='prog-fill'></div></div></div>"
        "<div class='bar'>"
        "<button style='background:#2b3a4a' onclick='tog()'>Select All</button>"
        "<button style='background:#0070d1' onclick='go()'>Unlock Ticked</button>"
        "<button style='background:#2ea043' onclick='location.href=\"/unlock?all=1\"'>Unlock All</button>"
        "</div>"
        "<div class='tabs'>"
        "<span class='tab' onclick='flt(\"all\")'>All (%d)</span>"
        "<span class='tab' onclick='flt(\"locked\")'>Locked (%d)</span>"
        "<span class='tab' onclick='flt(\"unlocked\")'>Unlocked (%d)</span>"
        "</div>%s"
        "<script>let a=false;function tog(){a=!a;document.querySelectorAll('.cb:not(:disabled)').forEach(c=>c.checked=a);}"
        "function go(){const s=[...document.querySelectorAll('.cb:checked')].map(c=>c.value);"
        "if(!s.length){alert('Tick at least one locked trophy!');return;}location.href='/unlock?ids='+s.join(',');}"
        "function flt(m){document.querySelectorAll('.card').forEach(c=>{c.style.display=(m==='all'||c.dataset.state===m)?'flex':'none';});}"
        "(async()=>{for(const img of document.querySelectorAll('.tico')){await new Promise(r=>{img.onload=img.onerror=r;img.src=img.dataset.src;});}})();"
        "</script></body></html>",
        pct, (ctx != TROPHY_INVALID_CONTEXT) ? "Game Connected" : "Waiting for Game",
        unlockedCount, totalCount, pct, totalCount, totalCount - unlockedCount, unlockedCount, rows);

    SendHttpResponse(clientSock, "200 OK", html);
    close(clientSock);
}
