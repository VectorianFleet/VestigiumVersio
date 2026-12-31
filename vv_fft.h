// SPDX-License-Identifier: MIT
// vv_fft.h — in-place complex FFT that can run in small slices.
//
// Radix-4 decimation in frequency (one radix-2 pass when log2(N) is odd), then
// a bit-reversal pass. All the work is divided into Units() pieces that must be
// run in order; anything else can happen between two pieces.
#pragma once
#include <cmath>
#include <cstdint>

namespace vv
{
struct Cx
{
    float re, im;
};

// newlib-nano's memcpy and memset go byte by byte, far too slow for audio
static inline void CopyCx(Cx *__restrict d, const Cx *__restrict s, int n)
{
    for(int i = 0; i < n; i++)
        d[i] = s[i];
}
static inline void ZeroCx(Cx *d, int n)
{
    for(int i = 0; i < n; i++)
        d[i].re = d[i].im = 0.0f;
}

class Fft
{
  public:
    static constexpr int kChunk = 256; // butterflies per unit
    static constexpr int kRev   = 512; // elements per bit-reversal unit

    // Number of twiddles Init() writes for a size
    static constexpr int TwiddleCount(int n) { return n < 4 ? 0 : 3 * (n / 4) + TwiddleCount(n / 4); }

    // Fills tw (TwiddleCount(n) entries). Uses sinf/cosf: call at boot only.
    void Init(int n, Cx *tw)
    {
        n_    = n;
        log2_ = 0;
        while((1 << log2_) < n)
            log2_++;
        passes_ = (log2_ + 1) / 2;
        Cx *t   = tw;
        int p   = 0;
        for(int m = n; m >= 4; m /= 4, p++)
        {
            tw_[p] = t;
            for(int j = 0; j < m / 4; j++)
                for(int k = 1; k <= 3; k++, t++)
                {
                    const float a = -6.283185307179586f * (float)(j * k) / (float)m;
                    t->re         = cosf(a);
                    t->im         = sinf(a);
                }
        }
        const int bf  = n / 4;
        perPass_      = bf > kChunk ? bf / kChunk : 1;
        revUnits_     = n > kRev ? n / kRev : 1;
        for(int i = 0; i < 256; i++)
        {
            int r = 0;
            for(int b = 0; b < 8; b++)
                r |= ((i >> b) & 1) << (7 - b);
            rev8_[i] = (uint8_t)r;
        }
    }

    int Units() const { return passes_ * perPass_ + revUnits_; }

    void Run(Cx *x, int unit) const
    {
        const int fftUnits = passes_ * perPass_;
        if(unit >= fftUnits)
        {
            Reverse(x, unit - fftUnits);
            return;
        }
        const int pass = unit / perPass_;
        const int m    = n_ >> (2 * pass);
        if(m == 2)
            Radix2(x, unit % perPass_);
        else
            Radix4(x, pass, m, unit % perPass_);
    }

    void RunAll(Cx *x) const
    {
        for(int u = 0; u < Units(); u++)
            Run(x, u);
    }

  private:
    void Radix4(Cx *x, int pass, int m, int part) const
    {
        const int q     = m / 4;
        const int count = n_ / 4 / perPass_;
        int       i     = part * count;
        const int end   = i + count;
        while(i < end)
        {
            const int j0 = i % q;
            int       n  = q - j0;
            if(n > end - i)
                n = end - i;
            Cx *      a = x + (i / q) * m + j0;
            Cx *      b = a + q;
            Cx *      c = b + q;
            Cx *      d = c + q;
            const Cx *w = tw_[pass] + 3 * j0;
            for(int k = 0; k < n; k++, a++, b++, c++, d++, w += 3)
            {
                const float t0r = a->re + c->re, t0i = a->im + c->im;
                const float t1r = a->re - c->re, t1i = a->im - c->im;
                const float t2r = b->re + d->re, t2i = b->im + d->im;
                const float t3r = b->im - d->im, t3i = d->re - b->re; // -j(b - d)
                a->re = t0r + t2r;
                a->im = t0i + t2i;
                const float y1r = t1r + t3r, y1i = t1i + t3i;
                const float y2r = t0r - t2r, y2i = t0i - t2i;
                const float y3r = t1r - t3r, y3i = t1i - t3i;
                // Outputs in 0,2,1,3 order leave the result bit-reversed
                b->re = y2r * w[1].re - y2i * w[1].im;
                b->im = y2r * w[1].im + y2i * w[1].re;
                c->re = y1r * w[0].re - y1i * w[0].im;
                c->im = y1r * w[0].im + y1i * w[0].re;
                d->re = y3r * w[2].re - y3i * w[2].im;
                d->im = y3r * w[2].im + y3i * w[2].re;
            }
            i += n;
        }
    }

    void Radix2(Cx *x, int part) const
    {
        const int count = n_ / 2 / perPass_;
        Cx *      a     = x + 2 * part * count;
        for(int k = 0; k < count; k++, a += 2)
        {
            const Cx p = a[0], r = a[1];
            a[0].re = p.re + r.re;
            a[0].im = p.im + r.im;
            a[1].re = p.re - r.re;
            a[1].im = p.im - r.im;
        }
    }

    void Reverse(Cx *x, int part) const
    {
        const int count = n_ / revUnits_;
        for(int i = part * count, end = i + count; i < end; i++)
        {
            const int r = ((rev8_[i & 255] << 8) | rev8_[i >> 8]) >> (16 - log2_);
            if(i < r)
            {
                const Cx t = x[i];
                x[i]       = x[r];
                x[r]       = t;
            }
        }
    }

    int       n_, log2_, passes_, perPass_, revUnits_;
    const Cx *tw_[8];
    uint8_t   rev8_[256];
};
} // namespace vv
