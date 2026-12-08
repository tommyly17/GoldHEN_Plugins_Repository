#pragma once

#include <stdbool.h>
#include <stdint.h>

#define TROPHY_INVALID_CONTEXT (-1)
#define TROPHY_INVALID_HANDLE  (-1)
#define TROPHY_INVALID_ID      (-1)
#define MAX_TROPHY_SCAN        128
#define WEB_PORT               8765
#define NOTIFY_ICON            "cxml://psnotification/tex_icon_system"

extern volatile int32_t g_context;
extern volatile int32_t g_notifiedCapture;
extern volatile int32_t g_abort;

void HandleHttpClient(int clientSock);
