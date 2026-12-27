@echo off
setlocal
cd /d "%~dp0"
set "SELF=%~f0"
powershell -NoProfile -ExecutionPolicy Bypass -Command "$m='##PS'+'START##'; $s=[IO.File]::ReadAllText($env:SELF); $i=$s.IndexOf($m); if($i -lt 0){Write-Host '[ERROR] Marker not found.'; exit 1}; Invoke-Expression $s.Substring($i+$m.Length)"
set "RC=%ERRORLEVEL%"
echo.
pause
exit /b %RC%
##PSSTART##
$ErrorActionPreference = 'Stop'

if (-not (Get-Command git -ErrorAction SilentlyContinue)) {
    Write-Host '[ERROR] git not found in PATH.'
    exit 1
}
if (-not (Test-Path '.git')) {
    Write-Host '[ERROR] Run this script from the root of the VideoRenderer git repo.'
    exit 1
}

$head = (git rev-parse --short HEAD).Trim()
Write-Host "Current HEAD: $head"
if ($head -ne '253641b') {
    Write-Host '[WARN] Expected HEAD 253641b; verifying exact patterns before modifying anything...'
}

$edits = @(
    @('Shaders/d3d11/ps_hdr10_tonemap.hlsl',
      '<TAB>if (displayMaxNits >= safeMaxCLL)<NL><TAB><TAB>return color;',
      '<TAB>if (displayMaxNits >= safeMaxCLL)<NL><TAB><TAB>return max(color, 0.0f);'),

    @('Shaders/d3d11/ps_hdr10_tonemap.hlsl',
      'float3 ST209410Tonemap(float3 color)<NL>{<NL><TAB>if (displayMaxNits >= contentNits)<NL><TAB><TAB>return color;<NL><NL><TAB>float src_min = LinearToST2084(MasteringMinLuminanceNits, 10000.0f).x;<NL><TAB>float src_max = LinearToST2084(contentNits, 10000.0f).x;',
      'float3 ST209410Tonemap(float3 color)<NL>{<NL><TAB>// Safe Metadata Fallbacks (matches BT2390Tonemap)<NL><TAB>float safeMaxCLL = contentNits;<NL><TAB>if (safeMaxCLL <= 10.0f)<NL><TAB><TAB>safeMaxCLL = MasteringMaxLuminanceNits;<NL><TAB>if (safeMaxCLL <= 10.0f)<NL><TAB><TAB>safeMaxCLL = 1000.0f;<NL><NL><TAB>if (displayMaxNits >= safeMaxCLL)<NL><TAB><TAB>return max(color, 0.0f);<NL><NL><TAB>float src_min = LinearToST2084(MasteringMinLuminanceNits, 10000.0f).x;<NL><TAB>float src_max = LinearToST2084(safeMaxCLL, 10000.0f).x;'),

    @('Shaders/d3d11/ps_hdr10_tonemap.hlsl',
      '<TAB>float x1 = MasteringMinLuminanceNits;<NL><TAB>float x3 = contentNits;<NL><TAB>float x2 = out_src_knee;',
      '<TAB>float x1 = MasteringMinLuminanceNits;<NL><TAB>float x3 = safeMaxCLL;<NL><TAB>float x2 = out_src_knee;'),

    @('Source/ActiveAreaDetector.h',
      '#include <algorithm><NL>#include <cstddef>',
      '#include <algorithm><NL>#include <cmath><NL>#include <cstddef>'),

    @('Source/ActiveAreaDetector.h',
      '<TAB>Rect_t Update(const float* luma)<NL><TAB>{<NL><TAB><TAB>if (!luma) {<NL><TAB><TAB><TAB>return m_active;<NL><TAB><TAB>}<NL><NL><TAB><TAB>// Require >=2 pixels (or >1.5% of row/col length) above BAR_THRESH so single-pixel dust/grain',
      '<TAB>Rect_t Update(const float* luma, const float barThresh = BAR_THRESH)<NL><TAB>{<NL><TAB><TAB>if (!luma) {<NL><TAB><TAB><TAB>return m_active;<NL><TAB><TAB>}<NL><TAB><TAB>const float thresh = (std::isfinite(barThresh) && barThresh > 0.0f)<NL><TAB><TAB><TAB>? std::clamp(barThresh, 0.001f, 0.25f) : BAR_THRESH;<NL><NL><TAB><TAB>// Require >=2 pixels (or >1.5% of row/col length) above thresh so single-pixel dust/grain'),

    @('Source/ActiveAreaDetector.h',
      'luma[size_t(y) * WIDTH + x] >= BAR_THRESH && ++count >= rowNeed',
      'luma[size_t(y) * WIDTH + x] >= thresh && ++count >= rowNeed'),

    @('Source/ActiveAreaDetector.h',
      'luma[size_t(y) * WIDTH + x] >= BAR_THRESH && ++count >= colNeed',
      'luma[size_t(y) * WIDTH + x] >= thresh && ++count >= colNeed'),

    @('Source/AutoProfile.h',
      '<TAB><TAB>// Scale routing: bypass spatial scaler when ratio is effectively 1:1.<NL><TAB><TAB>if (std::fabs(content.scaleRatio - 1.0f) < 0.005f) {',
      '<TAB><TAB>// Scale routing: bypass spatial scaler when ratio is invalid or effectively 1:1.<NL><TAB><TAB>if (!std::isfinite(content.scaleRatio) || content.scaleRatio <= 0.0f<NL><TAB><TAB><TAB>|| std::fabs(content.scaleRatio - 1.0f) < 0.005f) {'),

    @('Source/DX11VideoProcessor.cpp',
      '<TAB><TAB><TAB><TAB><TAB><TAB><TAB><TAB><TAB>m_DisplayProfile.maxFullFrameNits = bHdrOutput<NL><TAB><TAB><TAB><TAB><TAB><TAB><TAB><TAB><TAB><TAB>? desc1Out.MaxFullFrameLuminance',
      '<TAB><TAB><TAB><TAB><TAB><TAB><TAB><TAB><TAB>m_DisplayProfile.maxFullFrameNits = bHdrOutput<NL><TAB><TAB><TAB><TAB><TAB><TAB><TAB><TAB><TAB><TAB>? AutoProfile::SanitizeHdrMaxNits(desc1Out.MaxFullFrameLuminance)'),

    @('Source/DX11VideoProcessor.cpp',
      '<TAB><TAB>const D3D11_RECT rect = { std::max<LONG>(split - 1, 0), std::max<LONG>(m_videoRect.top, 0), std::min<LONG>(split + 1, desc.Width),<NL><TAB><TAB><TAB>std::min<LONG>(m_videoRect.bottom, desc.Height) };<NL><TAB><TAB>m_pDeviceContext->ClearView(pBackView, line, &rect, 1);',
      '<TAB><TAB>const D3D11_RECT rect = { std::max<LONG>(split - 1, 0), std::max<LONG>(m_videoRect.top, 0), std::min<LONG>(split + 1, desc.Width),<NL><TAB><TAB><TAB>std::min<LONG>(m_videoRect.bottom, desc.Height) };<NL><TAB><TAB>if (rect.left < rect.right && rect.top < rect.bottom) {<NL><TAB><TAB><TAB>m_pDeviceContext->ClearView(pBackView, line, &rect, 1);<NL><TAB><TAB>}'),

    @('Source/DX11VideoProcessor.cpp',
      '{ 1.0f / Tex.desc.Width, 1.0f / Tex.desc.Height, m_bUseDither ? 1.0f : 0.0f, 0.0f }',
      '{ 1.0f / Tex.desc.Width, 1.0f / Tex.desc.Height, (m_bUseDither && m_TexDither.pTexture) ? 1.0f : 0.0f, 0.0f }'),

    @('Source/DX11VideoProcessor.cpp',
      '<TAB>m_ActiveAreaDetector.Update(m_FadeLuma.data());',
      '<TAB>// PQ stays PQ-encoded when not converted to SDR; 0.022 covers mastering black (~0.01 nits) without cropping shadow detail.<NL><TAB>const float barThresh = (!m_bConvertToSdr && m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084)<NL><TAB><TAB>? 0.022f : CActiveAreaDetector::BAR_THRESH;<NL><TAB>m_ActiveAreaDetector.Update(m_FadeLuma.data(), barThresh);'),

    @('Source/DX11VideoProcessor.cpp',
      '<TAB><TAB><TAB>m_bDitherUsed = m_bUseDither;',
      '<TAB><TAB><TAB>m_bDitherUsed = m_bUseDither && m_TexDither.pTexture;'),

    @('Source/DX11VideoProcessor.cpp',
      'void CDX11VideoProcessor::SetRotation(int value)<NL>{<NL><TAB>m_iRotation = value;<NL><TAB>if (m_D3D11VP.IsReady()) {<NL><TAB><TAB>m_D3D11VP.SetRotation(static_cast<D3D11_VIDEO_PROCESSOR_ROTATION>(value / 90));<NL><TAB>}<NL>}',
      'void CDX11VideoProcessor::SetRotation(int value)<NL>{<NL><TAB>m_iRotation = value;<NL><TAB>if (m_D3D11VP.IsReady()) {<NL><TAB><TAB>m_D3D11VP.SetRotation(static_cast<D3D11_VIDEO_PROCESSOR_ROTATION>(value / 90));<NL><TAB>}<NL><TAB>UpdateAutoProfile();<NL>}'),

    @('Source/DX9VideoProcessor.cpp',
      '<TAB>m_strShaderX = (w1 == w2) ? nullptr<NL><TAB><TAB>: (w1 > k * w2)<NL><TAB><TAB>? s_Downscaling9ResIDs[m_iDownscaling].description<NL><TAB><TAB>: s_Upscaling9ResIDs[m_iUpscaling].description;<NL><TAB>m_strShaderY = (h1 == h2) ? nullptr<NL><TAB><TAB>: (h1 > k * h2)<NL><TAB><TAB>? s_Downscaling9ResIDs[m_iDownscaling].description<NL><TAB><TAB>: s_Upscaling9ResIDs[m_iUpscaling].description;',
      '<TAB>const bool ewa = m_iUpscaling == UPSCALE_EwaJinc3 || m_iUpscaling == UPSCALE_EwaJinc3Sharp;<NL><TAB>m_strShaderX = (w1 == w2) ? nullptr<NL><TAB><TAB>: (w1 > k * w2 || (ewa && w1 > w2))<NL><TAB><TAB>? s_Downscaling9ResIDs[m_iDownscaling].description<NL><TAB><TAB>: s_Upscaling9ResIDs[m_iUpscaling].description;<NL><TAB>m_strShaderY = (h1 == h2) ? nullptr<NL><TAB><TAB>: (h1 > k * h2 || (ewa && h1 > h2))<NL><TAB><TAB>? s_Downscaling9ResIDs[m_iDownscaling].description<NL><TAB><TAB>: s_Upscaling9ResIDs[m_iUpscaling].description;'),

    @('Source/DX9VideoProcessor.cpp',
      '<TAB>int w1, h1;<NL><TAB>bool isPhysicalDownX, isPhysicalDownY;<NL><TAB>IDirect3DPixelShader9* resizerX;<NL><TAB>IDirect3DPixelShader9* resizerY;<NL><TAB>if (m_iRotation == 90 || m_iRotation == 270) {<NL><TAB><TAB>w1 = srcRect.Height();<NL><TAB><TAB>h1 = srcRect.Width();<NL><TAB><TAB>const bool useDownShaderX = (w1 > k * w2);<NL><TAB><TAB>const bool useDownShaderY = (h1 > k * h2);',
      '<TAB>const bool ewa = m_iUpscaling == UPSCALE_EwaJinc3 || m_iUpscaling == UPSCALE_EwaJinc3Sharp;<NL><TAB>int w1, h1;<NL><TAB>bool isPhysicalDownX, isPhysicalDownY;<NL><TAB>IDirect3DPixelShader9* resizerX;<NL><TAB>IDirect3DPixelShader9* resizerY;<NL><TAB>if (m_iRotation == 90 || m_iRotation == 270) {<NL><TAB><TAB>w1 = srcRect.Height();<NL><TAB><TAB>h1 = srcRect.Width();<NL><TAB><TAB>const bool useDownShaderX = (w1 > k * w2) || (ewa && w1 > w2);<NL><TAB><TAB>const bool useDownShaderY = (h1 > k * h2) || (ewa && h1 > h2);'),

    @('Source/DX9VideoProcessor.cpp',
      '<TAB>} else {<NL><TAB><TAB>w1 = srcRect.Width();<NL><TAB><TAB>h1 = srcRect.Height();<NL><TAB><TAB>const bool useDownShaderX = (w1 > k * w2);<NL><TAB><TAB>const bool useDownShaderY = (h1 > k * h2);',
      '<TAB>} else {<NL><TAB><TAB>w1 = srcRect.Width();<NL><TAB><TAB>h1 = srcRect.Height();<NL><TAB><TAB>const bool useDownShaderX = (w1 > k * w2) || (ewa && w1 > w2);<NL><TAB><TAB>const bool useDownShaderY = (h1 > k * h2) || (ewa && h1 > h2);'),

    @('Source/PropPage.cpp',
      '<TAB>AddHint(IDC_CHECK_AUTOPROFILE,<NL><TAB><TAB>L"Automatically chooses settings per display, applies its ICC profile or gamut\n"<NL><TAB><TAB>L"to SDR video (BT.1886 on dark-black screens). The boxes above still force\n"<NL><TAB><TAB>L"their option on.\n"<NL><TAB><TAB>L"anti-ringing, scaling space, precision, and HDR peak fallback based on the display.\n"<NL><TAB><TAB>L"Direct3D 11 only.");',
      '<TAB>AddHint(IDC_CHECK_AUTOPROFILE,<NL><TAB><TAB>L"Automatically chooses settings per display, applies its ICC profile or gamut\n"<NL><TAB><TAB>L"to SDR video (BT.1886 on dark-black screens), and tunes anti-ringing, scaling\n"<NL><TAB><TAB>L"space, precision, and HDR peak fallback. The boxes above still force their\n"<NL><TAB><TAB>L"option on. Direct3D 11 only.");')
)

$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
$buffers = @{}
$newlines = @{}

try {
    foreach ($e in $edits) {
        $rel = $e[0]
        $full = Join-Path (Get-Location) $rel
        if (-not $buffers.ContainsKey($rel)) {
            if (-not (Test-Path $full)) {
                throw "Missing file: $rel"
            }
            $raw = [IO.File]::ReadAllText($full, $utf8NoBom)
            $buffers[$rel] = $raw
            $newlines[$rel] = if ($raw.Contains("`r`n")) { "`r`n" } else { "`n" }
        }
        $nl = $newlines[$rel]
        $old = $e[1].Replace('<TAB>', "`t").Replace('<NL>', $nl)
        $new = $e[2].Replace('<TAB>', "`t").Replace('<NL>', $nl)
        $text = $buffers[$rel]
        $idx = $text.IndexOf($old, [System.StringComparison]::Ordinal)
        if ($idx -lt 0) {
            throw "Pattern not found in $rel (already patched or different commit?)"
        }
        if ($text.IndexOf($old, $idx + 1, [System.StringComparison]::Ordinal) -ge 0) {
            throw "Multiple matches found in $rel"
        }
        $buffers[$rel] = $text.Substring(0, $idx) + $new + $text.Substring($idx + $old.Length)
    }

    foreach ($rel in $buffers.Keys) {
        $full = Join-Path (Get-Location) $rel
        [IO.File]::WriteAllText($full, $buffers[$rel], $utf8NoBom)
        Write-Host "[OK] Updated $rel"
    }
} catch {
    Write-Host "[ERROR] $($_.Exception.Message)"
    Write-Host '[INFO] Nothing was partially written.'
    exit 1
}

git diff --output=audit_fixes_v3.patch
Write-Host ''
Write-Host '[OK] All 6 files patched and saved clean audit_fixes_v3.patch:'
git diff --stat
Write-Host ''
$ans = Read-Host 'Commit changes as "Audit fixes V3"? (y/N)'
if ($ans -match '^(y|Y)$') {
    git add -u
    git commit -m 'Audit fixes V3'
    if ($LASTEXITCODE -ne 0) {
        Write-Host '[ERROR] git commit failed.'
        exit 1
    }
    Write-Host '[OK] Committed. Run "git push" when ready.'
} else {
    Write-Host 'Changes left unstaged.'
}
exit 0