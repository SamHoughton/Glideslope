/*
Purpose: Fetch ADS-B state vectors from a local tar1090 receiver over HTTP.
Responsibilities:
- GET http://<g_config.tar1090_host>/data/aircraft.json
- Parse with ReadsbParser (stale/position-less entries dropped, radius and
  altitude filters, units converted to the StateVector SI convention).
Returns false (signals fallback) if host is unconfigured or the request fails.
*/
#include "adapters/Tar1090Fetcher.h"
#include "adapters/ReadsbParser.h"
#include "config/RuntimeConfig.h"
#include "config/TimingConfiguration.h"
#include "utils/TelnetLogger.h"

bool Tar1090Fetcher::fetchStateVectors(double centerLat,
                                        double centerLon,
                                        double radiusKm,
                                        std::vector<StateVector> &outStateVectors)
{
    if (strlen(g_config.tar1090_host) == 0)
        return false;   // not configured — caller falls back

    String url = String("http://") + g_config.tar1090_host + "/data/aircraft.json";

    HTTPClient http;
    http.begin(url);
    http.useHTTP10(true);   // avoid chunked transfer encoding on raw getStream()
    http.setTimeout(TimingConfiguration::LOCAL_ADSB_TIMEOUT_MS);

    int code = http.GET();
    if (code != 200)
    {
        Log.printf("Tar1090Fetcher: HTTP %d from %s\n", code, url.c_str());
        http.end();
        return false;
    }

    std::vector<StateVector> fresh;
    fresh.reserve(48);
    const int tracked = ReadsbParser::parseStream(http.getStream(), "aircraft", centerLat, centerLon, radiusKm, fresh);
    http.end();
    if (tracked < 0)
    {
        Log.println("Tar1090Fetcher: no aircraft array in response");
        return false;
    }
    outStateVectors.swap(fresh);
    Log.printf("Tar1090Fetcher: %d tracked, %u within %.0f km\n",
               tracked, (unsigned)outStateVectors.size(), radiusKm);
    return true;
}
