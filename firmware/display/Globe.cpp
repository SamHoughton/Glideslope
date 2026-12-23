#include "display/Globe.h"
#include "display/Fonts.h"
#include "display/LandMask.h"
#include "config/Airports.h"
#include <math.h>

namespace
{
constexpr float kDeg = (float)M_PI / 180.0f;
constexpr int   kCx = 31, kCy = 32, kR = 30;   // the globe: left half of the panel
constexpr int   kTextX = 67;                   // the column beside it (10 characters)

struct V3 { float x, y, z; };
V3    vec(float latDeg, float lonDeg)
{
    const float la = latDeg * kDeg, lo = lonDeg * kDeg;
    return { cosf(la) * cosf(lo), cosf(la) * sinf(lo), sinf(la) };
}
float dot(const V3 &a, const V3 &b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
float angle(const V3 &a, const V3 &b)
{
    const float d = dot(a, b);
    return acosf(d > 1 ? 1 : (d < -1 ? -1 : d));
}
// Point a fraction f of the way along the great circle a -> b (d = angle between).
V3 slerp(const V3 &a, const V3 &b, float d, float f)
{
    if (d < 1e-4f) return a;
    const float s = sinf(d), ka = sinf((1 - f) * d) / s, kb = sinf(f * d) / s;
    return { ka * a.x + kb * b.x, ka * a.y + kb * b.y, ka * a.z + kb * b.z };
}

Rgb mix(Rgb a, Rgb b, float k)
{
    k = k < 0 ? 0 : (k > 1 ? 1 : k);
    return { (uint8_t)(a.r + (b.r - a.r) * k), (uint8_t)(a.g + (b.g - a.g) * k), (uint8_t)(a.b + (b.b - a.b) * k) };
}
float ease(float u) { u = u < 0 ? 0 : (u > 1 ? 1 : u); return 1 - (1 - u) * (1 - u) * (1 - u); }

void thousands(long v, char *buf, size_t len)
{
    char raw[16];
    snprintf(raw, sizeof(raw), "%ld", v);
    const int n = strlen(raw);
    size_t o = 0;
    for (int i = 0; i < n && o + 1 < len; ++i)
    {
        if (i && (n - i) % 3 == 0 && o + 2 < len) buf[o++] = ',';
        buf[o++] = raw[i];
    }
    buf[o] = '\0';
}

// The view: centre, east and north unit vectors at the point facing us.
struct View
{
    V3 c, e, n;
    float zoom = 1;   // > 1: closer in, for short routes (the disc shows less of the Earth)
    void at(float latDeg, float lonDeg)
    {
        const float la = latDeg * kDeg, lo = lonDeg * kDeg;
        c = { cosf(la) * cosf(lo), cosf(la) * sinf(lo), sinf(la) };
        e = { -sinf(lo), cosf(lo), 0 };
        n = { -sinf(la) * cosf(lo), -sinf(la) * sinf(lo), cosf(la) };
    }
    // Panel position of a world point; false when it is round the back.
    bool project(const V3 &p, float &x, float &y) const
    {
        x = kCx + dot(p, e) * kR * zoom - 0.5f;   // inverse of the pixel-centre mapping below
        y = kCy - dot(p, n) * kR * zoom - 0.5f;
        const float dx = x + 0.5f - kCx, dy = y + 0.5f - kCy;
        return dot(p, c) > 0 && dx * dx + dy * dy <= (kR + 0.5f) * (kR + 0.5f);
    }
};
}

void Globe::subsolar(time_t t, float &lat, float &lon)
{
    // Same low-precision solar position as Sky::sunElevation.
    const double d   = t / 86400.0 - 10957.5;
    const double rad = M_PI / 180.0;
    const double g   = fmod(357.529 + 0.98560028 * d, 360.0) * rad;
    const double q   = fmod(280.459 + 0.98564736 * d, 360.0);
    const double L   = (q + 1.915 * sin(g) + 0.020 * sin(2 * g)) * rad;
    const double e   = (23.439 - 0.00000036 * d) * rad;
    const double ra  = atan2(cos(e) * sin(L), cos(L));
    const double dec = asin(sin(e) * sin(L));
    const double gmst = fmod(18.697374558 + 24.06570982441908 * d, 24.0) * 15.0 * rad;
    lat = (float)(dec / rad);
    double lo = fmod((ra - gmst) / rad + 540.0, 360.0) - 180.0;
    if (lo < -180) lo += 360;
    lon = (float)lo;
}

int Globe::flyingMinutes(float flownKm, float tripKm)
{
    if (!(flownKm > 0)) return 0;
    // Average ground speeds that match real block times: Singapore to
    // London (10,880 km) about 13h 50m, New York 7h, Edinburgh 1h 15m.
    const float avgKmh = tripKm > 3000 ? 800.0f : 620.0f;
    return (int)lroundf(flownKm / avgKmh * 60.0f + 20.0f);
}

void Globe::render(FrameCanvas &c, const Route &r, uint32_t shownMs, time_t now)
{
    c.clear();
    const V3 a = vec(r.oLat, r.oLon), b = vec(r.dLat, r.dLon);
    const float d = angle(a, b);

    // How far along: the aircraft's place between the two ends.
    float frac = 0;
    if (r.landed) frac = 1;
    else if (!isnan(r.lat) && !isnan(r.lon))
    {
        const V3 p = vec(r.lat, r.lon);
        const float flown = angle(a, p), left = angle(p, b);
        frac = flown + left > 1e-4f ? flown / (flown + left) : 0;
    }

    // Face the route from its equator side, turning in from the west as the
    // screen opens. Seen from straight above its middle, a great circle is a
    // straight line; from beside it, it curves towards the pole as it does on
    // a flight map (8.1). The tilt grows with the route: short hops are
    // nearly straight anyway, and their zoom needs them near the middle.
    const V3 mid = slerp(a, b, d, 0.5f);
    V3 side{ a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };   // the route's pole
    const float sideLen = sqrtf(dot(side, side));
    const float tilt = sideLen > 1e-4f ? fminf(30.0f * kDeg, 0.75f * d) : 0;
    if (sideLen > 1e-4f)
    {
        const float k = (side.z * mid.z < 0 ? -1.0f : 1.0f) / sideLen;   // towards the nearer pole
        side = { side.x * k, side.y * k, side.z * k };
    }
    const V3 eye{ mid.x * cosf(tilt) - side.x * sinf(tilt), mid.y * cosf(tilt) - side.y * sinf(tilt),
                  mid.z * cosf(tilt) - side.z * sinf(tilt) };
    const float eyeLat = asinf(fmaxf(-1.0f, fminf(1.0f, eye.z))) / kDeg, eyeLon = atan2f(eye.y, eye.x) / kDeg;
    View v;
    // Short routes closer in (London to Billund is a smudge on the whole
    // Earth), up to 4x (beyond that the 1-degree land cells get blocky):
    // the ends, off to the side with the tilt, about 0.6 of the radius out.
    const float half = sinf(d / 2), across = cosf(d / 2) * sinf(tilt);
    const float reach = sqrtf(half * half + across * across);
    v.zoom = reach > 1e-3f ? fminf(4.0f, fmaxf(1.0f, 0.6f / reach)) : 4.0f;
    v.at(eyeLat, eyeLon - 60.0f * (1 - ease(shownMs / 1600.0f)));

    // Sun: full light without a clock.
    const bool sunKnown = now > 1600000000;
    V3 sun{0, 0, 1};
    if (sunKnown)
    {
        float sl, so;
        subsolar(now, sl, so);
        sun = vec(sl, so);
    }

    // The globe, pixel by pixel: back-project to latitude and longitude.
    const Rgb oceanIn{16, 60, 120}, oceanOut{8, 34, 80};
    for (int py = kCy - kR; py <= kCy + kR; ++py)
        for (int px = kCx - kR; px <= kCx + kR; ++px)
        {
            const float sx = (px - kCx + 0.5f) / kR, sy = -(py - kCy + 0.5f) / kR;
            if (sx * sx + sy * sy > 1) continue;              // outside the disc
            const float x = sx / v.zoom, y = sy / v.zoom;     // on the unit sphere
            const float r2 = x * x + y * y;
            const float z = sqrtf(1 - r2);
            const V3 p{ z * v.c.x + x * v.e.x + y * v.n.x, z * v.c.y + x * v.e.y + y * v.n.y,
                        z * v.c.z + x * v.e.z + y * v.n.z };
            const float lat = asinf(fmaxf(-1.0f, fminf(1.0f, p.z))) / kDeg, lon = atan2f(p.y, p.x) / kDeg;
            const bool isLand = LandMask::isLand(lat, lon);
            Rgb col;
            if (isLand)
            {
                const float al = fabsf(lat);
                col = al > 66 ? Rgb{170, 180, 190} : mix(Rgb{52, 120, 62}, Rgb{150, 140, 90}, (al - 20) / 60);
            }
            else
                col = mix(oceanOut, oceanIn, z);
            float k = 0.55f + 0.45f * sqrtf(fmaxf(0, 1 - (sx * sx + sy * sy)));   // rounder: darker towards the edge
            if (sunKnown)
            {
                // Night (9.1): not the day dimmed, which looked muddy, but a
                // night of its own: deep blue sea, dark land, and a warm glow
                // along the line between them.
                const float day = dot(p, sun);
                const Rgb night = isLand ? Rgb{34, 44, 46} : Rgb{6, 16, 44};
                const float t = day > 0.08f ? 0.0f : (day < -0.08f ? 1.0f : (0.08f - day) / 0.16f);
                col = mix(col, night, t);
                const float dusk = 1.0f - fminf(1.0f, fabsf(day) / 0.06f);   // the terminator
                if (dusk > 0) col = mix(col, Rgb{200, 110, 50}, 0.22f * dusk);
            }
            c.set(px, py, FrameCanvas::scale(col, k));
        }

    // City lights on the night side (9.1): every airport in the table, a
    // faint warm point, adding up where they cluster (Europe, the US east).
    if (sunKnown)
        for (int i = 0; i < Airports::count(); ++i)
        {
            float alat, alon;
            Airports::position(i, alat, alon);
            const V3 q = vec(alat, alon);
            if (dot(q, sun) > -0.05f) continue;           // daylight there
            float x, y;
            if (!v.project(q, x, y)) continue;
            const int ix = (int)lroundf(x), iy = (int)lroundf(y);
            const Rgb was = FrameCanvas::unpack(c.get(ix, iy));
            if (was.r > 120) continue;                    // a cluster lit already: a glow, not a blaze
            c.set(ix, iy, Rgb{(uint8_t)min(255, was.r + 26), (uint8_t)min(255, was.g + 18), (uint8_t)min(255, was.b + 5)});
        }

    // The route: drawn on after the globe has turned in. Solid (fading up to
    // the accent) where it has been, dashed ahead.
    const float drawn = ease((shownMs - 900.0f) / 1200.0f);
    constexpr int kSteps = 160;
    for (int i = 0; i <= kSteps; ++i)
    {
        const float f = (float)i / kSteps;
        if (f > drawn) break;
        float x, y;
        if (!v.project(slerp(a, b, d, f), x, y)) continue;
        if (f <= frac)
            c.set((int)lroundf(x), (int)lroundf(y), mix(FrameCanvas::scale(r.accent, 0.5f), r.accent, frac > 0 ? f / frac : 1));
        else if (i % 4 < 2)
            c.set((int)lroundf(x), (int)lroundf(y), Rgb{150, 160, 180});
    }
    // The two airports: small crosses, the destination brighter.
    for (int end = 0; end < 2; ++end)
    {
        float x, y;
        if (!v.project(end ? b : a, x, y)) continue;
        const Rgb col = end ? Rgb{255, 255, 255} : Rgb{200, 210, 230};
        const int ix = (int)lroundf(x), iy = (int)lroundf(y);
        c.set(ix, iy, col);
        const Rgb half = FrameCanvas::scale(col, 0.5f);
        c.set(ix + 1, iy, half); c.set(ix - 1, iy, half); c.set(ix, iy + 1, half); c.set(ix, iy - 1, half);
    }
    // The aircraft, pulsing, once the line reaches it.
    if (!r.landed && drawn >= frac)
    {
        float x, y;
        if (v.project(slerp(a, b, d, frac), x, y))
        {
            const int ix = (int)lroundf(x), iy = (int)lroundf(y);
            const float pulse = 0.6f + 0.4f * sinf(shownMs / 180.0f);
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx)
                    if (dx || dy)
                        c.set(ix + dx, iy + dy, mix(FrameCanvas::unpack(c.get(ix + dx, iy + dy)), r.accent, 0.8f * pulse));
            c.set(ix, iy, Rgb{255, 255, 255});
        }
    }

    // ── The column beside it ──────────────────────────────────────────────
    c.setClip(kTextX, FrameCanvas::W - 1);
    if (FrameCanvas::width(Fonts::Large, r.ident) <= FrameCanvas::W - kTextX)
        c.print(Fonts::Large, kTextX, 2, r.ident, r.accent);
    else
        c.print(Fonts::Medium, kTextX, 4, r.ident, r.accent);
    c.print(Fonts::Label, kTextX, 19, r.from, Rgb{150, 200, 235});
    // A small chevron down to the destination.
    c.set(kTextX - 4, 30, Rgb{120, 130, 150}); c.set(kTextX - 3, 31, Rgb{120, 130, 150});
    c.set(kTextX - 4, 32, Rgb{120, 130, 150});
    c.print(Fonts::Label, kTextX, 28, r.to, Rgb{235, 240, 245});
    c.resetClip();

    // Progress bar, filling as the route draws.
    constexpr int kBarW = 58;
    const int fill = (int)lroundf(kBarW * frac * drawn);
    for (int x = 0; x < kBarW; ++x)
        for (int y = 0; y < 3; ++y)
            c.set(kTextX + x, 40 + y, x < fill ? mix(FrameCanvas::scale(r.accent, 0.55f), r.accent, (float)x / kBarW)
                                               : Rgb{30, 34, 46});

    const float km = d * 6371.0f;
    char num[16], line[24];
    // Distance flown, in turn with the time in the air (8.4), once the
    // route has drawn on; on a long flight the time is the bigger story.
    const float flownKm = r.landed ? km : km * frac;
    const int mins = flyingMinutes(flownKm, km);
    const bool showTime = mins >= 30 && shownMs > 2100 && ((shownMs - 2100) / 3500) % 2 == 0;
    c.setClip(kTextX, FrameCanvas::W - 1);
    if (showTime)
    {
        if (mins >= 60) snprintf(line, sizeof(line), "%dh %02dm", mins / 60, (mins % 60) / 5 * 5);
        else            snprintf(line, sizeof(line), "%d min", mins / 5 * 5);
        const int w = c.print(Fonts::Label, kTextX, 46, line, Rgb{255, 220, 150});
        const char *tail = r.landed ? " flight" : " flying";
        if (FrameCanvas::width(Fonts::Label, line) + FrameCanvas::width(Fonts::Label, tail) <= FrameCanvas::W - kTextX)
            c.print(Fonts::Label, kTextX + w, 46, tail, Rgb{120, 130, 150});
    }
    else
    {
        thousands(lroundf(flownKm), num, sizeof(num));
        snprintf(line, sizeof(line), "%s km", num);
        c.print(Fonts::Label, kTextX, 46, line, Rgb{200, 205, 215});
    }
    c.resetClip();
    struct tm lt;
    time_t when = r.landed ? r.landedAt : r.eta;
    if (!when && !r.landed && sunKnown && r.speedKts > 60 && frac > 0)
        when = now + (time_t)(km * (1 - frac) / (r.speedKts * 1.852f) * 3600.0f);
    if (when > 1600000000)
    {
        localtime_r(&when, &lt);
        snprintf(line, sizeof(line), "%s %02d:%02d", r.landed ? "Landed" : "ETA", lt.tm_hour, lt.tm_min);
    }
    else if (r.landed)
        snprintf(line, sizeof(line), "Landed");
    else
    {
        thousands(lroundf(km * (1 - frac)), num, sizeof(num));
        snprintf(line, sizeof(line), "%s km to go", num);
    }
    c.setClip(kTextX, FrameCanvas::W - 1);
    c.print(Fonts::Label, kTextX, 55, line, Rgb{120, 130, 150});
    c.resetClip();
}
