#pragma once
/*
Purpose: Find what pushes the heap lowest. Call heapCheckpoint("step") after
each memory-hungry step (TLS fetches, JSON parsing, web requests); when the
all-time minimum free heap has dropped since the last checkpoint, the step
just finished is logged as the culprit.
*/
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include "utils/TelnetLogger.h"
#include "utils/TlsArena.h"

// Whether there is room for a TLS connection now. The framework's mbedTLS is
// built with fixed 16 KB in/out buffers, so a handshake briefly needs 60-65
// KB of heap whatever the request; starting one with less free risks
// starving everything else (the web server, Wi-Fi). Callers defer instead:
// weather updates later, a route appears a fetch or two later.
// True while the main loop is fetching (positions, routes, weather): the web
// server takes no new requests then, so a TLS handshake never competes with
// a web reply for heap. Set for a scope with NetBusy.
inline portMUX_TYPE  g_netMux = portMUX_INITIALIZER_UNLOCKED;
inline volatile int  g_netBusyDepth = 0;
inline volatile bool g_netBusy = false;
// A firmware upload is streaming in (web task): the main loop skips its
// fetches and closes the feed's TLS session, so the upload has the memory
// and the network to itself (with a fetch alongside, it could stall).
inline volatile bool g_updating = false;
inline volatile bool g_feedPaused = false;   // set by the main loop once it has stopped for the upload
// The web task is answering a request (its socket buffers and reply are on
// the heap). The main loop's fetches wait for it, as it waits for them: the
// two together ran the heap dry with a phone on the live preview (8.1).
inline volatile bool g_webBusy = false;

inline bool webTryEnterBusy()
{
    portENTER_CRITICAL(&g_netMux);
    if (g_netBusy) { portEXIT_CRITICAL(&g_netMux); return false; }
    g_webBusy = true;
    portEXIT_CRITICAL(&g_netMux);
    return true;
}

inline void webLeaveBusy()
{
    portENTER_CRITICAL(&g_netMux);
    g_webBusy = false;
    portEXIT_CRITICAL(&g_netMux);
}

struct NetBusy
{
    NetBusy()
    {
        portENTER_CRITICAL(&g_netMux);
        ++g_netBusyDepth;
        g_netBusy = true;   // no new web requests from here ...
        portEXIT_CRITICAL(&g_netMux);
        for (int i = 0; i < 200 && g_webBusy; ++i) delay(20);   // ... and the one in hand finishes (4 s at most)
    }
    ~NetBusy()
    {
        portENTER_CRITICAL(&g_netMux);
        if (g_netBusyDepth > 0) --g_netBusyDepth;
        g_netBusy = g_netBusyDepth > 0;
        portEXIT_CRITICAL(&g_netMux);
    }
};

// The one long-lived TLS session (adsb.lol's, kept open between fetches)
// registers how to close it; any other TLS user that finds too little heap
// closes it first and tries again. It reopens on the next position fetch.
inline void (*g_tlsReleaser)() = nullptr;
// Since when the feed has been put off for want of memory (0: it hasn't).
// The main loop restarts the board when this lasts (9.1.4: the self-heal
// looks at the outcome, not at heap figures that can miss it).
inline unsigned long g_feedDeferredSinceMs = 0;

inline bool tlsAffordable(const char *what)
{
    // The two record buffers come from utils/TlsArena; the heap only needs
    // room for the handshake's own working memory.
    // Measured on the board (9.1.4, TlsArena::largestSmall): the largest
    // piece a handshake asks the heap for is 2.3 KB, and a handshake takes
    // about 16.5 KB in all. 30 KB and 8 KB (until 9.1.3) were guesses the
    // board, idling at 28-32 KB free, often failed: no feed for minutes,
    // then a self-heal restart.
    static constexpr uint32_t kMinFree = 22000, kMinBlock = 4096;
    auto room = [] { return TlsArena::slotsFree() && ESP.getFreeHeap() >= kMinFree && ESP.getMaxAllocHeap() >= kMinBlock; };
    const bool feed = strncmp(what, "adsb", 4) == 0;   // the position feed (adsb.fi, adsb.lol)
    if (room()) { if (feed) g_feedDeferredSinceMs = 0; return true; }
    if (g_tlsReleaser)
    {
        Log.printf("Heap: closing the feed connection for %s\n", what);
        g_tlsReleaser();
        if (room()) { if (feed) g_feedDeferredSinceMs = 0; return true; }
    }
    if (feed && !g_feedDeferredSinceMs) { const unsigned long t = millis(); g_feedDeferredSinceMs = t ? t : ~0UL; }
    static unsigned long lastLog = 0;
    if (millis() - lastLog > 60000)
    {
        lastLog = millis();
        Log.printf("Heap: %u free, deferring %s\n", (unsigned)ESP.getFreeHeap(), what);
    }
    return false;
}

inline void heapCheckpoint(const char *stage)
{
    static uint32_t low = UINT32_MAX;
    const uint32_t m = ESP.getMinFreeHeap();
    if (m >= low) return;
    if (low != UINT32_MAX)
        Log.printf("Heap: new low %u after %s (free now %u, largest block %u)\n",
                   (unsigned)m, stage, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
    low = m;
}
