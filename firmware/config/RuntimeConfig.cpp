/*
Purpose: RuntimeConfig — mutable settings backed by ESP32 NVS (Preferences).
Compile-time defaults come from UserConfiguration.h and TimingConfiguration.h.
*/
#include "display/Sky.h"
#include "config/Airport.h"
#include "config/RuntimeConfig.h"
#include "config/UserConfiguration.h"
#include "config/TimingConfiguration.h"
#include "config/APIConfiguration.h"
#include <Preferences.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>

// NVS namespace (≤15 chars)
static constexpr const char *kNS = "fw_cfg";

// Global instance — default-initialised to zeros; loadConfig() fills it.
RuntimeConfig g_config;
volatile uint32_t g_configSeq = 0;
static portMUX_TYPE s_cfgMux = portMUX_INITIALIZER_UNLOCKED;

void configCommit(const RuntimeConfig &next)
{
    portENTER_CRITICAL(&s_cfgMux);
    ++g_configSeq;
    g_config = next;
    ++g_configSeq;
    portEXIT_CRITICAL(&s_cfgMux);
}

void configSnapshot(RuntimeConfig &out)
{
    portENTER_CRITICAL(&s_cfgMux);
    out = g_config;
    portEXIT_CRITICAL(&s_cfgMux);
}

RuntimeConfig configSnapshot()
{
    RuntimeConfig copy;
    configSnapshot(copy);
    return copy;
}

// Write all compile-time defaults into c.
static void applyDefaults(RuntimeConfig &c)
{
    memset(&c, 0, sizeof(c));
    c.center_lat                    = UserConfiguration::CENTER_LAT;
    c.center_lon                    = UserConfiguration::CENTER_LON;
    c.home_lat                      = 0;
    c.home_lon                      = 0;
    c.radius_km                     = UserConfiguration::RADIUS_KM;
    c.display_brightness            = UserConfiguration::DISPLAY_BRIGHTNESS;
    c.text_color_r                  = UserConfiguration::TEXT_COLOR_R;
    c.text_color_g                  = UserConfiguration::TEXT_COLOR_G;
    c.text_color_b                  = UserConfiguration::TEXT_COLOR_B;
    c.display_nearest_only          = UserConfiguration::DISPLAY_NEAREST_ONLY;
    c.display_border                = UserConfiguration::DISPLAY_BORDER;
    c.show_flight_number_with_logo  = UserConfiguration::SHOW_FLIGHT_NUMBER_WITH_LOGO;
    c.show_aircraft_type            = UserConfiguration::SHOW_AIRCRAFT_TYPE;
    c.show_aircraft_registration    = UserConfiguration::SHOW_AIRCRAFT_REGISTRATION;
    c.swap_aircraft_type_reg        = UserConfiguration::SWAP_AIRCRAFT_TYPE_REG;
    strncpy(c.screen_facing, UserConfiguration::SCREEN_FACING,
            sizeof(c.screen_facing) - 1);
    c.screen_facing[sizeof(c.screen_facing) - 1] = '\0';
    c.display_flip               = false;
    c.route_cities               = false;
    c.night_mode_enabled         = true;      // dim overnight by default
    c.night_follow_sun           = false;
    c.night_watch                = true;
    c.night_start_minutes        = 22 * 60;   // 22:00
    c.night_end_minutes          =  7 * 60;   // 07:00
    c.night_brightness           = 38;        // ~15%
    c.utc_offset_minutes         = 0;
    // Local ADS-B — seed from compile-time constant (empty = OpenSky only)
    strncpy(c.tar1090_host, APIConfiguration::TAR1090_HOST, sizeof(c.tar1090_host) - 1);
    c.tar1090_host[sizeof(c.tar1090_host) - 1] = '\0';

    // API keys default to compile-time constants; NVS can override these later.
    strncpy(c.opensky_client_id,     APIConfiguration::OPENSKY_CLIENT_ID,     sizeof(c.opensky_client_id)     - 1);
    c.opensky_client_id[sizeof(c.opensky_client_id) - 1] = '\0';
    strncpy(c.opensky_client_secret, APIConfiguration::OPENSKY_CLIENT_SECRET, sizeof(c.opensky_client_secret) - 1);
    c.opensky_client_secret[sizeof(c.opensky_client_secret) - 1] = '\0';
    strncpy(c.aeroapi_key,           APIConfiguration::AEROAPI_KEY,           sizeof(c.aeroapi_key)           - 1);
    c.aeroapi_key[sizeof(c.aeroapi_key) - 1] = '\0';

    c.opensky_priority               = false;
    c.use_community_feeds            = true;
    c.ntfy_topic[0]                  = '\0';
    c.ntfy_token[0]                  = '\0';
    c.notify_mask                    = 0x15F;  // all events but the round-up (once a topic is set)
    c.quiet_alerts                   = true;
    c.quiet_start_minutes            = 23 * 60;   // after the 22:30 round-up
    c.quiet_end_minutes              = 7 * 60;
    c.overhead_km                    = 2.0f;
    c.overhead_all                   = false;
    c.watchlist[0]                   = '\0';
    c.mqtt_host[0]                   = '\0';
    c.mqtt_port                      = 1883;
    c.mqtt_user[0]                   = '\0';
    c.mqtt_pass[0]                   = '\0';
    c.min_altitude_ft                = 100;

    c.fetch_interval_seconds        = TimingConfiguration::FETCH_INTERVAL_SECONDS;
    c.local_fetch_interval_seconds  = TimingConfiguration::LOCAL_FETCH_INTERVAL_SECONDS;
    c.display_cycle_seconds         = TimingConfiguration::DISPLAY_CYCLE_SECONDS;
    c.card_lead_seconds             = 120;
    c.interlude_seconds             = 15;
    c.screens                       = 0x1DF;  // map, arrivals, stats, weather, holding, globe, pages on final, line-up
    c.aeroapi_cache_ttl_seconds     = TimingConfiguration::AEROAPI_CACHE_TTL_SECONDS;
    c.aeroapi_fail_cache_ttl_seconds = TimingConfiguration::AEROAPI_FAIL_CACHE_TTL_SECONDS;
}

void loadConfig()
{
    applyDefaults(g_config);          // start with compile-time defaults

    Preferences p;
    if (!p.begin(kNS, /*readOnly=*/false))
        return;                       // NVS not available — keep defaults

    if (!p.isKey("lat"))              // namespace exists but no saved config yet
    { p.end(); return; }

    g_config.center_lat   = p.getDouble("lat",   g_config.center_lat);
    g_config.center_lon   = p.getDouble("lon",   g_config.center_lon);
    g_config.home_lat     = p.getDouble("home_lat", g_config.home_lat);
    g_config.home_lon     = p.getDouble("home_lon", g_config.home_lon);
    g_config.radius_km    = p.getDouble("radius", g_config.radius_km);

    g_config.display_brightness = (uint8_t)p.getUInt("bright",  g_config.display_brightness);
    g_config.text_color_r       = (uint8_t)p.getUInt("tc_r",    g_config.text_color_r);
    g_config.text_color_g       = (uint8_t)p.getUInt("tc_g",    g_config.text_color_g);
    g_config.text_color_b       = (uint8_t)p.getUInt("tc_b",    g_config.text_color_b);

    g_config.display_nearest_only         = p.getBool("nearest",   g_config.display_nearest_only);
    g_config.display_border               = p.getBool("border",    g_config.display_border);
    g_config.show_flight_number_with_logo = p.getBool("flt_num",   g_config.show_flight_number_with_logo);
    g_config.show_aircraft_type           = p.getBool("show_type", g_config.show_aircraft_type);
    g_config.show_aircraft_registration   = p.getBool("show_reg",  g_config.show_aircraft_registration);
    g_config.swap_aircraft_type_reg       = p.getBool("swap_tr",   g_config.swap_aircraft_type_reg);

    String sf = p.getString("facing", String(g_config.screen_facing));
    strncpy(g_config.screen_facing, sf.c_str(), sizeof(g_config.screen_facing) - 1);
    g_config.screen_facing[sizeof(g_config.screen_facing) - 1] = '\0';

    g_config.display_flip           = p.getBool("flip",     g_config.display_flip);
    g_config.night_mode_enabled     = p.getBool("night_en", g_config.night_mode_enabled);
    g_config.night_follow_sun       = p.getBool("night_sun", g_config.night_follow_sun);
    g_config.night_watch            = p.getBool("night_watch", g_config.night_watch);
    g_config.route_cities           = p.getBool("rt_cities", g_config.route_cities);
    g_config.night_start_minutes    = (uint16_t)p.getUInt("night_s",  g_config.night_start_minutes);
    g_config.night_end_minutes      = (uint16_t)p.getUInt("night_e",  g_config.night_end_minutes);
    g_config.night_brightness       = (uint8_t)p.getUInt("night_br",  g_config.night_brightness);
    g_config.utc_offset_minutes     = p.getInt("utc_off",  g_config.utc_offset_minutes);

    g_config.opensky_priority              = p.getBool("osky_pri",  g_config.opensky_priority);
    g_config.use_community_feeds           = p.getBool("community", g_config.use_community_feeds);
    g_config.notify_mask                   = (uint16_t)p.getUInt("ntfy_m", g_config.notify_mask);
    if (!p.isKey("ntf_v5")) g_config.notify_mask |= 64;   // watchlist alerts (5.0)
    if (!p.isKey("ntf_v82")) g_config.notify_mask |= 256; // the airfield's weather (8.2)
    g_config.overhead_km                   = p.getFloat("ovh_km", g_config.overhead_km);
    g_config.quiet_alerts                  = p.getBool("q_on", g_config.quiet_alerts);
    g_config.quiet_start_minutes           = (uint16_t)p.getUInt("q_from", g_config.quiet_start_minutes);
    g_config.quiet_end_minutes             = (uint16_t)p.getUInt("q_to", g_config.quiet_end_minutes);
    g_config.overhead_all                  = p.getBool("ovh_all", g_config.overhead_all);
    g_config.mqtt_port                     = (uint16_t)p.getUInt("mqtt_port", g_config.mqtt_port);
    {
        String v = p.getString("watch", String(g_config.watchlist));
        strlcpy(g_config.watchlist, v.c_str(), sizeof(g_config.watchlist));
        v = p.getString("mqtt_host", String(g_config.mqtt_host));
        strlcpy(g_config.mqtt_host, v.c_str(), sizeof(g_config.mqtt_host));
        v = p.getString("mqtt_user", String(g_config.mqtt_user));
        strlcpy(g_config.mqtt_user, v.c_str(), sizeof(g_config.mqtt_user));
        v = p.getString("mqtt_pass", String(g_config.mqtt_pass));
        strlcpy(g_config.mqtt_pass, v.c_str(), sizeof(g_config.mqtt_pass));
    }
    {
        String v = p.getString("ntfy", String(g_config.ntfy_topic));
        strlcpy(g_config.ntfy_topic, v.c_str(), sizeof(g_config.ntfy_topic));
        v = p.getString("ntfy_tok", String(g_config.ntfy_token));
        strlcpy(g_config.ntfy_token, v.c_str(), sizeof(g_config.ntfy_token));
    }
    g_config.min_altitude_ft               = p.getInt("min_alt",   g_config.min_altitude_ft);

    g_config.fetch_interval_seconds        = p.getUInt("fetch_iv",   g_config.fetch_interval_seconds);
    g_config.local_fetch_interval_seconds  = p.getUInt("local_iv",   g_config.local_fetch_interval_seconds);
    g_config.display_cycle_seconds         = p.getUInt("disp_cyc",   g_config.display_cycle_seconds);
    g_config.card_lead_seconds             = p.getUInt("card_lead",  g_config.card_lead_seconds);
    g_config.interlude_seconds             = p.getUInt("interlude",  g_config.interlude_seconds);
    g_config.screens                       = (uint16_t)p.getUInt("screens", g_config.screens);
    if (!p.isKey("scr_v3")) g_config.screens |= 0x10;   // holding screen (3.0): on for older settings too
    if (!p.isKey("scr_v5")) g_config.screens |= 0x40;   // route globe (5.0)
    if (!p.isKey("scr_v51")) g_config.screens |= 0x80;  // pages on final (5.1)
    if (!p.isKey("scr_v80")) g_config.screens |= 0x100; // the approach line-up (8.0)
    g_config.aeroapi_cache_ttl_seconds     = p.getUInt("api_ttl",   g_config.aeroapi_cache_ttl_seconds);
    g_config.aeroapi_fail_cache_ttl_seconds = p.getUInt("api_fttl", g_config.aeroapi_fail_cache_ttl_seconds);

    {
        String v = p.getString("adsb_host", String(g_config.tar1090_host));
        strncpy(g_config.tar1090_host, v.c_str(), sizeof(g_config.tar1090_host) - 1);
        g_config.tar1090_host[sizeof(g_config.tar1090_host) - 1] = '\0';
    }
    {
        String v = p.getString("osky_id",  String(g_config.opensky_client_id));
        strncpy(g_config.opensky_client_id, v.c_str(), sizeof(g_config.opensky_client_id) - 1);
        g_config.opensky_client_id[sizeof(g_config.opensky_client_id) - 1] = '\0';
    }
    {
        String v = p.getString("osky_sec", String(g_config.opensky_client_secret));
        strncpy(g_config.opensky_client_secret, v.c_str(), sizeof(g_config.opensky_client_secret) - 1);
        g_config.opensky_client_secret[sizeof(g_config.opensky_client_secret) - 1] = '\0';
    }
    {
        String v = p.getString("aero_key", String(g_config.aeroapi_key));
        strncpy(g_config.aeroapi_key, v.c_str(), sizeof(g_config.aeroapi_key) - 1);
        g_config.aeroapi_key[sizeof(g_config.aeroapi_key) - 1] = '\0';
    }

    p.end();
}

void saveConfig()
{
    Preferences p;
    if (!p.begin(kNS, /*readOnly=*/false))
        return;

    p.putDouble("lat",    g_config.center_lat);
    p.putDouble("lon",    g_config.center_lon);
    p.putDouble("home_lat", g_config.home_lat);
    p.putDouble("home_lon", g_config.home_lon);
    p.putDouble("radius", g_config.radius_km);

    p.putUInt("bright",  g_config.display_brightness);
    p.putUInt("tc_r",    g_config.text_color_r);
    p.putUInt("tc_g",    g_config.text_color_g);
    p.putUInt("tc_b",    g_config.text_color_b);

    p.putBool("nearest",   g_config.display_nearest_only);
    p.putBool("border",    g_config.display_border);
    p.putBool("flt_num",   g_config.show_flight_number_with_logo);
    p.putBool("show_type", g_config.show_aircraft_type);
    p.putBool("show_reg",  g_config.show_aircraft_registration);
    p.putBool("swap_tr",   g_config.swap_aircraft_type_reg);

    p.putString("facing", String(g_config.screen_facing));

    p.putBool("flip",     g_config.display_flip);
    p.putBool("night_en", g_config.night_mode_enabled);
    p.putBool("night_sun", g_config.night_follow_sun);
    p.putBool("night_watch", g_config.night_watch);
    p.putBool("rt_cities", g_config.route_cities);
    p.putUInt("night_s",  g_config.night_start_minutes);
    p.putUInt("night_e",  g_config.night_end_minutes);
    p.putUInt("night_br", g_config.night_brightness);
    p.putInt("utc_off",   g_config.utc_offset_minutes);

    p.putBool("osky_pri",  g_config.opensky_priority);
    p.putBool("community", g_config.use_community_feeds);
    p.putUInt("ntfy_m",    g_config.notify_mask);
    p.putBool("ntf_v5",    true);
    p.putBool("ntf_v82",   true);
    p.putFloat("ovh_km",   g_config.overhead_km);
    p.putBool("q_on",      g_config.quiet_alerts);
    p.putUInt("q_from",    g_config.quiet_start_minutes);
    p.putUInt("q_to",      g_config.quiet_end_minutes);
    p.putBool("ovh_all",   g_config.overhead_all);
    p.putString("watch",   g_config.watchlist);
    p.putString("mqtt_host", g_config.mqtt_host);
    p.putUInt("mqtt_port", g_config.mqtt_port);
    p.putString("mqtt_user", g_config.mqtt_user);
    p.putString("mqtt_pass", g_config.mqtt_pass);
    p.putString("ntfy",    g_config.ntfy_topic);
    p.putString("ntfy_tok", g_config.ntfy_token);
    p.putInt("min_alt",    g_config.min_altitude_ft);

    p.putUInt("fetch_iv",  g_config.fetch_interval_seconds);
    p.putUInt("local_iv",  g_config.local_fetch_interval_seconds);
    p.putUInt("disp_cyc",  g_config.display_cycle_seconds);
    p.putUInt("card_lead", g_config.card_lead_seconds);
    p.putUInt("interlude", g_config.interlude_seconds);
    p.putUInt("screens",   g_config.screens);
    p.putBool("scr_v3",    true);
    p.putBool("scr_v5",    true);
    p.putBool("scr_v51",   true);
    p.putBool("scr_v80",   true);
    p.putUInt("api_ttl",   g_config.aeroapi_cache_ttl_seconds);
    p.putUInt("api_fttl",  g_config.aeroapi_fail_cache_ttl_seconds);

    p.putString("adsb_host", g_config.tar1090_host);
    p.putString("osky_id",  g_config.opensky_client_id);
    p.putString("osky_sec", g_config.opensky_client_secret);
    p.putString("aero_key", g_config.aeroapi_key);

    p.end();
}

void resetConfig()
{
    RuntimeConfig prev = configSnapshot();
    RuntimeConfig next{};
    applyDefaults(next);
    // Preserve API credentials entered via the web UI (see RuntimeConfig.h).
    if (prev.opensky_client_id[0])     strlcpy(next.opensky_client_id,     prev.opensky_client_id,     sizeof(next.opensky_client_id));
    if (prev.opensky_client_secret[0]) strlcpy(next.opensky_client_secret, prev.opensky_client_secret, sizeof(next.opensky_client_secret));
    if (prev.aeroapi_key[0])           strlcpy(next.aeroapi_key,           prev.aeroapi_key,           sizeof(next.aeroapi_key));
    configCommit(next);
    saveConfig();
}

bool isNightActive()
{
    const RuntimeConfig cfg = configSnapshot();
    if (!cfg.night_mode_enabled)
        return false;

    time_t utcNow = time(nullptr);
    if (utcNow < 946684800L)          // pre-2000 → NTP not yet synced
        return false;

    // Dusk to dawn: the sun more than 4 degrees below the horizon.
    if (cfg.night_follow_sun)
        return Sky::sunElevation(g_airport.lat, g_airport.lon, utcNow) < -4.0f;

    // Local time via the TZ rule set at boot (kLocalTimeZone), so the
    // GMT/BST changes happen automatically.
    struct tm tmBuf;
    if (!localtime_r(&utcNow, &tmBuf))
        return false;

    int nowMin   = tmBuf.tm_hour * 60 + tmBuf.tm_min;
    int startMin = (int)cfg.night_start_minutes;
    int endMin   = (int)cfg.night_end_minutes;

    if (startMin <= endMin)
        return (nowMin >= startMin && nowMin < endMin);  // same-day window
    else
        return (nowMin >= startMin || nowMin < endMin);  // overnight span
}

float nightLevel()
{
    const RuntimeConfig cfg = configSnapshot();
    if (!cfg.night_mode_enabled) return 0;
    const time_t t = time(nullptr);
    if (t < 946684800L) return 0;
    if (!cfg.night_follow_sun) return isNightActive() ? 1 : 0;
    const float e = Sky::sunElevation(g_airport.lat, g_airport.lon, t);
    const float k = (2.0f - e) / 8.0f;
    return k < 0 ? 0 : (k > 1 ? 1 : k);
}
