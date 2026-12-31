// engine_cli.cpp — runs the renderer and convolver on the PC for run_tests.py.
// engine_cli bank ir shape ratio decay length bloom in.f32 out.f32 [ir2 at_block]
// in/out: interleaved stereo float32. With ir2, the IR changes at that block
// while audio runs.
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "../vv_render.h"

static vv::ConvSdram ext;
static vv::ConvSram  fast;
static vv::ConvTcm   tcm;
static vv::ConvD2    d2;
static vv::Cx        work[2 * vv::kMaxB];

static std::vector<char> ReadFile(const char *path)
{
    std::vector<char> d;
    FILE *            f = std::fopen(path, "rb");
    if(!f)
    {
        std::fprintf(stderr, "cannot open %s\n", path);
        std::exit(2);
    }
    std::fseek(f, 0, SEEK_END);
    d.resize((size_t)std::ftell(f));
    std::rewind(f);
    if(std::fread(d.data(), 1, d.size(), f) != d.size())
        std::exit(2);
    std::fclose(f);
    return d;
}

int main(int argc, char **argv)
{
    if(argc < 10)
        return 2;
    const std::vector<char> blob = ReadFile(argv[1]);
    static vv::Bank         bank;
    static vv::Convolver    conv;
    static vv::Renderer     ren;
    if(!bank.Init(reinterpret_cast<const uint8_t *>(blob.data())))
        return 2;
    conv.Init(ext, fast, tcm, d2);
    ren.Init(bank, conv, work);
    vv::IrParams p;
    p.ir     = std::atoi(argv[2]);
    p.shape  = (vv::Shape)std::atoi(argv[3]);
    p.ratio  = (float)std::atof(argv[4]);
    p.decay  = (float)std::atof(argv[5]);
    p.length = (float)std::atof(argv[6]);
    p.bloom  = (float)std::atof(argv[7]);
    const std::vector<char> in = ReadFile(argv[8]);
    const vv::Cx *          x  = reinterpret_cast<const vv::Cx *>(in.data());
    const int               blocks = (int)(in.size() / sizeof(vv::Cx)) / vv::kAudioBlock;
    const int               ir2 = argc > 11 ? std::atoi(argv[10]) : -1;
    const int               at  = argc > 11 ? std::atoi(argv[11]) : -1;

    // Load the first IR with silence running, so every crossfade has finished
    vv::Cx zero[vv::kAudioBlock] = {}, y[vv::kAudioBlock];
    ren.Start(p);
    while(ren.Busy())
    {
        for(int i = 0; i < 20; i++)
            ren.Step();
        conv.Process(zero, y);
    }
    // Two tail blocks, ending on a different phase than a tail block boundary
    for(int i = 0; i < 6 * vv::kMaxB / vv::kAudioBlock + 37; i++)
        conv.Process(zero, y);

    std::vector<vv::Cx> out;
    for(int b = 0; b < blocks; b++)
    {
        if(b == at)
        {
            p.ir = ir2;
            ren.Start(p);
        }
        for(int i = 0; i < 20; i++)
            ren.Step();
        conv.Process(x + b * vv::kAudioBlock, y);
        out.insert(out.end(), y, y + vv::kAudioBlock);
    }
    FILE *f = std::fopen(argv[9], "wb");
    if(!f)
        return 2;
    std::fwrite(out.data(), sizeof(vv::Cx), out.size(), f);
    std::fclose(f);
    std::printf("%d\n", ren.Length());
    return 0;
}
