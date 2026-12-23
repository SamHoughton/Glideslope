/*
Purpose: Orchestrate fetching and enrichment of flight data for display.
Flow:
1) Use BaseStateVectorFetcher to fetch nearby state vectors by geo filter.
2) For every callsign, fetch enrichment data (hexdb primary, AeroAPI fallback).
3) Filter: discard flights without both origin and destination (GA, unidentified).
4) Sort aircraft on final approach first (closest to touchdown), then by
   distance; optionally trim to the first one only.
Output: Returns displayable flight count; fills outStates/outFlights.
*/
#include <algorithm>
#include "core/FlightDataFetcher.h"
#include "config/Airport.h"
#include "config/Airports.h"
#include "utils/RouteBook.h"
#include "utils/Weather.h"
#include "config/RuntimeConfig.h"
#include "adapters/FlightWallFetcher.h"
#include "utils/TelnetLogger.h"
#include "display/ApproachModel.h"
#include "config/AirlineCodes.h"
#include "utils/HeapWatch.h"

namespace
{
    // ICAO airline designator from a callsign: the leading three letters of
    // "BAW123A"; empty for registrations such as "GABCD" or "N123AB".
    String callsignAirline(const String &callsign)
    {
        if (callsign.length() < 4) return String();
        for (int i = 0; i < 3; ++i)
            if (!isalpha((unsigned char)callsign[i])) return String();
        if (!isdigit((unsigned char)callsign[3])) return String();
        String code = callsign.substring(0, 3);
        code.toUpperCase();
        return code;
    }

    // Sort key: aircraft on final approach to a Heathrow runway come first,
    // ordered by distance to touchdown; everything else after, by distance.
    float flightPriority(const FlightInfo &f)
    {
        const ApproachStatus s = ApproachModel::evaluate(f);
        const bool landing = s.phase == ApproachStatus::Approach || s.phase == ApproachStatus::Landing;
        const float d = isnan(f.distance_km) ? 999.0f : (float)f.distance_km;
        return landing && !isnan(s.distKm) ? s.distKm : 1000.0f + d;
    }

    // Same, from a raw state vector (before enrichment, so no route is known;
    // ApproachModel then relies on a low, descending aircraft lined up).
    // Climbing out from one of this airport's runways (9.0.2).
    bool stateDeparting(const StateVector &s)
    {
        FlightInfo f;
        f.lat           = s.lat;
        f.lon           = s.lon;
        f.heading       = s.heading;
        f.distance_km   = s.distance_km;
        f.baro_altitude = isnan(s.baro_altitude) ? NAN : s.baro_altitude * 3.28084;
        f.velocity      = isnan(s.velocity) ? NAN : s.velocity * 1.94384;
        f.vertical_rate = isnan(s.vertical_rate) ? NAN : s.vertical_rate * 196.85;
        char rwy[4];
        return ApproachModel::climbingOut(f, rwy, sizeof(rwy));
    }

    // What the aircraft is doing outranks the route database (9.0.2): call
    // signs are reused for the way back, so a lookup can return the other
    // leg (a Eurowings arrival shown as London to Berlin) or another flight
    // altogether. On final here: the destination is here (the other leg is
    // turned round; any other route, the origin is unknown). Climbing out
    // from here: the origin is here, likewise.
    // Returns true when routeFromPhase overrode a non-home route synthetically
    // (so RouteBook does not persist a misclassified nearby-airport flight).
    bool routeFromPhase(const StateVector &s, FlightInfo &info, float priority)
    {
        const String home = g_airport.icao;
        String &o = info.origin.code_icao, &d = info.destination.code_icao;
        // Require close final (< 12 km) before overriding an existing route so
        // traffic descending into a nearby parallel airport (e.g. EGLC vs EGLL) is spared.
        const bool arriving = priority < 12.0f;
        const bool departing = !arriving && stateDeparting(s);
        if (!arriving && !departing) return false;
        AirportInfo &here  = arriving ? info.destination : info.origin;
        AirportInfo &there = arriving ? info.origin : info.destination;
        if (here.code_icao == home || (!o.length() && !d.length())) return false;   // right, or nothing to correct
        Log.printf("FlightDataFetcher: %s %s>%s, but %s here: ", s.callsign.c_str(), o.c_str(), d.c_str(),
                   arriving ? "landing" : "departing");
        if (there.code_icao == home)
        {
            std::swap(info.origin, info.destination);     // the other leg: turned round
            Log.printf("turned round\n");
            return false;
        }
        // Another leg, or a diversion here: the far end is kept as given
        // (a diversion's is right), and this end is here.
        here = AirportInfo();
        here.code_icao = home;
        here.code_iata = g_airport.iata;
        Log.printf("%s is here\n", arriving ? "destination" : "origin");
        return true;
    }

    float statePriority(const StateVector &s)
    {
        FlightInfo f;
        f.lat           = s.lat;
        f.lon           = s.lon;
        f.heading       = s.heading;
        f.distance_km   = s.distance_km;
        f.baro_altitude = isnan(s.baro_altitude) ? NAN : s.baro_altitude * 3.28084;
        f.velocity      = isnan(s.velocity) ? NAN : s.velocity * 1.94384;
        f.vertical_rate = isnan(s.vertical_rate) ? NAN : s.vertical_rate * 196.85;
        return flightPriority(f);
    }

    // Sub-fleets that fly in a parent airline's livery and have no logo file of their own.
    String logoAlias(const String &icao)
    {
        static const struct { const char *from, *to; } kAliases[] = {
            {"SHT", "BAW"},   // BA Shuttle
            {"EFW", "BAW"},   // BA Euroflyer
            {"CFE", "BAW"},   // BA CityFlyer
            {"NAX", "NOZ"},   // Norwegian
            {"NSZ", "NOZ"},
            {"GWI", "EWG"},   // Eurowings
        };
        for (const auto &a : kAliases)
            if (icao == a.from) return a.to;
        return String();
    }
}

// "BAW487E" -> "BA487E"; "EZY73CA" -> "U2 73CA" (space when the IATA code
// ends in a digit, so it doesn't run into the number). Empty if the
// airline is unknown, leaving the card on the raw call sign.
String flightNumberFromCallsign(const String &callsign)
{
    const String icao = callsignAirline(callsign);
    if (icao.length() == 0) return String();
    const char *iata = airlineIata(icao.c_str());
    if (!iata) return String();
    String suffix = callsign.substring(3);
    suffix.trim();
    while (suffix.length() > 1 && suffix[0] == '0' && isdigit((unsigned char)suffix[1]))
        suffix.remove(0, 1);                         // BAW0123 -> BA123
    const bool gap = isdigit((unsigned char)iata[1]) && suffix.length() && isdigit((unsigned char)suffix[0]);
    return String(iata) + (gap ? " " : "") + suffix;
}

FlightDataFetcher::FlightDataFetcher(BaseStateVectorFetcher *stateFetcher,
                                     BaseFlightFetcher      *flightFetcher,
                                     BaseLogoStore          *logoStore)
    : _stateFetcher(stateFetcher), _flightFetcher(flightFetcher), _logoStore(logoStore) {}

size_t FlightDataFetcher::fetchFlights(std::vector<StateVector> &outStates,
                                       std::vector<FlightInfo> &outFlights)
{
    // outStates still holds the previous fetch's aircraft: the sources replace
    // it (and adsb.lol's carry-forward reuses it rather than keeping a copy).
    outFlights.clear();

    const RuntimeConfig cfg = configSnapshot();   // centre and radius from the same settings
    bool ok = _stateFetcher->fetchStateVectors(cfg.center_lat, cfg.center_lon, cfg.radius_km, outStates);
    // Real heights near the airport (8.3): corrected to the airport's
    // pressure once per fresh fix (never re-applied on carry-forward).
    for (StateVector &s : outStates)
    {
        if (!s.qnh_applied)
        {
            s.baro_altitude = Weather::qnhAltitudeM(s.baro_altitude);
            s.qnh_applied = true;
        }
    }
    _lastFetchOk = ok;
    heapCheckpoint("position fetch");
    if (!ok)
        outStates.clear();
    if (!ok)
        return 0;

    // Evict stale cache entries so RAM doesn't accumulate across long uptimes (rollover-safe).
    const unsigned long nowMs = millis();
    for (CachedFlightEntry &e : _flightCache)
        if (e.key.length() && (long)(nowMs - e.expiryMs) >= 0) e.key = "";   // free the slot, keep its buffers

    const unsigned long cacheTtlMs =
        (unsigned long)cfg.aeroapi_cache_ttl_seconds * 1000UL;


    // Aircraft on final approach first (closest to touchdown first), then the
    // rest by distance, so the hexdb budget — and "nearest only" — goes to the
    // next plane to land.
    std::stable_sort(outStates.begin(), outStates.end(),
        [](const StateVector &a, const StateVector &b) {
            return statePriority(a) < statePriority(b);
        });

    // Returns true for ICAO commercial flight numbers: 2-3 letters followed by
    // 1+ alphanumeric chars (no spaces, quotes, or URL-breaking chars).
    auto isCommercialCallsign = [](const String &cs) -> bool {
        const int n = (int)cs.length();
        if (n < 3 || n > 10) return false;
        int firstDigit = -1;
        for (int i = 0; i < n; ++i)
        {
            const unsigned char ch = (unsigned char)cs[i];
            if (!isalnum(ch)) return false;
            if (firstDigit < 0)
            {
                if (isdigit(ch)) firstDigit = i;
                else if (!isalpha(ch)) return false;
            }
        }
        return firstDigit >= 2 && firstDigit <= 3;
    };

    FlightWallFetcher fw;
    const size_t totalStates = outStates.size();
    size_t stateIdx = 0;
    for (const StateVector &s : outStates)
    {
        ++stateIdx;
        if (s.callsign.length() == 0)
            continue;

        if (!isCommercialCallsign(s.callsign))
        {
            // (quiet since 8.3.1: it repeats every fetch)
            continue;
        }

        const float prio = statePriority(s);
        FlightInfo info;

        CachedFlightEntry *hit = cacheFind(s.callsign);
        if (hit && (long)(nowMs - hit->expiryMs) < 0)
        {
            // Cache hit — reuse static enrichment data (logos are NOT cached,
            // see below — they are reloaded from LittleFS on every cycle)
            info = hit->info;
            // (quiet since 8.3.1: it repeats every fetch)
        }
        else   // (each HTTPS source checks tlsAffordable itself; adsb.im needs no TLS)
        {
            // Cache miss — fetch from hexdb (primary) / AeroAPI (fallback)
            Log.printf("FlightDataFetcher: [%u/%u] fetching %s\n",
                       stateIdx, totalStates, s.callsign.c_str());
            bool fetchOk = _flightFetcher->fetchFlightInfo(s.callsign, s.icao24, info);
            heapCheckpoint("route lookup");
            const bool syntheticOverride = routeFromPhase(s, info, prio);
            // Where it came from but not where it is going (OpenSky's
            // SAS36P CPH>?), and on final here: it is coming here. A whole
            // route, so it is cached and learned like one (9.0.1: it was
            // looked up again, a secure connection each time, every 30 s).
            if (info.origin.code_icao.length() && !info.destination.code_icao.length() && prio < 1000.0f)
            {
                info.destination.code_icao = g_airport.icao;
                info.destination.code_iata = g_airport.iata;
            }
            // The route book (8.3): every route learned is kept in flash, and
            // fills in when the online sources come up empty.
            {
                char o[5], d[5];
                if (!syntheticOverride && info.origin.code_icao.length() && info.destination.code_icao.length())
                    RouteBook::remember(s.callsign.c_str(), info.origin.code_icao.c_str(), info.destination.code_icao.c_str());
                else if ((!info.origin.code_icao.length() || !info.destination.code_icao.length()) &&
                         RouteBook::find(s.callsign.c_str(), o, d))
                {
                    char iata[4];
                    info.origin.code_icao = o;
                    info.destination.code_icao = d;
                    info.origin.code_iata = Airports::icaoToIata(o, iata) ? iata : "";
                    info.destination.code_iata = Airports::icaoToIata(d, iata) ? iata : "";
                    fetchOk = true;
                    Log.printf("FlightDataFetcher: %s from the route book: %s>%s\n", s.callsign.c_str(), o, d);
                }
            }

            if (info.ident.length() == 0)
                info.ident = s.callsign;
            if (info.registration.length() == 0 && s.registration.length() > 0)
                info.registration = s.registration;
            if (info.aircraft_code.length() == 0 && s.aircraft_type.length() > 0)
                info.aircraft_code = s.aircraft_type;

            // Resolve human-readable aircraft type name (e.g. "A320neo") from CDN.
            // Airline name and airport IATA codes come from hexdb directly.
            if (info.aircraft_code.length() && info.aircraft_display_name_short.length() == 0)
            {
                String aircraftShort, aircraftFull;
                const bool named = fw.getAircraftName(info.aircraft_code, aircraftShort, aircraftFull);
                heapCheckpoint("aircraft name lookup");
                if (named)
                    if (aircraftShort.length())
                        info.aircraft_display_name_short = aircraftShort;
            }

            // Only cache when AeroAPI responded successfully.  Transient failures
            // (network error, timeout, truncated JSON) are NOT cached so the next
            // cycle retries the flight fresh.  A successful 200 with no route data
            // (GA / unknown) uses the shorter fail-TTL to avoid repeated lookups.
            if (fetchOk)
            {
                const bool hasRoute = info.origin.code_icao.length() > 0 &&
                                      info.destination.code_icao.length() > 0;
                unsigned long ttlMs = hasRoute
                    ? cacheTtlMs
                    : (unsigned long)cfg.aeroapi_fail_cache_ttl_seconds * 1000UL;
                // The next to land without a route: look again in 30 s, not
                // minutes (it will have landed by then).
                // Once: a flight no source knows would otherwise be looked
                // up again (a secure connection each time) every 30 s.
                if (!hasRoute && prio < 1000.0f && ttlMs > 30000UL)
                {
                    static char quick[6][9] = {};
                    static uint8_t qNext = 0;
                    bool again = false;
                    for (const auto &q : quick) if (!strncmp(q, s.callsign.c_str(), 8)) { again = true; break; }
                    if (!again)
                    {
                        strlcpy(quick[qNext], s.callsign.c_str(), sizeof(quick[qNext]));
                        qNext = (qNext + 1) % 6;
                        ttlMs = 30000UL;
                    }
                }
                // The same call sign's slot, else a free one, else the one
                // closest to expiry.
                CachedFlightEntry *slot = cacheFind(s.callsign);
                for (CachedFlightEntry &e : _flightCache)
                {
                    if (slot) break;
                    if (!e.key.length()) slot = &e;
                }
                if (!slot)
                {
                    slot = &_flightCache[0];
                    for (CachedFlightEntry &e : _flightCache)
                        if ((long)(e.expiryMs - slot->expiryMs) < 0) slot = &e;
                }
                slot->key      = s.callsign;
                slot->info     = info;       // airline_logo_rgb565 is empty here — good
                slot->expiryMs = nowMs + ttlMs;
            }
            else
            {
                Log.printf("FlightDataFetcher: transient error for %s — skipping cache, will retry\n",
                           s.callsign.c_str());
            }
        }

        // Which airline's logo to show: only the code is kept here; the
        // display loads the 2 KB of pixels for the card on screen alone.
        // The callsign prefix names the airline actually flying the flight; the
        // hexdb operator code is the aircraft's registered owner, which is
        // wrong for leased and sub-fleet aircraft, so it is only a fallback.
        if (_logoStore)
        {
            const String prefix = callsignAirline(s.callsign);
            if (info.operator_icao.length() == 0)
                info.operator_icao = prefix;
            const String candidates[] = { prefix, logoAlias(prefix), info.operator_icao };
            for (const String &code : candidates)
                if (code.length() && _logoStore->hasAirlineLogo(code))
                {
                    info.logo_code = code;
                    break;
                }
        }

        // Flight-number style ident for the card: the API's IATA flight number
        // when it has one (AeroAPI), else the call sign with its ICAO airline
        // prefix swapped for the IATA code (BAW487E -> BA487E), else the call sign.
        if (info.ident_iata.length() == 0)
            info.ident_iata = flightNumberFromCallsign(s.callsign);

        // Always apply live telemetry from the current StateVector (even NAN,
        // so stale cached AeroAPI telemetry cannot leak through).
        info.baro_altitude = isnan(s.baro_altitude) ? NAN : s.baro_altitude * 3.28084;
        info.velocity      = isnan(s.velocity)      ? NAN : s.velocity      * 1.94384;
        info.heading       = s.heading;
        info.vertical_rate = isnan(s.vertical_rate) ? NAN : s.vertical_rate * 196.85;
        info.distance_km   = s.distance_km;
        info.bearing_deg   = s.bearing_deg;
        info.lat           = s.lat;
        info.lon           = s.lon;

        // Apply local ADS-B enrichment as fallback — only fills gaps left by
        // AeroAPI (or when AeroAPI is not configured / unreachable).
        if (info.registration.length() == 0 && s.registration.length() > 0)
            info.registration = s.registration;
        // On final here, it is landing here, route or no route (8.3: a
        // Virgin tour flight, VIR156T, that no route database knew was
        // dropped and a later BA got the card). Where it came from stays
        // unknown; the card shows the airline instead of the route.
        if (info.destination.code_icao.length() == 0 && prio < 1000.0f)
        {
            info.destination.code_icao = g_airport.icao;
            info.destination.code_iata = g_airport.iata;
        }
        if (info.aircraft_code.length() == 0 && s.aircraft_type.length() > 0)
            info.aircraft_code = s.aircraft_type;

        outFlights.push_back(info);

        // Early exit when showing only the nearest flight — stop as soon as we
        // have one routed result so distant aircraft don't consume hexdb calls.
        if (cfg.display_nearest_only)
        {
            const bool hasRoute = info.destination.code_icao.length() > 0 &&
                                  (info.origin.code_icao.length() > 0 || info.destination.code_icao == g_airport.icao);
            if (hasRoute)
            {
                // Logged when it changes, not every fetch (8.3.1).
                static String lastNearest;
                if (lastNearest != s.callsign)
                {
                    lastNearest = s.callsign;
                    Log.printf("FlightDataFetcher: nearest routed flight now %s\n", s.callsign.c_str());
                }
                break;
            }
        }
    }

    // Filter: discard flights without a complete route (general aviation,
    // unidentified), except those landing here (no origin needed).
    const size_t beforeFilter = outFlights.size();
    outFlights.erase(
        std::remove_if(outFlights.begin(), outFlights.end(),
            [](const FlightInfo &f) {
                return f.destination.code_icao.length() == 0 ||
                       (f.origin.code_icao.length() == 0 && f.destination.code_icao != g_airport.icao);
            }),
        outFlights.end());
    static size_t lastBefore = SIZE_MAX, lastAfter = SIZE_MAX;   // logged when they change (8.3.1)
    if (beforeFilter != lastBefore || outFlights.size() != lastAfter)
        Log.printf("FlightDataFetcher: %u flights before filter, %u after\n",
               (unsigned)beforeFilter, (unsigned)outFlights.size());
    lastBefore = beforeFilter;
    lastAfter  = outFlights.size();

    // Landing traffic first, then nearest
    std::stable_sort(outFlights.begin(), outFlights.end(),
        [](const FlightInfo &a, const FlightInfo &b) {
            return flightPriority(a) < flightPriority(b);
        });

    // Trim to nearest if configured
    if (cfg.display_nearest_only && !outFlights.empty())
        outFlights.resize(1);

    return outFlights.size();
}

CachedFlightEntry *FlightDataFetcher::cacheFind(const String &callsign)
{
    for (CachedFlightEntry &e : _flightCache)
        if (e.key.length() && e.key == callsign) return &e;
    return nullptr;
}
