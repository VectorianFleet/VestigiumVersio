// firmware_cli.cpp â€” boots the unmodified VestigiumVersio.cpp on the PC through
// VersioRack's libDaisy stand-in and works the panel. See README.md, "Tests".
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>
#include "firmware.hpp"

asm(".section .rdata,\"dr\"\n.balign 32\n.globl ir_bank\nir_bank:\n.incbin \"ir_bank.bin\"\n"
    ".data\n.globl _ssram1_bss\n.globl _esram1_bss\n_ssram1_bss:\n_esram1_bss:\n.quad 0\n.text\n");

#include "../vv_render.h"
namespace fw
{
#define main firmware_main
#include "../VestigiumVersio.cpp"
#undef main
} // namespace fw

static Runner   run(&fw::firmware_main);
static bool     nan_ = false;
static int      bad  = 0;
static uint32_t rng  = 1;

struct Result
{
    float peak, maxDiffFromIn;
};

// Plays `sec` of audio at about real time: noise at `amp`, or silence
static Result Play(float sec, float amp)
{
    float        l[64], r[64], ol[64], orr[64];
    const float *in[2]  = {l, r};
    float *      out[2] = {ol, orr};
    Result       res    = {0, 0};
    const auto   t0     = std::chrono::steady_clock::now();
    for(int b = 0; b < (int)(sec * 750); b++)
    {
        for(int i = 0; i < 64; i++)
        {
            rng  = rng * 1664525u + 1013904223u;
            l[i] = amp * ((float)(rng >> 8) / 8388608.0f - 1.0f);
            r[i] = -0.5f * l[i];
        }
        run.RunBlock(in, out, 64);
        for(int i = 0; i < 64; i++)
        {
            if(!std::isfinite(ol[i]) || !std::isfinite(orr[i]))
                nan_ = true;
            res.peak = fmaxf(res.peak, fmaxf(fabsf(ol[i]), fabsf(orr[i])));
            res.maxDiffFromIn
                = fmaxf(res.maxDiffFromIn, fmaxf(fabsf(ol[i] - l[i]), fabsf(orr[i] - r[i])));
        }
        std::this_thread::sleep_until(t0 + std::chrono::microseconds((int64_t)(b + 1) * 1333));
    }
    return res;
}

static void Check(bool ok, const char *what, float v = 0)
{
    std::printf("%s %s (%.5f)\n", ok ? "ok  " : "FAIL", what, v);
    bad += !ok;
}

static void Press(int ms)
{
    run.board.tap = true;
    Play(ms * 0.001f, 0);
    run.board.tap = false;
    Play(0.1f, 0);
}

// firmware_cli panel | stress — two independent halves, to run side by side
int main(int argc, char **argv)
{
    const bool stress = argc > 1 && argv[1][0] == 's';
    versio_emu::Board &b = run.board;
    run.Start();
    const float knobs[7] = {0.0f, 0.0f, 0.5f, 0.1f, 0.5f, 0.5f, 0.0f};
    for(int i = 0; i < 7; i++)
        b.knob[i] = knobs[i];
    b.sw[0]      = 0;
    b.sw[1]      = 1;
    b.knobJitter = true;
    for(int i = 0; i < 500 && !b.callback.load(); i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    Check(b.callback.load() != nullptr, "boots and starts audio");
    Check(b.blockSize == 64, "block size", (float)b.blockSize);
    Play(2.5f, 0);

    Result r;
    if(!stress)
    {
    b.knobJitter = false;
    Play(0.3f, 0);
    r = Play(0.5f, 0.5f);
    Check(r.maxDiffFromIn < 1e-4f, "Blend fully left passes the dry signal untouched", r.maxDiffFromIn);
    b.knobJitter = true;

    b.knob[0] = 1.0f;
    Play(7.0f, 0); // let the tail die
    r = Play(0.5f, 0);
    Check(r.peak < 1e-4f, "silence in, silence out", r.peak);
    b.gate = true;
    r      = Play(0.5f, 0);
    b.gate = false;
    Check(r.peak > 0.01f, "gate pings the space", r.peak);
    r = Play(1.0f, 0.3f);
    Check(r.peak > 0.1f && r.peak <= 1.0f, "wet signal present and limited", r.peak);

    const int before = fw::category;
    // Windows sleeps in steps of up to 16 ms, which stretches the 8-step debounce
    Press(300);
    Check(fw::category == (before + 1) % fw::bank.NumCats(), "short press: next category",
          (float)fw::category);
    Check(fw::playingIr == (int)fw::bank.Cat(fw::category).first + fw::slot,
          "the new category's IR is playing", (float)fw::playingIr);
    b.knob[3] = 0.9f;
    Play(0.3f, 0);
    Check(fw::slot == (int)fw::bank.Cat(fw::category).count - 1
              && fw::playingIr == (int)fw::bank.Cat(fw::category).first + fw::slot,
          "Index selects another IR", (float)fw::playingIr);
    Press(900);
    Check(fw::category == (before + 1) % fw::bank.NumCats(), "long press keeps the category",
          (float)fw::category);

    }
    else
    {
    // Everything moving at once, with loud input
    b.knob[0] = 1.0f;
    for(int i = 0; i < 24; i++)
    {
        for(int k = 1; k < 7; k++)
        {
            rng       = rng * 1664525u + 1013904223u;
            b.knob[k] = (float)(rng >> 8) / 16777216.0f;
        }
        b.sw[0] = i % 3;
        b.sw[1] = (i / 3) % 3;
        if(i % 5 == 4)
            Press(300);
        r = Play(0.3f, 0.9f);
        if(r.peak > 1.0f)
            bad++;
    }
    Check(!nan_, "no NaN/inf, output stays within +-1", r.peak);

    // Knobs at rest with ADC jitter: rendering must stop
    Play(4.0f, 0);
    int busy = 0;
    for(int i = 0; i < 50; i++)
    {
        Play(0.02f, 0);
        busy += fw::renderer.Busy();
    }
    Check(busy == 0, "no re-rendering while the knobs are still", (float)busy);
    }
    run.Stop();
    Check(run.state == Runner::STOPPED, "stops cleanly", (float)run.state);
    std::printf(bad ? "%d FAILED\n" : "all passed\n", bad);
    return bad != 0;
}
