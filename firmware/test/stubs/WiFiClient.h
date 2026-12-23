#pragma once
// A web client for the native tests: whatever is sent to it is kept in
// `sent`, so CSV and JSON writers can be checked.
#include <Arduino.h>
#include <cstdarg>
#include <string>

class WiFiClient
{
public:
    std::string sent;
    int writes = 0;   // how many separate sends it took
    bool connected() const { return true; }
    size_t print(const char *s) { sent += s; ++writes; return strlen(s); }
    size_t print(const String &s) { return print(s.c_str()); }
    int printf(const char *fmt, ...)
    {
        char buf[512];
        va_list ap, ap2;
        va_start(ap, fmt);
        va_copy(ap2, ap);
        const int n = vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        if (n >= 0 && (size_t)n < sizeof(buf))
        {
            sent.append(buf, (size_t)n);
        }
        else if (n > 0)
        {
            std::string tmp((size_t)n + 1, '\0');
            vsnprintf(&tmp[0], tmp.size(), fmt, ap2);
            sent.append(tmp.data(), (size_t)n);
        }
        va_end(ap2);
        ++writes;
        return n;
    }
    size_t write(const uint8_t *b, size_t n) { sent.append((const char *)b, n); ++writes; return n; }
};
