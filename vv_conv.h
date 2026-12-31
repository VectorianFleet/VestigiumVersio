// SPDX-License-Identifier: MIT
// vv_conv.h — zero-latency stereo convolver with non-uniform partitions.
//
// The IR is covered by four levels of FFT partitions (overlap-save, block B,
// FFT size 2B):
//
//   level  B     partitions  covers IR samples
//   0      64     8               0 ..    511
//   1      256   14             512 ..   4095
//   2      2048   6            4096 ..  16383
//   3      8192  33           16384 .. 286719   (5.97 s)
//
// Level 0 runs completely inside each audio block, so the wet signal has no
// delay beyond the block itself. Every other level starts 2B into the IR. That
// leaves it B samples to finish, and its work is cut into small units that are
// spread evenly over those B/64 callbacks.
//
// Left and right share one complex FFT: z = L + jR.
//
// Replacing the IR: each partition has two spectrum slots. The renderer (main
// loop) fills the unused slot and sets `pending`. The convolver (audio
// interrupt) then crossfades that partition over one block of its level and
// flips `cur`. A few partitions move per block, so a new IR sweeps in from
// front to tail without running two full convolutions.
//
// All memory is zeroed in Init(). No constructors: parts live in SDRAM, which
// isn't running yet when global constructors run.
#pragma once
#include <cstdint>
#include <cstring>
#include "vv_fft.h"

namespace vv
{
static constexpr int kAudioBlock = 64;
static constexpr int kLevels     = 4;
static constexpr int kMaxParts   = 33;
static constexpr int kMaxB       = 8192;
static constexpr int kRing       = 32768; // input history / output accumulator
static constexpr int kMaxIr      = 286720; // tools/build_ir_bank.py MAX_LEN

// CPU cycle counter for balancing the work; stands still on the PC
static inline uint32_t Cycles()
{
#ifdef __arm__
    return DWT->CYCCNT;
#else
    return 0;
#endif
}

struct LevelSpec
{
    int b, parts, offset, fadeGroup;
};
static constexpr LevelSpec kSpec[kLevels] = {
    {64, 8, 0, 2},
    {256, 14, 512, 3},
    {2048, 6, 4096, 2},
    {8192, 33, 16384, 4},
};
static_assert(kSpec[3].offset + kSpec[3].parts * kSpec[3].b == kMaxIr, "IR coverage");

// Complex values from one stored half spectrum (B + 1 bins) to the next,
// rounded up to whole cache lines
static constexpr int Stride(int b) { return b + 8; }

static constexpr int SpectrumSize(int level) // all partitions, both channels
{
    return 2 * kSpec[level].parts * Stride(kSpec[level].b);
}

// ─── Memory, placed by the firmware ──────────────────────────────────────────
// The two short levels run through their spectra every 64 and 256 samples, so
// those live in internal RAM. The long ones are in SDRAM, which is only fast
// when read in long runs: one SDRAM bank is 16 MB of consecutive addresses with
// a single open 2 KB row, and changing rows costs far more than reading one. So
// what is used together (x, h of either slot, rings) is in different banks.
struct ConvSdram
{
    static constexpr int kBank = 16 * 1024 * 1024;
    static constexpr int kSize = SpectrumSize(2) + SpectrumSize(3);
    Cx      x[kSize]; // input spectra
    uint8_t gap0[kBank - sizeof(Cx) * kSize];
    Cx      h0[kSize]; // IR spectra, slot 0
    uint8_t gap1[kBank - sizeof(Cx) * kSize];
    Cx      h1[kSize]; // slot 1
    uint8_t gap2[kBank - sizeof(Cx) * kSize];
    Cx      in[kRing];
    Cx      out[kRing];
};
struct ConvTcm // DTCM
{
    Cx x0[SpectrumSize(0)], h0[2][SpectrumSize(0)];
    Cx x1[SpectrumSize(1)];
};
struct ConvD2 // SRAM in the D2 domain
{
    Cx h1[2][SpectrumSize(1)];
};
struct ConvSram // internal RAM: FFT work buffers and twiddles
{
    Cx work3[2 * kMaxB + 2];
    Cx work2[2 * 2048 + 2];
    Cx work1[2 * 256 + 2];
    Cx work0[2 * 64 + 2];
    Cx tw3[Fft::TwiddleCount(16384)];
    Cx tw2[Fft::TwiddleCount(4096)];
    Cx tw1[Fft::TwiddleCount(512)];
    Cx tw0[Fft::TwiddleCount(128)];
};

// ─── Half-spectrum helpers ───────────────────────────────────────────────────
// Splits bins [k0, k1) of FFT(l + j r) into the spectra of l and r, times s
static inline void Split(const Cx *z, int n, int k0, int k1, float s, Cx *l, Cx *r)
{
    s *= 0.5f;
    for(int k = k0; k < k1; k++)
    {
        const Cx a = z[k], b = z[(n - k) & (n - 1)];
        l[k].re = (a.re + b.re) * s;
        l[k].im = (a.im - b.im) * s;
        r[k].re = (a.im + b.im) * s;
        r[k].im = (b.re - a.re) * s;
    }
}

// Split for a destination in SDRAM: writes l and r one after the other instead of
// jumping between them. At most 257 bins.
static inline void SplitRuns(const Cx *z, int n, int k0, int k1, float s, Cx *l, Cx *r)
{
    Cx        tl[257], tr[257];
    const int cnt = k1 - k0;
    Split(z, n, k0, k1, s, tl - k0, tr - k0);
    CopyCx(l + k0, tl, cnt);
    CopyCx(r + k0, tr, cnt);
}

// Inverse of Split, in place: w holds Y_L at [0..B] and Y_R at [B+1..2B+1] and
// becomes Y_L + j Y_R over all 2B bins with re/im swapped, so that a forward
// FFT computes the inverse one. Pairs [k0, k1) of B/2; the last also does bin B.
static inline void Merge(Cx *w, int b, int k0, int k1)
{
    Cx *yr = w + b + 1;
    for(int k = k0; k < k1; k++)
    {
        const int m  = b - 1 - k;
        const Cx  lk = w[k], rk = yr[k], lm = w[m], rm = yr[m];
        w[k].re         = lk.im + rk.re;
        w[k].im         = lk.re - rk.im;
        w[2 * b - k].re = rk.re - lk.im;
        w[2 * b - k].im = lk.re + rk.im;
        w[m].re         = lm.im + rm.re;
        w[m].im         = lm.re - rm.im;
        w[2 * b - m].re = rm.re - lm.im;
        w[2 * b - m].im = lm.re + rm.im;
    }
    if(k1 == b / 2)
    {
        const Cx l = w[b], r = yr[b];
        w[b].re    = l.im + r.re;
        w[b].im    = l.re - r.im;
    }
}

// ─── One partition size ──────────────────────────────────────────────────────
class Level
{
  public:
    void Init(const LevelSpec &spec, Cx *work, Cx *tw, Cx *in, Cx *out, Cx *x, Cx *h0, Cx *h1)
    {
        spec_ = spec;
        work_ = work;
        in_   = in;
        out_  = out;
        x_    = x;
        h_[0] = h0;
        h_[1] = h1;
        fft_.Init(2 * spec.b, tw);
        xPos_   = 0;
        limit   = spec.parts;
        nPhase_ = phase_ = unit_ = 0;
        nFade_                   = 0;
        phaseCycles_             = 0;
        for(int t = 0; t < kTypes; t++)
            rate[t] = 1.0f;
        for(int p = 0; p < kMaxParts; p++)
        {
            cur[p] = pending[p] = 0;
            active[0][p] = active[1][p] = 0;
        }
    }

    const Fft &      Transform() const { return fft_; }
    const LevelSpec &Spec() const { return spec_; }
    Cx *             H(int slot, int p, int ch) { return h_[slot] + (2 * p + ch) * Stride(spec_.b); }

    // Shared with the renderer; see the header comment
    volatile uint8_t cur[kMaxParts], pending[kMaxParts], active[2][kMaxParts];
    volatile int     limit; // partitions in use, lowered by the overload guard

    static constexpr int kTypes = 8;
    float                rate[kTypes]; // measured / estimated cost, per type of work

    // Audio interrupt, once per block. `now` = samples received so far.
    void Tick(uint32_t now)
    {
        const uint32_t phase = now & (uint32_t)(spec_.b - 1);
        if(phase == 0)
            Begin(now);
        const int   slices = spec_.b / kAudioBlock;
        const int   slice  = (int)phase / kAudioBlock;
        const float target = total_ * (float)(slice + 1) / (float)slices;
        const bool  last   = slice == slices - 1;
        while(phase_ < nPhase_ && (last || done_ < target))
        {
            const Phase &  ph = ph_[phase_];
            const uint32_t t  = Cycles();
            RunUnit(ph.type, unit_);
            phaseCycles_ += Cycles() - t;
            done_ += ph.cost;
            if(++unit_ >= ph.units)
            {
                Learn(ph);
                unit_ = 0;
                phase_++;
                if(phase_ == nPhase_)
                    Finish();
            }
        }
    }

  private:
    enum Type : uint8_t
    {
        LOAD,
        FFT,
        STORE,
        MAC,
        MERGE,
        OUT,
        MAC_DIFF,
        OUT_FADE
    };
    struct Phase
    {
        Type  type;
        int   units;
        float cost; // per unit, in CPU cycles; only used to balance slices
    };
    static constexpr int kElems = 256; // time samples per LOAD/OUT unit
    static constexpr int kBins  = 128; // bins per spectral unit
    static constexpr int kGroup = 4;   // partitions per MAC unit

    static int Div(int a, int b) { return (a + b - 1) / b; }
    static int Min(int a, int b) { return a < b ? a : b; }

    // Estimates are never right for every memory and cache situation, so each
    // finished phase corrects the ones used for the next block
    void Learn(const Phase &ph)
    {
        const float estimate = (float)ph.units * ph.cost;
        if(phaseCycles_ > 0 && estimate > 0.0f)
        {
            float r = rate[ph.type] * (float)phaseCycles_ / estimate;
            r       = r < 0.1f ? 0.1f : (r > 10.0f ? 10.0f : r);
            rate[ph.type] += 0.25f * (r - rate[ph.type]);
        }
        phaseCycles_ = 0;
    }

    void Add(Type t, int units, float cost)
    {
        cost *= rate[t];
        ph_[nPhase_++] = {t, units, cost};
        total_ += (float)units * cost;
    }

    void Begin(uint32_t now)
    {
        const int b = spec_.b, n = 2 * b;
        t0_    = now;
        nMac_  = 0;
        nFade_ = 0;
        for(int p = 0; p < spec_.parts; p++)
        {
            int slot = cur[p];
            if(pending[p])
            {
                if(p >= limit)
                {
                    cur[p]     = (uint8_t)(slot ^ 1);
                    pending[p] = 0;
                }
                else if(nFade_ < spec_.fadeGroup)
                {
                    fade_[nFade_++] = (uint8_t)p;
                    slot ^= 1;
                }
            }
            if(p < limit && active[slot][p])
            {
                macPart_[nMac_]   = (uint8_t)p;
                macSlot_[nMac_++] = (uint8_t)slot;
            }
        }
        nPhase_ = phase_ = unit_ = 0;
        total_ = done_ = 0.0f;
        chunks_        = Div(b, kBins);
        macGroups_     = nMac_ ? Div(nMac_, kGroup) : 1;
        const int fu   = fft_.Units();
        const int e    = Min(kElems, b);
        const int s    = Min(kBins, b);
        Add(LOAD, n / e, 12.0f * e);
        Add(FFT, fu, 45.0f * Min(Fft::kChunk, n / 4));
        Add(STORE, chunks_, 50.0f * s);
        Add(MAC, 2 * chunks_ * macGroups_, 35.0f * s * nMac_ / macGroups_ + 100.0f);
        Add(MERGE, Div(b / 2, kBins), 60.0f * Min(kBins, b / 2));
        Add(FFT, fu, 45.0f * Min(Fft::kChunk, n / 4));
        Add(OUT, b / e, 25.0f * e);
        if(nFade_)
        {
            Add(MAC_DIFF, 2 * chunks_ * nFade_, 55.0f * s);
            Add(MERGE, Div(b / 2, kBins), 60.0f * Min(kBins, b / 2));
            Add(FFT, fu, 45.0f * Min(Fft::kChunk, n / 4));
            Add(OUT_FADE, b / e, 30.0f * e);
        }
    }

    void Finish()
    {
        for(int i = 0; i < nFade_; i++)
        {
            cur[fade_[i]] = (uint8_t)(cur[fade_[i]] ^ 1);
            asm volatile("" ::: "memory");
            pending[fade_[i]] = 0;
        }
        nFade_ = 0;
        xPos_  = xPos_ + 1 == spec_.parts ? 0 : xPos_ + 1;
    }

    Cx *X(int p, int ch) // input spectrum p blocks ago (0 = this job's)
    {
        int s = xPos_ - p;
        if(s < 0)
            s += spec_.parts;
        return x_ + (2 * s + ch) * Stride(spec_.b);
    }

    void BinRange(int chunk, int &k0, int &k1) const
    {
        const int w = Min(kBins, spec_.b);
        k0          = chunk * w;
        k1          = chunk == chunks_ - 1 ? spec_.b + 1 : k0 + w;
    }

    void RunUnit(Type type, int u)
    {
        const int b = spec_.b, n = 2 * b;
        const int e = Min(kElems, b);
        switch(type)
        {
            case LOAD:
            {
                const Cx *src = in_ + ((t0_ - (uint32_t)n + (uint32_t)(u * e)) & (kRing - 1));
                CopyCx(work_ + u * e, src, e);
                break;
            }
            case FFT: fft_.Run(work_, u); break;
            case STORE:
            {
                int k0, k1;
                BinRange(u, k0, k1);
                SplitRuns(work_, n, k0, k1, 1.0f, X(0, 0), X(0, 1));
                break;
            }
            case MAC:
            {
                const int g  = u % macGroups_;
                const int ch = u / macGroups_ / chunks_;
                int       k0, k1;
                BinRange(u / macGroups_ % chunks_, k0, k1);
                Cx *y = work_ + ch * (b + 1);
                if(g == 0)
                    ZeroCx(y + k0, k1 - k0);
                const int first = g * kGroup;
                const int cnt   = Min(kGroup, nMac_ - first);
                if(cnt == kGroup && b <= 256) // internal RAM
                    Mac4(y, first, ch, k0, k1);
                else
                    for(int i = first; i < first + cnt; i++)
                        Mac1(y, X(macPart_[i], ch), H(macSlot_[i], macPart_[i], ch), k0, k1);
                break;
            }
            case MERGE:
            {
                const int w = Min(kBins, b / 2);
                Merge(work_, b, u * w, (u + 1) * w);
                break;
            }
            case OUT:
            {
                const Cx *y = work_ + b + u * e;
                Cx *      o = Out(u * e);
                for(int i = 0; i < e; i++) // re/im are swapped, see Merge
                {
                    o[i].re += y[i].im;
                    o[i].im += y[i].re;
                }
                break;
            }
            case MAC_DIFF: // (old - new) spectrum of the partitions being replaced
            {
                const int f  = u % nFade_;
                const int ch = u / nFade_ / chunks_;
                int       k0, k1;
                BinRange(u / nFade_ % chunks_, k0, k1);
                Cx *y = work_ + ch * (b + 1);
                if(f == 0)
                    ZeroCx(y + k0, k1 - k0);
                const int p = fade_[f], old = cur[p];
                if(active[old][p])
                    Mac1(y, X(p, ch), H(old, p, ch), k0, k1);
                if(active[old ^ 1][p])
                    Mac1Sub(y, X(p, ch), H(old ^ 1, p, ch), k0, k1);
                break;
            }
            case OUT_FADE:
            {
                const Cx *  y    = work_ + b + u * e;
                Cx *        o    = Out(u * e);
                const float step = 1.0f / (float)b;
                for(int i = 0; i < e; i++)
                {
                    const float g = 1.0f - ((float)(u * e + i) + 0.5f) * step;
                    o[i].re += g * y[i].im;
                    o[i].im += g * y[i].re;
                }
                break;
            }
        }
    }

    // This job covers input [t0-B, t0), so its output starts at t0 - B + offset
    Cx *Out(int i)
    {
        return out_
               + ((t0_ - (uint32_t)spec_.b + (uint32_t)spec_.offset + (uint32_t)i) & (kRing - 1));
    }

    // One partition over a run of bins: the pattern SDRAM likes, see ConvSdram.
    // Prefetching lets the next cache lines load during the arithmetic.
    static void Mac1(Cx *__restrict y, const Cx *__restrict x, const Cx *__restrict h, int k0, int k1)
    {
        for(int k = k0; k < k1; k++)
        {
            if((k & 3) == 0)
            {
                __builtin_prefetch(x + k + 8);
                __builtin_prefetch(h + k + 8);
            }
            const Cx a = x[k], c = h[k];
            float    re = y[k].re, im = y[k].im;
            re += a.re * c.re;
            im += a.re * c.im;
            re -= a.im * c.im;
            im += a.im * c.re;
            y[k].re = re;
            y[k].im = im;
        }
    }
    static void
    Mac1Sub(Cx *__restrict y, const Cx *__restrict x, const Cx *__restrict h, int k0, int k1)
    {
        for(int k = k0; k < k1; k++)
        {
            const Cx a = x[k], c = h[k];
            float    re = y[k].re, im = y[k].im;
            re -= a.re * c.re;
            im -= a.re * c.im;
            re += a.im * c.im;
            im -= a.im * c.re;
            y[k].re = re;
            y[k].im = im;
        }
    }

    // One product per statement, so each compiles to a fused multiply-add.
    // Four partitions at once keep the sums in registers.
    void Mac4(Cx *__restrict y, int first, int ch, int k0, int k1)
    {
        const Cx *__restrict x[kGroup];
        const Cx *__restrict h[kGroup];
        for(int i = 0; i < kGroup; i++)
        {
            const int p = macPart_[first + i];
            x[i]        = X(p, ch);
            h[i]        = H(macSlot_[first + i], p, ch);
        }
        const Cx *x0 = x[0], *x1 = x[1], *x2 = x[2], *x3 = x[3];
        const Cx *h0 = h[0], *h1 = h[1], *h2 = h[2], *h3 = h[3];
        for(int k = k0; k < k1; k++)
        {
            if((k & 3) == 0)
                for(int i = 0; i < kGroup; i++)
                {
                    __builtin_prefetch(x[i] + k + 4);
                    __builtin_prefetch(h[i] + k + 4);
                }
            float re = y[k].re, im = y[k].im;
            re += x0[k].re * h0[k].re;
            im += x0[k].re * h0[k].im;
            re -= x0[k].im * h0[k].im;
            im += x0[k].im * h0[k].re;
            re += x1[k].re * h1[k].re;
            im += x1[k].re * h1[k].im;
            re -= x1[k].im * h1[k].im;
            im += x1[k].im * h1[k].re;
            re += x2[k].re * h2[k].re;
            im += x2[k].re * h2[k].im;
            re -= x2[k].im * h2[k].im;
            im += x2[k].im * h2[k].re;
            re += x3[k].re * h3[k].re;
            im += x3[k].re * h3[k].im;
            re -= x3[k].im * h3[k].im;
            im += x3[k].im * h3[k].re;
            y[k].re = re;
            y[k].im = im;
        }
    }

    LevelSpec spec_;
    Fft       fft_;
    Cx *      work_, *in_, *out_, *x_, *h_[2];
    int       xPos_, chunks_, macGroups_;
    uint32_t  t0_;
    Phase     ph_[12];
    int       nPhase_, phase_, unit_;
    float     total_, done_;
    uint32_t  phaseCycles_;
    uint8_t   macPart_[kMaxParts], macSlot_[kMaxParts], fade_[kMaxParts];
    int       nMac_, nFade_;
};

// ─── The whole convolver ─────────────────────────────────────────────────────
class Convolver
{
  public:
    void Init(ConvSdram &ext, ConvSram &fast, ConvTcm &tcm, ConvD2 &d2)
    {
        ZeroCx(ext.x, ConvSdram::kSize);
        ZeroCx(ext.h0, ConvSdram::kSize);
        ZeroCx(ext.h1, ConvSdram::kSize);
        ZeroCx(ext.in, kRing);
        ZeroCx(ext.out, kRing);
        ZeroCx(reinterpret_cast<Cx *>(&fast), sizeof(fast) / sizeof(Cx));
        ZeroCx(reinterpret_cast<Cx *>(&tcm), sizeof(tcm) / sizeof(Cx));
        ZeroCx(reinterpret_cast<Cx *>(&d2), sizeof(d2) / sizeof(Cx));
        ext_ = &ext;
        now_ = 0;
        const int o3 = SpectrumSize(2);
        level[0].Init(kSpec[0], fast.work0, fast.tw0, ext.in, ext.out, tcm.x0, tcm.h0[0], tcm.h0[1]);
        level[1].Init(kSpec[1], fast.work1, fast.tw1, ext.in, ext.out, tcm.x1, d2.h1[0], d2.h1[1]);
        level[2].Init(kSpec[2], fast.work2, fast.tw2, ext.in, ext.out, ext.x, ext.h0, ext.h1);
        level[3].Init(kSpec[3], fast.work3, fast.tw3, ext.in, ext.out, ext.x + o3, ext.h0 + o3,
                      ext.h1 + o3);
    }

    // One audio block: kAudioBlock stereo samples (re = left, im = right)
    void Process(const Cx *in, Cx *out)
    {
        CopyCx(ext_->in + (now_ & (kRing - 1)), in, kAudioBlock);
        now_ += kAudioBlock;
        for(int l = 0; l < kLevels; l++)
        {
#ifdef VV_LOG
            const uint32_t t = DWT->CYCCNT;
            level[l].Tick(now_);
            cycles[l] = cycles[l] + (DWT->CYCCNT - t);
#else
            level[l].Tick(now_);
#endif
        }
        Cx *o = ext_->out + ((now_ - kAudioBlock) & (kRing - 1));
        CopyCx(out, o, kAudioBlock);
        ZeroCx(o, kAudioBlock);
    }

    Level level[kLevels];
#ifdef VV_LOG
    volatile uint32_t cycles[kLevels]; // spent per level, taken by the log
#endif

  private:
    ConvSdram *ext_;
    uint32_t   now_;
};
} // namespace vv
