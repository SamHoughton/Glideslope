#include "utils/HomeAssistant.h"
#include "utils/WebConfig.h"
#include "utils/TelnetLogger.h"
#include "config/RuntimeConfig.h"
#include <WiFi.h>
#include <PubSubClient.h>

namespace HomeAssistant
{
namespace
{
// Made on first use: nothing is spent while Home Assistant is off.
WiFiClient   *g_tcp = nullptr;
PubSubClient *g_mqttPtr = nullptr;
char          g_id[13] = "";               // MAC, lower-case hex
char          g_base[40] = "";             // glideslope/<id>
unsigned long g_lastTryMs = 0, g_lastPubMs = 0;
bool          g_announced = false;
char          g_hostInUse[48] = "";
uint16_t      g_portInUse = 0;
uint64_t      g_credsHash = 0;

uint64_t hashCreds(const char *user, const char *pass)
{
    uint64_t h = 14695981039346656037ULL;
    for (const char *p = user; *p; ++p) h = (h ^ (uint8_t)*p) * 1099511628211ULL;
    h = (h ^ 0xFFu) * 1099511628211ULL;
    for (const char *p = pass; *p; ++p) h = (h ^ (uint8_t)*p) * 1099511628211ULL;
    return h;
}

constexpr unsigned long kRetryMs   = 60000;
constexpr unsigned long kPublishMs = 30000;

void appendFmt(char *&p, char *end, const char *fmt, ...)
{
    if (p >= end) return;
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(p, (size_t)(end - p + 1), fmt, ap);
    va_end(ap);
    if (n > 0) p += (n < end - p) ? n : (end - p);
}

struct Sensor { const char *key, *name, *icon, *unit, *deviceClass; };
const Sensor kSensors[] = {
    {"next",       "Next arrival",          "mdi:airplane-landing", nullptr, nullptr},
    {"next_eta",   "Next arrival in",       "mdi:timer-outline",    "s",     "duration"},
    {"arr_rwy",    "Arrivals runway",       "mdi:road-variant",     nullptr, nullptr},
    {"dep_rwy",    "Departures runway",     "mdi:road-variant",     nullptr, nullptr},
    {"arrivals",   "Arrivals today",        "mdi:airplane-landing", nullptr, nullptr},
    {"departures", "Departures today",      "mdi:airplane-takeoff", nullptr, nullptr},
    {"holding",    "Aircraft holding",      "mdi:rotate-right",     nullptr, nullptr},
    {"last",       "Last flight",           "mdi:airplane",         nullptr, nullptr},
    {"spotted",    "Last spotted overhead", "mdi:binoculars",       nullptr, nullptr},
};

// JSON string value: quotes and backslashes escaped, control characters dropped.
void jsonStr(char *&p, char *end, const char *s)
{
    if (p < end) *p++ = '"';
    for (; *s && p + 2 < end; ++s)
    {
        if (*s == '"' || *s == '\\') *p++ = '\\';
        if ((unsigned char)*s >= 0x20) *p++ = *s;
    }
    if (p < end) *p++ = '"';
    *p = '\0';
}

void announce()
{
    char topic[96], payload[480];
    bool allOk = true;
    for (const Sensor &s : kSensors)
    {
        snprintf(topic, sizeof(topic), "homeassistant/sensor/glideslope_%s/%s/config", g_id, s.key);
        char *p = payload, *end = payload + sizeof(payload) - 1;
        *p = '\0';
        appendFmt(p, end,
                  "{\"name\":\"%s\",\"uniq_id\":\"glideslope_%s_%s\",\"stat_t\":\"%s/state\","
                  "\"val_tpl\":\"{{ value_json.%s }}\",\"avty_t\":\"%s/status\",\"ic\":\"%s\"",
                  s.name, g_id, s.key, g_base, s.key, g_base, s.icon);
        if (s.unit) appendFmt(p, end, ",\"unit_of_meas\":\"%s\"", s.unit);
        if (s.deviceClass) appendFmt(p, end, ",\"dev_cla\":\"%s\"", s.deviceClass);
        appendFmt(p, end,
                  ",\"dev\":{\"ids\":[\"glideslope_%s\"],\"name\":\"Glideslope\",\"mf\":\"Glideslope\","
                  "\"mdl\":\"HD-WF2\",\"sw\":\"%s\",\"cu\":\"http://%s/\"}}",
                  g_id, GLIDESLOPE_VERSION, WiFi.localIP().toString().c_str());
        if (!g_mqttPtr->publish(topic, payload, true)) allOk = false;
    }
    g_announced = allOk;
}

void publish(const State &s)
{
    char buf[400], topic[56];
    char *p = buf, *end = buf + sizeof(buf) - 1;
    *p = '\0';
    appendFmt(p, end, "{\"next\":");
    jsonStr(p, end, s.next[0] ? s.next : "none");
    if (s.nextEtaSec >= 0) appendFmt(p, end, ",\"next_eta\":%d", s.nextEtaSec);
    else                   appendFmt(p, end, ",\"next_eta\":null");
    appendFmt(p, end, ",\"arr_rwy\":");
    jsonStr(p, end, s.arrRunways[0] ? s.arrRunways : "none");
    appendFmt(p, end, ",\"dep_rwy\":");
    jsonStr(p, end, s.depRunways[0] ? s.depRunways : "none");
    appendFmt(p, end, ",\"arrivals\":%d,\"departures\":%d,\"holding\":%d,\"last\":",
              s.arrivals, s.departures, s.holding);
    jsonStr(p, end, s.last[0] ? s.last : "none");
    appendFmt(p, end, ",\"spotted\":");
    jsonStr(p, end, s.spotted[0] ? s.spotted : "none");
    if (p < end) *p++ = '}';
    *p = '\0';
    snprintf(topic, sizeof(topic), "%s/state", g_base);
    g_mqttPtr->publish(topic, buf, false);
}
}

void loop(const State &s)
{
    const RuntimeConfig cfg = configSnapshot();
    const uint16_t wantPort = cfg.mqtt_port ? cfg.mqtt_port : 1883;
    const uint64_t wantCreds = hashCreds(cfg.mqtt_user, cfg.mqtt_pass);
    const bool changed = !cfg.mqtt_host[0] ||
                         strcmp(g_hostInUse, cfg.mqtt_host) != 0 ||
                         g_portInUse != wantPort ||
                         g_credsHash != wantCreds;
    // Off, or the broker/credentials changed: mark offline before clean disconnect
    // (a clean MQTT DISCONNECT suppresses the broker's LWT).
    if (changed)
    {
        if (g_mqttPtr && g_mqttPtr->connected())
        {
            if (g_base[0])
            {
                char will[56];
                snprintf(will, sizeof(will), "%s/status", g_base);
                g_mqttPtr->publish(will, "offline", true);
                g_mqttPtr->loop();
            }
            g_mqttPtr->disconnect();
        }
        g_announced = false;
        g_lastTryMs = 0;
        strlcpy(g_hostInUse, cfg.mqtt_host, sizeof(g_hostInUse));
        g_portInUse = wantPort;
        g_credsHash = wantCreds;
        if (!cfg.mqtt_host[0]) return;
    }
    if (WiFi.status() != WL_CONNECTED) return;

    if (!g_mqttPtr)
    {
        g_tcp = new WiFiClient();
        g_mqttPtr = new PubSubClient(*g_tcp);
    }
    if (!g_id[0])
    {
        uint8_t mac[6];
        WiFi.macAddress(mac);
        snprintf(g_id, sizeof(g_id), "%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        snprintf(g_base, sizeof(g_base), "glideslope/%s", g_id);
        g_mqttPtr->setBufferSize(512);
        g_mqttPtr->setSocketTimeout(3);
        g_mqttPtr->setKeepAlive(60);
    }

    const unsigned long now = millis();
    if (!g_mqttPtr->connected())
    {
        g_announced = false;
        if (g_lastTryMs && now - g_lastTryMs < kRetryMs) return;
        g_lastTryMs = now ? now : ~0UL;
        if (ESP.getFreeHeap() < 30000) return;   // the feed's TLS comes first
        g_mqttPtr->setServer(g_hostInUse, g_portInUse);
        char client[24], will[56];
        snprintf(client, sizeof(client), "glideslope-%s", g_id + 6);
        snprintf(will, sizeof(will), "%s/status", g_base);
        const bool ok = cfg.mqtt_user[0]
            ? g_mqttPtr->connect(client, cfg.mqtt_user, cfg.mqtt_pass, will, 0, true, "offline")
            : g_mqttPtr->connect(client, will, 0, true, "offline");
        if (!ok)
        {
            Log.printf("Home Assistant: could not connect to %s (state %d)\n", g_hostInUse, g_mqttPtr->state());
            return;
        }
        Log.printf("Home Assistant: connected to %s\n", g_hostInUse);
        g_mqttPtr->publish(will, "online", true);
        g_lastPubMs = 0;
    }
    g_mqttPtr->loop();
    if (!g_announced) announce();
    if (!g_lastPubMs || now - g_lastPubMs >= kPublishMs)
    {
        g_lastPubMs = now ? now : ~0UL;
        publish(s);
    }
}
}
