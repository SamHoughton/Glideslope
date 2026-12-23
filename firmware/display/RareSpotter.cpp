#include "display/RareSpotter.h"
#include "utils/TelnetLogger.h"
#include "utils/Storage.h"
#include <LittleFS.h>
#include <set>

namespace
{
    const char *kLogPath = "/types.txt";
    std::set<String> s_seen;
    bool s_loaded = false;

    // Rare types by ICAO designator (prefix match where marked).
    struct Rule { const char *code; bool prefix; const char *name; };
    const Rule kRareTypes[] = {
        {"A388", false, "A380"}, {"A389", false, "A380"},
        {"B74",  true,  "747"},
        {"A124", false, "AN-124"}, {"A225", false, "AN-225"},
        {"CONC", false, "CONCORDE"},
        // 8.3: types that have become unusual at Heathrow.
        {"A34",  true,  "A340"},   {"MD11", false, "MD-11"},  {"DC10", false, "DC-10"},
        {"B75",  true,  "757"},    {"A318", false, "A318"},
        {"A306", false, "A300"},   {"A30B", false, "A300"},   {"A310", false, "A310"},
        {"B46",  true,  "BAE 146"}, {"RJ",  true,  "AVRO RJ"},
        {"IL76", false, "IL-76"},  {"IL96", false, "IL-96"},
        {"A337", false, "BELUGA XL"}, {"BLCF", false, "DREAMLIFTER"},
    };
    // Military types (any operator).
    const char *const kMilitaryTypes[] = {
        "C17", "A400", "C130", "C30J", "K35R", "KC2", "P8", "E3TF", "E3CF", "A3ST",
        "EUFI", "F35", "TYPH", "C5M", "VOYG", "B52", "HAWK",
    };
    // Military call-sign prefixes: RAF, USAF AMC, Luftwaffe, French AF, Belgian AF,
    // Canadian forces, Italian AF, NATO, Spanish AF, Netherlands AF.
    const char *const kMilitaryCallsigns[] = {
        "RRR", "RCH", "GAF", "CTM", "BAF", "CFC", "IAM", "NATO", "AME", "NAF", "ASCOT",
    };

    String upperType(const FlightInfo &f)
    {
        String t = f.aircraft_code;
        t.trim();
        t.toUpperCase();
        return t;
    }
}

void RareSpotter::begin()
{
    Storage::Lock lk;
    s_seen.clear();
    File f = LittleFS.open(kLogPath, "r");
    if (f)
    {
        char buf[32];
        while (f.available())
        {
            const size_t n = f.readBytesUntil('\n', buf, sizeof(buf) - 1);
            buf[n] = '\0';
            String line(buf);
            line.trim();
            if (line.length()) s_seen.insert(line);
        }
        f.close();
    }
    s_loaded = true;
    Log.printf("RareSpotter: %u aircraft types seen so far\n", (unsigned)s_seen.size());
}

RareSpotter::Reason RareSpotter::check(const FlightInfo &f)
{
    const String type = upperType(f);
    String cs = f.ident;
    cs.toUpperCase();

    Reason r = None;
    for (const char *p : kMilitaryCallsigns)
        if (cs.startsWith(p)) { r = Military; break; }
    if (r == None && type.length())
        for (const char *t : kMilitaryTypes)
            if (type == t) { r = Military; break; }
    if (r == None && type.length())
        for (const Rule &rule : kRareTypes)
            if (rule.prefix ? type.startsWith(rule.code) : type == rule.code) { r = Rare; break; }

    // First sighting: log the type (only once the log has loaded, so a
    // failed mount doesn't make everything "first").
    if (type.length() && s_loaded && s_seen.find(type) == s_seen.end())
    {
        s_seen.insert(type);
        {
            Storage::Lock lk;
            if (Storage::mayWrite(type.length() + 2, "the type log"))
            {
                File out = LittleFS.open(kLogPath, "a");
                if (out) { out.println(type); out.close(); }
            }
        }
        if (r == None) r = FirstSeen;
        Log.printf("RareSpotter: first sighting of %s\n", type.c_str());
    }
    return r;
}

void RareSpotter::banner(Reason r, const FlightInfo &f, char *line1, size_t len1, char *line2, size_t len2)
{
    const String type = upperType(f);
    const char *pretty = type.c_str();
    for (const Rule &rule : kRareTypes)
        if (rule.prefix ? type.startsWith(rule.code) : type == rule.code) { pretty = rule.name; break; }

    switch (r)
    {
        case Rare:      snprintf(line1, len1, "RARE SPOT");      snprintf(line2, len2, "%s", pretty); break;
        case Military:  snprintf(line1, len1, "MILITARY");       snprintf(line2, len2, "%s", type.length() ? pretty : f.ident.c_str()); break;
        case FirstSeen: snprintf(line1, len1, "NEW STICKER");    snprintf(line2, len2, "%s", pretty); break;   // 9.1: the sticker book
        default:        if (len1) line1[0] = '\0'; if (len2) line2[0] = '\0'; break;
    }
}
