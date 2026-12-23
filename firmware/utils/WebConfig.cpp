/*
Purpose: WebConfig — minimal HTTP server, config API, and log streaming.
Uses WiFiServer/WiFiClient (already a project dependency) instead of the
WebServer library to avoid framework include-path issues.
*/
#include "utils/Notify.h"
#include "utils/WebConfig.h"
#include "utils/WebPage.h"   // the page, compressed (scripts/gen_webpage.py)
#include "utils/Logbook.h"
#include "utils/TelnetLogger.h"
#include "utils/WifiProvisioner.h"
#include "utils/StageTrace.h"
#include "utils/ImageCheck.h"
#include "utils/Ota.h"
#include "utils/Health.h"
#include "utils/Liveries.h"
#include "config/RuntimeConfig.h"
#include "config/Airport.h"
#include <LittleFS.h>
#include "adapters/NeoMatrixDisplay.h"
#include <ArduinoJson.h>
#include <WiFi.h>
#include <Update.h>
#include <Preferences.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <math.h>
#include <memory>
#include <new>
#include "utils/HeapWatch.h"
#include "utils/HttpRequest.h"
#include "utils/TlsArena.h"
#include "utils/Storage.h"
#include "adapters/LocalLogoStore.h"
#include <vector>

WebConfig g_webConfig;

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

void WebConfig::loadToken()
{
    Preferences p;
    p.begin("fw_auth", false);
    String t = p.getString("token", "");
    if (t.length() != 9)
    {
        // XXXX-XXXX from letters and digits that can't be mixed up on the panel.
        static const char kChars[] = "ACDEFGHJKMNPQRTUVWXY34679";
        char buf[10];
        for (int i = 0; i < 9; ++i) buf[i] = i == 4 ? '-' : kChars[esp_random() % (sizeof(kChars) - 1)];
        buf[9] = '\0';
        t = buf;
        p.putString("token", t);
        Log.println("WebConfig: made the web page code (shown on the panel when asked)");
    }
    p.end();
    strlcpy(_token, t.c_str(), sizeof(_token));
}

String WebConfig::header(const String &raw, const char *name)
{
    return HttpRequest::header(raw, name);
}


bool WebConfig::tokenMatches(const String &supplied) const
{
    const size_t expectedLen = strlen(_token);
    if (expectedLen == 0 || supplied.length() != expectedLen) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < expectedLen; ++i)
        diff |= (uint8_t)(supplied[i] ^ _token[i]);
    return diff == 0;
}

bool WebConfig::hostAllowed(const String &hostPort)
{
    String host = hostPort;
    const int colon = host.indexOf(':');
    if (colon >= 0) host = host.substring(0, colon);
    host.toLowerCase();
    if (host == "glideslope.local" || host == "glideslope" || host == WiFi.localIP().toString())
        return true;
    if ((WiFi.getMode() & WIFI_AP) && host == WiFi.softAPIP().toString())
        return true;
    return false;
}

bool WebConfig::needsToken(const String &p)
{
    return p == "/api/update" || p == "/api/update/github" || p == "/api/liveries" || p == "/api/airport" || p == "/api/logo" || p == "/api/airport/reset" || p == "/api/config" ||
           p == "/api/config/reset" || p == "/api/restart" || p == "/api/wifi/reset" ||
           p == "/api/coredump/erase" || p == "/api/notify/test";
}

void WebConfig::begin(uint16_t port)
{
    if (!_displayMutex) _displayMutex = xSemaphoreCreateMutex();
    loadToken();
    _server = WiFiServer(port);
    _server.begin();
    Log.printf("WebConfig: UI at http://%s/\n", WiFi.localIP().toString().c_str());
}

void WebConfig::loop()
{
    StageTrace::mark(StageTrace::Web, StageTrace::WebAccept);
    // While the main loop is in a TLS handshake the heap briefly drops by
    // 60-70 KB; serving a request then (its buffers, the reply) could leave
    // the handshake short. New requests wait in the backlog until it passes.
    static unsigned long lowSinceMs = 0;   // since when the heap has been too low to serve (0: it isn't)
    const bool low = ESP.getFreeHeap() < kMinHeapToServe;
    if (!low) lowSinceMs = 0;
    else if (!lowSinceMs) lowSinceMs = millis() | 1;
    if (g_netBusy || low || !webTryEnterBusy())
    {
        StageTrace::mark(StageTrace::Web, StageTrace::WebAccept, g_netBusy ? 1 : 2);   // standing aside, and why
        // Short of heap for 5 s: turn waiting browsers away rather than leave
        // them queued. Each holds memory in the network stack until answered,
        // so left waiting they kept the heap low and the page unanswered for
        // minutes on end (9.1.4). Not on the brief dips of a handshake: that
        // turned away one status check in six. The browser tries again.
        if (!g_netBusy && lowSinceMs && millis() - lowSinceMs > 5000)
            if (WiFiClient waiting = _server.accept()) waiting.stop();
        delay(20);
        return;
    }
    struct Busy { ~Busy() { webLeaveBusy(); } } busy;   // already entered atomically above
    WiFiClient client = _server.accept();
    if (!client) { StageTrace::mark(StageTrace::Web, StageTrace::WebIdle); return; }
    ++_requests;
    // Accepted sockets block with no limit by default: a browser that stops
    // reading (background tab, phone asleep) would hang the web task. Bound
    // every send/receive on this connection to 3 s.
    client.setTimeout(3);
    StageTrace::mark(StageTrace::Web, StageTrace::WebReadRequest);

    // ── Read request headers (until CRLFCRLF) ─────────────────────────────
    String raw;
    raw.reserve(1024);   // a phone's headers run past 512; past the reserve each byte was a realloc (9.1.4)
    bool headersRead = false;
    unsigned long t0 = millis();
    char hbuf[256];
    while (client.connected() && millis() - t0 < 2000 && !headersRead)
    {
        int avail = client.available();
        if (avail > 0)
        {
            // Read up to CRLFCRLF cleanly (byte-by-byte only near end? No: small peek/read loop).
            // Never read past the header boundary into the POST body.
            while (client.available() && !headersRead)
            {
                const char ch = (char)client.read();
                raw += ch;
                if (raw.endsWith("\r\n\r\n")) headersRead = true;
                else if (raw.length() > 4096) { client.stop(); return; }
            }
        }
        else delay(1);
    }
    (void)hbuf;
    if (!headersRead) { client.stop(); return; }

    // ── Parse request line ─────────────────────────────────────────────────
    HttpRequest::Line line;
    if (!HttpRequest::parseLine(raw, line)) { client.stop(); return; }
    Req r;
    r.method = line.method;
    r.path   = line.path;
    r.query  = line.query;

    // ── Who is asking ──────────────────────────────────────────────────────
    if (!hostAllowed(header(raw, "Host")))
    {
        sendHttp(client, 403, "text/plain", "Unknown host: use http://glideslope.local/ or the board's address");
        client.stop();
        return;
    }
    const String suppliedTok = header(raw, "X-Glideslope-Token");
    const bool tokOk = tokenMatches(suppliedTok);
    if (r.method == "POST")
    {
        const String origin = header(raw, "Origin");
        const bool sameOrigin = !origin.length() || origin.equalsIgnoreCase("http://" + header(raw, "Host"));
        if (!sameOrigin || header(raw, "X-Glideslope") != "1")
        {
            sendHttp(client, 403, "application/json", "{\"ok\":false,\"error\":\"not from this board's page\"}");
            client.stop();
            return;
        }
        if (r.path == "/api/token/show")
        {
            // At most every 20 s: someone at the board reads it off the panel.
            if (!_tokenShownMs || millis() - _tokenShownMs > 20000)
            {
                const unsigned long t = millis();
                _tokenShownMs = t ? t : ~0UL;
                char msg[20];
                snprintf(msg, sizeof(msg), "CODE %s", _token);
                requestPanelMessage(msg, 30000);
            }
            sendHttp(client, 200, "application/json", "{\"ok\":true}");
            client.stop();
            return;
        }
        r.allowUnsigned = header(raw, "X-Glideslope-Unsigned") == "1";
        if (needsToken(r.path))
        {
            const unsigned long nowMs = millis();
            if (_authLockUntilMs && (long)(nowMs - _authLockUntilMs) < 0)
            {
                sendHttp(client, 429, "application/json", "{\"ok\":false,\"error\":\"too many wrong codes; try again shortly\"}");
                client.stop();
                return;
            }
            if (!tokOk)
            {
                if (suppliedTok.length() > 0)
                {
                    if (_authFails < 8) ++_authFails;
                    static const uint16_t kBackoffMs[] = {1000, 2000, 5000, 15000, 30000};
                    const uint16_t wait = kBackoffMs[min((int)_authFails - 1, 4)];
                    _authLockUntilMs = (nowMs + wait) ? (nowMs + wait) : 1UL;
                }
                sendHttp(client, 401, "application/json", "{\"ok\":false,\"error\":\"code needed\"}");
                client.stop();
                return;
            }
            _authFails = 0;
            _authLockUntilMs = 0;
        }
    }

    // ── Read POST body (Content-Length driven) ─────────────────────────────
    if (r.method == "POST")
    {
        const long cl = HttpRequest::contentLength(raw);
        const bool streaming = (r.path == "/api/update" || r.path == "/api/airport" || r.path == "/api/logo");
        const bool expectsBody = (r.path == "/api/config" || r.path == "/api/liveries");
        if (cl < 0)
        {
            if (expectsBody)
            {
                sendHttp(client, 411, "application/json", "{\"ok\":false,\"error\":\"Content-Length required\"}");
                client.stop();
                return;
            }
        }
        else if (!streaming && cl >= 8192)
        {
            sendHttp(client, 413, "application/json", "{\"ok\":false,\"error\":\"request too large\"}");
            client.stop();
            return;
        }
        else
        {
            int bodyLen = (int)cl;
            r.contentLength = bodyLen;
            if (streaming) bodyLen = 0;
            if (bodyLen > 0)
            {
                r.body.reserve(bodyLen + 1);
                unsigned long bt = millis();
                uint8_t bchunk[256];
                while ((int)r.body.length() < bodyLen && client.connected() && millis() - bt < 3000)
                {
                    const int avail = client.available();
                    if (avail > 0)
                    {
                        const int want = min((int)sizeof(bchunk), min(avail, bodyLen - (int)r.body.length()));
                        const int n = client.read(bchunk, want);
                        if (n > 0) r.body.concat((const char *)bchunk, n);
                    }
                    else delay(1);
                }
                if ((int)r.body.length() < bodyLen)
                {
                    sendHttp(client, 408, "application/json", "{\"ok\":false,\"error\":\"request timed out\"}");
                    client.stop();
                    return;
                }
            }
        }
    }

    // ── Route ──────────────────────────────────────────────────────────────
    // Path length identifies the route in hang reports (1 = page, 10 = frame,
    // 11 = config, 12 = display, 8 = log, 14+ = demo).
    StageTrace::mark(StageTrace::Web, StageTrace::WebHandle, (uint8_t)r.path.length());
    // Any demo: night watch stands aside so it can be seen at night.
    if (r.path.startsWith("/api/demo/") && r.path != "/api/demo/nightwatch") noteWebDemo();
    if      (r.path == "/"                  && r.method == "GET")  handleRoot(client, header(raw, "If-None-Match") == kHtmlPageEtag);
    else if (r.path == "/api/config"        && r.method == "GET")  handleGetConfig(client, tokOk);
    else if (r.path == "/api/config"        && r.method == "POST") handlePostConfig(client, r);
    else if (r.path == "/api/config/reset"  && r.method == "POST") handleResetConfig(client);
    else if (r.path == "/api/restart"       && r.method == "POST") handleRestart(client);
    else if (r.path == "/api/wifi/reset"    && r.method == "POST") handleWifiReset(client);
    else if (r.path == "/api/log"           && r.method == "GET")  handleGetLog(client, r);
    else if (r.path == "/api/display"       && r.method == "GET")  handleGetDisplay(client);
    else if (r.path == "/api/frame"         && r.method == "GET")  handleGetFrame(client, r);
    else if (r.path == "/api/status"        && r.method == "GET")  handleGetStatus(client);
    else if (r.path == "/api/health"        && r.method == "GET")  { String body; Health::json(body); sendHttp(client, 200, "application/json", body); }
    else if (r.path == "/api/update"        && r.method == "POST") handleUpdate(client, r.contentLength, r.allowUnsigned);
    else if (r.path == "/api/update/github" && r.method == "POST")
    {
        // One tap (8.2): the main loop downloads and installs it.
        const bool ok = Ota::request(qparam(r.query, "tag").c_str());
        sendHttp(client, ok ? 200 : 400, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"not a release tag\"}");
    }
    else if (r.path == "/api/airport"       && r.method == "POST") handleAirport(client, r.contentLength);
    else if (r.path == "/api/airport/reset" && r.method == "POST") handleAirportReset(client);
    else if (r.path == "/api/demo/showcase" && r.method == "POST") { requestShowcase(qparam(r.query, "look").c_str()); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/takeoff"  && r.method == "POST") { requestTakeoffDemo(); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/squawk"   && r.method == "POST") { requestAlertDemo(); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/sky"      && r.method == "POST") { const String look = qparam(r.query, "look"); requestSkyPreview(look.length() ? look.c_str() : "night"); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/runway"   && r.method == "POST") { requestRunwayChangeDemo(); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/weather"  && r.method == "POST") { const String look = qparam(r.query, "look"); if (look.length()) requestSkyPreview(look.c_str(), false); requestScreenPreview(4, 10000); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/arrivals" && r.method == "POST") { requestScreenPreview(3, 10000); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/sprites"  && r.method == "POST") { requestSpriteGallery(10000); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/splash"   && r.method == "POST") { requestSplashPreview(10000); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/map"      && r.method == "POST") { requestMapPreview(30000); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/stats"    && r.method == "POST") { requestScreenPreview(1, 24000); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/overhead" && r.method == "POST") { requestOverheadDemo(); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/globe"    && r.method == "POST") { requestScreenPreview(6, 12000); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/lineup"   && r.method == "POST") { requestScreenPreview(8, 12000); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/coredump"      && r.method == "GET")
    {
        static char text[300];
        String body = "{\"present\":false}";
        if (StageTrace::coreDump(text, sizeof(text)))
        {
            JsonDocument d;
            d["present"] = true;
            d["summary"] = text;
            // The build that crashed: this one, or one since replaced (the
            // backtrace then needs that build's firmware.elf to decode).
            char elf[24];
            const bool same = StageTrace::coreDumpFromThisBuild(elf, sizeof(elf));
            d["built"]   = same ? __DATE__ " " __TIME__ : "an earlier build";
            d["elf"]     = elf;
            d["this_build"] = same;
            body = "";
            serializeJson(d, body);
        }
        sendHttp(client, 200, "application/json", body);
    }
    else if (r.path == "/api/logos"          && r.method == "GET")
    {
        String body = String("{\"count\":") + LogoBook::count() + ",\"missing\":" + LogoBook::missingJson() + "}";
        sendHttp(client, 200, "application/json", body);
    }
    else if (r.path == "/api/logo"           && r.method == "POST") handleLogo(client, r);
    else if (r.path == "/api/coredump/erase" && r.method == "POST") { StageTrace::eraseCoreDump(); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/notify/test"   && r.method == "POST")
    {
        Notify::post(Notify::Test, 3, "white_check_mark", "Glideslope", "Test from %s: notifications are working.", g_airport.name);
        sendHttp(client, 200, "application/json", g_config.ntfy_topic[0] ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"no topic set\"}");
    }
    else if (r.path == "/api/demo/holding"  && r.method == "POST") { requestScreenPreview(5, 10000); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/clock"    && r.method == "POST") { requestScreenPreview(2, 10000); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/nightwatch" && r.method == "POST") { requestScreenPreview(9, 20000); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/summary"  && r.method == "POST") { requestScreenPreview(7, 15000); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/year"     && r.method == "POST") { requestScreenPreview(10, 20000); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/blackbox"           && r.method == "GET") Health::writeBlackBox(client);
    else if (r.path == "/api/history/days"       && r.method == "GET") Logbook::writeDaysCsv(client);
    else if (r.path == "/api/history/events"     && r.method == "GET") Logbook::writeEventsCsv(client);
    else if (r.path == "/api/history/collection" && r.method == "GET") Logbook::writeCollectionCsv(client);
    else if (r.path == "/api/history/airframes"  && r.method == "GET") Logbook::writeAirframesCsv(client);
    else if (r.path == "/api/history/airframe-counts" && r.method == "GET") Logbook::writeAirframeCountsCsv(client);
    else if (r.path == "/api/liveries"           && r.method == "GET") { String t; Liveries::read(t); sendHttp(client, 200, "text/plain; charset=utf-8", t); }
    else if (r.path == "/api/liveries"           && r.method == "POST")
    {
        const bool ok = Liveries::write(r.body);
        sendHttp(client, ok ? 200 : 400, "application/json", ok ? "{\"ok\":true}"
                 : r.body.length() > Liveries::kMaxBytes ? "{\"ok\":false,\"error\":\"too long (4 KB at most)\"}"
                                                         : "{\"ok\":false,\"error\":\"the board's storage is full\"}");
    }
    else if (r.path == "/api/logo"               && r.method == "GET") handleGetLogo(client, r);
    else if (r.path == "/api/logos/batch"        && r.method == "GET") handleLogoBatch(client, r);
    else if (r.path == "/api/history/records"    && r.method == "GET")
    {
        String body;
        Logbook::recordsJson(body);
        sendHttp(client, 200, "application/json", body);
    }
    else if (r.path == "/api/traffic"       && r.method == "GET")
    {
        String body = "{}";
        if (_traffic) _traffic(body, qparam(r.query, "airport") == "1");
        sendHttp(client, 200, "application/json", body);
    }
    else if (r.path == "/api/today"         && r.method == "GET")
    {
        String body = "{}";
        if (_today) _today(body);
        sendHttp(client, 200, "application/json", body);
    }
    else if (r.path == "/api/demo/landing"  && r.method == "POST") { requestLandingReplay(); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/rare"     && r.method == "POST") { requestRareSpotDemo(); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/mood"     && r.method == "POST")
    {
        const String k = qparam(r.query, "kind");
        requestMoodDemo(k == "storm" ? 2 : k == "runway" ? 3 : k == "livery" ? 4 : k == "sticker" ? 5 : k == "crosswind" ? 6 : 1);
        sendHttp(client, 200, "application/json", "{\"ok\":true}");
    }
    else if (r.path == "/api/demo/goaround" && r.method == "POST") { requestGoAroundDemo(); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/goaround-alert" && r.method == "POST") { requestGoAroundAlertDemo(); sendHttp(client, 200, "application/json", "{\"ok\":true}"); }
    else if (r.path == "/api/demo/flyacross" && r.method == "POST")
    {
        const String dir = qparam(r.query, "dir");
        requestFlyAcrossReplay(dir == "right" ? 1 : dir == "left" ? -1 : 0);
        sendHttp(client, 200, "application/json", "{\"ok\":true}");
    }
    else sendHttp(client, 404, "text/plain", "Not found");

    client.flush();
    client.stop();
    heapCheckpoint("web request");
    StageTrace::mark(StageTrace::Web, StageTrace::WebIdle);
}

// ---------------------------------------------------------------------------
// HTTP helpers
// ---------------------------------------------------------------------------

void WebConfig::sendHttp(WiFiClient &c, int code,
                          const char *contentType, const String &body)
{
    const char *reason = (code == 200) ? "OK"
                       : (code == 400) ? "Bad Request"
                       : (code == 401) ? "Unauthorized"
                       : (code == 403) ? "Forbidden"
                       : (code == 408) ? "Request Timeout"
                       : (code == 411) ? "Length Required"
                       : (code == 413) ? "Payload Too Large"
                       : (code == 429) ? "Too Many Requests"
                       : (code == 500) ? "Internal Server Error"
                       :                 "Not Found";
    c.printf("HTTP/1.1 %d %s\r\n"
             "Content-Type: %s\r\n"
             "X-Content-Type-Options: nosniff\r\n"
             "X-Frame-Options: DENY\r\n"
             "Referrer-Policy: strict-origin-when-cross-origin\r\n"
             "Content-Length: %u\r\n"
             "Connection: close\r\n\r\n",
             code, reason, contentType, (unsigned)body.length());
    sendChunked(c, (const uint8_t *)body.c_str(), body.length(), 1024);
}

void WebConfig::sendHtmlDirect(WiFiClient &c, const char *html, size_t len)
{
    c.printf("HTTP/1.1 200 OK\r\n"
             "Content-Type: text/html; charset=utf-8\r\n"
             "X-Content-Type-Options: nosniff\r\n"
             "X-Frame-Options: DENY\r\n"
             "Referrer-Policy: strict-origin-when-cross-origin\r\n"
             "Content-Length: %u\r\n"
             "Connection: close\r\n\r\n",
             (unsigned)len);
    sendChunked(c, (const uint8_t *)html, len, 512);
}

// Writes in chunks and gives up as soon as the browser has gone: a client that
// disappears mid-transfer would otherwise stall the web task for each chunk.
// A browser that is still connected but has stopped reading (a phone whose
// screen locked during the live preview) makes each write wait for seconds;
// sixteen of those passed the 30 s watchdog (6.0.0), so a reply gets 8 s.
void WebConfig::sendChunked(WiFiClient &c, const uint8_t *data, size_t len, size_t chunk)
{
    const uint32_t start = millis();
    for (size_t sent = 0; sent < len; )
    {
        if (!c.connected() || millis() - start > 8000) { c.stop(); return; }
        esp_task_wdt_reset();
        const size_t n = c.write(data + sent, min(chunk, len - sent));
        if (n == 0) return;
        sent += n;
    }
}

String WebConfig::qparam(const String &query, const char *key)
{
    return HttpRequest::qparam(query, key);
}

// ---------------------------------------------------------------------------
// Route handlers
// ---------------------------------------------------------------------------

// The page: web/index.html, turned into a header at build time
// (scripts/gen_webpage.py).

// The page, gzip-compressed (every browser accepts it), and a 304 when the
// browser has this build's already (9.1).
void WebConfig::handleRoot(WiFiClient &c, bool cached)
{
    if (cached)
    {
        c.printf("HTTP/1.1 304 Not Modified\r\nETag: %s\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n", kHtmlPageEtag);
        return;
    }
    c.printf("HTTP/1.1 200 OK\r\n"
             "Content-Type: text/html; charset=utf-8\r\n"
             "Content-Encoding: gzip\r\n"
             "X-Content-Type-Options: nosniff\r\n"
             "X-Frame-Options: DENY\r\n"
             "Referrer-Policy: strict-origin-when-cross-origin\r\n"
             "Content-Security-Policy: default-src 'self'; script-src 'self' 'unsafe-inline' https://unpkg.com; style-src 'self' 'unsafe-inline' https://unpkg.com; img-src 'self' data: blob: https://*.planespotters.net https://*.plnspttrs.net https://tile.openstreetmap.org; connect-src 'self' https://api.github.com https://raw.githubusercontent.com https://api.planespotters.net; frame-ancestors 'none'; base-uri 'none'; object-src 'none'\r\n"
             "Content-Length: %u\r\n"
             "ETag: %s\r\n"
             "Cache-Control: no-cache\r\n"
             "Connection: close\r\n\r\n",
             (unsigned)kHtmlPageGzLen, kHtmlPageEtag);
    sendChunked(c, kHtmlPageGz, kHtmlPageGzLen, 1024);
}

void WebConfig::handleGetConfig(WiFiClient &c, bool authed)
{
    const RuntimeConfig cfg = configSnapshot();
    JsonDocument doc;
    doc["tar1090_host"]                  = String(cfg.tar1090_host);
    doc["center_lat"]                    = cfg.center_lat;
    doc["center_lon"]                    = cfg.center_lon;
    doc["home_lat"]                      = cfg.home_lat;
    doc["home_lon"]                      = cfg.home_lon;
    doc["radius_km"]                     = cfg.radius_km;
    doc["min_altitude_ft"]               = cfg.min_altitude_ft;
    doc["display_brightness"]            = cfg.display_brightness;
    doc["text_color_r"]                  = cfg.text_color_r;
    doc["text_color_g"]                  = cfg.text_color_g;
    doc["text_color_b"]                  = cfg.text_color_b;
    doc["display_nearest_only"]          = cfg.display_nearest_only;
    doc["display_border"]                = cfg.display_border;
    doc["show_flight_number_with_logo"]  = cfg.show_flight_number_with_logo;
    doc["show_aircraft_type"]            = cfg.show_aircraft_type;
    doc["show_aircraft_registration"]    = cfg.show_aircraft_registration;
    doc["swap_aircraft_type_reg"]        = cfg.swap_aircraft_type_reg;
    doc["screen_facing"]                 = String(cfg.screen_facing);
    doc["display_flip"]                  = cfg.display_flip;
    doc["night_mode_enabled"]            = cfg.night_mode_enabled;
    doc["night_follow_sun"]              = cfg.night_follow_sun;
    doc["night_watch"]                   = cfg.night_watch;
    doc["route_cities"]                  = cfg.route_cities;
    doc["night_start_minutes"]           = cfg.night_start_minutes;
    doc["night_end_minutes"]             = cfg.night_end_minutes;
    doc["night_brightness"]              = cfg.night_brightness;
    doc["utc_offset_minutes"]            = cfg.utc_offset_minutes;
    doc["fetch_interval_seconds"]        = cfg.fetch_interval_seconds;
    doc["local_fetch_interval_seconds"]  = cfg.local_fetch_interval_seconds;
    doc["display_cycle_seconds"]         = cfg.display_cycle_seconds;
    doc["card_lead_seconds"]             = cfg.card_lead_seconds;
    doc["interlude_seconds"]             = cfg.interlude_seconds;
    doc["screens"]                       = cfg.screens;
    doc["aeroapi_cache_ttl_seconds"]     = cfg.aeroapi_cache_ttl_seconds;
    doc["aeroapi_fail_cache_ttl_seconds"] = cfg.aeroapi_fail_cache_ttl_seconds;

    // API keys: client ID is not secret; secrets are masked so they are never
    // transmitted back to the browser, but a "***" sentinel signals they are set.
    doc["opensky_client_id"]     = String(cfg.opensky_client_id);
    doc["opensky_client_secret"] = (strlen(cfg.opensky_client_secret) > 0) ? "***" : "";
    doc["opensky_priority"]      = cfg.opensky_priority;
    doc["use_community_feeds"]   = cfg.use_community_feeds;
    doc["ntfy_topic"]            = authed ? cfg.ntfy_topic : (cfg.ntfy_topic[0] ? "***" : "");
    doc["ntfy_token"]            = cfg.ntfy_token[0] ? "***" : "";
    doc["overhead_km"]           = cfg.overhead_km;
    doc["quiet_alerts"]          = cfg.quiet_alerts;
    doc["quiet_start_minutes"]   = cfg.quiet_start_minutes;
    doc["quiet_end_minutes"]     = cfg.quiet_end_minutes;
    doc["overhead_all"]          = cfg.overhead_all;
    doc["watchlist"]             = cfg.watchlist;
    doc["mqtt_host"]             = cfg.mqtt_host;
    doc["mqtt_port"]             = cfg.mqtt_port;
    doc["mqtt_user"]             = cfg.mqtt_user;
    doc["mqtt_pass"]             = cfg.mqtt_pass[0] ? "***" : "";
    doc["notify_mask"]           = cfg.notify_mask;
    doc["aeroapi_key"]           = (strlen(cfg.aeroapi_key)           > 0) ? "***" : "";

    String out;
    serializeJson(doc, out);
    sendHttp(c, 200, "application/json", out);
}

void WebConfig::handlePostConfig(WiFiClient &c, const Req &r)
{
    if (r.body.isEmpty())
    {
        sendHttp(c, 400, "application/json", "{\"ok\":false,\"error\":\"empty body\"}");
        return;
    }

    JsonDocument doc;
    if (deserializeJson(doc, r.body))
    {
        sendHttp(c, 400, "application/json", "{\"ok\":false,\"error\":\"JSON parse error\"}");
        return;
    }

    // Built on a copy and published in one go (configCommit), so the main
    // loop and display never see half the new settings.
    RuntimeConfig next = configSnapshot();

    auto clampInt = [](int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); };
    // ArduinoJson "| current" idiom: keeps existing value when key is absent
    if (doc["tar1090_host"].is<const char *>())
    {
        String h = doc["tar1090_host"].as<const char *>();
        h.trim();
        bool valid = true;
        for (size_t i = 0; i < h.length(); ++i)
        {
            const unsigned char ch = (unsigned char)h[i];
            if (!(isalnum(ch) || ch == '.' || ch == '-' || ch == ':')) { valid = false; break; }
        }
        if (valid) strlcpy(next.tar1090_host, h.c_str(), sizeof(next.tar1090_host));
    }
    {
        double lat = doc["center_lat"] | next.center_lat;
        double lon = doc["center_lon"] | next.center_lon;
        double hlat = doc["home_lat"] | next.home_lat;
        double hlon = doc["home_lon"] | next.home_lon;
        double rad = doc["radius_km"] | next.radius_km;
        if (isfinite(lat)  && lat >= -89.9  && lat <= 89.9)   next.center_lat = lat;
        if (isfinite(lon)  && lon >= -180.0 && lon <= 180.0)  next.center_lon = lon;
        if (isfinite(hlat) && hlat >= -89.9 && hlat <= 89.9)  next.home_lat   = hlat;
        if (isfinite(hlon) && hlon >= -180.0 && hlon <= 180.0) next.home_lon  = hlon;
        if (isfinite(rad)  && rad >= 1.0    && rad <= 500.0)  next.radius_km  = rad;
    }
    next.min_altitude_ft = clampInt(doc["min_altitude_ft"] | next.min_altitude_ft, -1, 60000);

    next.display_brightness = (uint8_t)clampInt(doc["display_brightness"] | (int)next.display_brightness, 1, 255);
    next.text_color_r       = (uint8_t)clampInt(doc["text_color_r"]       | (int)next.text_color_r,       0, 255);
    next.text_color_g       = (uint8_t)clampInt(doc["text_color_g"]       | (int)next.text_color_g,       0, 255);
    next.text_color_b       = (uint8_t)clampInt(doc["text_color_b"]       | (int)next.text_color_b,       0, 255);

    next.display_nearest_only         = doc["display_nearest_only"]         | next.display_nearest_only;
    next.display_border               = doc["display_border"]               | next.display_border;
    next.show_flight_number_with_logo = doc["show_flight_number_with_logo"] | next.show_flight_number_with_logo;
    next.show_aircraft_type           = doc["show_aircraft_type"]           | next.show_aircraft_type;
    next.show_aircraft_registration   = doc["show_aircraft_registration"]   | next.show_aircraft_registration;
    next.swap_aircraft_type_reg       = doc["swap_aircraft_type_reg"]       | next.swap_aircraft_type_reg;

    const char *facing = doc["screen_facing"] | next.screen_facing;
    strncpy(next.screen_facing, facing, sizeof(next.screen_facing) - 1);
    next.screen_facing[sizeof(next.screen_facing) - 1] = '\0';

    next.display_flip          = doc["display_flip"]          | next.display_flip;
    next.night_mode_enabled    = doc["night_mode_enabled"]    | next.night_mode_enabled;
    next.night_follow_sun      = doc["night_follow_sun"]      | next.night_follow_sun;
    next.night_watch           = doc["night_watch"]           | next.night_watch;
    next.route_cities          = doc["route_cities"]          | next.route_cities;
    next.night_start_minutes   = (uint16_t)clampInt(doc["night_start_minutes"] | (int)next.night_start_minutes, 0, 1439);
    next.night_end_minutes     = (uint16_t)clampInt(doc["night_end_minutes"]   | (int)next.night_end_minutes,   0, 1439);
    next.night_brightness      = (uint8_t)clampInt(doc["night_brightness"]     | (int)next.night_brightness,    0, 255);
    next.utc_offset_minutes    = clampInt(doc["utc_offset_minutes"] | next.utc_offset_minutes, -720, 840);

    next.opensky_priority              = doc["opensky_priority"]              | next.opensky_priority;
    next.use_community_feeds           = doc["use_community_feeds"]           | next.use_community_feeds;
    next.notify_mask                   = doc["notify_mask"]                   | next.notify_mask;
    {
        float okm = doc["overhead_km"] | next.overhead_km;
        if (isfinite(okm)) next.overhead_km = okm < 0 ? 0 : (okm > 20 ? 20 : okm);
    }
    next.overhead_all                  = doc["overhead_all"]                  | next.overhead_all;
    next.quiet_alerts                  = doc["quiet_alerts"]                  | next.quiet_alerts;
    next.quiet_start_minutes           = (uint16_t)clampInt(doc["quiet_start_minutes"] | (int)next.quiet_start_minutes, 0, 1439);
    next.quiet_end_minutes             = (uint16_t)clampInt(doc["quiet_end_minutes"]   | (int)next.quiet_end_minutes,   0, 1439);
    next.mqtt_port                     = (uint16_t)clampInt(doc["mqtt_port"] | (int)next.mqtt_port, 1, 65535);
    if (doc["watchlist"].is<const char *>()) strlcpy(next.watchlist, doc["watchlist"].as<const char *>(), sizeof(next.watchlist));
    if (doc["mqtt_host"].is<const char *>())
    {
        String h = doc["mqtt_host"].as<const char *>();
        h.trim();
        strlcpy(next.mqtt_host, h.c_str(), sizeof(next.mqtt_host));
    }
    if (doc["mqtt_user"].is<const char *>()) strlcpy(next.mqtt_user, doc["mqtt_user"].as<const char *>(), sizeof(next.mqtt_user));
    {
        const char *v = doc["mqtt_pass"] | "";
        if (strcmp(v, "***") != 0 && doc["mqtt_pass"].is<const char *>())
            strlcpy(next.mqtt_pass, v, sizeof(next.mqtt_pass));   // "" clears it
    }
    if (doc["ntfy_topic"].is<const char *>())
    {
        // Trimmed: a topic pasted with a stray space would silently go nowhere.
        String t = doc["ntfy_topic"].as<const char *>();
        t.trim();
        if (t != "***")
        {
            bool clean = true;
            for (size_t i = 0; i < t.length(); ++i)
                if ((unsigned char)t[i] < 0x21 || (unsigned char)t[i] == 0x7F) { clean = false; break; }
            if (clean) strlcpy(next.ntfy_topic, t.c_str(), sizeof(next.ntfy_topic));
        }
    }
    {
        const char *v = doc["ntfy_token"] | "";
        if (strcmp(v, "***") != 0 && doc["ntfy_token"].is<const char *>())
            strlcpy(next.ntfy_token, v, sizeof(next.ntfy_token));   // "" clears it
    }

    next.fetch_interval_seconds        = clampInt(doc["fetch_interval_seconds"]        | next.fetch_interval_seconds,        1, 3600);
    next.local_fetch_interval_seconds  = clampInt(doc["local_fetch_interval_seconds"]  | next.local_fetch_interval_seconds,  1, 3600);
    next.display_cycle_seconds         = clampInt(doc["display_cycle_seconds"]         | next.display_cycle_seconds,         1, 600);
    next.card_lead_seconds             = clampInt(doc["card_lead_seconds"]             | next.card_lead_seconds,             30, 600);
    next.interlude_seconds             = clampInt(doc["interlude_seconds"]             | next.interlude_seconds,             0, 120);
    next.screens                       = (uint16_t)(doc["screens"]            | (int)next.screens);
    next.aeroapi_cache_ttl_seconds     = clampInt(doc["aeroapi_cache_ttl_seconds"]      | next.aeroapi_cache_ttl_seconds,     60, 86400);
    next.aeroapi_fail_cache_ttl_seconds = clampInt(doc["aeroapi_fail_cache_ttl_seconds"] | next.aeroapi_fail_cache_ttl_seconds, 10, 86400);

    // API keys — only update when the posted value is non-empty and not the
    // mask sentinel "***".  Empty / absent = keep the current value intact.
    {
        const char *v = doc["opensky_client_id"] | "";
        if (strlen(v) > 0 && strcmp(v, "***") != 0) {
            strncpy(next.opensky_client_id, v, sizeof(next.opensky_client_id) - 1);
            next.opensky_client_id[sizeof(next.opensky_client_id) - 1] = '\0';
        }
    }
    {
        const char *v = doc["opensky_client_secret"] | "";
        if (strlen(v) > 0 && strcmp(v, "***") != 0) {
            strncpy(next.opensky_client_secret, v, sizeof(next.opensky_client_secret) - 1);
            next.opensky_client_secret[sizeof(next.opensky_client_secret) - 1] = '\0';
        }
    }
    {
        const char *v = doc["aeroapi_key"] | "";
        if (strlen(v) > 0 && strcmp(v, "***") != 0) {
            strncpy(next.aeroapi_key, v, sizeof(next.aeroapi_key) - 1);
            next.aeroapi_key[sizeof(next.aeroapi_key) - 1] = '\0';
        }
    }

    configCommit(next);
    saveConfig();
    Log.println("WebConfig: settings updated and saved to NVS");
    sendHttp(c, 200, "application/json", "{\"ok\":true}");
}

void WebConfig::handleResetConfig(WiFiClient &c)
{
    resetConfig();
    Log.println("WebConfig: settings reset to firmware defaults");
    sendHttp(c, 200, "application/json", "{\"ok\":true}");
}

void WebConfig::handleRestart(WiFiClient &c)
{
    Log.println("WebConfig: restart requested via web UI");
    sendHttp(c, 200, "application/json", "{\"ok\":true}");
    c.flush();
    c.stop();
    delay(200);
    ImageCheck::keep("restart requested");
    Health::noteRestart("restart from the web page");
    ESP.restart();
}

void WebConfig::handleWifiReset(WiFiClient &c)
{
    Log.println("WebConfig: WiFi credentials cleared via web UI — restarting into setup AP");
    sendHttp(c, 200, "application/json", "{\"ok\":true}");
    c.flush();
    c.stop();
    delay(200);
    WifiProvisioner::clearCredentials();
    ImageCheck::keep("restart requested");
    Health::noteRestart("Wi-Fi forgotten");
    ESP.restart();
}

// Runs on the main loop. Builds the "now showing" JSON here and swaps it in
// under a lock, so the web task never reads a FlightInfo that is being rewritten.
void WebConfig::setCurrentFlight(const FlightInfo *f)
{
    // Avoid 1 Hz JsonDocument + String churn when nothing displayed has changed.
    static bool s_lastActive = false;
    static uint64_t s_lastHash = 0;
    if (!f)
    {
        if (!s_lastActive) return;
        s_lastActive = false;
        s_lastHash = 0;
        if (_displayMutex) xSemaphoreTake(_displayMutex, portMAX_DELAY);
        _displayJson = "{\"active\":false}";
        if (_displayMutex) xSemaphoreGive(_displayMutex);
        return;
    }
    const int alt = isnan(f->baro_altitude) ? 0 : (int)round(f->baro_altitude);
    const int spd = isnan(f->velocity)      ? 0 : (int)round(f->velocity);
    const int hdg = isnan(f->heading)       ? 0 : (int)round(f->heading);
    const int vs  = isnan(f->vertical_rate) ? 0 : (int)round(f->vertical_rate);
    char sig[96];
    snprintf(sig, sizeof(sig), "%s|%s|%s|%s|%s|%d|%d|%d|%d",
             f->ident.c_str(), f->origin.code_iata.c_str(), f->destination.code_iata.c_str(),
             f->registration.c_str(), f->aircraft_code.c_str(), alt, spd, hdg, vs);
    uint64_t h = 14695981039346656037ULL;
    for (const char *p = sig; *p; ++p) h = (h ^ (uint8_t)*p) * 1099511628211ULL;
    if (s_lastActive && h == s_lastHash) return;
    s_lastActive = true;
    s_lastHash = h;

    JsonDocument doc;
    doc["active"] = true;
    const String ident = f->ident.length() ? f->ident : f->ident_icao;
    doc["ident"]         = ident;
    doc["flight"]        = f->ident_iata.length() ? f->ident_iata : ident;
    doc["airline_name"]  = f->airline_display_name_full.length() ? f->airline_display_name_full
                         : f->operator_icao.length()             ? f->operator_icao
                         : f->operator_code;
    doc["origin"]        = f->origin.code_iata.length()      ? f->origin.code_iata      : f->origin.code_icao;
    doc["dest"]          = f->destination.code_iata.length() ? f->destination.code_iata : f->destination.code_icao;
    doc["aircraft_name"] = f->aircraft_display_name_short.length()
                             ? f->aircraft_display_name_short : f->aircraft_code;
    doc["registration"]  = f->registration;
    doc["altitude_ft"]   = alt;
    doc["speed_kt"]      = spd;
    doc["heading_deg"]   = hdg;
    doc["vspeed_fpm"]    = vs;
    String json;
    serializeJson(doc, json);

    if (_displayMutex) xSemaphoreTake(_displayMutex, portMAX_DELAY);
    _displayJson = json;
    if (_displayMutex) xSemaphoreGive(_displayMutex);
}

void WebConfig::handleGetDisplay(WiFiClient &c)
{
    if (_displayMutex) xSemaphoreTake(_displayMutex, portMAX_DELAY);
    const String out = _displayJson;
    if (_displayMutex) xSemaphoreGive(_displayMutex);
    sendHttp(c, 200, "application/json", out);
}

// Health at a glance: uptime, why it last reset, memory, task activity.
void WebConfig::handleGetStatus(WiFiClient &c)
{
    JsonDocument doc;
    doc["version"]        = GLIDESLOPE_VERSION;
    doc["built"]          = __DATE__ " " __TIME__;
    doc["uptime_s"]       = (uint64_t)(esp_timer_get_time() / 1000000ULL);
    doc["last_reset"]     = StageTrace::lastReset();
    doc["image"]          = ImageCheck::state();
    doc["update_error"]   = Ota::lastError();
    doc["heap_free"]      = ESP.getFreeHeap();
    doc["heap_max_block"] = ESP.getMaxAllocHeap();
    doc["heap_min_free"]  = ESP.getMinFreeHeap();
    doc["stack_web_free"] = uxTaskGetStackHighWaterMark(nullptr);   // this task: the web server
    doc["tls_arena"] = String(TlsArena::served()) + " served, " + TlsArena::overflowed() + " to the heap" + (TlsArena::slotsFree() ? "" : ", in use");
    doc["display_frames"] = displayFramesDrawn();
    doc["web_requests"]   = (uint32_t)_requests;
    doc["safe_mode"]      = Health::safeMode();
    doc["storage_free_kb"] = Storage::freeBlocks() * Storage::kBlock / 1024;
    doc["storage_low"]    = Storage::low();
    if (_displayMutex) xSemaphoreTake(_displayMutex, portMAX_DELAY);
    doc["metar"]          = _metar;
    doc["runways_arr"]    = _rwyArr;
    doc["runways_dep"]    = _rwyDep;
    doc["holding"]        = _holding;
    doc["mood"]           = _mood;
    doc["outlook"]        = _outlook;
    doc["airport"]        = g_airport.icao;
    doc["airport_name"]   = g_airport.name;
    doc["airport_lat"]    = g_airport.lat;
    doc["airport_lon"]    = g_airport.lon;
    doc["airport_pack"]   = !g_airport.builtIn;
    if (_displayMutex) xSemaphoreGive(_displayMutex);
    String out;
    serializeJson(doc, out);
    sendHttp(c, 200, "application/json", out);
}

void WebConfig::setRunways(const char *arrivals, const char *departures)
{
    if (_displayMutex) xSemaphoreTake(_displayMutex, portMAX_DELAY);
    strlcpy(_rwyArr, arrivals, sizeof(_rwyArr));
    strlcpy(_rwyDep, departures, sizeof(_rwyDep));
    if (_displayMutex) xSemaphoreGive(_displayMutex);
}

void WebConfig::setHolding(const char *summary)
{
    if (_displayMutex) xSemaphoreTake(_displayMutex, portMAX_DELAY);
    strlcpy(_holding, summary, sizeof(_holding));
    if (_displayMutex) xSemaphoreGive(_displayMutex);
}

void WebConfig::setAirfield(const char *mood, const char *outlook)
{
    if (_displayMutex) xSemaphoreTake(_displayMutex, portMAX_DELAY);
    strlcpy(_mood, mood, sizeof(_mood));
    strlcpy(_outlook, outlook, sizeof(_outlook));
    if (_displayMutex) xSemaphoreGive(_displayMutex);
}

void WebConfig::setWeather(const char *metar)
{
    if (_displayMutex) xSemaphoreTake(_displayMutex, portMAX_DELAY);
    _metar = metar;
    if (_displayMutex) xSemaphoreGive(_displayMutex);
}

// Over-the-air update: the request body is a firmware .bin (the same file
// PlatformIO builds, or firmware.bin from a GitHub release). It is written to
// the spare app slot and the board restarts into it; anything that fails
// leaves the running firmware untouched.
void WebConfig::handleUpdate(WiFiClient &c, int length, bool allowUnsigned)
{
    uint8_t buf[1024];   // shared between upload and fail-drain to keep webcfg stack lean
    auto fail = [&](const char *why) {
        Log.printf("Update: failed: %s\n", why);
        // Read (and discard) the rest of the upload first: closing with unread
        // data resets the connection and the browser never sees the reason.
        const unsigned long t0 = millis();
        while (c.connected() && millis() - t0 < 20000)
        {
            esp_task_wdt_reset();
            if (c.available()) { c.read(buf, sizeof(buf)); continue; }
            delay(5);
            if (!c.available()) { delay(50); if (!c.available()) break; }
        }
        JsonDocument err;
        err["ok"] = false;
        err["error"] = why;
        String body;
        serializeJson(err, body);
        sendHttp(c, 400, "application/json", body);
    };
    if (length <= 0) { fail("empty upload"); return; }
    Ota::Writer &w = Ota::writer();
    if (const char *e = w.begin(length)) { fail(e); return; }
    Log.printf("Update: receiving %d bytes\n", length);
    struct Updating { Updating() { g_updating = true; } ~Updating() { g_updating = false; g_feedPaused = false; } } updating;
    // Wait (up to 8 s) for the main loop to finish any fetch and close the
    // feed's connection, so the upload has the network and memory to
    // itself; the sender waits in the meantime.
    for (const unsigned long t0 = millis(); !g_feedPaused && millis() - t0 < 8000;)
    {
        esp_task_wdt_reset();
        delay(20);
    }
    requestPanelMessage("UPDATING");

    int got = 0, lastTenth = -1;
    const unsigned long startMs = millis();
    unsigned long lastData = startMs;
    while (got < length)
    {
        esp_task_wdt_reset();
        if (millis() - startMs > 120000UL) break;   // overall upload cap (anti-Slowloris)
        const int avail = c.available();
        // The first read must hold the image header (checked by the writer).
        if (avail <= 0 || (got == 0 && avail < 36 && length >= 36))
        {
            if (!c.connected() || millis() - lastData > 20000) break;
            delay(2);
            continue;
        }
        const int n = c.read(buf, min((int)sizeof(buf), min(avail, length - got)));
        if (n <= 0) continue;
        if (const char *e = w.write(buf, n)) { w.abort(); fail(e); return; }
        got += n;
        lastData = millis();
        const int tenth = (int)((int64_t)got * 10 / length);
        if (tenth != lastTenth)
        {
            lastTenth = tenth;
            char msg[16];
            snprintf(msg, sizeof(msg), "UPDATING %d%%", tenth * 10);
            requestPanelMessage(msg);
        }
    }
    bool signedRelease = false;
    if (const char *e = w.finish(allowUnsigned, signedRelease)) { fail(e); return; }

    Log.printf("Update: installed (%s), restarting\n", signedRelease ? "signed release" : "unsigned build");
    requestPanelMessage("RESTARTING");
    sendHttp(c, 200, "application/json", "{\"ok\":true}");
    c.flush();
    c.stop();
    delay(500);
    ImageCheck::keep("restart requested");
    Health::noteRestart("update uploaded");
    ESP.restart();
}

// Airport pack: streamed to a temporary file, checked (header parses, map is
// the right size), then swapped in; the board restarts to load it.
void WebConfig::handleAirport(WiFiClient &c, int length)
{
    auto reply = [&](bool ok, const String &msg) {
        JsonDocument d;
        d["ok"] = ok;
        d[ok ? "airport" : "error"] = msg;
        String body;
        serializeJson(d, body);
        sendHttp(c, ok ? 200 : 400, "application/json", body);
    };
    // Read an upload that won't be kept all the same: replying with unread
    // data resets the connection and the browser never sees the reason.
    auto refuse = [&](const char *why) {
        uint8_t sink[256];
        int left = length;
        const unsigned long t0 = millis();
        while (left > 0 && c.connected() && millis() - t0 < 10000)
        {
            esp_task_wdt_reset();
            const int n = c.read(sink, min((int)sizeof(sink), left));
            if (n > 0) left -= n; else delay(2);
        }
        reply(false, why);
    };
    if (length <= (int)AirportPack::kMapBytes || length > 8192) { refuse("not an airport pack (wrong size)"); return; }
    // The new pack beside the old one until it is checked.
    if (!Storage::mayWrite(length, "an airport pack", Storage::Asked)) { refuse("the board's storage is full"); return; }

    const char *tmp = "/airport.tmp";
    File f = LittleFS.open(tmp, "w");
    if (!f) { refuse("cannot write to the file system"); return; }
    uint8_t buf[512];
    int got = 0;
    bool writeOk = true;
    const unsigned long startMs = millis();
    unsigned long lastData = startMs;
    while (got < length && c.connected() && millis() - lastData < 10000 && millis() - startMs < 15000)
    {
        esp_task_wdt_reset();
        const int n = c.read(buf, min((int)sizeof(buf), length - got));
        if (n <= 0) { delay(2); continue; }
        if ((int)f.write(buf, n) != n) { writeOk = false; break; }
        got += n;
        lastData = millis();
    }
    f.close();
    if (!writeOk || got != length) { LittleFS.remove(tmp); reply(false, writeOk ? "upload interrupted" : "storage write failed"); return; }

    // Check it before replacing the current pack.
    f = LittleFS.open(tmp, "r");
    if (!f) { LittleFS.remove(tmp); reply(false, "cannot read temporary pack"); return; }
    // On the heap: 4 KB here was half this task's stack.
    const size_t hcap = (size_t)length - AirportPack::kMapBytes;   // checked above: 1 to 4096
    std::unique_ptr<char[]> hbuf(new (std::nothrow) char[hcap + 1]);
    if (!hbuf) { f.close(); LittleFS.remove(tmp); reply(false, "not enough memory just now, try again"); return; }
    const size_t hlen = f.readBytesUntil('\n', hbuf.get(), hcap);
    hbuf[hlen] = '\0';
    const size_t rest = f.size() - f.position();
    f.close();
    Airport a;
    String error;
    if (!AirportPack::parseHeader(hbuf.get(), a, error) || rest != AirportPack::kMapBytes)
    {
        LittleFS.remove(tmp);
        reply(false, error.length() ? error : String("map is the wrong size"));
        return;
    }
    if (!LittleFS.rename(tmp, AirportPack::kPath))
    {
        LittleFS.remove(tmp);
        reply(false, "could not install airport pack");
        return;
    }
    Log.printf("WebConfig: airport pack %s (%s) installed, restarting\n", a.name, a.icao);
    reply(true, a.icao);
    c.flush();
    c.stop();
    delay(500);
    ImageCheck::keep("restart requested");
    Health::noteRestart("airport pack installed");
    ESP.restart();
}

void WebConfig::handleAirportReset(WiFiClient &c)
{
    LittleFS.remove(AirportPack::kPath);
    Log.println("WebConfig: airport pack removed, back to Heathrow; restarting");
    sendHttp(c, 200, "application/json", "{\"ok\":true}");
    c.flush();
    c.stop();
    delay(500);
    ImageCheck::keep("restart requested");
    Health::noteRestart("back to the built-in airport");
    ESP.restart();
}

// The 128x64 RGB565 frame currently on the panel (little-endian, row-major).
// With ?z=1, run-length encoded: [count 1-255][pixel lo][pixel hi] per run.
// Most of a frame is black or flat colour, so it is usually 1-4 KB instead of
// 16 KB, which keeps the page's live mirror smooth while the panel animates.
void WebConfig::handleGetFrame(WiFiClient &c, const Req &r)
{
    const size_t len = FrameCanvas::W * FrameCanvas::H * sizeof(uint16_t);
    // While the code is on the panel the mirror shows nothing: reading it off
    // the panel is the proof of being at the board.
    if (_tokenShownMs)
    {
        if (millis() - _tokenShownMs < 32000)
        {
            c.print("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nCache-Control: no-store\r\n"
                    "Connection: close\r\n\r\n");
            uint8_t blank[3 * 33];
            for (int k = 0; k < 33; ++k) { blank[3 * k] = k < 32 ? 255 : 32; blank[3 * k + 1] = blank[3 * k + 2] = 0; }
            if (qparam(r.query, "z") == "1") sendChunked(c, blank, sizeof(blank), sizeof(blank));
            else { static const uint8_t zeros[512] = {}; for (size_t n = 0; n < len; n += sizeof(zeros)) sendChunked(c, zeros, sizeof(zeros), sizeof(zeros)); }
            return;
        }
        _tokenShownMs = 0;
    }
    if (qparam(r.query, "z") == "1")
    {
        // No length up front (the frame can change while it is encoded):
        // the reply ends when the connection closes.
        // X-Show-Ms: the showcase time this frame was drawn at (recording).
        c.printf("HTTP/1.1 200 OK\r\n"
                 "Content-Type: application/octet-stream\r\n"
                 "Cache-Control: no-store\r\n"
                 "X-Show-Ms: %lu\r\n"
                 "Connection: close\r\n\r\n", (unsigned long)showcaseFrameMs());
        const uint16_t *px = g_shownFrame.pixels();
        const int n = FrameCanvas::W * FrameCanvas::H;
        uint8_t buf[768];
        size_t used = 0;
        for (int i = 0; i < n; )
        {
            const uint16_t v = px[i];
            int run = 1;
            while (i + run < n && run < 255 && px[i + run] == v) ++run;
            buf[used++] = (uint8_t)run;
            buf[used++] = v & 0xFF;
            buf[used++] = v >> 8;
            i += run;
            if (used + 3 > sizeof(buf) || i >= n)
            {
                sendChunked(c, buf, used, used);
                used = 0;
            }
        }
        return;
    }
    c.printf("HTTP/1.1 200 OK\r\n"
             "Content-Type: application/octet-stream\r\n"
             "Cache-Control: no-store\r\n"
             "Content-Length: %u\r\n"
             "Connection: close\r\n\r\n",
             (unsigned)len);
    sendChunked(c, (const uint8_t *)g_shownFrame.pixels(), len, 1024);
}

void WebConfig::handleGetLog(WiFiClient &c, const Req &r)
{
    uint32_t cursor = 0;
    String cv = qparam(r.query, "cursor");
    if (cv.length()) cursor = (uint32_t)cv.toInt();

    // Built in a static buffer (only the web task calls this): a log reply
    // every 1.5 s used to allocate and free several KB, fragmenting the heap.
    // Sub-steps for hang reports: 82 building, 83 sending.
    static char s_json[1536];   // 12 lines (3 KB and 24 until 8.1); the page asks again in a few seconds
    StageTrace::mark(StageTrace::Web, StageTrace::WebHandle, 82);
    size_t n = Log.linesJson(cursor, 12, s_json, sizeof(s_json));
    if (n == 0) n = snprintf(s_json, sizeof(s_json), "{\"cursor\":%lu,\"lines\":[]}", (unsigned long)cursor);
    StageTrace::mark(StageTrace::Web, StageTrace::WebHandle, 83);
    c.printf("HTTP/1.1 200 OK\r\n"
             "Content-Type: application/json\r\n"
             "Content-Length: %u\r\n"
             "Connection: close\r\n\r\n",
             (unsigned)n);
    sendChunked(c, (const uint8_t *)s_json, n, 1024);
}


// An airline logo from the web page (converted to 32x32 RGB565 in the
// browser): POST /api/logo?code=CTN with exactly 2,048 bytes; &delete=1
// removes one.
// A logo's 2 KB of RGB565 (9.0: the sticker book draws them), streamed
// from its file; 404 if the board has none.
// Several logos in one reply (9.2.2): ?codes=BAW,VIR,... (up to 24). For each
// code in order, one byte (1 if the board has that logo, else 0), then the
// logo's 2,048 bytes if it does. The sticker book used to ask for them one
// request at a time, ninety of them, and the board answers one at a time.
void WebConfig::handleLogoBatch(WiFiClient &c, const Req &r)
{
    String codes = qparam(r.query, "codes");
    codes.toUpperCase();
    struct One { char code[5]; bool have; };
    One list[24];
    size_t n = 0;
    for (int start = 0; start <= (int)codes.length() && n < 24; )
    {
        const int comma = codes.indexOf(',', start);
        const String one = codes.substring(start, comma < 0 ? codes.length() : comma);
        start = comma < 0 ? codes.length() + 1 : comma + 1;
        bool ok = one.length() >= 2 && one.length() <= 4;
        for (size_t i = 0; ok && i < one.length(); ++i) ok = isalnum((unsigned char)one[i]);
        strlcpy(list[n].code, ok ? one.c_str() : "", sizeof(list[n].code));
        char path[24];
        snprintf(path, sizeof(path), "/logos/%s.bin", list[n].code);
        list[n].have = ok && Storage::size(path) == (long)LogoBook::kBytes;
        ++n;
    }
    std::unique_ptr<uint8_t[]> logo(new (std::nothrow) uint8_t[LogoBook::kBytes]);
    if (!logo)
    {
        c.print("HTTP/1.1 503 Service Unavailable\r\nRetry-After: 5\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return;
    }
    size_t len = n;
    for (size_t i = 0; i < n; ++i) if (list[i].have) len += LogoBook::kBytes;
    c.printf("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %u\r\n"
             "Cache-Control: no-store\r\nConnection: close\r\n\r\n", (unsigned)len);
    const uint32_t startMs = millis();
    for (size_t i = 0; i < n && c.connected() && millis() - startMs < 8000; ++i)
    {
        const uint8_t flag = list[i].have ? 1 : 0;
        c.write(&flag, 1);
        if (!flag) continue;
        char path[24];
        snprintf(path, sizeof(path), "/logos/%s.bin", list[i].code);
        // Read whole under the storage lock, sent after it: a slow phone
        // must not keep the main loop from the flash.
        size_t got = 0;
        {
            Storage::Lock lk;
            File f = LittleFS.open(path, "r");
            if (f) { got = f.read(logo.get(), LogoBook::kBytes); f.close(); }
        }
        if (got < LogoBook::kBytes) memset(logo.get() + got, 0, LogoBook::kBytes - got);   // keep the reply's length true
        if (c.write(logo.get(), LogoBook::kBytes) != LogoBook::kBytes) break;
        esp_task_wdt_reset();
    }
}

void WebConfig::handleGetLogo(WiFiClient &c, const Req &r)
{
    String code = qparam(r.query, "code");
    code.toUpperCase();
    bool ok = code.length() >= 2 && code.length() <= 4;
    for (size_t i = 0; ok && i < code.length(); ++i) ok = isalnum((unsigned char)code[i]);
    File f;
    if (ok) f = LittleFS.open(String("/logos/") + code + ".bin", "r");
    if (!f || f.size() != LogoBook::kBytes)
    {
        if (f) f.close();
        sendHttp(c, 404, "text/plain", "no logo");
        return;
    }
    c.printf("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nX-Content-Type-Options: nosniff\r\nContent-Length: %u\r\n"
             "Cache-Control: max-age=86400\r\nConnection: close\r\n\r\n", (unsigned)LogoBook::kBytes);
    uint8_t buf[256];
    size_t n;
    const unsigned long t0 = millis();
    while ((n = f.read(buf, sizeof(buf))) > 0 && c.connected() && millis() - t0 < 8000)
    {
        esp_task_wdt_reset();
        if (c.write(buf, n) == 0) break;
    }
    f.close();
}

void WebConfig::handleLogo(WiFiClient &c, const Req &r)
{
    String code = qparam(r.query, "code");
    code.toUpperCase();
    auto reply = [&](bool ok, const char *error) {
        sendHttp(c, ok ? 200 : 400, "application/json",
                 ok ? String("{\"ok\":true}") : String("{\"ok\":false,\"error\":\"") + error + "\"}");
    };
    if (qparam(r.query, "delete") == "1") { reply(LogoBook::remove(code), "no such logo"); return; }
    if (r.contentLength != (int)LogoBook::kBytes)
    {
        uint8_t sink[256];
        int left = min(r.contentLength, 8192);
        const unsigned long t0 = millis();
        while (left > 0 && c.connected() && millis() - t0 < 3000)
        {
            esp_task_wdt_reset();
            const int n = c.read(sink, min((int)sizeof(sink), left));
            if (n > 0) left -= n; else delay(2);
        }
        reply(false, "a logo is 2048 bytes");
        return;
    }
    uint8_t *buf = (uint8_t *)malloc(LogoBook::kBytes);
    if (!buf) { reply(false, "no memory"); return; }
    size_t got = 0;
    for (const unsigned long t0 = millis(); got < LogoBook::kBytes && c.connected() && millis() - t0 < 5000;)
    {
        const int n = c.read(buf + got, LogoBook::kBytes - got);
        if (n > 0) got += n; else delay(2);
    }
    const bool room = got == LogoBook::kBytes && Storage::mayWrite(got, "a logo", Storage::Asked);
    const bool ok = room && LogoBook::save(code, buf, got);
    free(buf);
    reply(ok, got < LogoBook::kBytes ? "upload interrupted"
            : !room                  ? "the board's storage is full"
                                     : "not saved (code must be 2-4 letters or digits)");
}
