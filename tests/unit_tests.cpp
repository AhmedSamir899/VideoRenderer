// Standalone pure C++20 unit tests for MPC Video Renderer fork.
// Zero Windows/D3D dependencies. Compile with:
//   g++ -std=c++20 -O2 -Wall -Wextra -I../Source unit_tests.cpp -o unit_tests
//   clang++ -std=c++20 -O2 -Wall -Wextra -I../Source unit_tests.cpp -o unit_tests
//   cl /std:c++20 /EHsc /O2 /W4 /I..\Source unit_tests.cpp /Fe:unit_tests.exe

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <locale>
#include <vector>

#include "AutoProfile.h"
#include "ActiveAreaDetector.h"
#include "FadeDetector.h"
#include "EwaJincLut.h"
#include "Lut3DLoader.h"
#include "DisplayLut.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); } \
} while (0)

#define CHECK_NEAR(a, b, eps) do { \
    double _a = (a), _b = (b); \
    if (std::isfinite(_a) && std::isfinite(_b) && std::fabs(_a - _b) <= (eps)) { g_pass++; } \
    else { g_fail++; std::fprintf(stderr, "FAIL line %d: |%g - %g| > %g\n", __LINE__, _a, _b, double(eps)); } \
} while (0)

static void TestAutoProfile()
{
    using namespace AutoProfile;

    // 1. SDR 8-bit 1:1 bypass on plain BT.709 non-OLED stays 8-bit
    {
        DisplayProfile_t d;
        d.hasLuminanceRange = true;
        d.minLuminanceNits = 0.2f;
        d.maxLuminanceNits = 250.0f;
        ContentProfile_t c;
        c.scaleRatio = 1.0f;
        GpuProfile_t g;
        auto r = ResolveAutoProfile(d, c, g);
        CHECK(r.colorMgmt == ColorMgmtMode::None);
        CHECK(r.targetGamma == TargetGamma::Gamma22);
        CHECK(r.scaleMode == AutoScaleMode::Bypass);
        CHECK(!r.useHighPrecision);
        CHECK(!r.useD3D11VP);
    }

    // 2a. SDR 8-bit 1:1 on OLED defaults to Gamma22 (no shadow crush) and stays lightweight
    {
        DisplayProfile_t d;
        d.hasLuminanceRange = true;
        d.minLuminanceNits = 0.0f;
        d.maxLuminanceNits = 400.0f;
        ContentProfile_t c;
        c.scaleRatio = 1.0f;
        GpuProfile_t g;
        auto r = ResolveAutoProfile(d, c, g);
        CHECK(r.targetGamma == TargetGamma::Gamma22);
        CHECK(!r.useHighPrecision);
    }

    // 2b. Opt-in preferBt1886 enables BT.1886 and 16F high precision on OLED
    {
        DisplayProfile_t d;
        d.hasLuminanceRange = true;
        d.preferBt1886 = true;
        d.minLuminanceNits = 0.0f;
        d.maxLuminanceNits = 400.0f;
        ContentProfile_t c;
        c.scaleRatio = 1.0f;
        GpuProfile_t g;
        auto r = ResolveAutoProfile(d, c, g);
        CHECK(r.targetGamma == TargetGamma::Bt1886);
        CHECK(r.useHighPrecision);
    }

    // 2c. Battery mode disables heavy scaling-space passes and HDR EDID rejects placeholders
    {
        DisplayProfile_t d;
        ContentProfile_t c;
        c.scaleRatio = 2.0f;
        GpuProfile_t g;
        g.onBattery = true;
        auto r = ResolveAutoProfile(d, c, g);
        CHECK(r.powerSaving);
        CHECK(!r.useSigmoidalUp && !r.useLinearDownscale && !r.useAntiRinging && !r.useHighPrecision);
        CHECK_NEAR(SanitizeHdrMaxNits(100.0f), 1000.0f, 1e-4);
        CHECK_NEAR(SanitizeHdrMaxNits(10000.0f), 1000.0f, 1e-4);
        CHECK_NEAR(SanitizeHdrMaxNits(600.0f), 600.0f, 1e-4);
    }

    // 3. Generic SDR monitor reporting Max=0, Min=0 (hasLuminanceRange=false) stays Gamma22
    {
        DisplayProfile_t d;
        d.hasLuminanceRange = false;
        d.minLuminanceNits = 0.0f;
        d.maxLuminanceNits = 300.0f;
        ContentProfile_t c;
        GpuProfile_t g;
        auto r = ResolveAutoProfile(d, c, g);
        CHECK(r.targetGamma == TargetGamma::Gamma22);
        CHECK(!r.useHighPrecision);
    }

    // 4. Wide-gamut P3 SDR 1:1 bypass enables WideGamutOklab and 16F precision
    {
        DisplayProfile_t d;
        d.primaries = { 0.680f, 0.320f, 0.265f, 0.690f, 0.150f, 0.060f, 0.3127f, 0.3290f };
        CHECK(IsWideGamutPrimaries(d.primaries));
        ContentProfile_t c;
        GpuProfile_t g;
        auto r = ResolveAutoProfile(d, c, g);
        CHECK(r.colorMgmt == ColorMgmtMode::WideGamutOklab);
        CHECK(r.useHighPrecision);
    }

    // 5. Mutual exclusivity: HDR beats ACM beats ICC beats WideGamut
    {
        DisplayProfile_t d;
        d.hdrEnabled = true;
        d.acmEnabled = true;
        d.hasValidIcc = true;
        d.primaries = { 0.680f, 0.320f, 0.265f, 0.690f, 0.150f, 0.060f, 0.3127f, 0.3290f };
        ContentProfile_t c;
        c.type = ContentType::Hdr10;
        c.hdrPassthrough = true;
        GpuProfile_t g;
        auto r = ResolveAutoProfile(d, c, g);
        CHECK(r.colorMgmt == ColorMgmtMode::HdrDirect);
        CHECK(!r.useIccLut);
        CHECK(r.useD3D11VP);
        CHECK(!r.useLinearDownscale);
        CHECK(!r.useSigmoidalUp);
    }

    // 6. HDR display with 8-bit SDR bypass does not force 16F just for disabled BT.1886 LUT
    {
        DisplayProfile_t d;
        d.hdrEnabled = true;
        d.hasLuminanceRange = true;
        d.minLuminanceNits = 0.0f;
        d.maxLuminanceNits = 1000.0f;
        ContentProfile_t c;
        c.type = ContentType::Sdr;
        c.scaleRatio = 1.0f;
        GpuProfile_t g;
        g.qualityTier = 0;
        auto r = ResolveAutoProfile(d, c, g);
        CHECK(r.colorMgmt == ColorMgmtMode::HdrDirect);
        CHECK(!r.useHighPrecision);
    }

    // 7. Upscale & downscale routing
    {
        DisplayProfile_t d;
        GpuProfile_t g;
        ContentProfile_t c;
        c.scaleRatio = 2.0f;
        auto up = ResolveAutoProfile(d, c, g);
        CHECK(up.scaleMode == AutoScaleMode::Upscale);
        CHECK(up.useSigmoidalUp && !up.useLinearDownscale && up.useAntiRinging);
        c.scaleRatio = 0.5f;
        auto dn = ResolveAutoProfile(d, c, g);
        CHECK(dn.scaleMode == AutoScaleMode::Downscale);
        CHECK(dn.useLinearDownscale && !dn.useSigmoidalUp && dn.useAntiRinging);
    }

    // 7b. MHC2 ICC conflict on wide-gamut display must resolve to OsAcmManaged (no double gamut clamp)
    {
        DisplayProfile_t d;
        d.hasValidIcc = true;
        d.iccHasMhc2Conflict = true;
        d.primaries = { 0.680f, 0.320f, 0.265f, 0.690f, 0.150f, 0.060f, 0.3127f, 0.3290f };
        ContentProfile_t c;
        GpuProfile_t g;
        auto r = ResolveAutoProfile(d, c, g);
        CHECK(r.colorMgmt == ColorMgmtMode::OsAcmManaged);
        CHECK(!r.useIccLut);
        CHECK(!r.useOklabGamut);
    }

    // 8. GPU governor hysteresis & spike clamp
    {
        CGpuFrameGovernor gov;
        gov.Reset(2);
        // Single huge spike must not downgrade
        gov.Update(1000.0f, 41.6f);
        CHECK(gov.Tier() == 2);
        // Sustained overload downgrades after DOWNGRADE_FRAMES once EMA > 0.95*budget
        for (int i = 0; i < 60; i++) gov.Update(45.0f, 41.6f);
        CHECK(gov.Tier() < 2);
        // Sustained headroom upgrades back up
        for (int i = 0; i < 300; i++) gov.Update(5.0f, 41.6f);
        CHECK(gov.Tier() == 2);
    }
}

static void TestActiveAreaDetector()
{
    CActiveAreaDetector det;
    std::vector<float> frame(CActiveAreaDetector::WIDTH * CActiveAreaDetector::HEIGHT, 0.0f);

    // Paint letterboxed content y in [10, 62)
    for (unsigned y = 10; y < 62; y++)
        for (unsigned x = 0; x < CActiveAreaDetector::WIDTH; x++)
            frame[y * CActiveAreaDetector::WIDTH + x] = 0.5f;

    // Single stray dust pixel in bar must not defeat crop
    frame[2 * CActiveAreaDetector::WIDTH + 10] = 0.9f;

    // Tightening requires AGREE_FRAMES consistent frames
    for (int i = 0; i < CActiveAreaDetector::AGREE_FRAMES - 1; i++) {
        auto r = det.Update(frame.data());
        CHECK(r.IsFull());
    }
    auto tightened = det.Update(frame.data());
    CHECK(tightened.top == 10 && tightened.bottom == 62);
    CHECK(tightened.left == 0 && tightened.right == CActiveAreaDetector::WIDTH);

    // Fade-to-black preserves previous crop
    std::vector<float> black(frame.size(), 0.0f);
    auto kept = det.Update(black.data());
    CHECK(kept == tightened);

    // IMAX switch expands immediately on single frame
    std::vector<float> full(frame.size(), 0.5f);
    auto expanded = det.Update(full.data());
    CHECK(expanded.IsFull());

    // Orientation mapping round-trip
    PictureArea_t a{ 0.1f, 0.2f, 0.9f, 0.8f };
    auto r90 = MapAreaToOutput(a, 90, false);
    auto r180 = MapAreaToOutput(r90, 90, false);
    auto direct180 = MapAreaToOutput(a, 180, false);
    CHECK_NEAR(r180.left, direct180.left, 1e-5);
    CHECK_NEAR(r180.top, direct180.top, 1e-5);
    CHECK_NEAR(r180.right, direct180.right, 1e-5);
    CHECK_NEAR(r180.bottom, direct180.bottom, 1e-5);
}

static void TestFadeDetector()
{
    CFadeDetector det;
    std::vector<float> base(CFadeDetector::COUNT);
    for (unsigned y = 0; y < CFadeDetector::HEIGHT; y++)
        for (unsigned x = 0; x < CFadeDetector::WIDTH; x++)
            base[y * CFadeDetector::WIDTH + x] = 0.2f + 0.6f * ((x + y) % 17) / 16.0f;

    std::vector<float> cur(CFadeDetector::COUNT);
    bool triggered = false;
    for (int f = 0; f < 10; f++) {
        float scale = 1.0f - f * 0.06f;
        for (size_t i = 0; i < cur.size(); i++) cur[i] = base[i] * scale;
        if (det.Update(cur.data(), 1.0)) triggered = true;
    }
    CHECK(triggered);

    // Static frames stop the fade
    for (int f = 0; f < 4; f++) det.Update(cur.data(), 1.0);
    CHECK(!det.IsActive());
}

static void TestEwaJincLut()
{
    auto lut = EwaJinc::BuildLut(EwaJinc::BLUR_LANCZOS, EwaJinc::LUT_SIZE);
    CHECK(lut.size() == EwaJinc::LUT_SIZE);
    CHECK_NEAR(lut.front(), 1.0, 1e-5);
    CHECK_NEAR(lut.back(), 0.0, 1e-4);
    auto sharp = EwaJinc::BuildLut(EwaJinc::BLUR_LANCZOSSHARP, EwaJinc::LUT_SIZE);
    CHECK(sharp.size() == EwaJinc::LUT_SIZE);
    CHECK_NEAR(sharp.front(), 1.0, 1e-5);
    CHECK(std::isfinite(sharp[100]));
    CHECK(EwaJinc::Weight(EwaJinc::JINC_ZERO3 + 0.1) == 0.0);
    CHECK(EwaJinc::Weight(1.0, 0.0) == 0.0);
}

static void TestLut3DLoader()
{
    using namespace Lut3D;

    // Identity .cube with UTF-8 BOM + LUT_3D_INPUT_RANGE
    const std::string cube =
        "\xEF\xBB\xBF"
        "TITLE \"id\"\n"
        "LUT_3D_SIZE 2\n"
        "LUT_3D_INPUT_RANGE 0.0 1.0\n"
        "0 0 0\n1 0 0\n0 1 0\n1 1 0\n"
        "0 0 1\n1 0 1\n0 1 1\n1 1 1\n";
    LutData_t lut;
    CHECK(LoadCubeText(cube, lut));
    CHECK(lut.Valid() && lut.size == 2);
    float rgb[3] = {};
    SampleTrilinear(lut, 0.25f, 0.5f, 0.75f, rgb);
    CHECK_NEAR(rgb[0], 0.25f, 1e-5);
    CHECK_NEAR(rgb[1], 0.50f, 1e-5);
    CHECK_NEAR(rgb[2], 0.75f, 1e-5);

    // Reject DOMAIN_MIN after data rows
    const std::string badDomain =
        "LUT_3D_SIZE 2\n0 0 0\nDOMAIN_MIN 0 0 0\n1 0 0\n0 1 0\n1 1 0\n0 0 1\n1 0 1\n0 1 1\n1 1 1\n";
    CHECK(!LoadCubeText(badDomain, lut));

    // Reject trailing junk on RGB line
    const std::string badJunk =
        "LUT_3D_SIZE 2\n0 0 0 junk\n1 0 0\n0 1 0\n1 1 0\n0 0 1\n1 0 1\n0 1 1\n1 1 1\n";
    CHECK(!LoadCubeText(badJunk, lut));

    // .3dl ordering (B-fastest -> R-fastest)
    const std::string t3dl =
        "0 1023\n"
        "0 0 0\n0 0 1023\n0 1023 0\n0 1023 1023\n"
        "1023 0 0\n1023 0 1023\n1023 1023 0\n1023 1023 1023\n";
    CHECK(Load3dlText(t3dl, lut));
    SampleTrilinear(lut, 1.0f, 0.0f, 0.0f, rgb);
    CHECK_NEAR(rgb[0], 1.0f, 1e-4);
    CHECK_NEAR(rgb[1], 0.0f, 1e-4);
    CHECK_NEAR(rgb[2], 0.0f, 1e-4);

    // MHC2 tag detection
    std::vector<uint8_t> icc(144, 0);
    icc[131] = 1; // 1 tag
    icc[132] = 'M'; icc[133] = 'H'; icc[134] = 'C'; icc[135] = '2';
    CHECK(IccBufferHasMhc2Tag(icc.data(), icc.size()));
    icc[135] = '3';
    CHECK(!IccBufferHasMhc2Tag(icc.data(), icc.size()));
}

static void TestDisplayLut()
{
    double id[3][3] = {};
    CHECK(DisplayLut::Bt709ToDisplay(AutoProfile::Primaries_t{}, id));
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            CHECK_NEAR(id[i][j], (i == j) ? 1.0 : 0.0, 1e-6);

    // Display P3: row sums stay 1.0 (white stays white) and pure BT.709 red pulls inward (g, b > 0)
    AutoProfile::Primaries_t p3{ 0.680f, 0.320f, 0.265f, 0.690f, 0.150f, 0.060f, 0.3127f, 0.3290f };
    double m[3][3] = {};
    CHECK(DisplayLut::Bt709ToDisplay(p3, m));
    for (int i = 0; i < 3; i++)
        CHECK_NEAR(m[i][0] + m[i][1] + m[i][2], 1.0, 1e-6);
    CHECK(m[0][0] < 0.9f && m[1][0] > 0.01f && m[2][0] > 0.01f);

    // Degenerate primaries with negative row sums must fail cleanly
    AutoProfile::Primaries_t badPrim{ 0.10f, 0.01f, 0.90f, 0.90f, 0.15f, 0.06f, 0.3127f, 0.3290f };
    CHECK(!DisplayLut::Bt709ToDisplay(badPrim, m));

    // BT.1886 endpoints and monotonicity
    CHECK_NEAR(DisplayLut::Linearize(0.0, 2.4f, 0.001), 0.0, 1e-9);
    CHECK_NEAR(DisplayLut::Linearize(1.0, 2.4f, 0.001), 1.0, 1e-9);
    CHECK(DisplayLut::Linearize(0.5, 2.4f, 0.001) > DisplayLut::Linearize(0.25, 2.4f, 0.001));

    // Full 33^3 build succeeds and maps black->black, white->white
    std::vector<float> rgba;
    CHECK(DisplayLut::BuildFromPrimaries(p3, true, 2.2f, rgba, 0.0));
    CHECK(rgba.size() == size_t(DisplayLut::SIZE) * DisplayLut::SIZE * DisplayLut::SIZE * 4);
    CHECK_NEAR(rgba[0], 0.0f, 1e-6);
    size_t last = rgba.size() - 4;
    CHECK_NEAR(rgba[last], 1.0f, 1e-5);
    CHECK_NEAR(rgba[last + 1], 1.0f, 1e-5);
    CHECK_NEAR(rgba[last + 2], 1.0f, 1e-5);
}

static uint32_t PcgHash(uint32_t x)
{
    x = x * 747796405u + 2891336453u;
    x = ((x >> ((x >> 28u) + 4u)) ^ x) * 277803737u;
    return (x >> 22u) ^ x;
}

static void TestShaderMathInvariants()
{
    // Deband grain boundary mask leaves exact 0.0 and 1.0 strictly unchanged
    const float grain = 0.5f / 255.0f;
    const float halfGrain = 0.5f * grain;
    auto mask = [&](float c) { return (c >= halfGrain && c <= 1.0f - halfGrain) ? 1.0f : 0.0f; };
    CHECK(mask(0.0f) == 0.0f);
    CHECK(mask(1.0f) == 0.0f);
    CHECK(mask(0.5f) == 1.0f);

    // PCG triangular film grain: zero mean, bounded in [-1, 1], non-periodic across 32 px
    double sum = 0.0;
    int matches32 = 0;
    for (int y = 0; y < 128; y++) {
        for (int x = 0; x < 128; x++) {
            uint32_t s = PcgHash(uint32_t(x) ^ PcgHash(uint32_t(y) ^ PcgHash(1u)));
            float r1 = ((s = PcgHash(s)) & 0xFFFFFFu) / 16777216.0f;
            float r2 = ((s = PcgHash(s)) & 0xFFFFFFu) / 16777216.0f;
            float g = r1 + r2 - 1.0f;
            CHECK(g >= -1.0f && g <= 1.0f);
            sum += g;
            if (x < 96) {
                uint32_t s2 = PcgHash(uint32_t(x + 32) ^ PcgHash(uint32_t(y) ^ PcgHash(1u)));
                if (s2 == PcgHash(uint32_t(x) ^ PcgHash(uint32_t(y) ^ PcgHash(1u)))) matches32++;
            }
        }
    }
    CHECK(std::fabs(sum / (128.0 * 128.0)) < 0.02);
    CHECK(matches32 == 0);

    // Oklab exact-zero SignedCbrt and gamut clamp invariants
    auto signedCbrt = [](float x) -> float {
        if (std::fabs(x) < 1e-12f) return 0.0f;
        return (x > 0.0f) ? std::pow(x, 1.0f / 3.0f) : -std::pow(-x, 1.0f / 3.0f);
    };
    CHECK(signedCbrt(0.0f) == 0.0f);
    CHECK(signedCbrt(-1e-13f) == 0.0f);
    CHECK_NEAR(signedCbrt(-8.0f), -2.0f, 1e-5);

    // Measured HDR peak dark-scene clamp (>= 10.1f avoids > 10.0f metadata fallback discontinuity)
    auto clampMeasuredHdr = [](float peak) -> float {
        return std::clamp(peak, 10.1f, 10000.0f);
    };
    CHECK_NEAR(clampMeasuredHdr(3.0f), 10.1f, 1e-5);
    CHECK_NEAR(clampMeasuredHdr(1500.0f), 1500.0f, 1e-5);
}

int main()
{
    TestAutoProfile();
    TestActiveAreaDetector();
    TestFadeDetector();
    TestEwaJincLut();
    TestLut3DLoader();
    TestDisplayLut();
    TestShaderMathInvariants();

    std::printf("Unit tests complete: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
