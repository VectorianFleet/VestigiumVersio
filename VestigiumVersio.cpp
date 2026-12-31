// SPDX-License-Identifier: MIT
// VestigiumVersio — real-time convolution reverb for Noise Engineering Versio
//
//   in -> pre-delay -> convolver -> tone -> width -> blend -> soft limit -> out
//
// The IRs come from IRs/ and are built into the firmware image. Decay, Size,
// Dense and the upper switch reshape the IR in the main loop (vv_render.h); the
// convolver (vv_conv.h) crossfades to the new version piece by piece.
#include "daisy_versio.h"
#include <cmath>
#include <cstring>
#include "vv_bank.h"
#include "vv_conv.h"
#include "vv_fft.h"
#include "vv_render.h"

using namespace daisy;

extern "C" const uint8_t ir_bank[];
// Bounds of the codec's DMA buffers, see main()
extern "C" char _ssram1_bss[];
extern "C" char _esram1_bss[];

#ifdef __arm__
#define VV_D2_BSS __attribute__((section(".d2_bss")))
#else
#define VV_D2_BSS
#endif

static DaisyVersio   hw;
static vv::Bank      bank;
static vv::Convolver conv;
static vv::Renderer  renderer;

static vv::ConvSdram DSY_SDRAM_BSS convSdram;
static vv::ConvSram                convSram;
static vv::ConvTcm DTCM_MEM_SECTION convTcm; // the stack is above it
static vv::ConvD2 VV_D2_BSS         convD2;
static vv::Cx                      renderWork[2 * vv::kMaxB];

static constexpr int kPreSize = 32768; // pre-delay line, max 0.68 s
static vv::Cx DSY_SDRAM_BSS preBuf[kPreSize];

static constexpr float kSr = 48000.0f;

// ─── Main loop -> audio callback ─────────────────────────────────────────────
static volatile float tDry = 1.0f, tWet = 0.0f;
static volatile float tPre   = 0.0f; // samples
static volatile float tToneG = 0.0f; // SVF tan(pi fc / fs)
static volatile float tLp = 0.0f, tHp = 0.0f; // filter blend: both 0 = flat
static volatile float tWidth = 1.0f;
static volatile bool  ping   = false;

// ─── Audio callback -> main loop ─────────────────────────────────────────────
static volatile float peakIn = 0.0f, peakOut = 0.0f;
static volatile float cpuLoad    = 0.0f; // smoothed, 1.0 = deadline
static volatile bool  tailCut    = false; // the overload guard has shortened the tail

#ifdef VV_LOG
static volatile float loadPeak = 0.0f;
static volatile bool  toBoot   = false;
static void UsbReceive(uint8_t *buf, uint32_t *len)
{
    if(*len > 0 && buf[0] == 'B') // restart into the bootloader, for flashing
        toBoot = true;
}
#endif

static int muteBlocks = 150; // 200 ms of codec start-up noise
static float fadeIn   = 0.0f;

// Linear to 0.8, then bends smoothly towards 1.0
static inline float SoftLimit(float x)
{
    const float a = fabsf(x);
    if(a <= 0.8f)
        return x;
    const float y = 1.0f - 0.04f / (a - 0.6f);
    return x < 0.0f ? -y : y;
}

static void AudioCallback(AudioHandle::InputBuffer in, AudioHandle::OutputBuffer out, size_t size)
{
    const uint32_t startCycles = DWT->CYCCNT;
    __set_FPSCR(__get_FPSCR() | (1u << 24)); // flush denormals in this context too

    if(muteBlocks > 0 || size != (size_t)vv::kAudioBlock)
    {
        if(muteBlocks > 0)
            muteBlocks--;
        for(size_t i = 0; i < size; i++)
            out[0][i] = out[1][i] = 0.0f;
        return;
    }

    // Pre-delay. The time glides, so turning the knob bends pitch like tape.
    static uint32_t w   = 0;
    static float    pre = 0.0f;
    static vv::Cx   block[vv::kAudioBlock], wet[vv::kAudioBlock];
    const float     preTarget = tPre;
    float           pIn       = 0.0f;
    for(int i = 0; i < vv::kAudioBlock; i++)
    {
        const float l = in[0][i], r = in[1][i];
        pIn       = fmaxf(pIn, fmaxf(fabsf(l), fabsf(r)));
        preBuf[w] = {l, r};
        // Settles on whole samples: no interpolation loss. Without the minimum step,
        // rounding stops the glide up to 2.4 samples short of a long delay.
        const float dist = preTarget - pre;
        if(fabsf(dist) <= 0.002f)
            pre = preTarget;
        else
            pre += copysignf(fmaxf(0.0004f * fabsf(dist), 0.002f), dist);
        const int    d = (int)pre;
        const float  f = pre - (float)d;
        const vv::Cx a = preBuf[(w - (uint32_t)d) & (kPreSize - 1)];
        const vv::Cx b = preBuf[(w - (uint32_t)d - 1u) & (kPreSize - 1)];
        block[i].re    = a.re + f * (b.re - a.re);
        block[i].im    = a.im + f * (b.im - a.im);
        w              = (w + 1) & (kPreSize - 1);
    }
    if(ping)
    {
        ping = false;
        block[0].re += 0.9f;
        block[0].im += 0.9f;
    }

    conv.Process(block, wet);

    static float dryG = 1.0f, wetG = 0.0f, width = 1.0f, toneG = 0.05f, lpMix = 0.0f, hpMix = 0.0f;
    static float s1[2] = {0.0f, 0.0f}, s2[2] = {0.0f, 0.0f};
    const float  c     = 0.005f;
    toneG += 0.15f * (tToneG - toneG); // per block; the filter tolerates the steps
    const float k  = 1.4142f;          // Butterworth
    const float a1 = 1.0f / (1.0f + toneG * (toneG + k));
    float       pOut = 0.0f;
    for(int i = 0; i < vv::kAudioBlock; i++)
    {
        dryG += c * (tDry - dryG);
        wetG += c * (tWet - wetG);
        width += c * (tWidth - width);
        lpMix += c * (tLp - lpMix);
        hpMix += c * (tHp - hpMix);

        float v[2] = {wet[i].re, wet[i].im};
        for(int ch = 0; ch < 2; ch++) // TPT state-variable filter
        {
            const float x  = v[ch];
            const float hp = (x - (toneG + k) * s1[ch] - s2[ch]) * a1;
            const float bp = toneG * hp + s1[ch];
            s1[ch]         = toneG * hp + bp;
            const float lp = toneG * bp + s2[ch];
            s2[ch]         = toneG * bp + lp;
            v[ch]          = x + lpMix * (lp - x) + hpMix * (hp - x);
        }
        const float mid = 0.5f * (v[0] + v[1]), side = 0.5f * (v[0] - v[1]) * width;
        if(fadeIn < 1.0f)
            fadeIn = fminf(1.0f, fadeIn + 1.0f / 4800.0f);
        const float l = (in[0][i] * dryG + (mid + side) * wetG) * fadeIn;
        const float r = (in[1][i] * dryG + (mid - side) * wetG) * fadeIn;
        pOut          = fmaxf(pOut, fmaxf(fabsf(l), fabsf(r)));
        out[0][i]     = SoftLimit(l);
        out[1][i]     = SoftLimit(r);
    }
    peakIn  = fmaxf(pIn, peakIn * 0.94f);
    peakOut = fmaxf(pOut, peakOut * 0.94f);

    // CPU meter and overload guard. If the callback keeps running close to the
    // deadline, drop the last partitions of the tail instead of crackling.
    static float perCycle = kSr / (float)vv::kAudioBlock / (float)System::GetSysClkFreq();
    static int   hold     = 0;
    const float  load     = (float)(DWT->CYCCNT - startCycles) * perCycle;
    cpuLoad               = cpuLoad + 0.05f * (load - cpuLoad);
#ifdef VV_LOG
    loadPeak = fmaxf(loadPeak, load);
#endif
    if(hold > 0)
        hold--;
    else if(cpuLoad > 0.92f)
    {
        vv::Level &tail = conv.level[vv::kLevels - 1];
        if(tail.limit > 2)
        {
            tail.limit = tail.limit - 2;
            tailCut    = true;
        }
        hold = 256; // the change needs up to two tail blocks to show
    }
}

// ─── Controls ────────────────────────────────────────────────────────────────
static const float kColors[7][3] = {
    {1, 0, 0}, {1, 1, 0}, {1, 0, 1}, {0, 1, 0}, {0, 1, 1}, {0, 0, 1}, {1, 1, 1}};

static int category = 0, slot = 0;
static int playingIr = -1; // for the tests

// Ignores ADC noise: the value only moves when the knob really does
static float Latched(int knob)
{
    static float held[DaisyVersio::KNOB_LAST] = {-1, -1, -1, -1, -1, -1, -1};
    const float  v                            = hw.GetKnobValue(knob);
    if(fabsf(v - held[knob]) > 0.006f || (v < 0.002f && held[knob] != 0.0f))
        held[knob] = v < 0.002f ? 0.0f : v;
    return held[knob];
}

// 0..1 with the middle 6 % of the travel reading exactly 0.5
static float Notched(float v)
{
    if(v < 0.47f)
        return v * (0.5f / 0.47f);
    if(v > 0.53f)
        return fminf(1.0f, 0.5f + (v - 0.53f) * (0.5f / 0.47f));
    return 0.5f;
}

static float Clamp(float x, float lo, float hi) { return fminf(hi, fmaxf(lo, x)); }

static vv::IrParams ReadControls()
{
    // Blend: equal power
    const float mix = Clamp(hw.GetKnobValue(DaisyVersio::KNOB_0) * 1.02f - 0.01f, 0.0f, 1.0f);
    tDry            = cosf(mix * 1.5707963f);
    tWet            = sinf(mix * 1.5707963f);

    // Speed: pre-delay 0..500 ms, squared for fine control of short times
    const float pd = Latched(DaisyVersio::KNOB_1);
    tPre           = floorf(pd * pd * 0.5f * kSr);

    // Tone: low-pass to the left, flat in the middle, high-pass to the right
    const float tone = Notched(hw.GetKnobValue(DaisyVersio::KNOB_2));
    float       fc   = 1000.0f;
    if(tone < 0.5f)
        fc = 200.0f * powf(90.0f, tone * 2.0f); // 200 Hz .. 18 kHz
    else if(tone > 0.5f)
        fc = 20.0f * powf(150.0f, tone * 2.0f - 1.0f); // 20 Hz .. 3 kHz
    if(tone != 0.5f)
        tToneG = tanf(3.1415927f * fc / kSr);
    tLp = tone < 0.5f ? 1.0f : 0.0f;
    tHp = tone > 0.5f ? 1.0f : 0.0f;

    // Lower switch: stereo width of the wet signal
    const int sw1 = hw.sw[DaisyVersio::SW_1].Read();
    tWidth        = sw1 == Switch3::POS_UP ? 0.0f : (sw1 == Switch3::POS_CENTER ? 1.0f : 1.6f);

    // Index: IR within the category, with hysteresis at the borders
    const vv::BankCat &cat = bank.Cat(category);
    const float        pos = hw.GetKnobValue(DaisyVersio::KNOB_3) * (float)cat.count;
    if(slot >= (int)cat.count || pos < (float)slot - 0.08f || pos > (float)(slot + 1) + 0.08f)
        slot = (int)Clamp(pos, 0.0f, (float)cat.count - 1.0f);

    vv::IrParams p;
    p.ir          = (int)cat.first + slot;
    const int sw0 = hw.sw[DaisyVersio::SW_0].Read();
    p.shape       = sw0 == Switch3::POS_UP
                        ? vv::Shape::Natural
                        : (sw0 == Switch3::POS_CENTER ? vv::Shape::Gated : vv::Shape::Reverse);

    // Regen: decay (middle = as recorded), or length when gated / reversed
    const float dec = Latched(DaisyVersio::KNOB_4);
    if(p.shape == vv::Shape::Natural)
    {
        const float d = Notched(dec);
        p.decay       = d <= 0.5f ? 0.08f * powf(12.5f, d * 2.0f) : 1.0f + 1.2f * (d - 0.5f);
        if(d == 0.5f)
            p.decay = 1.0f;
    }
    else if(p.shape == vv::Shape::Gated)
        p.length = 0.08f * powf(12.5f, dec); // 80 ms .. 1 s
    else
        p.length = 0.15f * powf(20.0f, dec); // 150 ms .. 3 s

    // Size: resamples the IR, half to double length
    const float size = Notched(Latched(DaisyVersio::KNOB_5));
    p.ratio          = size == 0.5f ? 1.0f : powf(2.0f, 1.0f - 2.0f * size);

    // Dense: bloom, the IR fades in over up to 1.5 s
    const float bl = Latched(DaisyVersio::KNOB_6);
    p.bloom        = bl < 0.02f ? 0.0f : 1.5f * bl * bl;
    return p;
}

static void SetLed(int i, const float *c) { hw.leds[i].Set(c[0], c[1], c[2]); }

static void ShowLevel(int i, float level)
{
    if(level >= 1.0f)
        hw.leds[i].Set(1, 1, 1); // into the limiter
    else if(level >= 0.8f)
        hw.leds[i].Set(1, 0, 0);
    else if(level >= 0.4f)
        hw.leds[i].Set(1, 1, 0);
    else if(level >= 0.05f)
        hw.leds[i].Set(0, 1, 0);
    else
        hw.leds[i].Set(0, 0, 0);
}

static void UpdateLeds(uint32_t now, uint32_t shownAt, bool held)
{
    if(held) // CPU load bar, 25 % per LED. Magenta = the tail has been shortened
    {
        const float load = cpuLoad;
        for(int i = 0; i < 4; i++)
        {
            const bool on = load > 0.25f * (float)i;
            if(tailCut)
                hw.leds[i].Set(on, 0, on);
            else
                hw.leds[i].Set(on && i >= 2, on && i < 3, 0);
        }
    }
    else if(now - shownAt < 1200u) // selection: position of the IR in its category
    {
        for(int i = 0; i < 4; i++)
        {
            const bool on = i == slot % 4;
            const float *c = kColors[category % 7];
            hw.leds[i].Set(on ? c[0] : 0, on ? c[1] : 0, on ? c[2] : 0);
        }
    }
    else
    {
        SetLed(0, kColors[category % 7]);
        if(renderer.Busy())
            hw.leds[1].Set(0, 0, 1);
        else
            hw.leds[1].Set(0, 0, 0);
        ShowLevel(2, peakIn);
        ShowLevel(3, peakOut);
    }
    hw.UpdateLeds();
}

int main()
{
    hw.Init(true); // 480 MHz
    hw.SetAudioBlockSize(vv::kAudioBlock);

    __set_FPSCR(__get_FPSCR() | (1u << 24)); // flush denormals to zero
    __ISB();
    __DSB();

    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

    // The LEDs are active low and stay white until the first update
    for(int i = 0; i < 4; i++)
        hw.leds[i].Set(0, 0, 0);
    hw.UpdateLeds();

    if(!bank.Init(ir_bank))
        while(true) // damaged image: all LEDs red
        {
            for(int i = 0; i < 4; i++)
                hw.leds[i].Set(1, 0, 0);
            hw.UpdateLeds();
            System::Delay(1);
        }
    std::memset(preBuf, 0, sizeof(preBuf));
#ifdef __arm__
    __HAL_RCC_D2SRAM1_CLK_ENABLE();
    __HAL_RCC_D2SRAM2_CLK_ENABLE();
    __HAL_RCC_D2SRAM3_CLK_ENABLE();
    __DSB();
#endif
#ifdef VV_LOG
    const uint32_t resetFlags = RCC->RSR;
    RCC->RSR |= RCC_RSR_RMVF;
    // CPU cycles per 32-byte line: in one run, and jumping between 8 places
    uint32_t memRun, memJump;
    {
        const volatile uint32_t *m = (const volatile uint32_t *)convSdram.h0;
        uint32_t                 t = DWT->CYCCNT;
        for(int i = 0; i < 4096; i++)
            (void)m[i * 8];
        memRun = (DWT->CYCCNT - t) / 4096;
        m      = (const volatile uint32_t *)convSdram.h1;
        t      = DWT->CYCCNT;
        for(int i = 0; i < 4096; i++)
            (void)m[(i >> 3) * 8 + (i & 7) * 16400];
        memJump = (DWT->CYCCNT - t) / 4096;
    }
#endif
    conv.Init(convSdram, convSram, convTcm, convD2);
    renderer.Init(bank, conv, renderWork);
    category = bank.NumCats() > 3 ? 3 : 0;

    // The linker script leaves the codec's DMA buffers uninitialised; zero them
    // so the codec doesn't play garbage first (see ChambersVersio)
    std::memset(_ssram1_bss, 0, (size_t)(_esram1_bss - _ssram1_bss));

    hw.StartAdc();
    // Let the knob filters settle, or the first IR is rendered twice
    for(int i = 0; i < 100; i++)
    {
        hw.ProcessAnalogControls();
        System::Delay(1);
    }
    hw.StartAudio(AudioCallback);
#ifdef VV_LOG
    // Below USB, or a busy callback keeps the PC from connecting
    HAL_NVIC_SetPriority(DMA1_Stream0_IRQn, 1, 0);
    HAL_NVIC_SetPriority(DMA1_Stream1_IRQn, 1, 0);
#endif

#ifdef VV_LOG
    hw.seed.StartLog(false);
    hw.seed.usb_handle.SetReceiveCallback(UsbReceive, UsbHandle::FS_INTERNAL);
    uint32_t logAt = 0, startedAt = 0, starts = 0, passMs = 0, lines = 0, cycAt = DWT->CYCCNT;
    bool     wasBusy = false;
#endif
    vv::IrParams playing, want;
    playing.ir = want.ir = -1;
    uint32_t lastTick  = System::GetNow() - 1u;
    uint32_t shownAt   = System::GetNow();
    uint32_t pressedAt = 0;
    uint32_t readAt    = 0;
    bool     wasDown   = false;

    while(true)
    {
        const uint32_t now = System::GetNow();
        if(now != lastTick) // controls at 1 kHz, rendering in between
        {
            lastTick = now;
            hw.ProcessAnalogControls();
            hw.tap.Debounce();

            const bool down = hw.tap.Pressed();
            if(down && !wasDown)
                pressedAt = now;
            const bool held = down && now - pressedAt >= 500u;
            if(!down && wasDown && now - pressedAt < 500u)
            {
                category = (category + 1) % bank.NumCats();
                shownAt  = now;
            }
            wasDown = down;

            if(hw.gate.Trig())
                ping = true;

            // The knob curves are slow maths, so not every time. Compare elapsed time:
            // the loop often advances 2 ms at once and can miss any fixed tick.
            if(now - readAt >= 4u || want.ir < 0)
            {
                readAt = now;
                want   = ReadControls();
            }
            // Another IR or shape starts over at once. Knob moves wait for the
            // running pass, or the tail would never update during a slow sweep.
            const bool jump = want.ir != playing.ir || want.shape != playing.shape;
            if(want.ir != playing.ir)
                shownAt = now;
            if(jump || (!renderer.Busy() && !(want == playing)))
            {
#ifdef VV_LOG
                startedAt = now;
                starts++;
#endif
                renderer.Start(want);
                playing   = want;
                playingIr = want.ir;
            }
            UpdateLeds(now, shownAt, held);
#ifdef VV_LOG
            if(wasBusy && !renderer.Busy())
                passMs = now - startedAt;
            wasBusy = renderer.Busy();
            if(now - logAt >= 1000u)
            {
                logAt = now;
                if((++lines & 7u) == 1u)
                    hw.seed.PrintLine("reset %08x, SDRAM cycles per line: run %d jump %d",
                                      (unsigned)resetFlags, (int)memRun, (int)memJump);
                if((lines & 3u) == 2u)
                {
                    const int     l = (lines >> 2) % vv::kLevels;
                    const float * r = conv.level[l].rate;
                    hw.seed.PrintLine("rate L%d: %d %d %d %d %d %d %d %d", l, (int)(r[0] * 100.0f),
                                      (int)(r[1] * 100.0f), (int)(r[2] * 100.0f), (int)(r[3] * 100.0f),
                                      (int)(r[4] * 100.0f), (int)(r[5] * 100.0f), (int)(r[6] * 100.0f),
                                      (int)(r[7] * 100.0f));
                }
                // Levels in permille of the CPU, against elapsed cycles
                const uint32_t cyc = DWT->CYCCNT;
                int            lv[vv::kLevels];
                for(int l = 0; l < vv::kLevels; l++)
                {
                    lv[l]          = (int)(conv.cycles[l] / ((cyc - cycAt) / 1000u + 1u));
                    conv.cycles[l] = 0;
                }
                cycAt = cyc;
                hw.seed.PrintLine("ir %d load %d pk %d tail %d busy %d pass %d n %d | %d %d %d %d", want.ir,
                                  (int)(cpuLoad * 1000.0f), (int)(loadPeak * 1000.0f),
                                  (int)conv.level[vv::kLevels - 1].limit, (int)wasBusy, (int)passMs,
                                  (int)starts, lv[0], lv[1], lv[2], lv[3]);
                loadPeak = 0.0f;
            }
            if(toBoot)
                System::ResetToBootloader(System::BootloaderMode::DAISY_INFINITE_TIMEOUT);
#endif
        }
        if(!renderer.Step())
            System::Delay(1);
    }
}
