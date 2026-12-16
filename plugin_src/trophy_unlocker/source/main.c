// ============================================================================
// HEADERS
// Standard C headers + OpenOrbis/GoldHEN SDK headers for PS4 system libraries:
// - NpTrophy.h    -> Reading & unlocking PS4 trophies
// - Pad.h         -> Reading DualShock 4 controller buttons
// - UserService.h -> Identifying active PS4 user profile
// - Sysmodule.h   -> Loading PS4 system PRX libraries into memory
// - VideoOut.h    -> Hooking the screen framebuffers to draw our menu
// - libkernel.h   -> Threads, sleep timers, and kernel utilities
// ============================================================================
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Common.h>
#include "plugin_common.h"
#include <orbis/NpTrophy.h>
#include <orbis/Pad.h>
#include <orbis/UserService.h>
#include <orbis/Sysmodule.h>
#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>

// ============================================================================
// CONFIGURATION & CONSTANTS
// ============================================================================
#define INI_PATH               "/data/GoldHEN/plugins/trophy_unlocker.ini"
#define NOTIFY_ICON            "cxml://psnotification/tex_icon_system"

#define TROPHY_INVALID_CONTEXT (-1) // Sentinel value meaning "no context captured yet"
#define TROPHY_INVALID_HANDLE  (-1) // Sentinel value for an uninitialized trophy handle
#define TROPHY_INVALID_ID      (-1) // Sentinel value for platinum trophy ID output
#define MAX_TROPHIES           128  // Max trophies per PS4 game list
#define MAX_VISIBLE_ROWS       12   // How many trophy rows fit inside our menu window at once
#define MAX_FRAMEBUFFERS       16   // Max swap-chain video buffers a PS4 game can register

// GoldHEN reads these 4 exported symbols to display plugin info in its Plugin Manager
attr_public const char* g_pluginName = "trophy_unlocker";
attr_public const char* g_pluginDesc = "Standalone Trophy Unlocker Menu (Default: L3 + R3)";
attr_public const char* g_pluginAuth = "Custom";
attr_public uint32_t g_pluginVersion = 0x00000200;

// ============================================================================
// DATA STRUCTURES
// ============================================================================

// Represents one LOCKED trophy displayed as a selectable row in our menu
typedef struct {
    int32_t id;                                 // Numeric trophy ID (0..N-1) used by Sony's API
    char name[SCE_NP_TROPHY_NAME_MAX_SIZE];     // Actual title of the trophy (even if hidden)
    int32_t grade;                              // Bronze, Silver, Gold, or Platinum
    bool hidden;                                // True if marked as a secret/hidden trophy
    bool selected;                              // True if user checked [X] to unlock it
} LockedTrophyItem;

// Stores the memory pointer and dimensions of a screen framebuffer registered by the game
typedef struct {
    void* address;      // Virtual memory pointer to the raw ARGB pixel array
    uint32_t width;     // Screen width in pixels (usually 1920)
    uint32_t height;    // Screen height in pixels (usually 1080)
    uint32_t pitch;     // Pixels per row in memory (sometimes slightly wider than width for alignment)
    bool valid;         // True once the game has registered a valid pointer for this slot
} FrameBufferInfo;

// ============================================================================
// GLOBAL STATE
// 'volatile' tells the compiler not to cache these variables in CPU registers
// because multiple threads (game thread, render thread, pad thread, background thread)
// read and write them simultaneously.
// ============================================================================
static volatile int32_t g_context = TROPHY_INVALID_CONTEXT; // Active trophy context ID for the game
static volatile int32_t g_abort = 0;                        // Set to 1 when plugin unloads to stop threads cleanly
static volatile bool g_menuOpen = false;                    // True while our overlay menu is visible on screen
static volatile bool g_startUnlock = false;                 // Set to true when user presses Triangle to unlock

static uint32_t g_menuToggleCombo = (ORBIS_PAD_BUTTON_L3 | ORBIS_PAD_BUTTON_R3); // Bitmask of hotkey buttons
static OrbisPthread g_pollThread = NULL;                    // Handle to our background worker thread

// Menu list state (populated whenever the user opens the menu)
static LockedTrophyItem g_lockedList[MAX_TROPHIES];
static int32_t g_lockedCount = 0;   // Number of locked trophies currently in g_lockedList
static int32_t g_cursorIndex = 0;   // Which row is currently highlighted (0 .. g_lockedCount - 1)
static int32_t g_scrollOffset = 0;  // Top visible row index (for scrolling lists longer than 12 items)
static char g_gameTitle[SCE_NP_TROPHY_GAME_TITLE_MAX_SIZE] = "Unknown Game";

// Screen buffer tracking table
static FrameBufferInfo g_buffers[MAX_FRAMEBUFFERS];
static uint32_t g_fbWidth = 1920;
static uint32_t g_fbHeight = 1080;
static uint32_t g_fbPitch = 1920;

// ============================================================================
// GOLDHEN SDK HOOK DECLARATIONS
// HOOK_INIT(FuncName) sets up the internal trampoline struct needed by GoldHEN
// to redirect Sony's original function to our custom FuncName_hook() replacement.
// ============================================================================
HOOK_INIT(sceNpTrophyCreateContext);
HOOK_INIT(sceNpTrophyRegisterContext);
HOOK_INIT(sceNpTrophyGetGameInfo);
HOOK_INIT(sceNpTrophyGetTrophyUnlockState);
HOOK_INIT(sceNpTrophyDestroyContext);
HOOK_INIT(scePadReadState);
HOOK_INIT(sceVideoOutRegisterBuffers);
HOOK_INIT(sceVideoOutSubmitFlip);

// ============================================================================
// MINIMAL 8x8 BITMAP FONT (ASCII 32..126)
// Because PS4 games don't expose a simple "DrawString()" function to plugins,
// this 95-character table stores 8x8 pixel bitmasks for every printable ASCII
// character so we can draw crisp text directly into screen memory.
// ============================================================================
static const uint8_t g_font8x8[95][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ' '
    {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00}, // '!'
    {0x36,0x36,0x00,0x00,0x00,0x00,0x00,0x00}, // '"'
    {0x36,0x36,0x7F,0x36,0x7F,0x36,0x36,0x00}, // '#'
    {0x0C,0x3E,0x03,0x1E,0x30,0x1F,0x0C,0x00}, // '$'
    {0x00,0x63,0x33,0x18,0x0C,0x66,0x63,0x00}, // '%'
    {0x1C,0x36,0x1C,0x6E,0x3B,0x33,0x6E,0x00}, // '&'
    {0x06,0x06,0x03,0x00,0x00,0x00,0x00,0x00}, // '''
    {0x18,0x0C,0x06,0x06,0x06,0x0C,0x18,0x00}, // '('
    {0x06,0x0C,0x18,0x18,0x18,0x0C,0x06,0x00}, // ')'
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, // '*'
    {0x00,0x0C,0x0C,0x3F,0x0C,0x0C,0x00,0x00}, // '+'
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x06}, // ','
    {0x00,0x00,0x00,0x3F,0x00,0x00,0x00,0x00}, // '-'
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x00}, // '.'
    {0x60,0x30,0x18,0x0C,0x06,0x03,0x01,0x00}, // '/'
    {0x3E,0x63,0x73,0x7B,0x6F,0x67,0x3E,0x00}, // '0'
    {0x0C,0x0E,0x0C,0x0C,0x0C,0x0C,0x3F,0x00}, // '1'
    {0x1E,0x33,0x30,0x1C,0x06,0x33,0x3F,0x00}, // '2'
    {0x1E,0x33,0x30,0x1C,0x30,0x33,0x1E,0x00}, // '3'
    {0x38,0x3C,0x36,0x33,0x7F,0x30,0x78,0x00}, // '4'
    {0x3F,0x03,0x1F,0x30,0x30,0x33,0x1E,0x00}, // '5'
    {0x1C,0x06,0x03,0x1F,0x33,0x33,0x1E,0x00}, // '6'
    {0x3F,0x33,0x30,0x18,0x0C,0x0C,0x0C,0x00}, // '7'
    {0x1E,0x33,0x33,0x1E,0x33,0x33,0x1E,0x00}, // '8'
    {0x1E,0x33,0x33,0x3E,0x30,0x18,0x0E,0x00}, // '9'
    {0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x00}, // ':'
    {0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x06}, // ';'
    {0x18,0x0C,0x06,0x03,0x06,0x0C,0x18,0x00}, // '<'
    {0x00,0x00,0x3F,0x00,0x00,0x3F,0x00,0x00}, // '='
    {0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00}, // '>'
    {0x1E,0x33,0x30,0x18,0x0C,0x00,0x0C,0x00}, // '?'
    {0x3E,0x63,0x7B,0x7B,0x7B,0x03,0x1E,0x00}, // '@'
    {0x0C,0x1E,0x33,0x33,0x3F,0x33,0x33,0x00}, // 'A'
    {0x3F,0x66,0x66,0x3E,0x66,0x66,0x3F,0x00}, // 'B'
    {0x3C,0x66,0x03,0x03,0x03,0x66,0x3C,0x00}, // 'C'
    {0x1F,0x36,0x66,0x66,0x66,0x36,0x1F,0x00}, // 'D'
    {0x7F,0x46,0x16,0x1E,0x16,0x46,0x7F,0x00}, // 'E'
    {0x7F,0x46,0x16,0x1E,0x16,0x06,0x0F,0x00}, // 'F'
    {0x3C,0x66,0x03,0x03,0x73,0x66,0x7C,0x00}, // 'G'
    {0x33,0x33,0x33,0x3F,0x33,0x33,0x33,0x00}, // 'H'
    {0x1E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 'I'
    {0x78,0x30,0x30,0x30,0x33,0x33,0x1E,0x00}, // 'J'
    {0x67,0x66,0x36,0x1E,0x36,0x66,0x67,0x00}, // 'K'
    {0x0F,0x06,0x06,0x06,0x46,0x66,0x7F,0x00}, // 'L'
    {0x63,0x77,0x7F,0x7F,0x6B,0x63,0x63,0x00}, // 'M'
    {0x63,0x67,0x6F,0x7B,0x73,0x63,0x63,0x00}, // 'N'
    {0x1C,0x36,0x63,0x63,0x63,0x36,0x1C,0x00}, // 'O'
    {0x3F,0x66,0x66,0x3E,0x06,0x06,0x0F,0x00}, // 'P'
    {0x1E,0x33,0x33,0x33,0x3B,0x1E,0x38,0x00}, // 'Q'
    {0x3F,0x66,0x66,0x3E,0x36,0x66,0x67,0x00}, // 'R'
    {0x1E,0x33,0x07,0x0E,0x38,0x33,0x1E,0x00}, // 'S'
    {0x3F,0x2D,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 'T'
    {0x33,0x33,0x33,0x33,0x33,0x33,0x3F,0x00}, // 'U'
    {0x33,0x33,0x33,0x33,0x33,0x1E,0x0C,0x00}, // 'V'
    {0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x00}, // 'W'
    {0x63,0x63,0x36,0x1C,0x1C,0x36,0x63,0x00}, // 'X'
    {0x33,0x33,0x33,0x1E,0x0C,0x0C,0x1E,0x00}, // 'Y'
    {0x7F,0x63,0x31,0x18,0x4C,0x66,0x7F,0x00}, // 'Z'
    {0x1E,0x06,0x06,0x06,0x06,0x06,0x1E,0x00}, // '['
    {0x03,0x06,0x0C,0x18,0x30,0x60,0x40,0x00}, // '\'
    {0x1E,0x18,0x18,0x18,0x18,0x18,0x1E,0x00}, // ']'
    {0x08,0x1C,0x36,0x63,0x00,0x00,0x00,0x00}, // '^'
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF}, // '_'
    {0x0C,0x0C,0x18,0x00,0x00,0x00,0x00,0x00}, // '`'
    {0x00,0x00,0x1E,0x30,0x3E,0x33,0x6E,0x00}, // 'a'
    {0x07,0x06,0x06,0x3E,0x66,0x66,0x3B,0x00}, // 'b'
    {0x00,0x00,0x1E,0x33,0x03,0x33,0x1E,0x00}, // 'c'
    {0x38,0x30,0x30,0x3E,0x33,0x33,0x6E,0x00}, // 'd'
    {0x00,0x00,0x1E,0x33,0x3F,0x03,0x1E,0x00}, // 'e'
    {0x1C,0x36,0x06,0x0F,0x06,0x06,0x0F,0x00}, // 'f'
    {0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x1F}, // 'g'
    {0x07,0x06,0x36,0x6E,0x66,0x66,0x67,0x00}, // 'h'
    {0x0C,0x00,0x0E,0x0C,0x0C,0x0C,0x1E,0x00}, // 'i'
    {0x30,0x00,0x30,0x30,0x30,0x33,0x33,0x1E}, // 'j'
    {0x07,0x06,0x66,0x36,0x1E,0x36,0x67,0x00}, // 'k'
    {0x0E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 'l'
    {0x00,0x00,0x33,0x7F,0x7F,0x6B,0x63,0x00}, // 'm'
    {0x00,0x00,0x1F,0x33,0x33,0x33,0x33,0x00}, // 'n'
    {0x00,0x00,0x1E,0x33,0x33,0x33,0x1E,0x00}, // 'o'
    {0x00,0x00,0x3B,0x66,0x66,0x3E,0x06,0x0F}, // 'p'
    {0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x78}, // 'q'
    {0x00,0x00,0x3B,0x6E,0x66,0x06,0x0F,0x00}, // 'r'
    {0x00,0x00,0x3E,0x03,0x1E,0x30,0x1F,0x00}, // 's'
    {0x08,0x0C,0x3E,0x0C,0x0C,0x2C,0x18,0x00}, // 't'
    {0x00,0x00,0x33,0x33,0x33,0x33,0x6E,0x00}, // 'u'
    {0x00,0x00,0x33,0x33,0x33,0x1E,0x0C,0x00}, // 'v'
    {0x00,0x00,0x63,0x6B,0x7F,0x7F,0x36,0x00}, // 'w'
    {0x00,0x00,0x63,0x36,0x1C,0x36,0x63,0x00}, // 'x'
    {0x00,0x00,0x33,0x33,0x33,0x3E,0x30,0x1F}, // 'y'
    {0x00,0x00,0x3F,0x19,0x0C,0x26,0x3F,0x00}, // 'z'
    {0x38,0x0C,0x0C,0x07,0x0C,0x0C,0x38,0x00}, // '{'
    {0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00}, // '|'
    {0x07,0x0C,0x0C,0x38,0x0C,0x0C,0x07,0x00}, // '}'
    {0x6E,0x3B,0x00,0x00,0x00,0x00,0x00,0x00}  // '~'
};

// ============================================================================
// STEP 1: INI CONFIG PARSER (CUSTOM HOTKEY MAPPING)
// ============================================================================

// Converts a string like "L1+R1+OPTIONS" into a combined controller button bitmask.
static uint32_t ParseButtonCombo(const char* str) {
    uint32_t mask = 0;
    if (strstr(str, "L1"))       mask |= ORBIS_PAD_BUTTON_L1;
    if (strstr(str, "R1"))       mask |= ORBIS_PAD_BUTTON_R1;
    if (strstr(str, "L2"))       mask |= ORBIS_PAD_BUTTON_L2;
    if (strstr(str, "R2"))       mask |= ORBIS_PAD_BUTTON_R2;
    if (strstr(str, "L3"))       mask |= ORBIS_PAD_BUTTON_L3;
    if (strstr(str, "R3"))       mask |= ORBIS_PAD_BUTTON_R3;
    if (strstr(str, "TRIANGLE")) mask |= ORBIS_PAD_BUTTON_TRIANGLE;
    if (strstr(str, "CIRCLE"))   mask |= ORBIS_PAD_BUTTON_CIRCLE;
    if (strstr(str, "CROSS"))    mask |= ORBIS_PAD_BUTTON_CROSS;
    if (strstr(str, "SQUARE"))   mask |= ORBIS_PAD_BUTTON_SQUARE;
    if (strstr(str, "OPTIONS"))  mask |= ORBIS_PAD_BUTTON_OPTIONS;
    if (strstr(str, "TOUCHPAD")) mask |= ORBIS_PAD_BUTTON_TOUCH_PAD;
    if (strstr(str, "UP"))       mask |= ORBIS_PAD_BUTTON_UP;
    if (strstr(str, "DOWN"))     mask |= ORBIS_PAD_BUTTON_DOWN;
    if (strstr(str, "LEFT"))     mask |= ORBIS_PAD_BUTTON_LEFT;
    if (strstr(str, "RIGHT"))    mask |= ORBIS_PAD_BUTTON_RIGHT;
    return mask;
}

// Reads /data/GoldHEN/plugins/trophy_unlocker.ini at startup.
// If the file doesn't exist yet, creates a default one with "menu_toggle=L3+R3".
static void LoadOrCreateConfig(void) {
    FILE* f = fopen(INI_PATH, "r");
    if (!f) {
        f = fopen(INI_PATH, "w");
        if (f) {
            fprintf(f, "[Controls]\n");
            fprintf(f, "# Supported: L1, R1, L2, R2, L3, R3, TRIANGLE, CIRCLE, CROSS, SQUARE, OPTIONS, TOUCHPAD\n");
            fprintf(f, "menu_toggle=L3+R3\n");
            fclose(f);
        }
        return;
    }

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        // Skip comments and INI section headers
        if (line[0] == '#' || line[0] == ';' || line[0] == '[') continue;

        if (strncmp(line, "menu_toggle=", 12) == 0) {
            uint32_t parsed = ParseButtonCombo(line + 12);
            if (parsed != 0) {
                g_menuToggleCombo = parsed;
            }
        }
    }
    fclose(f);
}

// ============================================================================
// STEP 2: TROPHY CONTEXT DETECTION & LOCKED TROPHY SCANNER
// ============================================================================

// Returns the game's active SceNpTrophyContext ID.
// 1. First checks if our startup hooks already captured g_context.
// 2. If not (for example, if the plugin was injected mid-game), probes context IDs
//    0 through 15 with sceNpTrophyGetGameInfo() to find the active one on the fly.
static int32_t DetectActiveTrophyContext(void) {
    int32_t cached = __atomic_load_n(&g_context, __ATOMIC_SEQ_CST);
    if (cached != TROPHY_INVALID_CONTEXT) {
        return cached;
    }

    int32_t handle = TROPHY_INVALID_HANDLE;
    if (sceNpTrophyCreateHandle(&handle) < 0) {
        return TROPHY_INVALID_CONTEXT;
    }

    SceNpTrophyGameDetails gameDetails;
    SceNpTrophyGameData gameData;
    memset(&gameDetails, 0, sizeof(gameDetails));
    memset(&gameData, 0, sizeof(gameData));
    gameDetails.size = sizeof(gameDetails); // Sony structs require .size to be set before calling
    gameData.size = sizeof(gameData);

    int32_t found = TROPHY_INVALID_CONTEXT;
    for (int32_t candidate = 0; candidate < 16; candidate++) {
        if (sceNpTrophyGetGameInfo(candidate, handle, &gameDetails, &gameData) >= 0) {
            found = candidate;
            __atomic_store_n(&g_context, found, __ATOMIC_SEQ_CST);
            break;
        }
    }

    sceNpTrophyDestroyHandle(handle);
    return found;
}

// Called right before opening the menu.
// Queries every trophy in the game, filters out already-unlocked trophies and the Platinum,
// and populates g_lockedList[] with the remaining trophies (including hidden ones).
static bool RefreshLockedTrophies(void) {
    int32_t ctx = DetectActiveTrophyContext();
    if (ctx == TROPHY_INVALID_CONTEXT) {
        return false;
    }

    int32_t handle = TROPHY_INVALID_HANDLE;
    if (sceNpTrophyCreateHandle(&handle) < 0) {
        return false;
    }

    SceNpTrophyGameDetails gameDetails;
    SceNpTrophyGameData gameData;
    memset(&gameDetails, 0, sizeof(gameDetails));
    memset(&gameData, 0, sizeof(gameData));
    gameDetails.size = sizeof(gameDetails);
    gameData.size = sizeof(gameData);

    if (sceNpTrophyGetGameInfo(ctx, handle, &gameDetails, &gameData) < 0) {
        sceNpTrophyDestroyHandle(handle);
        return false;
    }

    // Copy game title for the menu header
    strncpy(g_gameTitle, gameDetails.title, sizeof(g_gameTitle) - 1);
    g_gameTitle[sizeof(g_gameTitle) - 1] = '\0';

    // Reset list & cursor state
    g_lockedCount = 0;
    g_cursorIndex = 0;
    g_scrollOffset = 0;

    uint32_t total = gameDetails.numTrophies;
    if (total > MAX_TROPHIES) total = MAX_TROPHIES;

    for (uint32_t i = 0; i < total; i++) {
        SceNpTrophyDetails tDetails;
        SceNpTrophyData tData;
        memset(&tDetails, 0, sizeof(tDetails));
        memset(&tData, 0, sizeof(tData));
        tDetails.size = sizeof(tDetails);
        tData.size = sizeof(tData);

        if (sceNpTrophyGetTrophyInfo(ctx, handle, (int32_t)i, &tDetails, &tData) >= 0) {
            // Skip already-unlocked trophies and skip Platinum (Sony auto-unlocks Platinum
            // once all other trophies are earned; calling UnlockTrophy on Platinum returns an error)
            if (!tData.unlocked && tDetails.trophyGrade != SCE_NP_TROPHY_GRADE_PLATINUM) {
                LockedTrophyItem* item = &g_lockedList[g_lockedCount++];
                item->id = (int32_t)i;
                item->grade = tDetails.trophyGrade;
                item->hidden = tDetails.hidden;
                item->selected = false;

                // tDetails.name contains the real title even for hidden trophies
                strncpy(item->name, tDetails.name, sizeof(item->name) - 1);
                item->name[sizeof(item->name) - 1] = '\0';
            }
        }
    }

    sceNpTrophyDestroyHandle(handle);
    return true;
}

// ============================================================================
// STEP 3: SOFTWARE FRAMEBUFFER RENDERING (GOLDHEN-STYLE MENU OVERLAY)
// ============================================================================

// Fills a solid rectangle of ARGB8888 pixels directly inside the framebuffer
static void DrawRect(uint32_t* fb, uint32_t pitch, uint32_t maxW, uint32_t maxH,
                     int x, int y, int w, int h, uint32_t color) {
    for (int row = y; row < y + h; row++) {
        if (row < 0 || row >= (int)maxH) continue;
        for (int col = x; col < x + w; col++) {
            if (col < 0 || col >= (int)maxW) continue;
            fb[row * pitch + col] = color;
        }
    }
}

// Draws a single scaled 8x8 ASCII character using our embedded g_font8x8 table
static void DrawChar(uint32_t* fb, uint32_t pitch, uint32_t maxW, uint32_t maxH,
                     int x, int y, char c, uint32_t color, int scale) {
    if (c < 32 || c > 126) c = '?';
    const uint8_t* glyph = g_font8x8[c - 32];

    for (int row = 0; row < 8; row++) {
        uint8_t bits = glyph[row];
        for (int col = 0; col < 8; col++) {
            if (bits & (1 << col)) {
                DrawRect(fb, pitch, maxW, maxH,
                         x + col * scale, y + row * scale, scale, scale, color);
            }
        }
    }
}

// Draws a null-terminated string horizontally by stepping 8*scale pixels per character
static void DrawText(uint32_t* fb, uint32_t pitch, uint32_t maxW, uint32_t maxH,
                     int x, int y, const char* text, uint32_t color, int scale) {
    int curX = x;
    for (size_t i = 0; text[i] != '\0'; i++) {
        DrawChar(fb, pitch, maxW, maxH, curX, y, text[i], color, scale);
        curX += 8 * scale;
    }
}

// Converts Sony's trophy grade enum into a fixed-width label for aligned columns
static const char* GetGradeTag(int32_t grade) {
    switch (grade) {
        case SCE_NP_TROPHY_GRADE_BRONZE: return "[Bronze]";
        case SCE_NP_TROPHY_GRADE_SILVER: return "[Silver]";
        case SCE_NP_TROPHY_GRADE_GOLD:   return "[Gold]  ";
        default:                         return "[Trophy]";
    }
}

// Renders the complete GoldHEN-style centered window onto the current frame buffer
static void RenderMenuOverlay(uint32_t* fb, uint32_t pitch, uint32_t w, uint32_t h) {
    // 32-bit ARGB colors (0xAARRGGBB)
    const uint32_t COL_BG        = 0xE614161D; // Dark slate background
    const uint32_t COL_HEADER    = 0xFF1F2430; // Slightly lighter header/footer bar
    const uint32_t COL_BORDER    = 0xFFD4AF37; // Gold border trim
    const uint32_t COL_HIGHLIGHT = 0xFF2C3548; // Highlight bar behind selected row
    const uint32_t COL_TEXT      = 0xFFFFFFFF; // White text
    const uint32_t COL_GOLD      = 0xFFFFD700; // Gold highlighted text
    const uint32_t COL_DIM       = 0xFFAAAAAA; // Muted grey footer legend text

    const int scale = 2; // Scale 8x8 font to 16x16 pixels so it's easy to read on a TV
    const int boxW = 920;
    const int boxH = 540;
    const int boxX = ((int)w - boxW) / 2;
    const int boxY = ((int)h - boxH) / 2;

    // 1. Draw outer gold border, background panel, and top header bar
    DrawRect(fb, pitch, w, h, boxX - 2, boxY - 2, boxW + 4, boxH + 4, COL_BORDER);
    DrawRect(fb, pitch, w, h, boxX, boxY, boxW, boxH, COL_BG);
    DrawRect(fb, pitch, w, h, boxX, boxY, boxW, 56, COL_HEADER);

    // 2. Draw header text with game title and locked count
    char headerText[160];
    snprintf(headerText, sizeof(headerText), "TROPHY UNLOCKER | %s (%d Locked)", g_gameTitle, g_lockedCount);
    DrawText(fb, pitch, w, h, boxX + 20, boxY + 20, headerText, COL_GOLD, scale);

    // 3. Draw up to MAX_VISIBLE_ROWS locked trophies starting from g_scrollOffset
    int listY = boxY + 76;
    if (g_lockedCount == 0) {
        DrawText(fb, pitch, w, h, boxX + 24, listY + 40, "All trophies are already unlocked!", COL_TEXT, scale);
    } else {
        for (int row = 0; row < MAX_VISIBLE_ROWS; row++) {
            int idx = g_scrollOffset + row;
            if (idx >= g_lockedCount) break;

            LockedTrophyItem* item = &g_lockedList[idx];
            int rowY = listY + (row * 32);

            // Draw highlight bar behind whichever trophy the cursor is currently on
            if (idx == g_cursorIndex) {
                DrawRect(fb, pitch, w, h, boxX + 10, rowY - 4, boxW - 20, 28, COL_HIGHLIGHT);
            }

            char line[160];
            snprintf(line, sizeof(line), "%s [%c] %s %s",
                     (idx == g_cursorIndex) ? ">" : " ",
                     item->selected ? 'X' : ' ',
                     GetGradeTag(item->grade),
                     item->name);

            // Truncate long names with "..." so text never overflows the right edge
            if (strlen(line) > 53) {
                line[50] = '.';
                line[51] = '.';
                line[52] = '.';
                line[53] = '\0';
            }

            DrawText(fb, pitch, w, h, boxX + 20, rowY, line,
                     (idx == g_cursorIndex) ? COL_GOLD : COL_TEXT, scale);
        }
    }

    // 4. Draw bottom footer bar with button instructions
    DrawRect(fb, pitch, w, h, boxX, boxY + boxH - 52, boxW, 52, COL_HEADER);
    DrawText(fb, pitch, w, h, boxX + 20, boxY + boxH - 34,
             "[X] Toggle   [Square] All/None   [Triangle] Unlock   [O] Close", COL_DIM, scale);
}

// ============================================================================
// STEP 4: MENU INPUT NAVIGATION
// ============================================================================

// Processes controller button presses while the menu is open.
// Uses edge detection (buttons & ~prevButtons) so holding a button down doesn't
// scroll or toggle 60 times per second.
static void HandleMenuInput(uint32_t buttons) {
    static uint32_t prevButtons = 0;
    uint32_t newlyPressed = buttons & ~prevButtons;
    prevButtons = buttons;

    // Circle closes the menu without unlocking anything
    if (newlyPressed & ORBIS_PAD_BUTTON_CIRCLE) {
        g_menuOpen = false;
        return;
    }

    if (g_lockedCount <= 0) return;

    if (newlyPressed & ORBIS_PAD_BUTTON_UP) {
        // Move cursor up (wraps around to bottom)
        g_cursorIndex = (g_cursorIndex > 0) ? (g_cursorIndex - 1) : (g_lockedCount - 1);
    } else if (newlyPressed & ORBIS_PAD_BUTTON_DOWN) {
        // Move cursor down (wraps around to top)
        g_cursorIndex = (g_cursorIndex + 1) % g_lockedCount;
    } else if (newlyPressed & ORBIS_PAD_BUTTON_CROSS) {
        // Toggle [X] checkbox on highlighted trophy
        g_lockedList[g_cursorIndex].selected = !g_lockedList[g_cursorIndex].selected;
    } else if (newlyPressed & ORBIS_PAD_BUTTON_SQUARE) {
        // If any trophy is unchecked, check all; otherwise uncheck all
        bool anyUnselected = false;
        for (int i = 0; i < g_lockedCount; i++) {
            if (!g_lockedList[i].selected) {
                anyUnselected = true;
                break;
            }
        }
        for (int i = 0; i < g_lockedCount; i++) {
            g_lockedList[i].selected = anyUnselected;
        }
    } else if (newlyPressed & ORBIS_PAD_BUTTON_TRIANGLE) {
        // Close menu immediately and signal BackgroundThread to unlock selected items
        g_menuOpen = false;
        g_startUnlock = true;
    }

    // Adjust scroll window so the highlighted row stays visible on screen
    if (g_cursorIndex < g_scrollOffset) {
        g_scrollOffset = g_cursorIndex;
    } else if (g_cursorIndex >= g_scrollOffset + MAX_VISIBLE_ROWS) {
        g_scrollOffset = g_cursorIndex - MAX_VISIBLE_ROWS + 1;
    }
}

// ============================================================================
// STEP 5: HOOK IMPLEMENTATIONS
// HOOK_CONTINUE calls Sony's original function so the game behaves normally,
// while letting us inspect/modify inputs or outputs before or after.
// ============================================================================

// Captures the trophy context handle when the game creates it at startup
int32_t sceNpTrophyCreateContext_hook(int32_t* context, int32_t userId, uint32_t serviceLabel, uint64_t options) {
    int32_t res = HOOK_CONTINUE(sceNpTrophyCreateContext, int32_t (*)(int32_t*, int32_t, uint32_t, uint64_t), context, userId, serviceLabel, options);
    if (res >= 0 && context != NULL && *context != TROPHY_INVALID_CONTEXT) {
        __atomic_store_n(&g_context, *context, __ATOMIC_SEQ_CST);
    }
    return res;
}

// Backup capture when the game registers its trophy context
int32_t sceNpTrophyRegisterContext_hook(int32_t context, int32_t handle, uint64_t options) {
    if (context != TROPHY_INVALID_CONTEXT) {
        __atomic_store_n(&g_context, context, __ATOMIC_SEQ_CST);
    }
    return HOOK_CONTINUE(sceNpTrophyRegisterContext, int32_t (*)(int32_t, int32_t, uint64_t), context, handle, options);
}

// Backup capture if the game queries game trophy info
int32_t sceNpTrophyGetGameInfo_hook(int32_t context, int32_t handle, void* details, void* data) {
    if (context != TROPHY_INVALID_CONTEXT) {
        __atomic_store_n(&g_context, context, __ATOMIC_SEQ_CST);
    }
    return HOOK_CONTINUE(sceNpTrophyGetGameInfo, int32_t (*)(int32_t, int32_t, void*, void*), context, handle, details, data);
}

// Backup capture if the game checks trophy unlock states
int32_t sceNpTrophyGetTrophyUnlockState_hook(int32_t context, int32_t handle, void* flags, void* count) {
    if (context != TROPHY_INVALID_CONTEXT) {
        __atomic_store_n(&g_context, context, __ATOMIC_SEQ_CST);
    }
    return HOOK_CONTINUE(sceNpTrophyGetTrophyUnlockState, int32_t (*)(int32_t, int32_t, void*, void*), context, handle, flags, count);
}

// Clears our saved context if the game shuts down its trophy system
int32_t sceNpTrophyDestroyContext_hook(int32_t context) {
    if (context == __atomic_load_n(&g_context, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&g_context, TROPHY_INVALID_CONTEXT, __ATOMIC_SEQ_CST);
    }
    return HOOK_CONTINUE(sceNpTrophyDestroyContext, int32_t (*)(int32_t), context);
}

// Intercepts controller polling every frame:
// 1. Checks if the user pressed the custom menu toggle hotkey (e.g., L3 + R3).
// 2. While the menu is open, routes buttons to HandleMenuInput() and zeroes out
//    pData->buttons so the game ignores controller presses until the menu closes.
int32_t scePadReadState_hook(int32_t handle, OrbisPadData* pData) {
    int32_t res = HOOK_CONTINUE(scePadReadState, int32_t (*)(int32_t, OrbisPadData*), handle, pData);
    if (res == 0 && pData != NULL) {
        static bool comboWasHeld = false;
        bool comboHeld = ((pData->buttons & g_menuToggleCombo) == g_menuToggleCombo);

        if (comboHeld && !comboWasHeld) {
            if (!g_menuOpen) {
                if (RefreshLockedTrophies()) {
                    g_menuOpen = true;
                } else {
                    Notify(NOTIFY_ICON, "Trophy context not ready yet.");
                }
            } else {
                g_menuOpen = false;
            }
        }
        comboWasHeld = comboHeld;

        if (g_menuOpen) {
            HandleMenuInput(pData->buttons);
            pData->buttons = 0; // Block game from seeing button presses while menu is open
        }
    }
    return res;
}

// Intercepts VideoOut buffer registration at game boot to record the memory pointers
// and dimensions (width, height, pitch) of the game's display framebuffers.
int32_t sceVideoOutRegisterBuffers_hook(int32_t handle, int32_t startIndex, void* const* addresses,
                                        int32_t bufferNum, const OrbisVideoOutBufferAttribute* attribute) {
    int32_t res = HOOK_CONTINUE(sceVideoOutRegisterBuffers,
        int32_t (*)(int32_t, int32_t, void* const*, int32_t, const OrbisVideoOutBufferAttribute*),
        handle, startIndex, addresses, bufferNum, attribute);

    if (res >= 0 && addresses != NULL && attribute != NULL) {
        g_fbWidth = attribute->width;
        g_fbHeight = attribute->height;
        g_fbPitch = attribute->pitchInPixel;

        for (int32_t i = 0; i < bufferNum; i++) {
            int32_t idx = startIndex + i;
            if (idx >= 0 && idx < MAX_FRAMEBUFFERS) {
                g_buffers[idx].address = addresses[i];
                g_buffers[idx].width = attribute->width;
                g_buffers[idx].height = attribute->height;
                g_buffers[idx].pitch = attribute->pitchInPixel;
                g_buffers[idx].valid = (addresses[i] != NULL);
            }
        }
    }
    return res;
}

// Called right before the PS4 flips a completed frame buffer onto the TV.
// If g_menuOpen is true, we draw our menu pixels onto that buffer right before display.
int32_t sceVideoOutSubmitFlip_hook(int32_t handle, int32_t bufferIndex, int32_t flipMode, int64_t flipArg) {
    if (g_menuOpen && bufferIndex >= 0 && bufferIndex < MAX_FRAMEBUFFERS && g_buffers[bufferIndex].valid) {
        RenderMenuOverlay((uint32_t*)g_buffers[bufferIndex].address,
                          g_buffers[bufferIndex].pitch,
                          g_buffers[bufferIndex].width,
                          g_buffers[bufferIndex].height);
    }
    return HOOK_CONTINUE(sceVideoOutSubmitFlip,
        int32_t (*)(int32_t, int32_t, int32_t, int64_t),
        handle, bufferIndex, flipMode, flipArg);
}

// ============================================================================
// STEP 6: ASYNCHRONOUS BACKGROUND WORKER THREAD
// ============================================================================

// Runs on BackgroundThread (never on the render/pad thread) so that unlocking
// multiple trophies never freezes or stutters the game.
static void UnlockSelectedTrophies(void) {
    int32_t ctx = DetectActiveTrophyContext();
    if (ctx == TROPHY_INVALID_CONTEXT) {
        Notify(NOTIFY_ICON, "Error: Lost trophy context.");
        return;
    }

    int selectedTotal = 0;
    for (int i = 0; i < g_lockedCount; i++) {
        if (g_lockedList[i].selected) selectedTotal++;
    }

    if (selectedTotal == 0) {
        Notify(NOTIFY_ICON, "No trophies selected.");
        return;
    }

    Notify(NOTIFY_ICON, "Unlocking %d selected trophies...", selectedTotal);

    int32_t myHandle = TROPHY_INVALID_HANDLE;
    if (sceNpTrophyCreateHandle(&myHandle) >= 0) {
        int32_t platId = TROPHY_INVALID_ID;
        int unlockedCount = 0;

        for (int i = 0; i < g_lockedCount; i++) {
            if (__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST)) break;
            if (!g_lockedList[i].selected) continue;

            int32_t res = sceNpTrophyUnlockTrophy(ctx, myHandle, g_lockedList[i].id, &platId);
            if (res >= 0) {
                unlockedCount++;
                sceKernelUsleep(200000); // 200ms pause so PS4 trophy banners pop smoothly
            }
        }

        Notify(NOTIFY_ICON, "Unlocked %d / %d trophies!", unlockedCount, selectedTotal);
        sceNpTrophyDestroyHandle(myHandle);
    } else {
        Notify(NOTIFY_ICON, "Failed to create trophy handle.");
    }
}

// Entry point for our background thread created in module_start().
// Loads the INI config once, then waits for g_startUnlock to become true.
void* BackgroundThread(void* arg) {
    LoadOrCreateConfig();

    while (!__atomic_load_n(&g_abort, __ATOMIC_SEQ_CST)) {
        if (g_startUnlock) {
            g_startUnlock = false;
            UnlockSelectedTrophies();
        }
        sceKernelUsleep(100000); // Sleep 100ms between checks to use ~0% CPU
    }
    return NULL;
}

// ============================================================================
// STEP 7: MODULE ENTRY & EXIT (PS4 PRX LIFECYCLE)
// ============================================================================

// Called automatically by GoldHEN when the PRX plugin loads into the game process.
int32_t attr_module_hidden module_start(size_t argc, const void* args) {
    // Ensure libSceNpTrophy.sprx is loaded in memory before placing hooks on it
    sceSysmoduleLoadModule(ORBIS_SYSMODULE_NP_TROPHY);

    // Install all function detours
    HOOK(sceNpTrophyCreateContext);
    HOOK(sceNpTrophyRegisterContext);
    HOOK(sceNpTrophyGetGameInfo);
    HOOK(sceNpTrophyGetTrophyUnlockState);
    HOOK(sceNpTrophyDestroyContext);
    HOOK(scePadReadState);
    HOOK(sceVideoOutRegisterBuffers);
    HOOK(sceVideoOutSubmitFlip);

    // Start our background worker thread
    scePthreadCreate(&g_pollThread, NULL, BackgroundThread, NULL, "TrophyUnlockerBG");
    return 0;
}

// Called automatically by GoldHEN when the game closes or the plugin unloads.
// Must unhook all functions and join threads cleanly so the game doesn't crash on exit.
int32_t attr_module_hidden module_stop(size_t argc, const void* args) {
    __atomic_store_n(&g_abort, 1, __ATOMIC_SEQ_CST);
    g_menuOpen = false;

    // Remove all function detours
    UNHOOK(sceNpTrophyCreateContext);
    UNHOOK(sceNpTrophyRegisterContext);
    UNHOOK(sceNpTrophyGetGameInfo);
    UNHOOK(sceNpTrophyGetTrophyUnlockState);
    UNHOOK(sceNpTrophyDestroyContext);
    UNHOOK(scePadReadState);
    UNHOOK(sceVideoOutRegisterBuffers);
    UNHOOK(sceVideoOutSubmitFlip);

    // Wait for background thread to exit before unloading PRX memory
    if (g_pollThread != NULL) {
        scePthreadJoin(g_pollThread, NULL);
        g_pollThread = NULL;
    }
    return 0;
}
