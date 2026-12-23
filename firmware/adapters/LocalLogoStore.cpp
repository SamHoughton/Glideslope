/*
Purpose: Load pre-converted airline logo bitmaps from LittleFS.
Responsibilities:
- Mount LittleFS once at startup.
- Open /logos/{ICAO}.bin, validate exact expected byte count, read into vector.
- Return false silently for missing airlines.
*/
#include "adapters/LocalLogoStore.h"
#include <new>
#include "display/CardRenderer.h"
#include "models/FlightInfo.h"
#include <LittleFS.h>
#include "utils/TelnetLogger.h"
#include "utils/Storage.h"
#include <algorithm>
#include <dirent.h>

bool LocalLogoStore::initialize()
{
    if (!LittleFS.begin(false))
    {
        Log.println("LocalLogoStore: LittleFS mount failed. "
                    "Run 'pio run --target uploadfs' to upload logo data.");
        _mounted = false;
        return false;
    }
    _mounted = true;
    Log.println("LocalLogoStore: LittleFS mounted OK.");

    size_t total = LittleFS.totalBytes();
    size_t used  = LittleFS.usedBytes();
    Log.printf("LocalLogoStore: %u bytes total, %u used (%.1f%%)\n",
               (unsigned)total, (unsigned)used,
               total > 0 ? (used * 100.0f / total) : 0.0f);
    return true;
}

bool LocalLogoStore::hasAirlineLogo(const String &airlineIcao)
{
    if (!_mounted || airlineIcao.length() == 0) return false;
    // Asked for every flight in every fetch: by stat(), not LittleFS.exists(),
    // which takes a 4 KB buffer from the heap each time (9.2.1).
    char path[20];
    snprintf(path, sizeof(path), "/logos/%s.bin", airlineIcao.c_str());
    for (char *p = path + 7; *p && *p != '.'; ++p) *p = (char)toupper((unsigned char)*p);
    return Storage::exists(path);
}

bool LocalLogoStore::accentOf(const char *icao3, Rgb &out)
{
    if (!_mounted || !icao3 || !icao3[0]) return false;
    char path[20];
    snprintf(path, sizeof(path), "/logos/%s.bin", icao3);
    Storage::Lock lk;
    if (!Storage::exists(path)) return false;
    File f = LittleFS.open(path, "r");
    if (!f) return false;
    CardRenderer::AccentSum sum;
    uint16_t chunk[64];
    size_t total = 0;
    while (true)
    {
        const size_t got = f.read(reinterpret_cast<uint8_t *>(chunk), sizeof(chunk));
        if (!got) break;
        sum.add(chunk, got / 2);
        total += got;
    }
    f.close();
    if (total != (size_t)AirlineLogo::WIDTH * AirlineLogo::HEIGHT * 2) return false;
    out = sum.result();
    return true;
}

bool LocalLogoStore::getAirlineLogo(const String &airlineIcao,
                                    std::vector<uint16_t> &outPixels)
{
    outPixels.clear();

    if (!_mounted || airlineIcao.length() < 2 || airlineIcao.length() > 4)
        return false;

    String icao = airlineIcao;
    icao.toUpperCase();
    for (unsigned i = 0; i < icao.length(); ++i)
        if (!isalnum((unsigned char)icao[i])) return false;

    String path = String("/logos/") + icao + ".bin";

    Storage::Lock lk;
    if (!Storage::exists(path.c_str()))
    {
        Log.printf("LocalLogoStore: No logo for %s\n", icao.c_str());
        return false;
    }

    File f = LittleFS.open(path, "r");
    if (!f)
    {
        Log.printf("LocalLogoStore: Failed to open %s\n", path.c_str());
        return false;
    }

    const size_t expectedBytes = (size_t)AirlineLogo::WIDTH * AirlineLogo::HEIGHT * 2;

    if (f.size() != expectedBytes)
    {
        Log.printf("LocalLogoStore: Size mismatch for %s: got %u, expected %u\n",
                   path.c_str(), (unsigned)f.size(), (unsigned)expectedBytes);
        f.close();
        return false;
    }

    const size_t pixelCount = (size_t)AirlineLogo::WIDTH * AirlineLogo::HEIGHT;
    // A card without its logo rather than a crash when the heap has no
    // 2 KB block (8.3.1: the map's colours took the board down this way).
    try { outPixels.resize(pixelCount); }
    catch (const std::bad_alloc &)
    {
        f.close();
        outPixels.clear();
        Log.printf("LocalLogoStore: no memory for %s's logo (largest block %u)\n", icao.c_str(),
                   (unsigned)ESP.getMaxAllocHeap());
        return false;
    }

    size_t bytesRead = f.read(reinterpret_cast<uint8_t *>(outPixels.data()), expectedBytes);
    f.close();

    if (bytesRead != expectedBytes)
    {
        Log.printf("LocalLogoStore: Short read for %s: got %u bytes\n",
                   path.c_str(), (unsigned)bytesRead);
        outPixels.clear();
        return false;
    }

    // ESP32 is little-endian and files are written as little-endian uint16_t —
    // the in-place cast above is already correct, no byte-swapping needed.
    Log.printf("LocalLogoStore: Loaded logo for %s (%u pixels)\n",
               icao.c_str(), (unsigned)pixelCount);
    return true;
}

// ── LogoBook ─────────────────────────────────────────────────────────────────

namespace LogoBook
{
namespace
{
struct Missing { char code[5]; uint16_t seen; };
Missing           s_missing[16] = {};
portMUX_TYPE      s_mux = portMUX_INITIALIZER_UNLOCKED;
volatile uint32_t s_version = 1;
volatile bool     s_missingDirty = false;

bool validCode(const String &c)
{
    if (c.length() < 2 || c.length() > 4) return false;
    for (unsigned i = 0; i < c.length(); ++i)
        if (!isupper((unsigned char)c[i]) && !isdigit((unsigned char)c[i])) return false;
    return true;
}
}

void noteMissing(const String &icao)
{
    if (!validCode(icao)) return;
    portENTER_CRITICAL(&s_mux);
    Missing *slot = nullptr, *least = &s_missing[0];
    for (Missing &m : s_missing)
    {
        if (!strncmp(m.code, icao.c_str(), sizeof(m.code))) { slot = &m; break; }
        if (m.seen < least->seen) least = &m;
    }
    if (!slot)
    {
        slot = least;   // an empty slot (seen 0) or the least seen
        strlcpy(slot->code, icao.c_str(), sizeof(slot->code));
        slot->seen = 0;
    }
    if (slot->seen < 0xFFFF) ++slot->seen;
    s_missingDirty = true;
    portEXIT_CRITICAL(&s_mux);
}

void loadMissing()
{
    Storage::Lock lk;
    File f = LittleFS.open("/logos/missing.bin", "r");
    if (!f) return;
    Missing m[16];
    if (f.read((uint8_t *)m, sizeof(m)) == sizeof(m))
    {
        for (Missing &x : m) x.code[sizeof(x.code) - 1] = 0;
        portENTER_CRITICAL(&s_mux);
        memcpy(s_missing, m, sizeof(s_missing));
        portEXIT_CRITICAL(&s_mux);
    }
    f.close();
}

void saveMissingIfChanged()
{
    bool dirty = false;
    Missing copy[16];
    portENTER_CRITICAL(&s_mux);
    dirty = s_missingDirty;
    if (dirty)
    {
        memcpy(copy, s_missing, sizeof(copy));
        s_missingDirty = false;
    }
    portEXIT_CRITICAL(&s_mux);
    if (!dirty) return;
    // Drop the ones that have a logo now, both on disk and in RAM.
    char path[20];
    bool pruned = false;
    for (Missing &m : copy)
    {
        snprintf(path, sizeof(path), "/logos/%.4s.bin", m.code);
        if (m.code[0] && Storage::exists(path)) { m = Missing{}; pruned = true; }
    }
    if (pruned)
    {
        portENTER_CRITICAL(&s_mux);
        for (int i = 0; i < 16; ++i)
            if (s_missing[i].code[0] && !copy[i].code[0]) s_missing[i] = Missing{};
        portEXIT_CRITICAL(&s_mux);
    }
    Storage::Lock lk;
    if (!Storage::mayWrite(sizeof(copy), "the list of logos missing"))
    {
        portENTER_CRITICAL(&s_mux);
        s_missingDirty = true;
        portEXIT_CRITICAL(&s_mux);
        return;
    }
    if (!Storage::exists("/logos")) LittleFS.mkdir("/logos");
    const char *tmp = "/logos/missing.tmp";
    File f = LittleFS.open(tmp, "w");
    if (!f) return;
    const bool ok = f.write((const uint8_t *)copy, sizeof(copy)) == sizeof(copy);
    f.close();
    if (ok) LittleFS.rename(tmp, "/logos/missing.bin");
    else    LittleFS.remove(tmp);
}

String missingJson()
{
    Missing copy[16];
    portENTER_CRITICAL(&s_mux);
    memcpy(copy, s_missing, sizeof(copy));
    portEXIT_CRITICAL(&s_mux);
    std::sort(copy, copy + 16, [](const Missing &a, const Missing &b) { return a.seen > b.seen; });
    String out = "[";
    for (const Missing &m : copy)
    {
        if (!m.seen || !m.code[0]) continue;
        char path[20];
        snprintf(path, sizeof(path), "/logos/%.4s.bin", m.code);
        if (Storage::exists(path)) continue;   // added since
        if (out.length() > 1) out += ",";
        out += String("{\"code\":\"") + m.code + "\",\"seen\":" + String(m.seen) + "}";
    }
    return out + "]";
}

bool save(const String &code, const uint8_t *data, size_t len)
{
    if (!validCode(code) || len != kBytes) return false;
    Storage::Lock lk;
    const String path = String("/logos/") + code + ".bin", tmp = "/logos/upload.tmp";
    if (!Storage::exists("/logos")) LittleFS.mkdir("/logos");
    File f = LittleFS.open(tmp, "w");
    if (!f) return false;
    const bool ok = f.write(data, len) == len;
    f.close();
    if (!ok || !LittleFS.rename(tmp, path)) { LittleFS.remove(tmp); return false; }
    portENTER_CRITICAL(&s_mux);
    for (Missing &m : s_missing)
        if (!strncmp(m.code, code.c_str(), sizeof(m.code))) { m = Missing{}; s_missingDirty = true; }
    portEXIT_CRITICAL(&s_mux);
    ++s_version;
    Log.printf("Logos: added %s\n", code.c_str());
    return true;
}

bool remove(const String &code)
{
    if (!validCode(code)) return false;
    Storage::Lock lk;
    const bool ok = LittleFS.remove(String("/logos/") + code + ".bin");
    if (ok) ++s_version;
    return ok;
}

int count()
{
    Storage::Lock lk;
    char dirPath[32];
    snprintf(dirPath, sizeof(dirPath), "%s/logos", Storage::kMount);
    DIR *d = opendir(dirPath);
    if (!d) return 0;
    int n = 0;
    while (struct dirent *e = readdir(d))
    {
        const size_t l = strlen(e->d_name);
        if (l > 4 && strcmp(e->d_name + l - 4, ".bin") == 0 && strcmp(e->d_name, "missing.bin") != 0)
            ++n;
    }
    closedir(d);
    return n;
}

uint32_t version() { return s_version; }
}
