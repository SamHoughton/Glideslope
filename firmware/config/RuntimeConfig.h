#pragma once

/*
Purpose: Mutable runtime copy of all user-configurable settings.
Initialized from the compile-time defaults in UserConfiguration.h /
TimingConfiguration.h on first boot.  Changes persist across reboots via
ESP32 NVS (Preferences library).

Usage:
  1. Call loadConfig() once in setup() after LittleFS / filesystem is ready.
  2. Read g_config.xxx anywhere instead of UserConfiguration::XXX.
  3. The web UI writes updated values, calls saveConfig(), and they take effect
     immediately since all render/fetch code reads g_config at call time.
*/

#include <Arduino.h>
#include <time.h>

struct RuntimeConfig
{
    // Location
    double   center_lat;
    double   center_lon;
    double   radius_km;
    // Home marker on the map. 0/0 = use the search centre.
    double   home_lat;
    double   home_lon;

    // Display
    uint8_t  display_brightness;
    uint8_t  text_color_r;
    uint8_t  text_color_g;
    uint8_t  text_color_b;
    bool     display_nearest_only;
    bool     display_border;
    bool     show_flight_number_with_logo;
    bool     show_aircraft_type;          // show ICAO type on line 3
    bool     show_aircraft_registration;  // show tail number on line 3b (or 3 if type hidden)
    bool     swap_aircraft_type_reg;      // swap order: reg on line 3, type on line 3b
    char     screen_facing[8];           // e.g. "N", "NNW" — null-terminated
    bool     display_flip;               // true = rotate 180° (USB on opposite side)
    bool     route_cities;               // routes as city names (London > New York) instead of codes

    // Night mode — optional time-based brightness reduction
    bool     night_mode_enabled;
    bool     night_follow_sun;           // dim from dusk to dawn at the airport (ignores the times)
    bool     night_watch;                // 8.1: through the night hours, only the quiet night view (no cards or scenes)
    uint16_t night_start_minutes;        // local time of night start (minutes since midnight)
    uint16_t night_end_minutes;          // local time of night end
    uint8_t  night_brightness;           // brightness during night period (0 = screen off)
    int32_t  utc_offset_minutes;         // local time = UTC + this value (e.g. 60 = UTC+1)

    // Local ADS-B receiver (tar1090 / readsb / dump1090)
    // Set to IP or hostname, e.g. "10.11.10.84".  Empty = disabled (OpenSky only).
    char     tar1090_host[64];

    // API keys — runtime-configurable; override the compile-time APIConfiguration.h
    // constants when non-empty.  Stored separately in NVS so a config reset does
    // not wipe credentials entered via the web UI.
    char     opensky_client_id[64];
    char     opensky_client_secret[64];
    char     aeroapi_key[64];

    // Phone notifications (utils/Notify.h): ntfy topic ("" = off) or a full
    // URL, and which events (Notify::Kind bits).
    char     ntfy_topic[64];
    char     ntfy_token[48];             // access token for a protected topic (sent over https only)

    // Quiet hours for phone alerts (6.0): only emergencies between these times.
    bool     quiet_alerts;
    uint16_t quiet_start_minutes, quiet_end_minutes;   // local time, minutes since midnight

    // Spotter (5.0): aircraft over the home marker, and the watchlist.
    float    overhead_km;                // 0 = off
    bool     overhead_all;               // arrivals and departures too, not just overflights
    char     watchlist[160];             // registrations, call signs, types, hex; * = prefix

    // Home Assistant over MQTT (5.0); blank host = off.
    char     mqtt_host[48];
    uint16_t mqtt_port;
    char     mqtt_user[32];
    char     mqtt_pass[48];
    uint16_t notify_mask;            // Notify::Kind bits (16-bit since 8.2: the weather)

    // Route lookup source priority
    // false (default): hexdb → AeroAPI → OpenSky
    // true:            OpenSky → AeroAPI → hexdb  (useful when hexdb is rate-limited)
    bool     opensky_priority;
    // Live positions from the adsb.lol / adsb.fi community feeds (before OpenSky).
    bool     use_community_feeds;

    // Filtering
    int      min_altitude_ft;               // ignore aircraft below this altitude; -1 = disabled

    // Timing
    uint32_t fetch_interval_seconds;        // used when falling back to OpenSky
    uint32_t local_fetch_interval_seconds;  // used when local ADS-B is the active source
    uint32_t display_cycle_seconds;
    // Screen rhythm: an approach card comes in this long before touchdown;
    // after each landing, one rotation screen for interlude_seconds; screens
    // is a bit mask of the rotation (1 map, 2 arrivals, 4 stats, 8 weather,
    // 16 holding, 32 departures page, 64 route globe, 128 pages on final).
    uint32_t card_lead_seconds;
    uint32_t interlude_seconds;
    uint16_t screens;   // bits: 1 map .. 64 globe, 128 pages on final, 256 line-up (8.0)
    uint32_t aeroapi_cache_ttl_seconds;
    uint32_t aeroapi_fail_cache_ttl_seconds;
};

// Global mutable config — use this everywhere instead of UserConfiguration /
// TimingConfiguration constants.
extern RuntimeConfig g_config;

// Changing settings from another task (the web server) while the main loop
// and display read them: build a whole new copy and publish it with
// configCommit(); a reader that needs several fields to agree (centre and
// radius, the alerts topic) takes configSnapshot(). Single fields can still
// be read from g_config directly. (Equal-priority tasks on one core are
// time-sliced, so a field-by-field update could be seen half done.)
extern volatile uint32_t g_configSeq;
void configCommit(const RuntimeConfig &next);
RuntimeConfig configSnapshot();
void configSnapshot(RuntimeConfig &out);

// Load saved values from NVS into g_config.
// Falls back to compile-time defaults (UserConfiguration.h) for any key that
// has never been saved.  Call once from setup() before connecting to WiFi.
void loadConfig();

// Persist the current g_config to NVS.
void saveConfig();

// Reset g_config to the compile-time defaults and persist to NVS.
void resetConfig();

// POSIX time zone for night mode: UK time, GMT in winter, BST from the last
// Sunday in March to the last Sunday in October.
static constexpr const char *kLocalTimeZone = "GMT0BST,M3.5.0/1,M10.5.0";

// Returns true when night mode is enabled AND the current local time falls
// inside the configured night window.  Returns false if NTP has not yet synced
// (wall clock < year 2000) so night mode is never triggered on a cold boot.
bool isNightActive();

// How far into night it is for the brightness: 0 = day, 1 = night. With
// night_follow_sun it eases through dusk and dawn (sun from +2 to -6
// degrees); otherwise it is 0 or 1 from the night times.
float nightLevel();
