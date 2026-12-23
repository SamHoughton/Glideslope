/*
Purpose: Retrieve detailed flight metadata from AeroAPI over HTTPS.
Responsibilities:
- Perform authenticated GET to /flights/{ident} using API key.
- Parse minimal fields into FlightInfo (ident/operator/aircraft and ICAO codes).
- Handle TLS (optionally insecure for dev) and JSON errors gracefully.
Input: flight ident (e.g., callsign).
Output: Populates FlightInfo on success and returns true.
*/
#include "utils/HeapWatch.h"
#include "adapters/AeroAPIFetcher.h"
#include "config/RuntimeConfig.h"
#include "config/TimingConfiguration.h"
#include "utils/TelnetLogger.h"

// Returns the active AeroAPI key: NVS runtime value (g_config) takes precedence
// over the compile-time constant so the web UI can update it without reflashing.
static const char *aeroKey()
{
    return (strlen(g_config.aeroapi_key) > 0)
        ? g_config.aeroapi_key
        : APIConfiguration::AEROAPI_KEY;
}

static String safeGetString(JsonVariant v, const char *key)
{
    if (!v[key].is<const char *>())
        return String("");
    return String(v[key].as<const char *>());
}

// "2026-10-07T05:55:00Z" -> Unix time (UTC); 0 if absent or malformed.
static time_t parseIsoUtc(const String &s)
{
    int Y, M, D, h, m, sec;
    if (sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &sec) != 6)
        return 0;
    // Days since 1970-01-01 (proleptic Gregorian), Howard Hinnant's algorithm.
    Y -= M <= 2;
    const int era = (Y >= 0 ? Y : Y - 399) / 400;
    const unsigned yoe = (unsigned)(Y - era * 400);
    const unsigned doy = (153 * (M + (M > 2 ? -3 : 9)) + 2) / 5 + D - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const int64_t days = (int64_t)era * 146097LL + (int64_t)doe - 719468LL;
    return (time_t)(days * 86400LL + (int64_t)h * 3600LL + (int64_t)m * 60LL + sec);
}

bool AeroAPIFetcher::fetchFlightInfo(const String &flightIdent,
                                     const String & /*icao24*/,
                                     FlightInfo   &outInfo)
{
    if (strlen(aeroKey()) == 0)
    {
        Log.println("AeroAPIFetcher: No API key configured");
        return false;
    }

    if (_restUntil && (long)(millis() - _restUntil) < 0)
        return false;
    _restUntil = 0;

    // Configure TLS once. The connection itself is closed after each request:
    // a kept-alive TLS session holds ~40 KB of heap the other fetches need.
    if (!_configured)
    {
        if (APIConfiguration::AEROAPI_INSECURE_TLS)
            _client.setInsecure();
        _configured = true;
    }

    if (!tlsAffordable("AeroAPI"))
        return false;

    HTTPClient http;
    String url = String(APIConfiguration::AEROAPI_BASE_URL) + "/flights/" + flightIdent;
    http.begin(_client, url);
    http.useHTTP10(true);
    http.setTimeout(TimingConfiguration::AEROAPI_TIMEOUT_MS);
    http.addHeader("x-apikey", aeroKey());
    http.addHeader("Accept", "application/json");

    int code;
    { NetBusy busy; code = http.GET(); }
    if (code != 200)
    {
        Log.printf("AeroAPIFetcher: HTTP request failed with code %d for flight %s\n", code, flightIdent.c_str());
        http.end();
        _client.stop();   // close the TLS session now: kept alive it holds ~40 KB of heap
        const unsigned long wait = (code == 429 || code == 401 || code == 403) ? 120000UL : 30000UL;
        const unsigned long until = millis() + wait;
        _restUntil = until ? until : 1UL;
        return false;
    }

    // Filter to only the fields we use and stream directly from the socket.
    JsonDocument filter;
    filter["flights"][0]["ident"] = true;
    filter["flights"][0]["ident_icao"] = true;
    filter["flights"][0]["ident_iata"] = true;
    filter["flights"][0]["operator"] = true;
    filter["flights"][0]["operator_icao"] = true;
    filter["flights"][0]["operator_iata"] = true;
    filter["flights"][0]["aircraft_type"] = true;
    filter["flights"][0]["registration"] = true;
    filter["flights"][0]["origin"]["code_icao"] = true;
    filter["flights"][0]["origin"]["code_iata"] = true;
    filter["flights"][0]["destination"]["code_icao"] = true;
    filter["flights"][0]["destination"]["code_iata"] = true;
    filter["flights"][0]["last_position"]["altitude"] = true;
    filter["flights"][0]["last_position"]["groundspeed"] = true;
    filter["flights"][0]["last_position"]["heading"] = true;
    filter["flights"][0]["last_position"]["vertical_rate"] = true;
    filter["flights"][0]["scheduled_on"] = true;   // scheduled runway arrival (early/late on the card)
    filter["flights"][0]["actual_off"] = true;
    filter["flights"][0]["actual_on"] = true;
    filter["flights"][0]["progress_percent"] = true;

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
    http.end();
    _client.stop();   // close the TLS session now: kept alive it holds ~40 KB of heap
    if (err)
    {
        Log.printf("AeroAPIFetcher: JSON parsing failed for flight %s: %s\n", flightIdent.c_str(), err.c_str());
        return false;
    }

    JsonArray flights = doc["flights"].as<JsonArray>();
    if (flights.isNull() || flights.size() == 0)
    {
        Log.printf("AeroAPIFetcher: No flights found in response for %s\n", flightIdent.c_str());
        return false;
    }

    // Prefer the currently airborne leg (progress 1-99% or actual_off set without actual_on)
    // instead of blindly picking flights[0] (often tomorrow's scheduled flight).
    JsonObject f = flights[0].as<JsonObject>();
    for (JsonVariant v : flights)
    {
        JsonObject cand = v.as<JsonObject>();
        const int prog = cand["progress_percent"] | -1;
        const bool airborne = (prog > 0 && prog < 100) ||
                              (cand["actual_off"].is<const char *>() && cand["actual_on"].isNull());
        if (airborne) { f = cand; break; }
    }
    outInfo.ident = safeGetString(f, "ident");
    outInfo.ident_icao = safeGetString(f, "ident_icao");
    outInfo.ident_iata = safeGetString(f, "ident_iata");
    outInfo.operator_code = safeGetString(f, "operator");
    outInfo.operator_icao = safeGetString(f, "operator_icao");
    outInfo.operator_iata = safeGetString(f, "operator_iata");
    outInfo.aircraft_code = safeGetString(f, "aircraft_type");
    outInfo.registration  = safeGetString(f, "registration");
    outInfo.scheduled_on  = parseIsoUtc(safeGetString(f, "scheduled_on"));

    // The last_position object contains live position data (AeroAPI reports altitude in 100s of ft).
    if (f["last_position"].is<JsonObject>())
    {
        JsonObject pos = f["last_position"].as<JsonObject>();
        if (!pos["altitude"].isNull())
            outInfo.baro_altitude = pos["altitude"].as<double>() * 100.0;
        if (!pos["groundspeed"].isNull())
            outInfo.velocity = pos["groundspeed"].as<double>();
        if (!pos["heading"].isNull())
            outInfo.heading = pos["heading"].as<double>();
        if (!pos["vertical_rate"].isNull())
            outInfo.vertical_rate = pos["vertical_rate"].as<double>();
    }

    if (f["origin"].is<JsonObject>())
    {
        JsonObject o = f["origin"].as<JsonObject>();
        outInfo.origin.code_icao = safeGetString(o, "code_icao");
        outInfo.origin.code_iata = safeGetString(o, "code_iata");
    }

    if (f["destination"].is<JsonObject>())
    {
        JsonObject d = f["destination"].as<JsonObject>();
        outInfo.destination.code_icao = safeGetString(d, "code_icao");
        outInfo.destination.code_iata = safeGetString(d, "code_iata");
    }

    return true;
}
