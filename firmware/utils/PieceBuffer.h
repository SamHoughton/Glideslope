#pragma once
/*
Purpose: Bytes gathered in 1 KB pieces instead of one block (9.2.2). After
days of running the heap has 20 KB free but no large piece: the day's tally
(about 7.5 KB) could not be copied for saving just when it mattered, before
a self-heal restart. Out of memory it frees what it has and ok() is false.
*/
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <new>

class PieceBuffer
{
public:
    static constexpr size_t kPiece = 1024, kPieces = 16;

    PieceBuffer() = default;
    ~PieceBuffer() { clear(); }
    PieceBuffer(const PieceBuffer &) = delete;
    PieceBuffer &operator=(const PieceBuffer &) = delete;

    void clear()
    {
        for (uint8_t *&p : _p) { delete[] p; p = nullptr; }
        _size = 0;
        _ok = true;
    }
    void append(const void *data, size_t n)
    {
        const uint8_t *src = (const uint8_t *)data;
        while (_ok && n)
        {
            const size_t i = _size / kPiece, at = _size % kPiece;
            if (i >= kPieces || (!_p[i] && !(_p[i] = new (std::nothrow) uint8_t[kPiece])))
            {
                clear();
                _ok = false;
                return;
            }
            const size_t k = n < kPiece - at ? n : kPiece - at;
            memcpy(_p[i] + at, src, k);
            _size += k;
            src += k;
            n -= k;
        }
    }
    bool   ok() const { return _ok; }
    size_t size() const { return _size; }

    // Into anything with write(const uint8_t *, size_t); false if cut short.
    template <typename Out> bool writeTo(Out &out) const
    {
        if (!_ok) return false;
        for (size_t at = 0; at < _size; at += kPiece)
        {
            const size_t k = _size - at < kPiece ? _size - at : kPiece;
            if (out.write(_p[at / kPiece], k) != k) return false;
        }
        return true;
    }

private:
    uint8_t *_p[kPieces] = {};
    size_t   _size = 0;
    bool     _ok = true;
};
