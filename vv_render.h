// SPDX-License-Identifier: MIT
// vv_render.h — builds the reshaped IR in the background (main loop).
//
// h(n) = gain * envelope(n) * source(position(n)). One pass walks all
// partitions from the start of the IR to the tail: decode + resample + shape,
// FFT, store in the partition's unused slot, mark pending. Step() does one
// small piece so the main loop can keep polling the controls.
#pragma once
#include <cmath>
#include "vv_bank.h"
#include "vv_conv.h"

namespace vv
{
enum class Shape : uint8_t
{
    Natural,
    Gated,
    Reverse
};

struct IrParams
{
    int   ir     = 0;
    Shape shape  = Shape::Natural;
    float ratio  = 1.0f; // source samples per output sample; > 1 = smaller space
    float decay  = 1.0f; // decay time multiplier (Natural)
    float length = 1.0f; // seconds (Gated, Reverse)
    float bloom  = 0.0f; // fade-in time, seconds

    bool operator==(const IrParams &o) const
    {
        return ir == o.ir && shape == o.shape && ratio == o.ratio && decay == o.decay
               && length == o.length && bloom == o.bloom;
    }
};

class Renderer
{
  public:
    static constexpr float kSr = 48000.0f;

    void Init(const Bank &bank, Convolver &conv, Cx *work)
    {
        bank_ = &bank;
        conv_ = &conv;
        work_ = work;
        busy_ = false;
    }

    bool Busy() const { return busy_; }

    // Starts a pass. Allowed while one is running: it starts over from the front.
    void Start(const IrParams &p)
    {
        p_                 = p;
        ir_                = &bank_->Ir(p.ir);
        const float srcLen = (float)ir_->length / p.ratio;
        const float t60    = ir_->rt60 / p.ratio;
        float       len    = srcLen;
        rate_              = 0.0f;
        fade_              = 0.0f;
        switch(p.shape)
        {
            case Shape::Natural:
                rate_ = 6.9078f / kSr * (1.0f / (t60 * p.decay) - 1.0f / t60);
                if(p.decay < 1.0f) // stop at -66 dB: short decays also save CPU
                    len = fminf(len, 1.1f * t60 * p.decay * kSr);
                break;
            case Shape::Gated: // mostly undo the natural decay, then cut
                rate_ = -0.8f * 6.9078f / kSr / t60;
                len   = fminf(len, p.length * kSr);
                break;
            case Shape::Reverse: len = fminf(len, p.length * kSr); break;
        }
        len    = fminf(len, (float)kMaxIr);
        len_   = len < 64.0f ? 64 : (int)len;
        // Fade only where the source was cut short
        if((float)len_ < srcLen - 1.0f)
            fade_ = p.shape == Shape::Gated ? 480.0f : fminf(0.125f * (float)len_, 12000.0f);

        const float sum = ShapedEnergy(); // equal energy for every setting
        gain_           = sum > 1e-6f ? 1.0f / sqrtf(sum) : 1000.0f;

        level_ = part_ = 0;
        stage_ = CLAIM;
        busy_  = true;
    }

    // Returns false when there is nothing to do right now.
    bool Step()
    {
        if(!busy_)
            return false;
        Level &          lv = conv_->level[level_];
        const LevelSpec &s  = lv.Spec();
        const int        b  = s.b;
        switch(stage_)
        {
            case CLAIM:
            {
                if(lv.pending[part_])
                    return false; // the last update is still fading in
                slot_            = lv.cur[part_] ^ 1;
                const int  start = s.offset + part_ * b;
                const bool on    = start < len_ && part_ < lv.limit;
                if(!on)
                {
                    if(lv.active[slot_ ^ 1][part_])
                    {
                        lv.active[slot_][part_] = 0;
                        Publish(lv);
                    }
                    Next(s);
                    break;
                }
                pos_   = 0;
                stage_ = FILL;
                break;
            }
            case FILL:
            {
                const int n = b < kChunk ? b : kChunk;
                Fill(s.offset + part_ * b + pos_, n, work_ + pos_);
                ZeroCx(work_ + b + pos_, n);
                pos_ += n;
                if(pos_ >= b)
                {
                    pos_   = 0;
                    stage_ = TRANSFORM;
                }
                break;
            }
            case TRANSFORM:
                lv.Transform().Run(work_, pos_);
                if(++pos_ >= lv.Transform().Units())
                {
                    pos_   = 0;
                    stage_ = STORE;
                }
                break;
            case STORE:
            {
                int end = pos_ + kChunk;
                if(end >= b)
                    end = b + 1;
                SplitRuns(work_, 2 * b, pos_, end, 1.0f / (float)(2 * b), lv.H(slot_, part_, 0),
                      lv.H(slot_, part_, 1));
                pos_ = end;
                if(pos_ > b)
                {
                    lv.active[slot_][part_] = 1;
                    Publish(lv);
                    Next(s);
                }
                break;
            }
        }
        return true;
    }

    int Length() const { return len_; }

    // n in output samples
    float Envelope(float n) const
    {
        const bool  rev = p_.shape == Shape::Reverse;
        const float t   = rev ? (float)(len_ - 1) - n : n; // time since the source began
        float       g   = rate_ != 0.0f ? expf(-rate_ * t) : 1.0f;
        if(fade_ > 0.0f)
        {
            const float left = (float)len_ - t;
            if(left < fade_)
                g *= left > 0.0f ? left / fade_ : 0.0f;
        }
        const float up = p_.bloom * kSr;
        if(n < up)
            g *= (n / up) * (n / up);
        return g;
    }

  private:
    enum Stage : uint8_t
    {
        CLAIM,
        FILL,
        TRANSFORM,
        STORE
    };
    static constexpr int kChunk = 256;
    static constexpr int kFine  = 32; // energy resolution in the head
    static constexpr int kEnv   = 64; // envelope is linear between these points

    // Energy of the source under the envelope, before gain_. The envelope can fall
    // a lot within one block of the bank's table, and short IRs have nearly all
    // their energy there, so the 16-bit head is measured in small steps instead.
    float ShapedEnergy()
    {
        const int len = (int)ir_->length, head = (int)ir_->head;
        float     sum = 0.0f;
        for(int at = 0; at < head; at += kFine)
        {
            const float n = ((float)at + 0.5f * (float)kFine) / p_.ratio;
            if(n >= (float)len_)
                break;
            const int cnt = head - at < kFine ? head - at : kFine;
            float     e   = 0.0f;
            for(int ch = 0; ch < (int)ir_->channels; ch++)
            {
                bank_->Decode(*ir_, ch, at, cnt, srcL_);
                for(int i = 0; i < cnt; i++)
                    e += srcL_[i] * srcL_[i];
            }
            sum += e / (float)ir_->channels * PowerAt(n);
        }
        if(head < len) // the head is a whole number of table blocks then
        {
            const float *e = bank_->Energy(*ir_);
            for(int i = head / Bank::kEnergyBlock; i < (int)ir_->energyCount; i++)
            {
                const float n = ((float)i + 0.5f) * (float)Bank::kEnergyBlock / p_.ratio;
                if(n >= (float)len_)
                    break;
                sum += e[i] * PowerAt(n);
            }
        }
        return sum / p_.ratio;
    }

    // Envelope squared, n output samples after the source began
    float PowerAt(float n) const
    {
        const float g = Envelope(p_.shape == Shape::Reverse ? (float)(len_ - 1) - n : n);
        return g * g;
    }

    void Publish(Level &lv)
    {
        asm volatile("" ::: "memory"); // spectra must be written before the flag
        lv.pending[part_] = 1;
    }

    void Next(const LevelSpec &s)
    {
        stage_ = CLAIM;
        if(++part_ >= s.parts)
        {
            part_ = 0;
            if(++level_ >= kLevels)
                busy_ = false;
        }
    }

    // Samples [start, start + n) of the shaped IR
    void Fill(int start, int n, Cx *out)
    {
        const bool   rev   = p_.shape == Shape::Reverse;
        const double ratio = (double)p_.ratio;
        // Lowest source position used by this chunk
        const int    firstOut = rev ? len_ - start - n : start;
        const double low      = (double)firstOut * ratio;
        const int    base     = (int)floor(low);
        const float  frac0    = (float)(low - (double)base);
        const int    need     = (int)((float)n * p_.ratio) + 6;
        bank_->Decode(*ir_, 0, base - 1, need, srcL_);
        if(ir_->channels > 1)
            bank_->Decode(*ir_, 1, base - 1, need, srcR_);
        const float *sl = srcL_;
        const float *sr = ir_->channels > 1 ? srcR_ : srcL_;

        for(int i0 = 0; i0 < n; i0 += kEnv)
        {
            float       g  = gain_ * Envelope((float)(start + i0));
            const float g1 = gain_ * Envelope((float)(start + i0 + kEnv));
            const float dg = (g1 - g) * (1.0f / (float)kEnv);
            for(int i = i0; i < i0 + kEnv && i < n; i++, g += dg)
            {
                if(start + i >= len_)
                {
                    out[i].re = out[i].im = 0.0f;
                    continue;
                }
                const int   k = rev ? n - 1 - i : i;
                const float x = frac0 + (float)k * p_.ratio;
                const int   j = (int)x;
                const float f = x - (float)j;
                out[i].re     = Hermite(sl + j, f) * g;
                out[i].im     = Hermite(sr + j, f) * g;
            }
        }
    }

    // Interpolates between s[1] and s[2]; exact at f = 0
    static float Hermite(const float *s, float f)
    {
        const float c1 = 0.5f * (s[2] - s[0]);
        const float c2 = s[0] - 2.5f * s[1] + 2.0f * s[2] - 0.5f * s[3];
        const float c3 = 0.5f * (s[3] - s[0]) + 1.5f * (s[1] - s[2]);
        return ((c3 * f + c2) * f + c1) * f + s[1];
    }

    const Bank *  bank_;
    Convolver *   conv_;
    Cx *          work_; // 2 * kMaxB
    const BankIr *ir_;
    IrParams      p_;
    bool          busy_;
    Stage         stage_;
    int           level_, part_, slot_, pos_, len_;
    float         rate_, fade_, gain_;
    float         srcL_[2 * kChunk + 8], srcR_[2 * kChunk + 8];
};
} // namespace vv
