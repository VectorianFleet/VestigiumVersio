// SPDX-License-Identifier: MIT
// vv_bank.h — read-only view of the IR bank made by tools/build_ir_bank.py.
// The layout is documented there; keep the two in sync.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>

namespace vv
{
struct BankHeader
{
    char     magic[4];
    uint32_t numCats, numIrs, totalBytes;
};
struct BankCat
{
    uint32_t first, count;
    char     name[24];
};
struct BankIr
{
    uint32_t dataOff, length, channels, head, energyOff, energyCount;
    float    rt60;
    uint32_t reserved;
    char     name[32];
};

class Bank
{
  public:
    static constexpr int kBlock       = 32;
    static constexpr int kEnergyBlock = 1024;

    bool Init(const uint8_t *blob)
    {
        base_ = blob;
        for(int i = 0; i < 64; i++)
            scale_[i] = powf(2.0f, -0.5f * (float)i) / 127.0f;
        const BankHeader &h = Header();
        return std::memcmp(h.magic, "VIR1", 4) == 0 && h.numCats > 0 && h.numIrs > 0;
    }

    int            NumCats() const { return (int)Header().numCats; }
    const BankCat &Cat(int i) const
    {
        return reinterpret_cast<const BankCat *>(base_ + sizeof(BankHeader))[i];
    }
    const BankIr &Ir(int i) const
    {
        return reinterpret_cast<const BankIr *>(base_ + sizeof(BankHeader)
                                                + Header().numCats * sizeof(BankCat))[i];
    }
    const float *Energy(const BankIr &ir) const
    {
        return reinterpret_cast<const float *>(base_ + ir.energyOff);
    }

    // Decodes samples [start, start + n) of one channel. Positions outside the
    // IR read as zero.
    void Decode(const BankIr &ir, int ch, int start, int n, float *out) const
    {
        const int len = (int)ir.length, head = (int)ir.head;
        const int blockBytes = kBlock + 1;
        if(ch >= (int)ir.channels)
            ch = 0;
        const uint8_t *p = base_ + ir.dataOff
                           + (size_t)ch * (2 * head + (len - head) / kBlock * blockBytes);
        const int16_t *h16  = reinterpret_cast<const int16_t *>(p);
        const uint8_t *tail = p + 2 * head;

        int i = 0;
        for(; i < n && start + i < 0; i++)
            out[i] = 0.0f;
        for(; i < n && start + i < head; i++)
            out[i] = (float)h16[start + i] * (1.0f / 32767.0f);
        while(i < n && start + i < len)
        {
            const int      t   = start + i - head;
            const uint8_t *blk = tail + (size_t)(t / kBlock) * blockBytes;
            const float    s   = scale_[blk[0] & 63];
            const int8_t * q   = reinterpret_cast<const int8_t *>(blk + 1);
            for(int k = t % kBlock; k < kBlock && i < n; k++, i++)
                out[i] = (float)q[k] * s;
        }
        for(; i < n; i++)
            out[i] = 0.0f;
    }

  private:
    const BankHeader &Header() const { return *reinterpret_cast<const BankHeader *>(base_); }

    const uint8_t *base_;
    float          scale_[64];
};
} // namespace vv
