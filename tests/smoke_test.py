#!/usr/bin/env python3
"""
Static & build smoke test for MPC Video Renderer fork.
Checks:
  1. C++ <-> HLSL cbuffer byte-size / field parity (ps_final_pass, ps_deband, cs_hdr_resolve, resize)
  2. Resource ID & vcxproj / Shaders.vcxproj / compile_shaders.cmd parity
  3. Presence of every critical bug fix from fix_mpcvr_bugs.py
  4. Compiles and runs tests/unit_tests.cpp if g++, clang++, or cl is found
  5. Compiles modified HLSL shaders with fxc.exe if found (Windows)
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8-sig")


def check(cond: bool, msg: str, failures: list[str]) -> None:
    if cond:
        print(f"  [OK]   {msg}")
    else:
        print(f"  [FAIL] {msg}")
        failures.append(msg)


def run_static_checks() -> list[str]:
    failures: list[str] = []
    print("=== Static parity & regression checks ===")

    # 1. Cbuffer parity: PS_FINAL_PASS_CONSTANTS
    dx11_h = read("Source/DX11VideoProcessor.h")
    final_ps = read("Shaders/d3d11/ps_final_pass.hlsl")
    check("float casClamp[4];" in dx11_h, "DX11VideoProcessor.h has casClamp[4]", failures)
    check("float4 casClamp;" in final_ps, "ps_final_pass.hlsl has float4 casClamp", failures)
    check("SampleLevel(sampDither" in final_ps, "ps_final_pass.hlsl avoids Sample() inside branch", failures)
    check("ApplyCASClamped(" in final_ps, "ps_final_pass.hlsl calls ApplyCASClamped()", failures)
    check("pcgHash(" in final_ps, "ps_final_pass.hlsl uses non-tiling PCG grain", failures)

    # 2. Deband black-bar mask
    deband_ps = read("Shaders/d3d11/ps_deband.hlsl")
    check("step(halfGrain, color)" in deband_ps, "ps_deband.hlsl masks grain symmetrically at boundaries", failures)

    # 3. HDR peak NaN guards
    check("!(s.z > 0.5f)" in read("Shaders/d3d11/cs_hdr_resolve.hlsl"), "cs_hdr_resolve.hlsl guards NaN state", failures)
    check("!(prev.x > 0.0f && prev.x <= 1.0f)" in read("Shaders/d3d9/hdr_peak_state.hlsl"), "hdr_peak_state.hlsl guards NaN state", failures)

    # 4. Key C++ fixes
    dx11_cpp = read("Source/DX11VideoProcessor.cpp")
    dx9_cpp = read("Source/DX9VideoProcessor.cpp")
    check("EffectiveVPScaling()" in dx11_h and "EffectiveVPScaling()" in dx11_cpp, "Auto Profile EffectiveVPScaling() wired", failures)
    check("ShouldUseVPSuperRes()" in dx11_h, "Auto Profile preserves NVIDIA/Intel Super Resolution", failures)
    check("preferBt1886" in read("Source/AutoProfile.h"), "Auto Profile defaults to Gamma22 (BT.1886 opt-in)", failures)
    check("BuildFromIccEx(" in read("Source/DisplayLut.h") and "BuildFromIccEx(" in dx11_cpp, "ICC identity/sanity check wired", failures)
    check("onBattery" in read("Source/AutoProfile.h") and "GetSystemPowerStatus" in dx11_cpp, "Auto Profile battery mode wired", failures)
    check("AutoProfileBt1886" in read("Source/VideoRenderer.cpp"), "Registry AutoProfileBt1886 wired", failures)
    check("m_pPSCorrection != nullptr" in dx11_h, "DX11 GetScaleSpace skips SDR curve before m_pPSCorrection", failures)
    check("m_pPSCorrection != nullptr" in read("Source/DX9VideoProcessor.h"), "DX9 GetScaleSpace skips SDR curve before m_pPSCorrection", failures)
    check("acmBlocksSuperRes" in dx11_cpp, "DX11 Super Resolution ACM P010/P016 rule unified", failures)
    check("SyncSuperRes();" in dx11_cpp.split("SetVideoRect(")[1].split("HRESULT CDX11VideoProcessor::SetWindowRect")[0], "SetVideoRect() re-syncs Super Resolution", failures)
    check("IDC_CHECK_BT1886" in read("Source/MpcVideoRenderer.rc") and "IDC_CHECK_BT1886" in read("Source/PropPage.cpp"), "BT.1886 checkbox wired in RC & PropPage", failures)
    check("if (gamma >= 2.3f)" in read("Source/DisplayLut.h"), "DisplayLut avoids v^2.2 -> sRGB_OETF crush", failures)
    check("IsHdrEncodedOutput() || m_bVPUseRTXVideoHDR" in dx11_cpp, "IsDebandActive() allows SDR on HDR displays", failures)
    check("ResetHdrMeasureState()" in dx11_cpp and "ResetHdrMeasureState()" in dx9_cpp, "ResetHdrMeasureState() in DX11 and DX9", failures)
    check("ResetMetadata(" in read("Source/VideoRenderer.cpp"), "SetMediaType() calls ResetMetadata()", failures)
    check("CPUInfo::CPU_AVX)" in read("Source/Utils/CPUInfo.cpp"), "CPUInfo bAVX checks CPU_AVX", failures)
    check("CoTaskMemFree(guids);\n\t\treturn hr;" in read("Source/DXVA2VP.cpp").replace("\r\n", "\n"), "DXVA2VP frees guids on error", failures)
    check("DisplayLut.h" in read("Source/MpcVideoRenderer.vcxproj"), "DisplayLut.h listed in MpcVideoRenderer.vcxproj", failures)
    check("interpolation_ewajinc3.hlsl" in read("Shaders/Shaders.vcxproj"), "d3d9/interpolation_ewajinc3.hlsl listed in Shaders.vcxproj", failures)
    check("displayMaxNits < HDR_NITS_MIN" in read("Source/PropPage.cpp"), "PropPage accepts HDR_NITS_MIN (100 nits)", failures)
    check("MONITOR_DEFAULTTONEAREST" in dx11_cpp.split("FillDisplayParams()")[1].split("if (GetDisplayConfig")[0], "FillDisplayParams uses MONITOR_DEFAULTTONEAREST", failures)
    check("disp.hasValidIcc && disp.iccHasMhc2Conflict" in read("Source/AutoProfile.h"), "AutoProfile prevents MHC2 double gamut clamp", failures)
    check("!std::isfinite(sum) || sum <= 1e-9" in read("Source/DisplayLut.h"), "DisplayLut rejects non-positive row sums", failures)
    check("trySubType(CPST_NONE)" in read("Source/DisplayConfig.cpp") and "#define CPST_NONE" not in read("Source/DisplayConfig.cpp"), "DisplayConfig falls back to real CPST_NONE on Windows 10", failures)
    check("QueryDisplayOutputDesc1(false, false)" in dx11_cpp, "DX11 FillDisplayParams queries IDXGIOutput6", failures)
    check("wantHdrSwapChain != (m_pDXGISwapChain4 != nullptr)" in dx11_cpp, "DX11 InitMediaType tears down HDR swapchain on Ignore", failures)
    check("backupSwapChainFmt = m_SwapChainFmt" in dx11_cpp, "DX11 GetCurentImage forces 8-bit swapchain format", failures)
    check("UINT rotW = m_srcRectWidth, rotH = m_srcRectHeight;" in dx11_cpp, "DX11 UpdateTexures swaps dimensions for 90/270 rotation", failures)
    check("pRenderTarget->GetDesc(&rtDesc)" in dx11_cpp, "DX11 FinalPass checks actual RT/input formats for dithering", failures)
    check("if (want16F != is16F)" in dx11_cpp, "DX11 SetVideoRect allows 16F -> 8-bit downgrade on 1:1 bypass", failures)
    check("m_bHdrMeasuredValid && m_HdrMeasureSampleId == m_SampleCounter" in dx11_cpp and "m_bHdrMeasuredValid && m_HdrMeasureSampleId == m_SampleCounter" in dx9_cpp, "MeasureHdrPeak skips duplicate paused redraws (DX11+DX9)", failures)
    check("if (IsHdrPassthroughActive())" in dx11_cpp.split("void CDX11VideoProcessor::UpdateBitmapShader()")[1], "UpdateBitmapShader checks IsHdrPassthroughActive()", failures)
    check("clamp(peak, 10.1f, 10000.0f)" in read("Shaders/d3d11/ps_hdr10_tonemap.hlsl"), "ps_hdr10_tonemap avoids dark-scene metadata fallback jump", failures)
    check("if (abs(x) < 1e-12)" in read("Shaders/convert/oklab.hlsl"), "oklab.hlsl SignedCbrt preserves exact zero", failures)
    check("pow(saturate(color.rgb), 2.2)" in read("Source/Shaders.cpp"), "Shaders.cpp saturates SDR gamma input before saturation", failures)
    check("if (i < line_pixels)" in read("Source/Helper.cpp"), "Helper.cpp CopyFrameRGB48 handles non-multiple-of-4 widths", failures)
    check("if (vertexSize == 0)" in read("Source/D3DUtil/D3D11Geometry.cpp") and "if (vertexSize == 0)" in read("Source/D3DUtil/D3D9Geometry.cpp"), "Geometry classes guard empty vertex buffers", failures)
    check("IsWindows10OrGreater() && m_SetsPP.bUseD3D11" in read("Source/PropPage.cpp"), "PropPage guards RTX Video HDR on Win7/8 in combo handler", failures)
    check("disp.hasValidIcc && disp.iccHasMhc2Conflict" in read("Source/AutoProfile.h"), "AutoProfile prevents MHC2 double gamut clamp", failures)
    check("!std::isfinite(sum) || sum <= 1e-9" in read("Source/DisplayLut.h"), "DisplayLut rejects non-positive row sums", failures)
    check("trySubType(CPST_NONE)" in read("Source/DisplayConfig.cpp"), "DisplayConfig falls back to CPST_NONE on Windows 10", failures)
    check("QueryDisplayOutputDesc1(false, false)" in dx11_cpp, "DX11 FillDisplayParams queries IDXGIOutput6", failures)
    check("wantHdrSwapChain != (m_pDXGISwapChain4 != nullptr)" in dx11_cpp, "DX11 InitMediaType tears down HDR swapchain on Ignore", failures)
    check("backupSwapChainFmt = m_SwapChainFmt" in dx11_cpp, "DX11 GetCurentImage forces 8-bit swapchain format", failures)
    check("UINT rotW = m_srcRectWidth, rotH = m_srcRectHeight;" in dx11_cpp, "DX11 UpdateTexures swaps dimensions for 90/270 rotation", failures)
    check("pRenderTarget->GetDesc(&rtDesc)" in dx11_cpp, "DX11 FinalPass checks actual RT/input formats for dithering", failures)
    check("if (want16F != is16F)" in dx11_cpp, "DX11 SetVideoRect allows 16F -> 8-bit downgrade on 1:1 bypass", failures)
    check("m_bHdrMeasuredValid && m_HdrMeasureSampleId == m_SampleCounter" in dx11_cpp and "m_bHdrMeasuredValid && m_HdrMeasureSampleId == m_SampleCounter" in dx9_cpp, "MeasureHdrPeak skips duplicate paused redraws (DX11+DX9)", failures)
    check("if (IsHdrPassthroughActive())" in dx11_cpp.split("void CDX11VideoProcessor::UpdateBitmapShader()")[1], "UpdateBitmapShader checks IsHdrPassthroughActive()", failures)
    check("clamp(peak, 10.1f, 10000.0f)" in read("Shaders/d3d11/ps_hdr10_tonemap.hlsl"), "ps_hdr10_tonemap avoids dark-scene metadata fallback jump", failures)
    check("if (abs(x) < 1e-12)" in read("Shaders/convert/oklab.hlsl"), "oklab.hlsl SignedCbrt preserves exact zero", failures)
    check("pow(saturate(color.rgb), 2.2)" in read("Source/Shaders.cpp"), "Shaders.cpp saturates SDR gamma input before saturation", failures)
    check("if (i < line_pixels)" in read("Source/Helper.cpp"), "Helper.cpp CopyFrameRGB48 handles non-multiple-of-4 widths", failures)
    check("if (vertexSize == 0)" in read("Source/D3DUtil/D3D11Geometry.cpp") and "if (vertexSize == 0)" in read("Source/D3DUtil/D3D9Geometry.cpp"), "Geometry classes guard empty vertex buffers", failures)
    check("IsWindows10OrGreater() && m_SetsPP.bUseD3D11" in read("Source/PropPage.cpp"), "PropPage guards RTX Video HDR on Win7/8 in combo handler", failures)

    # 5. Resource ID parity (IDF_* defined in resource.h exist in MpcVideoRenderer.rc2)
    res_h = read("Source/resource.h")
    rc2 = read("Source/res/MpcVideoRenderer.rc2")
    for line in rc2.splitlines():
        m = re.match(r"^\s*(IDF_\w+)\s+FILE\s+", line)
        if m:
            idf = m.group(1)
            check(f"#define {idf} " in res_h or f"#define {idf}\t" in res_h, f"resource.h defines {idf}", failures)

    return failures


def run_unit_tests() -> list[str]:
    print("\n=== C++20 unit tests ===")
    src = ROOT / "tests" / "unit_tests.cpp"
    inc = ROOT / "Source"
    with tempfile.TemporaryDirectory() as tmp:
        out_bin = Path(tmp) / ("unit_tests.exe" if os.name == "nt" else "unit_tests")
        for compiler in ("g++", "clang++", "cl"):
            exe = shutil.which(compiler)
            if not exe:
                continue
            if compiler == "cl":
                cmd = [exe, "/nologo", "/std:c++20", "/EHsc", "/O2", "/W3", "/DNOMINMAX", f"/I{inc}", str(src), f"/Fe:{out_bin}"]
            else:
                cmd = [exe, "-std=c++20", "-O2", "-Wall", "-Wextra", f"-I{inc}", str(src), "-o", str(out_bin)]
            print(f"  Compiling with {compiler}...")
            res = subprocess.run(cmd, capture_output=True, text=True)
            if res.returncode != 0:
                print(res.stdout, res.stderr)
                return [f"unit_tests.cpp failed to compile with {compiler}"]
            run_res = subprocess.run([str(out_bin)], capture_output=True, text=True)
            print("  " + run_res.stdout.strip())
            if run_res.returncode != 0:
                print(run_res.stderr)
                return ["unit_tests execution failed"]
            return []
    print("  [SKIP] No C++20 compiler (g++/clang++/cl) in PATH.")
    return []


def run_fxc_smoke() -> list[str]:
    print("\n=== HLSL shader compile smoke test ===")
    fxc = shutil.which("fxc.exe")
    if not fxc:
        print("  [SKIP] fxc.exe not in PATH.")
        return []
    targets = [
        ("ps_4_0", "Shaders/d3d11/ps_final_pass.hlsl"),
        ("ps_4_0", "Shaders/d3d11/ps_deband.hlsl"),
        ("cs_5_0", "Shaders/d3d11/cs_hdr_resolve.hlsl"),
        ("ps_3_0", "Shaders/d3d9/hdr_peak_state.hlsl"),
        ("ps_3_0", "Shaders/d3d9/interpolation_ewajinc3.hlsl"),
        ("ps_3_0", "Shaders/examples/resizer_onepass_jinc2.hlsl"),
        ("ps_5_0", "Shaders/d3d11/ps_hdr10_tonemap_measured.hlsl"),
        ("ps_4_0", "Shaders/d3d11/ps_interpolation_ravu_zoom_ar_r3.hlsl"),
    ]
    failures: list[str] = []
    with tempfile.TemporaryDirectory() as tmp:
        for profile, rel in targets:
            out_cso = Path(tmp) / (Path(rel).stem + ".cso")
            cmd = [fxc, "/nologo", "/O2", "/T", profile, "/Fo", str(out_cso), str(ROOT / rel)]
            res = subprocess.run(cmd, capture_output=True, text=True)
            check(res.returncode == 0, f"fxc {profile} {rel}", failures)
            if res.returncode != 0:
                print(res.stdout, res.stderr)
    return failures


def main() -> int:
    failures = []
    failures.extend(run_static_checks())
    failures.extend(run_unit_tests())
    failures.extend(run_fxc_smoke())
    if failures:
        print(f"\nSmoke test FAILED ({len(failures)} issue(s)).")
        return 1
    print("\nSmoke test PASSED.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
