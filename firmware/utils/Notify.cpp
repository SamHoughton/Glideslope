#include "utils/Notify.h"
#include "config/RuntimeConfig.h"
#include "utils/HeapWatch.h"
#include "utils/TelnetLogger.h"
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <stdarg.h>
#include "utils/FrameBmp.h"

namespace
{
    struct Msg
    {
        uint16_t kind;
        uint8_t  priority;
        char    title[48];
        char    body[160];
        char    tags[28];
    };
    constexpr int kQueue = 3;
    Msg           s_q[kQueue];
    int           s_head = 0;
    volatile int  s_count = 0;
    portMUX_TYPE  s_mux = portMUX_INITIALIZER_UNLOCKED;
    unsigned long s_lastMs[9] = {};   // per kind bit (guarded by s_mux)
    const FrameCanvas *s_frame = nullptr;

    int bitOf(uint16_t kind) { for (int i = 0; i < 9; ++i) if (kind == (1u << i)) return i; return 7; }

    // Strip CR/LF and other control characters so untrusted ADS-B/config text
    // can never inject HTTP headers when placed in Title/Tags/Message/Authorization.
    void cleanHeader(char *s)
    {
        char *dst = s;
        for (const char *src = s; *src; ++src)
        {
            const unsigned char c = (unsigned char)*src;
            if (c >= 0x20 && c != 0x7F) *dst++ = (char)c;
            else if (c == '\t')         *dst++ = ' ';
        }
        *dst = '\0';
    }
}

namespace
{
    // Within the quiet hours (local time; the window may cross midnight)?
    bool quietNow(const RuntimeConfig &cfg)
    {
        if (!cfg.quiet_alerts) return false;
        const time_t now = time(nullptr);
        if (now < 1600000000) return false;   // no clock yet
        struct tm lt;
        localtime_r(&now, &lt);
        const int m = lt.tm_hour * 60 + lt.tm_min, a = cfg.quiet_start_minutes, b = cfg.quiet_end_minutes;
        return a <= b ? (m >= a && m < b) : (m >= a || m < b);
    }
}

void Notify::post(Kind kind, uint8_t priority, const char *tags, const char *title, const char *fmt, ...)
{
    const RuntimeConfig cfg = configSnapshot();
    if (!cfg.ntfy_topic[0]) return;
    if (kind != Test && !(cfg.notify_mask & kind)) return;
    // Quiet hours: only emergencies (and the test) get through; the rest are dropped.
    if (kind != Emergency && kind != Test && quietNow(cfg)) return;

    Msg m;
    m.kind = kind;
    m.priority = priority;
    strlcpy(m.title, title ? title : "", sizeof(m.title));
    strlcpy(m.tags, tags ? tags : "", sizeof(m.tags));
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m.body, sizeof(m.body), fmt, ap);
    va_end(ap);
    cleanHeader(m.title);
    cleanHeader(m.tags);

    const unsigned long now = millis() | 1UL;
    const int b = bitOf(kind);
    portENTER_CRITICAL(&s_mux);
    const bool throttled = kind != Emergency && kind != Test && s_lastMs[b] && now - s_lastMs[b] < 120000UL;
    if (!throttled && s_count < kQueue)
    {
        s_lastMs[b] = now;
        s_q[(s_head + s_count) % kQueue] = m;
        ++s_count;
    }
    portEXIT_CRITICAL(&s_mux);
}

void Notify::setFrame(const FrameCanvas *frame) { s_frame = frame; }

void Notify::loop()
{
    if (!s_count || ESP.getFreeHeap() < 26000) return;
    Msg m;
    bool have = false;
    portENTER_CRITICAL(&s_mux);
    if (s_count > 0)
    {
        m = s_q[s_head];
        s_head = (s_head + 1) % kQueue;
        --s_count;
        have = true;
    }
    portEXIT_CRITICAL(&s_mux);
    if (!have) return;

    const RuntimeConfig cfg = configSnapshot();
    char topic[sizeof(cfg.ntfy_topic)];
    strlcpy(topic, cfg.ntfy_topic, sizeof(topic));
    cleanHeader(topic);
    if (!topic[0]) return;
    const bool full = strncmp(topic, "http://", 7) == 0 || strncmp(topic, "https://", 8) == 0;
    const bool tls  = strncmp(topic, "https://", 8) == 0;
    if (tls && !tlsAffordable("ntfy")) return;   // dropped: better than starving the fetches
    char url[96];
    snprintf(url, sizeof(url), full ? "%s" : "http://ntfy.sh/%s", topic);

    // Only pause the web server for TLS notifications (plain HTTP needs no handshake heap).
    WiFiClient       plain;
    WiFiClientSecure secure;
    if (tls) secure.setInsecure();
    HTTPClient http;
    auto send = [&]() {
        if (!http.begin(tls ? static_cast<WiFiClient &>(secure) : plain, url)) return -1;
        http.setTimeout(5000);
        http.addHeader("Title", m.title);
        if (m.tags[0]) http.addHeader("Tags", m.tags);
        http.addHeader("Priority", String(m.priority));
        // An access token goes only over HTTPS: over plain HTTP anyone on the
        // way could read it, which is worse than an unguessable public topic.
        if (cfg.ntfy_token[0] && tls)
        {
            char tok[sizeof(cfg.ntfy_token)];
            strlcpy(tok, cfg.ntfy_token, sizeof(tok));
            cleanHeader(tok);
            if (tok[0]) http.addHeader("Authorization", String("Bearer ") + tok);
        }
        else if (cfg.ntfy_token[0]) Log.println("Notify: access token not sent (topic is not https)");
        // Emergency, rare spot and watchlist: the panel as the attachment and
        // the text in a header (ntfy's way to send both).
        const bool picture = s_frame && (m.kind == Emergency || m.kind == Rare || m.kind == Watch) &&
                             ESP.getMaxAllocHeap() > 8000;
        int code;
        if (picture)
        {
            char msgHdr[sizeof(m.body)];
            strlcpy(msgHdr, m.body, sizeof(msgHdr));
            cleanHeader(msgHdr);
            FrameBmp bmp(*s_frame);
            http.addHeader("Filename", "glideslope.bmp");
            http.addHeader("Message", msgHdr);
            http.setTimeout(6000);
            code = http.sendRequest("PUT", &bmp, bmp.size());
        }
        else
            code = http.POST((uint8_t *)m.body, strlen(m.body));
        http.end();
        return code;
    };
    int code;
    if (tls) { NetBusy busy; code = send(); }
    else     { code = send(); }
    if (code == 200) Log.printf("Notify: sent \"%s\"\n", m.title);
    else if (code >= 0) Log.printf("Notify: \"%s\" failed (HTTP %d)\n", m.title, code);
}
