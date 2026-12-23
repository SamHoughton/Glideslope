/*
Purpose: Flight enrichment via hexdb.io (free, no API key).
Flow per uncached callsign:
  1. Aircraft lookup by ICAO24 hex  → registration, type, operator
  2. Route lookup by callsign       → origin/destination ICAO pair
  3. IATA resolution for each airport (cached — zero extra calls after first cycle)
Returns true when at least one HTTP call succeeded so FlightDataFetcher knows
to cache the result (with the appropriate success or fail-TTL).
*/
#include "adapters/HexDbFetcher.h"
#include "config/Airports.h"
#include "config/TimingConfiguration.h"
#include "utils/TelnetLogger.h"
#include "utils/HeapWatch.h"
#include <ArduinoJson.h>

static constexpr const char *kBase = "https://hexdb.io/api/v1";

// ---------------------------------------------------------------------------
HexDbFetcher::GetStatus HexDbFetcher::httpGet(const String &url, String &outPayload)
{
    // One lookup can mean several requests in a row (route, then each
    // airport): check for TLS room before every one, not just the first.
    if (!tlsAffordable("hexdb lookup"))
        return GetStatus::Error;

    // Circuit breaker: stop all requests while in blackout window (rollover-safe).
    const unsigned long now = millis();
    if (_blackoutUntilMs && (long)(now - _blackoutUntilMs) < 0)
    {
        Log.printf("HexDbFetcher: circuit open, skipping %s (%.0f s remaining)\n",
                   url.c_str(),
                   (_blackoutUntilMs - now) / 1000.0f);
        return GetStatus::Error;
    }
    _blackoutUntilMs = 0;

    if (!_configured)
    {
        _client.setInsecure();
        _configured = true;
    }

    HTTPClient http;
    http.begin(_client, url);
    http.setTimeout(TimingConfiguration::AEROAPI_TIMEOUT_MS);
    http.addHeader("Accept", "application/json");

    int code;
    { NetBusy busy; code = http.GET(); }

    // -1 on the first try usually means a stale keep-alive socket from a
    // previous cycle.  Drop the client and retry once with a fresh connection.
    if (code == -1)
    {
        http.end();
        _client.stop();
        _configured = false;

        _client.setInsecure();
        _configured = true;
        http.begin(_client, url);
        http.setTimeout(TimingConfiguration::AEROAPI_TIMEOUT_MS);
        http.addHeader("Accept", "application/json");
        { NetBusy busy; code = http.GET(); }
    }

    if (code == 404)
    {
        http.end();
        _client.stop();
        _consecutiveFails = 0;   // 404 = callsign/airport not in DB, not a service outage
        return GetStatus::NotFound;
    }

    if (code != 200)
    {
        Log.printf("HexDbFetcher: HTTP %d for %s\n", code, url.c_str());
        http.end();
        _client.stop();   // close the TLS session now: kept alive it holds ~40 KB of heap
        _consecutiveFails++;
        if (_consecutiveFails >= kFailThreshold)
        {
            const unsigned long until = millis() + kBlackoutMs;
            _blackoutUntilMs = until ? until : 1UL;
            Log.printf("HexDbFetcher: %u consecutive failures — circuit open for %u s\n",
                       _consecutiveFails, kBlackoutMs / 1000);
            _consecutiveFails = 0;
            _client.stop();
            _configured = false;
        }
        return GetStatus::Error;
    }

    _consecutiveFails = 0;
    outPayload = http.getString();
    http.end();
    _client.stop();   // close the TLS session now: kept alive it holds ~40 KB of heap
    return GetStatus::Ok;
}

// ---------------------------------------------------------------------------
bool HexDbFetcher::resolveIata(const String &icao, String &outIata)
{
    if (icao.length() == 0)
        return false;

    // The offline airport table knows nearly all of them (8.0): no request,
    // and nothing kept.
    char offline[4];
    if (Airports::icaoToIata(icao.c_str(), offline)) { outIata = offline; return true; }

    // Cache hit — return immediately (even for known-empty entries)
    auto it = _iataCache.find(icao);
    if (it != _iataCache.end())
    {
        outIata = it->second;
        return outIata.length() > 0;
    }

    // Cache miss — query hexdb
    // Response: { "iata": "LHR", "icao": "EGLL", "airport": "Heathrow", ... }
    String payload;
    const GetStatus st = httpGet(String(kBase) + "/airport/icao/" + icao, payload);
    if (st == GetStatus::Error)
        return false;   // transient error: don't permanently cache a miss
    if (st == GetStatus::NotFound)
    {
        if (_iataCache.size() >= 24) _iataCache.clear();
        _iataCache[icao] = "";
        return false;
    }

    JsonDocument doc;
    String iata;
    if (!deserializeJson(doc, payload) && doc["iata"].is<const char*>())
        iata = doc["iata"].as<const char*>();

    if (_iataCache.size() >= 24) _iataCache.clear();   // bounded: the rare ones the table lacks
    _iataCache[icao] = iata;     // cache hit OR known-empty
    Log.printf("HexDbFetcher: airport %s → IATA %s\n",
               icao.c_str(), iata.length() ? iata.c_str() : "(none)");

    outIata = iata;
    return iata.length() > 0;
}

// ---------------------------------------------------------------------------
bool HexDbFetcher::fetchFlightInfo(const String &callsign,
                                   const String &icao24,
                                   FlightInfo   &outInfo)
{
    outInfo.ident = callsign;

    // ── 1. Aircraft static data via ICAO24 hex address ───────────────────────
    // Returns: Registration, ICAOTypeCode, Type, RegisteredOwners, OperatorFlagCode
    bool hexValid = icao24.length() > 0 && icao24.length() <= 8;
    for (unsigned i = 0; hexValid && i < icao24.length(); ++i)
        hexValid = isxdigit((unsigned char)icao24[i]);
    if (hexValid)
    {
        String hex = icao24;
        hex.toUpperCase();

        String payload;
        if (httpGet(String(kBase) + "/aircraft/" + hex, payload) == GetStatus::Ok)
        {
            JsonDocument doc;
            if (!deserializeJson(doc, payload))
            {
                auto safeStr = [&](const char *key) -> String {
                    return (doc[key].is<const char*>() &&
                            strlen(doc[key].as<const char*>()) > 0)
                        ? String(doc[key].as<const char*>()) : String();
                };

                outInfo.registration  = safeStr("Registration");
                outInfo.aircraft_code = safeStr("ICAOTypeCode");
                outInfo.operator_icao = safeStr("OperatorFlagCode");

                // RegisteredOwners is a fallback display name — FlightWallFetcher
                // will overwrite it with the CDN name if operator_icao resolves.
                String owners = safeStr("RegisteredOwners");
                if (owners.length())
                    outInfo.airline_display_name_full = owners;
            }
        }
    }

    // ── 2. Route (origin → destination) via callsign ─────────────────────────
    // Response: { "flight": "EZY73CA", "route": "EGKK-EHAM", "updatetime": ... }
    // Only return true (cacheable result) when the route lookup itself got an
    // authoritative answer (200 or 404), not on transient transport/429 errors.
    bool routeAnswered = false;
    if (callsign.length() > 0)
    {
        String payload;
        const GetStatus rst = httpGet(String(kBase) + "/route/icao/" + callsign, payload);
        if (rst == GetStatus::NotFound)
        {
            routeAnswered = true;
        }
        else if (rst == GetStatus::Ok)
        {
            routeAnswered = true;
            JsonDocument doc;
            if (!deserializeJson(doc, payload) && doc["route"].is<const char*>())
            {
                String route = doc["route"].as<const char*>();
                const int firstSep = route.indexOf('-');
                const int lastSep  = route.lastIndexOf('-');
                if (firstSep > 0 && lastSep < (int)route.length() - 1)
                {
                    outInfo.origin.code_icao      = route.substring(0, firstSep);
                    outInfo.destination.code_icao = route.substring(lastSep + 1);

                    // ── 3 & 4. Resolve IATA codes (cached after first lookup) ──
                    resolveIata(outInfo.origin.code_icao,      outInfo.origin.code_iata);
                    resolveIata(outInfo.destination.code_icao, outInfo.destination.code_iata);
                }
            }
        }
    }

    Log.printf("HexDbFetcher: %s  %s(%s)→%s(%s)  reg=%s type=%s op=%s\n",
               callsign.c_str(),
               outInfo.origin.code_iata.length()      ? outInfo.origin.code_iata.c_str()
                                                      : outInfo.origin.code_icao.c_str(),
               outInfo.origin.code_icao.c_str(),
               outInfo.destination.code_iata.length() ? outInfo.destination.code_iata.c_str()
                                                      : outInfo.destination.code_icao.c_str(),
               outInfo.destination.code_icao.c_str(),
               outInfo.registration.c_str(),
               outInfo.aircraft_code.c_str(),
               outInfo.operator_icao.c_str());

    return routeAnswered;
}
